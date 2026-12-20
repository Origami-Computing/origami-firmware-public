#include "core/secrets.h"
#include "core/store.h"
#include "services/onboarding_progress.h"
#include "services/outbox.h"
#include "services/stopwatch.h"
#include "services/net_actor.h"
#include "services/storage_actor.h"
#include "services/sys_hw.h"
#include "services/vibration.h"
/**
 * @file services.cpp
 * @brief Background services — split between svc_task (Core 0) and ui_task (Core 1).
 *
 * svc_task (Core 0) handles quote/cache completion, deferred OTA scheduling
 * and upload-manager work. It does not fetch releases, draw or access I2C.
 * Upload initiation may wait for network ownership before creating its worker;
 * ServiceWork admission therefore spans the complete iteration.
 *
 * Operations using Wire/Wire1 stay on ui_task (Core 1): automation input,
 * pedometer, IO expander, power gauge and codec. Camera SCCB shares these buses.
 * OTA HTTP runs through the OTA workflow on ui_task, whose stack is sized for
 * TLS. The background task posts a navigation request instead.
 *
 * NOTE: hal::ble::service() was moved BACK to ui_task. BLE service does SD
 * file writes (via lockSpi) for BLE file transfer. When it ran on svc_task
 * (Core 0) it held the SPI mutex concurrently with ui_task's display flush,
 * causing the display to freeze until BLE released SPI.
 *
 * ui_task (Core 1, priority 5) — see main_menu.cpp — owns everything else:
 *   automation (I2C), steps (I2C), idle/sleep policy, nav pipeline, draw.
 */

#include "services.h"
#include "services/phone_link.h"
#include "services/video_hotspot.h"
#include <esp_attr.h>
#include <esp_system.h>
#include "core/release_policy.h"
#include "services/background_network.h"

#include <Arduino.h>
#include <atomic>
#include <Wire.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#if defined(CONFIG_RTC_CLK_SRC_INT_8MD256) && CONFIG_RTC_CLK_SRC_INT_8MD256
#include <esp_private/esp_sleep_internal.h>
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "hal/hal_tasks.h"
#include "widgets/sync.h"

#include "core/health_policy.h"
#include "services/uploads.h"
#include "config/app_config.h"
#include "services/automation.h"
#include "core/menu_config.h"
#include "services/net_poll.h"
#include "services/ota_client.h"
#include "core/sleep_timer.h"
#include "core/watchdog.h"
#include "core/board_time.h"
#include "services/morning_quote.h"
#include "core/power_button.h"
#include "hal/hal_audio.h"
#include "hal/hal_ble.h"
#include "hal/hal_camera.h"
#include "hal/hal_display.h"
#include "hal/hal_imu.h"
#include "services/imu_sensor_calibration.h"
#include "core/board_bringup.h"
#include "core/clock_retention.h"
#include "core/sleep_wake.h"
#include "hal/sleep_pins.h"
#include "core/telemetry.h"
#include "hal/hal_io.h"
#include "hal/hal_power.h"
#include "hal/fuel_gauge_workaround.h"
#include "hal/hal_sd.h"
#include "hal/hal_wifi.h"
#include "nav_handler.h"
#include "Pins.h"
#include "sfx/sfx_lib.h"
#include "ui/home_eyes.h"
#include "ui/kami_motion.h"

namespace services {

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------

// UI and Agent transport publish activity; the UI reads it for idle policy.
static std::atomic<uint32_t> s_lastActivityMs{0};

// One coalesced OTA prompt, produced by svc_task and consumed by ui_task.
static std::atomic<bool> s_updatePrompt{false};

// Published once setup() finishes startBackgroundTasks() (after initPermanent).
static std::atomic<bool> s_setupComplete{false};

// Upload rate-limit (svc_task only).
static uint32_t s_uploadTickMs = 0;

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool setupComplete() {
    return s_setupComplete.load(std::memory_order_acquire);
}

void notifyUserActivity() {
    s_lastActivityMs = millis();
}

uint32_t lastActivityMs() {
    return s_lastActivityMs.load();
}

bool takeUpdatePrompt() {
    return s_updatePrompt.exchange(false);
}

// ---------------------------------------------------------------------------
// Battery sleep — must be called from ui_task (calls NavHandler + Wire).
// ---------------------------------------------------------------------------

static bool wakeButtonHeld() {
    return core::power_button::wakeRequested(hal::io::readButtonA(),hal::io::readButtonB(),
                                             hal::io::readButtonC());
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void testUpdatePrompt() { s_updatePrompt.store(true); }
static uint32_t s_sleepTestWakeAt=0;
static uint32_t s_shallowTestMs=0;
void armSleepTestWake(uint32_t delayMs) { s_sleepTestWakeAt=millis()+delayMs; }
static bool s_sleepDrainForTest=true;
void setSleepUploadDrainForTest(bool enabled) { s_sleepDrainForTest=enabled; }
static bool s_sleepReserveForTest=true;
void setSleepBleReserveForTest(bool enabled) { s_sleepReserveForTest=enabled; }
// Dev wake report: the USB serial link is stale after light sleep until the
// host reopens it, so repeat one summary line (the tail a reopen still reads).
static uint32_t s_wakeAt=0, s_wakeBleAt=0, s_wakeWifiAt=0, s_wakeReportAt=0;
static void serviceWakeReport(uint32_t now) {
    if (!s_wakeAt) return;
    if (!s_wakeBleAt && hal::ble::started()) s_wakeBleAt = now | 1u;
    if (!s_wakeWifiAt && hal::wifi::connected()) s_wakeWifiAt = now | 1u;
    if (now - s_wakeReportAt < 5000u) return;
    s_wakeReportAt = now;
    Serial.printf("[wake-report] since_wake=%lu ms ble_up_at=%ld ms wifi_up_at=%ld ms ble=%u wifi=%u largest_internal=%u\n",
                  (unsigned long)(now - s_wakeAt), s_wakeBleAt ? (long)(s_wakeBleAt - s_wakeAt) : -1L,
                  s_wakeWifiAt ? (long)(s_wakeWifiAt - s_wakeAt) : -1L, hal::ble::started() ? 1u : 0u,
                  hal::wifi::connected() ? 1u : 0u,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (now - s_wakeAt > 180000u) s_wakeAt = 0;
}

// Dev sleep/wake soak ('power soak N'): cycles mix idle, after a hotspot
// session (test-* item) and whatever relay the phone has open. Stats live in
// RTC memory so a panic/reset mid-soak is counted; a summary line repeats
// because the USB link is only readable after the host reopens it.
struct SoakState {
    uint32_t magic, total, done, resets, lastReset, maxBleMs, maxWifiMs, bleDown, relayCycles, hotspotCycles;
    uint16_t bleMs[40], wifiMs[40];
};
static RTC_NOINIT_ATTR SoakState s_soak;
static constexpr uint32_t kSoakMagic = 0x534F414B;   // "SOAK"
enum class SoakPhase : uint8_t { Idle, Prepare, HotspotWait, Sleep, Woke };
static SoakPhase s_soakPhase = SoakPhase::Idle;
static uint32_t s_soakAt = 0, s_soakReportAt = 0;
static bool s_soakChecked = false;
bool doBatterySleep();
void startSleepSoak(uint32_t cycles) {
    memset(&s_soak, 0, sizeof(s_soak));
    s_soak.magic = kSoakMagic; s_soak.total = cycles > 40 ? 40 : cycles;
    s_soakPhase = SoakPhase::Prepare; s_soakAt = millis();
    Serial.printf("[soak] start cycles=%lu\n", (unsigned long)s_soak.total);
}
static void soakReport(uint32_t now, bool force) {
    if (s_soak.magic != kSoakMagic || (!force && now - s_soakReportAt < 5000u)) return;
    s_soakReportAt = now;
    char ble[200] = "", wifi[200] = "";
    size_t b = 0, w = 0;
    for (uint32_t i = 0; i < s_soak.done && i < 40; ++i) {
        b += snprintf(ble + b, sizeof(ble) - b, "%u%s", (unsigned)s_soak.bleMs[i] * 10u, i + 1 < s_soak.done ? "," : "");
        w += snprintf(wifi + w, sizeof(wifi) - w, "%u%s", (unsigned)s_soak.wifiMs[i] * 10u, i + 1 < s_soak.done ? "," : "");
        if (b >= sizeof(ble) - 8 || w >= sizeof(wifi) - 8) break;
    }
    Serial.printf("[soak] done=%lu/%lu hotspot=%lu relay=%lu ble_down=%lu resets=%lu last_reset=%lu max_ble_ms=%lu max_wifi_ms=%lu ble_ms=[%s] wifi_ms=[%s]\n",
                  (unsigned long)s_soak.done, (unsigned long)s_soak.total, (unsigned long)s_soak.hotspotCycles,
                  (unsigned long)s_soak.relayCycles, (unsigned long)s_soak.bleDown, (unsigned long)s_soak.resets,
                  (unsigned long)s_soak.lastReset, (unsigned long)s_soak.maxBleMs, (unsigned long)s_soak.maxWifiMs, ble, wifi);
}
static void serviceSleepSoak(uint32_t now) {
    if (!s_soakChecked) {   // first tick after boot: a soak that was running means a reset mid-soak
        s_soakChecked = true;
        if (s_soak.magic == kSoakMagic && s_soak.done < s_soak.total) {
            ++s_soak.resets; s_soak.lastReset = (uint32_t)esp_reset_reason();
            Serial.printf("[soak] !!! reset during soak at cycle %lu reason=%lu\n", (unsigned long)s_soak.done + 1,
                          (unsigned long)s_soak.lastReset);
            s_soak.total = s_soak.done;   // stop; the summary keeps the evidence
        }
    }
    soakReport(now, false);
    if (s_soakPhase == SoakPhase::Idle) return;
    switch (s_soakPhase) {
    case SoakPhase::Prepare: {
        if (now - s_soakAt < 15000u) return;   // settle: BLE/Wi-Fi/relay steady
        if (s_soak.done >= s_soak.total) { s_soakPhase = SoakPhase::Idle; soakReport(now, true); Serial.println("[soak] finished"); return; }
        if (s_soak.done % 3 == 1) {
            const char* ids[1] = {"test-qa-valid.avi"};
            const char* reason = "";
            const auto r = services::video_hotspot::start(ids, 1, false, &reason, true);
            Serial.printf("[soak] cycle %lu: hotspot start=%s\n", (unsigned long)s_soak.done + 1,
                          services::video_hotspot::startResultName(r));
            if (r == services::video_hotspot::StartResult::Accepted) { ++s_soak.hotspotCycles; s_soakPhase = SoakPhase::HotspotWait; s_soakAt = now; return; }
        }
        s_soakPhase = SoakPhase::Sleep;
        return;
    }
    case SoakPhase::HotspotWait:
        if (now - s_soakAt < 6000u) return;   // AP up, item hashed
        s_soakPhase = SoakPhase::Sleep;
        return;
    case SoakPhase::Sleep:
        if (services::phone_link::agentRelayOpen()) ++s_soak.relayCycles;
        Serial.printf("[soak] cycle %lu: sleep (relay=%u hotspot=%u)\n", (unsigned long)s_soak.done + 1,
                      services::phone_link::agentRelayOpen() ? 1u : 0u, services::video_hotspot::active() ? 1u : 0u);
        armSleepTestWake(12000);
        s_shallowTestMs = 3600000;
        s_soakPhase = SoakPhase::Woke;
        (void)doBatterySleep();       // returns after wake (finishWake sets s_wakeAt)
        s_soakAt = millis();
        return;
    case SoakPhase::Woke: {
        const bool ble = s_wakeBleAt != 0, wifi = s_wakeWifiAt != 0;
        if ((!ble || !wifi) && now - s_soakAt < 60000u) return;
        const uint32_t i = s_soak.done;
        const uint32_t bms = ble ? s_wakeBleAt - s_wakeAt : 60000u, wms = wifi ? s_wakeWifiAt - s_wakeAt : 60000u;
        if (i < 40) { s_soak.bleMs[i] = uint16_t(bms / 10u); s_soak.wifiMs[i] = uint16_t(wms / 10u); }
        if (!ble) ++s_soak.bleDown;
        if (bms > s_soak.maxBleMs) s_soak.maxBleMs = bms;
        if (wms > s_soak.maxWifiMs) s_soak.maxWifiMs = wms;
        ++s_soak.done;
        Serial.printf("[soak] cycle %lu woke: ble=%lu ms wifi=%lu ms\n", (unsigned long)i + 1, (unsigned long)bms, (unsigned long)wms);
        s_soakPhase = SoakPhase::Prepare; s_soakAt = now;
        return;
    }
    default: return;
    }
}
#endif
static bool testWakeDue() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if(s_sleepTestWakeAt && (int32_t)(millis()-s_sleepTestWakeAt)>=0) return true;
#endif
    return false;
}
static bool sleepWakeRequested() {
    return testWakeDue() || wakeButtonHeld() || services::automation::shouldExitBatterySleepLoop();
}

// One read of all three expander ports. Reading every port also releases the
// shared ~INT line, so a level-triggered wake cannot spin on a stale edge.
static bool readSleepInputs(core::sleep_wake::Inputs& out) {
    return hal::io::readExpanderInputs(&out.port0, &out.port1, &out.port2);
}

static void safeOffAccessoryOutputs() {
    hal::display::setBacklight(false);
    digitalWrite(LCD_RESET_PIN, LOW);
    hal::display::setEnabled(false);
    hal::io::setCameraPwdn(true);
    hal::io::setCameraReset(false);
    hal::io::enableRegulators(false, false);
    hal::io::setAudioReset(true);
    hal::io::setStemmaPower(false);
    hal::io::setVibration(false);
    hal::io::setEnVsys(false);
    hal::io::parkSwitchedRailInputs();
}

// Charger status lines are open drain and float on battery unless the board
// biases them; SD detect follows VSYS, now off. Deep sleep wakes only on buttons
// and the alarm timer, so park whichever of these floats.
static constexpr uint32_t kDeepSleepParkCandidates =
    (1u << IOX_CHARGER_PG) | (1u << IOX_CHARGER_CHG) | (1u << IOX_SD_DETECT);

static void waitForPowerSwitchRelease() {
    Serial.println("[power-switch] waiting for SW1 release before deep sleep");
    while (hal::io::readPowerSwitch()) {
        core::watchdog::feed();
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    delay(50);
    uint8_t p0 = 0, p1 = 0, p2 = 0;
    (void)hal::io::readExpanderInputs(&p0, &p1, &p2);
    (void)hal::io::buttonInterruptPending();
    core::board::rememberSleepInputs(p0, p2);
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
static uint64_t s_shutdownTestWakeUs = 0;
#endif

// Radios paused and the root closed: switch accessories off and sleep. No return.
[[noreturn]] static void enterDeepSleep(int64_t wakeEpoch) {
    const uint8_t batteryPercent = hal::power::read().battery_percent;
    services::sys_hw::pauseForSleep();
    services::automation::prepareForBatterySleep();
    services::phone_link::prepareForSleep();
    services::stopwatch::prepareForDeepSleep();
    hal::wifi::powerDown();
    hal::ble::shutdownForSleep(false);
    hal::camera::deinit();
    hal::audio::deinitMic();
    // Flush all pending async NVS writes, /kami/outbox.log appends, and telemetry journal
    // records strictly on storage_task before unmounting SD and cutting power rails.
    (void)services::storage_actor::flush(3000u);
    hal::sd::end();

    safeOffAccessoryOutputs();
    delay(10);  // Let VSYS fall before testing SD detect against it.
    const uint32_t parked = hal::io::parkFloatingInputs(kDeepSleepParkCandidates);
    Serial.printf("[power-switch] parked floating inputs 0x%06lX\n", (unsigned long)parked);
    waitForPowerSwitchRelease();
    core::watchdog::unsubscribe();

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    core::board::armDeepSleepWake(wakeEpoch);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (s_shutdownTestWakeUs) {
        const esp_err_t timer = core::board::armDevShutdownTestWake(s_shutdownTestWakeUs);
        Serial.printf("[power-shutdown-test] timer_us=%llu result=%d\n",
                      (unsigned long long)s_shutdownTestWakeUs, (int)timer);
    } else {
        core::board::clearDevShutdownTestWake();
    }
#endif
    core::board::noteDeepSleepEntry(batteryPercent, parked);
    const esp_err_t ext0 = hal::sleep_pins::armExpanderWake();
    hal::sleep_pins::parkForRailsOff();
    Serial.printf("[power-switch] deep sleep now; wake on TCA_INT_N GPIO1 low, ext0=%d\n",
                  (int)ext0);
    core::time::prepareForDeepSleep();
#if defined(CONFIG_RTC_CLK_SRC_INT_8MD256) && CONFIG_RTC_CLK_SRC_INT_8MD256
    // Defense in depth for IDF 5.4.2 deep_sleep_start(): force_pd_flags sets
    // RTC_SLEEP_PD_INT_8M unconditionally unless ESP_SLEEP_RTC_USE_RC_FAST_MODE
    // is active. Keep both RC_FAST domain and sub-mode ON across deep sleep so
    // the 8MD256 RTC clock and timer wakes never freeze at 0 Hz.
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RC_FAST, ESP_PD_OPTION_ON);
    (void)esp_sleep_sub_mode_config(ESP_SLEEP_RTC_USE_RC_FAST_MODE, true);
#if defined(SOC_PM_SUPPORT_RTC_SLOW_MEM_PD) && SOC_PM_SUPPORT_RTC_SLOW_MEM_PD
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_SLOW_MEM, ESP_PD_OPTION_ON);
#endif
#endif
    Serial.flush();
    delay(100);
    esp_deep_sleep_start();
    for (;;) {}
}

void doPowerSwitchShutdown(int64_t wakeEpoch) {
    static bool s_shuttingDown = false;
    if (s_shuttingDown) return;
    s_shuttingDown = true;

    Serial.println("[power-switch] SW1 press -> controlled accessory shutdown");
    core::watchdog::unsubscribe();

    auto& nav = NavHandler::instance();
    App* root = nav.root();
    nav.shutdown(); // Includes waiting for OTA cancellation; releases app reservations.
    core::watchdog::subscribe();
    core::watchdog::feed();

    services::background_network::RadioPause network;
    const auto paused = network.acquire();
    if (paused != services::background_network::RadioPause::Result::Acquired) {
        Serial.printf("[power-switch] shutdown deferred: background %s busy\n",
                      services::background_network::resultName(paused));
        if (root) nav.init(root);
        nav.armInputBlock(400u);
        hal::input::suppressUntilButtonsReleased();
        notifyUserActivity();
        s_shuttingDown = false;
        return;
    }
    Serial.println("[power-switch] network quiescent");
    enterDeepSleep(wakeEpoch);
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void testPowerSwitchShutdown(uint32_t wakeSeconds) {
    // USB bench only: real accessory shutdown and deep sleep, with an added
    // temporary RTC timer so verification does not depend on a physical press.
    if (wakeSeconds < 1u || wakeSeconds > 3600u) wakeSeconds = 8u;
    if (!s_setupComplete.load(std::memory_order_acquire) || !hal::wifi::taskBooted()) {
        Serial.println("[power-shutdown-test] waiting for boot setup to finish...");
        const uint32_t waitStart = millis();
        while ((!s_setupComplete.load(std::memory_order_acquire) || !hal::wifi::taskBooted()) &&
               (uint32_t)(millis() - waitStart) < 10000u) {
            core::watchdog::feed();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (!s_setupComplete.load(std::memory_order_acquire)) {
            Serial.println("[power-shutdown-test] deferred: setup() not complete");
            return;
        }
    }
    s_shutdownTestWakeUs = (uint64_t)wakeSeconds * 1000000ULL;
    Serial.printf("[power-shutdown-test] real shutdown; automatic wake in %lu seconds epoch=%ld\n",
                  (unsigned long)wakeSeconds, (long)time(nullptr));
    doPowerSwitchShutdown();
    s_shutdownTestWakeUs = 0; // A future refusal must not arm the next real press.
}
#endif

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void testShallowSleep(uint32_t limitMs) {
    s_shallowTestMs = limitMs;
    doBatterySleep();
}

void testScheduledDeepSleep(uint32_t seconds) {
    const int64_t target = (int64_t)time(nullptr) + seconds;
    Serial.printf("[power-alarm-test] target_epoch=%lld seconds=%lu\n",
                  (long long)target, (unsigned long)seconds);
    doPowerSwitchShutdown(target);
}
#endif

bool servicePowerSwitch(uint32_t nowMs) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    serviceWakeReport(nowMs);
    serviceSleepSoak(nowMs);
#endif
    static bool initialized = false;
    static bool candidate = false;
    static bool stable = false;
    static uint32_t candidateSince = 0;
    static uint32_t lastPoll = 0;
    if ((uint32_t)(nowMs - lastPoll) < 15u) return false;
    lastPoll = nowMs;

    bool raw = false;
    if (services::sys_hw::running()) {
        const auto snap = services::sys_hw::buttonsSnapshot();
        if (!snap.valid) return false;
        raw = snap.powerSwitch;
    } else {
        raw = hal::io::readPowerSwitch();
    }
    if (!initialized) {
        initialized = true;
        candidate = stable = raw;
        candidateSince = nowMs;
        return false;
    }
    if (raw != candidate) {
        candidate = raw;
        candidateSince = nowMs;
        return false;
    }
    if (candidate != stable && (uint32_t)(nowMs - candidateSince) >= 35u) {
        stable = candidate;
        if (stable) {
            doPowerSwitchShutdown();
            return true;
        }
    }
    return false;
}

// Shallow sleep wakes instantly, so recently used devices stay in it; after this
// long the battery matters more than wake time and it moves on to deep sleep.
static constexpr uint32_t kShallowSleepMs = 60u * 60u * 1000u;
// Buttons and external power wake shallow sleep by expander interrupt, alarms
// and the deep-sleep handoff by their own timer. This backstop also paces the
// battery gauge; staying under 120 s keeps the host battery estimator from
// re-anchoring on voltage between samples.
static constexpr uint32_t kShallowBackstopMs = 60u * 1000u;
// Timer-only cadence after an interrupt storm (an input that keeps toggling).
static constexpr uint32_t kStormFallbackNapMs = 250u;
// Screen-off upload drain: the longest Wi-Fi stays up for uploads, and how long
// it may sit disconnected before the drain gives up.
static constexpr uint32_t kUploadDrainMaxMs = 15u * 60u * 1000u;
static constexpr uint32_t kUploadDrainOfflineMs = 60u * 1000u;
static constexpr uint32_t kDarkPollMs = 100u;
// Shallow sleep keeps a biased ~PG for instant plug-in wake; a floating one is
// parked and plug-in is read from the gauge's charge current instead.
static constexpr uint32_t kShallowSleepParkCandidates =
    (1u << IOX_CHARGER_PG) | (1u << IOX_CHARGER_CHG);

// Where deep sleep should aim its timer: 0 for nothing scheduled. False while an
// alarm is too close to aim at, so shallow sleep must ring it.
static bool deepSleepWakeTarget(int64_t* wakeEpoch) {
    time_t fire = 0;
    *wakeEpoch = 0;
    if (!services::automation::nextScheduledFire(&fire)) return true;
    // Without a synced clock an alarm cannot ring in shallow sleep either
    // (shouldExitBatterySleepLoop needs one), so staying shallow buys nothing.
    if (!services::automation::wallClockSynced()) return true;
    if (core::time::scheduledWakeStageSeconds((int64_t)fire - (int64_t)time(nullptr)) <= 0) return false;
    *wakeEpoch = (int64_t)fire;
    return true;
}

// Milliseconds until the next alarm should ring, or -1 when none can.
static int64_t msUntilAlarm() {
    time_t fire = 0;
    if (!services::automation::wallClockSynced() ||
        !services::automation::nextScheduledFire(&fire)) return -1;
    const int64_t seconds = (int64_t)fire - (int64_t)time(nullptr);
    return seconds <= 0 ? 0 : seconds * 1000;
}

// Upload work that justifies keeping Wi-Fi up with the screen dark.
static bool uploadWorkPending() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (!s_sleepDrainForTest) return false;
#endif
    auto* queue = services::uploads::readyQueue();
    if (!queue) return false;
    const auto c = queue->counts();
    return core::sleep_wake::uploadDrainWanted(c.active, c.pending, c.retrying);
}

// Close the eyes and switch off what a dark device does not need. Radios
// (Wi-Fi stop before BLE controller shutdown) are the caller's decision after
// RadioPause succeeds. Undone by brightenAfterSleep().
static void darkenForSleep() {
    hal::display::clearContentArea(TFT_WHITE);
    ui::home_eyes::sleepTransition(hal::display::tft());
    hal::display::setBacklight(false);
    hal::display::setPanelSleep(true);
    // Held in hardware reset; the wake chime's normal re-init releases it.
    hal::audio::powerDownForSleep();
    (void)hal::imu::setSleepMode(true);
}

static void brightenAfterSleep() {
    hal::display::setPanelSleep(false);
    hal::display::setBacklight(true);
    (void)hal::imu::setSleepMode(false);
}

// One check while dark but awake (draining uploads or retrying the radio pause).
static bool darkWakeRequested(core::sleep_wake::Inputs& before) {
    core::sleep_wake::Inputs now = before;
    if (readSleepInputs(now)) {
        const auto wake = core::sleep_wake::classify(before, now, false);
        before = now;
        if (wake != core::sleep_wake::Wake::None) return true;
    }
    return testWakeDue() || services::automation::shouldExitBatterySleepLoop();
}

// Wait in the dark for up to waitMs. True if the user or an alarm ended sleep.
static bool darkWait(core::sleep_wake::Inputs& before, uint32_t waitMs) {
    const uint32_t start = millis();
    while ((uint32_t)(millis() - start) < waitMs) {
        vTaskDelay(pdMS_TO_TICKS(kDarkPollMs));
        core::watchdog::feed();
        if (darkWakeRequested(before)) return true;
    }
    return false;
}

// Screen off, Wi-Fi and the upload worker left running until no fresh upload
// work remains. True if the user or an alarm woke the device meanwhile.
static bool drainUploadsDark(core::sleep_wake::Inputs& before) {
    const uint32_t start = millis();
    uint32_t offlineSince = 0;
    Serial.println("[sleep] screen off; Wi-Fi stays up for uploads");
    for (;;) {
        if (darkWait(before, 500u)) return true;
        const uint32_t now = millis();
        if (!uploadWorkPending()) {
            Serial.printf("[sleep] uploads drained in %lu ms\n", (unsigned long)(now - start));
            return false;
        }
        if (hal::wifi::connected()) {
            offlineSince = 0;
        } else if (!offlineSince) {
            offlineSince = now ? now : 1;
        } else if ((uint32_t)(now - offlineSince) >= kUploadDrainOfflineMs) {
            Serial.println("[sleep] upload drain stopped: Wi-Fi offline");
            return false;
        }
        if ((uint32_t)(now - start) >= kUploadDrainMaxMs) {
            Serial.println("[sleep] upload drain stopped: time limit");
            return false;
        }
    }
}

// Shared wake tail. network is null when Wi-Fi was never paused (woken during an
// upload drain). watchdogParked says whether ui_task left the task watchdog.
static void finishWake(services::background_network::RadioPause* network, bool watchdogParked) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    s_sleepTestWakeAt=0;
    s_wakeAt = millis() | 1u; s_wakeBleAt = s_wakeWifiAt = 0; s_wakeReportAt = 0;
#endif
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT0);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    hal::input::suppressUntilButtonsReleased();
    if (watchdogParked) {
        // Re-arm freeze-detection now that ui_task resumes normal looping.
        core::watchdog::subscribe();
    }
    core::watchdog::feed();

    brightenAfterSleep();
    if (network) {
        // Restore BT controller BEFORE Wi-Fi allocates runtime DRAM pools so
        // s_controllerHold hands back a contiguous block and Wi-Fi modem-sleep
        // policy immediately sees hal::ble::controllerActive() == true.
        hal::ble::restoreAfterSleep();
        hal::wifi::restore();
    }

    // The sleep loop has been reading the expander on this bus since the CPU
    // woke, so a full bus restart (and its 100 ms of settling) is only needed
    // when that read now fails.
    uint8_t p0 = 0, p1 = 0, p2 = 0;
    if (!hal::io::readExpanderInputs(&p0, &p1, &p2)) {
        Wire.end();
        Wire.begin(SDA_PIN, SCL_PIN);
        delay(50);
        if (hal::io::reinitAfterI2CRestart()) delay(50);
    }
    hal::io::restoreParkedInputs();
    services::sys_hw::resumeAfterSleep();

    hal::input::resetRotaryEncoderPins();
    hal::input::beginRotaryInterrupts();
    hal::input::resyncRotaryQuadrature();

    // Light sleep stopped I2S BCLK and the codec sat in reset, so its cached
    // config is stale. Invalidate it so the first sound after wake — the boot
    // chime here, and crucially a sleep-wake alarm ring — fully re-inits it.
    hal::audio::invalidateForWake();

    ui::kami_motion::reset();
    NavHandler::instance().reenterRoot();
    if (network) network->release();
    sfx::play(sfx::kSfxBoot);
    // Start AFTER blocking root/audio setup so the full wake sequence is visible.
    ui::kami_motion::trigger(ui::kami_expression::Action::Wake,millis());
    NavHandler::instance().armInputBlock(400u);
    NavHandler::instance().invalidateChrome();
    notifyUserActivity();
    Serial.println("[services] wake from battery sleep -> root app");
}

bool doBatterySleep() {
    services::vibration::stopAll();
    bool onExt = hal::power::externalPowerPresent(hal::power::read());
    uint32_t shallowLimitMs = kShallowSleepMs;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    const bool shallowTest = s_shallowTestMs != 0;
    if (shallowTest) { onExt = false; shallowLimitMs = s_shallowTestMs; s_shallowTestMs = 0; }
#endif
    hal::power::saveFuelWorkaroundBeforeSleep();
    (void)core::store::flushSync(2000u);
    Serial.printf("[services] sleep (timer=%lu s, extPower=%d)\n",
                  (unsigned long)core::sleep_timer::seconds(), (int)onExt);

    NavHandler::instance().prepareForSleep();

    core::sleep_wake::Inputs inputs{0xFF, 0xFF, 0xFF};
    (void)readSleepInputs(inputs);
    bool dark = false;
    if (hal::wifi::connected() && uploadWorkPending()) {
        darkenForSleep();
        dark = true;
        // The C sleep hold may still be down; only a fresh press may wake.
        while (readSleepInputs(inputs) && core::sleep_wake::buttonDown(inputs)) {
            core::watchdog::feed();
            delay(25);
        }
        hal::wifi::setScreenOffPowerSave(true);
        const bool woken = drainUploadsDark(inputs);
        hal::wifi::setScreenOffPowerSave(false);
        if (woken) {
            finishWake(nullptr, false);
            return true;
        }
    }

    services::phone_link::prepareForSleep();   // checkpoint link work before radios go
    services::background_network::RadioPause network;
    auto paused = network.acquire();
    // Already dark: a briefly busy consumer gets a few more chances rather than
    // flashing the screen back on.
    for (uint8_t retry = 0; dark && paused != services::background_network::RadioPause::Result::Acquired &&
                            retry < 5; ++retry) {
        if (darkWait(inputs, 2000u)) {
            finishWake(nullptr, false);
            return true;
        }
        paused = network.acquire();
    }
    if (paused != services::background_network::RadioPause::Result::Acquired) {
        Serial.printf("[services] sleep deferred: background %s busy\n",
                      services::background_network::resultName(paused));
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        s_sleepTestWakeAt = 0;
#endif
        if (dark) brightenAfterSleep();
        NavHandler::instance().reenterRoot();
        NavHandler::instance().armInputBlock(400u);
        hal::input::suppressUntilButtonsReleased();
        notifyUserActivity();
        return false;
    }
    Serial.println("[services] sleep network quiescent");
    services::sys_hw::pauseForSleep();
    services::automation::prepareForBatterySleep();
    (void)services::storage_actor::flush(3000u);

    if (!dark) darkenForSleep();
    // Stop Wi-Fi FIRST so its ~45 KiB internal DRAM pools are freed before
    // shutting down the BT controller and reserving s_controllerHold.
    hal::wifi::stop();
    vTaskDelay(pdMS_TO_TICKS(20));
    if (onExt) {
        // On USB power we stay awake in the busy-wait loop (no CPU light sleep),
        // so keep the permanent BT controller intact and only suspend advertising.
        hal::ble::suspend();
    } else {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        hal::ble::shutdownForSleep(s_sleepReserveForTest);   // dev: off forces the unreserved wake
#else
        hal::ble::shutdownForSleep(true);
#endif
    }

    // Ignore a stuck-low button read left over from the wake gesture.
    // The power-off hold must be released before it can count as a new wake.
    while(wakeButtonHeld()) { core::watchdog::feed(); delay(25); }

    // doBatterySleep() runs on ui_task, which is subscribed to the Task Watchdog.
    // The wait loops below intentionally park this task (busy-wait on USB, or
    // esp_light_sleep on battery) without ever feeding the WDT — so after
    // TWDT_TIMEOUT_MS the watchdog panicked and rebooted the device mid-sleep
    // ("crash in sleep", even on USB). Sleeping is deliberate, not a freeze, so
    // unsubscribe ui_task from freeze-detection for the duration and re-subscribe
    // on wake.
    core::watchdog::unsubscribe();

    if (onExt) {
        // On USB power: skip CPU light-sleep (would wake immediately via charger
        // detect). Hold backlight off until user presses a button or an alarm fires.
        // Deliberately avoid re-reading charger state inside the loop — an I2C
        // glitch returning "Off" would break out after 150 ms and restore instantly.
        while (!sleepWakeRequested()) {
            // Keep the 1 Hz battery account running while the display is asleep.
            (void)hal::power::read();
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    } else {
        // Event-driven: the expander's shared ~INT (GPIO1, ext0) wakes on any
        // input edge; the timer covers alarms, the deep-sleep handoff and the
        // battery-gauge backstop. No fixed-rate polling.
        const uint32_t shallowStartMs = millis();
        uint32_t lastGaugeMs = shallowStartMs;
        uint32_t stormStartMs = shallowStartMs;
        uint8_t stormWakes = 0;
        bool timerOnly = false;
        const uint32_t parked = hal::io::parkFloatingInputs(kShallowSleepParkCandidates);
        const bool pgParked = parked & (1u << IOX_CHARGER_PG);
        LOGI("sleep", "shallow sleep parked floating inputs 0x%06lX", (unsigned long)parked);
        (void)readSleepInputs(inputs);
        for (;;) {
            const uint32_t elapsed = millis() - shallowStartMs;
            const uint32_t nap = core::sleep_wake::napMs(
                elapsed, shallowLimitMs, timerOnly ? kStormFallbackNapMs : kShallowBackstopMs,
                msUntilAlarm());
            esp_sleep_enable_timer_wakeup((uint64_t)nap * 1000ULL);
            if (timerOnly) esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT0);
            else (void)hal::sleep_pins::armExpanderWake();
            Serial.flush();
            hal::sleep_pins::holdForLightSleep();
            esp_light_sleep_start();
            hal::sleep_pins::releaseAfterLightSleep();
            const bool interruptWake = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0;

            core::sleep_wake::Inputs now = inputs;
            if (readSleepInputs(now)) {
                const auto wake = core::sleep_wake::classify(inputs, now, interruptWake);
                inputs = now;
                if (wake != core::sleep_wake::Wake::None) {
                    Serial.printf("[sleep] wake: %s\n",
                                  wake == core::sleep_wake::Wake::Button ? "button" : "power");
                    break;
                }
            }
            if (interruptWake && !timerOnly) {
                // Some input that never classifies as a wake keeps toggling.
                if ((uint32_t)(millis() - stormStartMs) > core::sleep_wake::kInterruptStormWindowMs) {
                    stormStartMs = millis();
                    stormWakes = 0;
                }
                if (++stormWakes > core::sleep_wake::kInterruptStormWakes) {
                    timerOnly = true;
                    Serial.printf("[sleep] expander interrupt storm p0=%02X p1=%02X p2=%02X; timer-only naps\n",
                                  inputs.port0, inputs.port1, inputs.port2);
                }
            }
            if (testWakeDue() || services::automation::shouldExitBatterySleepLoop()) break;
            if ((uint32_t)(millis() - lastGaugeMs) >= kShallowBackstopMs) {
                (void)hal::power::read();  // Battery gauge sample for the sleep account.
                lastGaugeMs = millis();
                hal::power::FuelGaugeTelemetry gauge{};
                if (pgParked && hal::power::readFuelGauge(gauge) &&
                    core::sleep_wake::gaugeShowsCharging(gauge.current_ma)) {
                    Serial.printf("[sleep] wake: power (gauge %d mA)\n", (int)gauge.current_ma);
                    break;
                }
            }
            int64_t wakeEpoch = 0;
            if ((uint32_t)(millis() - shallowStartMs) >= shallowLimitMs &&
                deepSleepWakeTarget(&wakeEpoch)) {
                // Straight down with the radios still paused and the screen dark.
                Serial.printf("[services] shallow sleep -> deep sleep wake_epoch=%lld\n",
                              (long long)wakeEpoch);
                NavHandler::instance().shutdown();
                enterDeepSleep(wakeEpoch);
            }
        }
    }

    finishWake(&network, true);
    return true;
}

// ---------------------------------------------------------------------------
// Periodic service housekeeping — runs inside Core-0 `net_task` (replaces
// retired 6 KiB `svc` task). NO I2C, NO NavHandler, NO display.
// ---------------------------------------------------------------------------

static void serviceHousekeepingStep(uint32_t now) {
    services::background_network::ServiceWork work;
    if (!work) return;

    // Process completed agent text replies and persist quotes off ui_task.
    services::morning_quote::serviceBackground(now);

    const auto backgroundPolicy = core::health::backgroundPolicy();

    // ---- OTA auto-check ---------------------------------------------------
    if (core::release_policy::productionOnly) {
        if (services::automation::otaUpdateRequested()) {
            services::automation::clearOtaRequest();
            Serial.println("[ota] remote update ignored: open Update Firmware manually");
        }
    } else if (!s_updatePrompt.load()) {
        if (services::automation::otaUpdateRequested()) {
            services::automation::clearOtaRequest();
            s_updatePrompt.store(true);
        } else if (hal::wifi::connected() &&
                   backgroundPolicy.allowAutomaticUpdate) {
            static uint32_t s_otaCheckMs = 0;
            if (s_otaCheckMs == 0) s_otaCheckMs = now;
            if ((uint32_t)(now - s_otaCheckMs) >= OTA_AUTO_CHECK_INTERVAL_MS) {
                s_otaCheckMs = now;
                s_updatePrompt.store(true);
            }
        }
    }

    // ---- Upload discovery & deferred poller admission ---------------------
    if (core::health::backgroundPolicy().allowUploads) {
        if ((uint32_t)(now - s_uploadTickMs) >= 250u) {
            s_uploadTickMs = now;
            services::uploads::ensureInit();
            services::uploads::tick();
            services::background_network::tick();
        }
    }
}

// ---------------------------------------------------------------------------
// init
// ---------------------------------------------------------------------------

void init() {
    s_lastActivityMs = millis();

    services::imu_sensor_calibration::loadAndApply();
    if (hal::imu::init()) {
        Serial.println("IMU OK");
        if (hal::imu::enableStepCounter())
            Serial.println("Pedometer ON (LSM6DSL)");
        else
            Serial.println("WARNING: pedometer enable failed");
    } else {
        Serial.println("WARNING: IMU init failed");
    }

}

bool startBackgroundTasks() {
    (void)services::outbox::init();
    hal::wifi::startTask();
    services::net_actor::setHousekeepingHook(serviceHousekeepingStep);
    if (!services::net_actor::start()) {
        Serial.println("[services] FAILED to start net_task");
        s_setupComplete.store(true, std::memory_order_release);
        return false;
    }
    // Request periodic polling admission (guarded by ServiceWork so an active
    // Camera/radio reservation during deferred boot is respected).
    services::net_poll::requestStart();
    if (core::secrets::wifiNetworkCount() > 0 && services::onboarding_progress::load().completed)
        widgets::sync::startPolling();
    s_setupComplete.store(true, std::memory_order_release);
    return true;
}

}  // namespace services
