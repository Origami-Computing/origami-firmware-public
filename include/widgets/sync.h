#pragma once

#include <stddef.h>
#include "services/custom_apps.h"
#include <stdint.h>
#include "core/app_store_qr.h"

namespace widgets {
namespace sync {

/**
 * Pull backend widgets into account-scoped persistent packages.
 *
 * GET <backend>/api/device-widgets (X-Api-Key auth) for the manifest, then
 * each script body, installing on mounted SD or internal flash. Synchronous — blocks
 * the calling task for the duration of the HTTP round-trips.
 *
 * Bodies (manifest <=64 KiB, script <=32 KiB, data <=8 KiB) and the bounded
 * manifest parser use PSRAM. Only completely received bodies are written; a
 * failed script leaves the manifest pending for a later retry. Earlier successful
 * file writes are not rolled back. Agent allocation/admission is unchanged.
 *
 * Returns the number of widgets written, or -1 on error (errOut filled with
 * a short human-readable reason).
 */
int syncFromBackend(char* errOut, size_t errLen);

/**
 * Fetch ONE widget by backend ID and install a validated persistent package.
 * Used by the push-driven launch flow (widget_ready) to pull the freshly
 * generated widget without a full manifest sync. Returns 0 on success, -1 on
 * error (errOut filled). Worker-only; UI callers submit through widgets::storage.
 */
int syncOne(const char* id, const char* slug, char* errOut, size_t errLen,
            services::custom_apps::Identity* installed = nullptr);

// Existing widget worker only, after network admission. No credentials are sent.
// On success, a numeric request is replaced with its resolved URL/hash so
// storage uses the same namespace as a direct package QR. Failure leaves it intact.
services::custom_apps::Result download(core::app_store::Download&,
    services::custom_apps::Package&, services::custom_apps::Cancel);

/**
 * Spawn the background poll task (widget_poll, Core 0, PRIO_SERVICE).
 * Call once from services::startBackgroundTasks() after WiFi task is up.
 * The task wakes every WIDGET_POLL_INTERVAL_MS, fetches the manifest, and
 * calls syncFromBackend() only when the manifest has changed.
 */
bool startPolling(); // false if worker creation failed; safe to retry

/** Wake the existing worker for foreground data; does not bypass admission/rate limits. */
void requestPoll();

/**
 * Cooperatively pause the background poller at a point where it owns no
 * HTTP/TLS or SD resources. Returns false if an in-flight request does not
 * reach a checkpoint before timeoutMs.
 */
bool suspendPolling(uint32_t timeoutMs = 5000);
// Upload admission only: retire an idle paused poller so its internal stack is
// returned to the heap. resumePolling requests a deferred service-task restart.
bool reclaimPollingStack(uint32_t timeoutMs);
// Read-only, any task: internal heap bytes reclaimPollingStack() could return now
// (the poller's heap stack while it runs, else 0). An estimate for admission:
// a poller borrowing the static network slot during phone setup returns none.
size_t reclaimablePollingStackBytes();
void restartPollingIfRequested();
/** Nonblocking foreground handover; query acknowledgement before starting TLS. */
void requestPollingPause();
bool pollingPaused();
// True while the poll/storage worker task exists. During phone setup it exits
// when idle so BLE can reclaim its internal stack. Any task.
bool pollTaskRunning();

/** Resume a poller paused by suspendPolling(). */
void resumePolling();

/**
 * Returns true (and clears the flag) if a background sync completed since
 * the last call. Safe to call from ui_task — written by widget_poll task
 * using atomic publication and read-clear. Multiple completions coalesce.
 */
bool takeSyncNotification();

}  // namespace sync
}  // namespace widgets
