#include "services/stopwatch.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_private/esp_clk.h>
#include <stddef.h>
#include <string.h>

namespace services {
namespace stopwatch {
namespace {

constexpr uint32_t kMagic = 0x53575431u;  // "SWT1"

// Survives deep sleep and soft resets; garbage after power-on, so it is sealed
// with a check. The model is kept as raw bytes: an object with constructors in
// RTC_NOINIT memory would be re-initialised by C++ startup.
struct Retained {
  uint32_t magic;
  uint32_t stampClockMs;
  uint64_t stampRtcUs;
  alignas(4) uint8_t model[sizeof(core::stopwatch::Stopwatch)];
  uint32_t check;
};
RTC_NOINIT_ATTR Retained s_retained;

core::stopwatch::Stopwatch s_watch;
uint32_t s_carry = 0;

uint32_t sealOf(const Retained& r) {
  return core::stopwatch::recordCheck(reinterpret_cast<const uint8_t*>(&r), offsetof(Retained, check));
}

// Stamp the live measurement (or drop the record once it is back at zero).
void retain(uint32_t millisNow) {
  const uint32_t now = clock(millisNow);
  if (!s_watch.running() && !s_watch.hasTime(now) && !s_watch.lapCount()) {
    s_retained.magic = 0;
    return;
  }
  s_retained.magic = kMagic;
  s_retained.stampClockMs = now;
  s_retained.stampRtcUs = esp_clk_rtc_time();
  memcpy(s_retained.model, &s_watch, sizeof s_watch);
  s_retained.check = sealOf(s_retained);
}

}  // namespace

uint32_t clock(uint32_t millisNow) { return millisNow + s_carry; }
const core::stopwatch::Stopwatch& watch() { return s_watch; }

Snapshot snapshot(uint32_t millisNow) {
  const uint32_t now = clock(millisNow);
  return {s_watch.running(), s_watch.lapCount(), s_watch.elapsed(now), s_watch.currentLap(now)};
}

bool toggle(uint32_t atMillis) {
  const bool running = s_watch.toggle(clock(atMillis));
  retain(millis());
  return running;
}

bool lap(uint32_t atMillis) {
  if (!s_watch.lap(clock(atMillis))) return false;
  retain(millis());
  return true;
}

bool reset(uint32_t nowMillis) {
  if (!s_watch.reset(clock(nowMillis))) return false;
  retain(millis());
  return true;
}

void restoreAtBoot() {
  if (s_retained.magic != kMagic || s_retained.check != sealOf(s_retained)) {
    s_retained.magic = 0;
    return;
  }
  memcpy(&s_watch, s_retained.model, sizeof s_watch);
  const uint32_t now = millis();
  s_carry = core::stopwatch::resumeCarry(s_retained.stampClockMs, s_retained.stampRtcUs, esp_clk_rtc_time(), now);
  Serial.printf("[stopwatch] restored running=%u laps=%u elapsed_ms=%lu\n", s_watch.running(), s_watch.lapCount(),
                (unsigned long)s_watch.elapsed(clock(now)));
  retain(now);
}

void poll() {
  if (s_retained.magic == kMagic) retain(millis());
}

void prepareForDeepSleep() {
  if (s_retained.magic == kMagic) retain(millis());
}

}  // namespace stopwatch
}  // namespace services
