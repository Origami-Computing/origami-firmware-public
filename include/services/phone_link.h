#pragma once
#include <stdint.h>

// Kami Link: the phone-led setup session over BLE
// (docs/architecture/phone-link-protocol.md).
//
// This module owns the session above the HAL transport: frame reassembly and
// fragmentation, ordered request dispatch, response/event delivery, the single
// inbound app-package blob (PSRAM, offset-checked, SHA-256 verified before
// widgets::storage Install), the single outbound photo blob (streamed with a
// per-tick byte budget), Wi-Fi joins through the QR radio owner, account-key
// storage plus registration observation, and the radio "phone session" flag.
// Callers no longer coordinate BLE frames, storage tickets, the QR radio
// session or the registration burst for phone setup.
//
// Threading: every function is UI-task only (main loop). The HAL BLE task only
// queues raw frames. Nothing blocks: SD reads, hashing and notifications are
// bounded per service() call. Workflow actions (leap, lessons, first photo,
// finishing setup) are delegated to Hooks wired by boot composition; this
// service never includes apps/UI (dependency guard).
namespace services { namespace phone_link {

// Boot composition supplies workflow hooks. All run synchronously on the UI
// task from service(); they must not re-enter phone_link::service. A false
// return answers the request with `unavailable`. Pointers may be null.
struct Hooks {
  bool (*leap)(uint32_t landInMs);   // schedule the eye arrival; call leapLanded() at touchdown
  bool (*lessons)();                 // open the controls lessons (+ talk lesson when linked)
  bool (*photo)();                   // open the first-photo camera
  bool (*finish)();                  // leave setup (outro/home)
  bool (*setupActive)();             // onboarding workflow mounted (keeps BLE with Wi-Fi)
  bool (*setupDone)();               // onboarding completed
  bool (*setupVisible)();            // setup is the visible screen (not the agent/camera it opened)
  // Development builds: forget Wi-Fi, unlink the account and reset onboarding
  // (setup.reset). Kami restarts into phone setup after the response. Null in
  // release builds, where setup.reset is refused.
  bool (*devReset)();
};
// Once during single-threaded boot; the struct is copied.
void configure(const Hooks& hooks);

// Main loop, every pass. Drains queued frames, advances pending operations
// (join, registration, install, photo hashing) and sends at most a bounded
// number of notifications. Also publishes hal::wifi::setPhoneSession().
void service(uint32_t now);

// A phone is subscribed to the Kami Link tx characteristic.
bool connected();

// Queue an event object (complete JSON, e.g. {"ev":"leap.landed"}); copied.
// Dropped (false) when no phone is connected or the outbound queue is full.
bool sendEvent(const char* json);

// ---- Foreground visits (after onboarding) ----------------------------------
// Kami Link is the primary way to send apps and Wi-Fi from the phone. An app
// screen opens a visit while it is shown; BLE then advertises beside Wi-Fi
// (the normal rule keeps BLE down while Wi-Fi is up, for TLS memory). When
// internal RAM is too fragmented for the BLE controller, the visit pauses
// background I/O, stops Wi-Fi, starts BLE first and restores Wi-Fi, the same
// order as boot. UI task only. hello reports the purpose as "visit".
enum class Visit : uint8_t { None, Apps, WiFi, Connect };
enum class VisitState : uint8_t { Closed, Starting, Ready, Unavailable };
void openVisit(Visit purpose);   // idempotent for the same purpose
// Connect visit: an existing account on a new phone pairs and sends
// leap.begin; this is the millis() when the eyes land there, or 0. UI task.
uint32_t visitLeapAt();
// After setup, Wi-Fi and TLS fragment internal RAM so BLE may not fit when a
// visit opens. Then Kami restarts with BLE's block claimed first and the
// composition reopens the same screen: peek at boot (before Wi-Fi starts),
// take once the UI is at its root. UI task.
Visit pendingBootVisit();
Visit takeBootVisit();
// True from a visit restart until that visit closes (boot keeps internal RAM
// for Wi-Fi beside BLE). Any task.
bool bootedForVisit();
// UI task, once at boot: true if Kami restarted so BLE could start first during
// phone setup (after a voice turn fragmented RAM). Setup resumes on the phone.
bool takeSetupRestart();
void closeVisit();               // BLE returns to the normal radio rule
VisitState visitState();
// Latest phone-sent install on this visit, for the Kami screen.
struct InstallView { bool active = false; int percent = -1; bool done = false; bool failed = false; };
InstallView installView();

// Tutorial publication helpers (dropped while no phone is connected).
// "press_a" ... "done"; `text` (optional, the talk reply) is truncated. Kami
// remembers the last lesson event and sends it again when a phone reconnects:
// Bluetooth is down during a voice turn, so the phone misses those events.
void publishLesson(const char* page, const char* text = nullptr);
void publishInput(char button, bool down);         // 'A', 'B', 'C'
void publishWheel(int delta);                      // one event per detent, +-1
void leapLanded();
// The first-photo capture finished and Camera released. id is the photo
// sequence (/photos/IMG_<id>.jpg). Retained and sent once the link is back.
void notePhotoTaken(uint32_t id, const char* path);
// Setup's first photo came back without a picture: `reason` "sd" (no working
// card to save it) or "cancelled" (camera closed or timed out). ev:photo.failed.
void notePhotoFailed(const char* reason);

}}  // namespace services::phone_link
