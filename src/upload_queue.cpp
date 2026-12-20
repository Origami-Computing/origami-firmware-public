#include <time.h>
#include "upload_queue.h"
#include "services/media_upload_index.h"
#include "services/media_upload_progress.h"
#include "services/gallery_receipt.h"
#include "services/video_upload_accounts.h"
#include "services/photo_upload_backlog.h"
#include "services/failed_media.h"

#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include "services/tls_trust.h"
#include "services/watchdog_client.h"
#include "services/video_upload.h"
#include "services/video_upload_state.h"
#include "services/outbox.h"
#include "services/agent_coordination.h"
#include "services/net_actor.h"
#if defined(ESP_PLATFORM) || defined(ARDUINO)
#include "services/storage_actor.h"
#endif
#include <esp_heap_caps.h>
#include <new>

#include "core/secrets.h"
#include "core/device_id.h"
#include "core/board_time.h"
#include "core/upload_receipt.h"
#include "core/watchdog.h"
#include "hal/hal_sd.h"
#include "hal/hal_tasks.h"
#include "hal/hal_wifi.h"
#include "upload_queue_policy.h"

// ---------------------------------------------------------------------------
// Concurrency model
// ---------------------------------------------------------------------------
//
// The main loop() runs on Arduino's app_main task (typically core 1). HTTP
// uploads can take seconds because:
//   * client.connect()         — DNS + TCP/TLS handshake (up to 5 s)
//   * client.write(file_chunk) — blocks while the WiFi TX queue drains
//   * client.available()       — wait for HTTP response (server transcribes
//                                + uploads to Supabase before 200, up to 30 s)
//
// Doing any of that on the loop() core froze the eye animation and dropped
// rotary detents. So we run a dedicated worker task pinned to core 0 that
// owns the network I/O. The main thread:
//   * enqueue(): adds to m_items[] under m_mutex, persists manifest,
//     notifies the worker.
// The background service alone calls tick(): it acquires network admission
// before starting a worker, or notifies an existing worker after reconnect
// or backoff expiry. Admission can wait; it does not run on the UI task.
//
// The worker:
//   * sleeps on ulTaskNotifyTake with a long timeout (poll fallback).
//   * snapshots one pending item under the mutex, releases the mutex, then
//     does the (long, blocking) HTTP transfer with NO mutex held.
//   * re-acquires the mutex to write the result back into m_items[] and
//     update the manifest.
//
// Locks are NEVER held across network I/O, so an in-flight upload doesn't
// stall main-thread enqueues.

// ---------------------------------------------------------------------------
// Tiny RAII lock guard
// ---------------------------------------------------------------------------
namespace {
struct MutexGuard {
    SemaphoreHandle_t m;
    bool taken = false;
    MutexGuard(SemaphoreHandle_t mtx, TickType_t to = portMAX_DELAY) : m(mtx) {
        if (m && xSemaphoreTake(m, to) == pdTRUE) taken = true;
    }
    ~MutexGuard() { if (taken && m) xSemaphoreGive(m); }
};
}  // namespace

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------

bool UploadQueue::init() {
    if (m_initialized) return true;
    if (!hal::sd::mounted()) {
        Serial.println("[queue] SD unavailable; upload queue disabled");
        return false;
    }

    if (!m_items) {
        m_items = static_cast<QueueItem*>(heap_caps_calloc(
            UPLOAD_QUEUE_CAPACITY, sizeof(QueueItem),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!m_items) {
            Serial.printf("[queue] PSRAM metadata allocation failed: bytes=%u "
                          "psramFree=%u psramLargest=%u\n",
                          (unsigned)(UPLOAD_QUEUE_CAPACITY * sizeof(QueueItem)),
                          (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
            return false;
        }
    }

    m_lastStatus[0] = '\0';
    m_count = 0;

    if (!m_mutex) m_mutex = xSemaphoreCreateMutex();
    if (!m_mutex) {
        Serial.println("[queue] Failed to create mutex");
        heap_caps_free(m_items);
        m_items = nullptr;
        return false;
    }

    {
        MutexGuard g(m_mutex);

        // Ensure temp-capture directory exists for queue-owned audio/photo temps.
        (void)hal::sd::ensureDir(UPLOAD_QUEUE_DIR);

        // Recover durable queue state from single /kami/outbox.log (includes one-time legacy migration).
        if (!loadManifestUnlocked()) {
            Serial.println("[queue] Outbox recovery failed; preserving files and disabling queue");
            return false;
        }

    }

    m_initialized = true;
    Serial.printf("[queue] Initialized from /kami/outbox.log: %d items, nextImg=%lu, nextAud=%lu, "
                  "metadata=%uB PSRAM\n",
                  m_count, (unsigned long)m_nextImgId, (unsigned long)m_nextAudId,
                  (unsigned)(UPLOAD_QUEUE_CAPACITY * sizeof(QueueItem)));

    return true;
}

static bool receiptBacked(const char* path) {return services::gallery_receipt::tracked(path);}

// ---------------------------------------------------------------------------
// Outbox persistence (/kami/outbox.log) — caller MUST hold m_mutex.
// ---------------------------------------------------------------------------

bool UploadQueue::loadManifestUnlocked() {
    if (!services::outbox::init() || !services::outbox::storageHealthy()) {
        return false;
    }

    m_nextImgId = services::outbox::nextImageSeq();
    m_nextAudId = services::outbox::nextAudioSeq();
    if (m_nextImgId == 0) m_nextImgId = 1;
    if (m_nextAudId == 0) m_nextAudId = 1;

    auto* entries = static_cast<services::outbox::Entry*>(
        heap_caps_malloc(sizeof(services::outbox::Entry) * services::outbox::kMaxEntries,
                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!entries) {
        entries = static_cast<services::outbox::Entry*>(
            malloc(sizeof(services::outbox::Entry) * services::outbox::kMaxEntries));
    }
    if (!entries) return false;

    const size_t total = services::outbox::listEntries(entries, services::outbox::kMaxEntries);
    m_count = 0;
    for (size_t i = 0; i < total && m_count < UPLOAD_QUEUE_CAPACITY; ++i) {
        const services::outbox::Entry& e = entries[i];
        if (e.kind == services::outbox::Kind::Telemetry) continue;
        if (!e.path[0]) continue;

        QueueItem& it = m_items[m_count];
        memset(&it, 0, sizeof(QueueItem));
        const char* slash = strrchr(e.path, '/');
        const char* fname = slash ? (slash + 1) : e.path;
        strlcpy(it.id,       fname,      sizeof(it.id));
        strlcpy(it.filePath, e.path,     sizeof(it.filePath));
        strlcpy(it.mimeType, e.mimeType, sizeof(it.mimeType));
        strlcpy(it.fileName, fname,      sizeof(it.fileName));
        if (e.kind == services::outbox::Kind::Video) {
            strlcpy(it.type, "video", sizeof(it.type));
            it.deleteAfterUpload = false;
        } else if (e.kind == services::outbox::Kind::Audio ||
                   e.kind == services::outbox::Kind::VoiceMemo) {
            strlcpy(it.type, "audio", sizeof(it.type));
            it.deleteAfterUpload = e.deleteAfterUpload;
        } else {
            strlcpy(it.type, "image", sizeof(it.type));
            it.deleteAfterUpload = e.deleteAfterUpload;
        }
        it.createdAt        = e.createdMs;
        it.capturedAtUnix   = e.capturedAtUnix;
        it.attempts         = e.attempts;
        it.lastAttemptAt    = 0;
        it.nextEligibleAt   = 0;
        it.attemptsThisTurn = 0;
        it.status           = (e.state == services::outbox::ItemState::Failed)
                                ? QSTATUS_FAILED : QSTATUS_PENDING;
        m_sessionRetries[m_count] = 0;
        strlcpy(it.lastError, e.lastError, sizeof(it.lastError));

        // Older firmware kept failed media in the queue. It gets a fresh start here;
        // a new failure then moves to its receipt and frees the place.
        if (it.status == QSTATUS_FAILED && !it.deleteAfterUpload && receiptBacked(it.filePath)) {
            it.status = QSTATUS_PENDING;
            it.attempts = 0;
            it.lastError[0] = 0;
        }

        if (it.status == QSTATUS_PENDING) {
            if (hal::sd::pathState(it.filePath) == hal::sd::PathState::Absent) {
                Serial.printf("[queue] Dropping %s - file missing\n", it.id);
                continue;
            }
        }

        m_count++;
    }

    heap_caps_free(entries);
    return true;
}

bool UploadQueue::saveManifestUnlocked() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (m_testMode) return true; // Isolated control tests never touch SD storage.
#endif
    auto* syncItems = m_count > 0
        ? static_cast<services::outbox::QueueSyncItem*>(
              heap_caps_calloc(static_cast<size_t>(m_count), sizeof(services::outbox::QueueSyncItem),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))
        : nullptr;
    if (m_count > 0 && !syncItems) {
        syncItems = static_cast<services::outbox::QueueSyncItem*>(
            calloc(static_cast<size_t>(m_count), sizeof(services::outbox::QueueSyncItem)));
    }
    if (m_count > 0 && !syncItems) return false;

    for (int i = 0; i < m_count; ++i) {
        const QueueItem& it = m_items[i];
        services::outbox::QueueSyncItem& dst = syncItems[i];
        strlcpy(dst.type,      it.type,      sizeof(dst.type));
        strlcpy(dst.filePath,  it.filePath,  sizeof(dst.filePath));
        strlcpy(dst.mimeType,  it.mimeType,  sizeof(dst.mimeType));
        dst.createdMs         = it.createdAt;
        dst.capturedAtUnix    = it.capturedAtUnix;
        dst.attempts          = it.attempts;
        dst.isFailed          = (it.status == QSTATUS_FAILED);
        dst.deleteAfterUpload = it.deleteAfterUpload;
        strlcpy(dst.lastError, it.lastError, sizeof(dst.lastError));
    }

    const bool ok = services::outbox::syncWorkingQueue(
        m_nextImgId, m_nextAudId, syncItems, static_cast<size_t>(m_count));
    if (syncItems) heap_caps_free(syncItems);
    return ok;
}

// ---------------------------------------------------------------------------
// Generate unique file path
// ---------------------------------------------------------------------------

uint32_t UploadQueue::generatePath(const char* prefix, const char* ext,
                                   char* outPath, size_t outPathSize) {
    if (outPath && outPathSize > 0) outPath[0] = '\0';
    if (!prefix || !prefix[0] || !ext || !outPath || outPathSize == 0) return 0;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    if (!m_initialized) return 0;
#endif
    MutexGuard g(m_mutex);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    if (!g.taken || !m_items) return 0;
#endif
    const uint32_t prevImg = m_nextImgId;
    const uint32_t prevAud = m_nextAudId;
    const bool isImageSeq = (!strcmp(prefix, "IMG") || !strcmp(prefix, "VID_C"));
    const uint32_t seq = isImageSeq ? m_nextImgId : m_nextAudId;

    const int n = snprintf(outPath, outPathSize, "%s/%s_%05lu%s",
                           UPLOAD_QUEUE_DIR, prefix, (unsigned long)seq, ext);
    if (n < 0 || static_cast<size_t>(n) >= outPathSize) {
        outPath[0] = '\0';
        return 0;
    }

    if (isImageSeq) {
        ++m_nextImgId;
    } else {
        ++m_nextAudId;
    }

    if (!saveManifestUnlocked()) {
        m_nextImgId = prevImg;
        m_nextAudId = prevAud;
        outPath[0] = '\0';
        return 0;
    }
    return seq;
}

bool UploadQueue::advanceImageSequenceAtLeast(uint32_t minNext) {
    if (minNext == 0) return true;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    if (!m_initialized) return false;
#endif
    MutexGuard g(m_mutex);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    if (!g.taken || !m_items) return false;
#endif
    if (m_nextImgId >= minNext) return true;
    const uint32_t prevImg = m_nextImgId;
    m_nextImgId = minNext;
    if (!saveManifestUnlocked()) {
        m_nextImgId = prevImg;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Enqueue
// ---------------------------------------------------------------------------

// A resume record belongs to a queued video. A failed erase is only logged:
// cleanVideoRecords() removes records left without one.
static void dropVideoRecord(const QueueItem& item) {
    if (strcmp(item.type, "video")) return;
    if (!services::video_upload::erase(item.id))
        Serial.printf("[queue] Resume record not cleared for %s; will retry\n", item.id);
}

bool UploadQueue::enqueue(const char* type, const char* filePath,
                          const char* mimeType, bool deleteAfterUpload, uint32_t capturedAtUnix, bool automatic) {
    if (!type || !filePath || !mimeType || !m_initialized) return false;
    if(!strcmp(type,"video")){
        if(deleteAfterUpload||strcmp(mimeType,"video/x-msvideo"))return false;
        const auto result=enqueueVideo(filePath);
        return result==VideoEnqueue::Queued||result==VideoEnqueue::AlreadyQueued;
    }
    {
        MutexGuard g(m_mutex);
        if (!g.taken || !m_items || mutationBlocksUnlocked(filePath)) return false;
        const char* name=strrchr(filePath,'/');name=name?name+1:filePath;
        if(!name[0]||strnlen(name,sizeof(QueueItem::id))>=sizeof(QueueItem::id))return false;
        if(!strcasecmp(name,m_inFlightId))return false;
        for(int i=0;i<m_count;++i)if(!strcasecmp(m_items[i].id,name))return false;
        if (automatic) {
            // Discovery/index refill: only this account's (or unowned) media that
            // is not delivered, declined, held, failed or another account's.
            if (receiptBacked(filePath)) {
                const auto status = services::gallery_receipt::inspect(filePath, false);
                if (status.suppressed || status.failed ||
                    (status.owner != services::gallery_receipt::Ownership::Mine &&
                     status.owner != services::gallery_receipt::Ownership::Unowned)) return false;
            }
        } else {
            if (!services::gallery_receipt::clearSuppression(filePath)) return false;
            // A manual send is consent for the current account; signed out it
            // only records "no owner" (the first account to sign in claims it).
            if (receiptBacked(filePath)) {
                const bool recorded = core::secrets::backendConfig().apiKey[0]
                    ? services::gallery_receipt::claim(filePath)
                    : services::gallery_receipt::recordOwnerAtCapture(filePath);
                if (!recorded) Serial.printf("[queue] receipt not updated for %s; worker will re-check\n", filePath);
            }
        }
        if(!services::media_upload_index::remember(type,filePath,mimeType,deleteAfterUpload,capturedAtUnix))return false;
        if (m_count >= UPLOAD_QUEUE_CAPACITY) {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            char ownerHash[65] = {};
            (void)services::video_upload::binding(core::secrets::backendConfig(), ownerHash);
            services::outbox::mirrorUploadEnqueue(type, filePath, mimeType, deleteAfterUpload, capturedAtUnix,
                                                  nullptr, ownerHash[0] ? ownerHash : nullptr, false);
#endif
            return true; // Durable overflow accepted.
        }

        // Verify file exists (cheap I/O outside the worker's network path).
        if (!hal::sd::exists(filePath)) {
            Serial.printf("[queue] File not found: %s\n", filePath);
            return false;
        }

        QueueItem& it = m_items[m_count];
        memset(&it, 0, sizeof(QueueItem));

        const char* slash = strrchr(filePath, '/');
        const char* fname = slash ? (slash + 1) : filePath;

        strlcpy(it.id,       fname,    sizeof(it.id));
        strlcpy(it.type,     type,     sizeof(it.type));
        strlcpy(it.filePath, filePath, sizeof(it.filePath));
        strlcpy(it.mimeType, mimeType, sizeof(it.mimeType));
        strlcpy(it.fileName, fname,    sizeof(it.fileName));
        it.createdAt     = millis();
        it.capturedAtUnix = capturedAtUnix;
        it.attempts      = 0;
        it.lastAttemptAt = 0;
        it.nextEligibleAt = 0;
        it.attemptsThisTurn = 0;
        it.status        = QSTATUS_PENDING;
        it.deleteAfterUpload = deleteAfterUpload;
        it.lastError[0]  = '\0';
        m_sessionRetries[m_count] = 0;

        m_count++;
        if (!saveManifestUnlocked()) {
            --m_count;
            return false;
        }
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        char ownerHash[65] = {};
        (void)services::video_upload::binding(core::secrets::backendConfig(), ownerHash);
        services::outbox::mirrorUploadEnqueue(type, filePath, mimeType, deleteAfterUpload, capturedAtUnix,
                                              nullptr, ownerHash[0] ? ownerHash : nullptr, false);
#endif

        Serial.printf("[queue] Enqueued %s (%s) [%d in queue]\n",
                      it.id, type, m_count);
    }

    // Wake an existing worker. A stopped worker is launched by the service
    // tick, which can safely wait for competing network users to quiesce.
    notifyWorker();
    return true;
}

// ---------------------------------------------------------------------------
// Single-actor scheduling on net_task (replaces retired uploadq worker task).
// ---------------------------------------------------------------------------

void UploadQueue::tick() {
    if (!m_initialized) return;
    if (m_signInRefusals && core::secrets::backendRequest().revision != m_signInRevision) {
        MutexGuard g(m_mutex);
        if (g.taken) { m_signInRefusals = 0; m_nextNetworkRetryAt = 0; }
    }
    if (!m_uploadPaused && hal::wifi::connected() && hasWorkReady()) {
        notifyWorker();
    }
}

bool UploadQueue::hasWorkReady() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (m_testMode) return false;
#endif
    if (!m_initialized || m_uploadPaused || !hal::wifi::connected()) return false;
    if (workerRunning()) return false;
    if (!core::secrets::backendConfig().apiKey[0]) return false;
    const uint32_t now = millis();
    if (upload_queue_policy::deadlinePending(now, m_nextWorkerStartAt)) return false;
    if (!hasRunnableItem()) return false;
    // Boot deliberately clears wall time. Starting TLS before SNTP succeeds
    // spends retry turns on certificate-date failures and can delay valid media
    // for a full cooldown. Local plain-HTTP fixtures do not require a clock.
    if (!core::time::isSynced() &&
        strncmp(core::secrets::backendConfig().url, "https://", 8) == 0) return false;
    // Gallery media waits for the account identity (/api/profile, or the key ->
    // account record on SD). Fixtures without receipts are not gated.
    if (nextRunnableIsGalleryMedia() && !services::video_upload_accounts::identityKnown()) return false;
    return true;
}

bool UploadQueue::stepUpload() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (m_testMode) return false;
#endif
    if (!hasWorkReady()) return false;
    const uint32_t now = millis();
    portENTER_CRITICAL(&m_workerMux);
    if (m_workerPhase != WorkerPhase::Idle || m_uploadPaused) {
        portEXIT_CRITICAL(&m_workerMux);
        return false;
    }
    m_workerPhase = WorkerPhase::Starting;
    m_workerStop = false;
    portEXIT_CRITICAL(&m_workerMux);
    m_nextWorkerStartAt = 0;

    // Suppress Agent's own TLS cancellation hook while background upload holds TransportPause.
    services::agent_coordination::BackgroundIoScope bgIoScope;

    const NetworkAdmission admission =
        m_networkAcquire ? m_networkAcquire(8000) : NetworkAdmission::Acquired;
    if (admission != NetworkAdmission::Acquired) {
        uint32_t delayMs = 2000u;
        if (admission == NetworkAdmission::LowMemory) {
            delayMs = upload_queue_policy::lowMemoryAdmissionDelayMs(m_lowMemoryDeferrals);
            if (m_lowMemoryDeferrals < upload_queue_policy::kLowMemoryDeferralSteps) ++m_lowMemoryDeferrals;
            Serial.printf("[queue] Upload deferred for memory; retry in %u ms\n", (unsigned)delayMs);
        } else {
            Serial.println("[queue] Network resources busy; upload step deferred");
        }
        m_nextWorkerStartAt = now + delayMs;
        retireWorker();
        return false;
    }
    m_lowMemoryDeferrals = 0;
    m_networkHeld = m_networkAcquire != nullptr;
    if (m_uploadPaused || m_workerStop) {
        retireWorker();
        return false;
    }

    portENTER_CRITICAL(&m_workerMux);
    m_worker = xTaskGetCurrentTaskHandle();
    m_workerPhase = WorkerPhase::Running;
    portEXIT_CRITICAL(&m_workerMux);

    core::watchdog::feed();
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    (void)services::storage_actor::flush(3000u);
#endif
    const bool didWork = (!m_workerStop && !m_uploadPaused && hal::wifi::connected())
        ? processOnePending() : false;
    core::watchdog::feed();

    retireWorker();
    return didWork;
}

bool UploadQueue::videoWorkWaiting() {
    if (!m_initialized || m_uploadPaused || !core::secrets::backendConfig().apiKey[0]) return false;
    MutexGuard g(m_mutex);
    if (!g.taken || !m_items) return false;
    for (int i = 0; i < m_count; ++i)
        if (m_items[i].status == QSTATUS_UPLOADING && !strcmp(m_items[i].type, "video")) return true;
    if (m_videosHeld) return false;
    const uint32_t now = millis();
    const int index = upload_queue_policy::findRunnableIndex(
        m_items, m_count, now, QSTATUS_PENDING,
        [this](const QueueItem& item) {
            return strcmp(item.type, "video") != 0 || (m_testFixturesOnly && !strstr(item.filePath, "/test-"));
        });
    if (index < 0) return false;
    return !receiptBacked(m_items[index].filePath) || services::video_upload_accounts::identityKnown();
}

bool UploadQueue::nextRunnableIsGalleryMedia() {
    MutexGuard g(m_mutex);
    if (!g.taken || !m_items) return false;
    const int forced = forcedIndexUnlocked();
    const int index = forced >= 0 ? forced : findRunnableIndexUnlocked(millis());
    return index >= 0 && receiptBacked(m_items[index].filePath);
}

// ---------------------------------------------------------------------------
// Process one pending item. Returns true if it performed work that may allow
// another item to run immediately. Returns false when all work is waiting.
// Network I/O happens with NO mutex held.
// ---------------------------------------------------------------------------

// Gallery media that discovery also counts (photos and videos it may queue);
// the status bar subtracts these so the discovery backlog is never counted twice.
static bool isGalleryMedia(const QueueItem& item) {
    return !item.deleteAfterUpload && (!strncmp(item.filePath,"/photos/",8) || !strncmp(item.filePath,"/videos/",8));
}

bool UploadQueue::processOnePending() {
    // Keep QueueItem snapshot (260 B) in PSRAM off net_task's 10 KiB internal stack.
    QueueItem* snapPtr = static_cast<QueueItem*>(
        heap_caps_malloc(sizeof(QueueItem), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!snapPtr) snapPtr = static_cast<QueueItem*>(malloc(sizeof(QueueItem)));
    if (!snapPtr) return false;
    struct SnapGuard { QueueItem* p; ~SnapGuard() { heap_caps_free(p); } } snapGuard{snapPtr};
    QueueItem& snapshot = *snapPtr;
    bool have = false;

    // Signed out: nothing to upload to. Items stay queued and untouched (no
    // attempt, no error) until an account is linked; the worker then retires.
    if (!core::secrets::backendConfig().apiKey[0]) return false;

    // 1) Snapshot the next eligible item under the mutex.
    {
        MutexGuard g(m_mutex);
        if (m_uploadPaused) return false;
        const uint32_t now = millis();
        if (forcedIndexUnlocked() < 0 && upload_queue_policy::deadlinePending(now, m_nextNetworkRetryAt)) return false;
        m_nextNetworkRetryAt = 0;

        const int itemIdx = findRunnableIndexUnlocked(now);
        if (itemIdx < 0) return false;
        QueueItem* item = &m_items[itemIdx];
        if (strcmp(item->id, m_forcedItemId) == 0) m_forcedItemId[0] = 0;
        m_quickTurnDue = false;  // a photo's turn between pieces is used, or none was waiting
        if (!strcmp(item->type, "video") && strcmp(item->id, m_openVideoId)) {
            if (m_openVideoId[0]) Serial.printf("[queue] %s goes before open %s\n", item->id, m_openVideoId);
            strlcpy(m_openVideoId, item->id, sizeof(m_openVideoId));
        }

        item->status        = QSTATUS_UPLOADING;
        item->lastAttemptAt = now;
        item->nextEligibleAt = 0;
        snprintf(m_lastStatus, sizeof(m_lastStatus), "Uploading %s...", item->id);
        snapshot = *item;
        strlcpy(m_inFlightId,item->id,sizeof(m_inFlightId));
        strlcpy(m_inFlightPath,item->filePath,sizeof(m_inFlightPath));
        have = true;
        saveManifestUnlocked();
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        services::outbox::markInFlightByPath(snapshot.filePath);
#endif
    }

    if (!have) return false;

    Serial.printf("[queue] Uploading %s (lifetime=%u, turn=%u)...\n",
                  snapshot.id, (unsigned)(snapshot.attempts + 1),
                  (unsigned)(snapshot.attemptsThisTurn + 1));

    // 2) Long blocking network I/O — NO mutex held. startWorker() acquired
    // exclusive use of the device's constrained TLS resources before spawn.
    const UploadResult result = uploadWithGalleryReceipt(snapshot);

    // 3) Apply result back to the live item under the mutex.
    {
        MutexGuard g(m_mutex);
        const uint32_t now = millis();

        m_inFlightId[0]=0; // Native work has returned; same-ID requeue is now safe.
        m_inFlightPath[0]=0;

        // Find the live item by id (index could have shifted if main thread
        // enqueued another item while the upload was running).
        QueueItem* live = nullptr;
        int liveIdx = -1;
        for (int i = 0; i < m_count; i++) {
            if (strcmp(m_items[i].id, snapshot.id) == 0) {
                live = &m_items[i];
                liveIdx = i;
                break;
            }
        }
        if (!live) { m_resetAfterFlight=false; return true; } // cancelled mid-upload

        const char* kinds[] = {"http", "transfer", "file", "prerequisite", "interrupted", "progress", "withdrawn", "session_retry", "storage", "sign_in"};
        const bool succeeded = result.kind == UploadResultKind::HttpResponse &&
                               result.httpCode >= 200 && result.httpCode < 300;
        const bool isVideo = (strcmp(live->type, "video") == 0);
        using upload_queue_policy::ErrorClass;
        using upload_queue_policy::OutcomeKind;
        auto toOutcomeKind = [](UploadResultKind k) -> OutcomeKind {
            switch (k) {
                case UploadResultKind::HttpResponse:         return OutcomeKind::HttpResponse;
                case UploadResultKind::RetryableFailure:     return OutcomeKind::RetryableFailure;
                case UploadResultKind::PermanentItemFailure: return OutcomeKind::PermanentItemFailure;
                case UploadResultKind::GlobalDeferral:       return OutcomeKind::GlobalDeferral;
                case UploadResultKind::Aborted:              return OutcomeKind::Aborted;
                case UploadResultKind::Progress:             return OutcomeKind::Progress;
                case UploadResultKind::Withdrawn:            return OutcomeKind::Withdrawn;
                case UploadResultKind::SessionRetry:         return OutcomeKind::SessionRetry;
                case UploadResultKind::LocalFailure:         return OutcomeKind::LocalFailure;
                case UploadResultKind::SignInRequired:       return OutcomeKind::SignInRequired;
            }
            return OutcomeKind::RetryableFailure;
        };

        ErrorClass ec = (result.errorClass != 0)
            ? static_cast<ErrorClass>(result.errorClass)
            : upload_queue_policy::classifyOutcome(
                  {toOutcomeKind(result.kind), result.httpCode, isVideo, result.madeProgress, false});

        bool sessionExhausted = false;
        if (ec == ErrorClass::SessionRetry && !(m_resetAfterFlight && !succeeded)) {
            if (m_sessionRetries[liveIdx] < 255) ++m_sessionRetries[liveIdx];
            // A restarted video gets one more chance, not four: a second restart
            // (or session failure) without progress in between fails it.
            if (result.restarted && m_sessionRetries[liveIdx] < upload_queue_policy::kMaxSessionRetries)
                m_sessionRetries[liveIdx] = upload_queue_policy::kMaxSessionRetries;
            if (m_sessionRetries[liveIdx] > upload_queue_policy::kMaxSessionRetries) {
                ec = ErrorClass::PermanentItemFailure;
                sessionExhausted = true;
            }
        }

        const bool isTerminalItemFailure =
            (ec == ErrorClass::PermanentItemFailure) &&
            (result.kind == UploadResultKind::PermanentItemFailure ||
             result.kind == UploadResultKind::HttpResponse ||
             sessionExhausted);
        const bool isItemRetryableFailure =
            (ec == ErrorClass::PermanentItemFailure) && !isTerminalItemFailure;
        const bool itemCharged =
            !(m_resetAfterFlight && !succeeded) &&
            (isTerminalItemFailure || isItemRetryableFailure);

        Serial.printf("[queue-result] item=%s kind=%s http=%d requestStarted=%u charged=%u "
                      "lifetimeBefore=%u turnBefore=%u elapsedMs=%lu reason=%s\n",
                      snapshot.id, kinds[(unsigned)result.kind], result.httpCode, result.attemptStarted, itemCharged ? 1u : 0u,
                      live->attempts, live->attemptsThisTurn,
                      (unsigned long)(now-snapshot.lastAttemptAt), snapshot.lastError);

        if (isVideo) {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            const int wifiRssi = static_cast<int>(hal::wifi::rssi());
            const unsigned dramLargest = static_cast<unsigned>(
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#else
            const int wifiRssi = 0;
            const unsigned dramLargest = 0u;
#endif
            const uint32_t traceElapsedMs = result.elapsedMs > 0
                ? result.elapsedMs
                : static_cast<uint32_t>(now - snapshot.lastAttemptAt);
            const uint32_t traceKbps = (result.chunkBytes > 0 && traceElapsedMs > 0)
                ? static_cast<uint32_t>((static_cast<uint64_t>(result.chunkBytes) * 8ULL) / traceElapsedMs)
                : 0u;
            Serial.printf(
                "[video-upload-trace] id=%s size=%lu stage=%s offset=%lu chunkBytes=%lu "
                "elapsedMs=%lu kbps=%lu httpStatus=%d tlsErr=%d wifiRssi=%d dramLargest=%u "
                "errorClass=%s itemCharged=%u\n",
                snapshot.id,
                (unsigned long)result.size,
                result.stage ? result.stage : "none",
                (unsigned long)result.offset,
                (unsigned long)result.chunkBytes,
                (unsigned long)traceElapsedMs,
                (unsigned long)traceKbps,
                result.httpCode,
                result.tlsErr,
                wifiRssi,
                dramLargest,
                upload_queue_policy::errorClassName(ec),
                itemCharged ? 1u : 0u);
        }

        if (ec != ErrorClass::ExternalTransient && result.kind != UploadResultKind::Aborted) m_transientTurn = 0;
        if (succeeded || ec == ErrorClass::Progress) m_signInRefusals = 0;

        if (applyResetAfterFlightUnlocked(*live, succeeded)) {
            m_sessionRetries[liveIdx] = 0;
            m_externalTransientStreak = 0;
            saveManifestUnlocked();
            return true;
        }
        strlcpy(live->lastError, snapshot.lastError, sizeof(live->lastError));
        if(!strcmp(m_deliveryPath,live->filePath) && result.kind!=UploadResultKind::Aborted)
            strlcpy(m_deliveryError,snapshot.lastError,sizeof(m_deliveryError));

        if (result.kind == UploadResultKind::Aborted) {
            live->status = QSTATUS_PENDING;
            live->nextEligibleAt = 0;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s paused", live->id);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::clearInFlightByPath(live->filePath);
#endif
            saveManifestUnlocked();
            return false;
        }

        if (result.kind == UploadResultKind::Withdrawn) {
            // Another account's media: drop the request, never the original.
            Serial.printf("[queue] %s owned by another account; withdrawn without upload\n", live->id);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s withdrawn", live->id);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::cancelByPath(live->filePath);
#endif
            dropVideoRecord(*live);
            removeItemAtUnlocked(liveIdx);
            saveManifestUnlocked();
            return true;
        }

        if (succeeded) {
            m_externalTransientStreak = 0;
            if (isVideo) m_videoRefusals = 0;
            m_sessionRetries[liveIdx] = 0;
            Serial.printf("[queue] %s uploaded OK (%d)\n", live->id, result.httpCode);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s uploaded OK", live->id);
            ++m_confirmedCount;
            if(isGalleryMedia(*live)) ++m_confirmedPhotos;
            if (!strcmp(m_deliveryPath,live->filePath)) m_deliveryConfirmed=true;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::markDoneByPath(live->filePath);
#endif
            deleteFileIfOwnedUnlocked(*live);
            dropVideoRecord(*live);
            removeItemAtUnlocked(liveIdx);
            saveManifestUnlocked();
            return true;
        }

        if (ec == ErrorClass::Progress) {
            live->status = QSTATUS_PENDING;
            live->attemptsThisTurn = 0;
            m_externalTransientStreak = 0;
            if (result.madeProgress) {
                live->attempts = 0;
                m_sessionRetries[liveIdx] = 0;
            }
            // A successful chunk is neither a failed attempt nor a receipt.
            // Drop the worker/network lease between steps so NetPoll and other
            // admitted work can run. The video keeps its place; one photo or
            // recording may go before its next piece.
            const uint32_t wait = result.deferMs < 250u ? 250u :
                                  result.deferMs > 300000u ? 300000u : result.deferMs;
            live->nextEligibleAt = now + wait;
            live->lastError[0] = 0;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s progress saved", live->id);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::clearInFlightByPath(live->filePath);
#endif
            if (isVideo) {
                strlcpy(m_openVideoId, live->id, sizeof(m_openVideoId));
                m_quickTurnDue = true;
                m_videoRefusals = 0;
            } else {
                rotateItemToBackUnlocked(liveIdx);
            }
            saveManifestUnlocked();
            return false;
        }

        if (ec == ErrorClass::ExternalTransient && isVideo && result.httpCode == 429 &&
            result.stage && !strcmp(result.stage, "admit")) {
            // Kami refused to open another video: the account's unfinished ones
            // are full. Only new videos wait; the rest of the queue carries on.
            live->status = QSTATUS_PENDING;
            live->attemptsThisTurn = 0;
            const uint32_t waitMs = upload_queue_policy::videoStartDelayMs(m_videoRefusals);
            if (m_videoRefusals < 8) ++m_videoRefusals;
            m_videoStartsAt = now + waitMs;
            if (!m_videoStartsAt) m_videoStartsAt = 1;
            live->nextEligibleAt = m_videoStartsAt;
            if (!strcmp(live->id, m_openVideoId)) m_openVideoId[0] = 0;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "Videos wait %lus", (unsigned long)(waitMs / 1000u));
            Serial.printf("[queue] Kami has no room to open %s; new videos wait %lu ms\n",
                          live->id, (unsigned long)waitMs);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::clearInFlightByPath(live->filePath);
#endif
            rotateItemToBackUnlocked(liveIdx);
            saveManifestUnlocked();
            return findRunnableIndexUnlocked(now) >= 0;
        }

        if (ec == ErrorClass::ExternalTransient) {
            live->status = QSTATUS_PENDING;
            const uint32_t baseDelay = result.deferMs > 0
                ? result.deferMs
                : upload_queue_policy::externalTransientDelayMs(m_externalTransientStreak, result.httpCode);
            const uint32_t delayMs = result.deferMs > 0 ? baseDelay : jitteredDelayMs(baseDelay);
            if (m_externalTransientStreak < 8) ++m_externalTransientStreak;
            m_nextNetworkRetryAt = now + delayMs;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "Queue retry in %lus",
                     (unsigned long)(delayMs / 1000u));
            Serial.printf("[queue] External transient deferral for %lu ms: %s\n",
                          (unsigned long)delayMs, live->lastError);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::clearInFlightByPath(live->filePath);
#endif
            // Usually the connection, but a wait that only this item has (a video
            // needing device registration) must not hold up the rest.
            if (++m_transientTurn >= upload_queue_policy::kTransientsPerTurn) {
                m_transientTurn = 0;
                live->attemptsThisTurn = 0;
                rotateItemToBackUnlocked(liveIdx);
            }
            saveManifestUnlocked();
            return false;
        }

        if (ec == ErrorClass::SignInRequired) {
            live->status = QSTATUS_PENDING;
            m_externalTransientStreak = 0;
            const uint32_t pauseMs = upload_queue_policy::signInDelayMs(m_signInRefusals);
            if (m_signInRefusals < 8) ++m_signInRefusals;
            m_signInRevision = core::secrets::backendRequest().revision;
            m_nextNetworkRetryAt = now + pauseMs;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "Sign in again");
            Serial.printf("[queue] Account refused (HTTP %d, %u in a row); queue paused %lu ms\n",
                          result.httpCode, (unsigned)m_signInRefusals, (unsigned long)pauseMs);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::clearInFlightByPath(live->filePath);
#endif
            saveManifestUnlocked();
            return false;
        }

        if (ec == ErrorClass::SessionRetry) {
            live->status = QSTATUS_PENDING;
            m_externalTransientStreak = 0;
            const uint32_t waitMs = result.deferMs > 0 ? result.deferMs : 2000u;
            live->nextEligibleAt = now + waitMs;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s session renewal", live->id);
            Serial.printf("[queue] %s session retry (%u/%u) HTTP %d; next in %lu ms\n",
                          live->id, (unsigned)m_sessionRetries[liveIdx],
                          (unsigned)upload_queue_policy::kMaxSessionRetries,
                          result.httpCode, (unsigned long)waitMs);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::clearInFlightByPath(live->filePath);
#endif
            if (m_count > 1) rotateItemToBackUnlocked(liveIdx);
            saveManifestUnlocked();
            return m_count > 1 && findRunnableIndexUnlocked(now) >= 0;
        }

        if (isTerminalItemFailure) {
            if (result.attemptStarted && live->attempts < 255) {
                live->attempts++;
            }
            Serial.printf("[queue] %s terminal failure HTTP %d; preserving %s (%s)\n",
                          live->id, result.httpCode, live->filePath, live->lastError);
            retireFailedUnlocked(liveIdx, result.httpCode, now);
            saveManifestUnlocked();
            return true;
        }

        if (!isItemRetryableFailure) {
            // Invariant: non-item-charged outcomes must have returned above; never
            // charge attempts or attemptsThisTurn when itemCharged == 0.
            live->status = QSTATUS_PENDING;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::clearInFlightByPath(live->filePath);
#endif
            saveManifestUnlocked();
            return false;
        }

        if (result.attemptStarted || result.kind == UploadResultKind::LocalFailure) {
            if (live->attempts < 255) live->attempts++;
            live->attemptsThisTurn++;
        }

        if (upload_queue_policy::lifetimeExhausted(live->attempts)) {
            Serial.printf("[queue] %s exhausted %u lifetime attempts; preserving %s\n",
                          live->id, (unsigned)live->attempts, live->filePath);
            retireFailedUnlocked(liveIdx, result.httpCode, now);
            saveManifestUnlocked();
            return true;
        }

        live->status = QSTATUS_PENDING;
        uint32_t outboxDelayMs = 0u;
        if (upload_queue_policy::turnExhausted(live->attemptsThisTurn)) {
            const uint8_t completedTurns =
                live->attempts / upload_queue_policy::kAttemptsPerTurn;
            const uint32_t cooldownMs = jitteredDelayMs(
                upload_queue_policy::turnCooldownMs(completedTurns));
            live->attemptsThisTurn = 0;
            live->nextEligibleAt = now + cooldownMs;
            outboxDelayMs = cooldownMs;
            Serial.printf("[queue] %s completed turn %u; rotating with %lu ms cooldown\n",
                          live->id, (unsigned)completedTurns,
                          (unsigned long)cooldownMs);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s rotated; cooldown %lum",
                     live->id, (unsigned long)(cooldownMs / 60000u));
            rotateItemToBackUnlocked(liveIdx);
        } else {
            const uint32_t retryMs = jitteredDelayMs(
                upload_queue_policy::retryDelayMs(live->attemptsThisTurn));
            live->nextEligibleAt = now + retryMs;
            outboxDelayMs = retryMs;
            Serial.printf("[queue] %s retains turn; retry %u/4 in %lu ms\n",
                          live->id, (unsigned)(live->attemptsThisTurn + 1),
                          (unsigned long)retryMs);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s retry in %lus",
                     live->id, (unsigned long)(retryMs / 1000u));
        }
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        services::outbox::markRetryByPath(live->filePath, outboxDelayMs, live->lastError);
#else
        (void)outboxDelayMs;
#endif
        saveManifestUnlocked();
    }
    return true;
}

// ---------------------------------------------------------------------------
// Upload one item via multipart/form-data POST to /api/chat. Runs on the
// worker task; safe to take seconds because nothing else on core 1 is
// blocked by it. Owns fresh URL/key inputs for this attempt so a Settings
// change takes effect on the next upload, not halfway through request setup.
// ---------------------------------------------------------------------------

UploadQueue::UploadResult UploadQueue::uploadWithGalleryReceipt(QueueItem& item) {
    services::media_upload::current().set(0,0);
    const bool video = strcmp(item.type,"video")==0;
    const auto fault=[&](const char* reason) -> UploadResult {
        strlcpy(item.lastError,reason,sizeof(item.lastError));
        return {UploadResultKind::LocalFailure,0,false,0};
    };
    // No card at all is not this file's fault; a card that answers badly is.
    if(!hal::sd::mounted()) {
        strlcpy(item.lastError,"SD card unavailable",sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral,0,false,5000};
    }
    size_t sourceBytes=0;
    switch(hal::sd::pathState(item.filePath,&sourceBytes)) {
        case hal::sd::PathState::Error: return fault("Cannot read media file");
        case hal::sd::PathState::Absent:
            if(!services::media_upload_index::forget(item.filePath)) return fault("Cannot retire pending request");
            strlcpy(item.lastError,"File no longer on card",sizeof(item.lastError));
            return {UploadResultKind::Withdrawn,0,false,0};
        case hal::sd::PathState::Present: break;
    }
    if(!sourceBytes) {
        strlcpy(item.lastError,"File is empty",sizeof(item.lastError));
        return {UploadResultKind::PermanentItemFailure,0,false,0};
    }
    // Dispatch before entering the multipart implementation: its large local
    // buffers must not remain on the worker stack during the video TLS handshake.
    // F-C: one key/owner for the whole send. Pinned here; doUpload sends with
    // it and aborts if the account changes before the request goes out.
    const auto pinned=core::secrets::backendRequest();
    if(item.deleteAfterUpload || !receiptBacked(item.filePath)) {
        const auto result=video ? doVideoUpload(item) : doUpload(item,&pinned);
        if(result.kind==UploadResultKind::HttpResponse&&result.httpCode>=200&&result.httpCode<300&&
           !services::media_upload_index::forget(item.filePath)) return fault("Cannot retire pending request");
        return result;
    }
    const auto revision=pinned.revision;
    // Receipts cannot be decided or written while the account is changing or not
    // yet identified: wait, without using one of the item's attempts.
    const auto receiptFault=[&](const char* reason) -> UploadResult {
        if(revision==core::secrets::backendRequest().revision && services::video_upload_accounts::identityKnown())
            return fault(reason);
        strlcpy(item.lastError,"Checking account",sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral,0,false,5000};
    };
    size_t bytes=0;
    uint32_t modified=0;
    using Ownership=services::gallery_receipt::Ownership;
    // Re-read the receipt right before sending. Covers items queued before an
    // account change, items left queued by older firmware, and the same file
    // queued twice; the queue never sends media the current account may not have.
    Ownership owner=hal::sd::fileInfo(item.filePath,bytes,modified) && bytes
        ? services::gallery_receipt::classify(item.filePath,true) : Ownership::Unavailable;
    // Videos queued by older firmware have no owner line, but their resume record
    // names the account that queued them (and any old Send/Keep answer).
    // Keep Resume (1096 B) in PSRAM off net_task's 14 KiB static stack on ESP32.
    if(owner==Ownership::Unowned && video) {
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        struct OwnedResume {
            services::video_upload::Resume* value=static_cast<services::video_upload::Resume*>(
                heap_caps_malloc(sizeof(services::video_upload::Resume),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
            OwnedResume(){
                if(!value) value=static_cast<services::video_upload::Resume*>(malloc(sizeof(services::video_upload::Resume)));
                if(value) new(value) services::video_upload::Resume;
            }
            ~OwnedResume(){
                if(value){value->~Resume();heap_caps_free(value);}
            }
        } resume;
        if(!resume.value){
            strlcpy(item.lastError,"Alloc fail",sizeof(item.lastError));
            return {UploadResultKind::GlobalDeferral,0,false,5000};
        }
        if(services::video_upload::load(item.id,*resume.value)==services::video_upload::Load::Ready)
            owner=services::gallery_receipt::adoptLegacyRequest(item.filePath,resume.value->backendBinding);
#else
        services::video_upload::Resume resume;
        if(services::video_upload::load(item.id,resume)==services::video_upload::Load::Ready)
            owner=services::gallery_receipt::adoptLegacyRequest(item.filePath,resume.backendBinding);
#endif
    }
    if(owner==Ownership::Unavailable) return receiptFault("Cannot identify upload original");
    if(owner==Ownership::Foreign || owner==Ownership::Declined) {
        // The adoption prompt (or Settings) decides; the original stays on SD storage.
        if(!services::media_upload_index::forget(item.filePath)) return fault("Cannot retire pending request");
        strlcpy(item.lastError,"Owned by another account",sizeof(item.lastError));
        return {UploadResultKind::Withdrawn,0,false,0};
    }
    if(owner==Ownership::Unowned && !services::gallery_receipt::claimUnowned(item.filePath))
        return receiptFault("Cannot record media owner");
    // Already delivered to this account: retire without transmitting it. Videos
    // are not short-circuited: their admission request returns the existing
    // receipt before any media bytes, and they own resume records.
    if(owner==Ownership::SentHere && !video) {
        if(!services::media_upload_index::forget(item.filePath)) return fault("Cannot retire pending request");
        Serial.printf("[queue] %s already delivered to this account; retired without upload\n",item.id);
        return {UploadResultKind::HttpResponse,200,false,0};
    }
    if(revision!=core::secrets::backendRequest().revision) {
        strlcpy(item.lastError,"Account changed before upload",sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral,0,false,1000};
    }
    const auto result=video ? doVideoUpload(item) : doUpload(item,&pinned);
    if(result.kind==UploadResultKind::HttpResponse && result.httpCode>=200 &&
       result.httpCode<300 && (revision!=core::secrets::backendRequest().revision ||
       !services::gallery_receipt::remember(item.filePath,bytes,modified)||
       !services::media_upload_index::forget(item.filePath)))
        return receiptFault("Cannot persist upload receipt");
    return result;
}

UploadQueue::UploadResult UploadQueue::doUpload(QueueItem& item, const core::secrets::BackendRequest* pinned) {
    const uint32_t opStarted = millis();
    // F-C: the caller's pinned request (classify() ran against it); a direct
    // caller gets a fresh one. The key never changes mid-send.
    const auto request = pinned ? *pinned : core::secrets::backendRequest();
    const auto& config = request.backend;
    const char* liveUrl = config.url;
    const char* liveKey = config.apiKey;

    if (!liveUrl || !liveUrl[0] || !liveKey || !liveKey[0]) {
        strlcpy(item.lastError, "Backend credentials missing", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 60000u};
    }

    // Keep all multipart envelope strings, headers, status line, and TLS/TCP
    // client instances in PSRAM (~2.4 KiB saved off net_task's stack).
    struct DoUploadScratch {
        char host[64] = {0};
        char basePath[64] = {0};
        char preamble[512] = {0};
        char capturePart[160] = {0};
        char postamble[512] = {0};
        char endpoint[128] = {0};
        char clientMediaId[40] = {0};
        char idempHeaders[144] = {0};
        char headers[768] = {0};
        char statusBuf[96] = {0};
        services::WatchdogClient<WiFiClientSecure> secClient{30000u, 0u};
        services::WatchdogClient<WiFiClient>       plainClient{30000u, 0u};
    };
    void* scratchMem = heap_caps_malloc(sizeof(DoUploadScratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!scratchMem) scratchMem = malloc(sizeof(DoUploadScratch));
    if (!scratchMem) {
        strlcpy(item.lastError, "Alloc fail", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 5000u};
    }
    struct ScratchGuard {
        DoUploadScratch* p;
        ~ScratchGuard() { p->~DoUploadScratch(); heap_caps_free(p); }
    } scratchGuard{new (scratchMem) DoUploadScratch()};
    DoUploadScratch& s = *scratchGuard.p;
    auto uploadStop = [](void* ctx) -> bool {
        auto* self = static_cast<UploadQueue*>(ctx);
        return self->m_workerStop || self->m_uploadPaused;
    };
    s.secClient.setStopCheck(uploadStop, this);
    s.plainClient.setStopCheck(uploadStop, this);

    uint16_t port = 80;
    if (!parseUrl(liveUrl, s.host, sizeof(s.host), &port, s.basePath, sizeof(s.basePath))) {
        strlcpy(item.lastError, "Bad URL", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 60000u};
    }

    hal::sd::StreamReader reader;
    if (!hal::sd::openStream(item.filePath, &reader)) {
        strlcpy(item.lastError, "Cannot read media file", sizeof(item.lastError));
        return {UploadResultKind::LocalFailure, 0, false, 0};
    }
    const size_t fileSize = reader.size;
    auto closeFile = [&]() {
        hal::sd::closeStream(&reader);
    };
    services::media_upload::current().set(0,fileSize);

    const char* boundary = "----OrigamiBoundary7MA4YWxk";

    int preambleLen = snprintf(s.preamble, sizeof(s.preamble),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"media\"; filename=\"%s\"\r\n"
        "Content-Type: %s\r\n\r\n",
        boundary, item.fileName, item.mimeType);

    // Capture time is immutable queue metadata, independent of upload/retry time.
    // Emitted for both photo ("image") and voice_memo/audio ("audio") when known.
    if ((!strcmp(item.type, "image") || !strcmp(item.type, "audio")) && item.capturedAtUnix) {
        const time_t captured = static_cast<time_t>(item.capturedAtUnix);
        struct tm utc{};
        char iso[24] = {};
        if (gmtime_r(&captured, &utc) &&
            strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &utc)) {
            snprintf(s.capturePart, sizeof(s.capturePart),
                "--%s\r\nContent-Disposition: form-data; name=\"capturedAt\"\r\n\r\n%s\r\n",
                boundary, iso);
        }
    }

    // Postamble: platform + sessionId + optional upload intent & capture timestamp fields.
    int postambleLen;
    if (strcmp(item.type, "audio") == 0) {
        postambleLen = snprintf(s.postamble, sizeof(s.postamble),
            "\r\n--%s\r\n"
            "Content-Disposition: form-data; name=\"platform\"\r\n\r\n"
            "device\r\n"
            "--%s\r\n"
            "Content-Disposition: form-data; name=\"sessionId\"\r\n\r\n"
            "origami-device\r\n"
            "--%s\r\n"
            "Content-Disposition: form-data; name=\"agentMode\"\r\n\r\n"
            "timeline_only\r\n"
            "%s"
            "--%s--\r\n",
            boundary, boundary, boundary, s.capturePart, boundary);
    } else {
        postambleLen = snprintf(s.postamble, sizeof(s.postamble),
            "\r\n--%s\r\n"
            "Content-Disposition: form-data; name=\"platform\"\r\n\r\n"
            "device\r\n"
            "--%s\r\n"
            "Content-Disposition: form-data; name=\"sessionId\"\r\n\r\n"
            "origami-device\r\n"
            "%s"
            "--%s--\r\n",
            boundary, boundary, s.capturePart, boundary);
    }

    size_t contentLength = (size_t)preambleLen + fileSize + (size_t)postambleLen;

    if (preambleLen <= 0 || preambleLen >= (int)sizeof(s.preamble) ||
        postambleLen <= 0 || postambleLen >= (int)sizeof(s.postamble)) {
        closeFile();
        strlcpy(item.lastError, "Multipart format overflow", sizeof(item.lastError));
        return {UploadResultKind::PermanentItemFailure, 0, false, 0};
    }

    // HTTPS verifies against the shared CA store. An explicit HTTP endpoint
    // retains its plain client; failed TLS never downgrades to that client.
    const bool isHttps = (strncmp(liveUrl, "https://", 8) == 0);
    if (isHttps) s.secClient.useRootBundle();
    WiFiClient& client = isHttps ? (WiFiClient&)s.secClient : s.plainClient;

#if defined(ESP_PLATFORM) || defined(ARDUINO)
    auto waitTlsDmaReady = [&]() -> bool {
        if (!isHttps) return !(m_workerStop || m_uploadPaused);
        const uint32_t began = millis();
        while (heap_caps_get_free_size(MALLOC_CAP_DMA) < 6144 ||
               heap_caps_get_largest_free_block(MALLOC_CAP_DMA) < 2048) {
            if (m_workerStop || m_uploadPaused) return false;
            if ((uint32_t)(millis() - began) >= 500u) return false;
            core::watchdog::feed();
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        return !(m_workerStop || m_uploadPaused);
    };

    if (isHttps && !waitTlsDmaReady()) {
        closeFile();
        if (m_workerStop || m_uploadPaused) {
            strlcpy(item.lastError, "Aborted for voice", sizeof(item.lastError));
            return {UploadResultKind::Aborted, -1, false, 0};
        }
        strlcpy(item.lastError, "TLS DMA pressure", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 5000u};
    }
#endif

    static constexpr int32_t kConnectTimeoutMs = 2500;
    if (isHttps) s.secClient.setHandshakeTimeout(4);
    core::watchdog::feed();
    const uint32_t connectStarted = millis();
    bool connected = client.connect(s.host, port, kConnectTimeoutMs);
    if (!connected && isHttps && millis() - connectStarted >= 4000u &&
        !m_workerStop && !m_uploadPaused) {
        client.stop();
        s.secClient.setHandshakeTimeout(8);
        core::watchdog::feed();
        Serial.printf("[queue] Retrying stalled TLS connection before request\n");
        connected = client.connect(s.host, port, kConnectTimeoutMs);
    }
    if (!connected) {
        closeFile();
        strlcpy(item.lastError, "Connect failed", sizeof(item.lastError));
        Serial.printf("[queue] Connect to %s:%d failed\n", s.host, port);
        return {UploadResultKind::GlobalDeferral, -1, false, 5000u};
    }
    core::watchdog::feed();
    // F-C: no byte of this item goes out if the account changed while connecting.
    if (core::secrets::backendRequest().revision != request.revision) {
        client.stop();
        closeFile();
        strlcpy(item.lastError, "Account changed during upload", sizeof(item.lastError));
        Serial.printf("[queue] %s: account changed before sending; not sent\n", item.id);
        return {UploadResultKind::GlobalDeferral, -1, false, 1000u};
    }
    client.setNoDelay(true);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    client.setTimeout(1000);
#endif

    static constexpr size_t kUploadChunkBytes = 1024;
    uint8_t* buf = (uint8_t*)heap_caps_malloc(kUploadChunkBytes,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        client.stop();
        closeFile();
        strlcpy(item.lastError, "Buf alloc fail", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 5000u};
    }

    snprintf(s.endpoint, sizeof(s.endpoint), "%s/api/chat", s.basePath);

    auto writeAll = [&](const uint8_t* data, size_t size) {
        size_t offset = 0;
        const uint32_t started = millis();
        while (offset < size) {
            if (m_workerStop || m_uploadPaused || millis() - started >= 10000u) return false;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            if (isHttps && !waitTlsDmaReady()) return false;
#endif
            const size_t chunk = (size - offset < kUploadChunkBytes) ? size - offset : kUploadChunkBytes;
            const size_t written = client.write(data + offset, chunk);
            if (!written || written > chunk) return false;
            offset += written;
            core::watchdog::feed();
        }
        return true;
    };
    if (services::outbox::getClientMediaIdByPath(item.filePath, s.clientMediaId, sizeof(s.clientMediaId)) &&
        s.clientMediaId[0]) {
        snprintf(s.idempHeaders, sizeof(s.idempHeaders),
                 "Idempotency-Key: %s\r\nX-Client-Media-Id: %s\r\n",
                 s.clientMediaId, s.clientMediaId);
    }
    const int headerLen = snprintf(s.headers, sizeof(s.headers),
        "POST %s HTTP/1.1\r\nHost: %s\r\nX-Api-Key: %s\r\nX-Device-Id: %s\r\n%s"
        "Accept-Language: en\r\nContent-Type: multipart/form-data; boundary=%s\r\n"
        "Content-Length: %u\r\nConnection: close\r\n\r\n",
        s.endpoint, s.host, liveKey, core::device::id(), s.idempHeaders, boundary, (unsigned)contentLength);
    bool envelopeOk = headerLen > 0 && headerLen < (int)sizeof(s.headers) &&
        preambleLen > 0 && preambleLen < (int)sizeof(s.preamble) &&
        postambleLen > 0 && postambleLen < (int)sizeof(s.postamble) &&
        writeAll((const uint8_t*)s.headers, headerLen) &&
        writeAll((const uint8_t*)s.preamble, preambleLen);
    if (!envelopeOk) {
        client.stop(); heap_caps_free(buf); closeFile();
        strlcpy(item.lastError, "Request write failed", sizeof(item.lastError));
        return {m_workerStop || m_uploadPaused ? UploadResultKind::Aborted :
            UploadResultKind::RetryableFailure, -1, true, 0};
    }

    // The bounded read buffer lives in PSRAM rather than internal RAM or stack.
    size_t remaining = fileSize;
    reportProgress(item.id, 0, fileSize);
    bool writeOk = true;
    bool sdReadFailed = false;
    int chunkCount = 0;
    while (remaining > 0 && writeOk) {
        if (m_workerStop || m_uploadPaused) {  // voice/music wants the radio — yield now
            client.stop();
            heap_caps_free(buf);
            closeFile();
            strlcpy(item.lastError, "Aborted for voice", sizeof(item.lastError));
            return {UploadResultKind::Aborted, -1, false, 0};
        }
        size_t toRead = (remaining < kUploadChunkBytes) ? remaining : kUploadChunkBytes;
        size_t bytesRead = hal::sd::readStream(&reader, buf, toRead);
        if (bytesRead == 0 || bytesRead > toRead) { sdReadFailed = true; writeOk = false; break; }
        writeOk = writeAll(buf, bytesRead); // Network I/O holds no SPI lock.
        if(writeOk){
            remaining -= bytesRead;
            services::media_upload::current().set(fileSize-remaining,fileSize);
            reportProgress(item.id, fileSize-remaining, fileSize);
        }
        core::watchdog::feed();
        if ((++chunkCount & 7) == 0) vTaskDelay(0);
    }
    heap_caps_free(buf);
    closeFile();

    if (!writeOk || remaining != 0) {
        client.stop();
        const bool aborted = m_workerStop || m_uploadPaused;
        strlcpy(item.lastError, aborted ? "Aborted for voice" : (sdReadFailed ? "SD read failed" : "Write failed"), sizeof(item.lastError));
        if (aborted) return {UploadResultKind::Aborted, -1, false, 0};
        return UploadResult(UploadResultKind::RetryableFailure, -1, true, 0,
                            sdReadFailed ? uint8_t(4) : uint8_t(0),
                            "multipart", static_cast<uint32_t>(fileSize),
                            static_cast<uint32_t>(fileSize - remaining), 0,
                            static_cast<uint32_t>(millis() - opStarted), 0, false);
    }

    if (!writeAll((const uint8_t*)s.postamble, postambleLen)) {
        client.stop();
        strlcpy(item.lastError, "Multipart tail write failed", sizeof(item.lastError));
        return {m_workerStop || m_uploadPaused ? UploadResultKind::Aborted :
            UploadResultKind::RetryableFailure, -1, true, 0};
    }
    core::watchdog::feed();
    client.flush();
    core::watchdog::feed();

    uint32_t startMs = millis();
    static constexpr uint32_t kRespWaitMs = 30000;
    while (client.connected() && !client.available()) {
        if (m_workerStop || m_uploadPaused) {
            client.stop();
            strlcpy(item.lastError, "Aborted for voice", sizeof(item.lastError));
            return {UploadResultKind::Aborted, -1, false, 0};
        }
        if (millis() - startMs > kRespWaitMs) {
            client.stop();
            strlcpy(item.lastError, "Timeout", sizeof(item.lastError));
            return {UploadResultKind::RetryableFailure, -1, true, 0};
        }
        vTaskDelay(pdMS_TO_TICKS(2));
        core::watchdog::feed();
    }

    size_t idx = 0;
    bool complete = false;
    while (millis() - startMs < kRespWaitMs && idx < sizeof(s.statusBuf) - 1) {
        if (m_workerStop || m_uploadPaused) {
            client.stop();
            strlcpy(item.lastError, "Aborted for voice", sizeof(item.lastError));
            return {UploadResultKind::Aborted, -1, false, 0};
        }
        if (client.available()) {
            const int rawByte = client.read();
            if (rawByte < 0) {
                if (!client.connected()) break;
                vTaskDelay(pdMS_TO_TICKS(2));
            } else {
                const char c = static_cast<char>(rawByte);
                if (c == '\n') { complete = true; break; }
                s.statusBuf[idx++] = c;
            }
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        core::watchdog::feed();
    }
    int httpCode = -1;
    if (complete && idx >= 13 &&
        (!strncmp(s.statusBuf, "HTTP/1.1 ", 9) || !strncmp(s.statusBuf, "HTTP/1.0 ", 9)) &&
        s.statusBuf[9] >= '2' && s.statusBuf[9] <= '5' &&
        s.statusBuf[10] >= '0' && s.statusBuf[10] <= '9' &&
        s.statusBuf[11] >= '0' && s.statusBuf[11] <= '9' &&
        (s.statusBuf[12] == ' ' || s.statusBuf[12] == '\r')) {
        httpCode = (s.statusBuf[9]-'0')*100 + (s.statusBuf[10]-'0')*10 + s.statusBuf[11]-'0';
    }

    if (httpCode >= 200 && httpCode < 300) {
        // A status line alone is not a durable receipt. In particular, a
        // proxy's empty 200 or a lost response body must preserve local media.
        // Keep response scratch off the shared UploadQ/NetPoll internal stack.
        char* body=static_cast<char*>(heap_caps_malloc(1024,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        size_t length=0;
        size_t responseBytes=0, responseLine=0, maxResponseLine=0;
        bool responseEof=false;
        auto readByte=[&]() -> int {
            while (millis()-startMs<kRespWaitMs && !m_workerStop && !m_uploadPaused) {
                if (client.available()) {
                    const int c=client.read();
                    if(c<0) responseEof=true;
                    else {
                        ++responseBytes;
                        if(c=='\n') responseLine=0;
                        else if(++responseLine>maxResponseLine) maxResponseLine=responseLine;
                    }
                    return c;
                }
                if (!client.connected()) break;
                core::watchdog::feed();
                vTaskDelay(pdMS_TO_TICKS(2));
            }
            responseEof=true; return -1;
        };
        const bool framed=body && core::uploads::readReceiptBody(readByte,body,1024,length);
        const bool receipt=framed && core::uploads::validReceipt(body,length,item.type);
        if(!receipt) Serial.printf("[queue-receipt] allocated=%u framed=%u bytes=%u body=%u maxLine=%u eof=%u\n",
            body?1:0,framed?1:0,(unsigned)responseBytes,(unsigned)length,(unsigned)maxResponseLine,responseEof?1:0);
        heap_caps_free(body);
        if (!receipt) {
            client.stop();
            const bool aborted=m_workerStop || m_uploadPaused;
            strlcpy(item.lastError,aborted?"Aborted for voice":"Upload receipt missing or invalid",sizeof(item.lastError));
            return {aborted?UploadResultKind::Aborted:UploadResultKind::RetryableFailure,httpCode,true,0};
        }
    }
    client.stop();
    Serial.printf("[queue] Upload response: %d\n", httpCode);
    if (httpCode > 0) {
        snprintf(item.lastError, sizeof(item.lastError), "HTTP %d", httpCode);
        return {UploadResultKind::HttpResponse, httpCode, true, 0};
    }
    strlcpy(item.lastError, "No HTTP response", sizeof(item.lastError));
    return {UploadResultKind::RetryableFailure, -1, true, 0};
}

// ---------------------------------------------------------------------------
// Helpers (caller must hold m_mutex for the unlocked variants).
// ---------------------------------------------------------------------------

// Open: Kami holds an unfinished upload for it. This boot's started video, or one
// whose saved record names a session (from before a restart).
bool UploadQueue::videoOpenUnlocked(const QueueItem& item) const {
    if (strcmp(item.type, "video")) return false;
    if (!strcmp(item.id, m_openVideoId)) return true;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    return services::outbox::hasVideoSession(item.id);
#else
    return false;
#endif
}

int UploadQueue::findRunnableIndexUnlocked(uint32_t now) const {
    const int forced = forcedIndexUnlocked();
    if (forced >= 0) return forced;
    const bool videosHeld = m_videosHeld;
    const bool phoneRoute = m_phoneRoute;
    const bool fixturesOnly = m_testFixturesOnly;
    upload_queue_policy::TurnState turn;
    turn.quickTurnDue = m_quickTurnDue;
    turn.videoStartsBlocked = upload_queue_policy::deadlinePending(now, m_videoStartsAt);
    return upload_queue_policy::findRunnableIndex(
        m_items, m_count, now, QSTATUS_PENDING,
        [this](int i) { return !strcmp(m_items[i].type, "video"); },
        [this](int i) { return videoOpenUnlocked(m_items[i]); }, turn,
        [videosHeld, phoneRoute, fixturesOnly](const QueueItem& item) {
            const bool video = !strcmp(item.type, "video");
            return (videosHeld && video) || (phoneRoute && !video) ||
                   (fixturesOnly && !strstr(item.filePath, "/test-"));
        });
}

bool UploadQueue::hasRunnableItem() {
    MutexGuard g(m_mutex);
    if (!g.taken || m_uploadPaused || !m_items) return false;
    const uint32_t now = millis();
    if (forcedIndexUnlocked() < 0 && upload_queue_policy::deadlinePending(now, m_nextNetworkRetryAt)) return false;
    m_nextNetworkRetryAt = 0;
    return findRunnableIndexUnlocked(now) >= 0;
}

void UploadQueue::removeItemAtUnlocked(int index) {
    if (index < 0 || index >= m_count) return;
    if (!strcmp(m_items[index].id, m_openVideoId)) m_openVideoId[0] = 0;
    if(!strcmp(m_items[index].id,m_forcedItemId)) m_forcedItemId[0]=0;
    if(m_items[index].status==QSTATUS_UPLOADING) m_resetAfterFlight=false;
    for (int i = index; i < m_count - 1; i++) {
        m_items[i] = m_items[i + 1];
        m_sessionRetries[i] = m_sessionRetries[i + 1];
    }
    if (m_count > 0) m_sessionRetries[m_count - 1] = 0;
    m_count--;
}

void UploadQueue::retireFailedUnlocked(int index, int httpCode, uint32_t now) {
    QueueItem& item = m_items[index];
    snprintf(m_lastStatus, sizeof(m_lastStatus), "%s failed: %s", item.id, item.lastError);
    item.attemptsThisTurn = 0;
    if (item.deleteAfterUpload || !receiptBacked(item.filePath)) {
        item.status = QSTATUS_FAILED;  // no receipt to hold the reason
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        services::outbox::markFailedByPath(item.filePath, item.lastError);
#endif
        return;
    }
    if (services::gallery_receipt::recordFailure(item.filePath, httpCode == 413, item.lastError)) {
        dropVideoRecord(item);
        (void)services::media_upload_index::forget(item.filePath);  // the scans skip recorded failures
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        services::outbox::cancelByPath(item.filePath);
#endif
        removeItemAtUnlocked(index);
        services::photo_upload_backlog::changed();  // no longer counted as waiting
        services::failed_media::changed();
        return;
    }
    const uint32_t waitMs = upload_queue_policy::turnCooldownMs(4);
    Serial.printf("[queue] %s: failure not recorded; kept in the queue for %lu min\n",
                  item.id, (unsigned long)(waitMs / 60000u));
    item.status = QSTATUS_PENDING;
    item.nextEligibleAt = now + waitMs;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    services::outbox::markRetryByPath(item.filePath, waitMs, item.lastError);
#endif
    rotateItemToBackUnlocked(index);
}

void UploadQueue::rotateItemToBackUnlocked(int index) {
    upload_queue_policy::rotateToBack(m_items, m_count, index);
    upload_queue_policy::rotateToBack(m_sessionRetries, m_count, index);
}

void UploadQueue::deleteFileIfOwnedUnlocked(const QueueItem& item) {
    if (strcmp(item.type,"video") && item.deleteAfterUpload && item.filePath[0]) {
        (void)hal::sd::removeFile(item.filePath);
    }
}

uint32_t UploadQueue::jitteredDelayMs(uint32_t baseMs) {
    const uint32_t jitterRange = baseMs / 10u;
    return baseMs + (jitterRange ? (uint32_t)random(jitterRange) : 0u);
}

bool UploadQueue::isRetryable(int httpCode) {
    if (httpCode <= 0) return true;
    if (httpCode == 408) return true;
    if (httpCode == 429) return true;
    if (httpCode == 401) return true;
    if (httpCode >= 500) return true;
    return false;
}

int UploadQueue::forcedIndexUnlocked() const {
    if (!m_forcedItemId[0]) return -1;
    for (int i=0; i<m_count; ++i)
        if (m_items[i].status == QSTATUS_PENDING && !strcmp(m_items[i].id,m_forcedItemId))
            // Under the test backend even a Send-now item must be a fixture.
            return (m_testFixturesOnly && !strstr(m_items[i].filePath, "/test-")) ? -1 : i;
    return -1;
}

UploadQueue::View UploadQueue::view(const char* preferredId, int fallbackIndex) {
    MutexGuard g(m_mutex);
    View v;
    if (!g.taken || !m_items) return v;
    v.counts=countsUnlocked();
    v.count=m_count; v.paused=m_uploadPaused; v.resetPending=m_resetAfterFlight; v.signIn=m_signInRefusals>1;
    if (!m_count) return v;
    v.index=constrain(fallbackIndex,0,m_count-1);
    if (preferredId && preferredId[0]) for(int i=0;i<m_count;++i)
        if (!strcmp(m_items[i].id,preferredId)) { v.index=i; break; }
    v.item=m_items[v.index];
    v.forced=!strcmp(v.item.id,m_forcedItemId);
    const uint32_t now=millis();
    if (!v.forced) {
        for(uint32_t deadline : {v.item.nextEligibleAt,m_nextNetworkRetryAt,m_nextWorkerStartAt})
            if(upload_queue_policy::deadlinePending(now,deadline)) v.waitMs=max(v.waitMs,deadline-now);
    }
    return v;
}

static void clearRetryState(QueueItem& item) {
    item.attempts=0; item.attemptsThisTurn=0;
    item.lastAttemptAt=0; item.nextEligibleAt=0; item.lastError[0]=0;
    if(item.status!=QSTATUS_UPLOADING) item.status=QSTATUS_PENDING;
}

UploadQueue::ForceResult UploadQueue::forceSend(const char* id) {
    MutexGuard g(m_mutex);
    if (!g.taken || !id || !id[0]) return ForceResult::Missing;
    for(int i=0;i<m_count;++i) {
        QueueItem& item=m_items[i];
        if(strcmp(item.id,id)) continue;
        if(item.status==QSTATUS_UPLOADING || !strcmp(item.id,m_inFlightId)) return ForceResult::AlreadyUploading;
        if(forcedIndexUnlocked()>=0 && strcmp(m_forcedItemId,id)) return ForceResult::Busy;
        const QueueItem previous=item;
        if(!strcmp(item.type,"video")) {
            const auto backend=core::secrets::backendConfig();
            if(!backend.apiKey[0])return ForceResult::AccountRequired;
            if(services::video_upload::restart(item.id,item.fileName,backend)!=services::video_upload::Save::Saved)
                return ForceResult::StorageUnavailable;
            clearRetryState(item);
            m_sessionRetries[i]=0;
        }
        item.status=QSTATUS_PENDING;
        if(!saveManifestUnlocked()) {item=previous;return ForceResult::StorageUnavailable;}
        strlcpy(m_forcedItemId,id,sizeof(m_forcedItemId));
        m_nextWorkerStartAt=0;
        snprintf(m_lastStatus,sizeof(m_lastStatus),"Force send requested: %s",id);
        Serial.printf("[queue-control] force item=%s lifetime=%u turn=%u paused=%u\n",
                      id,item.attempts,item.attemptsThisTurn,m_uploadPaused.load());
        notifyWorker();
        return ForceResult::Scheduled;
    }
    return ForceResult::Missing;
}

bool UploadQueue::resetRetryHistory() {
    MutexGuard g(m_mutex);
    if(!g.taken || !m_items || !m_count) return false;
    m_resetAfterFlight=false;
    for(int i=0;i<m_count;++i) {
        if(m_items[i].status==QSTATUS_UPLOADING) m_resetAfterFlight=true;
        clearRetryState(m_items[i]);
        m_sessionRetries[i]=0;
    }
    m_forcedItemId[0]=0;
    m_nextNetworkRetryAt=0; m_nextWorkerStartAt=0; m_externalTransientStreak=0; m_transientTurn=0;
    m_quickTurnDue=false; m_videoRefusals=0; m_videoStartsAt=0;
    snprintf(m_lastStatus,sizeof(m_lastStatus),"Queue retry history reset");
    Serial.printf("[queue-control] reset count=%d afterFlight=%u paused=%u files=preserved\n",
                  m_count,m_resetAfterFlight,m_uploadPaused.load());
    saveManifestUnlocked();
    notifyWorker();
    return true;
}

bool UploadQueue::applyResetAfterFlightUnlocked(QueueItem& item, bool succeeded) {
    if(!m_resetAfterFlight) return false;
    m_resetAfterFlight=false;
    if(succeeded) return false; // Completed media must not be uploaded twice.
    clearRetryState(item); item.status=QSTATUS_PENDING;
    Serial.printf("[queue-control] reset applied after flight item=%s oldResultIgnored=1\n",item.id);
    return true;
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
UploadQueue* UploadQueue::controlPreviewForDevelopment() {
    // Isolated RAM fixture: never registered with upload_manager; no SD or HTTP.
    static UploadQueue q;
    q.m_testMode=true;
    if(!q.m_mutex) q.m_mutex=xSemaphoreCreateMutex();
    if(!q.m_items) q.m_items=(QueueItem*)heap_caps_calloc(2,sizeof(QueueItem),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!q.m_mutex || !q.m_items) return nullptr;
    MutexGuard g(q.m_mutex);
    q.m_count=2; q.m_initialized=true; q.m_forcedItemId[0]=0; q.m_resetAfterFlight=false;
    q.m_nextNetworkRetryAt=0; q.m_nextWorkerStartAt=0;
    memset(q.m_items,0,2*sizeof(QueueItem));
    for(int i=0;i<2;++i) {
        snprintf(q.m_items[i].id,sizeof(q.m_items[i].id),"sample-%d",i+1);
        snprintf(q.m_items[i].fileName,sizeof(q.m_items[i].fileName),"Sample clip %d",i+1);
        q.m_items[i].attempts=i?4:12;
        q.m_items[i].nextEligibleAt=millis()+(i?300000u:3600000u);
        strlcpy(q.m_items[i].lastError,"HTTP 503",sizeof(q.m_items[i].lastError));
    }
    return &q;
}

bool UploadQueue::testControlsForDevelopment() {
    UploadQueue q;
    q.m_testMode=true;
    q.m_mutex=xSemaphoreCreateMutex();
    q.m_items=(QueueItem*)heap_caps_calloc(3,sizeof(QueueItem),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!q.m_mutex || !q.m_items) {
        if(q.m_mutex) vSemaphoreDelete(q.m_mutex);
        heap_caps_free(q.m_items); return false;
    }
    q.m_count=3; q.m_initialized=true; q.m_uploadPaused=true;
    for(int i=0;i<3;++i) {
        snprintf(q.m_items[i].id,sizeof(q.m_items[i].id),"test-%d",i);
        snprintf(q.m_items[i].filePath,sizeof(q.m_items[i].filePath),"/test-%d.wav",i);
        q.m_items[i].attempts=12; q.m_items[i].attemptsThisTurn=i==0?2:0;
        q.m_items[i].nextEligibleAt=millis()+3600000u;
        strlcpy(q.m_items[i].lastError,"HTTP 503",sizeof(q.m_items[i].lastError));
    }
    bool pass=true;
    auto check=[&](bool ok,const char* name) {
        Serial.printf("[queue-test] %s pass=%u\n",name,ok); pass &= ok;
    };
    q.m_nextNetworkRetryAt=millis()+60000u;
    check(q.forceSend("missing")==ForceResult::Missing,"stale ID rejected");
    check(q.forceSend("test-1")==ForceResult::Scheduled && q.findRunnableIndexUnlocked(millis())==1,
          "force bypasses global and partial-turn cooldown");
    check(q.m_items[1].attempts==12 && q.m_uploadPaused,"force preserves budget and resource pause");
    check(q.forceSend("test-2")==ForceResult::Busy,"second force cannot replace pending target");
    q.rotateItemToBackUnlocked(0);
    check(q.view("test-1").index==0 && !strcmp(q.view("test-1").item.filePath,"/test-1.wav"),"selection survives rotation");
    q.m_items[0].status=QSTATUS_UPLOADING; q.m_forcedItemId[0]=0;
    check(q.forceSend("test-1")==ForceResult::AlreadyUploading,"no duplicate in-flight request");
    check(q.resetRetryHistory() && q.m_resetAfterFlight && q.m_items[0].status==QSTATUS_UPLOADING,"reset defers active result");
    for(int i=0;i<3;++i) check(q.m_items[i].attempts==0 && q.m_items[i].attemptsThisTurn==0 &&
        q.m_items[i].nextEligibleAt==0 && !q.m_items[i].lastError[0] && q.m_items[i].filePath[0],"reset preserves item and clears history");
    check(q.m_uploadPaused && !q.m_nextNetworkRetryAt && !q.m_nextWorkerStartAt,"reset preserves ownership and clears global waits");
    check(q.applyResetAfterFlightUnlocked(q.m_items[0],false) && q.m_items[0].status==QSTATUS_PENDING &&
          q.m_items[0].attempts==0,"old failure cannot undo reset");
    q.m_items[0].status=QSTATUS_UPLOADING; q.resetRetryHistory();
    check(!q.applyResetAfterFlightUnlocked(q.m_items[0],true) && !q.m_resetAfterFlight,"success still completes after reset");
    q.m_items[0].status=QSTATUS_PENDING; q.forceSend("test-1"); q.removeItemAtUnlocked(0);
    check(!q.m_forcedItemId[0] && q.m_count==2,"removed target cancels force");
    q.m_count=0; check(!q.resetRetryHistory() && q.view("").index<0,"empty queue controls");
    heap_caps_free(q.m_items); vSemaphoreDelete(q.m_mutex);
    return pass;
}
#endif

void UploadQueue::reportProgress(const char* id, uint32_t sent, uint32_t total) {
    if (!id || !total) return;
    portENTER_CRITICAL(&m_progressMux);
    strlcpy(m_progressId, id, sizeof(m_progressId));
    m_progressSent = sent > total ? total : sent;
    m_progressTotal = total;
    portEXIT_CRITICAL(&m_progressMux);
}

UploadQueue::ItemProgress UploadQueue::itemProgress() const {
    char id[sizeof(m_progressId)];
    ItemProgress out;
    portENTER_CRITICAL(&m_progressMux);
    memcpy(id, m_progressId, sizeof(id));
    out.sent = m_progressSent;
    out.total = m_progressTotal;
    portEXIT_CRITICAL(&m_progressMux);
    if (!id[0] || !out.total) return {};
    // Completed or cancelled items leave the queue; their progress goes with them.
    MutexGuard g(m_mutex, pdMS_TO_TICKS(5));
    if (!g.taken || !m_items) return {};
    for (int i = 0; i < m_count; i++)
        if (!strcmp(m_items[i].id, id) && m_items[i].status != QSTATUS_FAILED) { out.valid = true; return out; }
    return {};
}

UploadQueue::Counts UploadQueue::counts() const {
    MutexGuard g(m_mutex);
    return g.taken ? countsUnlocked() : Counts{};
}

bool UploadQueue::containsFile(const char* path) const {
    MutexGuard g(m_mutex);
    if(!g.taken || !path) return false;
    for(int i=0;i<m_count;++i)if(!strcmp(m_items[i].filePath,path))return true;
    return !strcmp(m_inFlightPath,path);
}

UploadQueue::Counts UploadQueue::countsUnlocked() const {
    Counts result;
    if (!m_items) return result;
    result.confirmed = m_confirmedCount;
    result.confirmedPhotos = m_confirmedPhotos;
    result.total = m_count;
    for (int i = 0; i < m_count; i++) {
        if(isGalleryMedia(m_items[i])) ++result.photos;
        const bool erred = m_items[i].lastError[0] && strncmp(m_items[i].lastError,"Aborted",7);
        if (m_items[i].status == QSTATUS_PENDING) {
            ++result.pending;
            if (erred) ++result.retrying;
            if (!strcmp(m_items[i].type, "video")) ++result.videos;
        }
        if (m_items[i].status == QSTATUS_UPLOADING) {
            ++result.active;
            if (!strcmp(m_items[i].type, "video")) ++result.activeVideos;
        }
        // An in-flight retry keeps its previous error until it succeeds.
        if (erred && (m_items[i].status == QSTATUS_PENDING || m_items[i].status == QSTATUS_UPLOADING))
            ++result.stalled;
        if (m_items[i].status == QSTATUS_FAILED) ++result.failed;
    }
    return result;
}

void UploadQueue::dumpDebugState() {
    MutexGuard g(m_mutex);
    if (!g.taken || !m_items) {
        Serial.println("QUEUE STATUS unavailable");
        return;
    }
    const uint32_t now = millis();
    Serial.printf("QUEUE STATUS count=%d pending=%d worker=%u metadata=PSRAM paused=%u\n",
                  m_count, countsUnlocked().pending, workerRunning() ? 1u : 0u, m_uploadPaused.load() ? 1u : 0u);
    for (int i = 0; i < m_count; i++) {
        const QueueItem& item = m_items[i];
        const uint32_t waitMs = upload_queue_policy::deadlinePending(now, item.nextEligibleAt)
            ? item.nextEligibleAt - now : 0u;
        Serial.printf("QUEUE ITEM index=%d id=%s status=%u lifetime=%u turn=%u "
                      "waitMs=%lu path=%s error=%s\n",
                      i, item.id, (unsigned)item.status, (unsigned)item.attempts,
                      (unsigned)item.attemptsThisTurn, (unsigned long)waitMs,
                      item.filePath, item.lastError);
    }
    services::outbox::dumpDebugState();
}

void UploadQueue::setUploadPaused(bool paused) {
  m_uploadPaused = paused;
}

bool UploadQueue::workerRunning() const {
  portENTER_CRITICAL(&m_workerMux);
  const bool running = m_workerPhase != WorkerPhase::Idle;
  portEXIT_CRITICAL(&m_workerMux);
  return running;
}

void UploadQueue::notifyWorker() {
  services::net_actor::wake();
}

void UploadQueue::retireWorker() {
  portENTER_CRITICAL(&m_workerMux);
  m_workerPhase = WorkerPhase::Retiring;
  portEXIT_CRITICAL(&m_workerMux);
  if (m_networkHeld) {
    m_networkHeld = false;
    if (m_networkRelease) m_networkRelease();
  }
  portENTER_CRITICAL(&m_workerMux);
  m_worker = nullptr;
  m_workerPhase = WorkerPhase::Idle;
  portEXIT_CRITICAL(&m_workerMux);
}

void UploadQueue::requestStopForVoice() {
  portENTER_CRITICAL(&m_workerMux);
  m_uploadPaused = true;
  m_workerStop = true;
  portEXIT_CRITICAL(&m_workerMux);
  notifyWorker();
}

bool UploadQueue::stopWorkerForVoice(uint32_t timeoutMs) {
  requestStopForVoice();
  if (!workerRunning() || services::net_actor::isActorTask()) return !workerRunning();
  const uint32_t startedMs = millis();
  while (workerRunning() && (uint32_t)(millis() - startedMs) < timeoutMs)
    vTaskDelay(pdMS_TO_TICKS(10));
  if (workerRunning()) {
    portENTER_CRITICAL(&m_workerMux);
    m_workerStop = false;
    m_uploadPaused = false;
    portEXIT_CRITICAL(&m_workerMux);
    Serial.printf("[queue] Voice pause timed out after %lu ms\n",
                  (unsigned long)(millis() - startedMs));
    return false;
  }
  Serial.printf("[queue] Worker stopped for voice in %lu ms\n",
                (unsigned long)(millis() - startedMs));
  return true;
}

bool UploadQueue::resumeWorker() {
  portENTER_CRITICAL(&m_workerMux);
  m_uploadPaused = false;
  m_workerStop = false;
  portEXIT_CRITICAL(&m_workerMux);
  notifyWorker();
  return true;
}

void UploadQueue::clearPendingItems() {
  if (!m_initialized) return;
  MutexGuard g(m_mutex);
  bool changed = false;
  for (int i = m_count - 1; i >= 0; i--) {
    if (m_items[i].status != QSTATUS_PENDING) continue;
    if(!services::gallery_receipt::suppress(m_items[i].filePath))continue;
    if(!services::media_upload_index::forget(m_items[i].filePath))continue;
    Serial.printf("[queue] Dropping pending %s for voice priority\n", m_items[i].id);
    services::outbox::cancelByPath(m_items[i].filePath);
    deleteFileIfOwnedUnlocked(m_items[i]);
    dropVideoRecord(m_items[i]);
    removeItemAtUnlocked(i);
    changed = true;
  }
  if (changed) {
    saveManifestUnlocked();
    snprintf(m_lastStatus, sizeof(m_lastStatus), "Pending cleared (voice)");
  }
}

void UploadQueue::cancelAll() {
  MutexGuard g(m_mutex);
  m_forcedItemId[0]=0; m_resetAfterFlight=false;
  for (int i = m_count-1; i >= 0; --i) {
    if(!services::gallery_receipt::suppress(m_items[i].filePath))continue;
    if(!services::media_upload_index::forget(m_items[i].filePath))continue;
    services::outbox::cancelByPath(m_items[i].filePath);
    deleteFileIfOwnedUnlocked(m_items[i]);
    dropVideoRecord(m_items[i]);
    removeItemAtUnlocked(i);
  }
  saveManifestUnlocked();
  if(m_count) {
    snprintf(m_lastStatus,sizeof(m_lastStatus),"Cancel incomplete: storage unavailable");
    Serial.printf("[queue] Cancellation retained %d items: metadata unavailable\n",m_count);
  } else {
    snprintf(m_lastStatus, sizeof(m_lastStatus), "Queue cleared");
    Serial.println("[queue] All items cancelled");
  }
}

int UploadQueue::videoSlotsUsedUnlocked() const {
  int videos = 0;
  for (int i = 0; i < m_count; i++) if (!strcmp(m_items[i].type, "video")) ++videos;
  return videos;
}

bool UploadQueue::hasSlotFor(bool video) {
  MutexGuard g(m_mutex);
  if (!g.taken || !m_items) return false;
  return m_count < UPLOAD_QUEUE_CAPACITY && (!video || videoSlotsUsedUnlocked() < UPLOAD_QUEUE_MAX_ITEMS);
}

bool UploadQueue::claimForPhone(QueueItem& out, bool allowUserMedia) {
  if (!m_initialized || !m_items) return false;
  MutexGuard g(m_mutex);
  if (!g.taken || m_uploadPaused) return false;
  const uint32_t now = millis();
  for (int i = 0; i < m_count; i++) {
    QueueItem& item = m_items[i];
    if (item.status != QSTATUS_PENDING || !strcmp(item.type, "video")) continue;
    // Test fixtures only (development test backend): file name starts "test-".
    const char* base = strrchr(item.filePath, '/');
    if (!allowUserMedia && strncmp(base ? base + 1 : item.filePath, "test-", 5) != 0) continue;
    if (item.nextEligibleAt && int32_t(now - item.nextEligibleAt) < 0) continue;
    item.status = QSTATUS_UPLOADING;
    item.lastAttemptAt = now;
    out = item;
    snprintf(m_lastStatus, sizeof(m_lastStatus), "%s via phone", item.id);
    Serial.printf("[queue] %s claimed for phone uplink\n", item.id);
    return true;
  }
  return false;
}

void UploadQueue::phoneTransferDone(const char* filePath, bool delivered, uint32_t retryMs) {
  if (!m_initialized || !filePath || !m_items) return;
  MutexGuard g(m_mutex);
  if (!g.taken) return;
  for (int i = 0; i < m_count; i++) {
    QueueItem& live = m_items[i];
    if (strcmp(live.filePath, filePath) != 0 || live.status != QSTATUS_UPLOADING) continue;
    if (delivered) {
      Serial.printf("[queue] %s uploaded OK (phone receipt)\n", live.id);
      snprintf(m_lastStatus, sizeof(m_lastStatus), "%s uploaded OK", live.id);
      ++m_confirmedCount;
      if (isGalleryMedia(live)) ++m_confirmedPhotos;
      if (!strcmp(m_deliveryPath, live.filePath)) m_deliveryConfirmed = true;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
      services::outbox::markDoneByPath(live.filePath);
#endif
      // Same completion as a Wi-Fi upload (doUploadStep): owned temp file,
      // video resume record and retry counter go with the item.
      m_sessionRetries[i] = 0;
      deleteFileIfOwnedUnlocked(live);
      dropVideoRecord(live);
      removeItemAtUnlocked(i);
    } else {
      live.status = QSTATUS_PENDING;
      live.nextEligibleAt = millis() + retryMs;
      snprintf(m_lastStatus, sizeof(m_lastStatus), "%s phone retry", live.id);
    }
    saveManifestUnlocked();
    return;
  }
}

bool UploadQueue::markDeliveredByPhone(const char* filePath) {
  if (!m_initialized || !filePath || !filePath[0] || !m_items) return false;
  MutexGuard g(m_mutex);
  if (!g.taken) return false;
  for (int i = 0; i < m_count; i++) {
    if (strcmp(m_items[i].filePath, filePath) != 0) continue;
    if (m_items[i].status == QSTATUS_UPLOADING) return false;
    Serial.printf("[queue] %s delivered by the phone (hotspot)\n", m_items[i].id);
    ++m_confirmedCount;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    services::outbox::markDoneByPath(filePath);
#endif
    // A video the phone delivered over the hotspot: its resume record goes too.
    m_sessionRetries[i] = 0;
    dropVideoRecord(m_items[i]);
    removeItemAtUnlocked(i);
    saveManifestUnlocked();
    return true;
  }
  return false;
}

bool UploadQueue::removeByFilePath(const char* filePath) {
  if (!m_initialized || !filePath || !filePath[0]) return false;
  MutexGuard g(m_mutex);
  for (int i = 0; i < m_count; i++) {
    if (strcmp(m_items[i].filePath, filePath) != 0) continue;
    if (m_items[i].status == QSTATUS_UPLOADING) return false;
    if(!services::media_upload_index::forget(filePath))return false;
    Serial.printf("[queue] Removing item for deleted file: %s\n", filePath);
    services::outbox::cancelByPath(filePath);
    dropVideoRecord(m_items[i]);
    removeItemAtUnlocked(i);
    saveManifestUnlocked();
    snprintf(m_lastStatus, sizeof(m_lastStatus), "Recording deleted");
    return true;
  }
  services::outbox::cancelByPath(filePath);
  services::media_upload_index::forget(filePath); // Unscheduled durable overflow.
  return false;
}

void UploadQueue::cleanVideoRecords(uint32_t nowMs) {
  if (!m_initialized || upload_queue_policy::deadlinePending(nowMs, m_nextRecordCleanAt)) return;
  char id[sizeof(QueueItem::id)], binding[65], path[sizeof(QueueItem::filePath)];
  if (!services::outbox::videoResumeAt(m_recordCursor, id, sizeof(id), binding, sizeof(binding))) {
    m_recordCursor = 0;
    m_nextRecordCleanAt = nowMs + 60000u;
    return;
  }
  auto queued = [&] {  // m_mutex held
    if (!strcasecmp(id, m_inFlightId)) return true;
    for (int i = 0; i < m_count; ++i) if (!strcasecmp(m_items[i].id, id)) return true;
    return false;
  };
  {
    MutexGuard g(m_mutex);
    if (!g.taken) return;
    if (queued()) { ++m_recordCursor; return; }
  }
  snprintf(path, sizeof(path), "/videos/%s", id);
  const auto source = hal::sd::pathState(path);
  if (source == hal::sd::PathState::Error) { ++m_recordCursor; return; }
  if (source == hal::sd::PathState::Present) {
    // For videos queued by older firmware this record is the only note of whose
    // they are. Keep it until that is written in the video's receipt.
    using Ownership = services::gallery_receipt::Ownership;
    const auto owner = services::gallery_receipt::adoptLegacyRequest(path, binding);
    if (owner == Ownership::Unavailable || owner == Ownership::Unowned) { ++m_recordCursor; return; }
  }
  MutexGuard g(m_mutex);
  if (!g.taken) return;
  if (queued() || !services::video_upload::erase(id)) { ++m_recordCursor; return; }
  Serial.printf("[queue] Cleared leftover resume record %s\n", id);  // The next one moves into this position.
}

bool UploadQueue::parseUrl(const char* url, char* host, size_t hostLen,
                           uint16_t* port, char* path, size_t pathLen) {
    const char* p = url;
    *port = 80;
    host[0] = '\0';
    path[0] = '\0';

    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    } else if (strncmp(p, "https://", 8) == 0) {
        p += 8;
        *port = 443;
    }

    const char* colon = strchr(p, ':');
    const char* slash = strchr(p, '/');

    if (colon && (!slash || colon < slash)) {
        size_t hLen = colon - p;
        if (hLen >= hostLen) hLen = hostLen - 1;
        strncpy(host, p, hLen);
        host[hLen] = '\0';
        *port = (uint16_t)atoi(colon + 1);
        if (slash) {
            strlcpy(path, slash, pathLen);
        }
    } else if (slash) {
        size_t hLen = slash - p;
        if (hLen >= hostLen) hLen = hostLen - 1;
        strncpy(host, p, hLen);
        host[hLen] = '\0';
        strlcpy(path, slash, pathLen);
    } else {
        strlcpy(host, p, hostLen);
    }

    size_t pLen = strlen(path);
    if (pLen == 1 && path[0] == '/') {
        path[0] = '\0';
    }

    return host[0] != '\0';
}

UploadQueue::UploadResult UploadQueue::doVideoUpload(QueueItem& item) {
    struct Context {UploadQueue* queue;const QueueItem* item;uint32_t checked;uint32_t lastSent;};
    Context context{this,&item,millis()-10u,0u};
    const auto result=services::video_upload::advance(item.id,item.filePath,[](void* opaque){
        auto& c=*static_cast<Context*>(opaque);
        if(c.queue->m_workerStop||c.queue->m_uploadPaused)return false;
        const uint32_t now=millis();
        if(uint32_t(now-c.checked)<10u)return true;
        c.checked=now;
        core::watchdog::feed();
        {
            MutexGuard guard(c.queue->m_mutex);
            if(!guard.taken)return false;
            bool live=false;
            for(int i=0;i<c.queue->m_count;++i){
                const auto& it=c.queue->m_items[i];
                if(it.status==QSTATUS_UPLOADING&&!strcmp(it.id,c.item->id)&&!strcmp(it.filePath,c.item->filePath)){live=true;break;}
            }
            if(!live)return false;
        }
        vTaskDelay(1); // Yield outside queue/SPI locks; never spawn another worker.
        return !c.queue->m_workerStop&&!c.queue->m_uploadPaused;
    },&context,[](void* opaque,uint32_t sent,uint32_t total){
        auto& c=*static_cast<Context*>(opaque);
        c.lastSent=sent;
        c.queue->reportProgress(c.item->id,sent,total);
    });
    strlcpy(item.lastError,result.reason,sizeof(item.lastError));
    using services::video_upload::Step;
#if defined(ESP_PLATFORM) || defined(ARDUINO)
    if((result.step==Step::Progress||result.step==Step::Complete)&&context.lastSent>0u) {
        (void)services::outbox::updateTusOffset(item.filePath, context.lastSent, false);
    }
#endif
    switch(result.step){
        case Step::Complete:
            return UploadResult(UploadResultKind::HttpResponse,200,true,0,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,result.madeProgress);
        case Step::Progress:
            return UploadResult(UploadResultKind::Progress,int(result.httpStatus),false,result.waitMs,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,result.madeProgress);
        case Step::Retry:
            return UploadResult(result.sessionRetry?UploadResultKind::SessionRetry:UploadResultKind::RetryableFailure,int(result.httpStatus),!result.sessionRetry,result.waitMs,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,false);
        case Step::Deferred:
            return UploadResult(result.sessionRetry?UploadResultKind::SessionRetry:UploadResultKind::GlobalDeferral,int(result.httpStatus),false,result.waitMs,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,false);
        case Step::LocalFault:
            return UploadResult(UploadResultKind::LocalFailure,0,false,0,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,false);
        case Step::SignIn:
            return UploadResult(UploadResultKind::SignInRequired,int(result.httpStatus),false,0,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,false);
        case Step::Restarted: {
            UploadResult restarted(UploadResultKind::SessionRetry,0,false,result.waitMs,0,result.stage);
            restarted.restarted=true;
            return restarted;
        }
        case Step::Cancelled:
            return UploadResult(UploadResultKind::Aborted,int(result.httpStatus),false,0,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,false);
        case Step::Rejected:
            return UploadResult(UploadResultKind::PermanentItemFailure,int(result.httpStatus),false,0,0,result.stage,result.size,result.offset,result.chunkBytes,result.elapsedMs,result.tlsErr,false);
    }
    return {UploadResultKind::RetryableFailure,0,false,0};
}

UploadQueue::VideoEnqueue UploadQueue::enqueueVideo(const char* filePath) {
    using namespace services::video_upload;
    if(!m_initialized||!m_items)return VideoEnqueue::StorageUnavailable;
    if(!filePath||strncmp(filePath,"/videos/",8)||strnlen(filePath,sizeof(QueueItem::filePath))>=sizeof(QueueItem::filePath))return VideoEnqueue::Invalid;
    const char* name=filePath+8;
    if(!name[0]||name[0]=='.'||strnlen(name,kQueueIdCapacity)>=kQueueIdCapacity)return VideoEnqueue::Invalid;
    struct Owned {
        Resume* value=static_cast<Resume*>(heap_caps_malloc(sizeof(Resume),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        Owned(){if(value)new(value)Resume;}
        ~Owned(){if(value){value->~Resume();heap_caps_free(value);}}
    } owned;
    if(!owned.value)return VideoEnqueue::StorageUnavailable;
    Resume& record=*owned.value;
    strlcpy(record.media.name,name,sizeof(record.media.name));
    record.media.bytes=1;memset(record.media.sha256,'0',64);
    if(!core::video_upload::validIdentity(record.media))return VideoEnqueue::Invalid;
    record.media.bytes=0;record.media.sha256[0]=0;
    const auto backend=core::secrets::backendConfig();
    if(!binding(backend,record.backendBinding))return VideoEnqueue::AccountRequired;
    {
        MutexGuard guard(m_mutex);
        if(!guard.taken)return VideoEnqueue::Busy;
        if(mutationBlocksUnlocked(filePath))return VideoEnqueue::Busy;
        if(!strcasecmp(name,m_inFlightId))return VideoEnqueue::Busy;
        for(int i=0;i<m_count;++i){
            auto& item=m_items[i];
            if(strcasecmp(item.id,name))continue;
            if(strcmp(item.type,"video")||strcmp(item.filePath,filePath))return VideoEnqueue::Invalid;
            if(load(name,record)!=Load::Ready)return VideoEnqueue::StorageUnavailable;
            // Worker verifies stable ownership or requests the one-time decision.
            if (item.status != QSTATUS_FAILED) return VideoEnqueue::AlreadyQueued;
            const QueueItem previous = item;
            clearRetryState(item);
            m_sessionRetries[i] = 0;
            if (!saveManifestUnlocked()) {
                item = previous;
                return VideoEnqueue::StorageUnavailable;
            }
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::mirrorUploadEnqueue("video", filePath, "video/x-msvideo", false, 0u);
#endif
            notifyWorker();
            return VideoEnqueue::Queued;
        }
        size_t bytes=0;uint32_t modified=0;
        if(!hal::sd::fileInfo(filePath,bytes,modified))return VideoEnqueue::StorageUnavailable;
        if(!bytes||bytes>core::video_upload::kMaximumBytes)return VideoEnqueue::Invalid;
        const uint32_t videoCapturedAt = modified >= 1577836800u ? modified : 0u;
        if(!services::media_upload_index::remember("video",filePath,"video/x-msvideo",false,videoCapturedAt))return VideoEnqueue::StorageUnavailable;
        if(m_count>=UPLOAD_QUEUE_CAPACITY||videoSlotsUsedUnlocked()>=UPLOAD_QUEUE_MAX_ITEMS){
            // The automatic refill skips recorded failures; this request is a new start.
            (void)services::gallery_receipt::clearFailure(filePath);
#if defined(ESP_PLATFORM) || defined(ARDUINO)
            services::outbox::mirrorUploadEnqueue("video", filePath, "video/x-msvideo", false, videoCapturedAt,
                                                  nullptr, record.backendBinding, false);
#endif
            return VideoEnqueue::Queued;
        }
        // This is an explicit fresh request with no live/in-flight owner. Never
        // reuse a previous hash/receipt for potentially replaced source bytes.
        if(!erase(name)||save(name,record)!=Save::Saved)return VideoEnqueue::StorageUnavailable;
        QueueItem& item=m_items[m_count];memset(&item,0,sizeof(item));
        strlcpy(item.id,name,sizeof(item.id));strlcpy(item.type,"video",sizeof(item.type));
        strlcpy(item.filePath,filePath,sizeof(item.filePath));strlcpy(item.fileName,name,sizeof(item.fileName));
        strlcpy(item.mimeType,"video/x-msvideo",sizeof(item.mimeType));
        item.createdAt=millis();item.capturedAtUnix=videoCapturedAt;item.status=QSTATUS_PENDING;item.deleteAfterUpload=false;
        m_sessionRetries[m_count]=0;
        ++m_count;
        if(!saveManifestUnlocked()){
            --m_count; // Keep resume metadata: boot may recover the new manifest.
            return VideoEnqueue::StorageUnavailable;
        }
#if defined(ESP_PLATFORM) || defined(ARDUINO)
        services::outbox::mirrorUploadEnqueue("video", filePath, "video/x-msvideo", false, videoCapturedAt,
                                              nullptr, record.backendBinding, false);
#endif
        snprintf(m_lastStatus,sizeof(m_lastStatus),"Video queued: %s",name);
    }
    notifyWorker();return VideoEnqueue::Queued;
}

namespace {
bool withinUploadPath(const char* path,const char* root) {
    const size_t n=strlen(root);
    return n&&(!strcmp(root,"/")||(!strncasecmp(path,root,n)&&(path[n]==0||path[n]=='/')));
}
bool forgetVideoSource(const char* path) {
    // A stale backup manifest must not reuse an old hash/receipt after this
    // exact source is replaced. Camera originals are flat /videos/*.avi IDs.
    if(strncasecmp(path,"/videos/",8))return true;
    const char* name=path+8;const size_t n=strlen(name);
    if(n<5||n>=24||name[0]=='.'||strcasecmp(name+n-4,".avi"))return true;
    for(size_t i=0;i<n;++i){const char c=name[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.'))return true;
    }
    return services::video_upload::erase(name);
}
}
bool UploadQueue::mutationBlocksUnlocked(const char* path) const {
    return m_mutationPath[0]&&(withinUploadPath(path,m_mutationPath)||withinUploadPath(m_mutationPath,path));
}
UploadQueue::MutationResult UploadQueue::beginFileMutation(const char* path,bool removePending,int& removed) {
    removed=0;
    if(!path||path[0]!='/'||strnlen(path,sizeof(m_mutationPath))>=sizeof(m_mutationPath))return MutationResult::Invalid;
    char normalized[sizeof(m_mutationPath)];strlcpy(normalized,path,sizeof(normalized));
    size_t n=strlen(normalized);while(n>1&&normalized[n-1]=='/')normalized[--n]=0;
    if(strstr(normalized,"//")||strstr(normalized,"/../")||strstr(normalized,"/./")||
       (n>=3&&!strcmp(normalized+n-3,"/.."))||(n>=2&&!strcmp(normalized+n-2,"/.")))return MutationResult::Invalid;
    for(size_t i=0;i<n;++i)if(static_cast<unsigned char>(normalized[i])<32)return MutationResult::Invalid;
    MutexGuard guard(m_mutex);
    if(!guard.taken)return MutationResult::Busy;
    if(!m_initialized||!m_items)return MutationResult::StorageUnavailable;
    if(m_mutationPath[0]||(m_inFlightPath[0]&&withinUploadPath(m_inFlightPath,normalized)))return MutationResult::Busy;
    for(int i=0;i<m_count;++i){
        if(!withinUploadPath(m_items[i].filePath,normalized))continue;
        if(!removePending||m_items[i].status==QSTATUS_UPLOADING)return MutationResult::Busy;
    }
    if(!services::media_upload_index::prepareMutation(normalized,removePending))return MutationResult::Busy;
    if(removePending){
        for(int i=m_count-1;i>=0;--i)if(withinUploadPath(m_items[i].filePath,normalized)){
            removeItemAtUnlocked(i);++removed;
        }
        services::outbox::cancelSubtree(normalized);
    }
    // Also persist for replacement/no reference in RAM: an earlier failed queue
    // clear may still leave a reference in a recoverable manifest.
    if(!saveManifestUnlocked()||!forgetVideoSource(normalized))return MutationResult::StorageUnavailable;
    strlcpy(m_mutationPath,normalized,sizeof(m_mutationPath));
    return MutationResult::Ready;
}
void UploadQueue::endFileMutation(){MutexGuard guard(m_mutex);m_mutationPath[0]=0;}
UploadQueue::FileMutation::FileMutation(UploadQueue& queue,const char* path,bool removePending){
    result_=queue.beginFileMutation(path,removePending,removed_);
    if(result_==MutationResult::Ready)queue_=&queue;
}
UploadQueue::FileMutation::~FileMutation(){if(queue_)queue_->endFileMutation();}

void UploadQueue::watchDelivery(const char* path) {
    MutexGuard g(m_mutex);
    strlcpy(m_deliveryPath,path?path:"",sizeof(m_deliveryPath));
    m_deliveryConfirmed=false;
    m_deliveryError[0]=0;
}
bool UploadQueue::deliveryConfirmed(const char* path) const {
    MutexGuard g(m_mutex);
    return path && path[0] && m_deliveryConfirmed && !strcmp(path,m_deliveryPath);
}

UploadQueue::Delivery UploadQueue::delivery(const char* path) const {
    MutexGuard g(m_mutex);Delivery result;
    if(g.taken && path && path[0] && !strcmp(path,m_deliveryPath)){
        result.confirmed=m_deliveryConfirmed;
        strlcpy(result.error,m_deliveryError,sizeof(result.error));
    }
    return result;
}
