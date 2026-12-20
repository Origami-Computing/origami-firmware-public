#pragma once

/**
 * @file outbox.h
 * @brief Unified durable `/kami/outbox.log` journal persisted exclusively on `storage_task`.
 *
 * Single append-only, CRC32-checked V2 outbox journal — the primary source of truth
 * for queued uploads (receipts have their own files, see receipt_store.h):
 *   - Active upload queue entries & capture sequence counters (replaces /upload_queue/manifest.json)
 *   - Durable pending overflow index (replaces /upload_pending/<name>.pending)
 *   - Video TUS 1.0.0 resumable session & offset state (replaces /upload_queue/video/<id>.0/.1)
 *   - Telemetry durable payloads (/api/device/logs, /crashes, /events)
 *
 * Every active media entry carries an immutable RFC-9562 UUIDv7 `clientMediaId`,
 * capture timestamp (`capturedAtUnix` on photo, video, and voice_memo),
 * `ownerAccountHash`, and TUS resume offset (`tusOffset`).
 *
 * Threading & memory:
 *   - All tables (entries, unmoved receipts, video resumes, compaction scratch) live in PSRAM
 *     (virtually zero internal DRAM .bss growth).
 *   - All SD writes (append + temp/bak/swap compaction) execute on `storage_task`
 *     under `hal::bus::lockSpi()`.
 *   - OutboxLock is never held across `storage_task` synchronous RPCs (deadlock-free).
 */

#include <cstddef>
#include <cstdint>

namespace services {
namespace outbox {

static constexpr char     kOutboxDir[]        = "/kami";
static constexpr char     kOutboxLogPath[]    = "/kami/outbox.log";
static constexpr char     kOutboxTmpPath[]    = "/kami/outbox.log.tmp";
static constexpr char     kOutboxBakPath[]    = "/kami/outbox.log.bak";
static constexpr uint32_t kSchemaVersion      = 2u;
static constexpr size_t   kMaxEntries         = 128u;
static constexpr size_t   kMaxReceipts        = 256u;   // Read only: what older firmware could store.
static constexpr size_t   kMaxVideoResumes    = 32u;
static constexpr size_t   kMaxReceiptAccounts = 64u;
static constexpr size_t   kPathCap            = 96u;
static constexpr size_t   kDedupeKeyCap       = 96u;
static constexpr size_t   kMimeCap            = 24u;
static constexpr size_t   kErrorCap           = 48u;
static constexpr size_t   kUuidCap            = 37u;   // 36 chars + NUL
static constexpr size_t   kOwnerHashCap       = 65u;   // 64 lowercase hex + NUL
static constexpr size_t   kSha256Cap          = 65u;   // 64 lowercase hex + NUL
static constexpr size_t   kSessionCap         = 37u;
static constexpr size_t   kQueueIdCap         = 24u;
static constexpr size_t   kTusEndpointCap     = 384u;
static constexpr size_t   kTusUrlCap          = 512u;
static constexpr size_t   kCompactThreshold   = 16u;

enum class Kind : uint8_t {
    Photo     = 0,  // POST /api/chat multipart (image/jpeg)
    Audio     = 1,  // POST /api/chat multipart (audio/wav)
    Video     = 2,  // 2-stage TUS 1.0.0 (/api/device/video/uploads -> /storage/v1/upload/resumable/sign)
    Telemetry = 3,  // /api/device/logs | /crashes | /events
    VoiceMemo = 4   // POST /api/chat multipart (timeline_only audio/wav)
};

enum class Endpoint : uint8_t {
    ChatMultipart    = 0,  // POST /api/chat
    VideoTusTwoStage = 1,  // /api/device/video/uploads -> /storage/v1/upload/resumable/sign
    DeviceLogs       = 2,  // POST /api/device/logs
    DeviceCrashes    = 3,  // POST /api/device/crashes
    DeviceEvents     = 4   // POST /api/device/events
};

enum class ItemState : uint8_t {
    Pending  = 0,
    InFlight = 1,
    Failed   = 2
};

struct EnqueueRequest {
    Kind        kind              = Kind::Photo;
    Endpoint    endpoint          = Endpoint::ChatMultipart;
    const char* dedupeKey         = nullptr;  // Optional; defaults to path when null/empty.
    const char* path              = nullptr;  // SD file path or payload descriptor.
    const char* mimeType          = nullptr;
    bool        deleteAfterUpload = false;
    uint32_t    capturedAtUnix    = 0u;
    uint32_t    createdMs         = 0u;
    const char* clientMediaId     = nullptr;  // Optional valid UUIDv7; generated if null/invalid.
    const char* ownerAccountHash  = nullptr;  // Optional 64-hex account hash at capture/enqueue.
    uint32_t    fileSize          = 0u;
    uint32_t    fileModified      = 0u;
    uint32_t    tusOffset         = 0u;
    bool        indexPending      = false;
    bool        syncPersist       = false;
};

struct Entry {
    uint32_t  id                          = 0u;
    Kind      kind                        = Kind::Photo;
    Endpoint  endpoint                    = Endpoint::ChatMultipart;
    ItemState state                       = ItemState::Pending;
    uint8_t   attempts                    = 0u;
    bool      deleteAfterUpload           = false;
    bool      indexPending                = false;
    uint32_t  createdMs                   = 0u;
    uint32_t  capturedAtUnix              = 0u;
    uint32_t  lastAttemptMs               = 0u;
    uint32_t  nextEligibleMs              = 0u;
    uint32_t  fileSize                    = 0u;
    uint32_t  fileModified                = 0u;
    uint32_t  tusOffset                   = 0u;
    char      clientMediaId[kUuidCap]     = {};
    char      ownerAccountHash[kOwnerHashCap] = {};
    char      dedupeKey[kDedupeKeyCap]    = {};
    char      path[kPathCap]              = {};
    char      mimeType[kMimeCap]          = {};
    char      lastError[kErrorCap]        = {};
};

struct ReceiptSent {
    char     tag[kOwnerHashCap] = {};
    uint32_t bytes              = 0u;
    uint32_t modified           = 0u;
};

/** Allocate in PSRAM (not stack!) — ~8.5 KiB due to 64-account sent/declined arrays. */
struct ReceiptData {
    bool        exists                             = false;
    bool        hasOwner                           = false;
    char        owner[kOwnerHashCap]               = {};
    size_t      sentCount                          = 0u;
    ReceiptSent sent[kMaxReceiptAccounts]          = {};
    size_t      declinedCount                      = 0u;
    char        declined[kMaxReceiptAccounts][kOwnerHashCap] = {};
    bool        reviewHeld                         = false;
    bool        cancelHeld                         = false;
    uint32_t    cancelHoldBytes                    = 0u;
    uint32_t    cancelHoldModified                 = 0u;
    char        cancelHoldAccount[kOwnerHashCap]   = {};
};

enum class ReceiptRead : uint8_t { Absent, Ok, Error };

struct VideoResumeData {
    char     queueId[kQueueIdCap]         = {};
    char     mediaName[kQueueIdCap]       = {};
    uint32_t mediaBytes                   = 0u;
    char     sha256[kSha256Cap]           = {};
    char     backendBinding[kOwnerHashCap] = {};
    char     session[kSessionCap]         = {};
    uint8_t  generation                   = 0u;
    uint32_t tusOffset                    = 0u;
    char     endpoint[kTusEndpointCap]    = {};
    char     location[kTusUrlCap]         = {};
    uint32_t sequence                     = 0u;
};

enum class ResumeRead : uint8_t { Absent, Ok, Error };

struct Status {
    bool     initialized            = false;
    bool     storageHealthy         = false;
    bool     legacyMigrated         = false;
    uint32_t schemaVersion          = kSchemaVersion;
    uint32_t pending                = 0u;
    uint32_t inFlight               = 0u;
    uint32_t failed                 = 0u;
    uint32_t total                  = 0u;
    uint32_t deliveredSinceBoot     = 0u;
    uint32_t replayedAtBoot         = 0u;
    uint32_t migratedLegacyCount    = 0u;
    uint32_t journalOpsSinceCompact = 0u;
    uint32_t compactions            = 0u;
    uint32_t journalErrors          = 0u;
    uint32_t nextId                 = 1u;
    uint32_t nextImgSeq             = 1u;
    uint32_t nextAudSeq             = 1u;
    uint32_t receiptCount           = 0u;
    uint32_t videoResumeCount       = 0u;
};

/** Optional injectable I/O backend for host unit tests (defaults to storage_actor on ESP32). */
struct IoBackend {
    bool   (*mounted)();
    bool   (*ensureDirSync)(const char* path);
    bool   (*existsSync)(const char* path);
    size_t (*readAllSync)(const char* path, char* buf, size_t maxBytes);
    bool   (*appendAsync)(const char* path, const uint8_t* data, size_t len);
    bool   (*writeTempAndSwapSync)(const char* tmpPath, const char* bakPath,
                                   const char* destPath, const uint8_t* data, size_t len);
    bool   (*promoteBackupSync)(const char* bakPath, const char* destPath);
    bool   (*runAsync)(void (*fn)(void*), void* ctx);
    bool   (*runSync)(bool (*fn)(void*), void* ctx, uint32_t timeoutMs);
    uint32_t (*nowMs)();
    // Extended hooks (optional; default to nullptr for backward compatibility):
    size_t   (*readBinarySync)(const char* path, uint8_t* buf, size_t maxBytes) = nullptr;
    bool     (*removeSync)(const char* path) = nullptr;
    bool     (*listDirSync)(const char* dir,
                            void (*cb)(const char* name, bool isDir, void* ctx),
                            void* ctx) = nullptr;
    uint64_t (*unixTimeMs)() = nullptr;
    bool     (*appendSync)(const char* path, const uint8_t* data, size_t len) = nullptr;
};

/** Install a custom I/O backend (host tests only; pass nullptr to restore default). */
void setIoBackendForTest(const IoBackend* backend);
/** Reset in-memory outbox state (host tests simulating reboot). */
void resetForTest();
// Factory reset (services::device_reset): drop the whole journal (upload queue
// state, receipts/owner mappings, pending index, video resumes) and its
// backup/temp files; media files are untouched. Re-inits empty.
bool wipeForFactoryReset();

/** RFC-9562 UUIDv7 generation (strictly monotonic ms timestamp + version 7 + variant 10xx). */
void generateUuidV7(char out[kUuidCap], uint64_t nowMsOverride = 0u);
bool isValidUuidV7(const char* uuid);
uint64_t uuidV7TimestampMs(const char* uuid);

/** Initialize PSRAM tables, replay `/kami/outbox.log`, and run one-time legacy boot migration. */
bool init();
bool initialized();
/** True when initialized, SD is mounted, and boot replay encountered no fatal unreadable log. */
bool storageHealthy();

/** One-time boot migrator importing the legacy manifest, pending index and video resume
 *  records into `/kami/outbox.log`. Idempotent. Legacy receipts belong to receipt_store. */
uint32_t migrateLegacyStores();

/** Default endpoint helper for a given payload kind. */
Endpoint defaultEndpointFor(Kind kind);
const char* kindName(Kind kind);
const char* endpointName(Endpoint endpoint);

/**
 * Append a new item to `/kami/outbox.log`.
 * Idempotent on `dedupeKey` (or `path` if `dedupeKey` is null/empty): if an active
 * Pending/InFlight entry already exists with the same key, returns true with its
 * existing ID and immutable UUIDv7 `clientMediaId`, writing zero duplicate records.
 */
bool enqueue(const EnqueueRequest& req, uint32_t* outId = nullptr);

/**
 * Convenience bridge for UploadQueue image/audio/video items.
 * Maps type ("image" / "audio" / "video") to Kind + live staging Endpoint.
 */
bool mirrorUploadEnqueue(const char* type, const char* filePath, const char* mimeType,
                         bool deleteAfterUpload, uint32_t capturedAtUnix,
                         uint32_t* outId = nullptr,
                         const char* ownerAccountHash = nullptr,
                         bool syncPersist = false);

/** Inspect the oldest Pending item whose `nextEligibleMs` is due (ready for net_task). */
bool peekNext(Entry& out, uint32_t nowMs = 0u);

/** Look up an active entry by ID or canonical path. */
bool findById(uint32_t id, Entry& out);
bool findByPath(const char* path, Entry& out);
bool getClientMediaIdByPath(const char* path, char* out, size_t cap);

/** Copy active entries (in queue order) into caller-provided buffer (PSRAM). */
size_t listEntries(Entry* out, size_t maxCount);

/** Transition item to InFlight (RAM-only; reboot resets InFlight -> Pending). */
bool markInFlight(uint32_t id);
bool markInFlightByPath(const char* path);
/** Return an InFlight item back to Pending without charging an attempt (e.g. pause/deferral). */
bool clearInFlightByPath(const char* path);

/** Mark item delivered, remove from active RAM index, append DONE & compact when due. */
bool markDone(uint32_t id);
bool markDoneByPath(const char* path);

/** Record retryable failure, increment attempts, set backoff & append RETRY (preserves UUIDv7!). */
bool markRetry(uint32_t id, uint32_t backoffMs, const char* error = nullptr);
bool markRetryByPath(const char* path, uint32_t backoffMs, const char* error = nullptr);

/** Mark item permanently failed (preserved for inspection) & append FAIL (preserves UUIDv7!). */
bool markFailed(uint32_t id, const char* error = nullptr);
bool markFailedByPath(const char* path, const char* error = nullptr);

/** Update TUS upload byte offset for an active video entry in `/kami/outbox.log`. */
bool updateTusOffset(const char* path, uint32_t tusOffset, bool sync = false);

/** Reset retry state for one entry (preserving UUIDv7) or all entries. */
bool resetEntryRetryByPath(const char* path, bool sync = true);
bool resetAllRetries(bool sync = true);

/** Rotate an active entry to the back of the queue (for fair turn rotation). */
bool rotateToBackByPath(const char* path, bool sync = false);

/** Cancel/withdraw item(s) without marking delivered; appends CANCEL & compacts. */
bool cancel(uint32_t id);
bool cancelByPath(const char* path);
/** Cancel all active entries under `pathPrefix` (for UploadQueue::FileMutation). */
size_t cancelSubtree(const char* pathPrefix);
/** Cancel all Pending entries (preserving InFlight). */
size_t cancelAllPending();

// ── Durable Working Queue Snapshot Sync (replaces /upload_queue/manifest.json) ──

struct QueueSyncItem {
    char      type[8]            = {};  // "image", "audio", "video"
    char      filePath[kPathCap] = {};
    char      mimeType[kMimeCap] = {};
    uint32_t  createdMs          = 0u;
    uint32_t  capturedAtUnix     = 0u;
    uint8_t   attempts           = 0u;
    bool      isFailed           = false;
    bool      deleteAfterUpload  = false;
    char      lastError[kErrorCap] = {};
    char      ownerAccountHash[kOwnerHashCap] = {};
};

/**
 * Atomically persist the UploadQueue working window + capture sequence counters
 * into `/kami/outbox.log` (temp+bak+swap with CRC32). Preserves immutable UUIDv7
 * `clientMediaId`, `ownerAccountHash`, `tusOffset`, telemetry entries, overflow
 * `indexPending` entries, unmoved receipts, and video TUS resumes.
 * Returns false on I/O failure without mutating in-memory state.
 */
bool syncWorkingQueue(uint32_t nextImgSeq, uint32_t nextAudSeq,
                      const QueueSyncItem* items, size_t count);

// ── Durable Capture Sequence Counters (replaces manifest.json nextImgId/nextAudId) ──

uint32_t nextImageSeq();
uint32_t nextAudioSeq();
bool setSequenceCounters(uint32_t nextImg, uint32_t nextAud, bool sync = true);
bool reserveSequence(bool isImageOrVideo, uint32_t& outSeq);

// ── Durable Pending Overflow Index (replaces /upload_pending/*.pending) ────────

bool rememberPendingIndex(const char* type, const char* path, const char* mime,
                          bool owned, uint32_t capturedAtUnix,
                          uint32_t fileSize, uint32_t fileModified,
                          const char* ownerAccountHash);
bool forgetPendingIndex(const char* path);
bool preparePendingIndexMutation(const char* pathPrefix, bool removePending);
size_t listPendingIndex(Entry* out, size_t maxCount);

// ── Receipts Awaiting Their Own File ─────────────────────────────────────────
// Firmware up to v0.1.239 kept receipts in this log, at most kMaxReceipts of them.
// New ones are never added; receipt_store copies each to its own file, then drops it.

/** Absent: no receipt for this path is waiting here (it may have its own file). */
ReceiptRead getReceipt(const char* path, ReceiptData& out);
/** Media path of the index-th waiting receipt; false past the last one. */
bool receiptPathAt(size_t index, char* out, size_t cap);
/** Forget a receipt that now has its own file, or whose media was deleted. */
bool dropReceipt(const char* path);

// ── Video TUS Resume State (replaces /upload_queue/video/<id>.0/.1) ──────────

ResumeRead getVideoResume(const char* queueId, VideoResumeData& out);
bool putVideoResume(const char* queueId, const VideoResumeData& data, bool sync = true);
bool eraseVideoResume(const char* queueId, bool sync = true);
// True while Kami holds an unfinished upload for this video (its record names a
// session). Memory only: false when the log is not loaded. Any task.
bool hasVideoSession(const char* queueId);
// Names the index-th saved record and the account binding it was made for. False
// past the end. Positions shift when a record is added or erased.
bool videoResumeAt(size_t index, char* queueId, size_t idCap, char* binding, size_t bindingCap);

/** Force a synchronous crash-safe compaction of `/kami/outbox.log` on storage_task. */
bool compactSync(uint32_t timeoutMs = 3000u);

/** Active entry count (pending + inFlight + failed) and full status snapshot. */
size_t count();
Status status();

/** Print machine-readable outbox summary to Serial (`queue status` / diagnostics). */
void dumpDebugState();

}  // namespace outbox
}  // namespace services
