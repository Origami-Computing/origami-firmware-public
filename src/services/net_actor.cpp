#include "services/net_actor.h"
#include "services/video_hotspot.h"

#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "core/health_policy.h"
#include "core/watchdog.h"
#include "hal/hal_tasks.h"
#include "hal/hal_wifi.h"
#include "kernel/static_tasks.h"
#include "services/agent_coordination.h"
#include "services/agent_transport.h"
#include "services/background_network.h"
#include "services/firmware_update.h"
#include "services/net_poll.h"
#include "services/outbox.h"
#include "services/uploads.h"

namespace services {
namespace net_actor {

namespace {

static_assert(kernel::tasks::kNetTaskStackBytes == 14336u,
              "net_task must use the 14 KiB static stack budget");

// 14,336-byte static .bss stack + StaticTask_t TCB (zero heap allocation).
kernel::tasks::StaticActorStorage<kernel::tasks::kNetTaskStackBytes> s_actorStorage;

std::atomic<bool>           s_started{false};
std::atomic<bool>           s_bgPauseRequested{false};
std::atomic<bool>           s_bgBusy{false};
std::atomic<Phase>          s_phase{Phase::NotStarted};
std::atomic<uint32_t>       s_phaseSinceMs{0u};
using WidgetHasForegroundFn = bool (*)();
using WidgetHasWorkDueFn    = bool (*)(uint32_t nowMs);
using WidgetStepFn          = bool (*)(uint32_t nowMs);

std::atomic<HousekeepingFn>        s_housekeeping{nullptr};
std::atomic<WidgetHasForegroundFn> s_widgetHasForeground{nullptr};
std::atomic<WidgetHasWorkDueFn>    s_widgetHasWorkDue{nullptr};
std::atomic<WidgetStepFn>          s_widgetStep{nullptr};
std::atomic<uint32_t>              s_loopCount{0u};

kernel::AtomicSnapshot<kernel::NetSnapshot> s_snapshot;
uint32_t s_snapshotSeq = 0u;

void setPhase(Phase next) {
    const Phase prev = s_phase.load(std::memory_order_relaxed);
    if (prev != next) {
        s_phase.store(next, std::memory_order_release);
        s_phaseSinceMs.store(millis(), std::memory_order_release);
    }
}

void publishSnapshot(uint32_t nowMs) {
    kernel::NetSnapshot snap{};
    if (hal::wifi::suspended()) {
        snap.wifi = kernel::WifiState::Suspended;
    } else if (hal::wifi::connected()) {
        snap.wifi = kernel::WifiState::Connected;
        snap.rssiDbm = static_cast<int8_t>(hal::wifi::rssi());
    } else {
        snap.wifi = kernel::WifiState::Disconnected;
    }

    if (services::agent_coordination::suspendRequested()) {
        snap.ws = kernel::WsState::Paused;
    } else if (services::agent_coordination::isSessionActive()) {
        snap.ws = kernel::WsState::ActiveTurn;
    } else if (services::agent_transport::isSocketConnected()) {
        snap.ws = kernel::WsState::Ready;
    } else if (services::agent_transport::isPrepared() && snap.wifi == kernel::WifiState::Connected) {
        snap.ws = kernel::WsState::Connecting;
    } else {
        snap.ws = kernel::WsState::Disconnected;
    }

    snap.voicePttActive = services::agent_coordination::isSessionActive() ||
                          services::background_network::voicePriorityActive();
    const Phase p = s_phase.load(std::memory_order_relaxed);
    snap.outboxFlushing = (p == Phase::Upload);
    snap.otaAvailable   = services::firmware_update::settingsUpdateAvailable();
    if (auto* q = services::uploads::readyQueue()) {
        const auto c = q->counts();
        const int pending = c.pending + c.active;
        snap.outboxPendingCount = pending > 255 ? 255u : static_cast<uint8_t>(pending);
    }
    snap.lastHeartbeatMs = services::net_poll::lastHeartbeatMs();
    snap.updatedMs       = nowMs;
    snap.seq             = ++s_snapshotSeq;
    s_snapshot.publish(snap);
}

void netTaskLoop(void*) {
    services::agent_coordination::bindCurrentWorker();
    services::agent_coordination::setWakeHook(wake);
    core::watchdog::subscribe();

    uint32_t lastHousekeepingMs = 0u;
    uint32_t lastSnapshotMs     = 0u;
    uint8_t  bgCursor           = 0u;
    bool     wokenByNotify      = false;

    for (;;) {
        core::watchdog::feed();
        s_loopCount.fetch_add(1u, std::memory_order_relaxed);
        const uint32_t now = millis();

        const bool voiceBusy = services::agent_coordination::isSessionActive() ||
                               services::background_network::voicePriorityActive() ||
                               services::background_network::audioPriorityActive();
        const bool bgPaused  = s_bgPauseRequested.load(std::memory_order_acquire) || voiceBusy;
        const bool wifiOk    = hal::wifi::connected();
        const bool allowUploads = core::health::backgroundPolicy().allowUploads;
        const bool uploadDue = allowUploads && services::uploads::hasWorkDue();
        const bool deferIdleWsForUpload = shouldDeferIdleAgentConnectForUpload(
            wifiOk, bgPaused, voiceBusy,
            services::agent_coordination::isSessionActive(),
            services::agent_coordination::suspendRequested(),
            services::agent_transport::isSocketConnected(),
            services::agent_transport::needsImmediateService(),
            allowUploads, uploadDue);

        // ── Priority 1: Voice PTT & Agent WebSocket (/api/device-agent) ──────
        // When queued uploads are ready after Camera exit and Agent WS is idle/disconnected,
        // let DispatchSlot::Upload run first instead of spending 1.5-2 s opening WSS only
        // for acquireUploadNetwork() to tear it right back down.
        uint32_t agentWaitMs = 200u;
        if (!deferIdleWsForUpload &&
            (services::agent_transport::isPrepared() ||
             services::agent_coordination::suspendRequested())) {
            setPhase(Phase::AgentWs);
            agentWaitMs = services::agent_transport::step();
            core::watchdog::feed();
        }

        // Do not run blocking SD directory scans or background HTTP while Agent WS is
        // mid-upgrade (TCP/TLS connected, waiting for HTTP 101 + ready frame) so WS
        // never drops on Header response timeout.
        const bool agentHandshakeActive = services::agent_transport::needsImmediateService();

        // ── Lightweight service housekeeping (morning quote, OTA prompt, upload discovery)
        // Runs under ServiceWork guard so ServicePause / RadioPause / Camera serialize cleanly,
        // while allowing morning_quote pause cancellation to drain promptly on wake().
        if (!voiceBusy && !agentHandshakeActive) {
            if (auto fn = s_housekeeping.load(std::memory_order_acquire)) {
                if (wokenByNotify || lastHousekeepingMs == 0u ||
                    (uint32_t)(now - lastHousekeepingMs) >= 20u) {
                    lastHousekeepingMs = now;
                    setPhase(Phase::ServiceHousekeeping);
                    fn(now);
                    core::watchdog::feed();
                }
            }
        }

        // ── Priority 2 & 3: Single-step background HTTP (NetPoll / Upload / Widget / OTA Notice)
        bool didBackgroundWork = false;
        if (!bgPaused && !agentHandshakeActive) {
            DispatchInputs in{};
            in.wifiConnected      = wifiOk;
            in.backgroundPaused   = bgPaused;
            in.voicePriority      = voiceBusy;
            in.agentSessionActive = services::agent_coordination::isSessionActive();
            in.agentPrepared      = services::agent_transport::isPrepared();
            in.allowUploads       = allowUploads;
            in.otaNoticePending   = services::firmware_update::noticePending();
            in.netPollDue         = services::net_poll::hasWorkDue(now);
            in.uploadDue          = allowUploads && services::uploads::hasWorkDue();
            const auto widgetHasForeground = s_widgetHasForeground.load(std::memory_order_acquire);
            const auto widgetHasWorkDue    = s_widgetHasWorkDue.load(std::memory_order_acquire);
            in.widgetForeground   = widgetHasForeground ? widgetHasForeground() : false;
            in.widgetDue          = widgetHasWorkDue ? widgetHasWorkDue(now) : false;
            in.onboardingPriority = services::net_poll::onboardingRegistrationPriority();

            const DispatchSlot slot = deferIdleWsForUpload && in.uploadDue && !in.otaNoticePending && !in.onboardingPriority && !in.widgetForeground
                                          ? DispatchSlot::Upload
                                          : selectBackgroundSlot(in, bgCursor);
            if (slot != DispatchSlot::None) {
                ++bgCursor;
                s_bgBusy.store(true, std::memory_order_seq_cst);
                // Dekker fence: strictly ordered against setBackgroundPaused(true) + backgroundBusy().
                const bool stillAdmitted =
                    !s_bgPauseRequested.load(std::memory_order_seq_cst) &&
                    !services::agent_coordination::isSessionActive() &&
                    !services::background_network::voicePriorityActive() &&
                    !services::background_network::audioPriorityActive();
                if (stillAdmitted) {
                    switch (slot) {
                        case DispatchSlot::NetPoll:
                            setPhase(Phase::NetPoll);
                            didBackgroundWork = services::net_poll::step(now);
                            break;
                        case DispatchSlot::Upload:
                            setPhase(Phase::Upload);
                            didBackgroundWork = services::uploads::stepUpload();
                            break;
                        case DispatchSlot::WidgetSync: {
                            setPhase(Phase::WidgetSync);
                            const auto widgetStep = s_widgetStep.load(std::memory_order_acquire);
                            didBackgroundWork = widgetStep ? widgetStep(now) : false;
                            break;
                        }
                        case DispatchSlot::OtaNotice:
                            setPhase(Phase::OtaNotice);
                            didBackgroundWork = services::firmware_update::stepNotice();
                            break;
                        default:
                            break;
                    }
                }
                s_bgBusy.store(false, std::memory_order_release);
                core::watchdog::feed();
            }
        }

        const uint32_t afterMs = millis();
        if (didBackgroundWork || lastSnapshotMs == 0u || (uint32_t)(afterMs - lastSnapshotMs) >= 250u) {
            lastSnapshotMs = afterMs;
            publishSnapshot(afterMs);
        }

        // Video hotspot: SD hashing and its HTTP server (no other radio work runs then).
        uint32_t hotspotWaitMs = 200u;
        if (services::video_hotspot::active()) {
            setPhase(Phase::ServiceHousekeeping);
            hotspotWaitMs = services::video_hotspot::serviceNet(millis());
            core::watchdog::feed();
        }

        // Compute next bounded wakeup (always <= 200 ms so TWDT stays happily fed).
        uint32_t waitMs = didBackgroundWork ? 2u : agentWaitMs;
        if (hotspotWaitMs < waitMs) waitMs = hotspotWaitMs;
        if (bgPaused && !services::agent_coordination::isSessionActive() &&
            !services::background_network::voicePriorityActive()) {
            setPhase(Phase::Paused);
            if (waitMs > 100u) waitMs = 100u;
        } else {
            setPhase(Phase::Idle);
        }
        if (waitMs > 200u) waitMs = 200u;
        if (waitMs == 0u) waitMs = 1u;

        wokenByNotify = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(waitMs)) > 0u;
    }
}

}  // namespace

bool start() {
    if (s_started.load(std::memory_order_acquire)) return true;

    const auto& spec = kernel::tasks::actorSpec(kernel::tasks::ActorId::Net);
    TaskHandle_t handle = s_actorStorage.create(spec, netTaskLoop, nullptr);
    if (!handle) {
        Serial.println("[net-actor] FAILED to create static net_task");
        return false;
    }
    hal::tasks::registerBootHandle(hal::tasks::Id::Net, handle);
    s_started.store(true, std::memory_order_release);
    Serial.printf("[net-actor] started static '%s' core=%d prio=%u stack=%uB (.bss)\n",
                  spec.name, (int)spec.core, (unsigned)spec.priority,
                  (unsigned)spec.stackBytes);
    return true;
}

bool running() {
    return s_started.load(std::memory_order_acquire) && s_actorStorage.handle != nullptr;
}

bool isActorTask() {
    const TaskHandle_t h = s_actorStorage.handle;
    return h != nullptr && xTaskGetCurrentTaskHandle() == h;
}

void wake() {
    const TaskHandle_t h = s_actorStorage.handle;
    if (h != nullptr) {
        xTaskNotifyGive(h);
    }
}

void setBackgroundPaused(bool paused) {
    s_bgPauseRequested.store(paused, std::memory_order_seq_cst);
    wake();
}

bool backgroundPauseRequested() {
    return s_bgPauseRequested.load(std::memory_order_seq_cst);
}

bool backgroundBusy() {
    return s_bgBusy.load(std::memory_order_seq_cst);
}

bool backgroundQuiesced() {
    return s_bgPauseRequested.load(std::memory_order_acquire) &&
           !s_bgBusy.load(std::memory_order_acquire);
}

bool waitBackgroundQuiesced(uint32_t timeoutMs) {
    setBackgroundPaused(true);
    if (!backgroundBusy() || isActorTask()) {
        return !backgroundBusy();
    }
    const uint32_t startMs = millis();
    while (backgroundBusy() && (uint32_t)(millis() - startMs) < timeoutMs) {
        core::watchdog::feed();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return !backgroundBusy();
}

kernel::NetSnapshot snapshot() {
    return s_snapshot.load();
}

Phase currentPhase() {
    return s_phase.load(std::memory_order_acquire);
}

const char* phaseName(Phase phase) {
    switch (phase) {
        case Phase::NotStarted:          return "not_started";
        case Phase::Idle:                return "idle";
        case Phase::AgentWs:             return "agent_ws";
        case Phase::ServiceHousekeeping: return "housekeeping";
        case Phase::NetPoll:             return "net_poll";
        case Phase::Upload:              return "upload";
        case Phase::WidgetSync:          return "widget_sync";
        case Phase::OtaNotice:           return "ota_notice";
        case Phase::Paused:              return "paused";
    }
    return "unknown";
}

void printStatus(Print& out) {
    const Phase p = currentPhase();
    const uint32_t age = (uint32_t)(millis() - s_phaseSinceMs.load(std::memory_order_acquire));
    const auto snap = snapshot();
    out.printf("[net-actor] running=%u phase=%s age_ms=%lu bg_paused=%u bg_busy=%u loops=%lu ws=%u wifi=%u ptt=%u pending=%u\n",
               running() ? 1u : 0u, phaseName(p), (unsigned long)age,
               backgroundPauseRequested() ? 1u : 0u, backgroundBusy() ? 1u : 0u,
               (unsigned long)s_loopCount.load(std::memory_order_relaxed),
               (unsigned)snap.ws, (unsigned)snap.wifi,
               snap.voicePttActive ? 1u : 0u, (unsigned)snap.outboxPendingCount);
}

void setHousekeepingHook(HousekeepingFn fn) {
    s_housekeeping.store(fn, std::memory_order_release);
}

void setWidgetSyncHooks(const WidgetSyncHooks& hooks) {
    s_widgetHasForeground.store(hooks.hasForegroundWork, std::memory_order_release);
    s_widgetHasWorkDue.store(hooks.hasWorkDue, std::memory_order_release);
    s_widgetStep.store(hooks.step, std::memory_order_release);
}

}  // namespace net_actor
}  // namespace services
