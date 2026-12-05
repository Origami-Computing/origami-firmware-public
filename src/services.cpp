#include "core/secrets.h"
#include "services/onboarding_progress.h"
#include "services/phone_link.h"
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
#include "core/release_policy.h"
#include "services/background_network.h"

#include <Arduino.h>
#include <atomic>
#include <Wire.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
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

// Upload rate-limit (svc_task only).
static uint32_t s_uploadTickMs = 0;

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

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
    services::automation::prepareForBatterySleep();
    hal::ble::deinit();
    hal::wifi::powerDown();
    hal::camera::deinit();
    hal::audio::deinitMic();
    hal::sd::end();

    safeOffAccessoryOutputs();
    delay(10);  // Let VSYS fall before testing SD detect against it.
    const uint32_t parked = hal::io::parkFloatingInputs(kDeepSleepParkCandidates);
    Serial.printf("[power-switch] parked floating inputs 0x%06lX\n", (unsigned long)parked);
    waitForPowerSwitchRelease();
    core::watchdog::unsubscribe();

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (s_shutdownTestWakeUs) {
        const esp_err_t timer = esp_sleep_enable_timer_wakeup(s_shutdownTestWakeUs);
        Serial.printf("[power-shutdown-test] timer_us=%llu result=%d\n",
                      (unsigned long long)s_shutdownTestWakeUs, (int)timer);
    }
#endif
    core::board::armDeepSleepWake(wakeEpoch);
    core::board::noteDeepSleepEntry(batteryPercent, parked);
    const esp_err_t ext0 = hal::sleep_pins::armExpanderWake();
    hal::sleep_pins::parkForRailsOff();
    Serial.printf("[power-switch] deep sleep now; wake on TCA_INT_N GPIO1 low, ext0=%d\n",
                  (int)ext0);
    core::time::prepareForDeepSleep();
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
    static bool initialized = false;
    static bool candidate = false;
    static bool stable = false;
    static uint32_t candidateSince = 0;
    static uint32_t lastPoll = 0;
    if ((uint32_t)(nowMs - lastPoll) < 15u) return false;
    lastPoll = nowMs;

    const bool raw = hal::io::readPowerSwitch();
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
    auto* queue = services::uploads::readyQueue();
    if (!queue) return false;
    const auto c = queue->counts();
    return core::sleep_wake::uploadDrainWanted(c.active, c.pending, c.retrying);
}

// Close the eyes and switch off what a dark device does not need. Wi-Fi is the
// caller's decision. Undone by brightenAfterSleep().
static void darkenForSleep() {
    hal::display::clearContentArea(TFT_WHITE);
    ui::home_eyes::sleepTransition(hal::display::tft());
    // Fully deinit the NimBLE controller (not just stop advertising) before light
    // sleep so the BT controller isn't running through the sleep transition — the
    // documented coexistence abort cause. Brought back by the wifi-task reconcile
    // on wake only if actually needed (provisioning).
    hal::ble::deinit();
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
    if (network) hal::wifi::restore();
    hal::ble::restoreAfterSleep();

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
    services::automation::prepareForBatterySleep();

    if (!dark) darkenForSleep();
    hal::wifi::stop();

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
            esp_light_sleep_start();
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
// svc_task — Core 0, NO I2C, NO NavHandler, NO display.
//
// Runs quote completion, deferred OTA scheduling and upload-manager work.
// Upload initiation can wait for network ownership; the admission guard covers
// the whole iteration, including that wait. BLE remains on ui_task.
//
// Everything that uses Wire/I2C (automation button reads, IMU, power gauge,
// IO expander) stays in ui_task to avoid concurrent Wire access corrupting
// the I2C bus and hanging camera init (SCCB = same bus).
// ---------------------------------------------------------------------------

static void svcTask(void*) {
    core::watchdog::subscribe();   // freeze detection for the background task
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        core::watchdog::feed();
        const uint32_t now = millis();
        services::background_network::ServiceWork work;
        if (!work) continue; // Still feed the watchdog while radio ownership is elsewhere.

        // Process completed agent text replies and persist quotes off ui_task.
        services::morning_quote::serviceBackground(now);

        // BLE service was moved back to ui_task (see main_menu.cpp) to keep
        // all SPI-touching work sequential with hal::display::flush().

        const auto backgroundPolicy = core::health::backgroundPolicy();

        // ---- OTA auto-check -----------------------------------------------
        // svc_task has only 6 KB of stack. A TLS handshake to api.github.com
        // needs ~12–16 KB (mbedTLS cert parsing + bignum key exchange).
        // Calling fetchLatestRelease() here overflows the stack, corrupts
        // adjacent lwIP state, and causes every TCP connect to return -1.
        //
        // Fix: just push the OTA app on the timer. ota_update_app::tick()
        // runs on ui_task (16 KB stack) and does the HTTPS check safely.
        // The app shows "Up to date" when already on the latest version.
        if (core::release_policy::productionOnly) {
            // Removing Developer hold must not enable unattended production
            // updates. The user opens Update Firmware and confirms downloads.
            if (services::automation::otaUpdateRequested()) {
                services::automation::clearOtaRequest();
                Serial.println("[ota] remote update ignored: open Update Firmware manually");
            }
        } else if (!s_updatePrompt.load()) {
            if (services::automation::otaUpdateRequested()) {
                services::automation::clearOtaRequest();
                // Remote requests only open the confirmation UI, never install.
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

        // ---- Upload manager -----------------------------------------------
        // Initialization and tick may prepare storage or wait for network ownership.
        // Keep both within ServiceWork admission, not just the worker wakeup.
        if (core::health::backgroundPolicy().allowUploads) {
            if ((uint32_t)(now - s_uploadTickMs) >= 250u) {
                s_uploadTickMs = now;
                services::uploads::ensureInit();
                services::uploads::tick();
                services::background_network::tick();
            }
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
    hal::wifi::startTask();
    if (!hal::tasks::spawn(hal::tasks::Id::Services, svcTask)) {
        Serial.println("[services] FAILED to start svc_task");
        return false;
    }
    Serial.println("[services] svc_task started on Core 0");
    // Unified periodic-HTTP task: owns the automations GET (moved off ui_task)
    // and, in later phases, telemetry/heartbeat/OTA polling.
    // UI can already hold a Camera/radio reservation when deferred boot starts
    // these tasks. Let the guarded service tick admit the worker; direct start
    // would cancel that reservation's stop and occupy the capture stack.
    services::net_poll::requestStart();
    // Without a saved network this is first-time phone setup, which needs its
    // internal RAM for Wi-Fi beside BLE. Widget storage starts the poller on
    // demand (installs), and nothing can be synced before Wi-Fi exists.
    // Phone setup (no network yet, or onboarding unfinished) needs the internal
    // RAM for Wi-Fi beside BLE; the poller starts on first use instead.
    // A visit restart needs that RAM too; closing the visit starts the poller.
    if (core::secrets::wifiNetworkCount() > 0 && services::onboarding_progress::load().completed &&
        !services::phone_link::bootedForVisit())
        widgets::sync::startPolling();
    return true;
}

}  // namespace services
