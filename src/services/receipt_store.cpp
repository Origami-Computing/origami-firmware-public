#include "services/receipt_store.h"
#include "hal/hal_sd.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#ifdef ORIGAMI_DEV_SERIAL_INPUT
#include <Arduino.h>
#define STORE_TRACE(...) Serial.printf(__VA_ARGS__)
#else
#define STORE_TRACE(...) ((void)0)
#endif
#if __has_include(<esp_heap_caps.h>)
#include <esp_heap_caps.h>
#define STORE_ALLOC(bytes) heap_caps_malloc((bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STORE_FREE(ptr)    heap_caps_free(ptr)
#else
#define STORE_ALLOC(bytes) malloc(bytes)
#define STORE_FREE(ptr)    free(ptr)
#endif

namespace services { namespace receipt_store {
namespace {
constexpr char kRoot[] = "/kami/receipts";
constexpr char kOldRoot[] = "/upload_queue";
constexpr unsigned kFolders = 64;
constexpr size_t kPath = 160;
// One line per account (64 sent + 64 declined), plus the single-value lines.
constexpr size_t kTextCap = 1024 + outbox::kMaxReceiptAccounts * 2 * 96;
constexpr uint32_t kMoveRetryMs = 60000;

struct Scratch {
  Record* r = static_cast<Record*>(STORE_ALLOC(sizeof(Record)));
  ~Scratch() { if (r) STORE_FREE(r); }
};

bool isTag(const char* s) {
  if (strnlen(s, outbox::kOwnerHashCap) != outbox::kOwnerHashCap - 1) return false;
  for (; *s; ++s) if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) return false;
  return true;
}

// "/photos/IMG_1.jpg" -> 'p', "IMG_1.jpg".
bool split(const char* path, char& kind, const char*& name) {
  if (!path) return false;
  if (!strncmp(path, "/photos/", 8) || !strncmp(path, "/videos/", 8)) name = path + 8;
  else if (!strncmp(path, "/recordings/", 12)) name = path + 12;
  else return false;
  kind = path[1];
  return name[0] && !strchr(name, '/') && strnlen(path, outbox::kPathCap) < outbox::kPathCap;
}
const char* folderFor(char kind) {
  return kind == 'p' ? "/photos/" : kind == 'v' ? "/videos/" : kind == 'r' ? "/recordings/" : nullptr;
}
unsigned folderIndex(const char* name) {  // FNV-1a; fixed forever by files on cards
  uint32_t hash = 2166136261u;
  for (; *name; ++name) {
    const char c = *name >= 'A' && *name <= 'Z' ? char(*name + 32) : *name;
    hash = (hash ^ uint8_t(c)) * 16777619u;
  }
  return hash % kFolders;
}

struct Paths { char receipt[kPath], tmp[kPath + 4], folder[32]; };
// Paths and file text for one operation: PSRAM on device, never a 6 KiB service stack.
struct Work {
  struct Data { Paths paths; char text[kTextCap]; }* p = static_cast<Data*>(STORE_ALLOC(sizeof(Data)));
  ~Work() { if (p) STORE_FREE(p); }
  explicit operator bool() const { return p != nullptr; }
};
bool pathsFor(const char* mediaPath, Paths& out) {
  char kind; const char* name;
  if (!split(mediaPath, kind, name)) return false;
  snprintf(out.folder, sizeof(out.folder), "%s/%02u", kRoot, folderIndex(name));
  snprintf(out.receipt, sizeof(out.receipt), "%s/%c-%s.receipt", out.folder, kind, name);
  snprintf(out.tmp, sizeof(out.tmp), "%s.tmp", out.receipt);
  return true;
}
void markerFor(const char* mediaPath, char (&out)[kPath]) {
  char kind; const char* name;
  out[0] = '\0';
  if (split(mediaPath, kind, name)) snprintf(out, sizeof(out), "%s/%c-%s", kFailedFolder, kind, name);
}
enum OldFile : uint8_t { OldReceipt, OldTemporary, OldHold, OldReview, kOldFiles };
constexpr const char* kOldSuffix[kOldFiles] = {".receipt", ".receipt.tmp", ".receipt.hold", ".review"};
void oldPath(const char* mediaPath, unsigned file, char (&out)[kPath]) {
  char kind; const char* name;
  out[0] = '\0';
  if (split(mediaPath, kind, name))
    snprintf(out, sizeof(out), "%s/%c-%s%s", kOldRoot, kind, name, kOldSuffix[file]);
}

void clear(Record& r) {  // in place: a Record temporary would not fit on a task stack
  r.exists = r.hasOwner = r.reviewHeld = r.cancelHeld = false;
  r.owner[0] = r.cancelHoldAccount[0] = '\0';
  r.sentCount = r.declinedCount = 0;
  r.cancelHoldBytes = r.cancelHoldModified = 0;
  r.failure = Failure{};
}

const char* reasonName(Reason reason) {
  switch (reason) {
    case Reason::Rejected: return "rejected";
    case Reason::TooLarge: return "too-large";
    case Reason::Empty:    return "empty";
    case Reason::None:     break;
  }
  return "none";
}
Reason reasonFrom(const char* name) {
  for (const Reason r : {Reason::Rejected, Reason::TooLarge, Reason::Empty})
    if (!strcmp(name, reasonName(r))) return r;
  return Reason::None;
}

enum class Parsed : uint8_t { Unknown, CutOff, Complete };
// Only newline-terminated lines count. CutOff: valid so far but no "end"; normal
// for files from older firmware, which never wrote one.
Parsed parse(char* text, size_t n, Record& r) {
  bool first = true;
  char* line = text;
  for (size_t i = 0; i < n; ++i) {
    if (text[i] != '\n') continue;
    text[i] = '\0';
    char word[16] = {}, tag[80] = {};
    unsigned long bytes = 0, modified = 0;
    if (first) {
      first = false;
      if (sscanf(line, "v1 %79s %lu %lu", tag, &bytes, &modified) == 3 && isTag(tag)) {
        r.exists = r.hasOwner = true;
        strcpy(r.owner, tag);
        strcpy(r.sent[0].tag, tag);
        r.sent[0].bytes = bytes; r.sent[0].modified = modified;
        r.sentCount = 1;
        return Parsed::Complete;
      }
      if (strcmp(line, "v2")) return Parsed::Unknown;
      r.exists = true;
    } else if (!strcmp(line, "end")) {
      return Parsed::Complete;
    } else if (!strcmp(line, "review")) {
      r.reviewHeld = true;
    } else if (sscanf(line, "%15s %79s %lu %lu", word, tag, &bytes, &modified) >= 2) {
      const bool account = isTag(tag), none = !strcmp(tag, "-");
      if (!strcmp(word, "owner") && !r.hasOwner && (account || none)) {
        r.hasOwner = true;
        strcpy(r.owner, none ? "" : tag);
      } else if (!strcmp(word, "sent") && account && r.sentCount < outbox::kMaxReceiptAccounts &&
                 sscanf(line, "%*s %*s %lu %lu", &bytes, &modified) == 2) {
        auto& s = r.sent[r.sentCount++];
        strcpy(s.tag, tag); s.bytes = bytes; s.modified = modified;
      } else if (!strcmp(word, "declined") && account && r.declinedCount < outbox::kMaxReceiptAccounts) {
        strcpy(r.declined[r.declinedCount++], tag);
      } else if (!strcmp(word, "hold") && (account || none) &&
                 sscanf(line, "%*s %*s %lu %lu", &bytes, &modified) == 2) {
        r.cancelHeld = true;
        strcpy(r.cancelHoldAccount, none ? "" : tag);
        r.cancelHoldBytes = bytes; r.cancelHoldModified = modified;
      } else if (!strcmp(word, "failed") && account) {
        char reason[16] = {};
        unsigned retries = 0; unsigned long at = 0; int message = 0;
        Failure& f = r.failure;
        if (sscanf(line, "%*s %*s %15s %lu %lu %u %lu %23s %n", reason, &bytes, &modified,
                   &retries, &at, f.firmware, &message) >= 6 && reasonFrom(reason) != Reason::None) {
          f.reason = reasonFrom(reason);
          strcpy(f.account, tag);
          f.bytes = bytes; f.modified = modified; f.at = at;
          f.retries = uint8_t(retries > 255 ? 255 : retries);
          snprintf(f.message, sizeof(f.message), "%s", message ? line + message : "");
        } else {
          f = Failure{};
        }
      }
    }
    line = text + i + 1;
  }
  return first ? Parsed::Unknown : Parsed::CutOff;
}

__attribute__((format(printf, 3, 4))) void add(char* out, size_t& n, const char* pattern, ...) {
  if (n >= kTextCap) return;
  va_list values;
  va_start(values, pattern);
  n += size_t(vsnprintf(out + n, kTextCap - n, pattern, values));
  va_end(values);
}
size_t format(const Record& r, char* out) {
  size_t n = 0;
  add(out, n, "v2\n");
  // No owner line and "owner -" differ: only the first still accepts an owner at capture.
  if (r.hasOwner) add(out, n, "owner %s\n", r.owner[0] ? r.owner : "-");
  for (size_t i = 0; i < r.sentCount; ++i)
    add(out, n, "sent %s %lu %lu\n", r.sent[i].tag, (unsigned long)r.sent[i].bytes, (unsigned long)r.sent[i].modified);
  for (size_t i = 0; i < r.declinedCount; ++i) add(out, n, "declined %s\n", r.declined[i]);
  if (r.cancelHeld)
    add(out, n, "hold %s %lu %lu\n", r.cancelHoldAccount[0] ? r.cancelHoldAccount : "-",
        (unsigned long)r.cancelHoldBytes, (unsigned long)r.cancelHoldModified);
  if (r.reviewHeld) add(out, n, "review\n");
  const Failure& f = r.failure;
  if (f.reason != Reason::None) {
    char message[sizeof(f.message)];
    snprintf(message, sizeof(message), "%s", f.message);
    for (char* c = message; *c; ++c) if (uint8_t(*c) < 32) *c = ' ';
    add(out, n, "failed %s %s %lu %lu %u %lu %s %s\n", f.account, reasonName(f.reason), (unsigned long)f.bytes,
        (unsigned long)f.modified, unsigned(f.retries), (unsigned long)f.at,
        f.firmware[0] ? f.firmware : "-", message);
  }
  add(out, n, "end\n");
  return n < kTextCap ? n : 0;
}

// Text of one file. Absent/Error as in hal::sd::pathState; a short read is Error.
Read readText(const char* path, char* text, size_t& length) {
  size_t size = 0;
  length = 0;
  const auto state = hal::sd::pathState(path, &size);
  if (state == hal::sd::PathState::Absent) return Read::Absent;
  if (state != hal::sd::PathState::Present) { STORE_TRACE("[receipt] read error (lookup) %s\n", path); return Read::Error; }
  if (!size || size >= kTextCap) return Read::Damaged;
  length = hal::sd::readFile(path, text, kTextCap);
  if (length == size) return Read::Ok;
  STORE_TRACE("[receipt] read error (short %u of %u) %s\n", (unsigned)length, (unsigned)size, path);
  return Read::Error;
}

// The receipt file itself. replaceFile removes the old file before renaming the
// new one, so a power cut can leave only a (complete) temporary file.
Read loadOwn(const Paths& paths, char* text, Record& r) {
  bool damaged = false;
  for (const char* path : {static_cast<const char*>(paths.receipt), static_cast<const char*>(paths.tmp)}) {
    clear(r);
    size_t length = 0;
    const Read read = readText(path, text, length);
    if (read == Read::Error) return Read::Error;
    if (read == Read::Ok && parse(text, length, r) == Parsed::Complete) {
      // Finish the interrupted swap now: the next save overwrites the temporary file.
      if (path == paths.tmp) (void)hal::sd::replaceFile(paths.tmp, paths.receipt);
      return Read::Ok;
    }
    if (read != Read::Absent && path == paths.receipt) damaged = true;
  }
  clear(r);
  return damaged ? Read::Damaged : Read::Absent;
}

bool s_oldFilesDone = false;

// Older firmware's copies: the log entry wins over files from before the log.
Read loadOld(const char* mediaPath, char* text, Record& r) {
  clear(r);
  switch (outbox::getReceipt(mediaPath, r)) {
    case outbox::ReceiptRead::Error: return Read::Error;
    case outbox::ReceiptRead::Ok:    return Read::Ok;
    case outbox::ReceiptRead::Absent: break;
  }
  if (s_oldFilesDone) return Read::Absent;
  char path[kPath];
  size_t length = 0;
  bool found = false;
  for (const unsigned file : {OldReceipt, OldTemporary}) {
    oldPath(mediaPath, file, path);
    const Read read = readText(path, text, length);
    if (read == Read::Error) return Read::Error;
    if (read == Read::Ok && parse(text, length, r) != Parsed::Unknown) { found = true; break; }
    clear(r);
    if (read == Read::Ok) break;  // unknown format: older firmware ignored it too
  }
  oldPath(mediaPath, OldHold, path);
  const Read hold = readText(path, text, length);
  if (hold == Read::Error) return Read::Error;
  char tag[80] = {}; unsigned long bytes = 0, modified = 0;
  if (hold == Read::Ok && sscanf(text, "v1 %79s %lu %lu", tag, &bytes, &modified) == 3 && isTag(tag)) {
    found = r.cancelHeld = true;
    strcpy(r.cancelHoldAccount, tag);
    r.cancelHoldBytes = bytes; r.cancelHoldModified = modified;
  }
  oldPath(mediaPath, OldReview, path);
  const auto review = hal::sd::pathState(path, nullptr);
  if (review == hal::sd::PathState::Error) return Read::Error;
  if (review == hal::sd::PathState::Present) found = r.reviewHeld = true;
  r.exists = found;
  return found ? Read::Ok : Read::Absent;
}

bool writeNew(const Paths& paths, const char* text, size_t length) {
  const auto* bytes = reinterpret_cast<const uint8_t*>(text);
  if (hal::sd::writeFile(paths.tmp, bytes, length)) return true;
  // First receipt in this folder (or a replaced card): create it, then try once more.
  return hal::sd::ensureDir("/kami") && hal::sd::ensureDir(kRoot) && hal::sd::ensureDir(paths.folder) &&
         hal::sd::writeFile(paths.tmp, bytes, length);
}

bool addMarker(const char* mediaPath) {
  char marker[kPath];
  markerFor(mediaPath, marker);
  if (hal::sd::pathState(marker, nullptr) == hal::sd::PathState::Present) return true;
  const uint8_t mark = '\n';
  return hal::sd::writeFile(marker, &mark, 1) ||
         (hal::sd::ensureDir("/kami") && hal::sd::ensureDir(kRoot) && hal::sd::ensureDir(kFailedFolder) &&
          hal::sd::writeFile(marker, &mark, 1));
}

bool removeIfPresent(const char* path) {
  const auto state = hal::sd::pathState(path, nullptr);
  if (state == hal::sd::PathState::Absent) return true;
  return state == hal::sd::PathState::Present && hal::sd::removeFile(path);
}

bool removeOld(const char* mediaPath) {
  bool ok = outbox::dropReceipt(mediaPath);
  if (s_oldFilesDone) return ok;
  char path[kPath];
  for (unsigned file = 0; file < kOldFiles; ++file) {
    oldPath(mediaPath, file, path);
    if (!removeIfPresent(path)) ok = false;
  }
  return ok;
}

// "p-IMG_1.jpg.receipt" -> "/photos/IMG_1.jpg".
bool mediaPathFromOld(const char* file, char (&out)[outbox::kPathCap]) {
  const size_t length = strlen(file);
  const char* folder = length > 2 && file[1] == '-' ? folderFor(file[0]) : nullptr;
  if (!folder) return false;
  for (const char* suffix : kOldSuffix) {
    const size_t tail = strlen(suffix);
    if (length <= tail + 2 || strcmp(file + length - tail, suffix)) continue;
    const int n = snprintf(out, sizeof(out), "%s%.*s", folder, int(length - tail - 2), file + 2);
    return n > 0 && size_t(n) < sizeof(out);
  }
  return false;
}

enum class Moving : uint8_t { Done, Nothing, Failed };
// Copy, read back, compare, and only then remove the old copies.
// Nothing: an old file whose contents no firmware could use; it stays on the card.
Moving moveOne(const char* mediaPath) {
  Work work, check;
  Scratch scratch;
  if (!work || !check || !scratch.r) return Moving::Failed;
  if (!pathsFor(mediaPath, work.p->paths)) return Moving::Nothing;
  // A receipt already stored here was built from the older copies: it is newer.
  const Read own = loadOwn(work.p->paths, work.p->text, *scratch.r);
  if (own == Read::Error) return Moving::Failed;
  if (own != Read::Ok) {
    const Read old = loadOld(mediaPath, work.p->text, *scratch.r);
    if (old == Read::Absent) return Moving::Nothing;
    if (old != Read::Ok || !store(mediaPath, *scratch.r)) return Moving::Failed;
    const size_t length = format(*scratch.r, work.p->text);
    size_t stored = 0;
    if (readText(work.p->paths.receipt, check.p->text, stored) != Read::Ok || stored != length ||
        memcmp(work.p->text, check.p->text, length)) return Moving::Failed;
  }
  return removeOld(mediaPath) ? Moving::Done : Moving::Failed;
}

struct MoveState {
  enum : uint8_t { Log, Files, Done } phase = Log;
  size_t index = 0;             // next log entry; entries that cannot move stay below it
  hal::sd::DirectoryReader folder;
  bool moved = false, failed = false;
  bool waiting = false;
  uint32_t resumeAt = 0;
} s_move;

Move pause(uint32_t nowMs) {
  hal::sd::closeDirectory(s_move.folder);
  s_move.phase = MoveState::Log;
  s_move.index = 0;
  s_move.moved = s_move.failed = false;
  s_move.waiting = true;
  s_move.resumeAt = nowMs + kMoveRetryMs;
  return Move::Idle;
}
}  // namespace

bool supports(const char* mediaPath) {
  char kind; const char* name;
  return split(mediaPath, kind, name);
}

Read load(const char* mediaPath, Record& out) {
  Work work;
  if (!work || !pathsFor(mediaPath, work.p->paths)) return Read::Error;
  const Read own = loadOwn(work.p->paths, work.p->text, out);
  if (own == Read::Ok || own == Read::Error) return own;
  const Read old = loadOld(mediaPath, work.p->text, out);
  return old == Read::Absent ? own : old;
}

bool store(const char* mediaPath, const Record& record) {
  Work work;
  if (!work || !pathsFor(mediaPath, work.p->paths)) return false;
  const size_t length = format(record, work.p->text);
  if (!length) return false;
  // Marker first: a marker without a failure line is harmless and gets cleaned up.
  if (record.failure.reason != Reason::None && !addMarker(mediaPath)) return false;
  return writeNew(work.p->paths, work.p->text, length) &&
         hal::sd::replaceFile(work.p->paths.tmp, work.p->paths.receipt);
}

bool erase(const char* mediaPath) {
  Work work;
  if (!work || !pathsFor(mediaPath, work.p->paths)) return false;
  // Older copies go first, or a failure here would bring an old receipt back.
  return removeOld(mediaPath) && removeIfPresent(work.p->paths.tmp) &&
         removeIfPresent(work.p->paths.receipt) && removeMarker(mediaPath);
}

Move moveStep(uint32_t nowMs) {
  MoveState& m = s_move;
  if (m.phase == MoveState::Done) return Move::Idle;
  if (m.waiting) {
    if (int32_t(nowMs - m.resumeAt) < 0) return Move::Idle;
    m.waiting = false;
  }
  char mediaPath[outbox::kPathCap];
  if (m.phase == MoveState::Log) {
    if (!outbox::storageHealthy()) return pause(nowMs);
    if (outbox::receiptPathAt(m.index, mediaPath, sizeof(mediaPath))) {
      const Moving result = moveOne(mediaPath);
      if (result == Moving::Done) { m.moved = true; return Move::Moved; }  // the next entry takes this index
      ++m.index;
      if (result == Moving::Failed) m.failed = true;
      return Move::Skipped;
    }
    // Other code keeps /upload_queue, so "missing" may be a card fault: look again later.
    if (!hal::sd::exists(kOldRoot) || !hal::sd::openDirectory(kOldRoot, m.folder)) return pause(nowMs);
    m.phase = MoveState::Files;
  }
  Work work;
  if (!work) return pause(nowMs);
  char* file = work.p->text;
  bool directory = false;
  switch (hal::sd::nextDirectoryEntry(m.folder, file, 256, directory)) {
    case hal::sd::DirectoryResult::Error:
      return pause(nowMs);
    case hal::sd::DirectoryResult::Entry:
      if (directory || !mediaPathFromOld(file, mediaPath)) return Move::Skipped;
      switch (moveOne(mediaPath)) {
        case Moving::Done:    m.moved = true; return Move::Moved;
        case Moving::Failed:  m.failed = true; break;
        case Moving::Nothing: break;
      }
      return Move::Skipped;
    case hal::sd::DirectoryResult::End:
      break;
  }
  if (m.failed) return pause(nowMs);
  hal::sd::closeDirectory(m.folder);
  m.phase = MoveState::Log;
  m.index = 0;
  // Removing files while listing a folder can skip some: finish only after a clean pass.
  if (m.moved) { m.moved = false; return Move::Moved; }
  m.phase = MoveState::Done;
  s_oldFilesDone = true;
  STORE_TRACE("[receipt] older receipts moved\n");
  return Move::Idle;
}
bool moveFinished() { return s_move.phase == MoveState::Done; }

bool mediaPathFromMarker(const char* marker, char* out, size_t capacity) {
  const char* folder = marker && marker[0] && marker[1] == '-' && marker[2] ? folderFor(marker[0]) : nullptr;
  if (!folder) return false;
  const int n = snprintf(out, capacity, "%s%s", folder, marker + 2);
  return n > 0 && size_t(n) < capacity;
}
bool removeMarker(const char* mediaPath) {
  char marker[kPath];
  markerFor(mediaPath, marker);
  return marker[0] && removeIfPresent(marker);
}

#ifdef ORIGAMI_RECEIPT_STORE_TEST
void resetForTest() {
  hal::sd::closeDirectory(s_move.folder);
  s_move = MoveState{};
  s_oldFilesDone = false;
}
bool pathForTest(const char* mediaPath, char* out, size_t capacity) {
  Paths paths;
  if (!pathsFor(mediaPath, paths)) return false;
  snprintf(out, capacity, "%s", paths.receipt);
  return true;
}
#endif
} }
