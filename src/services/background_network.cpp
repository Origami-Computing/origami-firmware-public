#include "hal/audio_retirement.h"
#include "hal/hal_sd.h"
#include "services/background_network.h"
#include "services/uploads.h"
#include "services/firmware_update.h"
#include "services/morning_quote.h"
#include "services/agent_coordination.h"
#include "services/net_actor.h"
#include "services/net_poll.h"
#include "core/watchdog.h"
#include "core/memory.h"
#include "widgets/sync.h"
#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace services { namespace background_network {

namespace {
// Empirically backed ESP32-S3 hardware AES + Wi-Fi TX DMA safety floor.
// Hardware AES requires transient DMA-capable scratch (up to 2 x 1600 B +
// descriptors) for PSRAM-backed TLS records; matches video_upload_transfer.cpp.
// Replaces the retired 24 KiB / 12 KiB DRAM PeriodicWork gate and 32 KiB / 4 KiB
// uploadMemoryReserve + widget_poll stack-reclaim dance under static net_task.
constexpr size_t kTlsDmaFreeFloor    = 6u * 1024u;
constexpr size_t kTlsDmaLargestFloor = 2u * 1024u;
}  // namespace

bool PeriodicWork::hasTlsDmaFloor() {
    const auto memory = core::memory::snapshot();
    return memory.dmaFree >= kTlsDmaFreeFloor && memory.dmaLargest >= kTlsDmaLargestFloor;
}

namespace {

std::atomic<bool> periodicOwned{false}, periodicContended{false};
std::atomic<bool> installWaiting{false};
std::atomic<uintptr_t> s_periodicCaller{0};

ServicePause s_peripheralPause;
uint32_t s_peripheralHolders = 0;
bool s_peripheralPending = false, s_peripheralWorkersRequested = false;
uint8_t s_lastPeripheralPause = 0xff;

agent_coordination::TransportPause uploadAgentPause;
PeriodicWork uploadNetworkWork;

constexpr unsigned kBusy = 1, kPaused = 2;
std::atomic<unsigned> serviceState{0};
std::atomic<bool> pauseOwner{false};
std::atomic<bool> voicePriority{false};
std::atomic<bool> alertPriority{false};
std::atomic<bool> musicPaused{false};
std::atomic<bool> uploadAcquiring{false};

void syncActorPauseState() {
    const bool shouldPause = pauseOwner.load() || voicePriority.load() ||
                             alertPriority.load() || musicPaused.load() ||
                             s_peripheralHolders > 0;
    services::net_actor::setBackgroundPaused(shouldPause);
}

void requestAudioPause() {
    syncActorPauseState();
    if (auto* queue = uploads::readyQueue()) queue->requestStopForVoice();
    services::net_poll::requestStop();
    widgets::sync::requestPollingPause();
}

void resumeAudioIfIdle() {
    syncActorPauseState();
    if (audioPriorityActive() || pauseOwner.load() || musicPaused.load() || s_peripheralHolders > 0) return;
    widgets::sync::resumePolling();
    services::net_poll::requestStart();
    if (auto* queue = uploads::readyQueue()) {
        if (!queue->resumeWorker()) Serial.println("[queue] Failed to resume upload worker");
    }
    services::net_actor::wake();
}
}  // namespace

void PeriodicWork::prioritizeInstall(bool wanted) { installWaiting.store(wanted); }

bool PeriodicWork::tryEnter(bool installWorker, bool network) {
    if (!installWorker && installWaiting.load()) return false;
    if (entered_) return true;
    network_ = network;
    const auto reserved = [network] { return !network || hasTlsDmaFloor(); };
    if (audioPriorityActive() || !reserved() || pauseOwner.load()) return false;
    bool idle = false;
    entered_ = periodicOwned.compare_exchange_strong(idle, true);
    if (entered_ && (audioPriorityActive() || !reserved() || pauseOwner.load())) {
        release();
        return false;
    }
    if (!entered_) periodicContended.store(true);
    else {
        periodicContended.store(false);
        s_periodicCaller.store((uintptr_t)__builtin_return_address(0));
    }
    return entered_;
}

bool PeriodicWork::waiterPending() { return periodicContended.load(); }
bool PeriodicWork::shouldYield() { return installWaiting.load() || periodicContended.load() || !hasTlsDmaFloor(); }
bool PeriodicWork::takeContention() { return periodicContended.exchange(false); }

bool PeriodicWork::yieldIfNeeded() {
    if (!entered_) return false;
    const bool contended = periodicContended.exchange(false);
    if (!installWaiting.load() && !contended && (!network_ || hasTlsDmaFloor())) return false;
    release();
    return true;
}

AdmissionState admissionState() {
    return {periodicOwned.load(), pauseOwner.load(), audioPriorityActive(), installWaiting.load(),
            PeriodicWork::hasTlsDmaFloor(), (unsigned)s_peripheralHolders};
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
        bool available = false;
        if (!pauseOwner.compare_exchange_strong(available, true)) return Result::AlreadyOwned;
        owned_ = true;
        syncActorPauseState();
    }
    quote_ = true;
    if (!morning_quote::pollPeripheralPause()) {
        services::net_actor::wake();
        return Result::QuoteBusy;
    }
    serviceState.fetch_or(kPaused);
    gate_ = true;
    if ((serviceState.load() & kBusy) || firmware_update::noticeInFlight()) {
        services::net_actor::wake();
        return Result::ServiceBusy;
    }
    held_ = true;
    return Result::Acquired;
}

ServicePause::Result ServicePause::acquire(uint32_t timeoutMs) {
    if (held_) return Result::Acquired;
    if (firmware_update::noticeInFlight()) return Result::ServiceBusy;
    bool available = false;
    if (!pauseOwner.compare_exchange_strong(available, true)) return Result::AlreadyOwned;
    owned_ = true;
    syncActorPauseState();
    auto fail = [this](Result result) { release(); return result; };

    core::watchdog::feed();
    services::net_actor::wake();
    if (!morning_quote::suspendForPeripheralIo(timeoutMs)) return fail(Result::QuoteBusy);
    quote_ = true;
    serviceState.fetch_or(kPaused);
    gate_ = true;
    const uint32_t started = millis();
    while (serviceState.load() & kBusy) {
        if (uint32_t(millis() - started) >= timeoutMs) return fail(Result::ServiceBusy);
        core::watchdog::feed();
        services::net_actor::wake();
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
    syncActorPauseState();
}

RadioPause::Result RadioPause::acquire(uint32_t timeoutMs) {
    if (held_) return Result::Acquired;
    if (hal::audio::retirementPending()) return Result::PlaybackBusy;
    switch (service_.acquire(timeoutMs)) {
    case ServicePause::Result::AlreadyOwned: return Result::AlreadyOwned;
    case ServicePause::Result::QuoteBusy:    return Result::QuoteBusy;
    case ServicePause::Result::ServiceBusy:  return Result::ServiceBusy;
    case ServicePause::Result::Acquired:     break;
    }
    auto fail = [this](Result result) { release(); return result; };
    core::watchdog::feed();
    if (!pauseWorkerForRadio(timeoutMs)) return fail(Result::UploadBusy);
    uploads_ = true;
    core::watchdog::feed();
    pollerRequested_ = true;
    if (!services::net_poll::stop(timeoutMs)) return fail(Result::PollerBusy);
    core::watchdog::feed();
    if (!widgets::sync::suspendPolling(timeoutMs)) return fail(Result::WidgetBusy);
    widgets_ = true;
    core::watchdog::feed();
    if (!services::net_actor::waitBackgroundQuiesced(timeoutMs)) return fail(Result::PollerBusy);
    core::watchdog::feed();
    if (!agent_.acquire(timeoutMs)) return fail(Result::AgentBusy);
    held_ = true;
    return Result::Acquired;
}

void RadioPause::release() {
    agent_.release();
    if (widgets_ && !audioPriorityActive()) widgets::sync::resumePolling();
    if (uploads_ || pollerRequested_) resumeAfterRadioPause();
    service_.release();
    held_ = uploads_ = pollerRequested_ = widgets_ = false;
    syncActorPauseState();
}

const char* resultName(RadioPause::Result result) {
    switch (result) {
    case RadioPause::Result::Acquired:     return "ready";
    case RadioPause::Result::PlaybackBusy: return "playback-retiring";
    case RadioPause::Result::AlreadyOwned: return "already-owned";
    case RadioPause::Result::QuoteBusy:    return "quote";
    case RadioPause::Result::ServiceBusy:  return "service";
    case RadioPause::Result::UploadBusy:   return "upload";
    case RadioPause::Result::PollerBusy:   return "net-poll";
    case RadioPause::Result::WidgetBusy:   return "widget";
    case RadioPause::Result::AgentBusy:    return "agent";
    }
    return "unknown";
}

UploadQueue::NetworkAdmission acquireUploadNetwork(uint32_t timeoutMs) {
    using Admission = UploadQueue::NetworkAdmission;
    struct Guard { Guard() { uploadAcquiring.store(true); } ~Guard() { uploadAcquiring.store(false); } } guard;
    if (audioPriorityActive() || installWaiting.load()) return Admission::Busy;
    if (services::agent_coordination::isSessionActive()) return Admission::Busy;
    const auto pauseWaiting = [] { return (serviceState.load() & kPaused) != 0 || pauseOwner.load(); };
    if (pauseWaiting()) return Admission::Busy;
    if (services::net_poll::onboardingRegistrationPriority()) return Admission::Busy;
    if (!PeriodicWork::hasTlsDmaFloor()) {
        const auto memory = core::memory::snapshot();
        Serial.printf("[queue] Upload deferred below TLS DMA floor: dmaFree=%u dmaLargest=%u\n",
                      (unsigned)memory.dmaFree, (unsigned)memory.dmaLargest);
        return Admission::LowMemory;
    }
    // Single-actor net_task serialization: net_poll and widgets::sync cannot run
    // concurrently with this upload step; only the idle Agent WS socket needs a
    // synchronous inline TransportPause disconnect so TLS has full DMA headroom.
    if (!uploadAgentPause.acquire(timeoutMs)) return Admission::Busy;
    if (pauseWaiting() || audioPriorityActive()) {
        uploadAgentPause.release();
        return Admission::Busy;
    }
    if (!uploadNetworkWork.tryEnter(false, true)) {
        const bool memoryShort = !PeriodicWork::hasTlsDmaFloor();
        uploadAgentPause.release();
        return memoryShort ? Admission::LowMemory : Admission::Busy;
    }
    s_periodicCaller.store(1);
    return Admission::Acquired;
}

void releaseUploadNetwork() {
    uploadNetworkWork.release();
    uploadAgentPause.release();
}

void tick() {
    if (audioPriorityActive() || pauseOwner.load()) return;
    auto* queue = uploads::readyQueue();
    if (!queue || !queue->workerRunning()) {
        (void)services::net_poll::startRequested();
    }
}

bool pauseWorkerForRadio(uint32_t timeoutMs) {
    auto* queue = uploads::readyQueue();
    return !queue || queue->stopWorkerForVoice(timeoutMs);
}

void resumeAfterRadioPause() {
    if (audioPriorityActive()) return;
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
    if (!alertPriority.exchange(false)) return;
    resumeAudioIfIdle();
}

AudioSuspension suspendForKamiVoice(uint32_t) {
    if (hal::audio::retirementPending()) return {false, AudioSuspension::Poller::NotRequested};
    voicePriority.store(true);
    requestAudioPause();
    Serial.println("[queue] Voice priority requested; capture can start locally");
    return {true, services::net_actor::backgroundBusy()
                      ? AudioSuspension::Poller::StopPending
                      : AudioSuspension::Poller::Stopped};
}

bool kamiVoiceNetworkReady() {
    if (!voicePriority.load()) return !services::net_poll::onboardingRegistrationPriority();
    widgets::sync::requestPollingPause();
    auto* queue = uploads::readyQueue();
    return !firmware_update::noticeInFlight() && !uploadAcquiring.load() &&
           (!queue || !queue->workerRunning()) &&
           !services::net_poll::running() && widgets::sync::pollingPaused() &&
           !services::net_actor::backgroundBusy();
}

void resumeAfterKamiVoice() {
    voicePriority.store(false);
    resumeAudioIfIdle();
}

AudioSuspension suspendForMusicAudio(uint32_t timeoutMs) {
    if (hal::audio::retirementPending()) return {false, AudioSuspension::Poller::NotRequested};
    musicPaused.store(true);
    syncActorPauseState();
    auto* queue = uploads::readyQueue();
    if (!queue) {
        const bool stopped = services::net_poll::stop(timeoutMs) &&
                             services::net_actor::waitBackgroundQuiesced(timeoutMs);
        return {true, stopped ? AudioSuspension::Poller::Stopped : AudioSuspension::Poller::StopPending};
    }
    if (!queue->stopWorkerForVoice(timeoutMs)) {
        musicPaused.store(false);
        syncActorPauseState();
        return {false, AudioSuspension::Poller::NotRequested};
    }
    const bool pollerStopped = services::net_poll::stop(timeoutMs) &&
                               services::net_actor::waitBackgroundQuiesced(timeoutMs);
    Serial.println("[queue] Background paused for Music audio");
    return {true, pollerStopped ? AudioSuspension::Poller::Stopped : AudioSuspension::Poller::StopPending};
}

void resumeAfterMusicAudio() {
    musicPaused.store(false);
    syncActorPauseState();
    if (audioPriorityActive() || pauseOwner.load() || s_peripheralHolders > 0) return;
    services::net_poll::requestStart();
    auto* queue = uploads::readyQueue();
    if (queue && !queue->resumeWorker()) {
        Serial.println("[queue] Failed to resume upload worker after Music");
    }
    services::net_actor::wake();
}

bool suspendForPeripheralIo(uint32_t timeoutMs) {
    if (hal::audio::retirementPending()) return false;
    if (s_peripheralHolders) {
        if (s_peripheralPending) return false;
        ++s_peripheralHolders;
        return true;
    }
    if (s_peripheralPause.acquire(timeoutMs) != ServicePause::Result::Acquired)
        return false;
    auto* queue = uploads::readyQueue();
    if (queue && !queue->stopWorkerForVoice(timeoutMs)) {
        s_peripheralPause.release();
        return false;
    }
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
    if (!services::net_actor::waitBackgroundQuiesced(timeoutMs)) {
        widgets::sync::resumePolling();
        services::net_poll::requestStart();
        if (queue) (void)queue->resumeWorker();
        Serial.println("[queue] Peripheral I/O pause timed out quiescing net_task");
        s_peripheralPause.release();
        return false;
    }
    s_peripheralHolders = 1;
    syncActorPauseState();
    Serial.println("[queue] Background I/O stopped for peripheral");
    return true;
}

void requestPeripheralIo() {
    if (s_peripheralHolders++) return;
    s_peripheralPending = true;
    s_peripheralWorkersRequested = false;
    syncActorPauseState();
}

bool peripheralIoReady() {
    if (!s_peripheralHolders) return false;
    if (!s_peripheralPending) return true;
    if (hal::audio::retirementPending()) return false;
    s_lastPeripheralPause = (uint8_t)s_peripheralPause.pollAcquire();
    if (s_lastPeripheralPause != (uint8_t)ServicePause::Result::Acquired) return false;
    requestAudioPause();
    s_peripheralWorkersRequested = true;
    auto* queue = uploads::readyQueue();
    if (uploadAcquiring.load() || (queue && queue->workerRunning()) ||
        services::net_poll::running() || !widgets::sync::pollingPaused() ||
        periodicOwned.load() || services::net_actor::backgroundBusy()) return false;
    s_peripheralPending = false;
    return true;
}

void printPeriodicBlockers() {
    const auto memory = core::memory::snapshot();
    Serial.printf("[bg-net] periodic caller=0x%08x owned=%u contended=%u install=%u audio=%u pause_owner=%u svc=0x%x dma_floor=%u dma_free=%u dma_largest=%u dram_free=%u dram_largest=%u\n",
                  (unsigned)s_periodicCaller.load(), (unsigned)periodicOwned.load(),
                  (unsigned)periodicContended.load(), (unsigned)installWaiting.load(),
                  (unsigned)audioPriorityActive(), (unsigned)pauseOwner.load(),
                  (unsigned)serviceState.load(), (unsigned)PeriodicWork::hasTlsDmaFloor(),
                  (unsigned)memory.dmaFree, (unsigned)memory.dmaLargest,
                  (unsigned)memory.dramFree, (unsigned)memory.dramLargest);
}

void printPeripheralBlockers() {
    auto* queue = uploads::readyQueue();
    Serial.printf("[bg-net] blockers pause=%u svc=0x%x holders=%u pending=%u audio=%u upload_acq=%u upload_worker=%u net_poll=%u widgets=%u periodic=%u net_busy=%u\n",
                  (unsigned)s_lastPeripheralPause, (unsigned)serviceState.load(),
                  (unsigned)s_peripheralHolders, (unsigned)s_peripheralPending,
                  (unsigned)hal::audio::retirementPending(), (unsigned)uploadAcquiring.load(),
                  (unsigned)(queue && queue->workerRunning()), (unsigned)services::net_poll::running(),
                  (unsigned)!widgets::sync::pollingPaused(), (unsigned)periodicOwned.load(),
                  (unsigned)services::net_actor::backgroundBusy());
}

void resumeAfterPeripheralIo() {
    if (!s_peripheralHolders || --s_peripheralHolders) return;
    const bool restoreWorkers = !s_peripheralPending || s_peripheralWorkersRequested;
    s_peripheralPending = s_peripheralWorkersRequested = false;
    if (!restoreWorkers) {
        s_peripheralPause.release();
        syncActorPauseState();
        return;
    }
    if (audioPriorityActive()) {
        s_peripheralPause.release();
        syncActorPauseState();
        return;
    }
    widgets::sync::resumePolling();
    services::net_poll::requestStart();
    auto* queue = uploads::readyQueue();
    if (queue && !queue->resumeWorker()) {
        Serial.println("[queue] Failed to resume worker after peripheral I/O");
    }
    s_peripheralPause.release();
    syncActorPauseState();
}

} }
