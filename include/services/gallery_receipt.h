#pragma once
#include <stdint.h>
namespace services { namespace gallery_receipt {
// Receipts are scoped to the local original and the account used to upload it.
bool confirmed(const char* path);
bool remember(const char* path, const char* account, uint32_t bytes, uint32_t modified);
// Explicit cancellation survives backlog reconciliation and reboot. A manual
// enqueue clears this marker; a changed original/account does not inherit it.
bool suppressed(const char* path);
bool suppress(const char* path);
bool clearSuppression(const char* path);
// Before saving a tutorial/review original: fail closed if its upload hold
// cannot be persisted. Explicit enqueue clears the hold, including when full.
bool holdForReview(const char* path);
} }
