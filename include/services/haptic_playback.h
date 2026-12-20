#pragma once
#include "core/haptic_effect.h"

namespace services { namespace haptic_playback {
// Private execution boundary used by vibration's UI-task owner. Stepped at 1 ms
// cadence by sys_hw_task while an effect is active (no separate haptic task);
// all calls serialize with its output writes. stop() acknowledges that
// no old effect can drive ON again. Failed OFF writes retry until acknowledged
// or explicitly superseded by stop(true) for a new motor owner. I2C failures are reported, never called success.
struct Status {
  bool playing=false;
  uint32_t maxGapUs=0, transitions=0, highUs=0, elapsedUs=0, errors=0;
};
/** Bind the actor wakeup callback (called by sys_hw::start()). Pass nullptr to unbind. */
void setWakeCallback(void (*wakeFn)());
/** Advance haptic playback by one 1 ms slot on sys_hw_task. Returns true while active
 *  (playing or retrying failed OFF) so sys_hw_task maintains 1 ms cadence. */
bool serviceStep();
bool start(const core::haptic::Effect& effect);
// Renewable loop lease: UI must renew within 100 ms; stale animation stops itself.
// maximumMs is 1..10000 and cannot be extended by renewal.
bool startLoop(const core::haptic::Effect& effect,uint32_t maximumMs=4000);
void renewLoop();
void stop(bool handingOff=false);
Status status();
} }
