#pragma once
#include <stddef.h>
#include <stdint.h>
namespace services { namespace gallery_receipt {
// One receipt per photo, video or voice recording (/photos, /videos, /recordings),
// at /upload_queue/<p|v|r>-<name>.receipt. Format v2 (docs/architecture/media-sync-ownership.md):
//   v2
//   owner <tag>|-                   account signed in when the media was saved, or none
//   sent <tag> <bytes> <modified>   one per account the server confirmed this exact file to
//   declined <tag>                  one per account that answered the adoption prompt "No"
// A tag is an account's 64-hex fingerprint: the verified owner tag when known
// (hash of backend URL + stable user ID), else the API-key fingerprint. A line
// refers to the current account if it equals the owner tag, the current key
// tag, or a key tag recorded as belonging to the owner; key-tag and mapped
// matches are rewritten to the owner tag. v1 files ("v1 <tag> <bytes>
// <modified>") read as owner + sent and become v2 once they match.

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
// upgrade=true may rewrite the receipt (v1 -> v2, key/mapped tags -> owner tag):
// service and upload tasks only. The UI task passes false.
Ownership classify(const char* path, bool upgrade);
bool confirmed(const char* path);  // classify(path, false) == SentHere
// Record a server-confirmed delivery of this exact file to the current account.
// Claims unowned media, clears this account's decline, replaces its old line.
bool remember(const char* path, uint32_t bytes, uint32_t modified);
// Consent for the current account (manual send, adoption "Yes, sync"): owner
// becomes this account and its decline is removed. False while signed out.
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
// Migration for media queued by firmware without owner lines: requestBinding is
// the key fingerprint stored with the old request (the account that queued it).
// Unowned media becomes that account's: Mine if it is the current one (or the old
// review answered Send), Declined if the old review answered Keep, else Foreign.
// Any other ownership is returned unchanged. Service/upload tasks only.
Ownership adoptLegacyRequest(const char* path, const char* requestBinding);

#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Bench only: replace the receipt with "owned by another account" (a synthetic
// tag no real account produces), to stage the adoption flow on one device.
bool markForeignForDevelopment(const char* path);
// Bench only: the next `count` receipt reads fail as a card/bus error would.
void injectReadErrorsForDevelopment(int count);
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
