#include "services/media_delete.h"

#include <Arduino.h>

#include "services/uploads.h"
#include "services/gallery_receipt.h"
#include "hal/hal_sd.h"

namespace services {
namespace media_delete {

// A leftover receipt only wastes a little space; the deletion itself succeeded.
static void forgetReceipt(const char* path) {
  if (!services::gallery_receipt::forget(path))
    Serial.printf("[media-delete] Receipt left behind: %s\n", path);
}

bool deleteFile(const char* path, Result* result) {
  if (result) result->requested++;
  if (!path || !path[0]) {
    if (result) result->failed++;
    return false;
  }

  if (!services::uploads::ensureInit()) {
    if (result) result->failed++;
    return false;
  }
  UploadQueue::FileMutation mutation(services::uploads::queue(),path,true);
  const bool queueRemoved = mutation.removed()!=0;
  if (result) result->queueRemoved+=mutation.removed();
  if (!mutation.ready()) {
    if (result) result->failed++;
    return false;
  }

  if (!hal::sd::exists(path)) {
    if (result) result->missing++;
    forgetReceipt(path);
    Serial.printf("[media-delete] Missing, queue-cleaned=%d: %s\n",
                  queueRemoved ? 1 : 0, path);
    return true;
  }

  if (!hal::sd::removeFile(path)) {
    if (result) result->failed++;
    Serial.printf("[media-delete] Delete failed: %s\n", path);
    return false;
  }

  if (result) result->removed++;
  forgetReceipt(path);
  Serial.printf("[media-delete] Deleted %s queue-cleaned=%d\n",
                path, queueRemoved ? 1 : 0);
  return true;
}

}  // namespace media_delete
}  // namespace services
