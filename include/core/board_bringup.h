#pragma once

#include <Arduino.h>
#include <esp_err.h>

namespace core {
namespace board {

// IO expander → regulators → display → SD card → standard folders → IMU.
// Does not allocate app buffers, start WiFi, or draw UI.
/**
 * Arm the deep-sleep timer toward `targetEpoch`, or record none with 0. Call after
 * clearing wake sources, immediately before deep sleep. Early stages and ignored
 * wakes re-enter sleep during bringup, so only the final stage boots the board.
 */
void armDeepSleepWake(int64_t targetEpoch);

#ifdef ORIGAMI_DEV_SERIAL_INPUT
/**
 * Arm a temporary dev shutdown-test RTC wakeup timer for `durationUs` and store
 * its monotonic RTC deadline in RTC RAM so spurious non-button EXT0 wakes
 * re-arm the remaining duration (or boot immediately if already expired).
 */
esp_err_t armDevShutdownTestWake(uint64_t durationUs);

/** Clear any persisted dev shutdown-test deep-sleep wakeup deadline. */
void clearDevShutdownTestWake();
#endif

/**
 * Record the non-button expander ports before deep sleep. A tap can be released
 * before bringup reads it, so a wake with these ports unchanged counts as a press.
 */
void rememberSleepInputs(uint8_t port0, uint8_t port2);

/**
 * Record the start of a deep sleep (battery percent, expander inputs parked as
 * floating) in RTC memory. Bringup counts ignored wakes and alarm stages into it;
 * reportDeepSleep() logs the summary once after the next full boot.
 */
void noteDeepSleepEntry(uint8_t batteryPercent, uint32_t parkedInputs);
/** Log the last deep sleep's summary if one is recorded. After telemetry::init(). */
void reportDeepSleep();
/**
 * Print the RTC-retained deep-sleep trace (entry, each staged timer wake,
 * ignored expander wakes, final boot) with raw and rate-corrected remaining time
 * to the scheduled target. `toTelemetry` routes lines through LOGI (uploaded
 * device logs); otherwise Serial only. reportDeepSleep() calls this once.
 */
void printSleepTrace(bool toTelemetry);
/**
 * The scheduled target epoch this boot's final timer stage was aimed at, or 0
 * when the boot was not a scheduled (alarm) deep-sleep wake. Valid after
 * bringupMenuHardware(); any task.
 */
int64_t alarmWakeTarget();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
/**
 * Dev: emulate an RC slow clock running `ppm` off its pre-sleep calibration for
 * the next deep sleep's first timer interval (timer and RTC wall clock drift
 * together, as on hardware). 0 disarms. One-shot. False when out of range.
 */
bool armDevSleepDrift(int32_t ppm);
#endif

bool bringupMenuHardware(bool shippingWakeAuthorized = false);

}  // namespace board
}  // namespace core
