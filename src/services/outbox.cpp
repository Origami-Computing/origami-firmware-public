#include "services/outbox.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>

#if defined(ESP_PLATFORM) || defined(ARDUINO)
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/semphr.h>
#include <sys/time.h>
#include "hal/hal_bus.h"
#include "hal/hal_sd.h"
#include "services/storage_actor.h"
#else
#include <chrono>
#include <mutex>
#endif

namespace services {
namespace outbox {

namespace {

constexpr size_t kJournalReadMaxBytes = 131072u;  // 128 KiB transient PSRAM buffer
constexpr size_t kCompactBufBytes     = 131072u;  // 128 KiB transient PSRAM buffer
constexpr size_t kLineCap             = 1536u;

// ── Allocator (PSRAM-first on ESP32) ─────────────────────────────────────────

void* outboxAlloc(size_t bytes) {
    if (bytes == 0u) return nullptr;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    void* p = heap_caps_calloc(1u, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(1u, bytes);
    return p;
#else
    return calloc(1u, bytes);
#endif
}

void outboxFree(void* ptr) {
    if (!ptr) return;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

// ── Static Mutex (zero heap allocation on ESP32) ─────────────────────────────

#if defined(ESP_PLATFORM) || defined(ARDUINO)
portMUX_TYPE      s_initMux = portMUX_INITIALIZER_UNLOCKED;
StaticSemaphore_t s_mutexBuf{};
std::atomic<SemaphoreHandle_t> s_mutex{nullptr};

SemaphoreHandle_t ensureMutex() {
    SemaphoreHandle_t h = s_mutex.load(std::memory_order_acquire);
    if (h) return h;
    portENTER_CRITICAL(&s_initMux);
    h = s_mutex.load(std::memory_order_relaxed);
    if (!h) {
        h = xSemaphoreCreateMutexStatic(&s_mutexBuf);
        s_mutex.store(h, std::memory_order_release);
    }
    portEXIT_CRITICAL(&s_initMux);
    return h;
}

struct OutboxLock {
    SemaphoreHandle_t h;
    bool locked;
    OutboxLock() : h(ensureMutex()), locked(false) {
        if (h) locked = (xSemaphoreTake(h, portMAX_DELAY) == pdTRUE);
    }
    ~OutboxLock() {
        if (locked && h) xSemaphoreGive(h);
    }
    OutboxLock(const OutboxLock&) = delete;
    OutboxLock& operator=(const OutboxLock&) = delete;
};

portMUX_TYPE      s_ioInitMux = portMUX_INITIALIZER_UNLOCKED;
StaticSemaphore_t s_ioMutexBuf{};
std::atomic<SemaphoreHandle_t> s_ioMutex{nullptr};

SemaphoreHandle_t ensureIoMutex() {
    SemaphoreHandle_t h = s_ioMutex.load(std::memory_order_acquire);
    if (h) return h;
    portENTER_CRITICAL(&s_ioInitMux);
    h = s_ioMutex.load(std::memory_order_relaxed);
    if (!h) {
        h = xSemaphoreCreateMutexStatic(&s_ioMutexBuf);
        s_ioMutex.store(h, std::memory_order_release);
    }
    portEXIT_CRITICAL(&s_ioInitMux);
    return h;
}

struct IoWriteLock {
    SemaphoreHandle_t h;
    bool locked;
    IoWriteLock() : h(ensureIoMutex()), locked(false) {
        if (h) locked = (xSemaphoreTake(h, portMAX_DELAY) == pdTRUE);
    }
    ~IoWriteLock() {
        if (locked && h) xSemaphoreGive(h);
    }
    IoWriteLock(const IoWriteLock&) = delete;
    IoWriteLock& operator=(const IoWriteLock&) = delete;
};
#else
std::mutex s_hostMutex;
struct OutboxLock {
    std::unique_lock<std::mutex> guard;
    OutboxLock() : guard(s_hostMutex) {}
    OutboxLock(const OutboxLock&) = delete;
    OutboxLock& operator=(const OutboxLock&) = delete;
};

std::mutex s_hostIoMutex;
struct IoWriteLock {
    std::unique_lock<std::mutex> guard;
    IoWriteLock() : guard(s_hostIoMutex) {}
    IoWriteLock(const IoWriteLock&) = delete;
    IoWriteLock& operator=(const IoWriteLock&) = delete;
};
#endif

// ── Default ESP32 Storage-Actor Backend ──────────────────────────────────────

#if defined(ESP_PLATFORM) || defined(ARDUINO)
bool defaultMounted() { return hal::sd::mounted(); }

bool defaultEnsureDirSync(const char* path) {
    return services::storage_actor::ensureDirSync(path, 3000u);
}

bool defaultExistsSync(const char* path) {
    struct Ctx { const char* path; } ctx{path};
    return services::storage_actor::executeSync([](void* raw) -> bool {
        return hal::sd::exists(static_cast<Ctx*>(raw)->path);
    }, &ctx, 3000u);
}

size_t defaultReadAllSync(const char* path, char* buf, size_t maxBytes) {
    struct Ctx { const char* path; char* buf; size_t cap; size_t got; } ctx{path, buf, maxBytes, 0u};
    (void)services::storage_actor::executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        c->got = hal::sd::readFile(c->path, c->buf, c->cap);
        return true;
    }, &ctx, 3000u);
    return ctx.got;
}

size_t defaultReadBinarySync(const char* path, uint8_t* buf, size_t maxBytes) {
    struct Ctx { const char* path; uint8_t* buf; size_t cap; size_t got; } ctx{path, buf, maxBytes, 0u};
    (void)services::storage_actor::executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        hal::sd::StreamReader reader;
        if (!hal::sd::openStream(c->path, &reader)) return false;
        const size_t wanted = reader.size < c->cap ? reader.size : c->cap;
        size_t pos = 0u;
        while (pos < wanted) {
            const size_t n = hal::sd::readStream(&reader, c->buf + pos, wanted - pos);
            if (n == 0u) break;
            pos += n;
        }
        hal::sd::closeStream(&reader);
        c->got = pos;
        return true;
    }, &ctx, 3000u);
    return ctx.got;
}

bool defaultRemoveSync(const char* path) {
    return services::storage_actor::removeFileSync(path, 3000u);
}

bool defaultListDirSync(const char* dir,
                        void (*cb)(const char* name, bool isDir, void* ctx),
                        void* userCtx) {
    struct Ctx {
        const char* dir;
        void (*cb)(const char*, bool, void*);
        void* userCtx;
    } ctx{dir, cb, userCtx};
    return services::storage_actor::executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        if (!hal::sd::mounted() || !hal::sd::exists(c->dir)) return false;
        hal::sd::DirectoryReader reader;
        if (!hal::sd::openDirectory(c->dir, reader)) return false;
        char name[128];
        bool isDir = false;
        for (;;) {
            const auto res = hal::sd::nextDirectoryEntry(reader, name, sizeof(name), isDir);
            if (res != hal::sd::DirectoryResult::Entry) break;
            if (c->cb) c->cb(name, isDir, c->userCtx);
        }
        hal::sd::closeDirectory(reader);
        return true;
    }, &ctx, 4000u);
}

bool defaultAppendAsync(const char* path, const uint8_t* data, size_t len) {
    return services::storage_actor::appendFileAsync(path, data, len);
}

bool defaultAppendSync(const char* path, const uint8_t* data, size_t len) {
    struct Ctx { const char* path; const uint8_t* data; size_t len; } ctx{path, data, len};
    return services::storage_actor::executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        if (!hal::sd::mounted()) return false;
        if (!hal::sd::exists(kOutboxDir)) (void)hal::sd::ensureDir(kOutboxDir);
        return hal::sd::appendFile(c->path, c->data, c->len);
    }, &ctx, 3000u);
}

bool defaultWriteTempAndSwapSync(const char* tmpPath, const char* bakPath,
                                 const char* destPath, const uint8_t* data, size_t len) {
    struct Ctx {
        const char* tmp;
        const char* bak;
        const char* dst;
        const uint8_t* data;
        size_t len;
    } ctx{tmpPath, bakPath, destPath, data, len};
    return services::storage_actor::executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        if (!hal::sd::mounted() || !hal::bus::lockSpi(pdMS_TO_TICKS(1000))) return false;
        bool ok = false;
        do {
            if (!hal::sd::existsLocked(kOutboxDir) && !hal::sd::mkdirLocked(kOutboxDir)) break;
            if (hal::sd::existsLocked(c->tmp) && !hal::sd::removeLocked(c->tmp)) break;
            File f = hal::sd::openLocked(c->tmp, FILE_WRITE);
            if (!f) break;
            const size_t written = c->len > 0u ? f.write(c->data, c->len) : 0u;
            f.flush();
            const size_t actual = f.size();
            f.close();
            if (written != c->len || actual != c->len) break;

            if (!hal::sd::existsLocked(c->dst) && hal::sd::existsLocked(c->bak)) {
                (void)hal::sd::renameLocked(c->bak, c->dst);
            }
            if (hal::sd::existsLocked(c->dst)) {
                if (hal::sd::existsLocked(c->bak) && !hal::sd::removeLocked(c->bak)) break;
                if (!hal::sd::renameLocked(c->dst, c->bak)) break;
            }
            if (!hal::sd::renameLocked(c->tmp, c->dst)) break;
            if (hal::sd::existsLocked(c->bak)) (void)hal::sd::removeLocked(c->bak);
            ok = true;
        } while (false);
        hal::bus::unlockSpi();
        return ok;
    }, &ctx, 4000u);
}

bool defaultPromoteBackupSync(const char* bakPath, const char* destPath) {
    struct Ctx { const char* bak; const char* dst; } ctx{bakPath, destPath};
    return services::storage_actor::executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        if (!hal::sd::mounted() || !hal::bus::lockSpi(pdMS_TO_TICKS(1000))) return false;
        bool ok = true;
        if (!hal::sd::existsLocked(c->dst) && hal::sd::existsLocked(c->bak)) {
            ok = hal::sd::renameLocked(c->bak, c->dst);
        }
        hal::bus::unlockSpi();
        return ok;
    }, &ctx, 3000u);
}

bool defaultRunAsync(void (*fn)(void*), void* ctx) {
    return services::storage_actor::executeAsync(fn, ctx);
}

bool defaultRunSync(bool (*fn)(void*), void* ctx, uint32_t timeoutMs) {
    return services::storage_actor::executeSync(fn, ctx, timeoutMs);
}

uint32_t defaultNowMs() { return millis(); }

uint64_t defaultUnixTimeMs() {
    struct timeval tv{};
    if (gettimeofday(&tv, nullptr) == 0 && tv.tv_sec >= 1577836800L) {
        return static_cast<uint64_t>(tv.tv_sec) * 1000ULL +
               static_cast<uint64_t>(tv.tv_usec / 1000L);
    }
    return static_cast<uint64_t>(millis());
}

const IoBackend kDefaultBackend = {
    defaultMounted,
    defaultEnsureDirSync,
    defaultExistsSync,
    defaultReadAllSync,
    defaultAppendAsync,
    defaultWriteTempAndSwapSync,
    defaultPromoteBackupSync,
    defaultRunAsync,
    defaultRunSync,
    defaultNowMs,
    defaultReadBinarySync,
    defaultRemoveSync,
    defaultListDirSync,
    defaultUnixTimeMs,
    defaultAppendSync,
};
#else
bool noopMounted() { return false; }
bool noopEnsureDir(const char*) { return false; }
bool noopExists(const char*) { return false; }
size_t noopReadAll(const char*, char*, size_t) { return 0u; }
bool noopAppend(const char*, const uint8_t*, size_t) { return false; }
bool noopSwap(const char*, const char*, const char*, const uint8_t*, size_t) { return false; }
bool noopPromote(const char*, const char*) { return false; }
bool noopRunAsync(void (*fn)(void*), void* ctx) { if (fn) fn(ctx); return true; }
bool noopRunSync(bool (*fn)(void*), void* ctx, uint32_t) { return fn ? fn(ctx) : false; }
uint32_t noopNowMs() { return 0u; }
uint64_t hostUnixTimeMs() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

const IoBackend kDefaultBackend = {
    noopMounted, noopEnsureDir, noopExists, noopReadAll, noopAppend,
    noopSwap, noopPromote, noopRunAsync, noopRunSync, noopNowMs,
    nullptr, nullptr, nullptr, hostUnixTimeMs, nullptr,
};
#endif

std::atomic<const IoBackend*> s_ioBackend{&kDefaultBackend};

const IoBackend& io() {
    const IoBackend* b = s_ioBackend.load(std::memory_order_acquire);
    return b ? *b : kDefaultBackend;
}

// ── Internal PSRAM Slot Types ────────────────────────────────────────────────

struct ReceiptSlot {
    char         path[kPathCap]                = {};
    bool         hasOwner                      = false;
    char         owner[kOwnerHashCap]          = {};
    ReceiptSent* sent                          = nullptr;
    size_t       sentCount                     = 0u;
    size_t       sentCap                       = 0u;
    char       (*declined)[kOwnerHashCap]      = nullptr;
    size_t       declinedCount                 = 0u;
    size_t       declinedCap                   = 0u;
    bool         reviewHeld                    = false;
    bool         cancelHeld                    = false;
    uint32_t     cancelHoldBytes               = 0u;
    uint32_t     cancelHoldModified            = 0u;
    char         cancelHoldAccount[kOwnerHashCap] = {};
};

// ── State (all large tables live in PSRAM; minimal DRAM scalars) ─────────────

Entry*           s_entries                = nullptr;
size_t           s_count                  = 0u;
ReceiptSlot*     s_receipts               = nullptr;
size_t           s_receiptCount           = 0u;
VideoResumeData* s_videoResumes           = nullptr;
size_t           s_videoResumeCount       = 0u;

uint32_t         s_nextId                 = 1u;
uint32_t         s_nextImgSeq             = 1u;
uint32_t         s_nextAudSeq             = 1u;
bool             s_initialized            = false;
bool             s_loadHealthy            = false;
bool             s_legacyMigrated         = false;
uint32_t         s_deliveredSinceBoot     = 0u;
uint32_t         s_replayedAtBoot         = 0u;
uint32_t         s_migratedLegacyCount    = 0u;
uint32_t         s_journalOpsSinceCompact = 0u;
uint32_t         s_compactions            = 0u;
uint32_t         s_journalErrors          = 0u;
uint64_t         s_lastUuidTsMs           = 0u;
uint16_t         s_lastUuidSeq            = 0u;
uint64_t         s_prngState              = 0x9E3779B97F4A7C15ULL;
uint64_t         s_stateEpoch             = 0u;
uint64_t         s_rewriteGeneration      = 0u;
std::atomic<bool> s_compactScheduled{false};

// ── Helpers ──────────────────────────────────────────────────────────────────

uint32_t crc32Bytes(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8u; ++b) {
            crc = (crc >> 1u) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
    }
    return ~crc;
}

uint32_t crc32(const char* data, size_t len) {
    return crc32Bytes(reinterpret_cast<const uint8_t*>(data), len);
}

void copySanitized(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t out = 0u;
    for (size_t i = 0; src[i] != '\0' && out + 1u < cap; ++i) {
        const unsigned char ch = static_cast<unsigned char>(src[i]);
        dst[out++] = (ch < 32u || ch == '\t' || ch == '\r' || ch == '\n') ? ' ' : static_cast<char>(ch);
    }
    dst[out] = '\0';
}

bool eqIgnoreCase(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

bool withinPrefix(const char* path, const char* root) {
    if (!path || !root || !root[0]) return false;
    if (strcmp(root, "/") == 0) return true;
    const size_t n = strlen(root);
    for (size_t i = 0; i < n; ++i) {
        char ca = path[i];
        char cb = root[i];
        if (!ca) return false;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return path[n] == '\0' || path[n] == '/';
}

void fillRandomBytesUnlocked(uint8_t* out, size_t len) {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    esp_fill_random(out, len);
#else
    if (s_prngState == 0x9E3779B97F4A7C15ULL) {
        const uint64_t seed = static_cast<uint64_t>(
            std::chrono::high_resolution_clock::now().time_since_epoch().count());
        s_prngState ^= seed ^ reinterpret_cast<uintptr_t>(out);
        if (s_prngState == 0u) s_prngState = 0xD1B54A32D192ED03ULL;
    }
    for (size_t i = 0; i < len; ++i) {
        uint64_t z = (s_prngState += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        out[i] = static_cast<uint8_t>(z & 0xFFu);
    }
#endif
}

uint64_t currentWallTimeMs() {
    if (io().unixTimeMs) {
        const uint64_t t = io().unixTimeMs();
        if (t > 0u) return t;
    }
    return static_cast<uint64_t>(io().nowMs());
}

void generateUuidV7Unlocked(char out[kUuidCap], uint64_t nowMsOverride) {
    uint64_t tsMs = nowMsOverride ? nowMsOverride : currentWallTimeMs();
    if (tsMs == 0u) tsMs = 1u;
    uint8_t rnd[10] = {};
    fillRandomBytesUnlocked(rnd, sizeof(rnd));

    if (tsMs < s_lastUuidTsMs) {
        tsMs = s_lastUuidTsMs;
    }
    uint16_t seq = 0u;
    if (tsMs == s_lastUuidTsMs) {
        if (s_lastUuidSeq < 0x0FFFu) {
            seq = static_cast<uint16_t>(s_lastUuidSeq + 1u);
        } else {
            ++tsMs;
            seq = 0u;
        }
    } else {
        // Leave headroom in top bit for rapid burst captures within the same ms.
        seq = static_cast<uint16_t>(((static_cast<uint16_t>(rnd[0]) << 8) | rnd[1]) & 0x07FFu);
    }
    s_lastUuidTsMs = tsMs;
    s_lastUuidSeq  = seq;

    uint8_t bytes[16];
    // 48-bit big-endian Unix ms timestamp
    bytes[0] = static_cast<uint8_t>((tsMs >> 40) & 0xFFu);
    bytes[1] = static_cast<uint8_t>((tsMs >> 32) & 0xFFu);
    bytes[2] = static_cast<uint8_t>((tsMs >> 24) & 0xFFu);
    bytes[3] = static_cast<uint8_t>((tsMs >> 16) & 0xFFu);
    bytes[4] = static_cast<uint8_t>((tsMs >>  8) & 0xFFu);
    bytes[5] = static_cast<uint8_t>((tsMs >>  0) & 0xFFu);
    // Version 7 (0111) + 12-bit monotonic rand_a
    bytes[6] = static_cast<uint8_t>(0x70u | ((seq >> 8) & 0x0Fu));
    bytes[7] = static_cast<uint8_t>(seq & 0xFFu);
    // Variant 10xx + 62-bit rand_b
    bytes[8] = static_cast<uint8_t>(0x80u | (rnd[2] & 0x3Fu));
    for (size_t i = 0; i < 7u; ++i) {
        bytes[9u + i] = rnd[3u + i];
    }

    static const char kHex[] = "0123456789abcdef";
    size_t p = 0u;
    for (size_t i = 0; i < 16u; ++i) {
        if (i == 4u || i == 6u || i == 8u || i == 10u) out[p++] = '-';
        out[p++] = kHex[(bytes[i] >> 4) & 0x0Fu];
        out[p++] = kHex[bytes[i] & 0x0Fu];
    }
    out[36] = '\0';
}

bool isLowerHex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

// ── Table Lookups & Memory Management ────────────────────────────────────────

void freeReceiptSlotArrays(ReceiptSlot& slot) {
    if (slot.sent) {
        outboxFree(slot.sent);
        slot.sent = nullptr;
    }
    slot.sentCount = 0u;
    slot.sentCap = 0u;
    if (slot.declined) {
        outboxFree(slot.declined);
        slot.declined = nullptr;
    }
    slot.declinedCount = 0u;
    slot.declinedCap = 0u;
}

bool ensureAllocatedUnlocked() {
    if (!s_entries) {
        s_entries = static_cast<Entry*>(outboxAlloc(sizeof(Entry) * kMaxEntries));
    }
    if (!s_receipts) {
        s_receipts = static_cast<ReceiptSlot*>(outboxAlloc(sizeof(ReceiptSlot) * kMaxReceipts));
    }
    if (!s_videoResumes) {
        s_videoResumes = static_cast<VideoResumeData*>(outboxAlloc(sizeof(VideoResumeData) * kMaxVideoResumes));
    }
    return s_entries != nullptr && s_receipts != nullptr && s_videoResumes != nullptr;
}

int findIndexByIdUnlocked(uint32_t id) {
    if (!s_entries || id == 0u) return -1;
    for (size_t i = 0; i < s_count; ++i) {
        if (s_entries[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

int findIndexByDedupeUnlocked(const char* dedupeKey) {
    if (!s_entries || !dedupeKey || !dedupeKey[0]) return -1;
    for (size_t i = 0; i < s_count; ++i) {
        if (eqIgnoreCase(s_entries[i].dedupeKey, dedupeKey)) return static_cast<int>(i);
    }
    return -1;
}

int findIndexByPathUnlocked(const char* path) {
    if (!s_entries || !path || !path[0]) return -1;
    for (size_t i = 0; i < s_count; ++i) {
        if (eqIgnoreCase(s_entries[i].path, path)) return static_cast<int>(i);
    }
    return -1;
}

void removeAtUnlocked(size_t idx) {
    if (!s_entries || idx >= s_count) return;
    if (idx + 1u < s_count) {
        memmove(&s_entries[idx], &s_entries[idx + 1u], (s_count - idx - 1u) * sizeof(Entry));
    }
    --s_count;
}

int findReceiptIndexUnlocked(const char* path) {
    if (!s_receipts || !path || !path[0]) return -1;
    for (size_t i = 0; i < s_receiptCount; ++i) {
        if (eqIgnoreCase(s_receipts[i].path, path)) return static_cast<int>(i);
    }
    return -1;
}

ReceiptSlot* findOrCreateReceiptUnlocked(const char* path) {
    if (!s_receipts || !path || !path[0]) return nullptr;
    const int idx = findReceiptIndexUnlocked(path);
    if (idx >= 0) return &s_receipts[idx];
    if (s_receiptCount >= kMaxReceipts) return nullptr;
    ReceiptSlot& slot = s_receipts[s_receiptCount++];
    slot = ReceiptSlot{};
    copySanitized(slot.path, sizeof(slot.path), path);
    return &slot;
}

bool receiptAddSentUnlocked(ReceiptSlot& slot, const char* tag, uint32_t bytes, uint32_t modified) {
    if (!tag || !tag[0]) return false;
    // Replace existing line for same tag if present
    for (size_t i = 0; i < slot.sentCount; ++i) {
        if (strcmp(slot.sent[i].tag, tag) == 0) {
            slot.sent[i].bytes    = bytes;
            slot.sent[i].modified = modified;
            return true;
        }
    }
    if (slot.sentCount >= kMaxReceiptAccounts) {
        memmove(slot.sent, slot.sent + 1, sizeof(ReceiptSent) * (kMaxReceiptAccounts - 1u));
        --slot.sentCount;
    }
    if (slot.sentCount >= slot.sentCap) {
        const size_t newCap = slot.sentCap == 0u ? 4u : (slot.sentCap * 2u <= kMaxReceiptAccounts ? slot.sentCap * 2u : kMaxReceiptAccounts);
        auto* next = static_cast<ReceiptSent*>(outboxAlloc(sizeof(ReceiptSent) * newCap));
        if (!next) return false;
        if (slot.sent && slot.sentCount > 0u) {
            memcpy(next, slot.sent, sizeof(ReceiptSent) * slot.sentCount);
        }
        outboxFree(slot.sent);
        slot.sent    = next;
        slot.sentCap = newCap;
    }
    ReceiptSent& dst = slot.sent[slot.sentCount++];
    copySanitized(dst.tag, sizeof(dst.tag), tag);
    dst.bytes    = bytes;
    dst.modified = modified;
    return true;
}

bool receiptAddDeclinedUnlocked(ReceiptSlot& slot, const char* tag) {
    if (!tag || !tag[0]) return false;
    for (size_t i = 0; i < slot.declinedCount; ++i) {
        if (strcmp(slot.declined[i], tag) == 0) return true;
    }
    if (slot.declinedCount >= kMaxReceiptAccounts) return false;
    if (slot.declinedCount >= slot.declinedCap) {
        const size_t newCap = slot.declinedCap == 0u ? 4u : (slot.declinedCap * 2u <= kMaxReceiptAccounts ? slot.declinedCap * 2u : kMaxReceiptAccounts);
        auto* next = static_cast<char (*)[kOwnerHashCap]>(outboxAlloc(kOwnerHashCap * newCap));
        if (!next) return false;
        if (slot.declined && slot.declinedCount > 0u) {
            memcpy(next, slot.declined, kOwnerHashCap * slot.declinedCount);
        }
        outboxFree(slot.declined);
        slot.declined    = next;
        slot.declinedCap = newCap;
    }
    copySanitized(slot.declined[slot.declinedCount++], kOwnerHashCap, tag);
    return true;
}

int findVideoResumeIndexUnlocked(const char* queueId) {
    if (!s_videoResumes || !queueId || !queueId[0]) return -1;
    for (size_t i = 0; i < s_videoResumeCount; ++i) {
        if (eqIgnoreCase(s_videoResumes[i].queueId, queueId)) return static_cast<int>(i);
    }
    return -1;
}

void removeVideoResumeAtUnlocked(size_t idx) {
    if (!s_videoResumes || idx >= s_videoResumeCount) return;
    if (idx + 1u < s_videoResumeCount) {
        memmove(&s_videoResumes[idx], &s_videoResumes[idx + 1u],
                (s_videoResumeCount - idx - 1u) * sizeof(VideoResumeData));
    }
    --s_videoResumeCount;
}

// ── RAII PSRAM scratch helper (zero internal DRAM / zero large stack buffers) ─

template <typename T>
struct PsramBuf {
    T* ptr = nullptr;
    size_t count = 0u;
    explicit PsramBuf(size_t n) : ptr(static_cast<T*>(outboxAlloc(sizeof(T) * n))), count(n) {}
    ~PsramBuf() { outboxFree(ptr); }
    PsramBuf(const PsramBuf&) = delete;
    PsramBuf& operator=(const PsramBuf&) = delete;
    explicit operator bool() const { return ptr != nullptr; }
    T* get() const { return ptr; }
};

// ── Journal Line Formatting & Parsing (zero kLineCap stack buffers) ──────────

size_t appendCrcInPlace(char* out, size_t cap, int bodyLen) {
    if (!out || bodyLen <= 0 || static_cast<size_t>(bodyLen) + 11u > cap) return 0u;
    const size_t n = static_cast<size_t>(bodyLen);
    const uint32_t c = crc32(out, n);
    const int tail = snprintf(out + n, cap - n, "\t%08lx\n", static_cast<unsigned long>(c));
    if (tail <= 0 || n + static_cast<size_t>(tail) >= cap) return 0u;
    return n + static_cast<size_t>(tail);
}

size_t formatRecordWithCrc(char* out, size_t cap, const char* body) {
    const size_t bodyLen = strlen(body);
    const uint32_t c = crc32(body, bodyLen);
    const int n = snprintf(out, cap, "%s\t%08lx\n", body, static_cast<unsigned long>(c));
    return (n > 0 && static_cast<size_t>(n) < cap) ? static_cast<size_t>(n) : 0u;
}

size_t formatVersionLine(char* out, size_t cap) {
    if (!out || cap < 16u) return 0u;
    const int n = snprintf(out, cap - 11u, "V\t%lu", static_cast<unsigned long>(kSchemaVersion));
    return appendCrcInPlace(out, cap, n);
}

size_t formatMigratedLine(char* out, size_t cap) {
    return formatRecordWithCrc(out, cap, "M\t1");
}

size_t formatSeqLine(uint32_t nextImg, uint32_t nextAud, char* out, size_t cap) {
    if (!out || cap < 24u) return 0u;
    const int n = snprintf(out, cap - 11u, "S\t%lu\t%lu",
                           static_cast<unsigned long>(nextImg),
                           static_cast<unsigned long>(nextAud));
    return appendCrcInPlace(out, cap, n);
}

size_t formatAddLine(const Entry& e, char* out, size_t cap) {
    if (!out || cap < 16u) return 0u;
    const int n = snprintf(
        out, cap - 11u,
        "A2\t%lu\t%u\t%u\t%lu\t%lu\t%u\t%u\t%lu\t%lu\t%lu\t%u\t%s\t%s\t%s\t%s\t%s",
        static_cast<unsigned long>(e.id),
        static_cast<unsigned>(e.kind),
        static_cast<unsigned>(e.endpoint),
        static_cast<unsigned long>(e.createdMs),
        static_cast<unsigned long>(e.capturedAtUnix),
        e.deleteAfterUpload ? 1u : 0u,
        static_cast<unsigned>(e.attempts),
        static_cast<unsigned long>(e.fileSize),
        static_cast<unsigned long>(e.fileModified),
        static_cast<unsigned long>(e.tusOffset),
        e.indexPending ? 1u : 0u,
        e.clientMediaId,
        e.ownerAccountHash,
        e.dedupeKey,
        e.path,
        e.mimeType);
    return appendCrcInPlace(out, cap, n);
}

size_t formatRetryLine(uint32_t id, uint8_t attempts, uint32_t backoffMs,
                       const char* error, char* out, size_t cap) {
    if (!out || cap < 16u) return 0u;
    char cleanErr[kErrorCap];
    copySanitized(cleanErr, sizeof(cleanErr), error ? error : "");
    const int n = snprintf(
        out, cap - 11u,
        "R\t%lu\t%u\t%lu\t%s",
        static_cast<unsigned long>(id),
        static_cast<unsigned>(attempts),
        static_cast<unsigned long>(backoffMs),
        cleanErr);
    return appendCrcInPlace(out, cap, n);
}

size_t formatFailLine(uint32_t id, uint8_t attempts, const char* error,
                      char* out, size_t cap) {
    if (!out || cap < 16u) return 0u;
    char cleanErr[kErrorCap];
    copySanitized(cleanErr, sizeof(cleanErr), error ? error : "");
    const int n = snprintf(
        out, cap - 11u,
        "F\t%lu\t%u\t%s",
        static_cast<unsigned long>(id),
        static_cast<unsigned>(attempts),
        cleanErr);
    return appendCrcInPlace(out, cap, n);
}

size_t formatSimpleLine(char tag, uint32_t id, char* out, size_t cap) {
    if (!out || cap < 16u) return 0u;
    const int n = snprintf(out, cap - 11u, "%c\t%lu", tag, static_cast<unsigned long>(id));
    return appendCrcInPlace(out, cap, n);
}

size_t formatTwoU32Line(char tag, uint32_t id, uint32_t val, char* out, size_t cap) {
    if (!out || cap < 24u) return 0u;
    const int n = snprintf(out, cap - 11u, "%c\t%lu\t%lu",
                           tag, static_cast<unsigned long>(id), static_cast<unsigned long>(val));
    return appendCrcInPlace(out, cap, n);
}

size_t formatReceiptSlotRecords(const ReceiptSlot& slot, char* out, size_t cap) {
    if (!out || cap < 32u) return 0u;
    size_t pos = 0u;
    const char* ownerTok = slot.owner[0] ? slot.owner : "-";
    const char* holdAccTok = slot.cancelHoldAccount[0] ? slot.cancelHoldAccount : "-";
    if (cap - pos < 16u) return 0u;
    int n = snprintf(out + pos, cap - pos - 11u, "RC\t%s\t%u\t%s\t%u\t%u\t%lu\t%lu\t%s",
                     slot.path,
                     slot.hasOwner ? 1u : 0u,
                     ownerTok,
                     slot.reviewHeld ? 1u : 0u,
                     slot.cancelHeld ? 1u : 0u,
                     static_cast<unsigned long>(slot.cancelHoldBytes),
                     static_cast<unsigned long>(slot.cancelHoldModified),
                     holdAccTok);
    size_t ln = appendCrcInPlace(out + pos, cap - pos, n);
    if (ln == 0u) return 0u;
    pos += ln;

    for (size_t i = 0; i < slot.sentCount; ++i) {
        if (cap - pos < 16u) return 0u;
        n = snprintf(out + pos, cap - pos - 11u, "RS\t%s\t%s\t%lu\t%lu",
                     slot.path, slot.sent[i].tag,
                     static_cast<unsigned long>(slot.sent[i].bytes),
                     static_cast<unsigned long>(slot.sent[i].modified));
        ln = appendCrcInPlace(out + pos, cap - pos, n);
        if (ln == 0u) return 0u;
        pos += ln;
    }

    for (size_t i = 0; i < slot.declinedCount; ++i) {
        if (cap - pos < 16u) return 0u;
        n = snprintf(out + pos, cap - pos - 11u, "RD\t%s\t%s", slot.path, slot.declined[i]);
        ln = appendCrcInPlace(out + pos, cap - pos, n);
        if (ln == 0u) return 0u;
        pos += ln;
    }

    return pos;
}

size_t formatVideoResumeLine(const VideoResumeData& v, char* out, size_t cap) {
    if (!out || cap < 16u) return 0u;
    const int n = snprintf(
        out, cap - 11u,
        "TV\t%s\t%lu\t%lu\t%u\t%lu\t%s\t%s\t%s\t%s\t%s\t%s",
        v.queueId,
        static_cast<unsigned long>(v.sequence),
        static_cast<unsigned long>(v.mediaBytes),
        static_cast<unsigned>(v.generation),
        static_cast<unsigned long>(v.tusOffset),
        v.mediaName,
        v.sha256,
        v.backendBinding,
        v.session,
        v.endpoint,
        v.location);
    return appendCrcInPlace(out, cap, n);
}

size_t formatVideoEraseLine(const char* queueId, char* out, size_t cap) {
    char body[64];
    const int n = snprintf(body, sizeof(body), "TX\t%s", queueId);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(body)) return 0u;
    return formatRecordWithCrc(out, cap, body);
}

bool parseU32(const char* s, uint32_t& out) {
    if (!s || !s[0]) return false;
    char* end = nullptr;
    const unsigned long v = strtoul(s, &end, 10);
    if (!end || *end != '\0') return false;
    out = static_cast<uint32_t>(v);
    return true;
}

bool parseHexU32(const char* s, uint32_t& out) {
    if (!s || strlen(s) != 8u) return false;
    char* end = nullptr;
    const unsigned long v = strtoul(s, &end, 16);
    if (!end || *end != '\0') return false;
    out = static_cast<uint32_t>(v);
    return true;
}

bool replayLineUnlocked(char* line, bool& dirtyForCompact) {
    size_t len = strlen(line);
    while (len > 0u && (line[len - 1u] == '\r' || line[len - 1u] == '\n')) {
        line[--len] = '\0';
    }
    if (len == 0u) return true;

    // Split off trailing "\t<crc32>" and verify CRC.
    char* lastTab = strrchr(line, '\t');
    if (!lastTab || lastTab == line) return false;
    uint32_t storedCrc = 0u;
    if (!parseHexU32(lastTab + 1, storedCrc)) return false;
    const size_t bodyLen = static_cast<size_t>(lastTab - line);
    if (crc32(line, bodyLen) != storedCrc) return false;
    *lastTab = '\0';

    // Tokenize tab-separated fields (preserving empty fields!).
    constexpr size_t kMaxFields = 20u;
    char* fields[kMaxFields] = {};
    size_t fieldCount = 0u;
    char* p = line;
    fields[fieldCount++] = p;
    while (fieldCount < kMaxFields) {
        char* tab = strchr(p, '\t');
        if (!tab) break;
        *tab = '\0';
        p = tab + 1;
        fields[fieldCount++] = p;
    }

    if (fieldCount < 2u || !fields[0][0]) return false;
    const char* tag = fields[0];

    // Schema version header: V <ver>
    if (strcmp(tag, "V") == 0) {
        uint32_t ver = 0u;
        return fieldCount == 2u && parseU32(fields[1], ver) && ver >= 1u && ver <= kSchemaVersion;
    }

    // Retired dev-build records (offline pending turns TP/TQ/TO, removed):
    // accepted and dropped at the next compaction. Their audio files under
    // /kami/pending_turns are left for the user's data and deleted on reset.
    if (strcmp(tag, "TP") == 0 || strcmp(tag, "TQ") == 0 || strcmp(tag, "TO") == 0) {
        dirtyForCompact = true;
        return true;
    }

    // Legacy migration marker: M <0|1>
    if (strcmp(tag, "M") == 0) {
        uint32_t flag = 0u;
        if (fieldCount != 2u || !parseU32(fields[1], flag)) return false;
        s_legacyMigrated = (flag != 0u);
        return true;
    }

    // Sequence counters: S <nextImgSeq> <nextAudSeq>
    if (strcmp(tag, "S") == 0) {
        uint32_t nextImg = 0u, nextAud = 0u;
        if (fieldCount != 3u || !parseU32(fields[1], nextImg) || !parseU32(fields[2], nextAud) ||
            nextImg == 0u || nextAud == 0u) return false;
        s_nextImgSeq = nextImg;
        s_nextAudSeq = nextAud;
        return true;
    }

    // Receipt header upsert: RC <path> <hasOwner> <ownerOrDash> <reviewHeld> <cancelHeld> <holdBytes> <holdMod> <holdAccOrDash>
    if (strcmp(tag, "RC") == 0) {
        if (fieldCount != 9u || !fields[1][0]) return false;
        uint32_t hasOwn = 0u, revH = 0u, canH = 0u, hBytes = 0u, hMod = 0u;
        if (!parseU32(fields[2], hasOwn) || hasOwn > 1u ||
            !parseU32(fields[4], revH) || revH > 1u ||
            !parseU32(fields[5], canH) || canH > 1u ||
            !parseU32(fields[6], hBytes) || !parseU32(fields[7], hMod)) return false;
        ReceiptSlot* slot = findOrCreateReceiptUnlocked(fields[1]);
        if (!slot) return true;
        slot->hasOwner = (hasOwn != 0u);
        copySanitized(slot->owner, sizeof(slot->owner), strcmp(fields[3], "-") == 0 ? "" : fields[3]);
        slot->reviewHeld         = (revH != 0u);
        slot->cancelHeld         = (canH != 0u);
        slot->cancelHoldBytes    = hBytes;
        slot->cancelHoldModified = hMod;
        copySanitized(slot->cancelHoldAccount, sizeof(slot->cancelHoldAccount),
                      strcmp(fields[8], "-") == 0 ? "" : fields[8]);
        slot->sentCount     = 0u;
        slot->declinedCount = 0u;
        return true;
    }

    // Receipt sent line: RS <path> <tag> <bytes> <modified>
    if (strcmp(tag, "RS") == 0) {
        uint32_t bytes = 0u, mod = 0u;
        if (fieldCount != 5u || !fields[1][0] || !fields[2][0] ||
            !parseU32(fields[3], bytes) || !parseU32(fields[4], mod)) return false;
        ReceiptSlot* slot = findOrCreateReceiptUnlocked(fields[1]);
        if (slot) (void)receiptAddSentUnlocked(*slot, fields[2], bytes, mod);
        return true;
    }

    // Receipt declined line: RD <path> <tag>
    if (strcmp(tag, "RD") == 0) {
        if (fieldCount != 3u || !fields[1][0] || !fields[2][0]) return false;
        ReceiptSlot* slot = findOrCreateReceiptUnlocked(fields[1]);
        if (slot) (void)receiptAddDeclinedUnlocked(*slot, fields[2]);
        return true;
    }

    // Video TUS resume upsert: TV <queueId> <seq> <mediaBytes> <gen> <tusOffset> <mediaName> <sha256> <binding> <session> <endpoint> <location>
    if (strcmp(tag, "TV") == 0) {
        if (fieldCount != 12u || !fields[1][0]) return false;
        uint32_t seq = 0u, bytes = 0u, gen = 0u, off = 0u;
        if (!parseU32(fields[2], seq) || !parseU32(fields[3], bytes) ||
            !parseU32(fields[4], gen) || gen > 255u || !parseU32(fields[5], off)) return false;
        int idx = findVideoResumeIndexUnlocked(fields[1]);
        VideoResumeData* dst = nullptr;
        if (idx >= 0) {
            dst = &s_videoResumes[idx];
            dirtyForCompact = true;
        } else {
            if (s_videoResumeCount >= kMaxVideoResumes) return true;
            dst = &s_videoResumes[s_videoResumeCount++];
        }
        *dst = VideoResumeData{};
        copySanitized(dst->queueId, sizeof(dst->queueId), fields[1]);
        dst->sequence   = seq;
        dst->mediaBytes = bytes;
        dst->generation = static_cast<uint8_t>(gen);
        dst->tusOffset  = off;
        copySanitized(dst->mediaName, sizeof(dst->mediaName), fields[6]);
        copySanitized(dst->sha256, sizeof(dst->sha256), fields[7]);
        copySanitized(dst->backendBinding, sizeof(dst->backendBinding), fields[8]);
        copySanitized(dst->session, sizeof(dst->session), fields[9]);
        copySanitized(dst->endpoint, sizeof(dst->endpoint), fields[10]);
        copySanitized(dst->location, sizeof(dst->location), fields[11]);
        return true;
    }

    // Video TUS resume erase: TX <queueId>
    if (strcmp(tag, "TX") == 0) {
        if (fieldCount != 2u || !fields[1][0]) return false;
        const int idx = findVideoResumeIndexUnlocked(fields[1]);
        if (idx >= 0) removeVideoResumeAtUnlocked(static_cast<size_t>(idx));
        dirtyForCompact = true;
        return true;
    }

    // Reset all retries: X 0
    if (strcmp(tag, "X") == 0) {
        if (fieldCount != 2u) return false;
        for (size_t i = 0; i < s_count; ++i) {
            s_entries[i].attempts       = 0u;
            s_entries[i].nextEligibleMs = 0u;
            s_entries[i].lastError[0]   = '\0';
            if (s_entries[i].state == ItemState::Failed) s_entries[i].state = ItemState::Pending;
        }
        dirtyForCompact = true;
        return true;
    }

    // Entry-ID-keyed records (A2, A, R, F, D, C, T, I, Q, P)
    uint32_t id = 0u;
    if (!parseU32(fields[1], id) || id == 0u) return false;
    if (id >= s_nextId) s_nextId = id + 1u;

    // V2 Add record
    if (strcmp(tag, "A2") == 0) {
        if (fieldCount != 17u) return false;
        uint32_t kindU = 0u, epU = 0u, created = 0u, captured = 0u, delU = 0u, attU = 0u;
        uint32_t fSize = 0u, fMod = 0u, tusOff = 0u, idxPend = 0u;
        if (!parseU32(fields[2], kindU) || kindU > static_cast<uint32_t>(Kind::VoiceMemo) ||
            !parseU32(fields[3], epU) || epU > static_cast<uint32_t>(Endpoint::DeviceEvents) ||
            !parseU32(fields[4], created) || !parseU32(fields[5], captured) ||
            !parseU32(fields[6], delU) || delU > 1u ||
            !parseU32(fields[7], attU) || attU > 255u ||
            !parseU32(fields[8], fSize) || !parseU32(fields[9], fMod) ||
            !parseU32(fields[10], tusOff) || !parseU32(fields[11], idxPend) || idxPend > 1u) {
            return false;
        }
        const char* uuid      = fields[12];
        const char* ownerHash = fields[13];
        const char* dedupeKey = fields[14];
        const char* path      = fields[15];
        const char* mime      = fields[16];
        if (!dedupeKey[0] || !path[0]) return false;

        int existing = findIndexByIdUnlocked(id);
        if (existing < 0) existing = findIndexByDedupeUnlocked(dedupeKey);
        Entry* slot = nullptr;
        char preservedUuid[kUuidCap] = {};
        if (existing >= 0) {
            slot = &s_entries[existing];
            if (isValidUuidV7(slot->clientMediaId)) {
                memcpy(preservedUuid, slot->clientMediaId, sizeof(preservedUuid));
            }
            dirtyForCompact = true;
        } else {
            if (s_count >= kMaxEntries) return true;
            slot = &s_entries[s_count++];
        }
        *slot = Entry{};
        slot->id                = id;
        slot->kind              = static_cast<Kind>(kindU);
        slot->endpoint          = static_cast<Endpoint>(epU);
        slot->state             = ItemState::Pending;
        slot->attempts          = static_cast<uint8_t>(attU);
        slot->deleteAfterUpload = (delU != 0u);
        slot->indexPending      = (idxPend != 0u);
        slot->createdMs         = created;
        slot->capturedAtUnix    = captured;
        slot->nextEligibleMs    = 0u;
        slot->fileSize          = fSize;
        slot->fileModified      = fMod;
        slot->tusOffset         = tusOff;
        if (isValidUuidV7(uuid)) {
            copySanitized(slot->clientMediaId, sizeof(slot->clientMediaId), uuid);
        } else if (preservedUuid[0]) {
            memcpy(slot->clientMediaId, preservedUuid, sizeof(preservedUuid));
        } else {
            generateUuidV7Unlocked(slot->clientMediaId, 0u);
            dirtyForCompact = true;
        }
        copySanitized(slot->ownerAccountHash, sizeof(slot->ownerAccountHash), ownerHash);
        copySanitized(slot->dedupeKey, sizeof(slot->dedupeKey), dedupeKey);
        copySanitized(slot->path, sizeof(slot->path), path);
        copySanitized(slot->mimeType, sizeof(slot->mimeType), mime);
        return true;
    }

    // Legacy V1 Add record (upgraded to V2 UUIDv7 on compaction!)
    if (strcmp(tag, "A") == 0) {
        if (fieldCount != 11u) return false;
        uint32_t kindU = 0u, epU = 0u, created = 0u, captured = 0u, delU = 0u, attU = 0u;
        if (!parseU32(fields[2], kindU) || kindU > static_cast<uint32_t>(Kind::VoiceMemo) ||
            !parseU32(fields[3], epU) || epU > static_cast<uint32_t>(Endpoint::DeviceEvents) ||
            !parseU32(fields[4], created) || !parseU32(fields[5], captured) ||
            !parseU32(fields[6], delU) || delU > 1u ||
            !parseU32(fields[7], attU) || attU > 255u) {
            return false;
        }
        const char* dedupeKey = fields[8];
        const char* path      = fields[9];
        const char* mime      = fields[10];
        if (!dedupeKey[0] || !path[0]) return false;

        int existing = findIndexByIdUnlocked(id);
        if (existing < 0) existing = findIndexByDedupeUnlocked(dedupeKey);
        Entry* slot = nullptr;
        char preservedUuid[kUuidCap] = {};
        if (existing >= 0) {
            slot = &s_entries[existing];
            if (isValidUuidV7(slot->clientMediaId)) {
                memcpy(preservedUuid, slot->clientMediaId, sizeof(preservedUuid));
            }
        } else {
            if (s_count >= kMaxEntries) return true;
            slot = &s_entries[s_count++];
        }
        *slot = Entry{};
        slot->id                = id;
        slot->kind              = static_cast<Kind>(kindU);
        slot->endpoint          = static_cast<Endpoint>(epU);
        slot->state             = ItemState::Pending;
        slot->attempts          = static_cast<uint8_t>(attU);
        slot->deleteAfterUpload = (delU != 0u);
        slot->createdMs         = created;
        slot->capturedAtUnix    = captured;
        slot->nextEligibleMs    = 0u;
        if (preservedUuid[0]) {
            memcpy(slot->clientMediaId, preservedUuid, sizeof(preservedUuid));
        } else {
            generateUuidV7Unlocked(slot->clientMediaId, 0u);
        }
        copySanitized(slot->dedupeKey, sizeof(slot->dedupeKey), dedupeKey);
        copySanitized(slot->path, sizeof(slot->path), path);
        copySanitized(slot->mimeType, sizeof(slot->mimeType), mime);
        dirtyForCompact = true;
        return true;
    }

    if (strcmp(tag, "R") == 0) {
        if (fieldCount != 5u) return false;
        uint32_t attU = 0u, backoff = 0u;
        if (!parseU32(fields[2], attU) || attU > 255u || !parseU32(fields[3], backoff)) return false;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0) {
            s_entries[idx].attempts       = static_cast<uint8_t>(attU);
            s_entries[idx].state          = ItemState::Pending;
            s_entries[idx].nextEligibleMs = 0u;
            copySanitized(s_entries[idx].lastError, sizeof(s_entries[idx].lastError), fields[4]);
        }
        dirtyForCompact = true;
        return true;
    }

    if (strcmp(tag, "F") == 0) {
        if (fieldCount != 4u) return false;
        uint32_t attU = 0u;
        if (!parseU32(fields[2], attU) || attU > 255u) return false;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0) {
            s_entries[idx].attempts = static_cast<uint8_t>(attU);
            s_entries[idx].state    = ItemState::Failed;
            copySanitized(s_entries[idx].lastError, sizeof(s_entries[idx].lastError), fields[3]);
        }
        dirtyForCompact = true;
        return true;
    }

    if (strcmp(tag, "D") == 0 || strcmp(tag, "C") == 0) {
        if (fieldCount != 2u) return false;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0) removeAtUnlocked(static_cast<size_t>(idx));
        dirtyForCompact = true;
        return true;
    }

    if (strcmp(tag, "T") == 0) {
        uint32_t off = 0u;
        if (fieldCount != 3u || !parseU32(fields[2], off)) return false;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0) s_entries[idx].tusOffset = off;
        dirtyForCompact = true;
        return true;
    }

    if (strcmp(tag, "I") == 0) {
        uint32_t flag = 0u;
        if (fieldCount != 3u || !parseU32(fields[2], flag) || flag > 1u) return false;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0) s_entries[idx].indexPending = (flag != 0u);
        dirtyForCompact = true;
        return true;
    }

    if (strcmp(tag, "Q") == 0) {
        if (fieldCount != 2u) return false;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0 && static_cast<size_t>(idx) + 1u < s_count) {
            Entry tmp = s_entries[idx];
            memmove(&s_entries[idx], &s_entries[idx + 1u], (s_count - static_cast<size_t>(idx) - 1u) * sizeof(Entry));
            s_entries[s_count - 1u] = tmp;
        }
        dirtyForCompact = true;
        return true;
    }

    if (strcmp(tag, "P") == 0) {
        if (fieldCount != 2u) return false;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0) {
            s_entries[idx].state          = ItemState::Pending;
            s_entries[idx].attempts       = 0u;
            s_entries[idx].nextEligibleMs = 0u;
            s_entries[idx].lastError[0]   = '\0';
        }
        dirtyForCompact = true;
        return true;
    }

    return false;
}

// ── Compaction (executes strictly on storage_task) ───────────────────────────

bool performCompactOnStorageTask() {
    IoWriteLock ioLock;
    char* buf = static_cast<char*>(outboxAlloc(kCompactBufBytes));
    if (!buf) {
        OutboxLock lock;
        ++s_journalErrors;
        return false;
    }

    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        size_t pos = 0u;
        bool overflow = false;
        uint32_t snapshotOps = 0u;
        uint64_t snapshotEpoch = 0u;
        auto advance = [&](size_t n) -> bool {
            if (n == 0u || pos + n >= kCompactBufBytes) {
                overflow = true;
                return false;
            }
            pos += n;
            return true;
        };

        {
            OutboxLock lock;
            snapshotOps = s_journalOpsSinceCompact;
            snapshotEpoch = s_stateEpoch;
            (void)advance(formatVersionLine(buf + pos, kCompactBufBytes - pos));

            if (!overflow && s_legacyMigrated) {
                (void)advance(formatMigratedLine(buf + pos, kCompactBufBytes - pos));
            }

            if (!overflow && (s_nextImgSeq > 1u || s_nextAudSeq > 1u)) {
                (void)advance(formatSeqLine(s_nextImgSeq, s_nextAudSeq, buf + pos, kCompactBufBytes - pos));
            }

            if (!overflow && s_entries) {
                for (size_t i = 0; i < s_count; ++i) {
                    const Entry& e = s_entries[i];
                    if (!advance(formatAddLine(e, buf + pos, kCompactBufBytes - pos))) break;

                    if (e.state == ItemState::Failed) {
                        if (!advance(formatFailLine(e.id, e.attempts, e.lastError,
                                                    buf + pos, kCompactBufBytes - pos))) break;
                    } else if (e.lastError[0] != '\0') {
                        if (!advance(formatRetryLine(e.id, e.attempts, 0u, e.lastError,
                                                     buf + pos, kCompactBufBytes - pos))) break;
                    }
                }
            }

            if (!overflow && s_receipts) {
                for (size_t i = 0; i < s_receiptCount; ++i) {
                    if (!advance(formatReceiptSlotRecords(s_receipts[i], buf + pos, kCompactBufBytes - pos))) break;
                }
            }

            if (!overflow && s_videoResumes) {
                for (size_t i = 0; i < s_videoResumeCount; ++i) {
                    if (!advance(formatVideoResumeLine(s_videoResumes[i], buf + pos, kCompactBufBytes - pos))) break;
                }
            }
        }

        bool ok = false;
        if (!overflow && io().mounted()) {
            ok = io().writeTempAndSwapSync(
                kOutboxTmpPath, kOutboxBakPath, kOutboxLogPath,
                reinterpret_cast<const uint8_t*>(buf), pos);
        }

        bool done = false;
        {
            OutboxLock lock;
            if (ok) {
                ++s_rewriteGeneration;
                if (s_stateEpoch == snapshotEpoch || attempt == 3u) {
                    s_journalOpsSinceCompact = (s_stateEpoch == snapshotEpoch)
                        ? ((s_journalOpsSinceCompact > snapshotOps)
                               ? (s_journalOpsSinceCompact - snapshotOps)
                               : 0u)
                        : kCompactThreshold;
                    ++s_compactions;
                    done = true;
                }
            } else {
                ++s_journalErrors;
                outboxFree(buf);
                return false;
            }
        }
        if (done) {
            outboxFree(buf);
            return true;
        }
    }
    outboxFree(buf);
    return false;
}

void asyncCompactTrampoline(void*) {
    s_compactScheduled.store(false, std::memory_order_release);
    (void)performCompactOnStorageTask();
}

bool claimCompactionUnlocked() {
    ++s_stateEpoch;
    const bool due = (s_journalOpsSinceCompact >= kCompactThreshold) ||
                     (s_count == 0u && s_receiptCount == 0u && s_videoResumeCount == 0u && s_journalOpsSinceCompact > 0u);
    if (!due) return false;
    return !s_compactScheduled.exchange(true, std::memory_order_acq_rel);
}

void dispatchCompactionIfClaimed(bool claimed) {
    if (!claimed) return;
    if (!io().runAsync(asyncCompactTrampoline, nullptr)) {
        s_compactScheduled.store(false, std::memory_order_release);
    }
}

void appendJournalLineAsync(const char* line, size_t len) {
    if (!line || len == 0u || !io().mounted()) return;
    if (!io().appendAsync(kOutboxLogPath, reinterpret_cast<const uint8_t*>(line), len)) {
        OutboxLock lock;
        ++s_journalErrors;
    }
}

bool appendJournalBytesSync(const char* data, size_t len) {
    if (!data || len == 0u || !io().mounted()) return false;
    bool ok = false;
    if (io().appendSync) {
        ok = io().appendSync(kOutboxLogPath, reinterpret_cast<const uint8_t*>(data), len);
    } else {
        ok = io().appendAsync(kOutboxLogPath, reinterpret_cast<const uint8_t*>(data), len);
    }
    if (!ok) {
        OutboxLock lock;
        ++s_journalErrors;
    }
    return ok;
}

uint64_t currentRewriteGeneration() {
    OutboxLock lock;
    return s_rewriteGeneration;
}

bool replaySyncWriteIfRewritten(const char* data, size_t len, uint64_t genBefore) {
    if (!data || len == 0u) return false;
    for (unsigned retry = 0u; retry < 4u; ++retry) {
        uint64_t curGen = 0u;
        {
            OutboxLock lock;
            curGen = s_rewriteGeneration;
        }
        if (curGen == genBefore) return true;
        genBefore = curGen;
        if (!appendJournalBytesSync(data, len)) return false;
    }
    OutboxLock lock;
    return s_rewriteGeneration == genBefore;
}

// ── One-Time Boot Migrator for the 4 Legacy SD Stores ────────────────────────

struct LegacyFileList {
    static constexpr size_t kCap = 128u;
    char paths[kCap][144] = {};
    size_t count = 0u;
    void add(const char* p) {
        if (!p || !p[0] || count >= kCap) return;
        for (size_t i = 0; i < count; ++i) {
            if (eqIgnoreCase(paths[i], p)) return;
        }
        copySanitized(paths[count++], 144u, p);
    }
};

// Tiny zero-dependency JSON field extractors for legacy /upload_queue/manifest.json
const char* findJsonKey(const char* start, const char* end, const char* key) {
    char pat[48];
    const int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(pat)) return nullptr;
    const char* p = start;
    while (p < end) {
        const char* hit = strstr(p, pat);
        if (!hit || hit >= end) return nullptr;
        const char* cur = hit + n;
        while (cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\r' || *cur == '\n')) ++cur;
        if (cur < end && *cur == ':') {
            ++cur;
            while (cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\r' || *cur == '\n')) ++cur;
            return cur;
        }
        p = hit + 1;
    }
    return nullptr;
}

bool extractJsonString(const char* start, const char* end, const char* key, char* out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    const char* v = findJsonKey(start, end, key);
    if (!v || v >= end || *v != '"') return false;
    ++v;
    size_t pos = 0u;
    while (v < end && *v != '"') {
        char ch = *v++;
        if (ch == '\\' && v < end) ch = *v++;
        if (pos + 1u < cap) out[pos++] = ch;
    }
    out[pos] = '\0';
    return v < end && *v == '"';
}

bool extractJsonU32(const char* start, const char* end, const char* key, uint32_t& out) {
    const char* v = findJsonKey(start, end, key);
    if (!v || v >= end || *v < '0' || *v > '9') return false;
    uint32_t acc = 0u;
    while (v < end && *v >= '0' && *v <= '9') {
        acc = acc * 10u + static_cast<uint32_t>(*v - '0');
        ++v;
    }
    out = acc;
    return true;
}

bool extractJsonBool(const char* start, const char* end, const char* key, bool& out) {
    const char* v = findJsonKey(start, end, key);
    if (!v || v >= end) return false;
    if (static_cast<size_t>(end - v) >= 4u && strncmp(v, "true", 4) == 0) {
        out = true;
        return true;
    }
    if (static_cast<size_t>(end - v) >= 5u && strncmp(v, "false", 5) == 0) {
        out = false;
        return true;
    }
    return false;
}

uint32_t migrateLegacyManifest(LegacyFileList& toRemove) {
    static const char* const kCandidates[] = {
        "/upload_queue/manifest.json",
        "/upload_queue/manifest.json.tmp",
        "/upload_queue/manifest.json.bak",
    };
    const char* chosen = nullptr;
    for (const char* cand : kCandidates) {
        if (io().existsSync(cand)) {
            toRemove.add(cand);
            if (!chosen) chosen = cand;
        }
    }
    if (!chosen) return 0u;

    constexpr size_t kManifestCap = 16384u;
    char* raw = static_cast<char*>(outboxAlloc(kManifestCap));
    if (!raw) return 0u;
    const size_t bytes = io().readAllSync(chosen, raw, kManifestCap);
    raw[bytes < kManifestCap ? bytes : (kManifestCap - 1u)] = '\0';
    if (bytes == 0u) {
        outboxFree(raw);
        return 0u;
    }

    uint32_t imported = 0u;
    const char* docEnd = raw + bytes;
    uint32_t nextImg = 1u, nextAud = 1u;
    const bool hasImg = extractJsonU32(raw, docEnd, "nextImgId", nextImg);
    const bool hasAud = extractJsonU32(raw, docEnd, "nextAudId", nextAud);

    {
        OutboxLock lock;
        if (hasImg && nextImg > s_nextImgSeq) s_nextImgSeq = nextImg;
        if (hasAud && nextAud > s_nextAudSeq) s_nextAudSeq = nextAud;

        const char* itemsStart = findJsonKey(raw, docEnd, "items");
        if (itemsStart && *itemsStart == '[') {
            const char* cur = itemsStart + 1;
            while (cur < docEnd) {
                const char* objOpen = strchr(cur, '{');
                if (!objOpen || objOpen >= docEnd) break;
                const char* objClose = strchr(objOpen, '}');
                if (!objClose || objClose >= docEnd) break;

                char type[16] = {}, path[kPathCap] = {}, mime[kMimeCap] = {}, err[kErrorCap] = {};
                uint32_t created = 0u, captured = 0u, attempts = 0u, st = 0u;
                bool del = true;
                (void)extractJsonString(objOpen, objClose, "type", type, sizeof(type));
                (void)extractJsonString(objOpen, objClose, "path", path, sizeof(path));
                (void)extractJsonString(objOpen, objClose, "mime", mime, sizeof(mime));
                (void)extractJsonString(objOpen, objClose, "error", err, sizeof(err));
                (void)extractJsonU32(objOpen, objClose, "created", created);
                (void)extractJsonU32(objOpen, objClose, "capturedAtUnix", captured);
                (void)extractJsonU32(objOpen, objClose, "attempts", attempts);
                (void)extractJsonU32(objOpen, objClose, "status", st);
                (void)extractJsonBool(objOpen, objClose, "deleteAfterUpload", del);

                if (path[0] && type[0] && findIndexByPathUnlocked(path) < 0 && s_count < kMaxEntries) {
                    Entry& e = s_entries[s_count++];
                    e = Entry{};
                    e.id = s_nextId++;
                    if (strcmp(type, "video") == 0) {
                        e.kind              = Kind::Video;
                        e.endpoint          = Endpoint::VideoTusTwoStage;
                        e.deleteAfterUpload = false;
                    } else if (strcmp(type, "audio") == 0) {
                        e.kind              = del ? Kind::Audio : Kind::VoiceMemo;
                        e.endpoint          = Endpoint::ChatMultipart;
                        e.deleteAfterUpload = del;
                    } else {
                        e.kind              = Kind::Photo;
                        e.endpoint          = Endpoint::ChatMultipart;
                        e.deleteAfterUpload = del;
                    }
                    const bool legacyAccountErr =
                        (e.kind == Kind::Video && st == 3u &&
                         (strcmp(err, "Video account changed; requeue required") == 0 ||
                          strcmp(err, "Video account review required") == 0 ||
                          strcmp(err, "Video kept for previous account") == 0));
                    e.state          = (st == 3u && !legacyAccountErr) ? ItemState::Failed : ItemState::Pending;
                    e.attempts       = legacyAccountErr ? 0u : static_cast<uint8_t>(attempts > 255u ? 255u : attempts);
                    e.createdMs      = created;
                    e.capturedAtUnix = captured;
                    generateUuidV7Unlocked(e.clientMediaId, 0u);
                    copySanitized(e.dedupeKey, sizeof(e.dedupeKey), path);
                    copySanitized(e.path, sizeof(e.path), path);
                    copySanitized(e.mimeType, sizeof(e.mimeType), mime);
                    if (!legacyAccountErr) copySanitized(e.lastError, sizeof(e.lastError), err);
                    ++imported;
                }
                cur = objClose + 1;
            }
        }
    }

    outboxFree(raw);
    return imported;
}

uint32_t migrateLegacyPending(LegacyFileList& toRemove) {
    if (!io().listDirSync || !io().readBinarySync) return 0u;
    struct PendingRecord {
        uint32_t version, captured, bytes, modified;
        char path[96], type[8], mime[24], account[65];
        uint8_t owned, reserved[2];
        uint32_t crc;
    };
    static_assert(sizeof(PendingRecord) == 216u, "Legacy pending record size mismatch");

    auto* names = static_cast<LegacyFileList*>(outboxAlloc(sizeof(LegacyFileList)));
    if (!names) return 0u;
    (void)io().listDirSync("/upload_pending", [](const char* name, bool isDir, void* ctx) {
        if (isDir || !name || !name[0]) return;
        auto* list = static_cast<LegacyFileList*>(ctx);
        if (strstr(name, ".pending")) {
            char full[144];
            const int n = snprintf(full, sizeof(full), "/upload_pending/%s", name);
            if (n > 0 && static_cast<size_t>(n) < sizeof(full)) list->add(full);
        }
    }, names);

    uint32_t imported = 0u;
    for (size_t i = 0; i < names->count; ++i) {
        const char* p = names->paths[i];
        toRemove.add(p);
        const size_t len = strlen(p);
        if (len < 8u || strcmp(p + len - 8u, ".pending") != 0) continue;  // skip .tmp

        uint8_t raw[sizeof(PendingRecord) + 1u] = {};
        if (io().readBinarySync(p, raw, sizeof(raw)) != sizeof(PendingRecord)) continue;
        PendingRecord r{};
        memcpy(&r, raw, sizeof(r));
        const uint32_t expectedCrc = crc32Bytes(reinterpret_cast<const uint8_t*>(&r),
                                                offsetof(PendingRecord, crc));
        if (r.version != 1u || r.crc != expectedCrc || r.owned > 1u ||
            !memchr(r.path, 0, sizeof(r.path)) || !memchr(r.type, 0, sizeof(r.type)) ||
            !memchr(r.mime, 0, sizeof(r.mime)) || !memchr(r.account, 0, sizeof(r.account))) {
            continue;
        }
        if (!r.path[0]) continue;

        OutboxLock lock;
        const int existing = findIndexByPathUnlocked(r.path);
        if (existing >= 0) {
            Entry& e = s_entries[existing];
            if (!e.ownerAccountHash[0] && r.account[0]) {
                copySanitized(e.ownerAccountHash, sizeof(e.ownerAccountHash), r.account);
            }
            if (!e.capturedAtUnix && r.captured) e.capturedAtUnix = r.captured;
            if (!e.fileSize) e.fileSize = r.bytes;
            if (!e.fileModified) e.fileModified = r.modified;
            e.indexPending = true;
            ++imported;
        } else if (s_count < kMaxEntries) {
            Entry& e = s_entries[s_count++];
            e = Entry{};
            e.id = s_nextId++;
            if (strcmp(r.type, "video") == 0) {
                e.kind              = Kind::Video;
                e.endpoint          = Endpoint::VideoTusTwoStage;
                e.deleteAfterUpload = false;
            } else if (strcmp(r.type, "audio") == 0) {
                e.kind              = r.owned ? Kind::Audio : Kind::VoiceMemo;
                e.endpoint          = Endpoint::ChatMultipart;
                e.deleteAfterUpload = (r.owned != 0u);
            } else {
                e.kind              = Kind::Photo;
                e.endpoint          = Endpoint::ChatMultipart;
                e.deleteAfterUpload = (r.owned != 0u);
            }
            e.state          = ItemState::Pending;
            e.indexPending   = true;
            e.capturedAtUnix = r.captured;
            e.fileSize       = r.bytes;
            e.fileModified   = r.modified;
            generateUuidV7Unlocked(e.clientMediaId, 0u);
            copySanitized(e.ownerAccountHash, sizeof(e.ownerAccountHash), r.account);
            copySanitized(e.dedupeKey, sizeof(e.dedupeKey), r.path);
            copySanitized(e.path, sizeof(e.path), r.path);
            copySanitized(e.mimeType, sizeof(e.mimeType), r.mime);
            ++imported;
        }
    }

    outboxFree(names);
    return imported;
}

uint32_t getU32Le(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool unpackLegacyOvrStr(const uint8_t* bytes, size_t size, size_t& at, char* dst, size_t cap) {
    if (at + 2u > size) return false;
    const size_t n = bytes[at] | (size_t(bytes[at + 1u]) << 8);
    at += 2u;
    if (n >= cap || n > size - at || memchr(bytes + at, 0, n)) return false;
    memcpy(dst, bytes + at, n);
    dst[n] = '\0';
    at += n;
    return true;
}

bool decodeLegacyOvr1(const uint8_t* bytes, size_t size, VideoResumeData& out) {
    constexpr size_t kHeader = 16u;
    if (size < kHeader + 5u || size > 1536u || memcmp(bytes, "OVR1", 4) != 0) return false;
    if (getU32Le(bytes + 8u) != size) return false;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= (i >= 12u && i < 16u) ? 0u : bytes[i];
        for (unsigned bit = 0; bit < 8u; ++bit) crc = (crc >> 1u) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    if (~crc != getU32Le(bytes + 12u)) return false;

    out.sequence = getU32Le(bytes + 4u);
    size_t at = kHeader;
    out.mediaBytes = getU32Le(bytes + at);
    at += 4u;
    out.generation = bytes[at++];
    out.tusOffset  = 0u;
    if (!unpackLegacyOvrStr(bytes, size, at, out.mediaName, sizeof(out.mediaName)) ||
        !unpackLegacyOvrStr(bytes, size, at, out.sha256, sizeof(out.sha256)) ||
        !unpackLegacyOvrStr(bytes, size, at, out.backendBinding, sizeof(out.backendBinding)) ||
        !unpackLegacyOvrStr(bytes, size, at, out.session, sizeof(out.session)) ||
        !unpackLegacyOvrStr(bytes, size, at, out.endpoint, sizeof(out.endpoint)) ||
        !unpackLegacyOvrStr(bytes, size, at, out.location, sizeof(out.location)) ||
        at != size) {
        return false;
    }
    return true;
}

uint32_t migrateLegacyVideoResumes(LegacyFileList& toRemove) {
    if (!io().listDirSync || !io().readBinarySync) return 0u;
    auto* names = static_cast<LegacyFileList*>(outboxAlloc(sizeof(LegacyFileList)));
    if (!names) return 0u;

    (void)io().listDirSync("/upload_queue/video", [](const char* name, bool isDir, void* ctx) {
        if (isDir || !name || !name[0]) return;
        const size_t n = strlen(name);
        if (n >= 3u && name[n - 2u] == '.' && (name[n - 1u] == '0' || name[n - 1u] == '1')) {
            static_cast<LegacyFileList*>(ctx)->add(name);
        }
    }, names);

    uint8_t* raw = static_cast<uint8_t*>(outboxAlloc(1536u));
    auto* decoded = static_cast<VideoResumeData*>(outboxAlloc(sizeof(VideoResumeData)));
    if (!raw || !decoded) {
        outboxFree(raw);
        outboxFree(decoded);
        outboxFree(names);
        return 0u;
    }

    uint32_t imported = 0u;
    for (size_t i = 0; i < names->count; ++i) {
        const char* base = names->paths[i];
        char full[176];
        snprintf(full, sizeof(full), "/upload_queue/video/%s", base);
        toRemove.add(full);

        const size_t blen = strlen(base);
        char queueId[kQueueIdCap] = {};
        if (blen <= 2u || blen - 2u >= sizeof(queueId)) continue;
        memcpy(queueId, base, blen - 2u);
        queueId[blen - 2u] = '\0';

        const size_t got = io().readBinarySync(full, raw, 1536u);
        if (got == 0u) continue;
        *decoded = VideoResumeData{};
        if (!decodeLegacyOvr1(raw, got, *decoded)) continue;
        copySanitized(decoded->queueId, sizeof(decoded->queueId), queueId);

        OutboxLock lock;
        const int existing = findVideoResumeIndexUnlocked(queueId);
        if (existing >= 0) {
            const uint32_t diff = decoded->sequence - s_videoResumes[existing].sequence;
            if (diff > 0u && diff < 0x80000000u) {
                s_videoResumes[existing] = *decoded;
            }
        } else if (s_videoResumeCount < kMaxVideoResumes) {
            s_videoResumes[s_videoResumeCount++] = *decoded;
            ++imported;
        }

        // Propagate owner binding & size to matching active outbox video entry if present
        char vidPath[kPathCap];
        snprintf(vidPath, sizeof(vidPath), "/videos/%s", queueId);
        const int eIdx = findIndexByPathUnlocked(vidPath);
        if (eIdx >= 0) {
            if (!s_entries[eIdx].ownerAccountHash[0] && decoded->backendBinding[0]) {
                copySanitized(s_entries[eIdx].ownerAccountHash,
                              sizeof(s_entries[eIdx].ownerAccountHash), decoded->backendBinding);
            }
            if (!s_entries[eIdx].fileSize && decoded->mediaBytes) {
                s_entries[eIdx].fileSize = decoded->mediaBytes;
            }
        }
    }

    outboxFree(raw);
    outboxFree(decoded);
    outboxFree(names);
    return imported;
}

}  // namespace

// ── Test & Diagnostics Helpers ───────────────────────────────────────────────

void setIoBackendForTest(const IoBackend* backend) {
    s_ioBackend.store(backend ? backend : &kDefaultBackend, std::memory_order_release);
}

bool wipeForFactoryReset() {
    resetForTest();
    bool ok = true;
    if (io().removeSync) {
        for (const char* path : {kOutboxLogPath, kOutboxBakPath, kOutboxTmpPath}) {
            if (io().existsSync && !io().existsSync(path)) continue;
            ok = io().removeSync(path) && ok;
        }
    } else {
        ok = false;
    }
    return init() && ok;
}

void resetForTest() {
    OutboxLock lock;
    if (s_entries) {
        outboxFree(s_entries);
        s_entries = nullptr;
    }
    if (s_receipts) {
        for (size_t i = 0; i < s_receiptCount; ++i) {
            freeReceiptSlotArrays(s_receipts[i]);
        }
        outboxFree(s_receipts);
        s_receipts = nullptr;
    }
    if (s_videoResumes) {
        outboxFree(s_videoResumes);
        s_videoResumes = nullptr;
    }
    s_count                  = 0u;
    s_receiptCount           = 0u;
    s_videoResumeCount       = 0u;
    s_nextId                 = 1u;
    s_nextImgSeq             = 1u;
    s_nextAudSeq             = 1u;
    s_initialized            = false;
    s_loadHealthy            = false;
    s_legacyMigrated         = false;
    s_deliveredSinceBoot     = 0u;
    s_replayedAtBoot         = 0u;
    s_migratedLegacyCount    = 0u;
    s_journalOpsSinceCompact = 0u;
    s_compactions            = 0u;
    s_journalErrors          = 0u;
    s_lastUuidTsMs           = 0u;
    s_lastUuidSeq            = 0u;
    s_compactScheduled.store(false, std::memory_order_release);
}

// ── RFC-9562 UUIDv7 Public Helpers ───────────────────────────────────────────

void generateUuidV7(char out[kUuidCap], uint64_t nowMsOverride) {
    if (!out) return;
    OutboxLock lock;
    generateUuidV7Unlocked(out, nowMsOverride);
}

bool isValidUuidV7(const char* uuid) {
    if (!uuid || strlen(uuid) != 36u) return false;
    for (size_t i = 0; i < 36u; ++i) {
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (uuid[i] != '-') return false;
        } else if (!isLowerHex(uuid[i])) {
            return false;
        }
    }
    if (uuid[14] != '7') return false;
    const char v = uuid[19];
    return v == '8' || v == '9' || v == 'a' || v == 'b';
}

uint64_t uuidV7TimestampMs(const char* uuid) {
    if (!isValidUuidV7(uuid)) return 0u;
    uint64_t ts = 0u;
    static const size_t kIdx[12] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 9u, 10u, 11u, 12u};
    for (size_t i = 0; i < 12u; ++i) {
        const char c = uuid[kIdx[i]];
        const uint64_t nib = (c >= '0' && c <= '9') ? static_cast<uint64_t>(c - '0')
                                                    : static_cast<uint64_t>(c - 'a' + 10);
        ts = (ts << 4) | nib;
    }
    return ts;
}

Endpoint defaultEndpointFor(Kind kind) {
    switch (kind) {
        case Kind::Photo:
        case Kind::Audio:
        case Kind::VoiceMemo:
            return Endpoint::ChatMultipart;
        case Kind::Video:
            return Endpoint::VideoTusTwoStage;
        case Kind::Telemetry:
            return Endpoint::DeviceEvents;
    }
    return Endpoint::ChatMultipart;
}

const char* kindName(Kind kind) {
    switch (kind) {
        case Kind::Photo:     return "photo";
        case Kind::Audio:     return "audio";
        case Kind::Video:     return "video";
        case Kind::Telemetry: return "telemetry";
        case Kind::VoiceMemo: return "voice_memo";
    }
    return "unknown";
}

const char* endpointName(Endpoint endpoint) {
    switch (endpoint) {
        case Endpoint::ChatMultipart:    return "/api/chat";
        case Endpoint::VideoTusTwoStage: return "/api/device/video/uploads+tus";
        case Endpoint::DeviceLogs:       return "/api/device/logs";
        case Endpoint::DeviceCrashes:    return "/api/device/crashes";
        case Endpoint::DeviceEvents:     return "/api/device/events";
    }
    return "unknown";
}

// ── Init, Boot Replay & One-Time Legacy Migration ────────────────────────────

uint32_t migrateLegacyStores() {
    if (!io().mounted()) return 0u;
    {
        OutboxLock lock;
        if (s_legacyMigrated) return 0u;
        if (!ensureAllocatedUnlocked()) return 0u;
    }

    auto* toRemove = static_cast<LegacyFileList*>(outboxAlloc(sizeof(LegacyFileList)));
    if (!toRemove) return 0u;

    uint32_t total = 0u;
    total += migrateLegacyManifest(*toRemove);
    total += migrateLegacyPending(*toRemove);
    total += migrateLegacyVideoResumes(*toRemove);

    if (total == 0u && toRemove->count == 0u) {
        OutboxLock lock;
        s_legacyMigrated = true;
        outboxFree(toRemove);
        return 0u;
    }

    {
        OutboxLock lock;
        s_legacyMigrated = true;
        s_migratedLegacyCount += total;
    }

    // Power-cut safety: durably commit compacted /kami/outbox.log BEFORE deleting legacy files.
    if (compactSync(4000u)) {
        if (io().removeSync) {
            for (size_t i = 0; i < toRemove->count; ++i) {
                (void)io().removeSync(toRemove->paths[i]);
            }
        }
    } else {
        OutboxLock lock;
        s_legacyMigrated = false;
    }

    outboxFree(toRemove);
    return total;
}

bool init() {
    {
        OutboxLock lock;
        if (s_initialized) return true;
        if (!ensureAllocatedUnlocked()) return false;
        s_count                  = 0u;
        for (size_t i = 0; i < s_receiptCount; ++i) freeReceiptSlotArrays(s_receipts[i]);
        s_receiptCount           = 0u;
        s_videoResumeCount       = 0u;
        s_nextId                 = 1u;
        s_nextImgSeq             = 1u;
        s_nextAudSeq             = 1u;
        s_loadHealthy            = false;
        s_legacyMigrated         = false;
        s_deliveredSinceBoot     = 0u;
        s_replayedAtBoot         = 0u;
        s_migratedLegacyCount    = 0u;
        s_journalOpsSinceCompact = 0u;
        s_compactions            = 0u;
        s_journalErrors          = 0u;
    }

    if (!io().mounted()) {
        OutboxLock lock;
        s_initialized = true;
        s_loadHealthy = false;
        return true;
    }

    (void)io().ensureDirSync(kOutboxDir);
    (void)io().promoteBackupSync(kOutboxBakPath, kOutboxLogPath);

    bool needsCompact = false;
    bool healthy = true;
    if (io().existsSync(kOutboxLogPath)) {
        char* raw = static_cast<char*>(outboxAlloc(kJournalReadMaxBytes));
        if (!raw) {
            healthy = false;
        } else {
            const size_t bytes = io().readAllSync(kOutboxLogPath, raw, kJournalReadMaxBytes);
            raw[bytes < kJournalReadMaxBytes ? bytes : (kJournalReadMaxBytes - 1u)] = '\0';

            OutboxLock lock;
            char* cursor = raw;
            while (cursor && *cursor) {
                char* nl = strchr(cursor, '\n');
                if (!nl) {
                    ++s_journalErrors;
                    needsCompact = true;
                    break;
                }
                *nl = '\0';
                if (!replayLineUnlocked(cursor, needsCompact)) {
                    ++s_journalErrors;
                    needsCompact = true;
                }
                cursor = nl + 1;
            }
            s_replayedAtBoot = static_cast<uint32_t>(s_count);
            outboxFree(raw);
        }
    }

    {
        OutboxLock lock;
        s_initialized = true;
        s_loadHealthy = healthy;
    }

    if (healthy) {
        const uint32_t migrated = migrateLegacyStores();
        if (migrated == 0u && needsCompact) {
            (void)compactSync(3000u);
        }
    }

#if defined(ESP_PLATFORM) || defined(ARDUINO)
    const Status st = status();
    Serial.printf("[outbox] initialized path=%s v%lu replayed=%lu migrated=%lu pending=%lu "
                  "failed=%lu receipts=%lu videoResumes=%lu errors=%lu\n",
                  kOutboxLogPath, (unsigned long)st.schemaVersion,
                  (unsigned long)st.replayedAtBoot, (unsigned long)st.migratedLegacyCount,
                  (unsigned long)st.pending, (unsigned long)st.failed,
                  (unsigned long)st.receiptCount, (unsigned long)st.videoResumeCount,
                  (unsigned long)st.journalErrors);
#endif
    return true;
}

bool initialized() {
    OutboxLock lock;
    return s_initialized;
}

bool storageHealthy() {
    if (!io().mounted()) return false;
    OutboxLock lock;
    return s_initialized && s_loadHealthy;
}

// ── Queue Mutations ──────────────────────────────────────────────────────────

bool enqueue(const EnqueueRequest& req, uint32_t* outId) {
    if (!req.path || !req.path[0]) return false;
    if (!initialized()) (void)init();

    const char* rawKey = (req.dedupeKey && req.dedupeKey[0]) ? req.dedupeKey : req.path;
    char cleanKey[kDedupeKeyCap];
    copySanitized(cleanKey, sizeof(cleanKey), rawKey);
    if (!cleanKey[0]) return false;

    PsramBuf<char> lineBuf(kLineCap);
    if (!lineBuf) return false;
    char* const line = lineBuf.get();
    size_t lineLen = 0u;
    uint32_t assignedId = 0u;
    bool shouldAppend = false;

    if (req.syncPersist) {
        // Sync durability path: format first without mutating RAM; commit RAM only after appendSync succeeds.
        PsramBuf<Entry> candidateBuf(1u);
        if (!candidateBuf) return false;
        Entry& candidate = *candidateBuf.get();
        candidate = Entry{};
        bool alreadyActive = false;
        int existingIdx = -1;
        uint64_t genBefore = 0u;
        {
            OutboxLock lock;
            if (!ensureAllocatedUnlocked()) return false;
            genBefore = s_rewriteGeneration;
            existingIdx = findIndexByDedupeUnlocked(cleanKey);
            if (existingIdx >= 0) {
                candidate = s_entries[existingIdx];
                if (candidate.state != ItemState::Failed &&
                    (!req.indexPending || candidate.indexPending) &&
                    (!req.ownerAccountHash || !req.ownerAccountHash[0] || candidate.ownerAccountHash[0])) {
                    alreadyActive = true;
                    assignedId    = candidate.id;
                } else {
                    if (candidate.state == ItemState::Failed) {
                        candidate.state          = ItemState::Pending;
                        candidate.attempts       = 0u;
                        candidate.nextEligibleMs = 0u;
                        candidate.lastError[0]   = '\0';
                    }
                    if (req.indexPending) candidate.indexPending = true;
                    if (req.fileSize) candidate.fileSize = req.fileSize;
                    if (req.fileModified) candidate.fileModified = req.fileModified;
                    if (req.capturedAtUnix && !candidate.capturedAtUnix) candidate.capturedAtUnix = req.capturedAtUnix;
                    if (req.ownerAccountHash && req.ownerAccountHash[0] && !candidate.ownerAccountHash[0]) {
                        copySanitized(candidate.ownerAccountHash, sizeof(candidate.ownerAccountHash), req.ownerAccountHash);
                    }
                    assignedId = candidate.id;
                    lineLen    = formatAddLine(candidate, line, kLineCap);
                }
            } else {
                if (s_count >= kMaxEntries) return false;
                candidate.id                = s_nextId;
                candidate.kind              = req.kind;
                candidate.endpoint          = req.endpoint;
                candidate.state             = ItemState::Pending;
                candidate.attempts          = 0u;
                candidate.deleteAfterUpload = req.deleteAfterUpload;
                candidate.indexPending      = req.indexPending;
                candidate.createdMs         = req.createdMs ? req.createdMs : io().nowMs();
                candidate.capturedAtUnix    = req.capturedAtUnix;
                candidate.fileSize          = req.fileSize;
                candidate.fileModified      = req.fileModified;
                candidate.tusOffset         = req.tusOffset;
                if (isValidUuidV7(req.clientMediaId)) {
                    copySanitized(candidate.clientMediaId, sizeof(candidate.clientMediaId), req.clientMediaId);
                } else {
                    generateUuidV7Unlocked(candidate.clientMediaId, 0u);
                }
                copySanitized(candidate.ownerAccountHash, sizeof(candidate.ownerAccountHash),
                              req.ownerAccountHash ? req.ownerAccountHash : "");
                copySanitized(candidate.dedupeKey, sizeof(candidate.dedupeKey), cleanKey);
                copySanitized(candidate.path, sizeof(candidate.path), req.path);
                copySanitized(candidate.mimeType, sizeof(candidate.mimeType), req.mimeType ? req.mimeType : "");
                assignedId = candidate.id;
                lineLen    = formatAddLine(candidate, line, kLineCap);
            }
        }
        if (alreadyActive) {
            if (outId) *outId = assignedId;
            return true;
        }
        if (lineLen == 0u || !appendJournalBytesSync(line, lineLen)) return false;

        bool doCompact = false;
        bool needIdFix = false;
        {
            OutboxLock lock;
            const int curIdx = findIndexByDedupeUnlocked(cleanKey);
            if (curIdx >= 0) {
                s_entries[curIdx] = candidate;
            } else {
                if (s_count >= kMaxEntries) return false;
                if (findIndexByIdUnlocked(candidate.id) >= 0) {
                    candidate.id = s_nextId++;
                    assignedId = candidate.id;
                    needIdFix = true;
                }
                if (candidate.id >= s_nextId) s_nextId = candidate.id + 1u;
                s_entries[s_count++] = candidate;
            }
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
        if (needIdFix) {
            lineLen = formatAddLine(candidate, line, kLineCap);
            genBefore = currentRewriteGeneration();
            if (lineLen == 0u || !appendJournalBytesSync(line, lineLen)) return false;
        }
        if (!replaySyncWriteIfRewritten(line, lineLen, genBefore)) return false;
        dispatchCompactionIfClaimed(doCompact);
        if (outId) *outId = assignedId;
        return true;
    }

    bool doCompact = false;
    {
        OutboxLock lock;
        if (!ensureAllocatedUnlocked()) return false;

        // Idempotent deduplication: never insert a duplicate active entry; preserve UUIDv7!
        const int existing = findIndexByDedupeUnlocked(cleanKey);
        if (existing >= 0) {
            Entry& e = s_entries[existing];
            if (e.state != ItemState::Failed) {
                bool updatedMeta = false;
                if (req.ownerAccountHash && req.ownerAccountHash[0] && !e.ownerAccountHash[0]) {
                    copySanitized(e.ownerAccountHash, sizeof(e.ownerAccountHash), req.ownerAccountHash);
                    updatedMeta = true;
                }
                if (req.capturedAtUnix && !e.capturedAtUnix) {
                    e.capturedAtUnix = req.capturedAtUnix;
                    updatedMeta = true;
                }
                if (req.fileSize && !e.fileSize) {
                    e.fileSize = req.fileSize;
                    updatedMeta = true;
                }
                if (req.fileModified && !e.fileModified) {
                    e.fileModified = req.fileModified;
                    updatedMeta = true;
                }
                if (outId) *outId = e.id;
                if (!updatedMeta) return true;
                assignedId   = e.id;
                lineLen      = formatAddLine(e, line, kLineCap);
                shouldAppend = (lineLen > 0u);
                ++s_journalOpsSinceCompact;
                doCompact = claimCompactionUnlocked();
            } else {
                // Re-activating a previously failed entry preserves its immutable UUIDv7!
                e.state          = ItemState::Pending;
                e.attempts       = 0u;
                e.nextEligibleMs = 0u;
                e.lastError[0]   = '\0';
                assignedId       = e.id;
                lineLen          = formatAddLine(e, line, kLineCap);
                shouldAppend     = (lineLen > 0u);
                ++s_journalOpsSinceCompact;
                doCompact = claimCompactionUnlocked();
            }
        } else {
            if (s_count >= kMaxEntries) return false;
            Entry& e = s_entries[s_count++];
            e = Entry{};
            e.id                = s_nextId++;
            e.kind              = req.kind;
            e.endpoint          = req.endpoint;
            e.state             = ItemState::Pending;
            e.attempts          = 0u;
            e.deleteAfterUpload = req.deleteAfterUpload;
            e.indexPending      = req.indexPending;
            e.createdMs         = req.createdMs ? req.createdMs : io().nowMs();
            e.capturedAtUnix    = req.capturedAtUnix;
            e.nextEligibleMs    = 0u;
            e.fileSize          = req.fileSize;
            e.fileModified      = req.fileModified;
            e.tusOffset         = req.tusOffset;
            if (isValidUuidV7(req.clientMediaId)) {
                copySanitized(e.clientMediaId, sizeof(e.clientMediaId), req.clientMediaId);
            } else {
                generateUuidV7Unlocked(e.clientMediaId, 0u);
            }
            copySanitized(e.ownerAccountHash, sizeof(e.ownerAccountHash),
                          req.ownerAccountHash ? req.ownerAccountHash : "");
            copySanitized(e.dedupeKey, sizeof(e.dedupeKey), cleanKey);
            copySanitized(e.path, sizeof(e.path), req.path);
            copySanitized(e.mimeType, sizeof(e.mimeType), req.mimeType ? req.mimeType : "");
            assignedId   = e.id;
            lineLen      = formatAddLine(e, line, kLineCap);
            shouldAppend = (lineLen > 0u);
            ++s_stateEpoch;
        }
    }

    if (outId) *outId = assignedId;
    if (shouldAppend) appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool mirrorUploadEnqueue(const char* type, const char* filePath, const char* mimeType,
                         bool deleteAfterUpload, uint32_t capturedAtUnix,
                         uint32_t* outId, const char* ownerAccountHash, bool syncPersist) {
    if (!type || !filePath || !filePath[0]) return false;
    EnqueueRequest req{};
    if (strcmp(type, "video") == 0) {
        req.kind     = Kind::Video;
        req.endpoint = Endpoint::VideoTusTwoStage;
    } else if (strcmp(type, "audio") == 0) {
        req.kind     = deleteAfterUpload ? Kind::Audio : Kind::VoiceMemo;
        req.endpoint = Endpoint::ChatMultipart;
    } else {
        req.kind     = Kind::Photo;
        req.endpoint = Endpoint::ChatMultipart;
    }
    req.dedupeKey         = filePath;
    req.path              = filePath;
    req.mimeType          = mimeType ? mimeType : "";
    req.deleteAfterUpload = deleteAfterUpload;
    req.capturedAtUnix    = capturedAtUnix;
    req.ownerAccountHash  = ownerAccountHash;
    req.syncPersist       = syncPersist;
    return enqueue(req, outId);
}

bool peekNext(Entry& out, uint32_t nowMs) {
    OutboxLock lock;
    if (!s_entries || s_count == 0u) return false;
    const uint32_t now = nowMs ? nowMs : io().nowMs();
    for (size_t i = 0; i < s_count; ++i) {
        const Entry& e = s_entries[i];
        if (e.state != ItemState::Pending) continue;
        if (e.nextEligibleMs != 0u && static_cast<int32_t>(now - e.nextEligibleMs) < 0) {
            continue;
        }
        out = e;
        return true;
    }
    return false;
}

bool findById(uint32_t id, Entry& out) {
    OutboxLock lock;
    const int idx = findIndexByIdUnlocked(id);
    if (idx < 0) return false;
    out = s_entries[idx];
    return true;
}

bool findByPath(const char* path, Entry& out) {
    OutboxLock lock;
    const int idx = findIndexByPathUnlocked(path);
    if (idx < 0) return false;
    out = s_entries[idx];
    return true;
}

bool getClientMediaIdByPath(const char* path, char* out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    OutboxLock lock;
    const int idx = findIndexByPathUnlocked(path);
    if (idx < 0 || !s_entries[idx].clientMediaId[0]) return false;
    copySanitized(out, cap, s_entries[idx].clientMediaId);
    return out[0] != '\0';
}

size_t listEntries(Entry* out, size_t maxCount) {
    if (!out || maxCount == 0u) return 0u;
    OutboxLock lock;
    if (!s_entries) return 0u;
    const size_t n = s_count < maxCount ? s_count : maxCount;
    for (size_t i = 0; i < n; ++i) out[i] = s_entries[i];
    return n;
}

bool markInFlight(uint32_t id) {
    OutboxLock lock;
    const int idx = findIndexByIdUnlocked(id);
    if (idx < 0) return false;
    s_entries[idx].state         = ItemState::InFlight;
    s_entries[idx].lastAttemptMs = io().nowMs();
    return true;
}

bool markInFlightByPath(const char* path) {
    OutboxLock lock;
    const int idx = findIndexByPathUnlocked(path);
    if (idx < 0) return false;
    s_entries[idx].state         = ItemState::InFlight;
    s_entries[idx].lastAttemptMs = io().nowMs();
    return true;
}

bool clearInFlightByPath(const char* path) {
    OutboxLock lock;
    const int idx = findIndexByPathUnlocked(path);
    if (idx < 0) return false;
    if (s_entries[idx].state == ItemState::InFlight) {
        s_entries[idx].state = ItemState::Pending;
    }
    return true;
}

bool markDone(uint32_t id) {
    char line[64];
    size_t lineLen = 0u;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByIdUnlocked(id);
        if (idx < 0) return false;
        removeAtUnlocked(static_cast<size_t>(idx));
        ++s_deliveredSinceBoot;
        ++s_journalOpsSinceCompact;
        lineLen = formatSimpleLine('D', id, line, sizeof(line));
        doCompact = claimCompactionUnlocked();
    }
    appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool markDoneByPath(const char* path) {
    uint32_t id = 0u;
    {
        OutboxLock lock;
        const int idx = findIndexByPathUnlocked(path);
        if (idx < 0) return false;
        id = s_entries[idx].id;
    }
    return markDone(id);
}

bool markRetry(uint32_t id, uint32_t backoffMs, const char* error) {
    char line[192];
    size_t lineLen = 0u;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByIdUnlocked(id);
        if (idx < 0) return false;
        Entry& e = s_entries[idx];
        e.state = ItemState::Pending;
        if (e.attempts < 255u) ++e.attempts;
        const uint32_t now = io().nowMs();
        e.lastAttemptMs  = now;
        e.nextEligibleMs = backoffMs > 0u ? (now + backoffMs) : 0u;
        copySanitized(e.lastError, sizeof(e.lastError), error ? error : "");
        ++s_journalOpsSinceCompact;
        lineLen = formatRetryLine(e.id, e.attempts, backoffMs, e.lastError, line, sizeof(line));
        doCompact = claimCompactionUnlocked();
    }
    appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool markRetryByPath(const char* path, uint32_t backoffMs, const char* error) {
    uint32_t id = 0u;
    {
        OutboxLock lock;
        const int idx = findIndexByPathUnlocked(path);
        if (idx < 0) return false;
        id = s_entries[idx].id;
    }
    return markRetry(id, backoffMs, error);
}

bool markFailed(uint32_t id, const char* error) {
    char line[192];
    size_t lineLen = 0u;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByIdUnlocked(id);
        if (idx < 0) return false;
        Entry& e = s_entries[idx];
        e.state = ItemState::Failed;
        copySanitized(e.lastError, sizeof(e.lastError), error ? error : "");
        ++s_journalOpsSinceCompact;
        lineLen = formatFailLine(e.id, e.attempts, e.lastError, line, sizeof(line));
        doCompact = claimCompactionUnlocked();
    }
    appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool markFailedByPath(const char* path, const char* error) {
    uint32_t id = 0u;
    {
        OutboxLock lock;
        const int idx = findIndexByPathUnlocked(path);
        if (idx < 0) return false;
        id = s_entries[idx].id;
    }
    return markFailed(id, error);
}

bool updateTusOffset(const char* path, uint32_t tusOffset, bool sync) {
    if (!path || !path[0]) return false;
    char line[64];
    size_t lineLen = 0u;
    uint32_t id = 0u;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByPathUnlocked(path);
        if (idx < 0) return false;
        id = s_entries[idx].id;
        if (s_entries[idx].tusOffset == tusOffset) return true;
        lineLen = formatTwoU32Line('T', id, tusOffset, line, sizeof(line));
        if (!sync) {
            s_entries[idx].tusOffset = tusOffset;
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
    }
    if (lineLen == 0u) return false;
    if (sync) {
        if (!appendJournalBytesSync(line, lineLen)) return false;
        {
            OutboxLock lock;
            const int idx = findIndexByIdUnlocked(id);
            if (idx >= 0) s_entries[idx].tusOffset = tusOffset;
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
        dispatchCompactionIfClaimed(doCompact);
        return true;
    }
    appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool resetEntryRetryByPath(const char* path, bool sync) {
    if (!path || !path[0]) return false;
    char line[64];
    size_t lineLen = 0u;
    uint32_t id = 0u;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByPathUnlocked(path);
        if (idx < 0) return false;
        id = s_entries[idx].id;
        lineLen = formatSimpleLine('P', id, line, sizeof(line));
        if (!sync) {
            s_entries[idx].state          = ItemState::Pending;
            s_entries[idx].attempts       = 0u;
            s_entries[idx].nextEligibleMs = 0u;
            s_entries[idx].lastError[0]   = '\0';
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
    }
    if (lineLen == 0u) return false;
    if (sync) {
        if (!appendJournalBytesSync(line, lineLen)) return false;
        {
            OutboxLock lock;
            const int idx = findIndexByIdUnlocked(id);
            if (idx >= 0) {
                s_entries[idx].state          = ItemState::Pending;
                s_entries[idx].attempts       = 0u;
                s_entries[idx].nextEligibleMs = 0u;
                s_entries[idx].lastError[0]   = '\0';
            }
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
        dispatchCompactionIfClaimed(doCompact);
        return true;
    }
    appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool resetAllRetries(bool sync) {
    char line[64];
    const size_t lineLen = formatSimpleLine('X', 0u, line, sizeof(line));
    if (lineLen == 0u) return false;
    if (sync) {
        if (!appendJournalBytesSync(line, lineLen)) return false;
    }
    bool doCompact = false;
    {
        OutboxLock lock;
        for (size_t i = 0; i < s_count; ++i) {
            s_entries[i].attempts       = 0u;
            s_entries[i].nextEligibleMs = 0u;
            s_entries[i].lastError[0]   = '\0';
            if (s_entries[i].state == ItemState::Failed) s_entries[i].state = ItemState::Pending;
        }
        ++s_journalOpsSinceCompact;
        doCompact = claimCompactionUnlocked();
    }
    if (!sync) appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool rotateToBackByPath(const char* path, bool sync) {
    if (!path || !path[0]) return false;
    char line[64];
    size_t lineLen = 0u;
    uint32_t id = 0u;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByPathUnlocked(path);
        if (idx < 0) return false;
        id = s_entries[idx].id;
        lineLen = formatSimpleLine('Q', id, line, sizeof(line));
        if (!sync && static_cast<size_t>(idx) + 1u < s_count) {
            Entry tmp = s_entries[idx];
            memmove(&s_entries[idx], &s_entries[idx + 1u],
                    (s_count - static_cast<size_t>(idx) - 1u) * sizeof(Entry));
            s_entries[s_count - 1u] = tmp;
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
    }
    if (lineLen == 0u) return false;
    if (sync) {
        if (!appendJournalBytesSync(line, lineLen)) return false;
        {
            OutboxLock lock;
            const int idx = findIndexByIdUnlocked(id);
            if (idx >= 0 && static_cast<size_t>(idx) + 1u < s_count) {
                Entry tmp = s_entries[idx];
                memmove(&s_entries[idx], &s_entries[idx + 1u],
                        (s_count - static_cast<size_t>(idx) - 1u) * sizeof(Entry));
                s_entries[s_count - 1u] = tmp;
            }
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
        dispatchCompactionIfClaimed(doCompact);
        return true;
    }
    appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool cancel(uint32_t id) {
    char line[64];
    size_t lineLen = 0u;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByIdUnlocked(id);
        if (idx < 0) return false;
        removeAtUnlocked(static_cast<size_t>(idx));
        ++s_journalOpsSinceCompact;
        lineLen = formatSimpleLine('C', id, line, sizeof(line));
        doCompact = claimCompactionUnlocked();
    }
    appendJournalLineAsync(line, lineLen);
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool cancelByPath(const char* path) {
    uint32_t id = 0u;
    {
        OutboxLock lock;
        const int idx = findIndexByPathUnlocked(path);
        if (idx < 0) return false;
        id = s_entries[idx].id;
    }
    return cancel(id);
}

size_t cancelSubtree(const char* pathPrefix) {
    if (!pathPrefix || !pathPrefix[0]) return 0u;
    size_t removed = 0u;
    bool triggerCompact = false;
    {
        OutboxLock lock;
        if (!s_entries) return 0u;
        for (size_t i = s_count; i > 0u; --i) {
            const size_t idx = i - 1u;
            if (withinPrefix(s_entries[idx].path, pathPrefix)) {
                removeAtUnlocked(idx);
                ++removed;
                ++s_journalOpsSinceCompact;
            }
        }
        if (removed > 0u) {
            ++s_stateEpoch;
            triggerCompact = true;
        }
    }
    if (triggerCompact) {
        if (!s_compactScheduled.exchange(true, std::memory_order_acq_rel)) {
            if (!io().runAsync(asyncCompactTrampoline, nullptr)) {
                s_compactScheduled.store(false, std::memory_order_release);
            }
        }
    }
    return removed;
}

size_t cancelAllPending() {
    size_t removed = 0u;
    bool triggerCompact = false;
    {
        OutboxLock lock;
        if (!s_entries) return 0u;
        for (size_t i = s_count; i > 0u; --i) {
            const size_t idx = i - 1u;
            if (s_entries[idx].state == ItemState::Pending) {
                removeAtUnlocked(idx);
                ++removed;
                ++s_journalOpsSinceCompact;
            }
        }
        if (removed > 0u) {
            ++s_stateEpoch;
            triggerCompact = true;
        }
    }
    if (triggerCompact) {
        if (!s_compactScheduled.exchange(true, std::memory_order_acq_rel)) {
            if (!io().runAsync(asyncCompactTrampoline, nullptr)) {
                s_compactScheduled.store(false, std::memory_order_release);
            }
        }
    }
    return removed;
}

// ── Durable Working Queue Snapshot Sync ──────────────────────────────────────

bool syncWorkingQueue(uint32_t nextImgSeq, uint32_t nextAudSeq,
                      const QueueSyncItem* items, size_t count) {
    if (nextImgSeq == 0u || nextAudSeq == 0u) return false;
    if (count > 0u && !items) return false;
    if (!initialized()) (void)init();
    if (!storageHealthy()) return false;

    // Build proposed entry array + serialized snapshot in PSRAM (zero stack/DRAM bloat).
    auto* nextEntries = static_cast<Entry*>(outboxAlloc(sizeof(Entry) * kMaxEntries));
    char* buf = static_cast<char*>(outboxAlloc(kCompactBufBytes));
    bool* matchedExisting = static_cast<bool*>(outboxAlloc(sizeof(bool) * kMaxEntries));
    if (!nextEntries || !buf || !matchedExisting) {
        outboxFree(nextEntries);
        outboxFree(buf);
        outboxFree(matchedExisting);
        return false;
    }

    struct SyncCtx {
        uint32_t nextImgSeq;
        uint32_t nextAudSeq;
        const QueueSyncItem* items;
        size_t count;
        Entry* nextEntries;
        char* buf;
        bool* matchedExisting;
    } ctx{nextImgSeq, nextAudSeq, items, count, nextEntries, buf, matchedExisting};

    auto performSync = [](void* raw) -> bool {
        auto& c = *static_cast<SyncCtx*>(raw);
        bool ok = false;
        bool recheckCompact = false;
        bool committed = false;
        {
            IoWriteLock ioLock;
            for (unsigned attempt = 0u; attempt < 8u; ++attempt) {
            size_t nextCount = 0u;
            uint32_t nextIdCandidate = 1u;
            uint64_t snapshotEpoch = 0u;
            uint32_t snapshotOps = 0u;
            size_t pos = 0u;
            bool overflow = false;

            auto advance = [&](size_t n) -> bool {
                if (n == 0u || pos + n >= kCompactBufBytes) {
                    overflow = true;
                    return false;
                }
                pos += n;
                return true;
            };

            {
                OutboxLock lock;
                if (!ensureAllocatedUnlocked()) return false;
                snapshotEpoch = s_stateEpoch;
                snapshotOps = s_journalOpsSinceCompact;
                nextIdCandidate = s_nextId;
                memset(c.matchedExisting, 0, sizeof(bool) * kMaxEntries);

                // 1) Emit working queue items in exact queue order, preserving immutable UUIDv7 & metadata.
                //    Construct directly inside PSRAM nextEntries[] to keep stack usage minimal.
                for (size_t i = 0; i < c.count && nextCount < kMaxEntries; ++i) {
                    const QueueSyncItem& src = c.items[i];
                    if (!src.filePath[0]) continue;

                    const int existing = findIndexByPathUnlocked(src.filePath);
                    Entry& e = c.nextEntries[nextCount++];
                    e = Entry{};
                    if (existing >= 0) {
                        c.matchedExisting[existing] = true;
                        e = s_entries[existing];
                    } else {
                        e.id = nextIdCandidate++;
                        generateUuidV7Unlocked(e.clientMediaId, 0u);
                        e.createdMs = src.createdMs ? src.createdMs : io().nowMs();
                        copySanitized(e.dedupeKey, sizeof(e.dedupeKey), src.filePath);
                        copySanitized(e.path, sizeof(e.path), src.filePath);
                    }

                    if (strcmp(src.type, "video") == 0) {
                        e.kind              = Kind::Video;
                        e.endpoint          = Endpoint::VideoTusTwoStage;
                        e.deleteAfterUpload = false;
                    } else if (strcmp(src.type, "audio") == 0) {
                        e.kind              = src.deleteAfterUpload ? Kind::Audio : Kind::VoiceMemo;
                        e.endpoint          = Endpoint::ChatMultipart;
                        e.deleteAfterUpload = src.deleteAfterUpload;
                    } else {
                        e.kind              = Kind::Photo;
                        e.endpoint          = Endpoint::ChatMultipart;
                        e.deleteAfterUpload = src.deleteAfterUpload;
                    }

                    e.state          = src.isFailed ? ItemState::Failed :
                                       (e.state == ItemState::InFlight ? ItemState::InFlight : ItemState::Pending);
                    e.attempts       = src.attempts;
                    if (src.capturedAtUnix) e.capturedAtUnix = src.capturedAtUnix;
                    if (src.mimeType[0]) copySanitized(e.mimeType, sizeof(e.mimeType), src.mimeType);
                    copySanitized(e.lastError, sizeof(e.lastError), src.lastError);
                    if (src.ownerAccountHash[0] && !e.ownerAccountHash[0]) {
                        copySanitized(e.ownerAccountHash, sizeof(e.ownerAccountHash), src.ownerAccountHash);
                    }
                    if (!isValidUuidV7(e.clientMediaId)) {
                        generateUuidV7Unlocked(e.clientMediaId, 0u);
                    }
                }

                // 2) Preserve non-working-queue Telemetry entries and durable overflow (indexPending) entries.
                for (size_t i = 0; i < s_count && nextCount < kMaxEntries; ++i) {
                    if (c.matchedExisting[i]) continue;
                    if (s_entries[i].kind == Kind::Telemetry || s_entries[i].indexPending) {
                        c.nextEntries[nextCount++] = s_entries[i];
                    }
                }

                // 3) Serialize full compacted V2 log directly into PSRAM buf (zero kLineCap stack buffers!).
                (void)advance(formatVersionLine(c.buf + pos, kCompactBufBytes - pos));
                if (!overflow && s_legacyMigrated) {
                    (void)advance(formatMigratedLine(c.buf + pos, kCompactBufBytes - pos));
                }
                if (!overflow) {
                    (void)advance(formatSeqLine(c.nextImgSeq, c.nextAudSeq, c.buf + pos, kCompactBufBytes - pos));
                }
                for (size_t i = 0; !overflow && i < nextCount; ++i) {
                    const Entry& e = c.nextEntries[i];
                    if (!advance(formatAddLine(e, c.buf + pos, kCompactBufBytes - pos))) break;
                    if (e.state == ItemState::Failed) {
                        if (!advance(formatFailLine(e.id, e.attempts, e.lastError,
                                                    c.buf + pos, kCompactBufBytes - pos))) break;
                    } else if (e.lastError[0] != '\0') {
                        if (!advance(formatRetryLine(e.id, e.attempts, 0u, e.lastError,
                                                     c.buf + pos, kCompactBufBytes - pos))) break;
                    }
                }
                if (!overflow && s_receipts) {
                    for (size_t i = 0; i < s_receiptCount; ++i) {
                        if (!advance(formatReceiptSlotRecords(s_receipts[i], c.buf + pos, kCompactBufBytes - pos))) break;
                    }
                }
                if (!overflow && s_videoResumes) {
                    for (size_t i = 0; i < s_videoResumeCount; ++i) {
                        if (!advance(formatVideoResumeLine(s_videoResumes[i], c.buf + pos, kCompactBufBytes - pos))) break;
                    }
                }
            }

            // 4) Commit atomically to SD without holding OutboxLock (serialized by storage_task + IoWriteLock).
            ok = false;
            if (!overflow && io().mounted()) {
                ok = io().writeTempAndSwapSync(
                    kOutboxTmpPath, kOutboxBakPath, kOutboxLogPath,
                    reinterpret_cast<const uint8_t*>(c.buf), pos);
            }
            if (!ok) {
                OutboxLock lock;
                ++s_journalErrors;
                return false;
            }

            {
                OutboxLock lock;
                ++s_rewriteGeneration;
                if (s_entries && s_stateEpoch == snapshotEpoch) {
                    memcpy(s_entries, c.nextEntries, nextCount * sizeof(Entry));
                    s_count                  = nextCount;
                    s_nextId                 = nextIdCandidate;
                    s_nextImgSeq             = c.nextImgSeq;
                    s_nextAudSeq             = c.nextAudSeq;
                    s_journalOpsSinceCompact = (s_journalOpsSinceCompact > snapshotOps)
                                                   ? (s_journalOpsSinceCompact - snapshotOps)
                                                   : 0u;
                    ++s_compactions;
                    ++s_stateEpoch;
                    committed = true;
                } else if (attempt == 7u && s_entries) {
                    // Persistent concurrent mutations during every write window: preserve any
                    // entries added after our snapshot while refreshing working queue order.
                    for (size_t i = 0; i < s_count && nextCount < kMaxEntries; ++i) {
                        const Entry& cur = s_entries[i];
                        bool present = false;
                        for (size_t j = 0; j < nextCount; ++j) {
                            if (c.nextEntries[j].id == cur.id ||
                                eqIgnoreCase(c.nextEntries[j].path, cur.path)) {
                                present = true;
                                break;
                            }
                        }
                        if (!present && (cur.kind == Kind::Telemetry || cur.indexPending ||
                                         cur.id >= nextIdCandidate)) {
                            c.nextEntries[nextCount++] = cur;
                            if (cur.id >= nextIdCandidate) nextIdCandidate = cur.id + 1u;
                        }
                    }
                    memcpy(s_entries, c.nextEntries, nextCount * sizeof(Entry));
                    s_count                  = nextCount;
                    s_nextId                 = nextIdCandidate;
                    s_nextImgSeq             = c.nextImgSeq;
                    s_nextAudSeq             = c.nextAudSeq;
                    s_journalOpsSinceCompact = kCompactThreshold;
                    ++s_compactions;
                    ++s_stateEpoch;
                    recheckCompact = claimCompactionUnlocked();
                    committed = true;
                }
            }
            if (committed) break;
        }
        }
        if (committed) dispatchCompactionIfClaimed(recheckCompact);
        return committed;
    };

    const bool ok = io().runSync ? io().runSync(performSync, &ctx, 4000u) : performSync(&ctx);
    outboxFree(nextEntries);
    outboxFree(buf);
    outboxFree(matchedExisting);
    return ok;
}

// ── Durable Capture Sequence Counters ────────────────────────────────────────

uint32_t nextImageSeq() {
    OutboxLock lock;
    return s_nextImgSeq;
}

uint32_t nextAudioSeq() {
    OutboxLock lock;
    return s_nextAudSeq;
}

bool setSequenceCounters(uint32_t nextImg, uint32_t nextAud, bool sync) {
    if (nextImg == 0u || nextAud == 0u) return false;
    if (!initialized()) (void)init();
    char line[64];
    const size_t lineLen = formatSeqLine(nextImg, nextAud, line, sizeof(line));
    if (lineLen == 0u) return false;
    uint64_t genBefore = 0u;
    if (sync) {
        genBefore = currentRewriteGeneration();
        if (!appendJournalBytesSync(line, lineLen)) return false;
    }
    bool doCompact = false;
    {
        OutboxLock lock;
        s_nextImgSeq = nextImg;
        s_nextAudSeq = nextAud;
        ++s_journalOpsSinceCompact;
        doCompact = claimCompactionUnlocked();
    }
    if (sync) {
        if (!replaySyncWriteIfRewritten(line, lineLen, genBefore)) return false;
    } else {
        appendJournalLineAsync(line, lineLen);
    }
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool reserveSequence(bool isImageOrVideo, uint32_t& outSeq) {
    if (!initialized()) (void)init();
    uint32_t curImg = 1u, curAud = 1u;
    {
        OutboxLock lock;
        curImg = s_nextImgSeq;
        curAud = s_nextAudSeq;
    }
    const uint32_t seq     = isImageOrVideo ? curImg : curAud;
    const uint32_t nextImg = isImageOrVideo ? (curImg + 1u) : curImg;
    const uint32_t nextAud = isImageOrVideo ? curAud : (curAud + 1u);
    if (!setSequenceCounters(nextImg, nextAud, true)) {
        outSeq = 0u;
        return false;
    }
    outSeq = seq;
    return true;
}

// ── Durable Pending Overflow Index ───────────────────────────────────────────

bool rememberPendingIndex(const char* type, const char* path, const char* mime,
                          bool owned, uint32_t capturedAtUnix,
                          uint32_t fileSize, uint32_t fileModified,
                          const char* ownerAccountHash) {
    if (!type || !path || !path[0] || !mime) return false;
    if (!initialized()) (void)init();
    if (!io().mounted()) return false;

    EnqueueRequest req{};
    if (strcmp(type, "video") == 0) {
        req.kind     = Kind::Video;
        req.endpoint = Endpoint::VideoTusTwoStage;
    } else if (strcmp(type, "audio") == 0) {
        req.kind     = owned ? Kind::Audio : Kind::VoiceMemo;
        req.endpoint = Endpoint::ChatMultipart;
    } else {
        req.kind     = Kind::Photo;
        req.endpoint = Endpoint::ChatMultipart;
    }
    req.dedupeKey         = path;
    req.path              = path;
    req.mimeType          = mime;
    req.deleteAfterUpload = owned;
    req.capturedAtUnix    = capturedAtUnix;
    req.ownerAccountHash  = ownerAccountHash;
    req.fileSize          = fileSize;
    req.fileModified      = fileModified;
    req.indexPending      = true;
    req.syncPersist       = true;
    return enqueue(req, nullptr);
}

bool forgetPendingIndex(const char* path) {
    if (!path || !path[0]) return false;
    if (!initialized()) (void)init();
    if (!io().mounted()) return false;

    char line[64];
    size_t lineLen = 0u;
    uint32_t id = 0u;
    bool found = false;
    uint64_t genBefore = 0u;
    {
        OutboxLock lock;
        genBefore = s_rewriteGeneration;
        const int idx = findIndexByPathUnlocked(path);
        if (idx >= 0 && s_entries[idx].indexPending) {
            id      = s_entries[idx].id;
            found   = true;
            lineLen = formatTwoU32Line('I', id, 0u, line, sizeof(line));
        }
    }
    if (!found) return true;
    if (lineLen == 0u || !appendJournalBytesSync(line, lineLen)) return false;

    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findIndexByIdUnlocked(id);
        if (idx >= 0) s_entries[idx].indexPending = false;
        ++s_journalOpsSinceCompact;
        doCompact = claimCompactionUnlocked();
    }
    if (!replaySyncWriteIfRewritten(line, lineLen, genBefore)) return false;
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

bool preparePendingIndexMutation(const char* pathPrefix, bool removePending) {
    if (!pathPrefix || !pathPrefix[0]) return false;
    if (!initialized()) (void)init();
    if (!io().mounted()) return false;

    // Collect matching pending-index entries under lock in PSRAM (zero 512B stack buffer).
    PsramBuf<uint32_t> ids(kMaxEntries);
    if (!ids) return false;
    size_t matchCount = 0u;
    uint64_t genBefore = 0u;
    {
        OutboxLock lock;
        if (!s_entries) return true;
        genBefore = s_rewriteGeneration;
        for (size_t i = 0; i < s_count; ++i) {
            if (!s_entries[i].indexPending) continue;
            if (!withinPrefix(s_entries[i].path, pathPrefix)) continue;
            if (!removePending) return false;
            ids.get()[matchCount++] = s_entries[i].id;
        }
    }
    if (matchCount == 0u) return true;

    // Durably record cancellation / unindex for every matching entry before mutating RAM.
    PsramBuf<char> batch(matchCount * 64u);
    if (!batch) return false;
    size_t pos = 0u;
    for (size_t i = 0; i < matchCount; ++i) {
        const size_t n = formatTwoU32Line('I', ids.get()[i], 0u, batch.get() + pos, matchCount * 64u - pos);
        if (n == 0u) return false;
        pos += n;
    }
    if (!appendJournalBytesSync(batch.get(), pos)) return false;

    bool doCompact = false;
    {
        OutboxLock lock;
        for (size_t i = 0; i < matchCount; ++i) {
            const int idx = findIndexByIdUnlocked(ids.get()[i]);
            if (idx >= 0) s_entries[idx].indexPending = false;
        }
        s_journalOpsSinceCompact += static_cast<uint32_t>(matchCount);
        doCompact = claimCompactionUnlocked();
    }
    if (!replaySyncWriteIfRewritten(batch.get(), pos, genBefore)) return false;
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

size_t listPendingIndex(Entry* out, size_t maxCount) {
    if (!out || maxCount == 0u) return 0u;
    OutboxLock lock;
    if (!s_entries) return 0u;
    size_t n = 0u;
    for (size_t i = 0; i < s_count && n < maxCount; ++i) {
        if (s_entries[i].indexPending) out[n++] = s_entries[i];
    }
    return n;
}

// ── Receipts Awaiting Their Own File (read-only; see receipt_store) ──────────

ReceiptRead getReceipt(const char* path, ReceiptData& out) {
    out = ReceiptData{};
    if (!path || !path[0]) return ReceiptRead::Error;
    if (!initialized()) (void)init();
    if (!storageHealthy()) return ReceiptRead::Error;

    OutboxLock lock;
    const int idx = findReceiptIndexUnlocked(path);
    if (idx < 0) return ReceiptRead::Absent;
    const ReceiptSlot& slot = s_receipts[idx];
    out.exists             = true;
    out.hasOwner           = slot.hasOwner;
    copySanitized(out.owner, sizeof(out.owner), slot.owner);
    out.reviewHeld         = slot.reviewHeld;
    out.cancelHeld         = slot.cancelHeld;
    out.cancelHoldBytes    = slot.cancelHoldBytes;
    out.cancelHoldModified = slot.cancelHoldModified;
    copySanitized(out.cancelHoldAccount, sizeof(out.cancelHoldAccount), slot.cancelHoldAccount);
    out.sentCount          = slot.sentCount < kMaxReceiptAccounts ? slot.sentCount : kMaxReceiptAccounts;
    for (size_t i = 0; i < out.sentCount; ++i) out.sent[i] = slot.sent[i];
    out.declinedCount      = slot.declinedCount < kMaxReceiptAccounts ? slot.declinedCount : kMaxReceiptAccounts;
    for (size_t i = 0; i < out.declinedCount; ++i) {
        copySanitized(out.declined[i], kOwnerHashCap, slot.declined[i]);
    }
    return ReceiptRead::Ok;
}

bool receiptPathAt(size_t index, char* out, size_t cap) {
    if (!out || cap == 0u) return false;
    OutboxLock lock;
    if (!s_receipts || index >= s_receiptCount) return false;
    copySanitized(out, cap, s_receipts[index].path);
    return true;
}

bool dropReceipt(const char* path) {
    if (!path || !path[0]) return false;
    if (!initialized()) (void)init();
    if (!storageHealthy()) return false;
    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findReceiptIndexUnlocked(path);
        if (idx < 0) return true;
        freeReceiptSlotArrays(s_receipts[idx]);
        const size_t tail = s_receiptCount - static_cast<size_t>(idx) - 1u;
        if (tail > 0u) memmove(&s_receipts[idx], &s_receipts[idx + 1], tail * sizeof(ReceiptSlot));
        s_receipts[--s_receiptCount] = ReceiptSlot{};
        // Its lines leave the log with the next rewrite. After a restart before
        // that, the receipt file is found first and the entry is dropped again.
        ++s_journalOpsSinceCompact;
        if (s_receiptCount == 0u) s_journalOpsSinceCompact += kCompactThreshold;
        doCompact = claimCompactionUnlocked();
    }
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

// ── Video TUS Resume State ───────────────────────────────────────────────────

ResumeRead getVideoResume(const char* queueId, VideoResumeData& out) {
    out = VideoResumeData{};
    if (!queueId || !queueId[0]) return ResumeRead::Error;
    if (!initialized()) (void)init();
    if (!storageHealthy()) return ResumeRead::Error;

    OutboxLock lock;
    const int idx = findVideoResumeIndexUnlocked(queueId);
    if (idx < 0) return ResumeRead::Absent;
    out = s_videoResumes[idx];
    return ResumeRead::Ok;
}

bool hasVideoSession(const char* queueId) {
    if (!queueId || !queueId[0] || !initialized()) return false;
    OutboxLock lock;
    const int idx = findVideoResumeIndexUnlocked(queueId);
    return idx >= 0 && s_videoResumes[idx].session[0] != '\0';
}

bool putVideoResume(const char* queueId, const VideoResumeData& data, bool sync) {
    if (!queueId || !queueId[0]) return false;
    if (!initialized()) (void)init();
    if (!storageHealthy()) return false;

    PsramBuf<VideoResumeData> copyBuf(1u);
    PsramBuf<char> lineBuf(kLineCap);
    if (!copyBuf || !lineBuf) return false;
    VideoResumeData& copy = *copyBuf.get();
    copy = data;
    copySanitized(copy.queueId, sizeof(copy.queueId), queueId);

    char* const line = lineBuf.get();
    const size_t lineLen = formatVideoResumeLine(copy, line, kLineCap);
    if (lineLen == 0u) return false;

    uint64_t genBefore = 0u;
    if (sync) {
        genBefore = currentRewriteGeneration();
        if (!appendJournalBytesSync(line, lineLen)) return false;
    }

    bool ok = false;
    bool doCompact = false;
    {
        OutboxLock lock;
        if (ensureAllocatedUnlocked()) {
            const int idx = findVideoResumeIndexUnlocked(queueId);
            if (idx >= 0) {
                s_videoResumes[idx] = copy;
                ok = true;
            } else if (s_videoResumeCount < kMaxVideoResumes) {
                s_videoResumes[s_videoResumeCount++] = copy;
                ok = true;
            }
            if (ok) {
                // Propagate owner binding / size / TUS offset to matching active entry if present
                char vidPath[kPathCap];
                snprintf(vidPath, sizeof(vidPath), "/videos/%s", copy.queueId);
                const int eIdx = findIndexByPathUnlocked(vidPath);
                if (eIdx >= 0) {
                    if (copy.backendBinding[0]) {
                        copySanitized(s_entries[eIdx].ownerAccountHash,
                                      sizeof(s_entries[eIdx].ownerAccountHash), copy.backendBinding);
                    }
                    if (copy.mediaBytes) s_entries[eIdx].fileSize = copy.mediaBytes;
                    if (copy.tusOffset) s_entries[eIdx].tusOffset = copy.tusOffset;
                }
                ++s_journalOpsSinceCompact;
                doCompact = claimCompactionUnlocked();
            }
        }
    }

    if (sync) {
        if (ok && !replaySyncWriteIfRewritten(line, lineLen, genBefore)) ok = false;
    } else if (ok) {
        appendJournalLineAsync(line, lineLen);
    }
    dispatchCompactionIfClaimed(doCompact);
    return ok;
}

bool videoResumeAt(size_t index, char* queueId, size_t idCap, char* binding, size_t bindingCap) {
    if (!queueId || !idCap || !binding || !bindingCap || !initialized()) return false;
    OutboxLock lock;
    if (!s_videoResumes || index >= s_videoResumeCount) return false;
    copySanitized(queueId, idCap, s_videoResumes[index].queueId);
    copySanitized(binding, bindingCap, s_videoResumes[index].backendBinding);
    return true;
}

bool eraseVideoResume(const char* queueId, bool sync) {
    if (!queueId || !queueId[0]) return false;
    if (!initialized()) (void)init();
    if (!io().mounted()) return false;

    char line[64];
    const size_t lineLen = formatVideoEraseLine(queueId, line, sizeof(line));
    if (lineLen == 0u) return false;

    uint64_t genBefore = 0u;
    if (sync) {
        genBefore = currentRewriteGeneration();
        if (!appendJournalBytesSync(line, lineLen)) return false;
    }

    bool doCompact = false;
    {
        OutboxLock lock;
        const int idx = findVideoResumeIndexUnlocked(queueId);
        if (idx >= 0) {
            removeVideoResumeAtUnlocked(static_cast<size_t>(idx));
            ++s_journalOpsSinceCompact;
            doCompact = claimCompactionUnlocked();
        }
    }

    if (sync) {
        if (!replaySyncWriteIfRewritten(line, lineLen, genBefore)) return false;
    } else {
        appendJournalLineAsync(line, lineLen);
    }
    dispatchCompactionIfClaimed(doCompact);
    return true;
}

// ── Compaction & Diagnostics ─────────────────────────────────────────────────

bool compactSync(uint32_t timeoutMs) {
    return io().runSync([](void*) -> bool {
        s_compactScheduled.store(false, std::memory_order_release);
        return performCompactOnStorageTask();
    }, nullptr, timeoutMs);
}

size_t count() {
    OutboxLock lock;
    return s_count;
}

Status status() {
    Status st{};
    OutboxLock lock;
    st.initialized            = s_initialized;
    st.storageHealthy         = s_initialized && s_loadHealthy && io().mounted();
    st.legacyMigrated         = s_legacyMigrated;
    st.schemaVersion          = kSchemaVersion;
    st.total                  = static_cast<uint32_t>(s_count);
    st.deliveredSinceBoot     = s_deliveredSinceBoot;
    st.replayedAtBoot         = s_replayedAtBoot;
    st.migratedLegacyCount    = s_migratedLegacyCount;
    st.journalOpsSinceCompact = s_journalOpsSinceCompact;
    st.compactions            = s_compactions;
    st.journalErrors          = s_journalErrors;
    st.nextId                 = s_nextId;
    st.nextImgSeq             = s_nextImgSeq;
    st.nextAudSeq             = s_nextAudSeq;
    st.receiptCount           = static_cast<uint32_t>(s_receiptCount);
    st.videoResumeCount       = static_cast<uint32_t>(s_videoResumeCount);
    if (s_entries) {
        for (size_t i = 0; i < s_count; ++i) {
            switch (s_entries[i].state) {
                case ItemState::Pending:  ++st.pending;  break;
                case ItemState::InFlight: ++st.inFlight; break;
                case ItemState::Failed:   ++st.failed;   break;
            }
        }
    }
    return st;
}

void dumpDebugState() {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    const Status st = status();
    Serial.printf("OUTBOX STATUS init=%u healthy=%u v=%lu path=%s total=%lu pending=%lu inflight=%lu "
                  "failed=%lu delivered=%lu replayed=%lu migrated=%lu receipts=%lu videoResumes=%lu "
                  "compactions=%lu errors=%lu\n",
                  st.initialized ? 1u : 0u, st.storageHealthy ? 1u : 0u,
                  (unsigned long)st.schemaVersion, kOutboxLogPath,
                  (unsigned long)st.total, (unsigned long)st.pending,
                  (unsigned long)st.inFlight, (unsigned long)st.failed,
                  (unsigned long)st.deliveredSinceBoot, (unsigned long)st.replayedAtBoot,
                  (unsigned long)st.migratedLegacyCount, (unsigned long)st.receiptCount,
                  (unsigned long)st.videoResumeCount, (unsigned long)st.compactions,
                  (unsigned long)st.journalErrors);
#endif
}

}  // namespace outbox
}  // namespace services
