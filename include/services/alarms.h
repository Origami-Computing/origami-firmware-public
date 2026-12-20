#pragma once
#include <stdint.h>
#include <time.h>
#include "services/automation.h"
namespace services { namespace alarms {
constexpr uint8_t kMaxAlarms = 8;
struct Alarm {
  uint8_t hour = 7;
  uint8_t minute = 0;
  bool enabled = true;
  services::automation::AlertSound sound = services::automation::AlertSound::Classic;
  uint8_t vibration = 0;
};

struct Snapshot {
  Alarm alarms[kMaxAlarms];
  uint8_t count = 0;
  Alarm morning;
  bool morningScheduled = false;
};
// UI-task only; no worker or UI callbacks. The snapshot has stable storage.
const Snapshot& snapshot();
// Fresh Morning record only; no catalog migration, snapshot update or scheduling.
Alarm loadMorning();
void reload(); // Load and validate settings; includes the existing legacy migration.
// index==count appends; otherwise updates a slot. Retains legacy slot-write
// behavior: true means a valid slot, not transactional storage verification.
bool save(uint8_t index, const Alarm& alarm);
bool saveMorning(const Alarm& alarm); // Read-back verified write, then reschedule.
void pollStandard(); // Reconcile regular alarms only (no morning routine hook).
void pollMorning();  // Reconcile optional morning alarm only.
void poll(); // Reload/reconcile missing queue entries, internally limited to 4 s.

// The epoch a deep-sleep alarm wake was aimed at (0 = not an alarm wake).
// Queue entries live in RAM, so a deep-sleep boot rebuilds every alarm from its
// hour:minute; if that rebuild happens just after the target minute (boot or
// residual RC drift), the alarm would roll silently to the next day. The first
// rebuild instead rings an alarm whose occurrence equals this target when it
// passed less than kLateWakeGraceSeconds ago. Consumed by the first poll with a
// synced clock. UI task, before the first poll().
constexpr time_t kLateWakeGraceSeconds = 15 * 60;
void noteDeepSleepAlarmWake(time_t targetEpoch);

// Optional composition-wired hook invoked when a morning alarm is scheduled or
// prepared (e.g., to prefetch the morning quote). Standard alarms never invoke
// this hook. UI-task only.
using MorningScheduledHook = void (*)(time_t fireEpoch);
void setMorningScheduledHook(MorningScheduledHook hook);
void prepareNextMorningQuote();
} }
