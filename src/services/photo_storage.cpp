#include "services/photo_storage.h"
#include "services/uploads.h"
#include "services/photo_upload_backlog.h"
#include "services/gallery_receipt.h"
#include "services/media_upload_index.h"
#include "hal/hal_sd.h"
#include "core/cine_exif.h"
#include "core/board_time.h"
#include <atomic>
#include <new>
#include <stdio.h>
#include <string.h>

#if defined(ESP_PLATFORM) || defined(ARDUINO)
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/semphr.h>
#include "core/watchdog.h"
#include "services/storage_actor.h"
#elif defined(ORIGAMI_PHOTO_STORAGE_HOST_ASYNC)
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include "services/storage_actor.h"
#endif

namespace services { namespace photos {
namespace {
bool validExifSegment(const uint8_t* exif, size_t exifLength) {
    return exif && exifLength >= 10 && exifLength <= core::cine::exifCapacity &&
           exif[0] == 0xff && exif[1] == 0xe1 &&
           ((size_t(exif[2]) << 8) | exif[3]) == exifLength - 2 &&
           memcmp(exif + 4, "Exif\0\0", 6) == 0;
}

void recordSavedBookkeeping(const Target& target) {
    // Owner = account signed in when the photo was saved (or none signed out).
    // A failed write only leaves it unowned: the first account to check claims it.
    (void)gallery_receipt::recordOwnerAtCapture(target.path);
    if (!gallery_receipt::suppressed(target.path)) {
        if (!media_upload_index::remember("image", target.path, "image/jpeg", false,
                                          target.capturedAtUnix)) {
            photo_upload_backlog::changed();
        }
        if (auto* queue = uploads::readyQueue()) {
            photo_upload_backlog::saved(queue->counts());
        }
    }
}

#if defined(ESP_PLATFORM) || defined(ARDUINO) || defined(ORIGAMI_PHOTO_STORAGE_HOST_ASYNC)
constexpr size_t kAsyncSlots = 2u;
constexpr size_t kMaxInFlightJpegBytes = 1300u * 1024u;
constexpr size_t kMaxMetaBytes = 1200u;

struct AsyncSlot {
    Target target{};
    uint8_t* jpeg = nullptr;
    size_t jpegLen = 0;
    size_t exifOffset = 0;
    size_t exifLen = 0;
    uint8_t exif[core::cine::exifCapacity] = {};
    char metaPath[64] = {};
    char metaPayload[kMaxMetaBytes] = {};
    size_t metaLen = 0;
    bool hasMeta = false;
    bool enqueueUpload = false;
    bool jpegOk = false;
    bool metaOk = false;
    std::atomic<bool> inUse{false};
    std::atomic<bool> done{false};
};

AsyncSlot* s_slots = nullptr;
std::atomic<size_t> s_inFlightBytes{0};
bool s_recordedFailure = false;
char s_recordedFailedPath[64] = {};

void* allocPsram(size_t bytes) {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(bytes);
#endif
}

void freePsram(void* ptr) {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

#if defined(ESP_PLATFORM) || defined(ARDUINO)
portMUX_TYPE s_slotInitMux = portMUX_INITIALIZER_UNLOCKED;
StaticSemaphore_t s_slotDoneSemBuf{};
SemaphoreHandle_t s_slotDoneSem = nullptr;

bool ensureAsyncPool() {
    if (!s_slotDoneSem) {
        portENTER_CRITICAL(&s_slotInitMux);
        if (!s_slotDoneSem) {
            s_slotDoneSem = xSemaphoreCreateCountingStatic(kAsyncSlots, 0, &s_slotDoneSemBuf);
        }
        portEXIT_CRITICAL(&s_slotInitMux);
    }
    if (!s_slotDoneSem) return false;
    if (!s_slots) {
        void* mem = allocPsram(sizeof(AsyncSlot) * kAsyncSlots);
        if (!mem) return false;
        s_slots = static_cast<AsyncSlot*>(mem);
        for (size_t i = 0; i < kAsyncSlots; ++i) {
            new (&s_slots[i]) AsyncSlot();
        }
    }
    return true;
}

void signalSlotDone() {
    if (s_slotDoneSem) (void)xSemaphoreGive(s_slotDoneSem);
}

bool waitForSlotDone(uint32_t waitMs) {
    core::watchdog::feed();
    return s_slotDoneSem && xSemaphoreTake(s_slotDoneSem, pdMS_TO_TICKS(waitMs)) == pdTRUE;
}

uint32_t nowMillis() { return millis(); }
#else
std::mutex s_hostSlotMutex;
std::condition_variable s_hostSlotCv;

bool ensureAsyncPool() {
    if (!s_slots) {
        s_slots = new (std::nothrow) AsyncSlot[kAsyncSlots]();
    }
    return s_slots != nullptr;
}

void signalSlotDone() {
    std::lock_guard<std::mutex> lk(s_hostSlotMutex);
    s_hostSlotCv.notify_all();
}

bool waitForSlotDone(uint32_t waitMs) {
    std::unique_lock<std::mutex> lk(s_hostSlotMutex);
    return s_hostSlotCv.wait_for(lk, std::chrono::milliseconds(waitMs)) == std::cv_status::no_timeout;
}

uint32_t nowMillis() {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
#endif

void writePhotoSlotTask(void* raw) {
    auto* slot = static_cast<AsyncSlot*>(raw);
    if (!slot) return;

    hal::sd::StreamWriter writer{};
    bool ok = hal::sd::openWriter(slot->target.path, &writer);
    if (ok) {
        if (slot->exifLen > 0u) {
            ok = hal::sd::writeStream(&writer, slot->jpeg, slot->exifOffset) &&
                 hal::sd::writeStream(&writer, slot->exif, slot->exifLen) &&
                 hal::sd::writeStream(&writer, slot->jpeg + slot->exifOffset,
                                      slot->jpegLen - slot->exifOffset);
        } else {
            ok = hal::sd::writeStream(&writer, slot->jpeg, slot->jpegLen);
        }
        const bool closed = hal::sd::closeWriter(&writer);
        ok = ok && closed;
    }
    if (!ok) {
        (void)hal::sd::removeFile(slot->target.path);
    }
    slot->jpegOk = ok;

    if (slot->hasMeta) {
        slot->metaOk = hal::sd::writeFile(
            slot->metaPath, reinterpret_cast<const uint8_t*>(slot->metaPayload), slot->metaLen);
    } else {
        slot->metaOk = true;
    }

    freePsram(slot->jpeg);
    slot->jpeg = nullptr;
    s_inFlightBytes.fetch_sub(slot->jpegLen, std::memory_order_acq_rel);
    slot->done.store(true, std::memory_order_release);
    signalSlotDone();
}

void retireCompletedSlots() {
    if (!s_slots) return;

    for (size_t i = 0; i < kAsyncSlots; ++i) {
        AsyncSlot& slot = s_slots[i];
        if (!slot.inUse.load(std::memory_order_acquire) ||
            !slot.done.load(std::memory_order_acquire)) {
            continue;
        }
        const Target target = slot.target;
        const bool jpegOk = slot.jpegOk;
        const bool doEnqueue = slot.enqueueUpload;
        slot.done.store(false, std::memory_order_release);
        slot.inUse.store(false, std::memory_order_release);
        if (jpegOk) {
            recordSavedBookkeeping(target);
            if (doEnqueue) {
                (void)enqueue(target);
            }
        } else if (!s_recordedFailure) {
            s_recordedFailure = true;
            snprintf(s_recordedFailedPath, sizeof(s_recordedFailedPath), "%s", target.path);
        }
    }
}

bool anySlotInUse() {
    if (!s_slots) return false;
    for (size_t i = 0; i < kAsyncSlots; ++i) {
        if (s_slots[i].inUse.load(std::memory_order_acquire)) return true;
    }
    return false;
}

bool targetSlotInUse(const char* path) {
    if (!s_slots || !path || !path[0]) return false;
    for (size_t i = 0; i < kAsyncSlots; ++i) {
        if (s_slots[i].inUse.load(std::memory_order_acquire) &&
            strncmp(s_slots[i].target.path, path, sizeof(Target::path)) == 0) {
            return true;
        }
    }
    return false;
}
#endif
}  // namespace

bool initialize() {
    if (!hal::sd::ensureMediaMounted()) return false;
    (void)uploads::ensureInit();
    return hal::sd::ensureDir("/photos");
}
bool available() { return hal::sd::mounted(); }
namespace {
uint32_t scanHighestPhotoSequence() {
    hal::sd::DirectoryReader reader;
    if (!hal::sd::openDirectory("/photos", reader)) return 0;
    uint32_t highest = 0;
    char name[64] = {};
    bool isDir = false;
    while (hal::sd::nextDirectoryEntry(reader, name, sizeof(name), isDir) ==
           hal::sd::DirectoryResult::Entry) {
        if (isDir) continue;
        // Match IMG_<digits>.jpg (case-insensitive extension)
        if (strncmp(name, "IMG_", 4) != 0) continue;
        char* endPtr = nullptr;
        unsigned long seq = strtoul(name + 4, &endPtr, 10);
        if (!endPtr || endPtr == name + 4) continue;
        if (strcasecmp(endPtr, ".jpg") != 0 && strcasecmp(endPtr, ".jpeg") != 0) continue;
        if (seq > highest) highest = static_cast<uint32_t>(seq);
    }
    hal::sd::closeDirectory(reader);
    return highest;
}
}  // namespace

Target prepare() {
    // The sequence lives in the queue manifest, which can fall behind the card (a
    // lost or restored manifest, a card from another device). On the first collision,
    // scan /photos/ once to fast-forward past the highest existing IMG_XXXXX.jpg
    // so consecutive existing files never exhaust the retry loop.
    bool scannedHighWater = false;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        Target target;
        char queuePath[64] = {};
        target.sequence = uploads::queue().generatePath("IMG", ".jpg", queuePath, sizeof(queuePath));
        if (!target.sequence) return {};
        const char* slash = strrchr(queuePath, '/');
        const char* name = slash ? slash + 1 : queuePath;
        const int n = snprintf(target.path, sizeof(target.path), "/photos/%s", name);
        if (!name[0] || n < 0 || (size_t)n >= sizeof(target.path)) return {};
        if (!hal::sd::exists(target.path)) return target;
        if (!scannedHighWater) {
            scannedHighWater = true;
            const uint32_t highest = scanHighestPhotoSequence();
            if (highest >= target.sequence) {
                uploads::queue().advanceImageSequenceAtLeast(highest + 1u);
            }
        }
    }
    return {};
}
void markCaptured(Target& target) {
    target.capturedAtUnix = core::time::isSynced() ? static_cast<uint32_t>(::time(nullptr)) : 0;
}
bool write(const Target& target, const uint8_t* jpeg, size_t length) {
    if (!target.valid()) return false;
    const bool saved = hal::sd::writeFile(target.path, jpeg, length);
    if (!saved) hal::sd::removeFile(target.path);
    if (saved) recordSavedBookkeeping(target);
    return saved;
}
bool write(const Target& target, const uint8_t* jpeg, size_t length,
           const uint8_t* exif, size_t exifLength) {
    if (!exifLength) return write(target, jpeg, length);
    const size_t offset = core::cine::exifInsertionOffset(jpeg, length);
    if (!target.valid() || !offset || !validExifSegment(exif, exifLength)) return false;
    const hal::sd::FilePart parts[] = {{jpeg, offset}, {exif, exifLength},
                                     {jpeg + offset, length - offset}};
    const bool saved = hal::sd::writeFileParts(target.path, parts, 3);
    if (!saved) hal::sd::removeFile(target.path);
    if (saved) recordSavedBookkeeping(target);
    return saved;
}

bool writeAsync(const Target& target, const uint8_t* jpeg, size_t length,
                const uint8_t* exif, size_t exifLength,
                bool enqueueUpload, const AsyncMetadata* metadata,
                bool* queuedOut, bool* metadataOkOut, bool* asyncOut) {
    if (queuedOut) *queuedOut = false;
    if (metadataOkOut) *metadataOkOut = false;
    if (asyncOut) *asyncOut = false;
    if (!target.valid() || !jpeg || !length) return false;
    size_t exifOffset = 0;
    if (exifLength > 0u) {
        exifOffset = core::cine::exifInsertionOffset(jpeg, length);
        if (!exifOffset || !validExifSegment(exif, exifLength)) return false;
    }
    const bool hasMeta = metadata && metadata->path && metadata->path[0] &&
                         metadata->payload && metadata->length > 0u;
    if (metadata && metadata->length > 0u && !hasMeta) return false;

#if defined(ESP_PLATFORM) || defined(ARDUINO) || defined(ORIGAMI_PHOTO_STORAGE_HOST_ASYNC)
    if (hasMeta && (strlen(metadata->path) >= sizeof(AsyncSlot::metaPath) ||
                    metadata->length > kMaxMetaBytes)) {
        return false;
    }
    if (services::storage_actor::running() && !services::storage_actor::isCurrentTask() &&
        ensureAsyncPool()) {
        AsyncSlot* chosen = nullptr;
        const uint32_t waitStart = nowMillis();
        for (;;) {
            size_t activeCount = 0;
            chosen = nullptr;
            for (size_t i = 0; i < kAsyncSlots; ++i) {
                if (s_slots[i].inUse.load(std::memory_order_acquire)) {
                    ++activeCount;
                } else if (!chosen) {
                    chosen = &s_slots[i];
                }
            }
            const size_t currentBytes = s_inFlightBytes.load(std::memory_order_acquire);
            if (chosen && (activeCount == 0u || currentBytes + length <= kMaxInFlightJpegBytes)) {
                break;
            }
            retireCompletedSlots();
            activeCount = 0;
            chosen = nullptr;
            for (size_t i = 0; i < kAsyncSlots; ++i) {
                if (s_slots[i].inUse.load(std::memory_order_acquire)) {
                    ++activeCount;
                } else if (!chosen) {
                    chosen = &s_slots[i];
                }
            }
            if (chosen && (activeCount == 0u ||
                           s_inFlightBytes.load(std::memory_order_acquire) + length <= kMaxInFlightJpegBytes)) {
                break;
            }
            if (uint32_t(nowMillis() - waitStart) >= 3000u) {
                chosen = nullptr;
                break;
            }
            (void)waitForSlotDone(50u);
        }
        if (chosen) {
            uint8_t* copy = static_cast<uint8_t*>(allocPsram(length));
            if (copy) {
                memcpy(copy, jpeg, length);
                chosen->target = target;
                chosen->jpeg = copy;
                chosen->jpegLen = length;
                chosen->exifOffset = exifOffset;
                chosen->exifLen = exifLength;
                if (exifLength > 0u) memcpy(chosen->exif, exif, exifLength);
                chosen->hasMeta = hasMeta;
                if (hasMeta) {
                    snprintf(chosen->metaPath, sizeof(chosen->metaPath), "%s", metadata->path);
                    memcpy(chosen->metaPayload, metadata->payload, metadata->length);
                    chosen->metaLen = metadata->length;
                } else {
                    chosen->metaPath[0] = '\0';
                    chosen->metaLen = 0;
                }
                chosen->enqueueUpload = enqueueUpload;
                chosen->jpegOk = false;
                chosen->metaOk = false;
                chosen->done.store(false, std::memory_order_release);
                chosen->inUse.store(true, std::memory_order_release);
                s_inFlightBytes.fetch_add(length, std::memory_order_acq_rel);

                if (services::storage_actor::executeAsync(writePhotoSlotTask, chosen)) {
                    if (queuedOut) {
                        *queuedOut = enqueueUpload && uploads::readyQueue() != nullptr &&
                                     !gallery_receipt::suppressed(target.path);
                    }
                    if (metadataOkOut) *metadataOkOut = hasMeta;
                    if (asyncOut) *asyncOut = true;
                    return true;
                }
                s_inFlightBytes.fetch_sub(length, std::memory_order_acq_rel);
                chosen->inUse.store(false, std::memory_order_release);
                freePsram(copy);
                chosen->jpeg = nullptr;
            }
        }
    }
#endif

    const bool ok = write(target, jpeg, length, exif, exifLength);
    bool metaOk = false;
    if (hasMeta) {
        metaOk = hal::sd::writeFile(metadata->path,
                                    reinterpret_cast<const uint8_t*>(metadata->payload),
                                    metadata->length);
    }
    if (metadataOkOut) *metadataOkOut = metaOk;
    return ok;
}

bool drainCompleted(char* failedPath, size_t failedPathCap) {
    if (failedPath && failedPathCap) failedPath[0] = '\0';
#if defined(ESP_PLATFORM) || defined(ARDUINO) || defined(ORIGAMI_PHOTO_STORAGE_HOST_ASYNC)
    retireCompletedSlots();
    if (!s_recordedFailure) return false;
    if (failedPath && failedPathCap && failedPath != s_recordedFailedPath) {
        snprintf(failedPath, failedPathCap, "%s", s_recordedFailedPath);
    }
    s_recordedFailure = false;
    s_recordedFailedPath[0] = '\0';
    return true;
#else
    return false;
#endif
}

bool flushPending(uint32_t timeoutMs) {
#if defined(ESP_PLATFORM) || defined(ARDUINO) || defined(ORIGAMI_PHOTO_STORAGE_HOST_ASYNC)
    const uint32_t started = nowMillis();
    bool ok = true;
    if (anySlotInUse()) {
        if (!services::storage_actor::flush(timeoutMs)) ok = false;
        // Wait up to the remaining budget of the single deadline if storage_actor::flush
        // returned before the slot's done flag propagated.
        for (;;) {
            bool waiting = false;
            if (s_slots) {
                for (size_t i = 0; i < kAsyncSlots; ++i) {
                    if (s_slots[i].inUse.load(std::memory_order_acquire) &&
                        !s_slots[i].done.load(std::memory_order_acquire)) {
                        waiting = true;
                        break;
                    }
                }
            }
            if (!waiting) break;
            const uint32_t elapsed = uint32_t(nowMillis() - started);
            if (elapsed >= timeoutMs) {
                ok = false;
                break;
            }
            const uint32_t remaining = timeoutMs - elapsed;
            (void)waitForSlotDone(remaining < 25u ? remaining : 25u);
        }
    }
    retireCompletedSlots();
    if (s_recordedFailure) ok = false;
    return ok;
#else
    (void)timeoutMs;
    return true;
#endif
}

bool enqueue(const Target& saved) {
    if(!saved.valid())return false;
#if defined(ESP_PLATFORM) || defined(ARDUINO) || defined(ORIGAMI_PHOTO_STORAGE_HOST_ASYNC)
    if (targetSlotInUse(saved.path)) {
        (void)flushPending(3000u);
    }
#endif
    if(uploads::queue().enqueue("image", saved.path, "image/jpeg", false, saved.capturedAtUnix))return true;
    // Saved originals remain pending on SD even when the scheduling window is full.
    return hal::sd::exists(saved.path) && uploads::readyQueue()!=nullptr &&
           !gallery_receipt::suppressed(saved.path);
}
} }
