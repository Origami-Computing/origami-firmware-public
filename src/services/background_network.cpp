#include "hal/audio_retirement.h"
#include "hal/hal_sd.h"
#include "services/background_network.h"
#include "services/uploads.h"
#include "services/firmware_update.h"
#include "services/morning_quote.h"
#include "services/agent_coordination.h"
#include "services/net_poll.h"
#include "core/watchdog.h"
#include "core/memory.h"
#include "widgets/sync.h"
#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace services { namespace background_network {
bool PeriodicWork::hasMemoryReserve() {
    // TLS uses PSRAM, but lwIP packets, DMA and foreground capture need internal
    // memory. Measured staging churn reached <8 KB free / <1 KB contiguous.
    // Defer optional HTTP before consuming the foreground/reconnect reserve.
    const auto memory = core::memory::snapshot();
    return memory.dramFree >= 24u * 1024u && memory.dramLargest >= 12u * 1024u;
}
namespace {
bool uploadMemoryReserve() {
    if(PeriodicWork::hasMemoryReserve())return true;
    // UploadQ already owns a retained internal stack; TLS and its 1 KiB
    // transfer buffer use PSRAM. After exclusive handoff, accept fragmented
    // heaps with MORE total reserve (32 KiB) and a 10 KiB block. Camera churn
    // leaves a stable 12276-byte block, so the generic 12288-byte pre-worker
    // guard otherwise defers forever despite 39 KiB free. Other HTTP callers
    // keep the generic guard, including workers that still allocate a stack.
    const auto memory=core::memory::snapshot();
    return memory.dramFree>=32u*1024u && memory.dramLargest>=10u*1024u;
}
std::atomic<bool> periodicOwned{false}, periodicContended{false};
ServicePause s_peripheralPause;
uint32_t s_peripheralHolders = 0; // UI-task retained requests/reservations.
bool s_peripheralPending=false, s_peripheralWorkersRequested=false;
agent_coordination::TransportPause uploadAgentPause;
PeriodicWork uploadNetworkWork;
constexpr unsigned kBusy = 1, kPaused = 2;
std::atomic<unsigned> serviceState{0};
std::atomic<bool> pauseOwner{false};
std::atomic<bool> voicePriority{false}, uploadAcquiring{false};
std::atomic<bool> alertPriority{false};
void requestAudioPause() {
  if(auto* queue=uploads::readyQueue()) queue->requestStopForVoice();
  services::net_poll::requestStop();
  widgets::sync::requestPollingPause();
}
void resumeAudioIfIdle() {
  if(audioPriorityActive() || pauseOwner.load()) return;
  widgets::sync::resumePolling();
  services::net_poll::requestStart();
  if(auto* queue=uploads::readyQueue()) if(!queue->resumeWorker()) Serial.println("[queue] Failed to resume upload worker");
}
}

static std::atomic<bool> installWaiting{false};
void PeriodicWork::prioritizeInstall(bool wanted) { installWaiting.store(wanted); }
bool PeriodicWork::tryEnter(bool installWorker, bool network) {
    return tryEnterImpl(installWorker,network,false);
}
bool PeriodicWork::tryEnterImpl(bool installWorker, bool network, bool retainedUpload) {
    if(!installWorker && installWaiting.load())return false;
    if (entered_) return true;
    const auto reserved = [network,retainedUpload] { return !network || (retainedUpload ? uploadMemoryReserve() : hasMemoryReserve()); };
    if (audioPriorityActive() || !reserved() || pauseOwner.load()) return false;
    bool idle = false;
    entered_ = periodicOwned.compare_exchange_strong(idle, true);
    // Close the check/acquire race with a foreground request. Admission must
    // be rechecked before the caller allocates a worker or starts HTTP.
    if (entered_ && (audioPriorityActive() || !reserved() || pauseOwner.load())) {
        release();return false;
    }
    if (!entered_) periodicContended.store(true);
    return entered_;
}
bool PeriodicWork::shouldYield() { return installWaiting.load() || periodicContended.load() || !hasMemoryReserve(); }
bool PeriodicWork::yieldIfNeeded() {
    if (!entered_) return false;
    const bool contended = periodicContended.exchange(false);
    if (!installWaiting.load() && !contended && hasMemoryReserve()) return false;
    release();
    return true;
}
void PeriodicWork::release() {
    if (entered_) { entered_ = false; periodicOwned.store(false); }
}

ServiceWork::ServiceWork() {
    unsigned idle = 0;
    entered_ = serviceState.compare_exchange_strong(idle, kBusy);
}
ServiceWork::~ServiceWork() {
    if (entered_) serviceState.fetch_and(~kBusy);
}

ServicePause::Result ServicePause::pollAcquire() {
    if (held_) return Result::Acquired;
    if (!owned_) {
        bool available=false;
        if (!pauseOwner.compare_exchange_strong(available,true)) return Result::AlreadyOwned;
        owned_=true;
    }
    quote_=true;
    if (!morning_quote::pollPeripheralPause()) return Result::QuoteBusy;
    serviceState.fetch_or(kPaused);
    gate_=true;
    if ((serviceState.load() & kBusy) || firmware_update::noticeInFlight()) return Result::ServiceBusy;
    held_=true;
    return Result::Acquired;
}

ServicePause::Result ServicePause::acquire(uint32_t timeoutMs) {
    if (held_) return Result::Acquired;
    // Optional OTA metadata already in flight owns its TLS request until it
    // completes. Refuse a radio/peripheral handoff without blocking the UI.
    if (firmware_update::noticeInFlight()) return Result::ServiceBusy;
    bool available = false;
    if (!pauseOwner.compare_exchange_strong(available, true)) return Result::AlreadyOwned;
    owned_ = true;
    auto fail = [this](Result result) { release(); return result; };

    // Quote cancellation is serviced by svc_task: let it drain before closing
    // admission. Then wait out any iteration (including upload acquisition).
    core::watchdog::feed();
    if (!morning_quote::suspendForPeripheralIo(timeoutMs)) return fail(Result::QuoteBusy);
    quote_ = true;
    serviceState.fetch_or(kPaused);
    gate_ = true;
    const uint32_t started = millis();
    while (serviceState.load() & kBusy) {
        if (uint32_t(millis() - started) >= timeoutMs) return fail(Result::ServiceBusy);
        core::watchdog::feed();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    held_ = true;
    return Result::Acquired;
}

void ServicePause::release() {
    if (!owned_) return;
    if (quote_) morning_quote::resumeAfterPeripheralIo();
    if (gate_) serviceState.fetch_and(~kPaused);
    owned_ = held_ = quote_ = gate_ = false;
    pauseOwner.store(false);
}

RadioPause::Result RadioPause::acquire(uint32_t timeoutMs) {
    if (held_) return Result::Acquired;
    if (hal::audio::retirementPending()) return Result::PlaybackBusy;
    switch (service_.acquire(timeoutMs)) {
    case ServicePause::Result::AlreadyOwned: return Result::AlreadyOwned;
    case ServicePause::Result::QuoteBusy: return Result::QuoteBusy;
    case ServicePause::Result::ServiceBusy: return Result::ServiceBusy;
    case ServicePause::Result::Acquired: break;
    }
    auto fail = [this](Result result) { release(); return result; };
    core::watchdog::feed();
    if (!pauseWorkerForRadio(timeoutMs)) return fail(Result::UploadBusy);
    uploads_ = true;
    core::watchdog::feed();
    pollerRequested_ = true; // Even timeout leaves net_poll's stop request set.
    if (!services::net_poll::stop(timeoutMs)) return fail(Result::PollerBusy);
    core::watchdog::feed();
    if (!widgets::sync::suspendPolling(timeoutMs)) return fail(Result::WidgetBusy);
    widgets_ = true;
    core::watchdog::feed();
    if (!agent_.acquire(timeoutMs)) return fail(Result::AgentBusy);
    held_ = true;
    return Result::Acquired;
}

void RadioPause::release() {
    agent_.release();
    if (widgets_ && !audioPriorityActive()) widgets::sync::resumePolling();
    if (uploads_ || pollerRequested_) resumeAfterRadioPause();
    // Reopen admission only after restoring all consumer permissions.
    service_.release();
    held_ = uploads_ = pollerRequested_ = widgets_ = false;
}

const char* resultName(RadioPause::Result result) {
    switch (result) {
    case RadioPause::Result::Acquired: return "ready";
    case RadioPause::Result::PlaybackBusy: return "playback-retiring";
    case RadioPause::Result::AlreadyOwned: return "already-owned";
    case RadioPause::Result::QuoteBusy: return "quote";
    case RadioPause::Result::ServiceBusy: return "service";
    case RadioPause::Result::UploadBusy: return "upload";
    case RadioPause::Result::PollerBusy: return "net-poll";
    case RadioPause::Result::WidgetBusy: return "widget";
    case RadioPause::Result::AgentBusy: return "agent";
    }
    return "unknown";
}


bool acquireUploadNetwork(uint32_t timeoutMs) {
  struct Guard { Guard(){uploadAcquiring.store(true);} ~Guard(){uploadAcquiring.store(false);} } guard;
  if(audioPriorityActive() || installWaiting.load()) return false;
  if (services::agent_coordination::isSessionActive()) return false;
  // Preserve onboarding's bounded registration window under memory pressure.
  // Otherwise reclaim the idle Agent/poller/widget resources before checking
  // TLS headroom: their stacks can be the blocks needed by the upload worker.
  // Upload admission below still enforces its exclusive memory reserve.
  if (!PeriodicWork::hasMemoryReserve() &&
      services::net_poll::onboardingRegistrationPriority()) return false;
  if (!uploadAgentPause.acquire(timeoutMs)) return false;

  if (!services::net_poll::stop(timeoutMs)) {
    services::net_poll::requestStart();
    uploadAgentPause.release();
    return false;
  }
  if (!widgets::sync::suspendPolling(timeoutMs)) {
    services::net_poll::requestStart();
    uploadAgentPause.release();
    return false;
  }

  if(audioPriorityActive()){uploadAgentPause.release();return false;}
  // Pausing widget_poll releases HTTP but retains its 10 KiB internal stack.
  // Camera/Wi-Fi churn can leave the unchanged 24/12 KiB reserve unattainable.
  // Retire that idle owner before evaluating the upload-specific reserve.
  if(!uploadMemoryReserve()) {
    const auto before=core::memory::snapshot();
    const bool reclaimed=widgets::sync::reclaimPollingStack(timeoutMs);
    const auto after=core::memory::snapshot();
    Serial.printf("[queue] Widget stack handoff: retired=%u free=%u->%u largest=%u->%u\n",
                  (unsigned)reclaimed,(unsigned)before.dramFree,(unsigned)after.dramFree,
                  (unsigned)before.dramLargest,(unsigned)after.dramLargest);
    if(!reclaimed) {
      widgets::sync::resumePolling();services::net_poll::requestStart();uploadAgentPause.release();return false;
    }
  }
  // Settings OTA notices use the same nonblocking HTTP admission before their
  // worker stack is allocated. Stopping periodic workers alone does not exclude
  // an already admitted notice.
  if (!uploadNetworkWork.tryEnterImpl(false,true,true)) {
    const auto memory = core::memory::snapshot();
    Serial.printf("[queue] Admission deferred: dramFree=%u dramLargest=%u reserve=%u owned=%u paused=%u audio=%u install=%u\n",
                  (unsigned)memory.dramFree, (unsigned)memory.dramLargest,
                  (unsigned)uploadMemoryReserve(), (unsigned)periodicOwned.load(),
                  (unsigned)pauseOwner.load(), (unsigned)audioPriorityActive(), (unsigned)installWaiting.load());
    widgets::sync::resumePolling();
    services::net_poll::requestStart();
    uploadAgentPause.release();
    return false;
  }
  Serial.println("[queue] Exclusive network slot acquired");
  return true;
}

void releaseUploadNetwork() {
  uploadNetworkWork.release();
  if(!audioPriorityActive()) widgets::sync::resumePolling();
  // The callback runs on uploadq, whose stack may occupy the only block large
  // enough for net_poll. Restart from the service tick after uploadq deletes.
  if(!audioPriorityActive()) services::net_poll::requestStart();
  uploadAgentPause.release();
  Serial.println("[queue] Exclusive network slot released");
}

void tick() {
  if(audioPriorityActive()) return;
  auto* queue = uploads::readyQueue();
  if(!queue || !queue->workerRunning())widgets::sync::restartPollingIfRequested();
  if ((!queue || !queue->workerRunning()) && services::net_poll::startRequested()) {
    Serial.println("[queue] net_poll restarted after upload worker exit");
  }
}

bool pauseWorkerForRadio(uint32_t timeoutMs) {
  auto* queue = uploads::readyQueue();
  return !queue || queue->stopWorkerForVoice(timeoutMs);
}

void resumeAfterRadioPause() {
  if(audioPriorityActive()) return;
  services::net_poll::requestStart();
  if (auto* queue = uploads::readyQueue()) (void)queue->resumeWorker();
}

bool voicePriorityActive() { return voicePriority.load(); }
bool audioPriorityActive() { return voicePriority.load() || alertPriority.load(); }
void suspendForAlertAudio() {
  alertPriority.store(true);
  requestAudioPause();
}
void resumeAfterAlertAudio() {
  if(!alertPriority.exchange(false)) return;
  resumeAudioIfIdle();
}
AudioSuspension suspendForKamiVoice(uint32_t) {
  if (hal::audio::retirementPending()) return {false, AudioSuspension::Poller::NotRequested};
  voicePriority.store(true);
  requestAudioPause();
  Serial.println("[queue] Voice priority requested; capture can start locally");
  return {true,AudioSuspension::Poller::StopPending};
}
bool kamiVoiceNetworkReady() {
  if(!voicePriority.load()) return !services::net_poll::onboardingRegistrationPriority();
  widgets::sync::requestPollingPause();
  auto* queue=uploads::readyQueue();
  return !firmware_update::noticeInFlight() && !uploadAcquiring.load() && (!queue || !queue->workerRunning()) &&
      !services::net_poll::running() && widgets::sync::pollingPaused();
}
void resumeAfterKamiVoice() {
  voicePriority.store(false);
  resumeAudioIfIdle();
}

AudioSuspension suspendForMusicAudio(uint32_t timeoutMs) {
  if (hal::audio::retirementPending()) return {false, AudioSuspension::Poller::NotRequested};
  auto* queue = uploads::readyQueue();
  if (!queue) return {true, AudioSuspension::Poller::NotRequested};
  if (!queue->stopWorkerForVoice(timeoutMs)) return {false, AudioSuspension::Poller::NotRequested};
  const bool pollerStopped = services::net_poll::stop(timeoutMs);
  Serial.println("[queue] Worker stopped for Music audio");
  return {true, pollerStopped ? AudioSuspension::Poller::Stopped : AudioSuspension::Poller::StopPending};
}

void resumeAfterMusicAudio() {
  if(audioPriorityActive()) return;
  services::net_poll::requestStart();
  auto* queue = uploads::readyQueue();
  if (!queue) return;
  if (!queue->resumeWorker()) {
    Serial.println("[queue] Failed to resume upload worker after Music");
  }
}

bool suspendForPeripheralIo(uint32_t timeoutMs) {
  if (hal::audio::retirementPending()) return false;
  if (s_peripheralHolders) {
    if (s_peripheralPending) return false;
    ++s_peripheralHolders; return true;
  }
  if (s_peripheralPause.acquire(timeoutMs) != background_network::ServicePause::Result::Acquired)
    return false;
  // Admission is closed before observing queue readiness. No SD-backed queue
  // needs initialization merely to reserve a camera/radio preview.
  auto* queue = uploads::readyQueue();
  if (queue && !queue->stopWorkerForVoice(timeoutMs)) {
    s_peripheralPause.release();
    return false;
  }
  // Let one in-flight 5-second HTTP request finish and release its resources.
  if (!services::net_poll::stop(timeoutMs + 2000u)) {
    services::net_poll::requestStart();
    if (queue) (void)queue->resumeWorker();
    Serial.println("[queue] Peripheral I/O pause timed out stopping net_poll");
    s_peripheralPause.release();
    return false;
  }
  if (!widgets::sync::suspendPolling(timeoutMs)) {
    services::net_poll::requestStart();
    if (queue) (void)queue->resumeWorker();
    Serial.println("[queue] Peripheral I/O pause timed out stopping widget_poll");
    s_peripheralPause.release();
    return false;
  }
  s_peripheralHolders = 1;
  Serial.println("[queue] Background I/O stopped for peripheral");
  return true;
}

void requestPeripheralIo() {
  if (s_peripheralHolders++) return;
  s_peripheralPending=true;
  s_peripheralWorkersRequested=false;
}

bool peripheralIoReady() {
  if (!s_peripheralHolders) return false;
  if (!s_peripheralPending) return true;
  if (hal::audio::retirementPending()) return false;
  if (s_peripheralPause.pollAcquire()!=ServicePause::Result::Acquired) return false;
  // Keep cancellation asserted across UI ticks instead of timing out and
  // restarting the same transfer while the user is waiting for a preview.
  requestAudioPause();
  s_peripheralWorkersRequested=true;
  auto* queue=uploads::readyQueue();
  if (uploadAcquiring.load() || (queue && queue->workerRunning()) ||
      services::net_poll::running() || !widgets::sync::pollingPaused() ||
      periodicOwned.load()) return false;
  s_peripheralPending=false;
  return true;
}

void resumeAfterPeripheralIo() {
  if (!s_peripheralHolders || --s_peripheralHolders) return;
  const bool restoreWorkers=!s_peripheralPending || s_peripheralWorkersRequested;
  s_peripheralPending=s_peripheralWorkersRequested=false;
  if (!restoreWorkers) {s_peripheralPause.release();return;}
  if(audioPriorityActive()) { s_peripheralPause.release(); return; }
  widgets::sync::resumePolling();
  services::net_poll::requestStart();
  auto* queue=uploads::readyQueue();
  if (queue && !queue->resumeWorker()) {
    Serial.println("[queue] Failed to resume worker after peripheral I/O");
  }
  s_peripheralPause.release();
}
} }
