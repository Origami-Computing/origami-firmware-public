#include "services/gallery_receipt.h"
#include "services/video_upload_state.h"
#include "services/video_upload_accounts.h"
#include "core/secrets.h"
#include "hal/hal_sd.h"
#include <atomic>
#include <initializer_list>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
#else
#define RECEIPT_ALLOC(bytes) malloc(bytes)
#endif

namespace services { namespace gallery_receipt {
namespace {
constexpr int kTagChars = 64;
// Safety ceiling only: a receipt grows by one line per distinct account.
constexpr int kMaxSent = 64, kMaxDeclined = 64;
constexpr size_t kFileCap = 128 + (kMaxSent + kMaxDeclined) * 96;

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

// /photos/X -> /upload_queue/p-X.receipt (same names as v1), /videos/X -> v-,
// /recordings/X -> r-.
bool receiptPath(const char* path, char (&out)[128]) {
  if (!path) return false;
  size_t prefix;
  if (!strncmp(path, "/photos/", 8) || !strncmp(path, "/videos/", 8)) prefix = 8;
  else if (!strncmp(path, "/recordings/", 12)) prefix = 12;
  else return false;
  if (!path[prefix]) return false;
  const int n = snprintf(out, sizeof(out), "/upload_queue/%c-%s.receipt", path[1], path + prefix);
  return n > 0 && size_t(n) < sizeof(out) - 4;  // room for ".tmp"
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
  if (!tag[0]) return Match::No;
  if (t.id[0] && !strcmp(tag, t.id)) return Match::Current;
  if (!strcmp(tag, t.key)) return t.id[0] ? Match::Legacy : Match::Current;
  if (t.id[0]) {
    char owner[65];
    if (video_upload_accounts::ownerOfBinding(tag, owner) && !strcmp(owner, t.id)) return Match::Legacy;
  }
  return Match::No;
}

struct Sent { char tag[65]; uint32_t bytes, modified; };
struct Record {
  bool exists = false, v1 = false, hasOwner = false;
  char owner[65] = {};  // empty with hasOwner = "owner -"
  int sentCount = 0, declinedCount = 0;
  Sent sent[kMaxSent];
  char declined[kMaxDeclined][65];
  char text[kFileCap];
};

struct Buffer {  // Off the task stack; PSRAM on device.
  Record* r = static_cast<Record*>(RECEIPT_ALLOC(sizeof(Record)));
  ~Buffer() { free(r); }
};

void parse(Record& r, size_t n) {
  // Only newline-terminated lines count: a torn last line is ignored.
  char* line = r.text;
  bool first = true;
  for (size_t i = 0; i < n; ++i) {
    if (r.text[i] != '\n') continue;
    r.text[i] = '\0';
    char a[16] = {}, tag[80] = {};
    unsigned long bytes = 0, modified = 0;
    if (first) {
      first = false;
      if (sscanf(line, "v1 %79s %lu %lu", tag, &bytes, &modified) == 3 && isTag(tag, strlen(tag))) {
        r.v1 = r.hasOwner = true;
        strcpy(r.owner, tag);
        strcpy(r.sent[0].tag, tag);
        r.sent[0].bytes = bytes; r.sent[0].modified = modified;
        r.sentCount = 1;
        return;
      }
      if (strcmp(line, "v2")) return;  // unknown format: treat as no receipt
    } else if (sscanf(line, "%15s %79s %lu %lu", a, tag, &bytes, &modified) >= 2) {
      const size_t length = strlen(tag);
      if (!strcmp(a, "owner") && !r.hasOwner && (isTag(tag, length) || !strcmp(tag, "-"))) {
        r.hasOwner = true;
        strcpy(r.owner, strcmp(tag, "-") ? tag : "");
      } else if (!strcmp(a, "sent") && isTag(tag, length) && r.sentCount < kMaxSent &&
                 sscanf(line, "%*s %*s %lu %lu", &bytes, &modified) == 2) {
        Sent& s = r.sent[r.sentCount++];
        strcpy(s.tag, tag); s.bytes = bytes; s.modified = modified;
      } else if (!strcmp(a, "declined") && isTag(tag, length) && r.declinedCount < kMaxDeclined) {
        strcpy(r.declined[r.declinedCount++], tag);
      }
    }
    line = r.text + i + 1;
  }
}

// Missing receipt is normal. Avoid the SDK's error log for an absent optional
// file. A power cut inside replaceFile can leave only "<receipt>.tmp".
// A receipt that cannot be read is Error, never "no receipt": an unread owner must
// not look unowned (device 2026-12-02: another account claimed and uploaded a
// delivered photo after a failed read right after signing in).
enum class Load : uint8_t { Absent, Ok, Error };
#ifdef ORIGAMI_DEV_SERIAL_INPUT
std::atomic<int> s_injectedReadErrors{0};  // bench: the next N receipt lookups fail
#endif
Load load(const char* receipt, Record& r) {
  // Reset in place: a Record temporary would not fit on a task stack.
  r.exists = r.v1 = r.hasOwner = false;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if (s_injectedReadErrors.load() > 0 && s_injectedReadErrors.fetch_sub(1) > 0) {
    RECEIPT_TRACE("[receipt] read error (injected) %s\n", receipt);
    return Load::Error;
  }
#endif
  r.owner[0] = '\0';
  r.sentCount = r.declinedCount = 0;
  char tmp[132];
  snprintf(tmp, sizeof(tmp), "%s.tmp", receipt);
  size_t size = 0;
  const char* source = nullptr;
  for (const char* candidate : {static_cast<const char*>(receipt), static_cast<const char*>(tmp)}) {
    const auto state = hal::sd::pathState(candidate, &size);
    if (state == hal::sd::PathState::Error) { RECEIPT_TRACE("[receipt] read error (lookup) %s\n", candidate); return Load::Error; }
    if (state == hal::sd::PathState::Present) { source = candidate; break; }
  }
  if (!source || !size) return Load::Absent;  // an empty file holds nothing
  const size_t n = hal::sd::readFile(source, r.text, sizeof(r.text));
  if (n < (size < sizeof(r.text) ? size : sizeof(r.text) - 1)) {
    RECEIPT_TRACE("[receipt] read error (short %u of %u) %s\n", (unsigned)n, (unsigned)size, source);
    return Load::Error;
  }
  r.exists = true;
  parse(r, n);
  return Load::Ok;
}

bool store(const char* receipt, const Record& r) {
  // Serialized into the record's own text buffer (already parsed).
  char* out = const_cast<char*>(r.text);
  size_t n = snprintf(out, kFileCap, "v2\nowner %s\n", r.owner[0] ? r.owner : "-");
  for (int i = 0; i < r.sentCount && n < kFileCap; ++i)
    n += snprintf(out + n, kFileCap - n, "sent %s %lu %lu\n", r.sent[i].tag,
                  (unsigned long)r.sent[i].bytes, (unsigned long)r.sent[i].modified);
  for (int i = 0; i < r.declinedCount && n < kFileCap; ++i)
    n += snprintf(out + n, kFileCap - n, "declined %s\n", r.declined[i]);
  if (n >= kFileCap) return false;
  char tmp[132];
  snprintf(tmp, sizeof(tmp), "%s.tmp", receipt);
  return hal::sd::ensureDir("/upload_queue") &&
         hal::sd::writeFile(tmp, reinterpret_cast<const uint8_t*>(out), n) &&
         hal::sd::replaceFile(tmp, receipt);
}

void removeDeclined(Record& r, const Tags& t) {
  int kept = 0;
  for (int i = 0; i < r.declinedCount; ++i)
    if (refers(t, r.declined[i]) == Match::No) strcpy(r.declined[kept++], r.declined[i]);
  r.declinedCount = kept;
}

// Legacy hold marker: v1 line for the key fingerprint (unchanged format).
bool describeHold(const char* path, char (&marker)[128], char (&contents)[112]) {
  char account[65]; size_t bytes = 0; uint32_t modified = 0;
  if (!path || strncmp(path, "/photos/", 8) || !video_upload::binding(core::secrets::backendConfig(), account) ||
      !hal::sd::fileInfo(path, bytes, modified) || !bytes) return false;
  const int n = snprintf(marker, sizeof(marker), "/upload_queue/p-%s.receipt.hold", path + 8);
  if (n < 0 || size_t(n) >= sizeof(marker)) return false;
  snprintf(contents, sizeof(contents), "v1 %s %lu %lu\n", account, (unsigned long)bytes, (unsigned long)modified);
  return true;
}
}  // namespace

bool tracked(const char* path) {
  char receipt[128];
  return receiptPath(path, receipt);
}

Ownership classify(const char* path, bool upgrade) {
  char receipt[128];
  if (!receiptPath(path, receipt)) return Ownership::Unavailable;
  const Tags t = currentTags();
  if (!t.linked) return Ownership::Unavailable;
  size_t bytes = 0; uint32_t modified = 0;
  if (!hal::sd::fileInfo(path, bytes, modified) || !bytes) return Ownership::Unavailable;
  Lock lock;
  Buffer b;
  if (!b.r) return Ownership::Unavailable;
  Record& r = *b.r;
  if (load(receipt, r) == Load::Error) return Ownership::Unavailable;
  bool rewrite = false, refersHere = false, sentHere = false, declinedHere = false;
  for (int i = 0; i < r.sentCount; ++i) {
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
  for (int i = 0; i < r.declinedCount; ++i) {
    const Match m = refers(t, r.declined[i]);
    if (m == Match::No) continue;
    refersHere = declinedHere = true;
    if (m == Match::Legacy) { strcpy(r.declined[i], t.id); rewrite = true; }
  }
  // v1 files become v2 the first time they are read for the account they name.
  if (upgrade && refersHere && (rewrite || r.v1)) store(receipt, r);
  if (sentHere) return Ownership::SentHere;
  if (unowned) return Ownership::Unowned;
  if (owner != Match::No) return Ownership::Mine;
  if (declinedHere) return Ownership::Declined;
  // Identity unknown: a tag that is not this key may still be this account's
  // owner tag. Decide after the profile check, never "another account" now.
  return t.id[0] ? Ownership::Foreign : Ownership::Unavailable;
}

bool confirmed(const char* path) { return classify(path, false) == Ownership::SentHere; }

bool remember(const char* path, uint32_t bytes, uint32_t modified) {
  char receipt[128];
  const Tags t = currentTags();
  if (!receiptPath(path, receipt) || !t.linked || !bytes) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (load(receipt, r) == Load::Error) return false;
  int kept = 0;  // this account's older line(s) are replaced
  for (int i = 0; i < r.sentCount; ++i)
    if (refers(t, r.sent[i].tag) == Match::No) r.sent[kept++] = r.sent[i];
  r.sentCount = kept;
  if (r.sentCount == kMaxSent) {  // ceiling: drop the oldest account
    memmove(r.sent, r.sent + 1, sizeof(Sent) * (kMaxSent - 1));
    --r.sentCount;
  }
  Sent& s = r.sent[r.sentCount++];
  strcpy(s.tag, preferred(t)); s.bytes = bytes; s.modified = modified;
  if (!r.hasOwner || !r.owner[0]) { r.hasOwner = true; strcpy(r.owner, preferred(t)); }
  removeDeclined(r, t);
  return store(receipt, r);
}

static bool claimWhen(const char* path, bool onlyUnowned) {
  char receipt[128];
  const Tags t = currentTags();
  if (!receiptPath(path, receipt) || !t.linked) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (load(receipt, r) == Load::Error) return false;
  if (onlyUnowned && r.hasOwner && r.owner[0]) { RECEIPT_TRACE("[receipt] auto-claim refused (owned) %s\n", path); return false; }
  if (onlyUnowned) RECEIPT_TRACE("[receipt] auto-claim %s\n", path);
  r.hasOwner = true;
  strcpy(r.owner, preferred(t));
  removeDeclined(r, t);
  return store(receipt, r);
}
bool claim(const char* path) { return claimWhen(path, false); }
bool claimUnowned(const char* path) { return claimWhen(path, true); }

bool decline(const char* path) {
  char receipt[128];
  const Tags t = currentTags();
  if (!receiptPath(path, receipt) || !t.linked) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (load(receipt, r) == Load::Error) return false;
  for (int i = 0; i < r.declinedCount; ++i)
    if (refers(t, r.declined[i]) != Match::No) return true;
  if (r.declinedCount == kMaxDeclined) return false;
  strcpy(r.declined[r.declinedCount++], preferred(t));
  return store(receipt, r);
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
}}  // namespace services::gallery_receipt
#include <Arduino.h>
namespace services { namespace gallery_receipt {
static bool recordOwnerAtCaptureImpl(const char* path);
static uint32_t s_phase[3];  // when tags, lock and load finished
#define CAPTURE_PHASE(i) (s_phase[i] = micros())
// Bench only: the spec asks for the save-time cost on device (estimate 5-20 ms).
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
  char receipt[128];
  if (!receiptPath(path, receipt)) return false;
  const Tags t = currentTags();
  CAPTURE_PHASE(0);
  Lock lock;
  CAPTURE_PHASE(1);
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  if (load(receipt, r) == Load::Error) return false;
  CAPTURE_PHASE(2);
  if (r.exists) return true;
  r.hasOwner = true;
  strcpy(r.owner, t.linked ? preferred(t) : "");
  return store(receipt, r);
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
  char receipt[128];
  if (!receiptPath(path, receipt)) return current;
  Lock lock;
  Buffer b;
  if (!b.r) return current;
  Record& r = *b.r;
  if (load(receipt, r) == Load::Error) return current;
  if (r.hasOwner && r.owner[0]) return current;  // claimed meanwhile; next check sees it
  r.hasOwner = true;
  strcpy(r.owner, owner);
  if (choice == Choice::Keep && r.declinedCount < kMaxDeclined) strcpy(r.declined[r.declinedCount++], preferred(t));
  if (!store(receipt, r)) return current;
  return choice == Choice::Keep ? Ownership::Declined : Ownership::Foreign;
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void injectReadErrorsForDevelopment(int count) { s_injectedReadErrors.store(count); }
bool markForeignForDevelopment(const char* path) {
  char receipt[128];
  if (!receiptPath(path, receipt)) return false;
  Lock lock;
  Buffer b;
  if (!b.r) return false;
  Record& r = *b.r;
  r.exists = r.v1 = false;
  r.hasOwner = true;
  r.sentCount = r.declinedCount = 0;
  memset(r.owner, 'e', kTagChars);  // synthetic "other account"
  r.owner[kTagChars] = '\0';
  return store(receipt, r);
}
size_t readReceiptForDevelopment(const char* path, char* out, size_t cap) {
  char receipt[128], tmp[132];
  if (!receiptPath(path, receipt) || !cap) return 0;
  snprintf(tmp, sizeof(tmp), "%s.tmp", receipt);
  const char* source = hal::sd::exists(receipt) ? receipt : hal::sd::exists(tmp) ? tmp : nullptr;
  out[0] = '\0';
  return source ? hal::sd::readFile(source, out, cap) : 0;
}
#endif

bool suppressed(const char* path) {
  if (path && !strncmp(path, "/photos/", 8)) {
    char marker[128];
    const int n = snprintf(marker, sizeof(marker), "/upload_queue/p-%s.review", path + 8);
    if (n > 0 && size_t(n) < sizeof(marker) && hal::sd::exists(marker)) return true;
  }
  // A cancelled upload stays cancelled whichever account is signed in: the marker's key
  // only records who cancelled it. Matching it to the current key let the next account
  // claim and upload every photo the previous one cancelled (found 2026-12-03, smoke
  // v0.1.235). The hold still ends when the file changes (size/modified) or on manual send.
  if (!path || strncmp(path, "/photos/", 8)) return false;
  char marker[128], actual[113], account[65];
  const int m = snprintf(marker, sizeof(marker), "/upload_queue/p-%s.receipt.hold", path + 8);
  if (m < 0 || size_t(m) >= sizeof(marker) || !hal::sd::exists(marker)) return false;
  const size_t n = hal::sd::readFile(marker, actual, sizeof(actual) - 1);
  actual[n < sizeof(actual) ? n : sizeof(actual) - 1] = 0;
  unsigned long heldBytes = 0, heldModified = 0; size_t bytes = 0; uint32_t modified = 0;
  return sscanf(actual, "v1 %64s %lu %lu", account, &heldBytes, &heldModified) == 3 &&
         hal::sd::fileInfo(path, bytes, modified) && bytes &&
         heldBytes == bytes && heldModified == modified;
}

bool holdForReview(const char* path) {
  if (!path || strncmp(path, "/photos/", 8)) return false;
  char marker[128];
  const int n = snprintf(marker, sizeof(marker), "/upload_queue/p-%s.review", path + 8);
  const uint8_t held = 1;
  return n > 0 && size_t(n) < sizeof(marker) && hal::sd::writeFile(marker, &held, 1) && hal::sd::exists(marker);
}

bool suppress(const char* path) {
  if (!path || strncmp(path, "/photos/", 8)) return true;
  char marker[128], contents[112];
  if (!describeHold(path, marker, contents)) return false;
  return hal::sd::writeFile(marker, reinterpret_cast<const uint8_t*>(contents), strlen(contents)) && suppressed(path);
}

bool clearSuppression(const char* path) {
  if (!path || strncmp(path, "/photos/", 8)) return true;
  char marker[128];
  const int review = snprintf(marker, sizeof(marker), "/upload_queue/p-%s.review", path + 8);
  if (review < 0 || size_t(review) >= sizeof(marker) || (hal::sd::exists(marker) && !hal::sd::removeFile(marker))) return false;
  const int n = snprintf(marker, sizeof(marker), "/upload_queue/p-%s.receipt.hold", path + 8);
  return n > 0 && size_t(n) < sizeof(marker) && (!hal::sd::exists(marker) || hal::sd::removeFile(marker));
}
} }
