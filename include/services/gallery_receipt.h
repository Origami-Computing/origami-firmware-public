#pragma once
#include "services/receipt_store.h"
#include <stddef.h>
#include <stdint.h>
namespace services { namespace gallery_receipt {
// One receipt per photo, video or voice recording (/photos, /videos, /recordings),
// stored by receipt_store as its own small file (docs/architecture/media-sync-ownership.md):
//   owner      account signed in when the media was saved, or none
//   sent       one per account the server confirmed this exact file to
//   declined   one per account that answered the adoption prompt "No"
// A tag is an account's 64-hex fingerprint: the verified owner tag when known
// (hash of backend URL + stable user ID), else the API-key fingerprint. A line
// refers to the current account if it equals the owner tag, the current key
// tag, or a key tag recorded as belonging to the owner; key-tag and mapped
// matches are rewritten to the owner tag.

// True for saved media that carries a receipt (/photos, /videos, /recordings).
// Queue-owned temporaries and development fixtures have none.
bool tracked(const char* path);

// What the current account may do with one piece of media.
enum class Ownership : uint8_t {
  Unavailable,  // signed out, unsupported path, original or receipt unreadable
  SentHere,     // already delivered to this account (exact size and time)
  Unowned,      // no owner yet: the first linked account claims it
  Mine,         // owned by this account, not delivered yet
  Declined,     // owned by another account; this account answered "No"
  Foreign,      // owned by another account; neither adopted nor declined here
};
// upgrade=true may rewrite the receipt (key/mapped tags -> owner tag):
// service and upload tasks only. The UI task passes false.
Ownership classify(const char* path, bool upgrade);
bool confirmed(const char* path);  // classify(path, false) == SentHere

// classify() plus the two things that keep this account's media out of automatic
// uploads, from one receipt read.
struct Status {
  Ownership owner = Ownership::Unavailable;
  bool suppressed = false;  // cancelled by the user, or held for a choice
  bool failed = false;      // this exact file failed for the current account
  receipt_store::Failure failure;  // meaningful only while failed
};
Status inspect(const char* path, bool upgrade);

// The upload ended in failure: keeps the reason in the receipt, with the retries
// already used if the same file failed before. tooLarge: the server's size limit.
// False if it could not be saved. Upload task only.
bool recordFailure(const char* path, bool tooLarge, const char* message);
// An automatic retry was queued: keeps the failure (until delivery clears it) but
// counts the retry. timed=false: the once-per-firmware-version retry.
bool recordRetry(const char* path, const receipt_store::Failure& failure, bool timed);
bool clearFailure(const char* path);
// Removes the failed-list marker if the receipt holds no failure of any account.
bool dropStaleMarker(const char* path);
// Record a server-confirmed delivery of this exact file to the current account.
// Claims unowned media, clears this account's decline and any recorded failure,
// replaces its old line.
bool remember(const char* path, uint32_t bytes, uint32_t modified);
// Consent for the current account (manual send, adoption "Yes, sync"): owner
// becomes this account; its decline and any recorded failure are removed. False
// while signed out.
bool claim(const char* path);
// Automatic claim (first account to see unowned media): re-reads the receipt under
// the lock and claims only media that is still unowned. False if it has an owner
// or the receipt cannot be read.
bool claimUnowned(const char* path);
// Adoption "No" for the current account. False while signed out.
bool decline(const char* path);
// At save time: owner = current account, or "-" while signed out. Never
// overwrites an existing receipt.
bool recordOwnerAtCapture(const char* path);
// The media was deleted: remove its receipt. False if any copy could not be removed.
bool forget(const char* path);
// Service task only: moves a few receipts stored by older firmware into their own
// files. True while more are waiting; scans for unsent media can wait their turn.
bool moveOlderReceipts(uint32_t nowMs);
// Migration for media queued by firmware without owner lines: requestBinding is
// the key fingerprint stored with the old request (the account that queued it).
// Unowned media becomes that account's: Mine if it is the current one (or the old
// review answered Send), Declined if the old review answered Keep, else Foreign.
// Any other ownership is returned unchanged. Service/upload tasks only.
Ownership adoptLegacyRequest(const char* path, const char* requestBinding);

#ifdef ORIGAMI_DEV_SERIAL_INPUT
#if !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
// Bench only: replace the receipt with "owned by another account" (a synthetic
// tag no real account produces), to stage the adoption flow on one device.
bool markForeignForDevelopment(const char* path);
// Bench only: the next `count` receipt reads fail as a card/bus error would.
void injectReadErrorsForDevelopment(int count);
#endif
// Bench only: copy the raw receipt text (or its .tmp) for inspection.
size_t readReceiptForDevelopment(const char* path, char* out, size_t cap);
#endif

// Explicit cancellation survives backlog reconciliation and reboot. A manual
// enqueue clears this marker; a changed original/account does not inherit it.
bool suppressed(const char* path);
bool suppress(const char* path);
bool clearSuppression(const char* path);
// Before saving a tutorial/review original: fail closed if its upload hold
// cannot be persisted. Explicit enqueue clears the hold, including when full.
bool holdForReview(const char* path);
} }
