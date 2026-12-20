#include "services/gallery_receipt.h"
#include "services/receipt_store.h"
#include "services/video_upload_state.h"
#include "services/video_upload_accounts.h"
#include "core/secrets.h"
#include "core/board_time.h"
#include "core/device_id.h"
#include "hal/hal_sd.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#ifdef ORIGAMI_DEV_SERIAL_INPUT
#include <Arduino.h>
#define RECEIPT_TRACE(...) Serial.printf(__VA_ARGS__)
#else
#define RECEIPT_TRACE(...) ((void)0)
#endif
#if __has_include(<esp_heap_caps.h>)
#include <esp_heap_caps.h>
#define RECEIPT_ALLOC(bytes) heap_caps_malloc((bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define RECEIPT_FREE(ptr)    heap_caps_free(ptr)
#else
#define RECEIPT_ALLOC(bytes) malloc(bytes)
#define RECEIPT_FREE(ptr)    free(ptr)
#endif

namespace services { namespace gallery_receipt {
namespace {
using receipt_store::Read;
using receipt_store::Record;
constexpr int kTagChars = 64;

std::atomic_flag s_busy = ATOMIC_FLAG_INIT;
struct Lock {  // Serializes read-modify-write of receipts across tasks.
  Lock() { while (s_busy.test_and_set()) vTaskDelay(1); }
  ~Lock() { s_busy.clear(); }
};

bool isTag(const char* s, size_t n) {
  if (n != kTagChars) return false;
  for (size_t i = 0; i < n; ++i)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  return true;
}

struct Tags { char id[65] = {}, key[65] = {}; bool linked = false; };
Tags currentTags() {
  Tags t;
  if (!video_upload::binding(core::secrets::backendConfig(), t.key)) return t;
  t.linked = true;
  // Until the profile is re-checked after a sign-in, the verified mapping for this
  // exact key (backend URL + key) still names the owner. Without either, t.id is
  // empty and classify() cannot call anyone else's tag "another account".
  if (!video_upload_accounts::currentOwner(t.id) && !video_upload_accounts::ownerOfBinding(t.key, t.id))
    t.id[0] = '\0';
  return t;
}
const char* preferred(const Tags& t) { return t.id[0] ? t.id : t.key; }

enum class Match : uint8_t { No, Current, Legacy };  // Legacy: rewrite to the owner tag
Match refers(const Tags& t, const char* tag) {
  if (!tag || !tag[0]) return Match::No;
  if (t.id[0] && !strcmp(tag, t.id)) return Match::Current;
  if (!strcmp(tag, t.key)) return t.id[0] ? Match::Legacy : Match::Current;
  if (t.id[0]) {
    char owner[65];
    if (video_upload_accounts::ownerOfBinding(tag, owner) && !strcmp(owner, t.id)) return Match::Legacy;
  }
  return Match::No;
}

struct Buffer {  // Off the task stack; PSRAM on device.
  Record* r = static_cast<Record*>(RECEIPT_ALLOC(sizeof(Record)));
  ~Buffer() { if (r) RECEIPT_FREE(r); }
};

#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
std::atomic<int> s_injectedReadErrors{0};  // bench: the next N receipt lookups fail
#endif

Read loadReceipt(const char* path, Record& r) {
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
  if (s_injectedReadErrors.load() > 0 && s_injectedReadErrors.fetch_sub(1) > 0) {
    RECEIPT_TRACE("[receipt] read error (injected) %s\n", path);
    return Read::Error;
  }
#endif
  return receipt_store::load(path, r);
}

// Damaged counts as unreadable too: its owner is unknown, never "none".
bool unreadable(Read read) { return read == Read::Error || read == Read::Damaged; }

bool storeReceipt(const char* path, const Record& r) {
  return receipt_store::store(path, r);
}

bool isPhoto(const char* path) { return path && !strncmp(path, "/photos/", 8); }
bool heldBack(const char* path, const Record& r, size_t bytes, uint32_t modified) {
  return isPhoto(path) && (r.reviewHeld || (r.cancelHeld && r.cancelHoldBytes == bytes &&
                                            r.cancelHoldModified == modified));
}
uint32_t wallClock() { return core::time::isSynced() ? uint32_t(time(nullptr)) : 0; }

void removeDeclined(Record& r, const Tags& t) {
  size_t kept = 0;
  for (size_t i = 0; i < r.declinedCount; ++i)
    if (refers(t, r.declined[i]) == Match::No) strcpy(r.declined[kept++], r.declined[i]);
  r.declinedCount = kept;
}

}  // namespace

bool tracked(const char* path) {
  return receipt_store::supports(path);
}

Ownership classify(const char* path, bool upgrade) { return inspect(path, upgrade).owner; }

Status inspect(const char* path, bool upgrade) {
  Status result;
  if (!receipt_store::supports(path)) return result;
  const Tags t = currentTags();
  if (!t.linked) return result;
  size_t bytes = 0; uint32_t modified = 0;
  if (!hal::sd::fileInfo(path, bytes, modified) || !bytes) return result;
  Lock lock;
  Buffer b;
  if (!b.r) return result;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return result;
  result.suppressed = heldBack(path, r, bytes, modified);
  if (r.failure.reason != receipt_store::Reason::None && r.failure.bytes == bytes &&
      r.failure.modified == modified && refers(t, r.failure.account) != Match::No) {
    result.failed = true;
    result.failure = r.failure;
  }
  bool rewrite = false, refersHere = false, sentHere = false, declinedHere = false;
  for (size_t i = 0; i < r.sentCount; ++i) {
    const Match m = refers(t, r.sent[i].tag);
    if (m == Match::No) continue;
    refersHere = true;
    if (m == Match::Legacy) { strcpy(r.sent[i].tag, t.id); rewrite = true; }
    if (r.sent[i].bytes == bytes && r.sent[i].modified == modified) sentHere = true;
  }
  const bool unowned = !r.hasOwner || !r.owner[0];
  Match owner = unowned ? Match::No : refers(t, r.owner);
  if (owner != Match::No) refersHere = true;
  if (owner == Match::Legacy) { strcpy(r.owner, t.id); rewrite = true; }
  for (size_t i = 0; i < r.declinedCount; ++i) {
    const Match m = refers(t, r.declined[i]);
    if (m == Match::No) continue;
    refersHere = declinedHere = true;
    if (m == Match::Legacy) { strcpy(r.declined[i], t.id); rewrite = true; }
  }
  if (upgrade && refersHere && rewrite) (void)storeReceipt(path, r);
  // Identity unknown: a tag that is not this key may still be this account's
  // owner tag. Decide after the profile check, never "another account" now.
  result.owner = sentHere            ? Ownership::SentHere
               : unowned             ? Ownership::Unowned
               : owner != Match::No  ? Ownership::Mine
               : declinedHere        ? Ownership::Declined
               : t.id[0]             ? Ownership::Foreign
                                     : Ownership::Unavailable;
  return result;
}

bool recordFailure(const char* path, bool tooLarge, const char* message) {
  const Tags t = currentTags();
  size_t bytes = 0; uint32_t modified = 0;
  if (!receipt_store::supports(path) || !t.linked || !hal::sd::fileInfo(path, bytes, modified)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  receipt_store::Failure& f = r.failure;
  const bool again = f.reason != receipt_store::Reason::None && f.bytes == bytes && f.modified == modified &&
                     refers(t, f.account) != Match::No;
  const uint8_t retries = again ? f.retries : 0;
  f = receipt_store::Failure{};
  f.reason = !bytes ? receipt_store::Reason::Empty
           : tooLarge ? receipt_store::Reason::TooLarge : receipt_store::Reason::Rejected;
  strcpy(f.account, preferred(t));
  f.bytes = uint32_t(bytes); f.modified = modified;
  f.retries = retries;
  f.at = wallClock();
  snprintf(f.firmware, sizeof(f.firmware), "%s", core::device::firmwareVersion());
  snprintf(f.message, sizeof(f.message), "%s", message ? message : "");
  return storeReceipt(path, r);
}

bool recordRetry(const char* path, const receipt_store::Failure& failure, bool timed) {
  if (!receipt_store::supports(path)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  r.failure = failure;
  if (timed && r.failure.retries < 255) ++r.failure.retries;
  r.failure.at = wallClock();
  snprintf(r.failure.firmware, sizeof(r.failure.firmware), "%s", core::device::firmwareVersion());
  return storeReceipt(path, r);
}

bool clearFailure(const char* path) {
  if (!receipt_store::supports(path)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  if (r.failure.reason != receipt_store::Reason::None) {
    r.failure = receipt_store::Failure{};
    if (!storeReceipt(path, r)) return false;
  }
  return receipt_store::removeMarker(path);
}

bool dropStaleMarker(const char* path) {
  if (!receipt_store::supports(path)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r)) || r.failure.reason != receipt_store::Reason::None) return false;
  return receipt_store::removeMarker(path);
}

bool confirmed(const char* path) { return classify(path, false) == Ownership::SentHere; }

bool remember(const char* path, uint32_t bytes, uint32_t modified) {
  const Tags t = currentTags();
  if (!receipt_store::supports(path) || !t.linked || !bytes) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  size_t kept = 0;  // this account's older line(s) are replaced
  for (size_t i = 0; i < r.sentCount; ++i)
    if (refers(t, r.sent[i].tag) == Match::No) r.sent[kept++] = r.sent[i];
  r.sentCount = kept;
  if (r.sentCount == outbox::kMaxReceiptAccounts) {  // ceiling: drop the oldest account
    memmove(r.sent, r.sent + 1, sizeof(outbox::ReceiptSent) * (outbox::kMaxReceiptAccounts - 1));
    --r.sentCount;
  }
  outbox::ReceiptSent& s = r.sent[r.sentCount++];
  strcpy(s.tag, preferred(t)); s.bytes = bytes; s.modified = modified;
  if (!r.hasOwner || !r.owner[0]) { r.hasOwner = true; strcpy(r.owner, preferred(t)); }
  removeDeclined(r, t);
  r.failure = receipt_store::Failure{};
  return storeReceipt(path, r);
}

static bool claimWhen(const char* path, bool onlyUnowned) {
  const Tags t = currentTags();
  if (!receipt_store::supports(path) || !t.linked) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  const Read read = loadReceipt(path, r);
  // A person asking for this file to be sent may replace a damaged receipt.
  if (read == Read::Error || (read == Read::Damaged && onlyUnowned)) return false;
  if (onlyUnowned && r.hasOwner && r.owner[0]) {
    RECEIPT_TRACE("[receipt] auto-claim refused (owned) %s\n", path);
    return false;
  }
  if (onlyUnowned) RECEIPT_TRACE("[receipt] auto-claim %s\n", path);
  r.hasOwner = true;
  strcpy(r.owner, preferred(t));
  removeDeclined(r, t);
  if (!onlyUnowned) r.failure = receipt_store::Failure{};
  return storeReceipt(path, r);
}
bool claim(const char* path) { return claimWhen(path, false); }
bool claimUnowned(const char* path) { return claimWhen(path, true); }

bool decline(const char* path) {
  const Tags t = currentTags();
  if (!receipt_store::supports(path) || !t.linked) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  for (size_t i = 0; i < r.declinedCount; ++i)
    if (refers(t, r.declined[i]) != Match::No) return true;
  if (r.declinedCount == outbox::kMaxReceiptAccounts) return false;
  strcpy(r.declined[r.declinedCount++], preferred(t));
  return storeReceipt(path, r);
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
}}  // namespace services::gallery_receipt
#include <Arduino.h>
namespace services { namespace gallery_receipt {
static bool recordOwnerAtCaptureImpl(const char* path);
static uint32_t s_phase[3];  // when tags, lock and load finished
#define CAPTURE_PHASE(i) (s_phase[i] = micros())
struct CaptureTiming {
  const char* path; uint32_t start = micros(); bool ok = false;
  explicit CaptureTiming(const char* p) : path(p) { for (auto& x : s_phase) x = start; }
  ~CaptureTiming() {
    const uint32_t end = micros();
    for (int i = 1; i < 3; ++i) if (s_phase[i] - start < s_phase[i - 1] - start) s_phase[i] = s_phase[i - 1];
    Serial.printf("[receipt] owner-at-capture path=%s ok=%u us=%lu tags=%lu lock=%lu load=%lu store=%lu\n",
                  path ? path : "-", ok ? 1u : 0u, (unsigned long)(end - start),
                  (unsigned long)(s_phase[0] - start), (unsigned long)(s_phase[1] - s_phase[0]),
                  (unsigned long)(s_phase[2] - s_phase[1]), (unsigned long)(end - s_phase[2]));
  }
};
#else
#define CAPTURE_PHASE(i) ((void)0)
#endif

bool recordOwnerAtCapture(const char* path) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  CaptureTiming timing(path);
  const bool ok = recordOwnerAtCaptureImpl(path);
  timing.ok = ok;
  return ok;
}
static bool recordOwnerAtCaptureImpl(const char* path) {
#endif
  if (!receipt_store::supports(path)) return false;
  const Tags t = currentTags();
  CAPTURE_PHASE(0);
  Lock lock;
  CAPTURE_PHASE(1);
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  CAPTURE_PHASE(2);
  if (r.hasOwner) return true;
  r.hasOwner = true;
  strcpy(r.owner, t.linked ? preferred(t) : "");
  return storeReceipt(path, r);
}

bool forget(const char* path) {
  if (!receipt_store::supports(path)) return true;
  Lock lock;
  return receipt_store::erase(path);
}

bool moveOlderReceipts(uint32_t nowMs) {
  // Each move is several card writes; looking past other files is one read.
  unsigned moved = 0;
  for (unsigned step = 0; step < 16 && moved < 2; ++step) {
    if (receipt_store::moveFinished()) return false;
    Lock lock;
    switch (receipt_store::moveStep(nowMs)) {
      case receipt_store::Move::Moved: ++moved; break;
      case receipt_store::Move::Skipped: break;
      case receipt_store::Move::Idle: return false;
    }
  }
  return true;
}

Ownership adoptLegacyRequest(const char* path, const char* requestBinding) {
  const Ownership current = classify(path, true);
  if (current != Ownership::Unowned || !requestBinding || !isTag(requestBinding, strnlen(requestBinding, 65)))
    return current;
  const Tags t = currentTags();
  if (!t.linked) return current;
  using Choice = video_upload_accounts::LegacyChoice;
  const Choice choice = video_upload_accounts::legacyChoice();
  if (refers(t, requestBinding) != Match::No || choice == Choice::Send)
    return claimUnowned(path) ? Ownership::Mine : current;
  char owner[65];
  if (!video_upload_accounts::ownerOfBinding(requestBinding, owner)) strcpy(owner, requestBinding);
  if (!receipt_store::supports(path)) return current;
  Lock lock;
  Buffer b;
  if (!b.r) return current;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return current;
  if (r.hasOwner && r.owner[0]) return current;  // claimed meanwhile; next check sees it
  r.hasOwner = true;
  strcpy(r.owner, owner);
  if (choice == Choice::Keep && r.declinedCount < outbox::kMaxReceiptAccounts)
    strcpy(r.declined[r.declinedCount++], preferred(t));
  if (!storeReceipt(path, r)) return current;
  return choice == Choice::Keep ? Ownership::Declined : Ownership::Foreign;
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
#if !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
void injectReadErrorsForDevelopment(int count) { s_injectedReadErrors.store(count); }
bool markForeignForDevelopment(const char* path) {
  if (!receipt_store::supports(path)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  (void)loadReceipt(path, r);
  r.hasOwner = true;
  r.sentCount = 0;
  r.declinedCount = 0;
  memset(r.owner, 'e', kTagChars);  // synthetic "other account"
  r.owner[kTagChars] = '\0';
  return storeReceipt(path, r);
}
#endif
size_t readReceiptForDevelopment(const char* path, char* out, size_t cap) {
  if (!receipt_store::supports(path) || !out || !cap) return 0;
  out[0] = '\0';
  Lock lock;
  Buffer b;
  if (!b.r) return 0;
  Record& r = *b.r;
  if (loadReceipt(path, r) != Read::Ok) return 0;
  size_t n = snprintf(out, cap, "v2\nowner %s\n", r.owner[0] ? r.owner : "-");
  for (size_t i = 0; i < r.sentCount && n < cap; ++i)
    n += snprintf(out + n, cap - n, "sent %s %lu %lu\n", r.sent[i].tag,
                  (unsigned long)r.sent[i].bytes, (unsigned long)r.sent[i].modified);
  for (size_t i = 0; i < r.declinedCount && n < cap; ++i)
    n += snprintf(out + n, cap - n, "declined %s\n", r.declined[i]);
  return n < cap ? n : cap - 1;
}
#endif

bool suppressed(const char* path) {
  if (!isPhoto(path)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (loadReceipt(path, r) != Read::Ok) return false;
  if (r.reviewHeld) return true;
  if (!r.cancelHeld) return false;
  size_t bytes = 0; uint32_t modified = 0;
  return hal::sd::fileInfo(path, bytes, modified) && bytes && heldBack(path, r, bytes, modified);
}

bool holdForReview(const char* path) {
  if (!path || strncmp(path, "/photos/", 8)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  r.reviewHeld = true;
  return storeReceipt(path, r);
}

bool suppress(const char* path) {
  if (!path || strncmp(path, "/photos/", 8)) return true;
  char account[65] = {};
  size_t bytes = 0; uint32_t modified = 0;
  if (!video_upload::binding(core::secrets::backendConfig(), account) ||
      !hal::sd::fileInfo(path, bytes, modified) || !bytes) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (unreadable(loadReceipt(path, r))) return false;
  r.cancelHeld = true;
  r.cancelHoldBytes = static_cast<uint32_t>(bytes);
  r.cancelHoldModified = modified;
  strcpy(r.cancelHoldAccount, account);
  return storeReceipt(path, r);
}

bool clearSuppression(const char* path) {
  if (!path || strncmp(path, "/photos/", 8)) return true;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  const auto readRes = loadReceipt(path, r);
  if (unreadable(readRes)) return false;
  if (readRes == Read::Absent || (!r.reviewHeld && !r.cancelHeld)) return true;
  r.reviewHeld = false;
  r.cancelHeld = false;
  r.cancelHoldBytes = 0;
  r.cancelHoldModified = 0;
  r.cancelHoldAccount[0] = '\0';
  return storeReceipt(path, r);
}

} }
