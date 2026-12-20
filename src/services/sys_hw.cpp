#include "services/sys_hw.h"

#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "core/watchdog.h"
#include "hal/hal_audio.h"
#include "hal/hal_bus.h"
#include "hal/hal_imu.h"
#include "hal/hal_input.h"
#include "hal/hal_io.h"
#include "hal/hal_power.h"
#include "hal/hal_tasks.h"
#include "kernel/static_tasks.h"
#include "services/haptic_playback.h"

namespace services {
namespace sys_hw {

namespace {

static_assert(kernel::tasks::kSysHwTaskStackBytes == 4096u,
              "sys_hw_task must use the frozen 4 KiB static stack budget");

// Frozen 4 KiB static .bss stack + StaticTask_t TCB (zero heap allocation).
kernel::tasks::StaticActorStorage<kernel::tasks::kSysHwTaskStackBytes> s_actorStorage;

// O(1) lock-free snapshots & bounded edge queue consumed by ui_task.
kernel::AtomicSnapshot<ButtonSnapshot>                       s_buttonsSnap;
kernel::StaticQueue<hal::input::HardwareButtonSample, 16u>   s_buttonEdgeQueue;
kernel::AtomicSnapshot<BatterySnapshot>                      s_batterySnap;
kernel::AtomicSnapshot<ImuSnapshot>                          s_imuSnap;

// Static synchronization primitives (zero heap allocation).
StaticSemaphore_t s_cameraPauseMutexBuf{};
SemaphoreHandle_t s_cameraPauseMutex = nullptr;
StaticSemaphore_t s_wire1PausedAckBuf{};
SemaphoreHandle_t s_wire1PausedAck = nullptr;

StaticSemaphore_t s_sleepPauseMutexBuf{};
SemaphoreHandle_t s_sleepPauseMutex = nullptr;
StaticSemaphore_t s_sleepPausedAckBuf{};
SemaphoreHandle_t s_sleepPausedAck = nullptr;

std::atomic<TaskHandle_t> s_taskHandle{nullptr};
std::atomic<bool>     s_started{false};
std::atomic<uint32_t> s_wire1PauseDepth{0u};
std::atomic<bool>     s_wire1PauseRequested{false};
std::atomic<bool>     s_sleepPauseRequested{false};
std::atomic<bool>     s_batteryRefreshRequested{false};

// Poll cadences
constexpr uint32_t kButtonPollMs         = 8u;     // ~125 Hz button/power-switch poll when idle
constexpr uint32_t kBatteryPollMs        = 1000u;  // <= 1 Hz BQ27220 + charger PG/CHG poll
constexpr uint32_t kBatteryHapticDeferMs = 2500u;  // Defer multi-word gauge read during brief haptic clicks
constexpr uint32_t kImuPollMs            = 20u;    // 50 Hz accel + tap polling on Wire1
constexpr uint32_t kImuBackoffMs         = 1000u;  // Backoff if IMU absent or bus error
constexpr uint32_t kHeadsetPollMs        = 50u;    // 20 Hz TLV320 headset jack poll on Wire1
constexpr uint32_t kChordWindowMs        = 300u;   // Matches hal::io::takeChordAB window
constexpr uint32_t kChordDedupMs         = 8u;
constexpr uint32_t kPauseAckTimeoutMs    = 1000u;

void wakeSysHwTask() {
    TaskHandle_t h = s_taskHandle.load(std::memory_order_acquire);
    if (h) xTaskNotifyGive(h);
}

// ── Hardware button source callbacks registered with hal::input ──────────────

bool readButtonSnapshotForInput(hal::input::HardwareButtonSample& out) {
    if (!s_buttonsSnap.hasValue()) return false;
    const ButtonSnapshot snap = s_buttonsSnap.load();
    out.valid       = snap.valid;
    out.buttonA     = snap.buttonA;
    out.buttonB     = snap.buttonB;
    out.buttonC     = snap.buttonC;
    out.chordSeq    = snap.chordSeq;
    out.timestampMs = snap.sampledMs;
    return true;
}

bool popButtonEdgeForInput(hal::input::HardwareButtonSample& out) {
    return s_buttonEdgeQueue.pop(out, 0u);
}

void flushButtonEdgesForInput() {
    s_buttonEdgeQueue.reset();
}

const hal::input::HardwareButtonSource kButtonSource = {
    readButtonSnapshotForInput,
    popButtonEdgeForInput,
    flushButtonEdgesForInput,
};

// ── Wire1 pause/resume implementation wired into hal::bus ────────────────────

void pauseWire1Impl() {
    if (!s_started.load(std::memory_order_acquire) || !s_cameraPauseMutex) return;
    // Guard against accidental self-call from sys_hw_task itself.
    if (xTaskGetCurrentTaskHandle() == s_actorStorage.handle) {
        s_wire1PauseDepth.fetch_add(1u, std::memory_order_acq_rel);
        s_wire1PauseRequested.store(true, std::memory_order_release);
        return;
    }
    xSemaphoreTake(s_cameraPauseMutex, portMAX_DELAY);
    const uint32_t prevDepth = s_wire1PauseDepth.fetch_add(1u, std::memory_order_acq_rel);
    if (prevDepth == 0u) {
        // Clear any stale ack, request pause, wake sys_hw_task, and wait until
        // sys_hw_task confirms it is completely idle on Wire1.
        (void)xSemaphoreTake(s_wire1PausedAck, 0u);
        s_wire1PauseRequested.store(true, std::memory_order_release);
        wakeSysHwTask();
        if (xSemaphoreTake(s_wire1PausedAck, pdMS_TO_TICKS(kPauseAckTimeoutMs)) != pdTRUE) {
            Serial.println("[sys_hw] WARN: Wire1 camera pause ack timed out");
        }
    }
    xSemaphoreGive(s_cameraPauseMutex);
}

void resumeWire1Impl() {
    if (!s_started.load(std::memory_order_acquire) || !s_cameraPauseMutex) return;
    if (xTaskGetCurrentTaskHandle() == s_actorStorage.handle) {
        uint32_t prev = s_wire1PauseDepth.load(std::memory_order_acquire);
        while (prev > 0u && !s_wire1PauseDepth.compare_exchange_weak(prev, prev - 1u)) {}
        if (prev <= 1u) s_wire1PauseRequested.store(false, std::memory_order_release);
        return;
    }
    xSemaphoreTake(s_cameraPauseMutex, portMAX_DELAY);
    uint32_t prev = s_wire1PauseDepth.load(std::memory_order_acquire);
    while (prev > 0u &&
           !s_wire1PauseDepth.compare_exchange_weak(
               prev, prev - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    if (prev <= 1u) {
        s_wire1PauseRequested.store(false, std::memory_order_release);
        wakeSysHwTask();
    }
    xSemaphoreGive(s_cameraPauseMutex);
}

const hal::bus::Wire1PauseHandler kWire1PauseHandler = {
    pauseWire1Impl,
    resumeWire1Impl,
};

// ── Polling helpers (run exclusively on sys_hw_task after boot) ──────────────

struct ButtonPollerState {
    bool     initialized  = false;
    bool     prevA        = false;
    bool     prevB        = false;
    bool     prevC        = false;
    bool     lastValidA   = false;
    bool     lastValidB   = false;
    bool     lastValidC   = false;
    bool     lastValidPwr = false;
    uint32_t downMsA      = 0u;
    uint32_t downMsB      = 0u;
    uint32_t lastChordMs  = 0u;
    bool     chordArmed   = true;
    uint32_t chordSeq     = 0u;
    uint32_t seq          = 0u;
};

void pollButtonsStep(ButtonPollerState& st, uint32_t nowMs) {
    bool a = false, b = false, c = false, pwr = false;
    const bool ok = hal::io::readButtonsAndPowerSnapshot(&a, &b, &c, &pwr);

    ButtonSnapshot snap{};
    snap.sampledMs = nowMs;
    snap.seq       = ++st.seq;

    if (!ok) {
        snap.valid       = false;
        snap.buttonA     = st.lastValidA;
        snap.buttonB     = st.lastValidB;
        snap.buttonC     = st.lastValidC;
        snap.powerSwitch = st.lastValidPwr;
        snap.chordSeq    = st.chordSeq;
        s_buttonsSnap.publish(snap);
        return;
    }

    st.lastValidA   = a;
    st.lastValidB   = b;
    st.lastValidC   = c;
    st.lastValidPwr = pwr;

    bool chordFired = false;
    if (st.initialized) {
        const bool aDown = a && !st.prevA;
        const bool bDown = b && !st.prevB;
        if (aDown) st.downMsA = nowMs;
        if (bDown) st.downMsB = nowMs;

        const bool edgeAB =
            (aDown && (b || (uint32_t)(nowMs - st.downMsB) <= kChordWindowMs)) ||
            (bDown && (a || (uint32_t)(nowMs - st.downMsA) <= kChordWindowMs));
        const bool edgeEnterBoth = (a && b) && !(st.prevA && st.prevB);

        if (!a && !b) st.chordArmed = true;

        if ((edgeAB || edgeEnterBoth) && st.chordArmed &&
            (uint32_t)(nowMs - st.lastChordMs) > kChordDedupMs) {
            st.lastChordMs = nowMs;
            st.chordArmed  = false;
            ++st.chordSeq;
            chordFired = true;
        }
    }

    const bool changed = st.initialized &&
                         (a != st.prevA || b != st.prevB || c != st.prevC || chordFired);

    st.prevA       = a;
    st.prevB       = b;
    st.prevC       = c;
    st.initialized = true;

    snap.valid       = true;
    snap.buttonA     = a;
    snap.buttonB     = b;
    snap.buttonC     = c;
    snap.powerSwitch = pwr;
    snap.chordSeq    = st.chordSeq;
    s_buttonsSnap.publish(snap);

    if (changed) {
        hal::input::HardwareButtonSample edge{};
        edge.valid       = true;
        edge.buttonA     = a;
        edge.buttonB     = b;
        edge.buttonC     = c;
        edge.chordSeq    = st.chordSeq;
        edge.timestampMs = nowMs;
        // Overwrite oldest if UI stalled longer than 16 discrete button transitions.
        (void)s_buttonEdgeQueue.overwrite(edge);
    }
}

void publishBatteryFromHal(uint32_t nowMs, uint32_t& seq) {
    BatterySnapshot snap{};
    snap.status     = hal::power::read();
    snap.gaugeValid = hal::power::readFuelGauge(snap.gauge);
    snap.updatedMs  = nowMs;
    snap.seq        = ++seq;
    s_batterySnap.publish(snap);
}

struct ImuPollerState {
    uint32_t tapSeq    = 0u;
    uint32_t lastTapMs = 0u;
    uint32_t readCount = 0u;
    uint32_t failCount = 0u;
    uint32_t seq       = 0u;
};

uint32_t pollImuStep(ImuPollerState& st, uint32_t nowMs) {
    ImuSnapshot snap = s_imuSnap.hasValue() ? s_imuSnap.load() : ImuSnapshot{};
    snap.ready = hal::imu::isReady();
    if (!snap.ready) {
        snap.valid = false;
        snap.seq   = ++st.seq;
        s_imuSnap.publish(snap);
        return kImuBackoffMs;
    }

    const uint32_t startUs = micros();
    int32_t accel[3] = {0, 0, 0};
    int32_t gyro[3]  = {0, 0, 0};
    bool ok = false;
    bool haveGyro = false;

    const bool fifoActive = hal::imu::isGyroFifoActive();
    if (!fifoActive && hal::imu::isGyroscopeEnabled()) {
        ok = hal::imu::readAxes(accel, gyro);
        haveGyro = ok;
    } else {
        ok = hal::imu::readAcceleration(accel);
    }

    const uint32_t elapsedUs = micros() - startUs;
    ++st.readCount;

    if (!ok) {
        ++st.failCount;
        snap.valid          = false;
        snap.gyroValid      = false;
        snap.readDurationUs = elapsedUs;
        snap.readCount      = st.readCount;
        snap.failCount      = st.failCount;
        snap.seq            = ++st.seq;
        s_imuSnap.publish(snap);
        return kImuBackoffMs;
    }

    // Poll hardware single-tap (skip during sports GyroFifo or camera pause).
    if (!fifoActive && !s_wire1PauseRequested.load(std::memory_order_acquire) &&
        hal::imu::pollTap(nowMs)) {
        ++st.tapSeq;
        st.lastTapMs = nowMs;
    }

    snap.valid          = true;
    snap.gyroValid      = haveGyro;
    snap.accelMg[0]     = accel[0];
    snap.accelMg[1]     = accel[1];
    snap.accelMg[2]     = accel[2];
    if (haveGyro) {
        snap.gyroMdps[0] = gyro[0];
        snap.gyroMdps[1] = gyro[1];
        snap.gyroMdps[2] = gyro[2];
    }
    snap.tapSeq         = st.tapSeq;
    snap.lastTapMs      = st.lastTapMs;
    snap.sampledMs      = nowMs;
    snap.readDurationUs = elapsedUs;
    snap.readCount      = st.readCount;
    snap.failCount      = st.failCount;
    snap.seq            = ++st.seq;
    s_imuSnap.publish(snap);

    // Back off to 1 Hz if a single read took >10 ms (bus contention/timeout).
    return elapsedUs < 10000u ? kImuPollMs : kImuBackoffMs;
}

// ── sys_hw_task main actor loop (Core 1, 4 KiB static .bss stack) ────────────

void sysHwTaskLoop(void*) {
    core::watchdog::subscribe();

    ButtonPollerState btnState{};
    ImuPollerState    imuState{};
    uint32_t          batterySeq = 0u;

    // Seed initial state from snapshots populated during start().
    if (s_buttonsSnap.hasValue()) {
        const ButtonSnapshot initSnap = s_buttonsSnap.load();
        btnState.initialized  = initSnap.valid;
        btnState.prevA        = btnState.lastValidA   = initSnap.buttonA;
        btnState.prevB        = btnState.lastValidB   = initSnap.buttonB;
        btnState.prevC        = btnState.lastValidC   = initSnap.buttonC;
        btnState.lastValidPwr = initSnap.powerSwitch;
        btnState.chordSeq     = initSnap.chordSeq;
        btnState.seq          = initSnap.seq;
    }
    if (s_batterySnap.hasValue()) {
        batterySeq = s_batterySnap.load().seq;
    }

    TickType_t hapticWake      = xTaskGetTickCount();
    bool       wasHapticActive = false;
    bool       sleepAcked      = false;
    bool       wire1Acked      = false;
    uint32_t   lastButtonMs    = millis();
    uint32_t   lastBatteryMs   = millis();
    uint32_t   lastImuMs       = 0u;
    uint32_t   imuPeriodMs     = kImuPollMs;
    uint32_t   lastHeadsetMs   = 0u;

    for (;;) {
        // 1. Sleep park handshake (highest priority — completely quiesces all I2C).
        if (s_sleepPauseRequested.load(std::memory_order_acquire)) {
            if (s_wire1PauseRequested.load(std::memory_order_acquire) && !wire1Acked) {
                wire1Acked = true;
                xSemaphoreGive(s_wire1PausedAck);
            }
            if (!sleepAcked) {
                core::watchdog::unsubscribe();
                sleepAcked = true;
                xSemaphoreGive(s_sleepPausedAck);
            }
            wasHapticActive = false;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (sleepAcked) {
            sleepAcked    = false;
            core::watchdog::subscribe();
            lastButtonMs  = 0u;
            lastBatteryMs = 0u;
            lastImuMs     = 0u;
            imuPeriodMs   = kImuPollMs;
            lastHeadsetMs = 0u;
        }

        core::watchdog::feed();

        // 2. Wire1 Camera SCCB pause ack (always prompt, even during active haptics).
        if (s_wire1PauseRequested.load(std::memory_order_acquire)) {
            if (!wire1Acked) {
                wire1Acked = true;
                xSemaphoreGive(s_wire1PausedAck);
            }
        } else {
            wire1Acked = false;
        }

        // 3. 1 ms haptic motor stepping (replaces retired dedicated haptic task).
        const bool hapticActive = services::haptic_playback::serviceStep();

        const uint32_t now = millis();

        // 4. Wire (I2C0) TCA6424A buttons + power switch (~8 ms cadence).
        if (lastButtonMs == 0u || (uint32_t)(now - lastButtonMs) >= kButtonPollMs) {
            lastButtonMs = now;
            pollButtonsStep(btnState, now);
        }

        // 5. Wire (I2C0) BQ27220 fuel gauge + charger PG/CHG (<= 1 Hz).
        const bool forcedBattery =
            s_batteryRefreshRequested.exchange(false, std::memory_order_acq_rel);
        const uint32_t batteryPeriod = hapticActive ? kBatteryHapticDeferMs : kBatteryPollMs;
        if ((lastBatteryMs == 0u || forcedBattery ||
             (uint32_t)(now - lastBatteryMs) >= batteryPeriod) &&
            !s_sleepPauseRequested.load(std::memory_order_acquire)) {
            lastBatteryMs = now;
            hal::power::pollFromBus(now);
            publishBatteryFromHal(now, batterySeq);
        }

        // 6. Wire1 (I2C1) IMU accel + tap & TLV320 headset jack polling (paused cleanly for Camera SCCB).
        if (!s_wire1PauseRequested.load(std::memory_order_acquire) &&
            !s_sleepPauseRequested.load(std::memory_order_acquire)) {
            if (lastImuMs == 0u || (uint32_t)(now - lastImuMs) >= imuPeriodMs) {
                lastImuMs   = now;
                imuPeriodMs = pollImuStep(imuState, now);
            }
            if (!s_wire1PauseRequested.load(std::memory_order_acquire) &&
                (lastHeadsetMs == 0u || (uint32_t)(now - lastHeadsetMs) >= kHeadsetPollMs)) {
                lastHeadsetMs = now;
                hal::audio::pollHeadsetFromBus();
            }
            if (s_wire1PauseRequested.load(std::memory_order_acquire) && !wire1Acked) {
                wire1Acked = true;
                xSemaphoreGive(s_wire1PausedAck);
            }
        }

        // 7. Adaptive sleep: 1 ms during active haptics, 8 ms when idle (instant wake on notify).
        if (hapticActive) {
            const TickType_t tickNow = xTaskGetTickCount();
            if (!wasHapticActive || (tickNow - hapticWake) > 1u) {
                hapticWake = tickNow;
            }
            wasHapticActive = true;
            vTaskDelayUntil(&hapticWake, 1u);
        } else {
            wasHapticActive = false;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kButtonPollMs));
        }
    }
}

}  // namespace

// ── Public API ───────────────────────────────────────────────────────────────

bool start() {
    if (s_started.load(std::memory_order_acquire)) return true;

    if (!s_cameraPauseMutex) s_cameraPauseMutex = xSemaphoreCreateMutexStatic(&s_cameraPauseMutexBuf);
    if (!s_wire1PausedAck)   s_wire1PausedAck   = xSemaphoreCreateBinaryStatic(&s_wire1PausedAckBuf);
    if (!s_sleepPauseMutex)  s_sleepPauseMutex  = xSemaphoreCreateMutexStatic(&s_sleepPauseMutexBuf);
    if (!s_sleepPausedAck)   s_sleepPausedAck   = xSemaphoreCreateBinaryStatic(&s_sleepPausedAckBuf);
    if (!s_cameraPauseMutex || !s_wire1PausedAck || !s_sleepPauseMutex || !s_sleepPausedAck) {
        Serial.println("[sys_hw] FAILED: static semaphore creation");
        return false;
    }
    if (!s_buttonEdgeQueue.init()) {
        Serial.println("[sys_hw] FAILED: static button queue creation");
        return false;
    }

    // Seed initial button and battery snapshots synchronously on setup()'s stack
    // so the very first UI status-bar frame and fuel_gauge_workaround NVS load
    // complete cleanly before sys_hw_task or ui_task run.
    const uint32_t now = millis();
    ButtonPollerState initBtn{};
    pollButtonsStep(initBtn, now);

    hal::power::pollFromBus(now);
    uint32_t initBatterySeq = 0u;
    publishBatteryFromHal(now, initBatterySeq);

    // Initialize haptic_playback's static mutex and wake callback BEFORE
    // spawning sys_hw_task so serviceStep() never races lazy mutex creation.
    services::haptic_playback::setWakeCallback(wakeSysHwTask);

    const auto& spec = kernel::tasks::actorSpec(kernel::tasks::ActorId::SysHw);
    TaskHandle_t handle = s_actorStorage.create(spec, sysHwTaskLoop, nullptr);
    if (!handle) {
        services::haptic_playback::setWakeCallback(nullptr);
        Serial.println("[sys_hw] FAILED: StaticActorStorage::create returned null");
        return false;
    }
    s_taskHandle.store(handle, std::memory_order_release);

    hal::tasks::registerBootHandle(hal::tasks::Id::SysHw, handle);
    hal::bus::setWire1PauseHandler(&kWire1PauseHandler);
    hal::input::setHardwareButtonSource(&kButtonSource);
    hal::power::setBackgroundPolling(true);
    hal::audio::setBackgroundHeadsetPolling(true);
    s_started.store(true, std::memory_order_release);

    Serial.printf("[sys_hw] started '%s' core=%d prio=%u stack=%uB (static .bss)\n",
                  spec.name, (int)spec.core, (unsigned)spec.priority,
                  (unsigned)spec.stackBytes);
    return true;
}

bool running() {
    return s_started.load(std::memory_order_acquire);
}

ButtonSnapshot buttonsSnapshot() {
    return s_buttonsSnap.load();
}

BatterySnapshot batterySnapshot() {
    return s_batterySnap.load();
}

ImuSnapshot imuSnapshot() {
    return s_imuSnap.load();
}

bool consumeTap(uint32_t& lastTapSeq) {
    if (!s_imuSnap.hasValue()) return false;
    const uint32_t cur = s_imuSnap.load().tapSeq;
    if (cur == lastTapSeq) return false;
    lastTapSeq = cur;
    return true;
}

void requestBatterySample() {
    s_batteryRefreshRequested.store(true, std::memory_order_release);
    wakeSysHwTask();
}

void pauseWire1ForCamera() {
    hal::bus::pauseWire1ForCamera();
}

void resumeWire1AfterCamera() {
    hal::bus::resumeWire1AfterCamera();
}

bool isWire1PausedForCamera() {
    return hal::bus::isWire1PausedForCamera();
}

void pauseForSleep() {
    if (!s_started.load(std::memory_order_acquire) || !s_sleepPauseMutex) return;
    xSemaphoreTake(s_sleepPauseMutex, portMAX_DELAY);
    if (!s_sleepPauseRequested.load(std::memory_order_acquire)) {
        (void)xSemaphoreTake(s_sleepPausedAck, 0u);
        hal::power::setBackgroundPolling(false);
        hal::audio::setBackgroundHeadsetPolling(false);
        s_sleepPauseRequested.store(true, std::memory_order_release);
        wakeSysHwTask();
        if (xSemaphoreTake(s_sleepPausedAck, pdMS_TO_TICKS(kPauseAckTimeoutMs)) != pdTRUE) {
            Serial.println("[sys_hw] WARN: sleep pause ack timed out");
        }
    }
    xSemaphoreGive(s_sleepPauseMutex);
}

void resumeAfterSleep() {
    if (!s_started.load(std::memory_order_acquire) || !s_sleepPauseMutex) return;
    xSemaphoreTake(s_sleepPauseMutex, portMAX_DELAY);
    if (s_sleepPauseRequested.load(std::memory_order_acquire)) {
        s_sleepPauseRequested.store(false, std::memory_order_release);
        hal::power::setBackgroundPolling(true);
        hal::audio::setBackgroundHeadsetPolling(true);
        wakeSysHwTask();
    }
    xSemaphoreGive(s_sleepPauseMutex);
}

}  // namespace sys_hw
}  // namespace services
