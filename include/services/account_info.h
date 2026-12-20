#pragma once
#include <stdint.h>

namespace services { namespace account_info {
// Owned UI snapshot; a backend/auth revision change immediately hides old data.
struct Snapshot { char name[96]; };
Snapshot snapshot();
// Thread-safe query for the current credential revision's server onboarding_status == "completed".
bool onboardingCompleted();
enum class PollOutcome : uint8_t { Skipped, Verified, Unverified, AuthError, NetworkError };
struct PollStatus {
  PollOutcome outcome = PollOutcome::Skipped;
  int httpStatus = 0;
};
// Called only by the existing periodic network worker, under its reservation.
void poll();
// Explicit verification poll for Step 6b (bypasses retryMs/5s cooldown when bypassCooldown=true).
PollStatus pollWithStatus(bool bypassCooldown = false);
// UI-task only; bounded network drain before clearing local account credentials.
// Wi-Fi and files are retained. Busy/failure leaves an actionable result.
enum class SignOutResult { SignedOut, Busy, SaveFailed };
SignOutResult signOut();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Bench only: signOut() with the key parked for core::secrets::resumeAccountForDevelopment().
SignOutResult signOutForDevelopment();
#endif
}}
