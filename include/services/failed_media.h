#pragma once
#include "services/receipt_store.h"
#include <stdint.h>
class UploadQueue;
namespace services { namespace failed_media {
// Photos, videos and recordings the current account could not upload. Their queue
// place is free and the reason is kept in the receipt; this module is the only
// thing that puts them back in the queue without the user sending them again:
//   - refused, or out of attempts: 1 day later, 7 days after that, then no more
//   - after a firmware update: once per version, whatever the two above used
//   - too large: firmware updates only; empty: never
// It reads the marker folder (receipt_store) a few entries at a time, so thousands
// of delivered receipts cost nothing here.

struct Item {
  char path[outbox::kPathCap] = {};
  receipt_store::Reason reason = receipt_store::Reason::None;
  char message[outbox::kErrorCap] = {};
};
constexpr uint32_t kMaxListed = 32;  // total() may be higher; retryAll() covers all

// Any task: from the last complete pass.
uint32_t total();
uint32_t listed();
bool item(uint32_t index, Item& out);
uint32_t revision();  // changes with the list
// Any task: queue it (or all of them) again on the next service tick, with every
// retry available again. False if another single request is still waiting.
bool retry(const char* path);
void retryAll();
bool retryPending();
// Any task: something failed or was sent; look again soon.
void changed();
// Service task, under the same admission as media discovery. Bounded.
void tick(UploadQueue& queue);

// Pure schedule, exposed for tests. timed=false: the per-version retry.
enum class Due : uint8_t { No, Timed, Firmware };
Due due(const receipt_store::Failure& failure, uint32_t unixNow, const char* firmware);
} }
