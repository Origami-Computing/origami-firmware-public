#pragma once
#include <stddef.h>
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

enum class SyncStatus : uint8_t { Ok, Unavailable, Failed };
struct SyncOutcome {
  SyncStatus status = SyncStatus::Ok;
  const char* error = nullptr;
};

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
  const char* (*setupPhase)();       // "waiting_phone" | "leap_idle" | "controls" | "photo" | "done"
  const char* (*coveredBy)();        // "none" | "menu" | "camera" | "agent"
  const char* (*lesson)();           // current lesson name | "done" | "none"
  SyncOutcome (*sync)(const char* phase, bool completed, const char* lesson);  // idempotent setup.sync unwind/transition
  // Development builds: forget Wi-Fi, unlink the account and reset onboarding
  // (setup.reset). Kami restarts into phone setup after the response. Null in
  // release builds, where setup.reset is refused.
  bool (*devReset)();
  bool (*openConnect)() = nullptr;   // only from an idle, onboarded Home
};
// Once during single-threaded boot; the struct is copied.
void configure(const Hooks& hooks);

// Main loop, every pass. Drains queued frames, advances pending operations
// (join, registration, install, photo hashing) and sends at most a bounded
// number of notifications. Also publishes hal::wifi::setPhoneSession().
void service(uint32_t now);

// A phone is subscribed to the Kami Link tx characteristic.
bool connected();

// True when an active phone operation (hotspot, app push/install, Wi-Fi join,
// account link/verify, or in-flight photo/voice transfer) or a foreground phone
// visit with recent activity should keep Kami awake. Idle background BLE links
// and passive polls return false so normal auto-sleep runs. UI task only.
constexpr uint32_t kVisitKeepAwakeMs = 6u * 60u * 1000u;
bool shouldKeepAwake(uint32_t now);
// Record physical user input so an active foreground visit's idle cap resets.
void noteUserInput(uint32_t now);

// Phone facts for the status bar route. Linked: connected(). Paired: Kami
// holds a phone bond but no session is up. None: no phone involved. UI task;
// service() samples the bond store at most every 2 s and keeps the last known
// value while the BLE stack is down (sleep, voice turn).
enum class Presence : uint8_t { None, Paired, Linked };
Presence presence();

// Queue an event object (complete JSON, e.g. {"ev":"leap.landed"}); copied.
// Dropped (false) when no phone is connected or the outbound queue is full.
bool sendEvent(const char* json);

// ---- Foreground visits (after onboarding) ----------------------------------
// Kami Link is the primary way to send apps and Wi-Fi from the phone. An app
// screen opens a visit while it is shown; BLE resumes advertising immediately
// in-place beside Wi-Fi using the permanent BT controller block (zero Wi-Fi
// radio swap and zero esp_restart() reboots). UI task only. hello reports the
// purpose as "visit".
enum class Visit : uint8_t { None, Apps, WiFi, Connect };
enum class VisitState : uint8_t { Closed, Starting, Ready, Unavailable };
void openVisit(Visit purpose);   // idempotent for the same purpose
// Connect visit: an existing account on a new phone pairs and sends
// leap.begin; this is the millis() when the eyes land there, or 0. UI task.
uint32_t visitLeapAt();
void closeVisit();               // BLE advertising suspends; controller stays retained
VisitState visitState();
// Latest phone-sent install on this visit, for the Kami screen.
struct InstallView { bool active = false; int percent = -1; bool done = false; bool failed = false; };
InstallView installView();

// Tutorial publication helpers (dropped while no phone is connected).
// "press_a" ... "done"; `text` (optional, the talk reply) is truncated. Kami
// remembers the last lesson event and sends it again when a phone reconnects:
// Bluetooth is down during a voice turn, so the phone misses those events.
void publishLesson(const char* page, const char* text = nullptr);
void clearLesson();
void publishInput(char button, bool down);         // 'A', 'B', 'C'
void publishWheel(int delta);                      // one event per detent, +-1
void leapLanded();
// The first-photo capture finished and Camera released. id is the photo
// sequence (/photos/IMG_<id>.jpg). Retained and sent once the link is back.
void notePhotoTaken(uint32_t id, const char* path);
// Setup's first photo came back without a picture: `reason` "sd" (no working
// card to save it) or "cancelled" (camera closed or timed out). ev:photo.failed.
void notePhotoFailed(const char* reason);

// ---- Agent relay (docs/architecture/phone-link-protocol.md, "Agent relay") ----
// The phone holds the agent backend WebSocket and tunnels its messages as
// AGENT_IN / AGENT_OUT frames, so a voice or agent turn needs no TLS on Kami.
// This module owns the tunnel framing and two bounded PSRAM message buffers
// between the UI task (link I/O) and the agent socket worker;
// services::agent_transport owns the socket protocol carried inside.
// agentRelaySend / agentRelayTake / agentRelayWritable: the agent socket worker
// only (single writer, single reader per direction). agentRelayOpen,
// agentRelayEpoch and agentRelayRequest: any task.
// open: the phone reported its upstream socket open (agent.relay {open:true})
// in the current link session. The epoch changes on every open/close/session
// change; a worker that sees it change treats the socket as dropped.
bool agentRelayOpen();
// Routing (5c): a linked phone that offered relaying (hello {relay:true},
// relay.status {upstream:true} or an opened relay) and has not reported "no
// upstream". Any task. phoneNoUpstream: the phone said relay.status
// {upstream:false}; Kami uses its own Wi-Fi.
bool agentRelayCapable();
bool phoneNoUpstream();
// The relay is held unusable for 60 s: the phone kept closing it, or never
// opened one Kami asked for within 10 s. Routing then uses Wi-Fi and D3 brings
// Wi-Fi back. Any task.
bool agentRelayHeld();
uint32_t agentRelayEpoch();
constexpr size_t kAgentRelayMessageMax = 8192;
// One whole socket message (text JSON or binary audio frame). Nonblocking;
// false when closed or out of room (no partial message is queued).
bool agentRelaySend(bool binary, const uint8_t* data, size_t length);
size_t agentRelayWritable();
// Copies one whole inbound text message, NUL-terminated; 0 = none. A message
// longer than capacity - 1 is discarded.
size_t agentRelayTake(char* out, size_t capacity);
// Ask the phone to (re)open (true) or close (false) its upstream socket; sent
// as ev:agent.connect / ev:agent.disconnect on the next UI pass.
void agentRelayRequest(bool connect);
// UI task. Offers /photos/IMG_<id>.jpg to the connected phone (ev:uplink.offer).
// The phone pulls it (uplink.pull, resumable by offset), uploads it with its
// own account key and returns the server receipt (uplink.receipt). Dev
// trigger for a photo by number; the upload queue offers its own photos and
// voice notes itself (same-account proof and owner check, receipt recorded).
bool offerUplink(uint32_t photo);
// Deterministic 31-bit handle >= 1000 for queued phone uplinks; stable across
// reboots/deep sleep for byte-offset resume of the same file while avoiding
// handle collisions across distinct files or accounts without NVS writes.
uint32_t queueUplinkHandle(const char* path, uint32_t bytes, uint32_t modified,
                           uint32_t capturedAt, const char* owner);
// UI task, before radio teardown for sleep or shutdown: checkpoints in-flight
// link work. The hotspot rolls back now (ap.stopped "sleep" is queued for the
// phone); the agent relay closes (a committed durable turn re-attaches after
// wake); an outbound photo/uplink transfer is released (the phone resumes by
// offset). Logs one "[phone-link] sleep checkpoint" line.
void prepareForSleep();

}}  // namespace services::phone_link
