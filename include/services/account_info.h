#pragma once
namespace services { namespace account_info {
// Owned UI snapshot; a backend/auth revision change immediately hides old data.
struct Snapshot { char name[96]; };
Snapshot snapshot();
// Called only by the existing periodic network worker, under its reservation.
void poll();
// UI-task only; bounded network drain before clearing local account credentials.
// Wi-Fi and files are retained. Busy/failure leaves an actionable result.
enum class SignOutResult { SignedOut, Busy, SaveFailed };
SignOutResult signOut();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Bench only: signOut() with the key parked for core::secrets::resumeAccountForDevelopment().
SignOutResult signOutForDevelopment();
#endif
}}
