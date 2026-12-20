#pragma once

/**
 * @file storage_actor.h
 * @brief Step 3.2 static Core 0 storage actor (6 KiB .bss stack).
 *
 * Owns the single boot-lifetime `storage_task` pinned to Core 0 (CORE_SVC) at
 * PRIO_SERVICE using the frozen 6,144-byte static stack budget
 * (`kernel::tasks::kStorageTaskStackBytes`).
 *
 * Responsibilities:
 *   1. Sole background NVS flash writer behind `core::store` RAM shadow cache.
 *   2. Exclusive SD persistence lane for `/kami/outbox.log` (`services::outbox`).
 *   3. Deferred SD journal persistence for `core::telemetry_queue`.
 *   4. Serialized async/sync SD file writes/removes/renames under `hal::bus::lockSpi()`.
 *
 * Camera 4 KiB paced AVI writes (`hal::sd::openWriter` / `writeStream`) remain
 * untouched and unregressed on their dedicated recording path.
 *
 * Zero presentation/app imports (satisfies check_architecture_dependencies.py).
 */

#include <cstddef>
#include <cstdint>

namespace services {
namespace storage_actor {

struct Stats {
    uint32_t commandsProcessed = 0u;
    uint32_t nvsDrains         = 0u;
    uint32_t telemetryDrains   = 0u;
    uint32_t sdOps             = 0u;
    uint32_t queueDrops        = 0u;
    uint32_t queueDepth        = 0u;
};

/**
 * Start `storage_task` on Core 0 with a 6,144 B static `.bss` stack, register
 * it in `hal::tasks`, and install async persistence hooks into `core::store`
 * and `core::telemetry_queue`. Idempotent.
 */
bool start();

/** True once `storage_task` has been created and is running. */
bool running();

/** True if the calling thread is `storage_task` itself. */
bool isCurrentTask();

/**
 * Synchronous FIFO durability barrier.
 *
 * Waits until all previously enqueued SD/outbox commands, pending NVS shadow
 * writes (`core::store`), and pending telemetry journal records have been
 * committed to flash/SD. Safe before start() and re-entrant on storage_task.
 */
bool flush(uint32_t timeoutMs = 3000u);

/** Non-blocking coalesced wakeup to drain dirty NVS shadow entries. */
void scheduleNvsDrain();

/** Non-blocking coalesced wakeup to flush pending telemetry SD journal writes. */
void scheduleTelemetryDrain();

// ── Serialized SD file operations (always hold hal::bus::lockSpi() on storage_task) ──

/** Async SD file operations (copy payload to PSRAM; direct fallback before start()). */
bool writeFileAsync(const char* path, const uint8_t* data, size_t len);
bool appendFileAsync(const char* path, const uint8_t* data, size_t len);
bool removeFileAsync(const char* path);
bool renameFileAsync(const char* from, const char* to);
bool replaceFileAsync(const char* tempPath, const char* destPath);
bool ensureDirAsync(const char* path);

/** Synchronous SD file operations executed on storage_task (re-entrant safe). */
bool writeFileSync(const char* path, const uint8_t* data, size_t len, uint32_t timeoutMs = 3000u);
bool appendFileSync(const char* path, const uint8_t* data, size_t len, uint32_t timeoutMs = 3000u);
bool removeFileSync(const char* path, uint32_t timeoutMs = 3000u);
bool renameFileSync(const char* from, const char* to, uint32_t timeoutMs = 3000u);
bool replaceFileSync(const char* tempPath, const char* destPath, uint32_t timeoutMs = 3000u);
bool ensureDirSync(const char* path, uint32_t timeoutMs = 3000u);

/**
 * Execute a custom storage callback strictly on `storage_task`.
 * - executeSync: blocks up to timeoutMs until fn(ctx) finishes on storage_task.
 *   Re-entrant safe if already on storage_task; executes inline before start().
 * - executeAsync: queues fn(ctx) onto storage_task (ctx must outlive execution).
 */
bool executeSync(bool (*fn)(void* ctx), void* ctx, uint32_t timeoutMs = 3000u);
bool executeAsync(void (*fn)(void* ctx), void* ctx);

/** Return runtime counters for diagnostics (`mem profile` / `storage status`). */
Stats stats();

}  // namespace storage_actor
}  // namespace services
