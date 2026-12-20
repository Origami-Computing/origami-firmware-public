#include "services/uploads.h"
#include "core/secrets.h"
#include "services/net_poll.h"
#include "services/background_network.h"
#include "services/photo_upload_backlog.h"
#include "services/failed_media.h"
#include "services/media_upload_index.h"
#include "services/gallery_receipt.h"
#include "services/phone_link.h"
#include "services/video_hotspot.h"
#include "hal/hal_power.h"
#include "hal/hal_sd.h"
#include "hal/hal_wifi.h"
#include "core/watchdog.h"
#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstring>

namespace services { namespace uploads {
namespace {
UploadQueue s_queue;
std::atomic<bool> s_inited{false};
std::atomic<uint8_t> s_routing{0};  // Route in the low nibble, VideoHold in the high nibble.
std::atomic_flag s_initializing = ATOMIC_FLAG_INIT;
bool s_reportedNoSd = false;
}

bool ensureInit() {
  if (s_inited.load()) return true;
  // UI and svc_task may arrive together. Serialize the entire setup attempt,
  // including callback installation, and publish ready only after queue init.
  while (s_initializing.test_and_set()) {
    core::watchdog::feed();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  bool initialized = s_inited.load();
  if (!initialized) {
    if (!hal::sd::mounted()) {
      if (!s_reportedNoSd) {
        Serial.println("[queue] SD capability unavailable; background uploads disabled");
        s_reportedNoSd = true;
      }
    } else {
      s_reportedNoSd = false;
      // Read NVS-backed credentials per transfer, not into duplicate DRAM strings.
      s_queue.setNetworkCoordinator(background_network::acquireUploadNetwork, background_network::releaseUploadNetwork);
      initialized = s_queue.init();
      if (initialized) s_inited.store(true);
    }
  }
  s_initializing.clear();
  return initialized;
}

UploadQueue& queue() {
  ensureInit();
  return s_queue;
}

UploadQueue* readyQueue() { return s_inited.load() ? &s_queue : nullptr; }

bool accountLinked() { return core::secrets::backendConfig().apiKey[0] != '\0'; }

static bool testBackendActive();
void serviceUi(uint32_t) {
  // BLE first (5c): a linked phone that can relay carries photos and voice
  // notes; Wi-Fi carries them when the phone is gone or has no upstream.
  // Videos never go over BLE: they use Wi-Fi (or the hotspot) and otherwise wait.
  Routing next;
  const bool wifi = hal::wifi::connected();
  if (video_hotspot::active()) next.route = Route::Hotspot;
  else if (phone_link::connected() && phone_link::agentRelayCapable()) next.route = Route::Phone;
  else if (wifi) next.route = Route::Wifi;
  // The charger hold is decided whether or not Wi-Fi is up, so a parked
  // Wi-Fi (D3) does not hide it and then oscillate (need -> join -> held).
  const auto power = hal::power::read();
  const bool lowOnBattery = power.battery_percent <= kVideoChargerHoldPercent &&
                            !hal::power::externalPowerPresent(power);
  if (next.route != Route::Hotspot) {
    if (lowOnBattery) next.videoHold = VideoHold::Charger;
    else if (!wifi) next.videoHold = VideoHold::Wifi;
  }
  next.wifi = wifi;
  const uint8_t packed = uint8_t(next.route) | (wifi ? 8u : 0u) | uint8_t(uint8_t(next.videoHold) << 4);
  if (UploadQueue* queue = readyQueue()) {
    queue->setVideosHeld(next.videoHold == VideoHold::Charger);
    queue->setPhoneRoute(next.route == Route::Phone);
    queue->setTestFixturesOnly(testBackendActive());
    // D3: videos never go over BLE, so waiting videos (signed in, not held
    // for the charger) keep Wi-Fi on while the phone carries everything else.
    static uint32_t lastNeedCheck = 0;
    const uint32_t now = millis();
    if (now - lastNeedCheck >= 1000u) {
      lastNeedCheck = now;
      // Latched for 2 min after the last runnable video, so retries and
      // cooldowns between chunks do not park and rejoin Wi-Fi each time.
      static uint32_t lastVideoWorkMs = 0;
      // Videos upload over HTTPS only: a plain-http (development) backend
      // cannot take them, so it never needs Wi-Fi for them.
      const bool httpsBackend = !strncmp(core::secrets::backendConfig().url, "https://", 8);
      if (accountLinked() && httpsBackend && queue->videoWorkWaiting()) lastVideoWorkMs = now ? now : 1u;   // 0 = never
      const bool videosWaiting = lastVideoWorkMs && now - lastVideoWorkMs < 120000u;
      const bool need = videosWaiting && !lowOnBattery && !video_hotspot::active();
      static int lastNeed = -1;
      if (int(need) != lastNeed) {
        lastNeed = int(need);
        Serial.printf("[uploads] video need=%u (waiting=%u low_battery=%u hotspot=%u)\n", need ? 1u : 0u,
                      videosWaiting ? 1u : 0u, lowOnBattery ? 1u : 0u, video_hotspot::active() ? 1u : 0u);
      }
      hal::wifi::setWifiNeeded(hal::wifi::WifiNeed::VideoUpload, need);
    }
  }
  if (s_routing.exchange(packed) != packed) {
    static const char* const routes[] = {"none", "wifi", "hotspot", "phone"};
    static const char* const holds[] = {"none", "wifi", "charger"};
    Serial.printf("[uploads] route=%s wifi=%u videoHold=%s\n", routes[uint8_t(next.route)], wifi ? 1u : 0u,
                  holds[uint8_t(next.videoHold)]);
  }
}

Routing routing() {
  const uint8_t packed = s_routing.load();
  Routing result;
  result.route = Route(packed & 7);
  result.wifi = (packed & 8) != 0;
  result.videoHold = VideoHold(packed >> 4);
  return result;
}

void tick() {
  // Nothing to sync to while signed out: don't scan, admit, or retry. Queued work
  // keeps its place and resumes (re-checked per item) once an account is linked.
  if (!accountLinked()) return;
  if (s_inited && !background_network::audioPriorityActive()) {
    s_queue.tick();
    // The uploader gets first admission. SD discovery runs on higher-priority
    // svc, so it must share periodic-work admission with HTTP as well as uploads.
    // Otherwise receipt scans can starve net_poll inside TLS until its watchdog
    // expires. Release local-work ownership before attempting upload admission.
    if(!s_queue.workerRunning()) {
      // One tick reads a few entries, but every path lookup walks a FAT directory:
      // ~200 photos and ~400 receipts made each tick hold the slot 1-3 s and take it
      // again at once, so net_poll (1 s retry) never ran the account check that
      // discovery itself waits for (COM35, 2026-12-03). After a tick that a peer
      // waited on, stand aside past that retry.
      static uint32_t yieldUntil=0;
      if(int32_t(millis()-yieldUntil)>=0) {
        background_network::PeriodicWork discovery;
        // svc re-enters every 250 ms; net_poll retries once a second. Let a
        // waiting HTTP worker in first or it never wins the slot.
        if(!background_network::PeriodicWork::waiterPending() && discovery.tryEnter(false,false)) {
          // Not behind the receipt move, which can take an hour: leftover records can
          // fill the table, and then no new video can start.
          s_queue.cleanVideoRecords(millis());
          if(!gallery_receipt::moveOlderReceipts(millis())) {
            media_upload_index::tick(s_queue);
            photo_upload_backlog::tick(s_queue);
            failed_media::tick(s_queue);
          }
          if(background_network::PeriodicWork::takeContention())yieldUntil=millis()+1500u;
        }
      }
      s_queue.tick();
    }
  }
}

// A development test backend (RAM override) must never receive this device's
// real media: only synthetic test-* fixtures run (UploadQueue::
// setTestFixturesOnly); the real media waits until the override is cleared.
static bool testBackendActive() {
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
  return core::secrets::devBackendOverrideActive();
#else
  return false;
#endif
}

bool hasWorkDue() {
  // Captive / degraded networks are not used for uploads (net_poll admission).
  return accountLinked() && s_inited.load() && services::net_poll::networkAdmitted() &&
         s_queue.hasWorkReady();
}

bool stepUpload() {
  if (!accountLinked() || !s_inited.load()) return false;
  return s_queue.stepUpload();
}

} }
