#include "services/storage_actor.h"

#include <Arduino.h>
#include <atomic>
#include <cstring>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "core/store.h"
#include "core/telemetry_queue.h"
#include "core/watchdog.h"
#include "hal/hal_sd.h"
#include "hal/hal_tasks.h"
#include "kernel/ipc.h"
#include "kernel/static_tasks.h"

namespace services {
namespace storage_actor {

namespace {

static_assert(kernel::tasks::kStorageTaskStackBytes == 6144u,
              "storage_task must use the frozen 6 KiB static stack budget");

// Frozen 6,144-byte static .bss stack + StaticTask_t TCB (zero heap allocation).
kernel::tasks::StaticActorStorage<kernel::tasks::kStorageTaskStackBytes> s_actorStorage;

constexpr size_t   kPathCap        = 128u;
constexpr uint32_t kIdleWakeMs     = 250u;   // Keeps TWDT fed & catches any coalesced drain.
constexpr size_t   kCmdQueueCap    = 32u;

enum class CmdKind : uint8_t {
    None = 0,
    NvsDrain,
    TelemetryDrain,
    SdWriteAsync,
    SdAppendAsync,
    SdRemoveAsync,
    SdRenameAsync,
    SdReplaceAsync,
    SdEnsureDirAsync,
    CustomAsync,
    CustomSync,
    FlushBarrier
};

struct SdAsyncPayload {
    char     path[kPathCap];
    char     auxPath[kPathCap];
    uint8_t* data;
    size_t   len;
};

struct StorageCmd {
    CmdKind  kind      = CmdKind::None;
    uint32_t syncToken = 0u;
    void*    payload   = nullptr;
    bool   (*syncFn)(void*)  = nullptr;
    void   (*asyncFn)(void*) = nullptr;
};

static_assert(std::is_trivially_copyable<StorageCmd>::value,
              "StorageCmd must be trivially copyable for StaticQueue");

// Static command queue (~1 KiB in .bss, zero heap allocation).
kernel::StaticQueue<StorageCmd, kCmdQueueCap> s_cmdQueue;

// Static synchronization primitives for synchronous barriers (zero heap allocation).
StaticSemaphore_t s_syncMutexBuf{};
SemaphoreHandle_t s_syncMutex   = nullptr;
StaticSemaphore_t s_syncDoneBuf{};
SemaphoreHandle_t s_syncDoneSem = nullptr;
portMUX_TYPE      s_syncStateMux = portMUX_INITIALIZER_UNLOCKED;

uint32_t s_nextSyncToken   = 0u;
uint32_t s_activeSyncToken = 0u;
bool     s_syncExecuting   = false;
bool     s_syncResult      = false;

std::atomic<bool> s_started{false};
std::atomic<bool> s_nvsDrainPending{false};
std::atomic<bool> s_telemetryDrainPending{false};

std::atomic<uint32_t> s_commandsProcessed{0u};
std::atomic<uint32_t> s_nvsDrains{0u};
std::atomic<uint32_t> s_telemetryDrains{0u};
std::atomic<uint32_t> s_sdOps{0u};
std::atomic<uint32_t> s_queueDrops{0u};

void* psramAlloc(size_t bytes) {
    if (bytes == 0u) return nullptr;
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(bytes);
    return p;
}

void psramFree(void* ptr) {
    if (ptr) heap_caps_free(ptr);
}

SdAsyncPayload* makeSdPayload(const char* path, const char* auxPath,
                              const uint8_t* data, size_t len) {
    if (!path || !path[0] || strnlen(path, kPathCap) >= kPathCap) return nullptr;
    if (auxPath && strnlen(auxPath, kPathCap) >= kPathCap) return nullptr;
    if (len > 0u && !data) return nullptr;

    auto* p = static_cast<SdAsyncPayload*>(psramAlloc(sizeof(SdAsyncPayload)));
    if (!p) return nullptr;
    memset(p, 0, sizeof(SdAsyncPayload));
    strlcpy(p->path, path, sizeof(p->path));
    if (auxPath) strlcpy(p->auxPath, auxPath, sizeof(p->auxPath));
    if (len > 0u) {
        p->data = static_cast<uint8_t*>(psramAlloc(len));
        if (!p->data) {
            psramFree(p);
            return nullptr;
        }
        memcpy(p->data, data, len);
        p->len = len;
    }
    return p;
}

void freeSdPayload(SdAsyncPayload* p) {
    if (!p) return;
    if (p->data) psramFree(p->data);
    psramFree(p);
}

void drainAllPendingWorkInline() {
    if (s_nvsDrainPending.exchange(false, std::memory_order_acq_rel) ||
        core::store::shadowStats().dirtyEntries > 0u) {
        if (core::store::drainPendingWrites(0u) > 0u) {
            s_nvsDrains.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    if (s_telemetryDrainPending.exchange(false, std::memory_order_acq_rel)) {
        core::telemetry_queue::flushJournalFromStorageActor();
        s_telemetryDrains.fetch_add(1u, std::memory_order_relaxed);
    }
}

void executeCommand(const StorageCmd& cmd) {
    switch (cmd.kind) {
        case CmdKind::NvsDrain:
            s_nvsDrainPending.store(false, std::memory_order_release);
            if (core::store::drainPendingWrites(0u) > 0u) {
                s_nvsDrains.fetch_add(1u, std::memory_order_relaxed);
            }
            break;

        case CmdKind::TelemetryDrain:
            s_telemetryDrainPending.store(false, std::memory_order_release);
            core::telemetry_queue::flushJournalFromStorageActor();
            s_telemetryDrains.fetch_add(1u, std::memory_order_relaxed);
            break;

        case CmdKind::SdWriteAsync: {
            auto* p = static_cast<SdAsyncPayload*>(cmd.payload);
            if (p) {
                (void)hal::sd::writeFile(p->path, p->data ? p->data : reinterpret_cast<const uint8_t*>(""), p->len);
                freeSdPayload(p);
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
            }
            break;
        }

        case CmdKind::SdAppendAsync: {
            auto* p = static_cast<SdAsyncPayload*>(cmd.payload);
            if (p) {
                (void)hal::sd::appendFile(p->path, p->data, p->len);
                freeSdPayload(p);
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
            }
            break;
        }

        case CmdKind::SdRemoveAsync: {
            auto* p = static_cast<SdAsyncPayload*>(cmd.payload);
            if (p) {
                (void)hal::sd::removeFile(p->path);
                freeSdPayload(p);
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
            }
            break;
        }

        case CmdKind::SdRenameAsync: {
            auto* p = static_cast<SdAsyncPayload*>(cmd.payload);
            if (p) {
                (void)hal::sd::renameFile(p->path, p->auxPath);
                freeSdPayload(p);
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
            }
            break;
        }

        case CmdKind::SdReplaceAsync: {
            auto* p = static_cast<SdAsyncPayload*>(cmd.payload);
            if (p) {
                (void)hal::sd::replaceFile(p->path, p->auxPath);
                freeSdPayload(p);
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
            }
            break;
        }

        case CmdKind::SdEnsureDirAsync: {
            auto* p = static_cast<SdAsyncPayload*>(cmd.payload);
            if (p) {
                (void)hal::sd::ensureDir(p->path);
                freeSdPayload(p);
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
            }
            break;
        }

        case CmdKind::CustomAsync:
            if (cmd.asyncFn) {
                cmd.asyncFn(cmd.payload);
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
            }
            break;

        case CmdKind::CustomSync: {
            bool claimed = false;
            portENTER_CRITICAL(&s_syncStateMux);
            if (s_activeSyncToken == cmd.syncToken && cmd.syncToken != 0u) {
                s_syncExecuting = true;
                claimed = true;
            }
            portEXIT_CRITICAL(&s_syncStateMux);

            if (claimed) {
                const bool res = cmd.syncFn ? cmd.syncFn(cmd.payload) : false;
                s_sdOps.fetch_add(1u, std::memory_order_relaxed);
                portENTER_CRITICAL(&s_syncStateMux);
                s_syncResult = res;
                s_syncExecuting = false;
                portEXIT_CRITICAL(&s_syncStateMux);
                xSemaphoreGive(s_syncDoneSem);
            }
            break;
        }

        case CmdKind::FlushBarrier: {
            // Drain all remaining NVS shadow writes and telemetry journal writes
            // before releasing the synchronous caller.
            drainAllPendingWorkInline();
            bool shouldSignal = false;
            portENTER_CRITICAL(&s_syncStateMux);
            if (s_activeSyncToken == cmd.syncToken && cmd.syncToken != 0u) {
                s_syncResult = true;
                shouldSignal = true;
            }
            portEXIT_CRITICAL(&s_syncStateMux);
            if (shouldSignal) {
                xSemaphoreGive(s_syncDoneSem);
            }
            break;
        }

        case CmdKind::None:
        default:
            break;
    }
    s_commandsProcessed.fetch_add(1u, std::memory_order_relaxed);
}

void storageTaskLoop(void*) {
    core::watchdog::subscribe();
    for (;;) {
        StorageCmd cmd{};
        if (s_cmdQueue.pop(cmd, kIdleWakeMs)) {
            core::watchdog::feed();
            executeCommand(cmd);
        } else {
            core::watchdog::feed();
            // Periodic safety net: commit any coalesced NVS/telemetry dirty flags
            // even if a non-blocking queue notification was dropped under burst load.
            drainAllPendingWorkInline();
        }
    }
}

bool enqueueSdAsync(CmdKind kind, const char* path, const char* auxPath,
                    const uint8_t* data, size_t len) {
    if (!s_started.load(std::memory_order_acquire)) {
        switch (kind) {
            case CmdKind::SdWriteAsync:     return hal::sd::writeFile(path, data, len);
            case CmdKind::SdAppendAsync:    return hal::sd::appendFile(path, data, len);
            case CmdKind::SdRemoveAsync:    return hal::sd::removeFile(path);
            case CmdKind::SdRenameAsync:    return hal::sd::renameFile(path, auxPath);
            case CmdKind::SdReplaceAsync:   return hal::sd::replaceFile(path, auxPath);
            case CmdKind::SdEnsureDirAsync: return hal::sd::ensureDir(path);
            default: return false;
        }
    }

    SdAsyncPayload* payload = makeSdPayload(path, auxPath, data, len);
    if (!payload) return false;

    StorageCmd cmd{};
    cmd.kind    = kind;
    cmd.payload = payload;
    if (!s_cmdQueue.push(cmd, 0u)) {
        freeSdPayload(payload);
        s_queueDrops.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool runSyncCommand(CmdKind kind, bool (*fn)(void*), void* ctx, uint32_t timeoutMs) {
    if (!s_started.load(std::memory_order_acquire) || isCurrentTask()) {
        if (kind == CmdKind::FlushBarrier) {
            drainAllPendingWorkInline();
            return true;
        }
        return fn ? fn(ctx) : false;
    }
    if (!s_syncMutex || !s_syncDoneSem) return false;
    if (xSemaphoreTake(s_syncMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
        return false;
    }

    (void)xSemaphoreTake(s_syncDoneSem, 0u);
    uint32_t token = 0u;
    portENTER_CRITICAL(&s_syncStateMux);
    token = ++s_nextSyncToken;
    if (token == 0u) token = ++s_nextSyncToken;
    s_activeSyncToken = token;
    s_syncExecuting   = false;
    s_syncResult      = false;
    portEXIT_CRITICAL(&s_syncStateMux);

    StorageCmd cmd{};
    cmd.kind      = kind;
    cmd.syncToken = token;
    cmd.syncFn    = fn;
    cmd.payload   = ctx;

    bool ok = false;
    if (s_cmdQueue.push(cmd, timeoutMs)) {
        if (xSemaphoreTake(s_syncDoneSem, pdMS_TO_TICKS(timeoutMs)) == pdTRUE) {
            portENTER_CRITICAL(&s_syncStateMux);
            ok = s_syncResult;
            if (s_activeSyncToken == token) s_activeSyncToken = 0u;
            portEXIT_CRITICAL(&s_syncStateMux);
        } else {
            // Timed out: cancel token atomically. If storage_task already started
            // executing fn(ctx), wait for it to finish so stack ctx stays valid.
            bool mustWait = false;
            portENTER_CRITICAL(&s_syncStateMux);
            if (s_syncExecuting) {
                mustWait = true;
            } else if (s_activeSyncToken == token) {
                s_activeSyncToken = 0u;
            }
            portEXIT_CRITICAL(&s_syncStateMux);
            if (mustWait) {
                (void)xSemaphoreTake(s_syncDoneSem, portMAX_DELAY);
                portENTER_CRITICAL(&s_syncStateMux);
                ok = s_syncResult;
                if (s_activeSyncToken == token) s_activeSyncToken = 0u;
                portEXIT_CRITICAL(&s_syncStateMux);
            }
        }
    } else {
        portENTER_CRITICAL(&s_syncStateMux);
        if (s_activeSyncToken == token) s_activeSyncToken = 0u;
        portEXIT_CRITICAL(&s_syncStateMux);
        s_queueDrops.fetch_add(1u, std::memory_order_relaxed);
    }

    xSemaphoreGive(s_syncMutex);
    return ok;
}

bool flushHookForStore(uint32_t timeoutMs) {
    return flush(timeoutMs);
}

const core::store::AsyncWriterHooks kStoreHooks = {
    scheduleNvsDrain,
    flushHookForStore,
};

}  // namespace

// ── Public API ───────────────────────────────────────────────────────────────

bool start() {
    if (s_started.load(std::memory_order_acquire)) return true;

    if (!s_cmdQueue.init()) {
        Serial.println("[storage] FAILED to initialize StaticQueue");
        return false;
    }
    if (!s_syncMutex) {
        s_syncMutex = xSemaphoreCreateMutexStatic(&s_syncMutexBuf);
    }
    if (!s_syncDoneSem) {
        s_syncDoneSem = xSemaphoreCreateBinaryStatic(&s_syncDoneBuf);
    }
    if (!s_syncMutex || !s_syncDoneSem) {
        Serial.println("[storage] FAILED to initialize static sync primitives");
        return false;
    }

    const auto& spec = kernel::tasks::actorSpec(kernel::tasks::ActorId::Storage);
    TaskHandle_t handle = s_actorStorage.create(spec, storageTaskLoop, nullptr);
    if (!handle) {
        Serial.println("[storage] FAILED to create static storage_task");
        return false;
    }

    hal::tasks::registerBootHandle(hal::tasks::Id::Storage, handle);
    s_started.store(true, std::memory_order_release);

    // Install downward async hooks so core::store and core::telemetry_queue
    // offload NVS flash and SD journal writes to storage_task without importing services.
    core::store::registerAsyncWriter(&kStoreHooks);
    core::telemetry_queue::registerAsyncJournalFlusher(scheduleTelemetryDrain);

    Serial.printf("[storage] started static '%s' core=%d prio=%u stack=%uB (.bss)\n",
                  spec.name, (int)spec.core, (unsigned)spec.priority,
                  (unsigned)spec.stackBytes);
    return true;
}

bool running() {
    return s_started.load(std::memory_order_acquire);
}

bool isCurrentTask() {
    return s_started.load(std::memory_order_acquire) &&
           s_actorStorage.handle != nullptr &&
           xTaskGetCurrentTaskHandle() == s_actorStorage.handle;
}

bool flush(uint32_t timeoutMs) {
    return runSyncCommand(CmdKind::FlushBarrier, nullptr, nullptr, timeoutMs);
}

void scheduleNvsDrain() {
    if (!s_started.load(std::memory_order_acquire)) return;
    if (s_nvsDrainPending.exchange(true, std::memory_order_acq_rel)) {
        return;  // Already queued; coalesced.
    }
    StorageCmd cmd{};
    cmd.kind = CmdKind::NvsDrain;
    if (!s_cmdQueue.push(cmd, 0u)) {
        // Leave s_nvsDrainPending=true so periodic idle wake picks it up.
        s_queueDrops.fetch_add(1u, std::memory_order_relaxed);
    }
}

void scheduleTelemetryDrain() {
    if (!s_started.load(std::memory_order_acquire)) return;
    if (s_telemetryDrainPending.exchange(true, std::memory_order_acq_rel)) {
        return;  // Already queued; coalesced.
    }
    StorageCmd cmd{};
    cmd.kind = CmdKind::TelemetryDrain;
    if (!s_cmdQueue.push(cmd, 0u)) {
        s_queueDrops.fetch_add(1u, std::memory_order_relaxed);
    }
}

bool writeFileAsync(const char* path, const uint8_t* data, size_t len) {
    return enqueueSdAsync(CmdKind::SdWriteAsync, path, nullptr, data, len);
}

bool appendFileAsync(const char* path, const uint8_t* data, size_t len) {
    return enqueueSdAsync(CmdKind::SdAppendAsync, path, nullptr, data, len);
}

bool removeFileAsync(const char* path) {
    return enqueueSdAsync(CmdKind::SdRemoveAsync, path, nullptr, nullptr, 0u);
}

bool renameFileAsync(const char* from, const char* to) {
    return enqueueSdAsync(CmdKind::SdRenameAsync, from, to, nullptr, 0u);
}

bool replaceFileAsync(const char* tempPath, const char* destPath) {
    return enqueueSdAsync(CmdKind::SdReplaceAsync, tempPath, destPath, nullptr, 0u);
}

bool ensureDirAsync(const char* path) {
    return enqueueSdAsync(CmdKind::SdEnsureDirAsync, path, nullptr, nullptr, 0u);
}

bool writeFileSync(const char* path, const uint8_t* data, size_t len, uint32_t timeoutMs) {
    struct Ctx { const char* path; const uint8_t* data; size_t len; } ctx{path, data, len};
    return executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        return hal::sd::writeFile(c->path, c->data, c->len);
    }, &ctx, timeoutMs);
}

bool appendFileSync(const char* path, const uint8_t* data, size_t len, uint32_t timeoutMs) {
    struct Ctx { const char* path; const uint8_t* data; size_t len; } ctx{path, data, len};
    return executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        return hal::sd::appendFile(c->path, c->data, c->len);
    }, &ctx, timeoutMs);
}

bool removeFileSync(const char* path, uint32_t timeoutMs) {
    struct Ctx { const char* path; } ctx{path};
    return executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        return hal::sd::removeFile(c->path);
    }, &ctx, timeoutMs);
}

bool renameFileSync(const char* from, const char* to, uint32_t timeoutMs) {
    struct Ctx { const char* from; const char* to; } ctx{from, to};
    return executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        return hal::sd::renameFile(c->from, c->to);
    }, &ctx, timeoutMs);
}

bool replaceFileSync(const char* tempPath, const char* destPath, uint32_t timeoutMs) {
    struct Ctx { const char* tmp; const char* dst; } ctx{tempPath, destPath};
    return executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        return hal::sd::replaceFile(c->tmp, c->dst);
    }, &ctx, timeoutMs);
}

bool ensureDirSync(const char* path, uint32_t timeoutMs) {
    struct Ctx { const char* path; } ctx{path};
    return executeSync([](void* raw) -> bool {
        auto* c = static_cast<Ctx*>(raw);
        return hal::sd::ensureDir(c->path);
    }, &ctx, timeoutMs);
}

bool executeSync(bool (*fn)(void* ctx), void* ctx, uint32_t timeoutMs) {
    return runSyncCommand(CmdKind::CustomSync, fn, ctx, timeoutMs);
}

bool executeAsync(void (*fn)(void* ctx), void* ctx) {
    if (!fn) return false;
    if (!s_started.load(std::memory_order_acquire)) {
        fn(ctx);
        return true;
    }
    StorageCmd cmd{};
    cmd.kind    = CmdKind::CustomAsync;
    cmd.asyncFn = fn;
    cmd.payload = ctx;
    if (!s_cmdQueue.push(cmd, 0u)) {
        s_queueDrops.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    return true;
}

Stats stats() {
    Stats st{};
    st.commandsProcessed = s_commandsProcessed.load(std::memory_order_relaxed);
    st.nvsDrains         = s_nvsDrains.load(std::memory_order_relaxed);
    st.telemetryDrains   = s_telemetryDrains.load(std::memory_order_relaxed);
    st.sdOps             = s_sdOps.load(std::memory_order_relaxed);
    st.queueDrops        = s_queueDrops.load(std::memory_order_relaxed);
    st.queueDepth        = static_cast<uint32_t>(s_cmdQueue.count());
    return st;
}

}  // namespace storage_actor
}  // namespace services
