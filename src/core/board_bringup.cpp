#include "core/board_bringup.h"

#include <SPI.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_private/esp_clk.h>
#if defined(CONFIG_RTC_CLK_SRC_INT_8MD256) && CONFIG_RTC_CLK_SRC_INT_8MD256
#include <esp_private/esp_sleep_internal.h>
#endif

#include <sys/time.h>
#include <esp_attr.h>
#include <cstddef>
#include <cstring>

#include "Pins.h"
#include "core/board_time.h"
#include "core/clock_retention.h"
#include "hal/hal_bus.h"
#include "hal/hal_display.h"
#include "hal/hal_io.h"
#include "hal/hal_sd.h"
#include "hal/sleep_pins.h"
#include "core/sleep_wake.h"
#include "core/telemetry.h"

namespace core {
namespace board {

// Survives deep sleep; garbage after power-on, so the pair must agree.
struct ScheduledWake { int64_t epoch; int64_t check; };
static RTC_NOINIT_ATTR ScheduledWake s_scheduledWake;

static int64_t scheduledWakeEpoch() {
  return s_scheduledWake.check == ~s_scheduledWake.epoch ? s_scheduledWake.epoch : 0;
}

// ---------------------------------------------------------------------------
// Deep-sleep trace. USB and the console are down for the whole night, so every
// decision taken while asleep (entry, each staged timer wake, ignored expander
// wakes, the final boot) is recorded in RTC memory and logged once after the
// next full boot by reportDeepSleep(). Garbage after power-on: sealed by a
// magic and checksum. Entry 0 is always the deep-sleep entry; when full, the
// oldest later entry is dropped so the final decisions survive.
// ---------------------------------------------------------------------------
enum class TraceEvent : uint8_t { Enter = 1, Stage, Ignored, Boot, Rearm };
struct SleepTraceEntry {
  int64_t rawMs;       // uncorrected RTC wall clock at the event (ms since epoch)
  int64_t estMs;       // same instant with the learned sleep rate removed
  int32_t armedMs;     // timer armed after the event (ms), -1 when none
  uint32_t rtcMs;      // monotonic RTC timer (ms since RTC reset)
  uint32_t cal;        // RC slow-clock period IDF is using (Q13.19 us)
  uint8_t event;       // TraceEvent
  uint8_t cause;       // esp_sleep_wakeup_cause_t
  uint16_t reserved;
};
static constexpr uint8_t kTraceCapacity = 12;
struct SleepTrace {
  uint32_t magic;
  int64_t target;      // scheduled wake epoch (0 = none)
  int32_t ppm;         // learned sleep rate at entry
  uint8_t count, dropped;
  uint16_t reserved;
  SleepTraceEntry entries[kTraceCapacity];
  uint32_t check;
};
static constexpr uint32_t kSleepTraceMagic = 0x534c5452u;  // "SLTR"
static RTC_NOINIT_ATTR SleepTrace s_trace;

static uint32_t traceCheck(const SleepTrace& t) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&t);
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < offsetof(SleepTrace, check); ++i) { h ^= p[i]; h *= 16777619u; }
  return h;
}
static bool traceValid() {
  return s_trace.magic == kSleepTraceMagic && s_trace.count <= kTraceCapacity &&
         s_trace.check == traceCheck(s_trace);
}
static int64_t rawWallUs() {
  struct timeval tv;
  ::gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;
}

static void traceAppend(TraceEvent event, int64_t armedUs) {
  if (event != TraceEvent::Enter && !traceValid()) return;
  const int64_t raw = rawWallUs();
  SleepTraceEntry e{};
  e.rawMs = raw / 1000;
  e.estMs = core::time::sleepCorrectedWallUs(raw) / 1000;
  e.armedMs = armedUs < 0 ? -1 : (int32_t)(armedUs / 1000);
  e.rtcMs = (uint32_t)(esp_clk_rtc_time() / 1000ULL);
  e.cal = esp_clk_slowclk_cal_get();
  e.event = (uint8_t)event;
  e.cause = (uint8_t)esp_sleep_get_wakeup_cause();
  if (s_trace.count == kTraceCapacity) {
    memmove(&s_trace.entries[1], &s_trace.entries[2], sizeof(SleepTraceEntry) * (kTraceCapacity - 2));
    s_trace.count--;
    if (s_trace.dropped < 255) s_trace.dropped++;
  }
  s_trace.entries[s_trace.count++] = e;
  s_trace.check = traceCheck(s_trace);
}

static const char* traceEventName(uint8_t event) {
  switch ((TraceEvent)event) {
    case TraceEvent::Enter:   return "enter";
    case TraceEvent::Stage:   return "stage";
    case TraceEvent::Ignored: return "ignored";
    case TraceEvent::Boot:    return "boot";
    case TraceEvent::Rearm:   return "rearm";
  }
  return "?";
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Dev-only RC drift emulation for compressed-time tests. IDF calibrates the RC
// slow clock immediately before deep sleep (warm chip), then converts the slept
// ticks - and the wake timer - with that calibration; a cooling chip's RC runs at
// a different rate, so both the wake timer and the RTC wall clock drift by the
// same fraction over the first (longest) sleep. Overnight that error is ~0.1-1%
// of 8-12 h; here it is applied at an exaggerated rate over a few minutes so the
// product (seconds of drift at the final approach) matches a full night. The
// timer is stretched by 1/(1+ppm) and, on the first wake, the RTC wall clock is
// moved back by the same fraction of the real interval. One-shot: later stages
// run on the wake-time calibration, as on hardware.
struct DevDrift { int32_t ppm; uint32_t state; uint64_t entryRtcUs; uint64_t check; };
static constexpr uint32_t kDevDriftArmed = 0x41524d44u;     // "ARMD"
static constexpr uint32_t kDevDriftInFlight = 0x464c5954u;  // "FLYT"
static RTC_NOINIT_ATTR DevDrift s_devDrift;
static uint64_t devDriftCheck(const DevDrift& d) {
  return ((uint64_t)(uint32_t)d.ppm << 32 ^ d.state ^ d.entryRtcUs) ^ 0x4452494654ULL;
}
static bool devDriftIs(uint32_t state) {
  return s_devDrift.state == state && s_devDrift.check == devDriftCheck(s_devDrift);
}
static void devDriftClear() { s_devDrift = DevDrift{0, 0, 0, 0}; }

bool armDevSleepDrift(int32_t ppm) {
  if (ppm == 0) { devDriftClear(); return true; }
  if (ppm <= -900000 || ppm >= 900000) return false;
  s_devDrift = DevDrift{ppm, kDevDriftArmed, 0, 0};
  s_devDrift.check = devDriftCheck(s_devDrift);
  return true;
}

// Called at the entry arm: stretch the timer as a mis-calibrated RC would.
static uint64_t devDriftStretchTimer(uint64_t timerUs) {
  if (!devDriftIs(kDevDriftArmed)) return timerUs;
  s_devDrift.state = kDevDriftInFlight;
  s_devDrift.entryRtcUs = esp_clk_rtc_time();
  s_devDrift.check = devDriftCheck(s_devDrift);
  const uint64_t stretched = (uint64_t)((long double)timerUs * 1e6L / (1e6L + s_devDrift.ppm));
  Serial.printf("[sleep-drift] emulating RC %+ld ppm: timer %llu ms -> %llu ms\n",
                (long)s_devDrift.ppm, (unsigned long long)(timerUs / 1000),
                (unsigned long long)(stretched / 1000));
  return stretched;
}

// First wake after the entry: the RTC wall clock reads what the drifting RC
// would have measured, measured = real * (1 + ppm).
static void devDriftApplyOnWake() {
  if (!devDriftIs(kDevDriftInFlight)) return;
  const int64_t realUs = (int64_t)(esp_clk_rtc_time() - s_devDrift.entryRtcUs);
  const int64_t shiftUs = (int64_t)((long double)realUs * s_devDrift.ppm / 1e6L);
  const int64_t now = rawWallUs() + shiftUs;
  struct timeval tv{(time_t)(now / 1000000LL), (suseconds_t)(now % 1000000LL)};
  settimeofday(&tv, nullptr);
  Serial.printf("[sleep-drift] wake: real_slept_ms=%lld clock_shift_ms=%lld\n",
                (long long)(realUs / 1000), (long long)(shiftUs / 1000));
  devDriftClear();
}
#endif

// Seconds from now to `targetEpoch` on the clock this board will show after
// wake. The raw RTC wall clock carries the RC slow clock's error for everything
// slept since prepareForDeepSleep(); core::time::init() removes the learned
// part of it on the final boot. Staging must measure with that same corrected
// clock, otherwise a slow RC (negative ppm) lets the raw clock fall behind and
// the board boots after the alarm minute its own corrected clock then shows.
static int64_t secondsToTarget(int64_t targetEpoch) {
  const int64_t estUs = core::time::sleepCorrectedWallUs(rawWallUs());
  return targetEpoch - estUs / 1000000LL;
}

// Arms the staged timer toward `targetEpoch`; returns the armed duration (us).
static int64_t armScheduledTimer(int64_t targetEpoch) {
  const int64_t remaining = secondsToTarget(targetEpoch);
  const int64_t stage = core::time::scheduledWakeStageSeconds(remaining);
  // Already inside the lead window: wake almost at once and boot.
  const int64_t trueUs = (stage > 0 ? stage : 1) * 1000000LL;
  // The stage is in true seconds; the RC timer runs at the learned rate.
  uint64_t timerUs = (uint64_t)core::time::trueToSleepMeasuredUs(trueUs, core::time::sleepDriftPpm());
  if (timerUs < 1000000ULL) timerUs = 1000000ULL;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  timerUs = devDriftStretchTimer(timerUs);
#endif
  esp_sleep_enable_timer_wakeup(timerUs);
  return (int64_t)timerUs;
}

void armDeepSleepWake(int64_t targetEpoch) {
  s_scheduledWake = ScheduledWake{targetEpoch, ~targetEpoch};
  // Entry: start a fresh trace for this night.
  s_trace = SleepTrace{};
  s_trace.magic = kSleepTraceMagic;
  s_trace.target = targetEpoch > 0 ? targetEpoch : 0;
  s_trace.ppm = core::time::sleepDriftPpm();
  const int64_t armed = targetEpoch > 0 ? armScheduledTimer(targetEpoch) : -1;
  traceAppend(TraceEvent::Enter, armed);
}

void printSleepTrace(bool toTelemetry) {
  if (!traceValid()) {
    Serial.println("[sleep-trace] none recorded");
    return;
  }
  const int64_t nowUs = rawWallUs();
  const int64_t target = s_trace.target;
  // Logged after core::time::init(): the clock is already corrected here.
  auto emit = [toTelemetry](const char* line) {
    if (toTelemetry) LOGI("sleep", "%s", line);
    else Serial.println(line);
  };
  char line[200];
  snprintf(line, sizeof(line),
           "[sleep-trace] target=%lld ppm=%ld entries=%u dropped=%u now=%lld.%03lld late_ms=%lld",
           (long long)target, (long)s_trace.ppm, (unsigned)s_trace.count, (unsigned)s_trace.dropped,
           (long long)(nowUs / 1000000LL), (long long)((nowUs / 1000) % 1000),
           target > 0 ? (long long)(nowUs / 1000 - target * 1000) : 0LL);
  emit(line);
  for (uint8_t i = 0; i < s_trace.count; ++i) {
    const SleepTraceEntry& e = s_trace.entries[i];
    snprintf(line, sizeof(line),
             "[sleep-trace] #%u %s cause=%u raw=%lld.%03lld rem_raw_ms=%lld rem_est_ms=%lld "
             "armed_ms=%ld rtc_ms=%lu cal=%lu",
             (unsigned)i, traceEventName(e.event), (unsigned)e.cause,
             (long long)(e.rawMs / 1000), (long long)(e.rawMs % 1000),
             target > 0 ? (long long)(target * 1000 - e.rawMs) : 0LL,
             target > 0 ? (long long)(target * 1000 - e.estMs) : 0LL,
             (long)e.armedMs, (unsigned long)e.rtcMs, (unsigned long)e.cal);
    emit(line);
  }
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Survives deep sleep across spurious non-button EXT0 wakes so `power shutdown-test`
// never loses its temporary RTC wakeup timer when USB/charger edges fire.
struct DevShutdownWake {
  uint64_t deadlineRtcUs;
  uint64_t check;
};
static constexpr uint64_t kDevShutdownWakeSalt = 0x5445535457414B45ULL;  // "TESTWAKE"
static RTC_NOINIT_ATTR DevShutdownWake s_devShutdownWake;

static uint64_t devShutdownWakeDeadlineUs() {
  return s_devShutdownWake.check == (s_devShutdownWake.deadlineRtcUs ^ kDevShutdownWakeSalt)
             ? s_devShutdownWake.deadlineRtcUs
             : 0ULL;
}

void clearDevShutdownTestWake() {
  s_devShutdownWake = DevShutdownWake{0ULL, 0ULL};
}

esp_err_t armDevShutdownTestWake(uint64_t durationUs) {
  if (durationUs == 0ULL) {
    clearDevShutdownTestWake();
    return ESP_OK;
  }
  uint64_t deadline = esp_clk_rtc_time() + durationUs;
  if (deadline == 0ULL) deadline = 1ULL;
  s_devShutdownWake = DevShutdownWake{deadline, deadline ^ kDevShutdownWakeSalt};
  return esp_sleep_enable_timer_wakeup(durationUs);
}
#endif

// Survives deep sleep: what the night looked like, logged after the next full
// boot so the uploaded device logs show it. Garbage after power loss, so every
// field is covered by the check word.
struct DeepSleepLog {
  int64_t enteredEpoch;
  uint32_t ignoredWakes, alarmStages, parkedInputs;
  uint8_t enteredPercent;
  uint32_t check;
};
static RTC_NOINIT_ATTR DeepSleepLog s_night;
static const char* s_wakeKind = nullptr;

static uint32_t nightCheck(const DeepSleepLog& n) {
  return ~((uint32_t)n.enteredEpoch ^ (uint32_t)((uint64_t)n.enteredEpoch >> 32) ^
           (n.ignoredWakes * 31u) ^ (n.alarmStages * 131u) ^ (n.parkedInputs * 7u) ^
           ((uint32_t)n.enteredPercent << 24) ^ 0x5AFE51EEu);
}
static bool nightValid() { return s_night.check == nightCheck(s_night); }
static void countNight(uint32_t DeepSleepLog::*field) {
  if (!nightValid()) return;
  s_night.*field += 1;
  s_night.check = nightCheck(s_night);
}

void noteDeepSleepEntry(uint8_t batteryPercent, uint32_t parkedInputs) {
  s_night = DeepSleepLog{(int64_t)::time(nullptr), 0, 0, parkedInputs, batteryPercent, 0};
  s_night.check = nightCheck(s_night);
}

void reportDeepSleep() {
  if (!nightValid()) return;
  const int64_t now = (int64_t)::time(nullptr);
  // 2023-11-14 or later on both ends means the clock was valid throughout.
  const long long slept = (s_night.enteredEpoch > 1700000000 && now > s_night.enteredEpoch)
                              ? (long long)(now - s_night.enteredEpoch) : -1;
  LOGI("sleep", "deep sleep report: slept_s=%lld entered_pct=%u ignored_wakes=%lu "
                "alarm_stages=%lu parked=0x%06lX wake=%s",
       slept, (unsigned)s_night.enteredPercent, (unsigned long)s_night.ignoredWakes,
       (unsigned long)s_night.alarmStages, (unsigned long)s_night.parkedInputs,
       s_wakeKind ? s_wakeKind : "other");
  s_night.check = ~nightCheck(s_night);  // Report once.
  printSleepTrace(true);
}

struct SleepInputs { uint8_t port0, port2, check; };
static RTC_NOINIT_ATTR SleepInputs s_sleepInputs;

int64_t alarmWakeTarget() {
  return (s_wakeKind && strcmp(s_wakeKind, "alarm") == 0) ? scheduledWakeEpoch() : 0;
}

void rememberSleepInputs(uint8_t port0, uint8_t port2) {
  s_sleepInputs = SleepInputs{port0, port2, (uint8_t)~(port0 ^ port2)};
}

static void resumeDeepSleep(TraceEvent why) {
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  (void)hal::sleep_pins::armExpanderWake();
  const int64_t target = scheduledWakeEpoch();
  const int64_t armed = target > 0 ? armScheduledTimer(target) : -1;
  traceAppend(why, armed);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  const uint64_t devDeadline = devShutdownWakeDeadlineUs();
  if (devDeadline != 0ULL) {
    const uint64_t nowUs = esp_clk_rtc_time();
    if (nowUs >= devDeadline) {
      clearDevShutdownTestWake();
      s_wakeKind = "test-timer";
      Serial.println("[power-control] dev shutdown-test timer elapsed; booting");
      return;
    }
    const uint64_t remainingUs = devDeadline - nowUs;
    (void)esp_sleep_enable_timer_wakeup(remainingUs);
  }
#endif
#if defined(CONFIG_RTC_CLK_SRC_INT_8MD256) && CONFIG_RTC_CLK_SRC_INT_8MD256
  // IDF 5.4.2 bug: the bootloader already selects RC_FAST_D256, so on app boot
  // rtc_clk_slow_src_set() sees clk_src_before_switch == RC_FAST_D256 and never
  // increments s_sleep_sub_mode_ref_cnt[ESP_SLEEP_RTC_USE_RC_FAST_MODE]. Then
  // deep_sleep_start() forces RTC_SLEEP_PD_INT_8M (overriding esp_sleep_pd_config)
  // unless ESP_SLEEP_RTC_USE_RC_FAST_MODE is active, freezing the 8MD256 RTC
  // timer at 0 Hz. Hold both RC_FAST domain and sub-mode ON here (before
  // core::time::init() has run). ESP32-S3 always retains RTC_SLOW_MEM in deep sleep.
  (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RC_FAST, ESP_PD_OPTION_ON);
  (void)esp_sleep_sub_mode_config(ESP_SLEEP_RTC_USE_RC_FAST_MODE, true);
#if defined(SOC_PM_SUPPORT_RTC_SLOW_MEM_PD) && SOC_PM_SUPPORT_RTC_SLOW_MEM_PD
  (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_SLOW_MEM, ESP_PD_OPTION_ON);
#endif
#endif
  Serial.flush();
  esp_deep_sleep_start();
}

// TCA6424A has a shared interrupt and no per-input mask. Reject non-button wakes
// before its begin() resets output registers or any accessory rail is enabled.
static void filterDeepSleepWake() {
  const auto cause=esp_sleep_get_wakeup_cause();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if (esp_reset_reason() == ESP_RST_DEEPSLEEP) devDriftApplyOnWake();
  else devDriftClear();
#endif
  if(cause==ESP_SLEEP_WAKEUP_TIMER) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (devShutdownWakeDeadlineUs() != 0ULL) {
      clearDevShutdownTestWake();
      s_wakeKind = "test-timer";
      return;
    }
#endif
    // An early stage of a scheduled wake: go back down before any rail or the
    // screen comes up. Only the final stage continues into a normal boot.
    const int64_t target=scheduledWakeEpoch();
    if(target>0 && core::time::scheduledWakeStageSeconds(secondsToTarget(target))>0) {
      Serial.println("[power-control] scheduled wake stage; sleeping on");
      countNight(&DeepSleepLog::alarmStages);
      resumeDeepSleep(TraceEvent::Stage);
    }
    s_wakeKind="alarm";
    traceAppend(TraceEvent::Boot, -1);
    return;
  }
  if(cause!=ESP_SLEEP_WAKEUP_EXT0) return;
  Wire.begin(SDA_PIN,SCL_PIN);
  Wire.setTimeOut(50);
  auto readPort=[](uint8_t port,uint8_t& value) {
    Wire.beginTransmission(0x22); Wire.write(port);
    if(Wire.endTransmission(false)!=0 || Wire.requestFrom(0x22,1)!=1) return false;
    value=(uint8_t)Wire.read(); return true;
  };
  uint8_t first=0xff,second=0xff;
  const bool firstOk=readPort(1,first);
  delay(15);
  const bool secondOk=readPort(1,second);
  if(firstOk && secondOk && (~first&~second&core::sleep_wake::kButtonMask)) {
    Serial.println("[power-control] button accepted after deep sleep");
    s_wakeKind="button";
    traceAppend(TraceEvent::Boot, -1);
    return;
  }
  uint8_t port0=0,port2=0,unused;
  const bool port0Ok=readPort(0,port0),port2Ok=readPort(2,port2);
  readPort(1,unused);
  // Nothing but the buttons changed: a quick tap, already released by now.
  const bool remembered=s_sleepInputs.check==(uint8_t)~(s_sleepInputs.port0^s_sleepInputs.port2);
  if(port0Ok && port2Ok && remembered &&
     port0==s_sleepInputs.port0 && port2==s_sleepInputs.port2) {
    Serial.println("[power-control] button tap accepted after deep sleep");
    s_wakeKind="tap";
    traceAppend(TraceEvent::Boot, -1);
    return;
  }
  if(port0Ok && port2Ok) rememberSleepInputs(port0,port2);
  Serial.println("[power-control] ignored non-button wake; accessories remain off");
  countNight(&DeepSleepLog::ignoredWakes);
  resumeDeepSleep(TraceEvent::Ignored);  // Keeps any scheduled wake; a charger edge must not lose it.
}

bool bringupMenuHardware(bool shippingWakeAuthorized) {
#if defined(ARDUINO_USB_CDC_ON_BOOT)
  Serial.setTxTimeoutMs(5);
  Serial.setTxBufferSize(2048);
#if defined(ORIGAMI_DEV_SERIAL_INPUT)
  // Desktop QA streams Kami Link frames over serial (hal::ble::serialLink*):
  // keep whole frame lines between UI-task reads.
  Serial.setRxBufferSize(4096);
#endif
#endif
  Serial.begin(115200);
#if defined(ORIGAMI_WAIT_FOR_SERIAL_ON_BOOT)
  // Development-only escape hatch for sessions that need the earliest logs.
  // Consumer firmware must not add a full second before the first UI frame.
  delay(1000);
#endif
  Serial.println("=== Origami Menu ===");
  if (!shippingWakeAuthorized) filterDeepSleepWake();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  // Reaching this point means we are performing a full boot (not returning to
  // deep sleep); clear any temporary dev shutdown-test deadline.
  clearDevShutdownTestWake();
#endif

  // A prior deep sleep or shipping park holds shared pins low. Release those
  // holds before normal bringup reconfigures the display and SD pins.
  hal::sleep_pins::releaseAfterDeepSleep();

  bool ioOk = false;
  for (uint8_t attempt = 0; attempt < 3 && !ioOk; attempt++) {
    ioOk = hal::io::begin();
    if (!ioOk) delay(150);
  }
  if (!ioOk) {
    Serial.println("FATAL: IO expander init failed");
    return false;
  }
  Serial.println("IO expander OK");
  Serial.printf("[boot-phase] io done at %lu ms\n",(unsigned long)millis());

  hal::io::setPmicHighPower();  // rev4: no-op (no PMIC strap on TCA6424A)
  hal::io::configureDefaultPins();

  // rev4: bring up VSYS FIRST. The VSYS load switch powers the audio codec, the
  // SD card and the 2V8 camera rail, so it must be on before any of the sequence
  // below. (~RESET for the expander is driven high inside hal::io::begin().)
  hal::io::setEnVsys(true);
  // Stagger inrush: configureDefaultPins() switched on the STEMMA rail and we
  // just closed the VSYS switch. Let that transient settle before stacking the
  // 2V8/1V8 regulator and SD-card inrush below. On the 500 mA-limited buck-boost
  // path, overlapping inrush sags +3V3 and can time out the shared I2C bus (263).
  delay(50);
  // Rev 4 routes the IMU, codec, and camera SCCB over the accessory controller.
  // Start it only after VSYS has released the assembled bus high/high.
  Wire1.begin(ACC_SDA_PIN, ACC_SCL_PIN);
  Wire1.setClock(100000);
  Wire1.setTimeOut(50);
  // rev4: input current limit (BQ24040 ISET2) is hard-strapped by R30 — no-op here.
  hal::io::setInputCurrentMode(hal::io::InputCurrentMode::Usb500mA);
  hal::io::enableRegulators(true, true);
  delay(100);

  hal::io::setSdEnable(true);  // rev4: no-op (SD powered from VSYS)
  delay(100);

  pinMode(LCD_CS_PIN, OUTPUT);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(LCD_CS_PIN, HIGH);
  digitalWrite(SD_CS, HIGH);

  // Rev-4 rework routes panel RST (J5.4) to GPIO45. Hold it asserted while
  // cycling the switched LCD rail, then let TFT_eSPI pulse it before init.
  // Keep the backlight OFF through panel init. TFT_eSPI no longer owns TFT_BL
  // (removed from build flags), so the LED stays dark until we ramp it below.
  // Hard-switching the backlight FET (Q2) is the biggest inrush event in bringup;
  // snapping it on during the I2C-critical window is what sags +3V3 (-> 263).
  hal::display::coldResetAndInit();

  // coldResetAndInit() creates the canvas, so hal::display::tft() now redirects
  // to that off-screen buffer. Address the controller directly here; otherwise
  // its white init fill remains visible until the UI task eventually flushes.
  // A deep-sleep wake skips the boot animation, which is what normally covers
  // this fill, so start on Home's white or unpainted rows stay as black bars.
  const bool deepSleepWake = esp_reset_reason() == ESP_RST_DEEPSLEEP;
  hal::display::directTft().fillScreen(deepSleepWake ? TFT_WHITE : TFT_BLACK);
  if (deepSleepWake) hal::display::tft().fillScreen(TFT_WHITE);

  // Keep the backlight off until main_menu has rendered and flushed the first
  // real boot-animation frame. TE is generated by the panel controller and can
  // be validated while the LEDs remain dark.
  delay(120);  // at ~53 Hz, a responsive ST7789 should produce several TE edges
  Serial.printf("Display ready dark (DISP.EN=%d DISP.BL=%d TE_edges=%lu)\n",
                hal::io::displayEnableReadback() ? 1 : 0,
                hal::io::backlightReadback() ? 1 : 0,
                (unsigned long)hal::display::teEdgeCount());

  digitalWrite(LCD_CS_PIN, HIGH);
  digitalWrite(SD_CS, HIGH);
  // SD is optional, but its card and the display share one SPI peripheral.
  // Sample card detect across a settle window for diagnostics, then perform a
  // bounded mount sequence. Attempts are intentionally not gated by card
  // detect: prior failures showed that a timing-sensitive false "absent"
  // decision could skip a healthy card for the whole boot.
  Serial.printf("[boot-phase] display done at %lu ms\n",(unsigned long)millis());
  constexpr uint8_t kSdDetectSamples = 8;
  uint8_t detectLow = 0;
  uint8_t detectHigh = 0;
  uint8_t detectFailed = 0;
  Serial.println("[boot][sd] sampling TCA P27 card detect");
  for (uint8_t sample = 0; sample < kSdDetectSamples; ++sample) {
    uint8_t port2 = 0xFF;
    uint8_t txError = 0xFF;
    uint8_t rxCount = 0;
    const bool ok = hal::io::readExpanderPort(2, &port2, &txError, &rxCount);
    if (!ok) {
      ++detectFailed;
    } else if ((port2 & 0x80u) == 0) {
      ++detectLow;
    } else {
      ++detectHigh;
    }
    Serial.printf("[boot][sd] detect sample=%u ok=%d tx=%u rx=%u port2=0x%02X P27=%d\n",
                  (unsigned)(sample + 1), ok ? 1 : 0, (unsigned)txError,
                  (unsigned)rxCount, (unsigned)port2,
                  ok ? (int)((port2 >> 7) & 1u) : -1);
    delay(20);
  }
  Serial.printf("[boot][sd] detect summary present=%u absent=%u failed=%u\n",
                (unsigned)detectLow, (unsigned)detectHigh,
                (unsigned)detectFailed);

  constexpr uint32_t kBootSdFrequencies[] = {10000000u, 1000000u};
  bool sdMounted = false;
  uint32_t finalFrequency = 0;
  for (uint8_t attempt = 0;
       attempt < (sizeof(kBootSdFrequencies) / sizeof(kBootSdFrequencies[0]));
       ++attempt) {
    if (attempt > 0) {
      // The failed probe has already been fully closed by hal::sd::begin().
      // Give the card additional power-up time before the conservative retry.
      delay(250);
    }
    const uint32_t frequency = kBootSdFrequencies[attempt];
    finalFrequency = frequency;
    Serial.printf("[boot][sd] mount attempt=%u frequency=%lu Hz\n",
                  (unsigned)(attempt + 1), (unsigned long)frequency);
    if (hal::sd::begin(frequency)) {
      sdMounted = true;
      break;
    }
  }
  Serial.printf("[boot][sd] mount=%s frequency=%lu Hz\n",
                hal::sd::mountStateName(), (unsigned long)finalFrequency);

  // Never call the Arduino SD API after a failed/skipped mount. Besides the
  // noisy VFS errors, those calls can issue more transactions on the display's
  // SPI bus while it is recovering from a failed card probe.
  if (sdMounted) {
    Serial.printf("[boot-phase] sd mounted at %lu ms\n",(unsigned long)millis());
    (void)hal::sd::ensureDir("/music");
    (void)hal::sd::ensureDir("/photos");
    (void)hal::sd::ensureDir("/recordings");
    (void)hal::sd::ensureDir("/eyes");
    (void)hal::sd::ensureDir("/boot");
    (void)hal::sd::ensureDir("/qr_debug");
  } else {
    Serial.println("[boot][sd] unavailable; continuing with flash/procedural fallbacks");
  }

  return true;
}

}  // namespace board
}  // namespace core
