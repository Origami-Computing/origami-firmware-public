#include "services/uploads.h"
#include "core/secrets.h"
#include "services/video_upload_accounts.h"
#include "services/background_network.h"
#include "services/photo_upload_backlog.h"
#include "services/media_upload_index.h"
#include "hal/hal_sd.h"
#include "core/watchdog.h"
#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace services { namespace uploads {
namespace {
UploadQueue s_queue;
std::atomic<bool> s_inited{false};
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

void tick() {
  // Nothing to sync to while signed out: don't scan, admit, or retry. Queued work
  // keeps its place and resumes (re-checked per item) once an account is linked.
  if (!accountLinked()) return;
  if (s_inited && !background_network::audioPriorityActive()) {
    static uint32_t accountRevision=0;
    const uint32_t current=video_upload_accounts::revision();
    if(accountRevision!=current){accountRevision=current;s_queue.retryAccountWaits();}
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
          media_upload_index::tick(s_queue);
          photo_upload_backlog::tick(s_queue);
          if(background_network::PeriodicWork::takeContention())yieldUntil=millis()+1500u;
        }
      }
      s_queue.tick();
    }
  }
}

} }
