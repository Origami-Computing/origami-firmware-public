#pragma once
#include <stdint.h>
#include "upload_queue.h"
namespace services { namespace photo_upload_backlog {
// Service-task only, under ServiceWork. Incremental discovery over /photos then
// /videos, classified by receipt (docs/architecture/media-sync-ownership.md):
// unowned media is claimed by the current account; this account's undelivered
// media is counted and queued; delivered, declined and held media is skipped;
// another account's media is only counted for the adoption prompt. Rescans when
// the account or its verified identity changes (upgrading receipt tags).
void tick(UploadQueue& queue);
// Cached observation only: safe from painters; includes scheduled photos once.
uint32_t pending(const UploadQueue::Counts& queue);
// From the last complete scan for the current account (0 until one completes).
// Any task. foreign: another account's photos/videos not adopted or declined
// here (the adoption prompt). declined: those this account answered "No" to.
struct Adoption { uint32_t foreign = 0, declined = 0, scans = 0; };
Adoption adoption();
// Any task: apply an adoption answer to every such file during the next full
// discovery pass (service task), then rescan. yes claims them for the current
// account (they then queue normally); no records a decline. includeDeclined
// (Settings "Find photos from other accounts") also applies to declined files.
void requestAdoption(bool yes, bool includeDeclined);
// True while a requested answer has not been applied by a full pass yet.
bool adoptionPending();
// Service task: UTC capture time stored in one of our photos, 0 if it has none.
uint32_t capturedAt(const char* path);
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
