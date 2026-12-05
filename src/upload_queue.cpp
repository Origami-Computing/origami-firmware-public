#include <time.h>
#include "upload_queue.h"
#include "services/media_upload_index.h"
#include "services/media_upload_progress.h"
#include "services/gallery_receipt.h"
#include "services/video_upload_accounts.h"

#include <ArduinoJson.h>
#include <SD.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include "services/tls_trust.h"
#include "services/video_upload.h"
#include "services/video_upload_state.h"
#include <esp_heap_caps.h>
#include <new>

#include "core/secrets.h"
#include "core/device_id.h"
#include "core/board_time.h"
#include "core/upload_receipt.h"
#include "core/watchdog.h"
#include "hal/hal_bus.h"
#include "hal/hal_sd.h"
#include "hal/hal_tasks.h"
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
            UPLOAD_QUEUE_MAX_ITEMS, sizeof(QueueItem),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!m_items) {
            Serial.printf("[queue] PSRAM metadata allocation failed: bytes=%u "
                          "psramFree=%u psramLargest=%u\n",
                          (unsigned)(UPLOAD_QUEUE_MAX_ITEMS * sizeof(QueueItem)),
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

        // Create queue directory
        if (!SD.exists(UPLOAD_QUEUE_DIR)) {
            SD.mkdir(UPLOAD_QUEUE_DIR);
        }

        // Recover an interrupted replacement before accepting new queue work.
        if (!loadManifestUnlocked()) {
            Serial.println("[queue] Manifest recovery failed; preserving files and disabling queue");
            return false;
        }

    }

    m_initialized = true;
    Serial.printf("[queue] Initialized: %d items, nextImg=%lu, nextAud=%lu, "
                  "metadata=%uB PSRAM\n",
                  m_count, (unsigned long)m_nextImgId, (unsigned long)m_nextAudId,
                  (unsigned)(UPLOAD_QUEUE_MAX_ITEMS * sizeof(QueueItem)));

    return true;
}

// ---------------------------------------------------------------------------
// Manifest persistence (JSON on SD) — caller MUST hold m_mutex.
// ---------------------------------------------------------------------------

bool UploadQueue::loadManifestUnlocked() {
    const char* candidates[] = {UPLOAD_QUEUE_MANIFEST,
                               UPLOAD_QUEUE_MANIFEST ".tmp",
                               UPLOAD_QUEUE_MANIFEST ".bak"};
    bool found = false;
    for (const char* path : candidates) {
        if (!SD.exists(path)) continue;
        found = true;
        if (!loadManifestFileUnlocked(path)) continue;
        if (strcmp(path, UPLOAD_QUEUE_MANIFEST) != 0) {
            // Promote the recovered copy before another save can reuse .tmp/.bak.
            if (SD.exists(UPLOAD_QUEUE_MANIFEST) && !SD.remove(UPLOAD_QUEUE_MANIFEST)) return false;
            if (!SD.rename(path, UPLOAD_QUEUE_MANIFEST)) return false;
            Serial.println("[queue] Recovered interrupted manifest replacement");
        }
        return true;
    }
    return !found; // A genuinely new SD card has no prior queue state.
}

bool UploadQueue::loadManifestFileUnlocked(const char* path) {
    File f = SD.open(path, FILE_READ);
    if (!f) return false;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();

    if (err) {
        Serial.printf("[queue] JSON parse error: %s\n", err.c_str());
        return false;
    }

    // Reject syntactically valid but incomplete files before publishing state.
    if (!doc["items"].is<JsonArray>() ||
        !doc["nextImgId"].is<uint32_t>() || !doc["nextAudId"].is<uint32_t>() ||
        doc["nextImgId"].as<uint32_t>() == 0 || doc["nextAudId"].as<uint32_t>() == 0 ||
        doc["items"].size() > UPLOAD_QUEUE_MAX_ITEMS) return false;
    for (JsonObject item : doc["items"].as<JsonArray>()) {
        if (!item["id"].is<const char*>() || !item["path"].is<const char*>() ||
            !item["type"].is<const char*>() || !item["mime"].is<const char*>()) return false;
    }

    m_nextImgId = doc["nextImgId"] | 1;
    m_nextAudId = doc["nextAudId"] | 1;

    JsonArray items = doc["items"].as<JsonArray>();
    m_count = 0;
    for (JsonObject obj : items) {
        if (m_count >= UPLOAD_QUEUE_MAX_ITEMS) break;

        QueueItem& it = m_items[m_count];
        strlcpy(it.id,       obj["id"] | "",    sizeof(it.id));
        strlcpy(it.type,     obj["type"] | "",   sizeof(it.type));
        strlcpy(it.filePath, obj["path"] | "",   sizeof(it.filePath));
        strlcpy(it.mimeType, obj["mime"] | "",   sizeof(it.mimeType));
        strlcpy(it.fileName, obj["name"] | "",   sizeof(it.fileName));
        it.createdAt     = obj["created"] | (uint32_t)0;
        it.capturedAtUnix = obj["capturedAtUnix"] | (uint32_t)0;
        it.attempts      = obj["attempts"] | (uint8_t)0;
        // millis()-based state cannot survive reboot. Every boot starts a new
        // turn, but the lifetime attempt count and queue order remain durable.
        it.lastAttemptAt = 0;
        it.nextEligibleAt = 0;
        it.attemptsThisTurn = 0;
        it.status        = (QueueItemStatus)(obj["status"] | 0);
        it.deleteAfterUpload = strcmp(it.type,"video") ? (obj["deleteAfterUpload"] | true) : false;
        strlcpy(it.lastError, obj["error"] | "", sizeof(it.lastError));
        if(!strcmp(it.type,"video") && it.status==QSTATUS_FAILED &&
           (!strcmp(it.lastError,"Video account changed; requeue required") ||
            !strcmp(it.lastError,"Video account review required") ||
            !strcmp(it.lastError,"Video kept for previous account"))) {
            it.status=QSTATUS_PENDING;it.attempts=0;it.lastError[0]=0;
        }

        // Reset items stuck in UPLOADING state (interrupted by reboot OR by
        // the worker dying mid-upload). They'll be re-attempted on next tick.
        if (it.status == QSTATUS_UPLOADING) {
            it.status = QSTATUS_PENDING;
        }

        // Verify file still exists on SD
        if (it.status == QSTATUS_PENDING && !SD.exists(it.filePath)) {
            Serial.printf("[queue] Dropping %s - file missing\n", it.id);
            continue;
        }

        m_count++;
    }

    return true;
}

bool UploadQueue::saveManifestUnlocked() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (m_testMode) return true; // Isolated control tests never touch SD.
#endif
    JsonDocument doc;
    doc["schemaVersion"] = 2;
    doc["nextImgId"] = m_nextImgId;
    doc["nextAudId"] = m_nextAudId;

    JsonArray items = doc["items"].to<JsonArray>();
    for (int i = 0; i < m_count; i++) {
        QueueItem& it = m_items[i];
        JsonObject obj = items.add<JsonObject>();
        obj["id"]          = it.id;
        obj["type"]        = it.type;
        obj["path"]        = it.filePath;
        obj["mime"]        = it.mimeType;
        obj["name"]        = it.fileName;
        obj["created"]     = it.createdAt;
        obj["capturedAtUnix"] = it.capturedAtUnix;
        obj["attempts"]    = it.attempts;
        obj["status"]      = (int)it.status;
        obj["deleteAfterUpload"] = it.deleteAfterUpload;
        obj["error"]       = it.lastError;
    }

    if (doc.overflowed()) return false;
    const char* temp = UPLOAD_QUEUE_MANIFEST ".tmp";
    const char* backup = UPLOAD_QUEUE_MANIFEST ".bak";
    // FILE_WRITE appends on this platform: remove only the disposable scratch file.
    if (SD.exists(temp) && !SD.remove(temp)) return false;
    File f = SD.open(temp, FILE_WRITE);
    if (!f) return false;
    const size_t expected = measureJson(doc);
    const size_t written = serializeJson(doc, f);
    f.flush();
    const size_t actual = f.size();
    f.close();
    if (written != expected || actual != expected) return false;

    // Same-directory replacement follows device_fs's temp/backup contract.
    // Keep the previous valid manifest until the next replacement. Boot handles
    // interruption between either rename; never unlink the only current copy.
    if (SD.exists(UPLOAD_QUEUE_MANIFEST)) {
        if (SD.exists(backup) && !SD.remove(backup)) return false;
        if (!SD.rename(UPLOAD_QUEUE_MANIFEST, backup)) return false;
    }
    if (!SD.rename(temp, UPLOAD_QUEUE_MANIFEST)) {
        // Leave both candidates intact for boot recovery or the next save.
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Generate unique file path
// ---------------------------------------------------------------------------

uint32_t UploadQueue::generatePath(const char* prefix, const char* ext,
                                   char* outPath, size_t outPathSize) {
    MutexGuard g(m_mutex);
    uint32_t seq;
    if (!strcmp(prefix, "IMG") || !strcmp(prefix, "VID_C")) {
        seq = m_nextImgId++;
    } else {
        seq = m_nextAudId++;
    }

    snprintf(outPath, outPathSize, "%s/%s_%05lu%s",
             UPLOAD_QUEUE_DIR, prefix, (unsigned long)seq, ext);

    if (!saveManifestUnlocked()) {
        outPath[0] = '\0';
        return 0;
    }
    return seq;
}

// ---------------------------------------------------------------------------
// Enqueue
// ---------------------------------------------------------------------------

static bool receiptBacked(const char* path) {return services::gallery_receipt::tracked(path);}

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
            // is not delivered, declined, held or another account's.
            if (services::gallery_receipt::suppressed(filePath)) return false;
            if (receiptBacked(filePath)) {
                const auto owner = services::gallery_receipt::classify(filePath, false);
                if (owner != services::gallery_receipt::Ownership::Mine &&
                    owner != services::gallery_receipt::Ownership::Unowned) return false;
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
        if (m_count >= UPLOAD_QUEUE_MAX_ITEMS) return true; // Durable overflow accepted.

        // Verify file exists (cheap I/O outside the worker's network path).
        if (!SD.exists(filePath)) {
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

        m_count++;
        if (!saveManifestUnlocked()) {
            --m_count;
            return false;
        }

        Serial.printf("[queue] Enqueued %s (%s) [%d in queue]\n",
                      it.id, type, m_count);
    }

    // Wake an existing worker. A stopped worker is launched by the service
    // tick, which can safely wait for competing network users to quiesce.
    notifyWorker();
    return true;
}

// ---------------------------------------------------------------------------
// Background service tick: may wait for network ownership before worker start.
// ---------------------------------------------------------------------------

void UploadQueue::tick() {
    if (!m_initialized) return;
    // If the worker exists, tick is a no-op except to nudge it. The worker
    // also wakes itself periodically, so a missed nudge is not catastrophic.
    if (workerRunning()) {
        if (!m_uploadPaused && WiFi.status() == WL_CONNECTED) notifyWorker();
        return;
    }
    if (m_uploadPaused || WiFi.status() != WL_CONNECTED || !hasRunnableItem()) return;
    // Boot deliberately clears wall time. Starting TLS before SNTP succeeds
    // spends retry turns on certificate-date failures and can delay valid media
    // for a full cooldown. Local plain-HTTP fixtures do not require a clock.
    if (!core::time::isSynced() &&
        strncmp(core::secrets::backendConfig().url, "https://", 8) == 0) return;
    // Gallery media waits for the account identity (/api/profile, or the key ->
    // account record on SD). Without it a receipt naming another tag is undecided:
    // every start deferred the head item, stopped net_poll (the only thing that asks
    // for the identity) and spawned the 12 KiB worker stack again, every 5 s (COM20,
    // 2026-12-03: 39 photos stuck, internal heap fragmented). Fixtures without
    // receipts (local test servers) are not gated.
    if (nextRunnableIsGalleryMedia() && !services::video_upload_accounts::identityKnown()) return;
    startWorker();
}

bool UploadQueue::nextRunnableIsGalleryMedia() {
    MutexGuard g(m_mutex);
    if (!g.taken || !m_items) return false;
    const int forced = forcedIndexUnlocked();
    const int index = forced >= 0 ? forced : findRunnableIndexUnlocked(millis());
    return index >= 0 && receiptBacked(m_items[index].filePath);
}

// ---------------------------------------------------------------------------
// Worker task
// ---------------------------------------------------------------------------

void UploadQueue::workerTaskTrampoline(void* arg) {
    static_cast<UploadQueue*>(arg)->workerLoop();
}

void UploadQueue::workerLoop() {
    // A task may run before spawn returns its handle to the creator.
    for (;;) {
        portENTER_CRITICAL(&m_workerMux);
        const bool starting = m_workerPhase == WorkerPhase::Starting;
        portEXIT_CRITICAL(&m_workerMux);
        if (!starting) break;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    // Long-poll wait so the worker drops to ~0% CPU when there's nothing to
    // do. Wakes early on enqueue() / tick() via xTaskNotifyGive.
    static constexpr TickType_t kIdleWaitMs = 5000;

    core::watchdog::subscribe();  // freeze detection for the upload worker

    while (!m_workerStop) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kIdleWaitMs));
        // Idle long-poll wakes at least every kIdleWaitMs (< TWDT timeout), so
        // feeding here covers the idle case; doUpload() feeds inside its I/O loops.
        core::watchdog::feed();
        if (m_workerStop) break;

        if (pendingCount() <= 0) break;
        if (WiFi.status() != WL_CONNECTED) break;

        // Drain as many pending items as possible per wake cycle. Each call
        // to processOnePending() does at most one upload (and snapshots the
        // backoff state under the mutex), so this loop terminates as soon as
        // there's nothing eligible to upload.
        while (!m_workerStop && WiFi.status() == WL_CONNECTED && !m_uploadPaused && processOnePending()) {
            // Yield briefly so other core-0 work (Wi-Fi stack, logging) gets
            // a slot between back-to-back uploads.
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (pendingCount() <= 0) break;
        // Remaining items are in backoff or resources were preempted. Drop the
        // task and network lease; the service tick will recreate both when the
        // next retry becomes eligible.
        break;
    }
    const uint32_t minStackFree = uxTaskGetStackHighWaterMark(nullptr);
    core::watchdog::unsubscribe();  // MUST unsubscribe before deleting the task
    Serial.printf("[queue] Upload worker exiting: minStackFree=%uB\n",
                  (unsigned)minStackFree);
    hal::tasks::recordCurrentStack(hal::tasks::Id::UploadQ);
    retireWorker(); // Final owner-state access; only RTOS deletion follows.
    hal::tasks::deleteCurrent(hal::tasks::Id::UploadQ);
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
    QueueItem snapshot;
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

        item->status        = QSTATUS_UPLOADING;
        item->lastAttemptAt = now;
        item->nextEligibleAt = 0;
        snprintf(m_lastStatus, sizeof(m_lastStatus), "Uploading %s...", item->id);
        snapshot = *item;
        strlcpy(m_inFlightId,item->id,sizeof(m_inFlightId));
        strlcpy(m_inFlightPath,item->filePath,sizeof(m_inFlightPath));
        have = true;
        saveManifestUnlocked();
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

        const char* kinds[] = {"http", "transfer", "file", "prerequisite", "interrupted", "progress", "withdrawn"};
        const bool succeeded = result.kind == UploadResultKind::HttpResponse &&
                               result.httpCode >= 200 && result.httpCode < 300;
        const bool charged = result.attemptStarted &&
            (result.kind==UploadResultKind::HttpResponse || result.kind==UploadResultKind::RetryableFailure) &&
            !(m_resetAfterFlight && !succeeded);
        Serial.printf("[queue-result] item=%s kind=%s http=%d requestStarted=%u charged=%u "
                      "lifetimeBefore=%u turnBefore=%u elapsedMs=%lu reason=%s\n",
                      snapshot.id, kinds[(unsigned)result.kind], result.httpCode, result.attemptStarted, charged,
                      live->attempts, live->attemptsThisTurn,
                      (unsigned long)(now-snapshot.lastAttemptAt), snapshot.lastError);
        if (applyResetAfterFlightUnlocked(*live, succeeded)) {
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
            saveManifestUnlocked();
            return false;
        }

        if (result.kind == UploadResultKind::Withdrawn) {
            // Another account's media: drop the request, never the original.
            Serial.printf("[queue] %s owned by another account; withdrawn without upload\n", live->id);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s withdrawn", live->id);
            removeItemAtUnlocked(liveIdx);
            saveManifestUnlocked();
            return true;
        }

        if (result.kind == UploadResultKind::Progress) {
            live->status = QSTATUS_PENDING;
            live->attemptsThisTurn = 0;
            // A successful chunk is neither a failed attempt nor a receipt.
            // Drop the worker/network lease between steps so NetPoll and other
            // admitted work can run; rotate to give other media its next turn.
            const uint32_t wait = result.deferMs < 250u ? 250u :
                                  result.deferMs > 300000u ? 300000u : result.deferMs;
            live->nextEligibleAt = now + wait;
            live->lastError[0] = 0;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s progress saved", live->id);
            rotateItemToBackUnlocked(liveIdx);
            saveManifestUnlocked();
            return false;
        }

        if (result.kind == UploadResultKind::GlobalDeferral) {
            live->status = QSTATUS_PENDING;
            m_nextNetworkRetryAt = now + result.deferMs;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "Queue retry in %lus",
                     (unsigned long)(result.deferMs / 1000u));
            Serial.printf("[queue] Global pre-request deferral for %lu ms: %s\n",
                          (unsigned long)result.deferMs, live->lastError);
            saveManifestUnlocked();
            return false;
        }

        if (result.kind == UploadResultKind::PermanentItemFailure) {
            Serial.printf("[queue] %s terminal preflight failure; preserving %s (%s)\n",
                          live->id, live->filePath, live->lastError);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s failed: %s",
                     live->id, live->lastError);
            live->status = QSTATUS_FAILED;
            saveManifestUnlocked();
            return true;
        }

        if (result.attemptStarted) {
            live->attempts++;
            live->attemptsThisTurn++;
        }

        if (result.kind == UploadResultKind::HttpResponse &&
            result.httpCode >= 200 && result.httpCode < 300) {
            Serial.printf("[queue] %s uploaded OK (%d)\n", live->id, result.httpCode);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s uploaded OK", live->id);
            ++m_confirmedCount;
            if(isGalleryMedia(*live)) ++m_confirmedPhotos;
            if (!strcmp(m_deliveryPath,live->filePath)) m_deliveryConfirmed=true;
            deleteFileIfOwnedUnlocked(*live);
            removeItemAtUnlocked(liveIdx);
            saveManifestUnlocked();
            return true;
        }

        if (upload_queue_policy::lifetimeExhausted(live->attempts)) {
            Serial.printf("[queue] %s exhausted %u lifetime attempts; preserving %s\n",
                          live->id, (unsigned)live->attempts, live->filePath);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s failed: max attempts", live->id);
            live->status = QSTATUS_FAILED;
            saveManifestUnlocked();
            return true;
        }

        if (result.kind == UploadResultKind::HttpResponse &&
            (result.httpCode == 401 || result.httpCode == 403)) {
            live->status = QSTATUS_PENDING;
            if (upload_queue_policy::turnExhausted(live->attemptsThisTurn)) {
                const uint8_t completedTurns =
                    live->attempts / upload_queue_policy::kAttemptsPerTurn;
                live->attemptsThisTurn = 0;
                live->nextEligibleAt = now + jitteredDelayMs(
                    upload_queue_policy::turnCooldownMs(completedTurns));
                rotateItemToBackUnlocked(liveIdx);
            }
            m_nextNetworkRetryAt = now + 60000u;
            snprintf(m_lastStatus, sizeof(m_lastStatus), "Authentication required");
            Serial.printf("[queue] Authentication failure HTTP %d; queue paused 60s\n",
                          result.httpCode);
            saveManifestUnlocked();
            return false;
        }

        if (result.kind == UploadResultKind::HttpResponse && !isRetryable(result.httpCode)) {
            Serial.printf("[queue] %s permanent HTTP %d; preserving %s\n",
                          live->id, result.httpCode, live->filePath);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s failed: HTTP %d",
                     live->id, result.httpCode);
            live->status = QSTATUS_FAILED;
            saveManifestUnlocked();
            return true;
        }

        live->status = QSTATUS_PENDING;
        if (upload_queue_policy::turnExhausted(live->attemptsThisTurn)) {
            const uint8_t completedTurns =
                live->attempts / upload_queue_policy::kAttemptsPerTurn;
            const uint32_t cooldownMs = jitteredDelayMs(
                upload_queue_policy::turnCooldownMs(completedTurns));
            live->attemptsThisTurn = 0;
            live->nextEligibleAt = now + cooldownMs;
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
            Serial.printf("[queue] %s retains turn; retry %u/4 in %lu ms\n",
                          live->id, (unsigned)(live->attemptsThisTurn + 1),
                          (unsigned long)retryMs);
            snprintf(m_lastStatus, sizeof(m_lastStatus), "%s retry in %lus",
                     live->id, (unsigned long)(retryMs / 1000u));
        }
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
    // Dispatch before entering the multipart implementation: its large local
    // buffers must not remain on the worker stack during the video TLS handshake.
    if(item.deleteAfterUpload || !receiptBacked(item.filePath)) {
        const auto result=video ? doVideoUpload(item) : doUpload(item);
        if(result.kind==UploadResultKind::HttpResponse&&result.httpCode>=200&&result.httpCode<300&&
           !services::media_upload_index::forget(item.filePath)) {
            strlcpy(item.lastError,"Cannot retire pending request",sizeof(item.lastError));
            return {UploadResultKind::GlobalDeferral,0,false,5000};
        }
        return result;
    }
    const auto revision=core::secrets::backendRequest().revision;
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
    if(owner==Ownership::Unowned && video) {
        services::video_upload::Resume resume;
        if(services::video_upload::load(item.id,resume)==services::video_upload::Load::Ready)
            owner=services::gallery_receipt::adoptLegacyRequest(item.filePath,resume.backendBinding);
    }
    if(owner==Ownership::Unavailable) {
        strlcpy(item.lastError,"Cannot identify upload original",sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral,0,false,5000};
    }
    if(owner==Ownership::Foreign || owner==Ownership::Declined) {
        // The adoption prompt (or Settings) decides; the original stays on SD.
        if(!services::media_upload_index::forget(item.filePath)) {
            strlcpy(item.lastError,"Cannot retire pending request",sizeof(item.lastError));
            return {UploadResultKind::GlobalDeferral,0,false,5000};
        }
        strlcpy(item.lastError,"Owned by another account",sizeof(item.lastError));
        return {UploadResultKind::Withdrawn,0,false,0};
    }
    if(owner==Ownership::Unowned && !services::gallery_receipt::claimUnowned(item.filePath)) {
        strlcpy(item.lastError,"Cannot record media owner",sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral,0,false,5000};
    }
    // Already delivered to this account: retire without transmitting it. Videos
    // are not short-circuited: their admission request returns the existing
    // receipt before any media bytes, and they own resume records.
    if(owner==Ownership::SentHere && !video) {
        if(!services::media_upload_index::forget(item.filePath)) {
            strlcpy(item.lastError,"Cannot retire pending request",sizeof(item.lastError));
            return {UploadResultKind::GlobalDeferral,0,false,5000};
        }
        Serial.printf("[queue] %s already delivered to this account; retired without upload\n",item.id);
        return {UploadResultKind::HttpResponse,200,false,0};
    }
    const auto result=video ? doVideoUpload(item) : doUpload(item);
    if(result.kind==UploadResultKind::HttpResponse && result.httpCode>=200 &&
       result.httpCode<300 && (revision!=core::secrets::backendRequest().revision ||
       !services::gallery_receipt::remember(item.filePath,bytes,modified)||
       !services::media_upload_index::forget(item.filePath))) {
        strlcpy(item.lastError,"Cannot persist upload receipt",sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral,0,false,5000};
    }
    return result;
}

UploadQueue::UploadResult UploadQueue::doUpload(QueueItem& item) {
    const auto config = core::secrets::backendConfig();
    const char* liveUrl = config.url;
    const char* liveKey = config.apiKey;

    if (!liveUrl || !liveUrl[0] || !liveKey || !liveKey[0]) {
        strlcpy(item.lastError, "Backend credentials missing", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 60000u};
    }

    char host[64] = {0};
    char basePath[64] = {0};
    uint16_t port = 80;
    if (!parseUrl(liveUrl, host, sizeof(host), &port, basePath, sizeof(basePath))) {
        strlcpy(item.lastError, "Bad URL", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 60000u};
    }

    File file = SD.open(item.filePath, FILE_READ);
    if (!file) {
        strlcpy(item.lastError, "File missing", sizeof(item.lastError));
        return {UploadResultKind::PermanentItemFailure, 0, false, 0};
    }
    size_t fileSize = file.size();
    services::media_upload::current().set(0,fileSize);

    const char* boundary = "----OrigamiBoundary7MA4YWxk";

    char* preamble = (char*)malloc(512);
    if (!preamble) {
        file.close();
        strlcpy(item.lastError, "Alloc fail", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 5000u};
    }

    int preambleLen = snprintf(preamble, 512,
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"media\"; filename=\"%s\"\r\n"
        "Content-Type: %s\r\n\r\n",
        boundary, item.fileName, item.mimeType);

    // Capture time is immutable queue metadata, independent of upload/retry time.
    char capturePart[160] = {};
    if (!strcmp(item.type, "image") && item.capturedAtUnix) {
        const time_t captured = static_cast<time_t>(item.capturedAtUnix);
        struct tm utc{};
        char iso[24] = {};
        if (gmtime_r(&captured, &utc) &&
            strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &utc)) {
            snprintf(capturePart, sizeof(capturePart),
                "--%s\r\nContent-Disposition: form-data; name=\"capturedAt\"\r\n\r\n%s\r\n",
                boundary, iso);
        }
    }

    // Postamble: platform + sessionId + optional upload intent fields.
    char postamble[384];
    int postambleLen;
    if (strcmp(item.type, "audio") == 0) {
        postambleLen = snprintf(postamble, sizeof(postamble),
            "\r\n--%s\r\n"
            "Content-Disposition: form-data; name=\"platform\"\r\n\r\n"
            "device\r\n"
            "--%s\r\n"
            "Content-Disposition: form-data; name=\"sessionId\"\r\n\r\n"
            "origami-device\r\n"
            "--%s\r\n"
            "Content-Disposition: form-data; name=\"agentMode\"\r\n\r\n"
            "timeline_only\r\n"
            "--%s--\r\n",
            boundary, boundary, boundary, boundary);
    } else {
        postambleLen = snprintf(postamble, sizeof(postamble),
            "\r\n--%s\r\n"
            "Content-Disposition: form-data; name=\"platform\"\r\n\r\n"
            "device\r\n"
            "--%s\r\n"
            "Content-Disposition: form-data; name=\"sessionId\"\r\n\r\n"
            "origami-device\r\n"
            "%s"
            "--%s--\r\n",
            boundary, boundary, capturePart, boundary);
    }

    size_t contentLength = (size_t)preambleLen + fileSize + (size_t)postambleLen;

    // HTTPS verifies against the shared CA store. An explicit HTTP endpoint
    // retains its plain client; failed TLS never downgrades to that client.
    const bool isHttps = (strncmp(liveUrl, "https://", 8) == 0);
    WiFiClientSecure secClient;
    WiFiClient       plainClient;
    if (isHttps) services::tls::useRootBundle(secClient);
    WiFiClient& client = isHttps ? (WiFiClient&)secClient : plainClient;

    static constexpr int32_t kConnectTimeoutMs = 2500;
    // A stalled first TLS flight is common on the observed staging path. Give
    // it four seconds, then one fresh connection while retaining this worker's
    // network reservation. No application bytes have been sent at this point.
    // Fast certificate/TCP errors do not trigger this exception; later HTTP
    // failures retain the queue's credential/rate-limit and lifetime policies.
    if (isHttps) secClient.setHandshakeTimeout(4);
    core::watchdog::feed();
    const uint32_t connectStarted = millis();
    bool connected = client.connect(host, port, kConnectTimeoutMs);
    if (!connected && isHttps && millis() - connectStarted >= 4000u &&
        !m_workerStop && !m_uploadPaused) {
        client.stop();
        secClient.setHandshakeTimeout(8);
        core::watchdog::feed();
        Serial.printf("[queue] Retrying stalled TLS connection before request\n");
        connected = client.connect(host, port, kConnectTimeoutMs);
    }
    if (!connected) {
        file.close();
        free(preamble);
        strlcpy(item.lastError, "Connect failed", sizeof(item.lastError));
        Serial.printf("[queue] Connect to %s:%d failed\n", host, port);
        return {UploadResultKind::GlobalDeferral, -1, false, 5000u};
    }
    core::watchdog::feed();
    client.setNoDelay(true);

    // Allocate every transfer buffer before sending the request line. A local
    // allocation failure is therefore a pre-request deferral and cannot consume
    // one of the item's 20 lifetime attempts.
    // TLS uses PSRAM but hardware AES still needs small DMA-capable internal
    // bounce buffers. A 4 KB internal SD buffer plus a large TLS record exhausted
    // that pool after normal radio churn. Keep staging in PSRAM and bound records.
    static constexpr size_t kUploadChunkBytes = 1024;
    uint8_t* buf = (uint8_t*)heap_caps_malloc(kUploadChunkBytes,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        client.stop();
        file.close();
        free(preamble);
        strlcpy(item.lastError, "Buf alloc fail", sizeof(item.lastError));
        return {UploadResultKind::GlobalDeferral, -1, false, 5000u};
    }

    char endpoint[128];
    snprintf(endpoint, sizeof(endpoint), "%s/api/chat", basePath);

    // Stream writes may make partial progress. Validate every byte of the
    // envelope as well as the media; never wait for a response to a short body.
    auto writeAll = [&](const uint8_t* data, size_t size) {
        size_t offset = 0;
        const uint32_t started = millis();
        while (offset < size) {
            if (m_workerStop || m_uploadPaused || millis() - started >= 10000u) return false;
            const size_t chunk = (size - offset < kUploadChunkBytes) ? size - offset : kUploadChunkBytes;
            const size_t written = client.write(data + offset, chunk);
            if (!written || written > chunk) return false;
            offset += written;
            core::watchdog::feed();
        }
        return true;
    };
    char headers[640];
    const int headerLen = snprintf(headers, sizeof(headers),
        "POST %s HTTP/1.1\r\nHost: %s\r\nX-Api-Key: %s\r\nX-Device-Id: %s\r\n"
        "Accept-Language: en\r\nContent-Type: multipart/form-data; boundary=%s\r\n"
        "Content-Length: %u\r\nConnection: close\r\n\r\n",
        // X-Device-Id lets the backend count an upload as this Kami checking in;
        // uploads hold the network slot, so the heartbeat waits behind them.
        endpoint, host, liveKey, core::device::id(), boundary, (unsigned)contentLength);
    bool envelopeOk = headerLen > 0 && headerLen < (int)sizeof(headers) &&
        preambleLen > 0 && preambleLen < 512 &&
        postambleLen > 0 && postambleLen < (int)sizeof(postamble) &&
        writeAll((const uint8_t*)headers, headerLen) &&
        writeAll((const uint8_t*)preamble, preambleLen);
    free(preamble);
    preamble = nullptr;
    if (!envelopeOk) {
        client.stop(); free(buf); file.close();
        strlcpy(item.lastError, "Request write failed", sizeof(item.lastError));
        return {m_workerStop || m_uploadPaused ? UploadResultKind::Aborted :
            UploadResultKind::RetryableFailure, -1, true, 0};
    }

    // The bounded read buffer lives in PSRAM rather than internal RAM or stack.
    size_t remaining = fileSize;
    reportProgress(item.id, 0, fileSize);
    bool writeOk = true;
    int chunkCount = 0;
    while (remaining > 0 && writeOk) {
        if (m_workerStop || m_uploadPaused) {  // voice/music wants the radio — yield now
            client.stop();
            free(buf);
            file.close();
            strlcpy(item.lastError, "Aborted for voice", sizeof(item.lastError));
            return {UploadResultKind::Aborted, -1, false, 0};
        }
        size_t toRead = (remaining < kUploadChunkBytes) ? remaining : kUploadChunkBytes;
        // Hold the SPI mutex for the SD read so the display flush on Core 1
        // (which also holds lockSpi) cannot interleave with the SD transaction.
        // Without this, file.read() uses SPI.beginTransaction() directly,
        // bypassing the hal mutex.  Eye animation pushSprite() calls also use
        // SPI.beginTransaction() directly; worst-case stall is one SD sector
        // read (~200 µs normal, ~100 ms SD wear-leveling).  Holding lockSpi
        // for one bounded chunk keeps SD/display transactions serialized.
        hal::bus::lockSpi();
        size_t bytesRead = file.read(buf, toRead);
        hal::bus::unlockSpi();
        if (bytesRead == 0 || bytesRead > toRead) { writeOk = false; break; }
        writeOk = writeAll(buf, bytesRead); // Network I/O holds no SPI lock.
        if(writeOk){
            remaining -= bytesRead;
            services::media_upload::current().set(fileSize-remaining,fileSize);
            reportProgress(item.id, fileSize-remaining, fileSize);
        }
        // Each write can consume its socket timeout. Eight successful but slow
        // chunks must not accumulate past the watchdog between progress feeds.
        core::watchdog::feed();
        if ((++chunkCount & 7) == 0) vTaskDelay(0);
    }
    free(buf);
    file.close();

    if (!writeOk || remaining != 0) {
        client.stop();
        strlcpy(item.lastError, m_workerStop || m_uploadPaused ? "Aborted for voice" : "Write failed", sizeof(item.lastError));
        return {m_workerStop || m_uploadPaused ? UploadResultKind::Aborted :
            UploadResultKind::RetryableFailure, -1, true, 0};
    }

    if (!writeAll((const uint8_t*)postamble, postambleLen)) {
        client.stop();
        strlcpy(item.lastError, "Multipart tail write failed", sizeof(item.lastError));
        return {m_workerStop || m_uploadPaused ? UploadResultKind::Aborted :
            UploadResultKind::RetryableFailure, -1, true, 0};
    }
    client.flush();

    // Server processes file (Supabase upload, transcription) before sending
    // HTTP 200, so allow plenty of time. We're on a worker task — this is
    // not stalling the UI loop.
    uint32_t startMs = millis();
    static constexpr uint32_t kRespWaitMs = 30000;
    while (client.connected() && !client.available()) {
        if (m_workerStop || m_uploadPaused) {  // voice/music wants the radio — yield now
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
        core::watchdog::feed();  // server can take up to kRespWaitMs (30s) > TWDT timeout
    }

    // TCP/TLS can fragment even the status line one byte at a time. Wait for
    // its terminator before parsing; "HTTP/1.1 20" is not an HTTP 20 response.
    char statusBuf[96] = {};
    size_t idx = 0;
    bool complete = false;
    while (millis() - startMs < kRespWaitMs && idx < sizeof(statusBuf) - 1) {
        if (m_workerStop || m_uploadPaused) {
            client.stop();
            strlcpy(item.lastError, "Aborted for voice", sizeof(item.lastError));
            return {UploadResultKind::Aborted, -1, false, 0};
        }
        if (client.available()) {
            const char c = client.read();
            if (c == '\n') { complete = true; break; }
            statusBuf[idx++] = c;
        } else {
            if (!client.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        core::watchdog::feed();
    }
    int httpCode = -1;
    if (complete && idx >= 13 &&
        (!strncmp(statusBuf, "HTTP/1.1 ", 9) || !strncmp(statusBuf, "HTTP/1.0 ", 9)) &&
        statusBuf[9] >= '2' && statusBuf[9] <= '5' &&
        statusBuf[10] >= '0' && statusBuf[10] <= '9' &&
        statusBuf[11] >= '0' && statusBuf[11] <= '9' &&
        (statusBuf[12] == ' ' || statusBuf[12] == '\r')) {
        httpCode = (statusBuf[9]-'0')*100 + (statusBuf[10]-'0')*10 + statusBuf[11]-'0';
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
        free(body);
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

int UploadQueue::findRunnableIndexUnlocked(uint32_t now) const {
    const int forced = forcedIndexUnlocked();
    if (forced >= 0) return forced;
    return upload_queue_policy::findRunnableIndex(
        m_items, m_count, now, QSTATUS_PENDING);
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
    if(!strcmp(m_items[index].id,m_forcedItemId)) m_forcedItemId[0]=0;
    if(m_items[index].status==QSTATUS_UPLOADING) m_resetAfterFlight=false;
    for (int i = index; i < m_count - 1; i++) {
        m_items[i] = m_items[i + 1];
    }
    m_count--;
}

void UploadQueue::rotateItemToBackUnlocked(int index) {
    upload_queue_policy::rotateToBack(m_items, m_count, index);
}

void UploadQueue::deleteFileIfOwnedUnlocked(const QueueItem& item) {
    if (strcmp(item.type,"video") && item.deleteAfterUpload && item.filePath[0]) {
        SD.remove(item.filePath);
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
        if (m_items[i].status == QSTATUS_PENDING && !strcmp(m_items[i].id,m_forcedItemId)) return i;
    return -1;
}

UploadQueue::View UploadQueue::view(const char* preferredId, int fallbackIndex) {
    MutexGuard g(m_mutex);
    View v;
    if (!g.taken || !m_items) return v;
    v.counts=countsUnlocked();
    v.count=m_count; v.paused=m_uploadPaused; v.resetPending=m_resetAfterFlight;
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

void UploadQueue::retryAccountWaits() {
    MutexGuard g(m_mutex);if(!g.taken||!m_items)return;
    bool changed=false;
    for(int i=0;i<m_count;++i) {
        auto& item=m_items[i];
        if(strcmp(item.type,"video")||item.status!=QSTATUS_FAILED)continue;
        if(strcmp(item.lastError,"Video account changed; requeue required")&&
           strcmp(item.lastError,"Video account review required")&&
           strcmp(item.lastError,"Video kept for previous account"))continue;
        clearRetryState(item);changed=true;
    }
    if(changed){saveManifestUnlocked();notifyWorker();}
}

bool UploadQueue::resetRetryHistory() {
    MutexGuard g(m_mutex);
    if(!g.taken || !m_items || !m_count) return false;
    m_resetAfterFlight=false;
    for(int i=0;i<m_count;++i) {
        if(m_items[i].status==QSTATUS_UPLOADING) m_resetAfterFlight=true;
        clearRetryState(m_items[i]);
    }
    m_forcedItemId[0]=0;
    m_nextNetworkRetryAt=0; m_nextWorkerStartAt=0;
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
        }
        if (m_items[i].status == QSTATUS_UPLOADING) ++result.active;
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
  portENTER_CRITICAL(&m_workerMux);
  TaskHandle_t worker = m_workerPhase == WorkerPhase::Running ? m_worker : nullptr;
  if (worker) ++m_notifications;
  portEXIT_CRITICAL(&m_workerMux);
  if (!worker) return;
  xTaskNotifyGive(worker);
  portENTER_CRITICAL(&m_workerMux);
  --m_notifications;
  portEXIT_CRITICAL(&m_workerMux);
}

void UploadQueue::retireWorker() {
  portENTER_CRITICAL(&m_workerMux);
  m_workerPhase = WorkerPhase::Retiring;
  portEXIT_CRITICAL(&m_workerMux);
  if (m_networkHeld) {
    m_networkHeld = false;
    if (m_networkRelease) m_networkRelease();
  }
  for (;;) {
    portENTER_CRITICAL(&m_workerMux);
    if (!m_notifications) {
      m_worker = nullptr;
      m_workerPhase = WorkerPhase::Idle;
      portEXIT_CRITICAL(&m_workerMux);
      return;
    }
    portEXIT_CRITICAL(&m_workerMux);
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

bool UploadQueue::startWorker() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if(m_testMode) return false;
#endif
  if (!m_initialized) return false;
  if (workerRunning()) return true;
  if (!hasRunnableItem()) return false;
  const uint32_t now = millis();
  if (upload_queue_policy::deadlinePending(now, m_nextWorkerStartAt)) return false;
  portENTER_CRITICAL(&m_workerMux);
  if (m_workerPhase != WorkerPhase::Idle || m_uploadPaused) {
    portEXIT_CRITICAL(&m_workerMux);
    return false;
  }
  m_workerPhase = WorkerPhase::Starting;
  m_workerStop = false;
  portEXIT_CRITICAL(&m_workerMux);
  m_nextWorkerStartAt = 0;

  const NetworkAdmission admission =
      m_networkAcquire ? m_networkAcquire(8000) : NetworkAdmission::Acquired;
  if (admission != NetworkAdmission::Acquired) {
    uint32_t delayMs = 2000u;
    if (admission == NetworkAdmission::LowMemory) {
      delayMs = upload_queue_policy::lowMemoryAdmissionDelayMs(m_lowMemoryDeferrals);
      if (m_lowMemoryDeferrals < upload_queue_policy::kLowMemoryDeferralSteps) ++m_lowMemoryDeferrals;
      Serial.printf("[queue] Upload deferred for memory; retry in %u ms\n", (unsigned)delayMs);
    } else {
      Serial.println("[queue] Network resources busy; worker start deferred");
    }
    m_nextWorkerStartAt = now + delayMs;
    retireWorker();
    return false;
  }
  m_lowMemoryDeferrals = 0;
  m_networkHeld = m_networkAcquire != nullptr;
  Serial.printf("[queue] Network lease memory: intFree=%u intLargest=%u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  if (m_uploadPaused) {
    retireWorker();
    return false;
  }

  TaskHandle_t created = hal::tasks::spawn(hal::tasks::Id::UploadQ,
                               &UploadQueue::workerTaskTrampoline, this);
  if (!created) {
    m_nextWorkerStartAt = now + 5000u;
    Serial.printf("[queue] Upload worker spawn deferred: intFree=%u intLargest=%u psramFree=%u psramLargest=%u\n",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    retireWorker();
    return false;
  }
  portENTER_CRITICAL(&m_workerMux);
  m_worker = created;
  m_workerPhase = WorkerPhase::Running;
  portEXIT_CRITICAL(&m_workerMux);
  notifyWorker();
  return true;
}

void UploadQueue::requestStopForVoice() {
  portENTER_CRITICAL(&m_workerMux);
  m_uploadPaused = true;
  m_workerStop = true;
  const bool idle = m_workerPhase == WorkerPhase::Idle;
  portEXIT_CRITICAL(&m_workerMux);
  if (idle) return;
  notifyWorker();
}

bool UploadQueue::stopWorkerForVoice(uint32_t timeoutMs) {
  requestStopForVoice();
  if (!workerRunning()) return true;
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
  m_uploadPaused = false;
  // The service tick starts a pending worker. Keeping this nonblocking matters
  // because voice and music release paths run on the UI task.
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
    deleteFileIfOwnedUnlocked(m_items[i]);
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
    deleteFileIfOwnedUnlocked(m_items[i]);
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

bool UploadQueue::removeByFilePath(const char* filePath) {
  if (!m_initialized || !filePath || !filePath[0]) return false;
  MutexGuard g(m_mutex);
  for (int i = 0; i < m_count; i++) {
    if (strcmp(m_items[i].filePath, filePath) != 0) continue;
    if (m_items[i].status == QSTATUS_UPLOADING) return false;
    if(!services::media_upload_index::forget(filePath))return false;
    Serial.printf("[queue] Removing item for deleted file: %s\n", filePath);
    removeItemAtUnlocked(i);
    saveManifestUnlocked();
    snprintf(m_lastStatus, sizeof(m_lastStatus), "Recording deleted");
    return true;
  }
  services::media_upload_index::forget(filePath); // Unscheduled durable overflow.
  return false;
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
    struct Context {UploadQueue* queue;const QueueItem* item;uint32_t checked;};
    Context context{this,&item,millis()-10u};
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
        c.queue->reportProgress(c.item->id,sent,total);
    });
    strlcpy(item.lastError,result.reason,sizeof(item.lastError));
    using services::video_upload::Step;
    switch(result.step){
        case Step::Complete:return {UploadResultKind::HttpResponse,200,true,0};
        case Step::Progress:return {UploadResultKind::Progress,int(result.httpStatus),false,result.waitMs};
        case Step::Retry:return {UploadResultKind::RetryableFailure,int(result.httpStatus),true,0};
        case Step::Deferred:return {UploadResultKind::GlobalDeferral,int(result.httpStatus),false,result.waitMs};
        case Step::Cancelled:return {UploadResultKind::Aborted,int(result.httpStatus),false,0};
        case Step::Rejected:return {UploadResultKind::PermanentItemFailure,int(result.httpStatus),false,0};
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
            if (!saveManifestUnlocked()) {
                item = previous;
                return VideoEnqueue::StorageUnavailable;
            }
            notifyWorker();
            return VideoEnqueue::Queued;
        }
        size_t bytes=0;uint32_t modified=0;
        if(!hal::sd::fileInfo(filePath,bytes,modified))return VideoEnqueue::StorageUnavailable;
        if(!bytes||bytes>core::video_upload::kMaximumBytes)return VideoEnqueue::Invalid;
        if(!services::media_upload_index::remember("video",filePath,"video/x-msvideo",false,0))return VideoEnqueue::StorageUnavailable;
        if(m_count>=UPLOAD_QUEUE_MAX_ITEMS)return VideoEnqueue::Queued;
        // This is an explicit fresh request with no live/in-flight owner. Never
        // reuse a previous hash/receipt for potentially replaced source bytes.
        if(!erase(name)||save(name,record)!=Save::Saved)return VideoEnqueue::StorageUnavailable;
        QueueItem& item=m_items[m_count];memset(&item,0,sizeof(item));
        strlcpy(item.id,name,sizeof(item.id));strlcpy(item.type,"video",sizeof(item.type));
        strlcpy(item.filePath,filePath,sizeof(item.filePath));strlcpy(item.fileName,name,sizeof(item.fileName));
        strlcpy(item.mimeType,"video/x-msvideo",sizeof(item.mimeType));
        item.createdAt=millis();item.status=QSTATUS_PENDING;item.deleteAfterUpload=false;
        ++m_count;
        if(!saveManifestUnlocked()){
            --m_count; // Keep resume metadata: boot may recover the new manifest.
            return VideoEnqueue::StorageUnavailable;
        }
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
