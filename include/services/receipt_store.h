#pragma once
#include "services/outbox.h"
#include <stddef.h>
#include <stdint.h>

namespace services { namespace receipt_store {
// Owns the on-card form of media receipts: one small text file per photo, video or
// recording, so the number of receipts is limited only by the card.
//   /kami/receipts/<00-63>/<p|v|r>-<media name>.receipt
// The folder is a fixed hash of the lower-case media name (FAT looks names up one
// by one, so 64 short folders keep every lookup fast). Contents, one item a line:
//   v2
//   owner <tag>|-
//   sent <tag> <bytes> <modified>
//   declined <tag>
//   hold <tag>|- <bytes> <modified>       cancelled by the user for this exact file
//   review                                waiting for the user's send/keep choice
//   failed <tag> <reason> <bytes> <modified> <retries> <unix time> <firmware> <message>
//   end
// A file without "end" was cut off while being written and is never trusted.
// gallery_receipt owns the meaning of these fields and serializes every call here
// except the failed-folder listing; callers never hold a bus or queue lock.
//
// Receipts written by older firmware live in /kami/outbox.log or in
// /upload_queue/*.receipt|.hold|.review. load() falls back to them, and
// moveStep() copies them here and only then removes the old copy.

enum class Reason : uint8_t {
  None,
  Rejected,  // the server refused it, or every attempt was used
  TooLarge,  // above the server's size limit
  Empty,     // nothing to send
};
struct Failure {
  Reason   reason = Reason::None;  // None: no failure recorded
  char     account[outbox::kOwnerHashCap] = {};
  uint32_t bytes = 0, modified = 0;  // the exact file that failed
  uint8_t  retries = 0;              // timed retries already used
  uint32_t at = 0;                   // Unix time of the last failure or retry; 0 unknown
  char     firmware[24] = {};        // firmware that last tried it
  char     message[outbox::kErrorCap] = {};
};
// ~9 KB: allocate in PSRAM, never on a task stack.
struct Record : outbox::ReceiptData { Failure failure; };

enum class Read : uint8_t {
  Absent,   // no receipt anywhere
  Ok,
  Damaged,  // a receipt exists but its contents are cut off or unreadable text
  Error,    // the card could not answer; never treat as "no owner"
};

// True for /photos/<name>, /videos/<name>, /recordings/<name>.
bool supports(const char* mediaPath);
Read load(const char* mediaPath, Record& out);
// Writes a temporary file and swaps it in; the previous receipt survives a failure.
bool store(const char* mediaPath, const Record& record);
// Removes the receipt and every older copy (the media itself was deleted).
bool erase(const char* mediaPath);

// Moves at most one older receipt. Idle: nothing left, or waiting to retry.
enum class Move : uint8_t { Moved, Skipped, Idle };
Move moveStep(uint32_t nowMs);
bool moveFinished();

// Media whose receipt has a failure line also has an empty marker in
// /kami/receipts/failed/, so they can be listed without opening every receipt.
constexpr char kFailedFolder[] = "/kami/receipts/failed";
// "p-IMG_1.jpg" -> "/photos/IMG_1.jpg". False for any other name.
bool mediaPathFromMarker(const char* marker, char* out, size_t capacity);
bool removeMarker(const char* mediaPath);

#ifdef ORIGAMI_RECEIPT_STORE_TEST
void resetForTest();
bool pathForTest(const char* mediaPath, char* out, size_t capacity);
#endif
} }
