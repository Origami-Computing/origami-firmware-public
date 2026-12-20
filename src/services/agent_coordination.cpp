#include "services/agent_coordination.h"
#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace services { namespace agent_coordination {
namespace {
std::atomic<bool> started{false};
std::atomic<TaskHandle_t> worker{nullptr};
// Count and acknowledgment change atomically: a new first owner cannot inherit
// an acknowledgment from a completed pause while the worker resumes socket work.
constexpr uint32_t kAcknowledged = uint32_t(1) << 31;
constexpr uint32_t kOwners = kAcknowledged - 1;
std::atomic<uint32_t> pauseState{0};
std::atomic<bool> active{false};
std::atomic<WorkerPhase> phase{WorkerPhase::NotStarted};
std::atomic<bool> backgroundIoActive{false};
std::atomic<HookFn> inlineSuspendHook{nullptr};
std::atomic<HookFn> wakeHook{nullptr};
}
void setWorkerPhase(WorkerPhase value) { phase.store(value); }
void workerStarted() { started.store(true); }
void bindCurrentWorker() {
    worker.store(xTaskGetCurrentTaskHandle());
    started.store(true); // Publish before this task performs its first socket call.
}
bool isOwnerTask() {
    const TaskHandle_t owner = worker.load();
    return owner && owner == xTaskGetCurrentTaskHandle();
}
bool isCurrentWorker() {
    return isOwnerTask() && !backgroundIoActive.load();
}
BackgroundIoScope::BackgroundIoScope() : prev_(backgroundIoActive.exchange(true)) {}
BackgroundIoScope::~BackgroundIoScope() { backgroundIoActive.store(prev_); }
void setInlineSuspendHook(HookFn fn) { inlineSuspendHook.store(fn); }
void setWakeHook(HookFn fn) { wakeHook.store(fn); }
bool cancelHandshakeForCurrentTask() {
    return isCurrentWorker() && suspendRequested();
}
bool suspendRequested() { return (pauseState.load() & kOwners) != 0; }
void acknowledgeSuspended() {
    // Worker calls this only after socket cleanup and returns to its paused loop.
    // Do not leave an acknowledgment behind when the last owner has gone away.
    uint32_t state = pauseState.load();
    while ((state & kOwners) &&
           !pauseState.compare_exchange_weak(state, state | kAcknowledged)) {}
}
void setSessionActive(bool value) { active.store(value); }
bool isSessionActive() { return active.load(); }

bool TransportPause::pollAcquire() {
    if (!held_) {
        uint32_t state = pauseState.load();
        do {
            if ((state & kOwners) == kOwners) return false;
        } while (!pauseState.compare_exchange_weak(state, state + 1));
        held_ = true;
        if (isOwnerTask()) {
            // Same-task acquisition inside net_task (e.g. account_info, uploads,
            // widgets::sync, device_fs): disconnect idle Agent WS synchronously
            // and acknowledge immediately so we never wait on ourselves.
            if (auto fn = inlineSuspendHook.load()) fn();
            acknowledgeSuspended();
            return true;
        }
        if (auto fn = wakeHook.load()) fn();
    }
    return !started.load() || (pauseState.load() & kAcknowledged) != 0;
}

bool TransportPause::acquire(uint32_t timeoutMs) {
    if (pollAcquire()) return true;
    if (!held_) return false;
    const uint32_t startMs = millis();
    while (!(pauseState.load() & kAcknowledged) &&
           (uint32_t)(millis() - startMs) < timeoutMs) {
        if (auto fn = wakeHook.load()) fn();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    const bool ok = (pauseState.load() & kAcknowledged) != 0;
    if (!ok) {
        Serial.printf("[agent-pause] timeout phase=%u requested=%u active=%u\n",
                      (unsigned)phase.load(), suspendRequested()?1u:0u, active.load()?1u:0u);
        release();
        Serial.printf("[agent] WiFi suspend pause timed out after %lu ms\n",
                      (unsigned long)(millis() - startMs));
    }
    return ok;
}
void TransportPause::release() {
    if (!held_) return;
    held_ = false;
    uint32_t state = pauseState.load();
    uint32_t next = 0;
    do {
        next = (state & kOwners) == 1 ? 0 : state - 1;
    } while (!pauseState.compare_exchange_weak(state, next));
    if (next == 0) {
        if (auto fn = wakeHook.load()) fn();
    }
}
} }
