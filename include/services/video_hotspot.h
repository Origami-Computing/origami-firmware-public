#pragma once
#include <stddef.h>
#include <stdint.h>

// Video hotspot: hands SD videos to the paired phone over Kami's own Wi-Fi
// access point when BLE is too slow (docs/architecture/phone-link-protocol.md,
// "Video hotspot").
//
// This module owns the whole hotspot session, so callers no longer coordinate
// radio order, credentials, the HTTP file server, watchdogs or rollback:
//   start: guards -> sizes (+ journal hashes when size/mtime match) -> STA off
//          -> AP up (WPA2, the per-pairing password, one client) -> HTTP up ->
//          ev:ap.ready (sha256 null until known) -> hash on the net task while
//          serving, ev:ap.item {id, sha256} per item (also GET /items)
//   client associates -> BLE link dropped and advertising stopped
//   end (done / cancel / watchdog / failure), idempotent rollback:
//          HTTP down -> AP off -> BLE on (advertising) -> STA restored
// Nothing is persisted: a reboot always comes back in the normal radio state.
// Media files are never modified or deleted; "uploaded" is decided later by
// the server receipt (ap.receipt).
//
// Threading: start/cancel/serviceUi/takeEvent run on the UI task (radio and
// power reads). serviceNet runs on the net actor (SD hashing, HTTP sockets);
// it never touches the radio. State crosses tasks only through atomics.
namespace services { namespace video_hotspot {

constexpr size_t kMaxItems = 4;
enum class StartResult : uint8_t { Accepted, Busy, Invalid, NotFound, LowBattery, Memory, Unavailable };
const char* startResultName(StartResult result);

// UI task. `ids` are file names in /videos (e.g. "VID_00003.avi"); an empty
// list offers the newest videos (up to kMaxItems). Guards: no session already,
// not `blocked` (caller: camera/recording, agent turn, app install), battery
// >= 20 % or charging, enough internal RAM for the AP. `testFixturesOnly`
// (caller: a development test backend is active) restricts the session to
// files named "test-*": the newest-videos list skips user videos and an
// explicit non-test id is refused (Invalid, reason "test_backend").
StartResult start(const char* const* ids, size_t count, bool blocked, const char** reason,
                  bool testFixturesOnly = false);
// UI task. Ends the session (rollback); safe in any state.
void cancel(const char* reason);
bool active();
// UI task. Cancels and completes the rollback before returning (sleep and
// shutdown paths); bounded by `waitMs`. True when the session is idle.
bool stopNow(const char* reason, uint32_t waitMs);
// UI task, every pass: radio transitions and watchdogs.
void serviceUi(uint32_t now);
// Net task, every loop while active(): hashing, then the HTTP server.
// Returns a suggested wait before the next call (ms).
uint32_t serviceNet(uint32_t now);
// UI task. Copies the next event JSON for the phone ({"ev":"ap.ready",...},
// "ap.client", "ap.done", "ap.stopped"); false when none.
bool takeEvent(char* out, size_t capacity);
// Development: pretend the battery is at `percent` for the guard (-1 = real).
void setBatteryOverrideForTest(int percent);
// Development: AP security for the next session (true = WPA2/WPA3 mixed, false = WPA2 only).
void setWpa3ForTest(bool wpa3);
// Development: join watchdog for the next session (default 45 s).
void setJoinTimeoutForTest(uint32_t ms);
// Password policy. true (default, production) = one WPA2 password per pairing,
// created from the hardware RNG on the first session with a bonded phone and
// kept in NVS (core::secrets), so iOS asks to join only once; it rotates when
// the SET of bonded phones changes (unpair, new pairing, or one phone swapped
// for another), on an account change and on
// factory reset. false (dev 'ap pass rotate') = a fresh password per session.
void setStablePasswordForTest(bool stable);
bool stablePasswordForTest();

}}  // namespace services::video_hotspot
