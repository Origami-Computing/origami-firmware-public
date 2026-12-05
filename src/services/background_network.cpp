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
// A freed 10 KiB task stack (widget_poll's, which upload admission reclaims)
// reports 10,228 usable bytes: the heap header comes out of the block. A
// 10,240-byte minimum therefore never accepted the very block reclaim frees,
// and uploads deferred forever ("retired=1 ... largest=10228->10228").
constexpr size_t kReclaimedStackBlock = 10u * 1024u - 64u;
// Upload reserve, from internal-allocation traces of photo and video uploads
// on an N16R8 (COM20, 2026-12-04): UploadQ runs on the static network stack
// and TLS/transfer buffers are in PSRAM, so its largest internal allocation is
// the AES-DMA bounce buffer for PSRAM data, which IDF caps at 1,600 B per
// chunk regardless of file size; everything else was <=248 B. Peak extra
// internal RAM held across a window was 1,872 B, freed before the next file.
// 4 KiB keeps 2.5x that ceiling without tracking whichever block camera/Wi-Fi
// churn last left (12,276 then 10,228 B); 32 KiB free keeps the foreground and
// reconnect headroom the generic 24 KiB guard protects, plus the upload's use.
constexpr size_t kUploadFreeReserve = 32u * 1024u;
constexpr size_t kUploadLargestBlock = 4u * 1024u;
bool uploadMemoryReserve() {
    if(PeriodicWork::hasMemoryReserve())return true;
    const auto memory=core::memory::snapshot();
    return memory.dramFree>=kUploadFreeReserve && memory.dramLargest>=kUploadLargestBlock;
}
// Read-only: could the upload reserve be met after retiring an idle widget
// poller? Its stack returns as one block of about 10 KiB, larger than the
// block floor, so only the total is projected. Checked before any handoff so a
// persistent shortage stops nothing (each stop/restart re-fragments the heap).
bool uploadReserveReachable() {
    if(uploadMemoryReserve())return true;
    const size_t reclaimable=widgets::sync::reclaimablePollingStackBytes();
    const auto memory=core::memory::snapshot();
    return reclaimable>=kUploadLargestBlock && memory.dramFree+reclaimable>=kUploadFreeReserve;
}
std::atomic<bool> periodicOwned{false}, periodicContended{false};
ServicePause s_peripheralPause;
uint32_t s_peripheralHolders = 0; // UI-task retained requests/reservations.
bool s_peripheralPending=false, s_peripheralWorkersRequested=false;
uint8_t s_lastPeripheralPause=0xff; // dev diagnostics: last ServicePause::Result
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
static std::atomic<uintptr_t> s_periodicCaller{0}; // dev diagnostics: who holds the slot
bool PeriodicWork::tryEnter(bool installWorker, bool network) {
    const bool ok=tryEnterImpl(installWorker,network,Reserve::Generic);
    if(ok)s_periodicCaller.store((uintptr_t)__builtin_return_address(0));
    return ok;
}
bool PeriodicWork::tryEnterRetainedStack() {
    const bool ok=tryEnterImpl(false,true,Reserve::RetainedStack);
    if(ok)s_periodicCaller.store((uintptr_t)__builtin_return_address(0));
    return ok;
}
bool PeriodicWork::retainedStackReserve() {
    if (hasMemoryReserve()) return true;
    // Like uploadMemoryReserve(): a running net_poll already owns its stack
    // (the shared static network slot) and its TLS buffers are in PSRAM.
    // Fragmentation can leave the largest internal block just under 12 KiB
    // indefinitely (10,228 B with 28 KiB free), which stopped heartbeats,
    // account and automation polls. Keep the generic total and the same
    // block floor uploads use, which device TLS has been proven at.
    const auto memory = core::memory::snapshot();
    return memory.dramFree >= 24u * 1024u && memory.dramLargest >= kReclaimedStackBlock;
}
bool PeriodicWork::hasReserve() const {
    switch (reserve_) {
    case Reserve::RetainedStack: return retainedStackReserve();
    case Reserve::Upload: return uploadMemoryReserve();
    case Reserve::Generic: break;
    }
    return hasMemoryReserve();
}
bool PeriodicWork::tryEnterImpl(bool installWorker, bool network, Reserve reserve) {
    if(!installWorker && installWaiting.load())return false;
    if (entered_) return true;
    reserve_ = reserve;
    const auto reserved = [this,network] { return !network || hasReserve(); };
    if (audioPriorityActive() || !reserved() || pauseOwner.load()) return false;
    bool idle = false;
    entered_ = periodicOwned.compare_exchange_strong(idle, true);
    // Close the check/acquire race with a foreground request. Admission must
    // be rechecked before the caller allocates a worker or starts HTTP.
    if (entered_ && (audioPriorityActive() || !reserved() || pauseOwner.load())) {
        release();return false;
    }
    // Contention means "someone failed to enter since this owner entered".
    // A waiter that gets in has been served; a stale flag would make it yield
    // at its first boundary (net_poll never reached its heartbeat).
    if (!entered_) periodicContended.store(true);
    else periodicContended.store(false);
    return entered_;
}
bool PeriodicWork::waiterPending() { return periodicContended.load(); }
bool PeriodicWork::shouldYield() { return installWaiting.load() || periodicContended.load() || !hasMemoryReserve(); }
bool PeriodicWork::shouldYieldRetainedStack() { return installWaiting.load() || periodicContended.load() || !retainedStackReserve(); }
bool PeriodicWork::takeContention() { return periodicContended.exchange(false); }
bool PeriodicWork::yieldIfNeeded() {
    if (!entered_) return false;
    const bool contended = periodicContended.exchange(false);
    if (!installWaiting.load() && !contended && hasReserve()) return false;
    release();
    return true;
}
AdmissionState admissionState() {
    return {periodicOwned.load(),pauseOwner.load(),audioPriorityActive(),installWaiting.load(),
            PeriodicWork::hasMemoryReserve(),(unsigned)s_peripheralHolders};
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


UploadQueue::NetworkAdmission acquireUploadNetwork(uint32_t timeoutMs) {
  using Admission = UploadQueue::NetworkAdmission;
  struct Guard { Guard(){uploadAcquiring.store(true);} ~Guard(){uploadAcquiring.store(false);} } guard;
  if(audioPriorityActive() || installWaiting.load()) return Admission::Busy;
  if (services::agent_coordination::isSessionActive()) return Admission::Busy;
  // A camera/radio pause waits for this svc iteration to end. Each step below
  // may block for timeoutMs, so give way between steps instead of holding the
  // iteration for their sum (a phone visit gave up waiting).
  const auto pauseWaiting=[]{ return (serviceState.load() & kPaused) != 0; };
  if (pauseWaiting()) return Admission::Busy;
  // Preserve onboarding's bounded registration window under memory pressure.
  // Otherwise reclaim the idle Agent/poller/widget resources before checking
  // TLS headroom: their stacks can be the blocks needed by the upload worker.
  // Upload admission below still enforces its exclusive memory reserve.
  if (!PeriodicWork::hasMemoryReserve() &&
      services::net_poll::onboardingRegistrationPriority()) return Admission::Busy;
  if (!uploadReserveReachable()) {
    const auto memory = core::memory::snapshot();
    Serial.printf("[queue] Upload reserve unreachable: dramFree=%u dramLargest=%u reclaimable=%u\n",
                  (unsigned)memory.dramFree, (unsigned)memory.dramLargest,
                  (unsigned)widgets::sync::reclaimablePollingStackBytes());
    return Admission::LowMemory;
  }
  if (!uploadAgentPause.acquire(timeoutMs)) return Admission::Busy;
  if (pauseWaiting()) { uploadAgentPause.release(); return Admission::Busy; }

  if (!services::net_poll::stop(timeoutMs) || pauseWaiting()) {
    services::net_poll::requestStart();
    uploadAgentPause.release();
    return Admission::Busy;
  }
  if (!widgets::sync::suspendPolling(timeoutMs) || pauseWaiting()) {
    widgets::sync::resumePolling();
    services::net_poll::requestStart();
    uploadAgentPause.release();
    return Admission::Busy;
  }

  if(audioPriorityActive()){uploadAgentPause.release();return Admission::Busy;}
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
    if(!reclaimed || pauseWaiting()) {
      widgets::sync::resumePolling();services::net_poll::requestStart();uploadAgentPause.release();return Admission::Busy;
    }
  }
  // Settings OTA notices use the same nonblocking HTTP admission before their
  // worker stack is allocated. Stopping periodic workers alone does not exclude
  // an already admitted notice.
  if (!uploadNetworkWork.tryEnterImpl(false,true,PeriodicWork::Reserve::Upload)) {
    const auto memory = core::memory::snapshot();
    Serial.printf("[queue] Admission deferred: dramFree=%u dramLargest=%u reserve=%u owned=%u paused=%u audio=%u install=%u\n",
                  (unsigned)memory.dramFree, (unsigned)memory.dramLargest,
                  (unsigned)uploadMemoryReserve(), (unsigned)periodicOwned.load(),
                  (unsigned)pauseOwner.load(), (unsigned)audioPriorityActive(), (unsigned)installWaiting.load());
    const bool memoryShort = !uploadMemoryReserve();
    widgets::sync::resumePolling();
    services::net_poll::requestStart();
    uploadAgentPause.release();
    return memoryShort ? Admission::LowMemory : Admission::Busy;
  }
  s_periodicCaller.store(1); // upload worker
  Serial.println("[queue] Exclusive network slot acquired");
  return Admission::Acquired;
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
  s_lastPeripheralPause=(uint8_t)s_peripheralPause.pollAcquire();
  if (s_lastPeripheralPause!=(uint8_t)ServicePause::Result::Acquired) return false;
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

void printPeriodicBlockers() {
  const auto memory=core::memory::snapshot();
  Serial.printf("[bg-net] periodic caller=0x%08x owned=%u contended=%u install=%u audio=%u pause_owner=%u svc=0x%x generic=%u retained=%u free=%u largest=%u\n",
    (unsigned)s_periodicCaller.load(),(unsigned)periodicOwned.load(),(unsigned)periodicContended.load(),(unsigned)installWaiting.load(),
    (unsigned)audioPriorityActive(),(unsigned)pauseOwner.load(),(unsigned)serviceState.load(),
    (unsigned)PeriodicWork::hasMemoryReserve(),(unsigned)PeriodicWork::retainedStackReserve(),
    (unsigned)memory.dramFree,(unsigned)memory.dramLargest);
}

void printPeripheralBlockers() {
  auto* queue=uploads::readyQueue();
  auto* q2=uploads::readyQueue();(void)q2;
  Serial.printf("[bg-net] blockers pause=%u svc=0x%x holders=%u pending=%u audio=%u upload_acq=%u upload_worker=%u net_poll=%u widgets=%u periodic=%u\n",
    (unsigned)s_lastPeripheralPause,(unsigned)serviceState.load(),(unsigned)s_peripheralHolders,(unsigned)s_peripheralPending,(unsigned)hal::audio::retirementPending(),
    (unsigned)uploadAcquiring.load(),(unsigned)(queue&&queue->workerRunning()),(unsigned)services::net_poll::running(),
    (unsigned)!widgets::sync::pollingPaused(),(unsigned)periodicOwned.load());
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
