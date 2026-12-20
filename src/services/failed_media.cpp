#include "services/failed_media.h"
#include "services/gallery_receipt.h"
#include "services/photo_upload_backlog.h"
#include "services/video_upload_accounts.h"
#include "core/board_time.h"
#include "core/device_id.h"
#include "hal/hal_sd.h"
#include "upload_queue.h"
#include <Arduino.h>
#include <atomic>
#include <cstring>
#include <ctime>
#include <esp_heap_caps.h>

namespace services { namespace failed_media {
namespace {
constexpr uint32_t kDay = 24u * 60u * 60u;
constexpr uint32_t kPassEveryMs = 10u * 60u * 1000u;
constexpr uint32_t kRetryPassMs = 60u * 1000u;  // after a card error

// PSRAM, allocated once. The service task fills `next` and publishes by swapping.
struct Lists { Item items[2][kMaxListed]; char name[256]; };
Lists* s_lists = nullptr;
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;  // published fields and s_request
unsigned s_shown = 0;
uint32_t s_listed = 0, s_total = 0;
char s_request[outbox::kPathCap] = {};
std::atomic<uint32_t> s_revision{1};
std::atomic<uint32_t> s_generation{1};
std::atomic<bool> s_retryAll{false};

// Service task only.
hal::sd::DirectoryReader s_folder;
bool s_scanning = false, s_passRetryAll = false;
uint32_t s_seen = 0, s_identity = 0, s_nextPassMs = 0, s_nextListed = 0, s_nextTotal = 0;

bool ready(Lists*& lists) {
  if (!s_lists) {
    auto* made = static_cast<Lists*>(heap_caps_calloc(1, sizeof(Lists), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    portENTER_CRITICAL(&s_mux);
    s_lists = made;
    portEXIT_CRITICAL(&s_mux);
  }
  lists = s_lists;
  return lists != nullptr;
}

bool enqueue(UploadQueue& queue, const char* path) {
  if (!strncmp(path, "/photos/", 8))
    return queue.enqueue("image", path, "image/jpeg", false, photo_upload_backlog::capturedAt(path));
  if (!strncmp(path, "/videos/", 8)) return queue.enqueue("video", path, "video/x-msvideo", false);
  return queue.enqueue("audio", path, "audio/wav", false);
}

bool retryNow(UploadQueue& queue, const char* path) {
  const bool queued = enqueue(queue, path) && gallery_receipt::clearFailure(path);
  Serial.printf("[failed-media] user retry %s queued=%u\n", path, queued ? 1u : 0u);
  return queued;
}

// Returns false when the pass should stop here for this tick (queue writes done).
bool examine(UploadQueue& queue, Lists& lists, const char* path) {
  using gallery_receipt::Ownership;
  if (hal::sd::pathState(path) == hal::sd::PathState::Absent) {
    (void)gallery_receipt::forget(path);  // also removes the marker
    return true;
  }
  const auto status = gallery_receipt::inspect(path, true);
  if (!status.failed) {
    (void)gallery_receipt::dropStaleMarker(path);  // keeps markers of other accounts' failures
    return true;
  }
  if (status.suppressed || (status.owner != Ownership::Mine && status.owner != Ownership::Unowned)) return true;
  if (queue.containsFile(path)) return true;
  if (s_passRetryAll && retryNow(queue, path)) return false;
  const Due when = due(status.failure, core::time::isSynced() ? uint32_t(time(nullptr)) : 0,
                       core::device::firmwareVersion());
  if (when != Due::No && queue.size() < UPLOAD_QUEUE_MAX_ITEMS) {
    // Queue first: losing power in between costs one extra try, never the file.
    if (enqueue(queue, path)) {
      const bool noted = gallery_receipt::recordRetry(path, status.failure, when == Due::Timed);
      Serial.printf("[failed-media] automatic retry %s cause=%s noted=%u\n", path,
                    when == Due::Timed ? "time" : "firmware", noted ? 1u : 0u);
      return false;
    }
  }
  ++s_nextTotal;
  if (s_nextListed < kMaxListed) {
    Item& out = lists.items[s_shown ^ 1u][s_nextListed++];
    strlcpy(out.path, path, sizeof(out.path));
    out.reason = status.failure.reason;
    strlcpy(out.message, status.failure.message, sizeof(out.message));
  }
  return true;
}

void finishPass(Lists& lists) {
  const uint32_t before = s_total;  // only this task writes the published fields
  const unsigned next = s_shown ^ 1u;
  const bool same = s_listed == s_nextListed && s_total == s_nextTotal &&
                    !memcmp(lists.items[s_shown], lists.items[next], sizeof(Item) * s_nextListed);
  portENTER_CRITICAL(&s_mux);
  s_shown = next;
  s_listed = s_nextListed;
  s_total = s_nextTotal;
  portEXIT_CRITICAL(&s_mux);
  if (!same) {
    s_revision.fetch_add(1);
    Serial.printf("[failed-media] %lu waiting for a retry (was %lu)\n",
                  (unsigned long)s_nextTotal, (unsigned long)before);
  }
}

void stopPass(uint32_t waitMs) {
  hal::sd::closeDirectory(s_folder);
  s_scanning = s_folder.handle != nullptr;
  s_nextPassMs = millis() + waitMs;
}
}  // namespace

Due due(const receipt_store::Failure& f, uint32_t unixNow, const char* firmware) {
  using receipt_store::Reason;
  if (f.reason == Reason::None || f.reason == Reason::Empty) return Due::No;
  if (firmware && firmware[0] && strcmp(f.firmware, firmware)) return Due::Firmware;
  if (f.reason != Reason::Rejected || !unixNow || f.retries >= 2) return Due::No;
  // An unknown time (clock not set) counts as long ago.
  const uint32_t wait = f.retries ? 7u * kDay : kDay;
  return !f.at || (unixNow > f.at && unixNow - f.at >= wait) ? Due::Timed : Due::No;
}

uint32_t total() {
  portENTER_CRITICAL(&s_mux);
  const uint32_t value = s_total;
  portEXIT_CRITICAL(&s_mux);
  return value;
}
uint32_t listed() {
  portENTER_CRITICAL(&s_mux);
  const uint32_t value = s_listed;
  portEXIT_CRITICAL(&s_mux);
  return value;
}
bool item(uint32_t index, Item& out) {
  portENTER_CRITICAL(&s_mux);
  const bool found = s_lists && index < s_listed;
  if (found) out = s_lists->items[s_shown][index];
  portEXIT_CRITICAL(&s_mux);
  return found;
}
uint32_t revision() { return s_revision.load(); }

bool retry(const char* path) {
  if (!path || !path[0] || strlen(path) >= sizeof(s_request)) return false;
  portENTER_CRITICAL(&s_mux);
  const bool free = !s_request[0] || !strcmp(s_request, path);
  if (free) strlcpy(s_request, path, sizeof(s_request));
  portEXIT_CRITICAL(&s_mux);
  return free;
}
void retryAll() { s_retryAll.store(true); changed(); }
bool retryPending() {
  portENTER_CRITICAL(&s_mux);
  const bool one = s_request[0] != '\0';
  portEXIT_CRITICAL(&s_mux);
  return one || s_retryAll.load();
}
void changed() { s_generation.fetch_add(1); }

void tick(UploadQueue& queue) {
  if (!hal::sd::mounted() || queue.uploadPaused() || queue.workerRunning()) return;
  // Without the account identity no receipt can say whose failure it holds.
  if (!video_upload_accounts::identityKnown()) return;

  char request[outbox::kPathCap];
  portENTER_CRITICAL(&s_mux);
  strlcpy(request, s_request, sizeof(request));
  portEXIT_CRITICAL(&s_mux);
  if (request[0]) {
    (void)retryNow(queue, request);
    portENTER_CRITICAL(&s_mux);
    s_request[0] = '\0';
    portEXIT_CRITICAL(&s_mux);
    changed();
    return;
  }

  Lists* lists = nullptr;
  const uint32_t generation = s_generation.load();
  const uint32_t identity = video_upload_accounts::revision();  // another account, other failures
  if (s_scanning && (s_seen != generation || s_identity != identity)) stopPass(0);  // start over with the new state
  if (!s_scanning) {
    if (s_seen == generation && s_identity == identity && int32_t(millis() - s_nextPassMs) < 0) return;
    if (s_folder.handle || !ready(lists)) return;
    s_seen = generation;
    s_identity = identity;
    s_passRetryAll = s_retryAll.load();
    s_nextListed = s_nextTotal = 0;
    memset(lists->items[s_shown ^ 1u], 0, sizeof(lists->items[0]));
    if (!hal::sd::openDirectory(receipt_store::kFailedFolder, s_folder)) {
      // pathState() knows files only: a folder that exists answers Error.
      const bool nothingFailed = hal::sd::pathState(receipt_store::kFailedFolder) == hal::sd::PathState::Absent;
      if (nothingFailed) {
        s_retryAll.store(false);
        finishPass(*lists);
      }
      s_nextPassMs = millis() + (nothingFailed ? kPassEveryMs : kRetryPassMs);
      return;
    }
    s_scanning = true;
  }
  if (!ready(lists)) return;
  for (unsigned step = 0; step < 4; ++step) {
    bool directory = false;
    const auto next = hal::sd::nextDirectoryEntry(s_folder, lists->name, sizeof(lists->name), directory);
    if (next == hal::sd::DirectoryResult::Error) { stopPass(kRetryPassMs); return; }
    if (next == hal::sd::DirectoryResult::End) {
      if (s_passRetryAll) s_retryAll.store(false);
      finishPass(*lists);
      stopPass(kPassEveryMs);
      return;
    }
    char path[outbox::kPathCap];
    if (directory || !receipt_store::mediaPathFromMarker(lists->name, path, sizeof(path))) continue;
    if (!examine(queue, *lists, path)) return;
  }
}
} }
