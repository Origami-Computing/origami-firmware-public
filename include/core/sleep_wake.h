#pragma once

#include <stdint.h>
#include "Pins.h"

// Pure decisions for battery sleep. The caller reads hardware and acts; nothing
// here touches a bus, a timer or a radio, so it runs unchanged in host tests.
namespace core { namespace sleep_wake {

// One snapshot of the three TCA6424A input ports (active-low inputs).
struct Inputs { uint8_t port0, port1, port2; };

enum class Wake : uint8_t { None, Button, ExternalPower };

constexpr uint8_t portBit(int iox) { return (uint8_t)(1u << (iox & 7)); }
// Buttons A/B/C all live on port 1.
constexpr uint8_t kButtonMask = portBit(IOX_BUTTON_A) | portBit(IOX_BUTTON_B) | portBit(IOX_BUTTON_C);

inline bool buttonDown(const Inputs& now) { return (~now.port1 & kButtonMask) != 0; }

// The expander has one shared interrupt and no per-pin mask, so any input edge
// wakes the CPU. Only a button or plugging in external power ends sleep.
// A button counts when it is down now, or when an interrupt woke the CPU but
// every port reads as before: an edge that already returned, which is a short
// tap released before the read (the deep-sleep wake filter uses the same rule).
// A release alone, such as letting go of the C sleep hold, never counts.
inline Wake classify(const Inputs& before, const Inputs& now, bool interruptWake) {
  if (buttonDown(now)) return Wake::Button;
  // ~PG is active low. Only the plug-in edge wakes, so sleeping on USB (or a
  // bench test that pretends to be on battery) is not ended by the cable itself.
  if ((before.port2 & portBit(IOX_CHARGER_PG)) && !(now.port2 & portBit(IOX_CHARGER_PG)))
    return Wake::ExternalPower;
  if (interruptWake && before.port0 == now.port0 && before.port1 == now.port1 &&
      before.port2 == now.port2) return Wake::Button;
  return Wake::None;
}

// How long the next light-sleep nap may last. Buttons and power arrive by
// interrupt; the timer only has to reach the next scheduled duty. untilAlarmMs
// is negative when no alarm is due. Never returns 0.
inline uint32_t napMs(uint32_t elapsedMs, uint32_t handoffMs, uint32_t backstopMs,
                      int64_t untilAlarmMs) {
  uint32_t nap = backstopMs;
  if (elapsedMs < handoffMs && handoffMs - elapsedMs < nap) nap = handoffMs - elapsedMs;
  if (untilAlarmMs >= 0 && (uint64_t)untilAlarmMs < nap) nap = (uint32_t)untilAlarmMs;
  return nap ? nap : 1u;
}

// Upload work worth keeping Wi-Fi up for with the screen dark. Items waiting out
// a retry backoff do not hold the radio; they resume on the next wake.
inline bool uploadDrainWanted(int active, int pending, int retrying) {
  return active > 0 || pending - retrying > 0;
}

// Charge current the BQ27220 reports (positive = into the cell) that means
// external power is present. Used for plug-in wake when ~PG has no pull-up and
// is parked; well above gauge noise and the sleeping device's own draw.
constexpr int16_t kPluggedChargeMa = 20;
inline bool gaugeShowsCharging(int16_t currentMa) { return currentMa >= kPluggedChargeMa; }

// More than this many expander wakes inside one window that classify as None
// means some input is toggling; fall back to timer-only naps for this sleep.
constexpr uint8_t kInterruptStormWakes = 20;
constexpr uint32_t kInterruptStormWindowMs = 1000;

} }  // namespace core::sleep_wake
