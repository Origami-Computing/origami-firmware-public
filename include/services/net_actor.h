#pragma once

/**
 * @file net_actor.h
 * @brief Single permanent Core-0 network actor (`net_task`, 14 KiB static .bss stack).
 *
 * Consolidates all persistent and periodic network operations onto one
 * deterministic Core-0 actor:
 *   1. Voice PTT & Agent WebSocket (`/api/device-agent`) — highest priority
 *   2. Periodic backend services (`net_poll`: register, health, profile, automations, telemetry, device_fs)
 *   3. Uploads & Outbox (`UploadQueue` + `/kami/outbox.log`: `/api/chat` + 2-stage TUS video)
 *   4. Widget / App Store sync (composition-wired hooks + foreground installs/live data)
 *   5. Settings OTA update notice (`firmware_update` notice check)
 *   6. Lightweight service housekeeping (morning quote, OTA prompt, upload discovery)
 *
 * Zero presentation, scene, widget, or app imports.
 */

#include <cstdint>
#include "kernel/ipc.h"

class Print;

namespace services {
namespace net_actor {

enum class Phase : uint8_t {
    NotStarted = 0,
    Idle,
    AgentWs,
    ServiceHousekeeping,
    NetPoll,
    Upload,
    WidgetSync,
    OtaNotice,
    Paused
};

// Pure priority-scheduler decision output (host-testable without FreeRTOS).
enum class DispatchSlot : uint8_t {
    None = 0,
    AgentWs,
    OtaNotice,
    NetPoll,
    Upload,
    WidgetSync
};

struct DispatchInputs {
    bool wifiConnected      = false;
    bool backgroundPaused   = false;
    bool voicePriority      = false;
    bool agentSessionActive = false;
    bool agentPrepared      = false;
    bool allowUploads       = true;
    bool otaNoticePending   = false;
    bool netPollDue         = false;
    bool uploadDue          = false;
    bool widgetDue          = false;
    bool widgetForeground   = false;  // App store / phone install / live data
    bool onboardingPriority = false;
};

/**
 * Deterministic single-actor priority policy for background network work.
 *
 * Priority order:
 *   Voice PTT / active turn  >  Quiesce/Pause barrier  >
 *   Onboarding registration  >  Foreground widget install/live data  >
 *   OTA Notice  >  Heartbeat / NetPoll  >  Outbox / Uploads  >  Widget Sync.
 *
 * When multiple normal background jobs are simultaneously due, `roundRobinCursor`
 * prevents starvation across NetPoll / Upload / WidgetSync while keeping
 * NetPoll (heartbeat/profile) ahead on even beats.
 */
inline DispatchSlot selectBackgroundSlot(const DispatchInputs& in, uint8_t roundRobinCursor) {
    // 1. Voice PTT or active voice turn preempts ALL background network work.
    if (in.voicePriority || in.agentSessionActive) {
        return DispatchSlot::None;
    }
    // 2. Camera / QR / GGWave / OTA download / Sleep pause blocks ALL background work.
    if (in.backgroundPaused) {
        return DispatchSlot::None;
    }
    // 3. Local-only foreground widget installs (e.g. BLE phone-link pushed apps)
    //    may run even before Wi-Fi is connected.
    if (in.widgetForeground && !in.wifiConnected) {
        return DispatchSlot::WidgetSync;
    }
    if (!in.wifiConnected) {
        return DispatchSlot::None;
    }
    // 4. Bounded onboarding registration window gets immediate priority.
    if (in.onboardingPriority && in.netPollDue) {
        return DispatchSlot::NetPoll;
    }
    // 5. Foreground widget install / live app HTTP / transit takes priority over
    //    deferrable background sync/uploads.
    if (in.widgetForeground && in.allowUploads) {
        return DispatchSlot::WidgetSync;
    }
    // A rate-limited notice must get a turn even with a permanent backlog.
    if (in.otaNoticePending) {
        return DispatchSlot::OtaNotice;
    }
    // 6. Periodic NetPoll (registration, heartbeat, profile, automations, telemetry, device_fs)
    //    takes priority over Outbox/Uploads & Widget Sync, with fair rotation when
    //    both NetPoll and Upload/Widget are continuously due.
    const bool canUpload = in.allowUploads && in.uploadDue;
    const bool canWidget = in.allowUploads && in.widgetDue;
    if (in.netPollDue && (!canUpload || (roundRobinCursor & 1u) == 0u)) {
        return DispatchSlot::NetPoll;
    }
    if (canUpload) {
        return DispatchSlot::Upload;
    }
    if (in.netPollDue) {
        return DispatchSlot::NetPoll;
    }
    if (canWidget) {
        return DispatchSlot::WidgetSync;
    }
    return DispatchSlot::None;
}

/**
 * True when an idle (disconnected, non-handshake) Agent WS connect should wait
 * until pending uploads finish so post-Camera photo uploads do not spend 1.5-2 s
 * opening WSS only for acquireUploadNetwork() to tear it straight down.
 */
inline bool shouldDeferIdleAgentConnectForUpload(
    bool wifiConnected,
    bool backgroundPaused,
    bool voicePriority,
    bool agentSessionActive,
    bool agentSuspendRequested,
    bool agentSocketConnected,
    bool agentHandshakeActive,
    bool allowUploads,
    bool uploadDue) {
    return wifiConnected && !backgroundPaused && !voicePriority &&
           !agentSessionActive && !agentSuspendRequested &&
           !agentSocketConnected && !agentHandshakeActive &&
           allowUploads && uploadDue;
}

/** Start the permanent Core-0 static .bss `net_task` actor (idempotent). */
bool start();
bool running();
/** True when called from `net_task` itself. */
bool isActorTask();

/** Wake `net_task` immediately from any task (non-blocking xTaskNotifyGive). */
void wake();

/**
 * Cooperative background pause/quiesce contract for Camera, QR, GGWave,
 * OTA Download, Sleep, Music, Alert, and Voice PTT.
 *
 * Pausing background work stops NetPoll, UploadQueue/Outbox, WidgetSync,
 * and OtaNotice while keeping `net_task` alive (feeding TWDT) and allowing
 * Agent WS to run independently unless `agent_coordination::TransportPause`
 * is also held.
 */
void setBackgroundPaused(bool paused);
bool backgroundPauseRequested();
/** True while `net_task` is actively executing a background I/O step. */
bool backgroundBusy();
/** True when pause is requested and no background I/O step is in flight. */
bool backgroundQuiesced();
/** Block caller (never `net_task` itself) up to timeoutMs until background work is quiescent. */
bool waitBackgroundQuiesced(uint32_t timeoutMs);

/** Lock-free O(1) network state snapshot for UI / diagnostics. */
kernel::NetSnapshot snapshot();
Phase currentPhase();
const char* phaseName(Phase phase);
void printStatus(Print& out);

/** Composition hook: periodic service housekeeping (morning quote, OTA prompt, upload discovery). */
using HousekeepingFn = void (*)(uint32_t nowMs);
void setHousekeepingHook(HousekeepingFn fn);

/**
 * Composition hook: widget/app-store sync callbacks driven on `net_task`.
 * Keeps `services::net_actor` free of any `widgets/` include. Register from
 * the composition layer before `net_actor::start()`. All callbacks run
 * exclusively on `net_task` (Core 0); null entries safely default to no-op/false.
 */
struct WidgetSyncHooks {
    bool (*hasForegroundWork)() = nullptr;
    bool (*hasWorkDue)(uint32_t nowMs) = nullptr;
    bool (*step)(uint32_t nowMs) = nullptr;
};
void setWidgetSyncHooks(const WidgetSyncHooks& hooks);

}  // namespace net_actor
}  // namespace services
