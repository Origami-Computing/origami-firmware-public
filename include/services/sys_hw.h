#pragma once

/**
 * @file sys_hw.h
 * @brief Step 3.1 Core 1 system hardware actor (sys_hw_task, 4 KiB static .bss stack).
 *
 * Consolidates routine I2C polling and 1 ms haptic stepping off ui_task:
 *   - Wire (I2C0): TCA6424A buttons + power switch (~8 ms cadence) published via
 *     AtomicSnapshot + StaticQueue so ui_task consumes input in O(1) without Wire I/O.
 *   - Wire (I2C0): BQ27220 fuel gauge + charger PG/CHG (<= 1 Hz) published via
 *     AtomicSnapshot for O(1) hal::power::read() / status bar / alerts.
 *   - Wire (I2C0): 1 ms haptic motor stepping (absorbs retired haptic task).
 *   - Wire1 (I2C1): LSM6DSL accel + tap polling published via AtomicSnapshot, with
 *     synchronous pauseWire1ForCamera() / resumeWire1AfterCamera() handshakes so
 *     camera SCCB and Wire1.end()/begin() never collide with IMU reads.
 *
 * Zero presentation (ui, scene, apps, App, nav_handler) imports.
 */

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "hal/hal_power.h"
#include "kernel/ipc.h"

namespace services {
namespace sys_hw {

struct ButtonSnapshot {
    bool     valid       = false;
    bool     buttonA     = false;
    bool     buttonB     = false;
    bool     buttonC     = false;
    bool     powerSwitch = false;
    uint32_t chordSeq    = 0;
    uint32_t sampledMs   = 0;
    uint32_t seq         = 0;
};

struct BatterySnapshot {
    hal::power::Status             status{};
    hal::power::FuelGaugeTelemetry gauge{};
    bool                           gaugeValid = false;
    uint32_t                       updatedMs  = 0;
    uint32_t                       seq        = 0;
};

struct ImuSnapshot {
    bool     ready          = false;
    bool     valid          = false;
    bool     gyroValid      = false;
    int32_t  accelMg[3]     = {0, 0, 0};
    int32_t  gyroMdps[3]    = {0, 0, 0};
    uint32_t tapSeq         = 0;
    uint32_t lastTapMs      = 0;
    uint32_t sampledMs      = 0;
    uint32_t readDurationUs = 0;
    uint32_t readCount      = 0;
    uint32_t failCount      = 0;
    uint32_t seq            = 0;
};

static_assert(std::is_trivially_copyable<ButtonSnapshot>::value,
              "ButtonSnapshot must be trivially copyable");
static_assert(std::is_trivially_copyable<BatterySnapshot>::value,
              "BatterySnapshot must be trivially copyable");
static_assert(std::is_trivially_copyable<ImuSnapshot>::value,
              "ImuSnapshot must be trivially copyable");

/**
 * Start sys_hw_task (Core 1, 4 KiB static .bss stack) and bind its O(1) snapshot
 * providers into hal::input, hal::power, hal::bus, and services::haptic_playback.
 * Call once from setup() after board bringup and services::init().
 */
bool start();

/** True once sys_hw_task has been created and is running. */
bool running();

/** O(1) lock-free reads of the latest hardware snapshots (safe from ui_task or any task). */
ButtonSnapshot  buttonsSnapshot();
BatterySnapshot batterySnapshot();
ImuSnapshot     imuSnapshot();

/**
 * O(1) edge-triggered consumer for hardware single-tap events polled by sys_hw_task.
 * Initializes `lastTapSeq` on first call (when 0 and tapSeq > 0? No — caller initializes
 * or tracks `lastTapSeq`; returns true once whenever a newer tapSeq is observed).
 */
bool consumeTap(uint32_t& lastTapSeq);

/** Request an asynchronous battery snapshot refresh (still respects <= 1 Hz gauge limit). */
void requestBatterySample();

/**
 * Synchronously pause all Wire1 (I2C1) IMU polling in sys_hw_task before camera
 * SCCB / Wire1.end() / Wire1.begin(). When this returns, sys_hw_task is guaranteed
 * idle on Wire1 and will not touch Wire1 until resumeWire1AfterCamera().
 * Refcounted; must be paired with resumeWire1AfterCamera(). Never call while holding
 * hal::bus::lockI2c().
 */
void pauseWire1ForCamera();
void resumeWire1AfterCamera();
bool isWire1PausedForCamera();

/**
 * Synchronously park sys_hw_task (stopping all Wire and Wire1 polling) for light/deep
 * sleep so doBatterySleep() / enterDeepSleep() has exclusive bus control and zero timer
 * wakeups. Idempotent. Never call while holding hal::bus::lockI2c().
 */
void pauseForSleep();
void resumeAfterSleep();

}  // namespace sys_hw
}  // namespace services
