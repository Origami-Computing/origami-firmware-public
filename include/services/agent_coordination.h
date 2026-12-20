#pragma once
#include <stdint.h>

namespace services { namespace agent_coordination {
// One operation's transport pause. Distinct owners may overlap; only the last
// release permits socket work. A timeout releases only this operation's claim.
// Success means socket cleanup has acknowledged the pause, or no worker exists.
// Keep the owner alive until Wi-Fi/resource work is done. The same owner must
// not be used concurrently; sequential handoff between tasks is allowed.
class TransportPause {
public:
    TransportPause() = default;
    ~TransportPause() { release(); }
    TransportPause(const TransportPause&) = delete;
    TransportPause& operator=(const TransportPause&) = delete;
    bool acquire(uint32_t timeoutMs);
    // Nonblocking acquisition for a UI workflow. False retains this owner's
    // request until a later poll or release; it does not grant radio ownership.
    bool pollAcquire();
    void release();
    // A retained request, including a poll that has not acknowledged yet.
    bool held() const { return held_; }
private:
    bool held_ = false;
};
bool isSessionActive();

// Diagnostic worker position; does not grant or change pause ownership.
enum class WorkerPhase { NotStarted, TextPump, PauseCleanup, NetworkCleanup,
                         SocketConfigure, SocketLoop, AudioPump, Waiting };
void setWorkerPhase(WorkerPhase phase);
// Transport-worker integration. Acknowledge only after all socket calls and
// disconnect cleanup have completed. Worker lifetime remains persistent.
void workerStarted();
// Called inside the persistent transport worker (net_task), before any socket work.
void bindCurrentWorker();
// True on the task that owns Agent WS (net_task), regardless of active sub-phase.
bool isOwnerTask();
// True only while the owning task is executing Agent transport (not suppressed
// by a background HTTP sub-phase running on the same net_task actor).
bool isCurrentWorker();
// Scoped guard used by net_task when executing non-Agent background HTTP
// (net_poll, uploads, widget sync, OTA notice) so TransportPause held by that
// background HTTP never triggers Agent's own TLS handshake cancellation hook.
class BackgroundIoScope {
public:
    BackgroundIoScope();
    ~BackgroundIoScope();
    BackgroundIoScope(const BackgroundIoScope&) = delete;
    BackgroundIoScope& operator=(const BackgroundIoScope&) = delete;
private:
    bool prev_ = false;
};
// Wired by agent_transport: disconnects the socket synchronously when a
// TransportPause is acquired from within net_task itself.
using HookFn = void (*)();
void setInlineSuspendHook(HookFn fn);
// Wired by net_actor: wakes net_task promptly on cross-task pause/release.
void setWakeHook(HookFn fn);
bool cancelHandshakeForCurrentTask();
bool suspendRequested();
void acknowledgeSuspended();
void setSessionActive(bool active);
} }
