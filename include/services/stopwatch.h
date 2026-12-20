#pragma once
/**
 * @file stopwatch.h
 * @brief The single device stopwatch: one measurement shared by the Stopwatch
 *        app and the Home readout, kept through deep sleep and resets.
 *
 * Owns the core::stopwatch::Stopwatch instance and its clock. Callers pass
 * millis() timestamps; the service adds a carry so the measurement continues
 * across deep sleep (and soft resets): before sleeping, at each change and once
 * a second it stamps {service clock, RTC timer} in RTC memory, and at boot it
 * adds the RTC-measured gap. While awake all timing is millis() (crystal); the
 * RC RTC is used only for the sleep gap. A power loss clears it (the record's
 * check fails), as does Reset.
 *
 * UI task only. No worker, allocation, NVS or hardware session.
 */
#include <stdint.h>

#include "core/stopwatch.h"

namespace services {
namespace stopwatch {

struct Snapshot {
  bool running;
  uint8_t lapCount;
  uint32_t elapsedMs;     // total
  uint32_t currentLapMs;  // since the last lap; equals elapsedMs before the first
};

// Service clock for a millis() value; use it for every query on watch().
uint32_t clock(uint32_t millisNow);
// Borrowed read-only model for the app's lap list. Valid until the next
// mutation; never retain it past the current UI-task call.
const core::stopwatch::Stopwatch& watch();
Snapshot snapshot(uint32_t millisNow);

// Mutations take millis() timestamps and return what the model returns.
bool toggle(uint32_t atMillis);  // returns running()
bool lap(uint32_t atMillis);     // false when stopped or at 99 laps
bool reset(uint32_t nowMillis);  // false when already zero

// Boot composition: adopt a valid retained record (carry across the gap).
void restoreAtBoot();
// 1 Hz from the main loop: refresh the retained stamp of a live measurement.
void poll();
// Immediately before esp_deep_sleep_start().
void prepareForDeepSleep();

}  // namespace stopwatch
}  // namespace services
