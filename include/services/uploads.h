#pragma once
#include "upload_queue.h"

namespace services { namespace uploads {
// Serialized setup across UI/svc_task; failed attempts remain retryable.
bool ensureInit();
UploadQueue& queue();
// Observe the published singleton without starting storage setup. Null means
// unavailable; a non-null queue remains alive for the firmware lifetime.
UploadQueue* readyQueue();
// svc_task only, inside ServiceWork admission; network acquisition may block.
// Signed out it does nothing: no discovery, no index refill, no worker start.
void tick();
// True while an account API key is configured. Any task; no I/O. Signed out,
// queued media stays on SD and paused, and the sync icon shows "no account".
bool accountLinked();

// Route and video-hold facts for chrome (status bar, Upload Queue page, Photos).
// serviceUi() publishes them on the UI task from radio, phone-link and power
// state; routing() is an O(1) coherent snapshot for any task.
//   Hotspot: Kami's own access point session (services::video_hotspot) is up.
//   Phone:   a linked phone offers its upstream relay
//            (phone_link::agentRelayCapable()); BLE first, even with Wi-Fi.
//            Photos and voice notes go to the phone (UploadQueue::setPhoneRoute,
//            phone_link uplink); videos still use Wi-Fi when joined.
//   Wifi:    no relaying phone and the station is joined.
// Videos move only on Wi-Fi or the hotspot (VideoHold::Wifi otherwise). On Wi-Fi
// they also wait for a charger at kVideoChargerHoldPercent or less on battery
// (VideoHold::Charger); the queue enforces that hold (UploadQueue::setVideosHeld).
// A hold is expected waiting, never a failure.
enum class Route : uint8_t { None, Wifi, Hotspot, Phone };
enum class VideoHold : uint8_t { None, Wifi, Charger };
// wifi: the station is joined, whatever the preferred route. With a relaying
// phone the route is Phone even on Wi-Fi, yet videos and web-file sync still
// move over Wi-Fi, so chrome needs both facts.
struct Routing { Route route = Route::None; VideoHold videoHold = VideoHold::None; bool wifi = false; };
constexpr uint8_t kVideoChargerHoldPercent = 30;
// UI task, every main-loop pass. Nonblocking; no I/O.
void serviceUi(uint32_t now);
Routing routing();
// Driven exclusively by the permanent Core-0 `net_task` actor.
bool hasWorkDue();
bool stepUpload();
} }
