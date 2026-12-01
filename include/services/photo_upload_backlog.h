#pragma once
#include <stdint.h>
#include "upload_queue.h"
namespace services { namespace photo_upload_backlog {
// Service-task only, under ServiceWork. Incremental SD discovery and refill;
// files without an account/file-matching receipt remain durable pending work.
void tick(UploadQueue& queue);
// Cached observation only: safe from painters; includes scheduled photos once.
uint32_t pending(const UploadQueue::Counts& queue);
// Any task: request reconciliation after capture/deletion/manual sync.
void changed();
// Capture owner, once after a new original is successfully saved. Updates the
// badge even while Camera's peripheral reservation prevents service SD scans.
void saved(const UploadQueue::Counts& queue);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Transient development A/B probe: pauses discovery only, never active uploads.
struct DiscoveryStats {bool paused;uint32_t ticks,entries,milliseconds,maxMilliseconds;};
void setDiscoveryPausedForDevelopment(bool paused);
DiscoveryStats discoveryStatsForDevelopment();
#endif
} }
