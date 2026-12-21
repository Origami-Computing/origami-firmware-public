#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include "control/native_apps.h"
#include "apps/media_adoption_app.h"
#include "hal/hal_encoder_trace.h"
#include "apps/agent/agent_flow.h"
#include "services/vibration.h"
#include "services/shipping.h"
#include "services/manufacturing.h"
#include "services/uploads.h"
#include "services/battery_alerts.h"
#include "services/playback_worker.h"
#include "services/storage_actor.h"
#include "services/sys_hw.h"
/**
 * @file main_menu.cpp
 * @brief Arduino setup() entry point + ui_task for the Origami menu firmware.
 *
 * Task map (6-Actor Static .bss Core OS — exact 46 KiB total)
 * --------
 *   ui_task      (Core 1, priority 5, 12 KiB static .bss) — pure 53 Hz display
 *     pipeline, nav, draw, flush, BLE, consumes O(1) snapshots/queues from
 *     sys_hw_task, storage_task, and net_task (zero routine Wire/Wire1 I2C,
 *     zero flash NVS stalls, zero blocking network I/O).
 *
 *   net_task     (Core 0, priority 4, 14 KiB static .bss) — Agent WS, net_poll,
 *     UploadQueue/outbox, widgets::sync, ota_notice, service housekeeping.
 *
 *   storage_task (Core 0, priority 2, 6 KiB static .bss) — sole NVS flash writer
 *     behind core::store RAM shadow, /kami/outbox.log journal, serialized SD/telemetry.
 *
 *   audio_rt     (Core 0, priority 5, 6 KiB static .bss) — shared exclusive slot
 *     for realtime audio workers (mp3_play, wav_play, camera_audio).
 *
 *   sys_hw_task  (Core 1, priority 6, 4 KiB static .bss) — Wire button/power-switch
 *     polling, <=1 Hz BQ27220 fuel gauge/charger snapshot, Wire1 IMU & TLV320
 *     headset polling (paused synchronously for camera SCCB), and 1 ms haptics.
 *
 *   cam_cap      (Core 0, priority 2, 4 KiB static .bss) — dedicated static slot
 *     for video_capture camera frame acquisition during video recording.
 *
 *   wifi_mgr     (Core 0, priority 2, 4 KiB) — WiFi boot, join backoff, restore.
 *
 * Synchronous UI-triggered SD reads (explicitly bounded & user-initiated):
 *   Gallery photo/thumbnail decode, morning frame diagnostic BMP capture,
 *   and camera still capture persistence remain explicit foreground actions.
 *
 * I2C ownership
 * -------------
 * Routine Wire/Wire1 polling (buttons, fuel gauge, IMU, TLV320 headset jack,
 * 1 ms haptics) runs on sys_hw_task under hal::bus::lockI2c(). Camera init/deinit
 * synchronously pauses Wire1 polling via hal::bus::pauseWire1ForCamera().
 *
 * Cross-task communication
 * ------------------------
 *   services::takeUpdatePrompt() — svc_task posts an OTA prompt; ui_task consumes it
 *   services::notifyUserActivity() — UI/transport atomically publish activity
 */

#ifdef MENU_APP

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/platform.h>
#include "config/memory_budget.h"

#include "hal/hal_tasks.h"
#include "kernel/static_tasks.h"
#include "services/agent_transport.h"
#include "services/agent_inbox.h"
#include "services/tls_trust.h"
#include "services/agent_voice.h"
#include "apps/agent_app.h"
#include "apps/boot_app.h"
#include "services/alarms.h"
#include "services/firmware_update.h"
#include "apps/morning_routine_app.h"
#include "apps/ota_update_app.h"
#include "apps/pomodoro_app.h"
#include "apps/timer_app.h"
#include "services/countdown.h"
#include "services/stopwatch.h"
#include "apps/tutorial_app.h"
#include "core/release_policy.h"
#include "core/secrets.h"
#include "services/onboarding_progress.h"
#include "services/wifi_provision.h"
#include "apps/factory_test_app.h"
#include "widgets/app.h"
#include "widgets/launch.h"
#include "widgets/sync.h"
#include "config/app_config.h"
#include "services/automation.h"
#include "core/board_bringup.h"
#include "core/board_time.h"
#include "tooling/dev_serial_input.h"
#include "core/crash_report.h"
#include "core/device_id.h"
#include "services/device_fs.h"
#include "services/net_actor.h"
#include "services/net_poll.h"
#include "core/menu_config.h"
#include "services/ota_client.h"
#include "core/secrets.h"
#include "core/telemetry.h"
#include "core/telemetry_queue.h"
#include "core/watchdog.h"
#include "core/sleep_timer.h"
#include "hal/hal_ble.h"
#include "services/ble_files.h"
#include "services/phone_link.h"
#include "hal/hal_audio.h"
#include "hal/hal_display.h"
#include "services/screen_brightness.h"
#include "hal/hal_input.h"
#include "hal/hal_io.h"
#include "hal/hal_power.h"
#include "services/agent_transport.h"
#include "services/agent_voice.h"
#if defined(LUA_PROBE) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
#include "widgets/probe.h"
#endif
#include "nav_handler.h"
#include "apps/connect_phone_app.h"
#include "services.h"
#include "services/wifi_qr_session.h"
#include "sfx/sfx_lib.h"
#include "ui/automation_alert.h"
#include "ui/home_eyes.h"
#include "services/morning_quote.h"

// ---------------------------------------------------------------------------
// ui_task
// ---------------------------------------------------------------------------

// Frozen 12,288-byte static .bss stack + StaticTask_t TCB for ui_task (zero heap allocation).
static kernel::tasks::StaticActorStorage<kernel::tasks::kUiTaskStackBytes> s_uiActorStorage;

static volatile bool s_uiTaskEnabled = false;
static volatile bool s_setupHealthy = false;
static bool s_morningRoutineLaunchPending = false;

static constexpr uint32_t kNormalProvisionProbeMs = 250;
static constexpr uint32_t kManualProvisionWindowMs = 4000;
// 500 ms paper lead-in + 4.25 s Clean Pull + 100 ms final-logo hold. Keep
// background services deferred until the complete visual handoff has finished.
static constexpr uint32_t kBootSequenceAndHoldMs = 4850;



// System-alert workflow composition stays above the renderer and services.
// Called synchronously on the UI task; consumes all inputs while Timer rings.
static bool handleTimerAlertInput(hal::input::InputEvent event) {
    using EventType = hal::input::EventType;
    if (!services::automation::isAlertActive() ||
        services::automation::activeAlertServerId() != services::countdown::kServerId) return false;
    if (event.type == EventType::ButtonC_Tap) {
        if (services::countdown::snooze(AUTOMATION_SNOOZE_SEC) != services::countdown::Result::Ok) return true;
    } else if (event.type != EventType::ButtonA_Tap && event.type != EventType::ButtonB_Tap) return true;
    services::automation::dismissActiveAlert();
    auto& nav = NavHandler::instance();
    nav.dismissSystemScreen(); // Screen exit stops its sound before navigation.
    if (event.type == EventType::ButtonA_Tap) nav.popToRoot();
    else nav.open(&apps::timer::app);
    return true;
}

static void uiTask(void*) {
    static uint32_t s_autoTickMs   = 0;  // automation I2C rate limit
    static uint32_t s_alarmTickMs  = 0;  // alarm NVS rate limit
    static uint32_t s_powerTickMs  = 0;  // power read rate limit
    static uint32_t s_bleTickMs    = 0;  // BLE service rate limit

    while (!s_uiTaskEnabled) vTaskDelay(1);

    core::watchdog::subscribe();   // freeze detection for the display pipeline
    static uint32_t s_hbTickMs = 0;  // health heartbeat rate limit

    for (;;) {
        const uint32_t iterStartUs = micros();
        control::native_apps::collect(); // prior UI callbacks have fully returned
        const uint32_t now = millis();

        // Feed the task watchdog: if this loop wedges for TWDT_TIMEOUT_MS the
        // device resets and reports "hung_task: ui" on next boot.
        core::watchdog::feed();
        services::firmware_update::pollSettingsNotice();
        services::ota_client::serviceBootHealth(s_setupHealthy);

        services::wifi_qr::Session::instance().pollCleanup();
        services::audio::PlaybackWorker::pollCleanup();

        if (services::servicePowerSwitch(now)) {
            vTaskDelay(1);
            continue;
        }

        // Consume worker replies on ui_task, even when another app or an
        // alert covers Kami. Callbacks update state; they never navigate/draw.
        services::agent_transport::pollReplies();
        services::agent_inbox::poll();
        services::agent_voice::poll();

        // ---- Health heartbeat ---------------------------------------------
        // Assembled here on Core 1 because battery/power gauge reads are I2C
        // (forbidden on svc_task). Publish is cheap + non-I2C; net_poll ships only the latest snapshot.
        if (s_hbTickMs == 0 || (uint32_t)(now - s_hbTickMs) >= TELEMETRY_HEARTBEAT_INTERVAL_MS) {
            s_hbTickMs = now;
            hal::power::Status pw = hal::power::read();
            JsonDocument hb;
            hb["device_id"]    = core::device::id();
            hb["fw"]           = core::device::firmwareVersion();
            hb["uptime_ms"]    = (uint32_t)now;
            hb["heap_free"]    = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            hb["psram_free"]   = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            hb["battery_pct"]  = (int)pw.battery_percent;
            hb["battery_estimated"] = pw.battery_estimated;
            hb["rssi"]         = (int)hal::wifi::rssi();
            const auto telemetryStats = core::telemetry_queue::stats();
            hb["telemetry_queued"] = telemetryStats.queued;
            hb["telemetry_dropped"] = telemetryStats.droppedDurable;
            hb["telemetry_journal_failures"] = telemetryStats.journalFailures;
            char json[512];
            serializeJson(hb, json, sizeof(json));
            services::net_poll::setHealthSnapshot(json);
            LOGD("health", "Heartbeat uptime=%lu heap=%u rssi=%d", (unsigned long)now, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (int)hal::wifi::rssi());
        }

        // ---- SFX -----------------------------------------------------------
        hal::audio::serviceOutputRoute(now);
        sfx::service();
        services::battery_alerts::service(now);
        services::uploads::serviceUi(now);

        // ---- Chrome --------------------------------------------------------
        NavHandler::instance().chrome().service(now);

        // ---- BLE service ---------------------------------------------------
        // Runs here (ui_task, Core 1) so its SPI bus accesses (SD file writes
        // for BLE file transfer) are sequential with hal::display::flush().
        // When run from svc_task (Core 0) concurrently, it held the SPI mutex
        // while ui_task was waiting to flush — causing the display to freeze.
        // Rate-limited to 20 ms: BLE characteristic updates don't need frame rate.
        if ((uint32_t)(now - s_bleTickMs) >= 20u) {
            s_bleTickMs = now;
            hal::ble::service(now, services::automation::ingestBleNotification);
        }
        // Kami Link phone session: bounded per pass (frames, SD/hash chunks,
        // notifications); runs every pass so blob transfers keep moving.
        services::phone_link::service(now);

        // ---- Scheduled events and alert vibration -------------------------
        // Retain the 10 ms cadence. Alert input arrives through the normal
        // Screen handler; this tick does not sample buttons independently.
        if ((uint32_t)(now - s_autoTickMs) >= 10u) {
            s_autoTickMs = now;
            services::automation::service(now);
            if (services::automation::takeUserActivityPulse()) services::notifyUserActivity();
        }

        // ---- Alarm clock / timer (NVS) -------------------------------------
        // Rate-limited to 1 Hz. NVS flash operations (possible erase cycles)
        // can take 10-50 ms; calling this every frame at 50-100 Hz means 5-10x
        // more flash activity than the old ~15 Hz loop. 1 Hz is plenty for
        // rescheduling alarms that operate on minute/hour granularity.
        if ((uint32_t)(now - s_alarmTickMs) >= 1000u) {
            s_alarmTickMs = now;
            core::time::service(now);
            services::alarms::poll();
            services::countdown::poll();
            services::stopwatch::poll();
        }

        // ---- System alert scene -------------------------------------------
        NavHandler& nav = NavHandler::instance();
        if (services::automation::wantsInputCapture() && !nav.systemScreenActive()) {
            nav.presentSystemScreen(&ui::kScreenAutomationAlert);
        } else if (!services::automation::wantsInputCapture() && nav.systemScreenActive()) {
            nav.dismissSystemScreen();
            nav.armInputBlock(180);
        }

        // Release Pomodoro sound/motor when covered; system alarms take priority.
        apps::pomodoro::serviceFeedback(now);
        services::vibration::servicePulse(now,!services::automation::wantsInputCapture() && !apps::pomodoro::isAlerting());
        services::wifi_provision::service();
        services::vibration::servicePreview(now,!services::automation::wantsInputCapture() && !apps::pomodoro::isAlerting());
        services::vibration::serviceEffect(now,!services::automation::wantsInputCapture() && !apps::pomodoro::isAlerting());
        if (nav.systemScreenActive()) {
            hal::input::service(now);
            tooling::dev_serial_input::service(now);
            hal::input::InputEvent alertEvent;
            while (hal::input::poll(alertEvent)) {
                if (!handleTimerAlertInput(alertEvent)) nav.dispatch(alertEvent);
                else if(alertEvent.type==hal::input::EventType::Scroll)hal::input::encoderTrace(hal::input::TraceKind::Alert,alertEvent.traceId,alertEvent.delta);
                services::notifyUserActivity();
            }
            // Input can end the greeting in this very loop. Dismiss before
            // rendering, then fall through to the pending quote navigation.
            if (services::automation::wantsInputCapture()) {
                nav.tick(now);
                nav.draw(hal::display::canvas());
                hal::display::flush();
                hal::tasks::recordUiLoopUs((uint32_t)(micros() - iterStartUs), now);
                vTaskDelay(1);
                continue;
            }
            nav.dismissSystemScreen();
            nav.armInputBlock(180);
        }

        // The Good Morning system screen has fully dismissed. Normalize the
        // interrupted stack and begin the private morning workflow above Kami.
        if (s_morningRoutineLaunchPending || services::automation::takeMorningRoutineRequest()) {
            s_morningRoutineLaunchPending = false;
            (void)services::automation::takeMorningRoutineRequest();
            nav.popToRoot();
            nav.push(&apps::morning_routine::app);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
            Serial.println("[morning] handoff=Quote");
#endif
            services::notifyUserActivity();
        }

        // Offer the tutorial only after Boot has unwound to the real root.
        if (!apps::factory_test::serviceBootOffer()) apps::tutorial::serviceBootOffer();
        // Files captured by another account: one sheet over idle Home after a full scan.
        apps::media_adoption::serviceOffer();

        // ---- Deferred OTA push from svc_task ------------------------------
        // svc_task posts a prompt on the OTA timer; ota_update_app performs HTTPS
        // on ui_task's larger stack after navigation.
        // All other nav decisions (popToRoot, batterySleep) happen inline below.
        if (services::takeUpdatePrompt()) {
            if (NavHandler::instance().depth() == 1)
                NavHandler::instance().push(&apps::ota_update::app);
        }

        // ---- Widget launch push (Kami agent -> device) --------------------
        // The server POSTs widget_loading when it starts generating; jump to the
        // Custom Apps app's loading screen, which auto-launches on widget_ready.
        if (widgets::launch::takeLoadingRequest()) {
            NavHandler& nav = NavHandler::instance();
            if (nav.top() != &widgets::app) nav.push(&widgets::app);
            widgets::showLoading();
        }

        const auto runtimePolicy = NavHandler::instance().runtimePolicy();

        // ---- Idle / sleep policy ------------------------------------------
        // activity pulses from Kami agent and media playback
        if (apps::agent::takeMenuActivityPulse()) services::notifyUserActivity();
        services::device_fs::SyncStatus fsStatus;
        services::device_fs::getSyncStatus(fsStatus);
        const bool fsBusy = fsStatus.active && !fsStatus.done;
        if (runtimePolicy.reportActivity || fsBusy) {
            services::notifyUserActivity();
        }

        // Charger sense at 1 Hz — assume battery until the first read (not USB).
        static bool s_extPowerCached = false;
        if ((uint32_t)(now - s_powerTickMs) >= 1000u) {
            s_powerTickMs = now;
            hal::power::Status pw = hal::power::read();
            s_extPowerCached = hal::power::externalPowerPresent(pw);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
            static bool s_loggedInitialPower = false;
            if (!s_loggedInitialPower) {
                s_loggedInitialPower = true;
                hal::io::dumpChargerPinState("initial-power");
                Serial.printf("[power] pg_asserted=%d chg_asserted=%d state=%u extPower=%d\n",
                              pw.pg_active_low ? 1 : 0, pw.chg_active_low ? 1 : 0,
                              (unsigned)pw.charger, s_extPowerCached ? 1 : 0);
            }
#endif
        }
        const bool extPower = s_extPowerCached;
        // Automatic sleep gets a fresh interval after unplugging. Keep this
        // separate from lastActivityMs: return-to-home still tracks interaction
        // while the device is connected to external power.
        static bool s_wasExtPower = false;
        static uint32_t s_batteryIdleStartMs = 0;
        if (extPower) {
            s_wasExtPower = true;
        } else if (s_wasExtPower) {
            s_batteryIdleStartMs = now;
            s_wasExtPower = false;
        }

        // Use a signed delta so a lastActivityMs that is momentarily *ahead* of
        // `now` does not underflow. `now` is sampled once at the top of the loop,
        // but the Kami send task (Core 0) can call notifyUserActivity() a few ms
        // later in the same iteration; an unsigned subtraction would wrap to
        // ~UINT32_MAX and spuriously trip the idle return-to-home / battery sleep.
        int32_t idleDelta = (int32_t)(now - services::lastActivityMs());
        if (idleDelta < 0) idleDelta = 0;
        const uint32_t idleDur = (uint32_t)idleDelta;
        const uint32_t batteryIdleDur = (uint32_t)(now - s_batteryIdleStartMs);
        const uint32_t sleepIdleDur = idleDur < batteryIdleDur ? idleDur : batteryIdleDur;

        // Keep Kami awake only for active phone operations or an active
        // foreground visit (capped at kVisitKeepAwakeMs). An idle background
        // BLE connection must not block idle return-to-Home or battery sleep.
        if (services::phone_link::shouldKeepAwake(now)) services::notifyUserActivity();
        if (runtimePolicy.allowIdleReturn && !fsBusy) {
            if (idleDur >= IDLE_RETURN_TO_KAMI_HOME_MS) {
                if (NavHandler::instance().depth() > 1) {
                    NavHandler::instance().popToRoot();
                } else if (!apps::agent::isAtHomescreen()) {
                    apps::agent::returnToHomescreen();
                }
                // Do not reset the idle timer: returning home is not activity.
                // Automatic sleep uses the later of interaction and unplugging.
            }
        }

        if (runtimePolicy.allowBatterySleep && !fsBusy) {
            if (!extPower &&
                core::sleep_timer::enabled() &&
                sleepIdleDur >= core::sleep_timer::milliseconds() &&
                !services::automation::shouldDeferBatterySleep()) {
                services::doBatterySleep();
            }
        }

        // ---- Normal UI pipeline -------------------------------------------
        hal::input::service(now);
        tooling::dev_serial_input::service(now);

        hal::input::InputEvent ev;
        while (hal::input::poll(ev)) {
            NavHandler::instance().dispatch(ev);
            // Every input — including rotary scroll — counts as user activity. Scroll
            // was previously excluded (to keep rotary noise from blocking battery
            // sleep), but that meant scroll-only navigation never reset the idle timer:
            // once idle >= 60s, every scroll opened the menu and the return-to-home
            // policy popped it straight back to the eyes (with the open/back sounds)
            // until a button press reset the timer. Phantom detents are already
            // filtered by the rotary ISR's quadrature table, so counting scroll as
            // activity is safe.
            services::notifyUserActivity();
            services::phone_link::noteUserInput(now);
        }

        const bool bootWasRoot = nav.root() == &apps::boot::app;
        nav.tick(now);
        nav.draw(hal::display::canvas());
        const bool bootHandoffReady = bootWasRoot && nav.root() == &apps::agent::app;
        if (bootHandoffReady) {
            Serial.printf("[boot-timing] event=kami_frame_ready millis=%lu\n",
                          (unsigned long)millis());
        }

        if (!hal::display::isOptimizedRender()) {
            const uint32_t flushStartUs = bootHandoffReady ? micros() : 0u;
            hal::display::flush();
            if(nav.top()==&apps::agent::app && !nav.systemScreenActive()) apps::agent::flow::acknowledgeDisplayed();
            if (bootHandoffReady) {
                Serial.printf("[boot-timing] event=kami_first_flush_done millis=%lu flush_call_us=%lu last_flush_us=%lu\n",
                              (unsigned long)millis(),
                              (unsigned long)(micros() - flushStartUs),
                              (unsigned long)hal::display::lastFlushUs());
            }
        }

        hal::tasks::recordUiLoopUs((uint32_t)(micros() - iterStartUs), now);
        vTaskDelay(1);
    }
}

// ---------------------------------------------------------------------------
// setup / loop
// ---------------------------------------------------------------------------

static void paintProvisioningScreen(const char* title, const char* detail) {
    // setup() runs before the canvas UI. Paint the controller, not the
    // redirected off-screen framebuffer, so provisioning feedback is visible.
    TFT_eSPI& tft = hal::display::directTft();
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.setTextSize(2); tft.drawString(title, tft.width() / 2, tft.height() / 2 - 14, 1); tft.setTextSize(1);
    tft.setTextSize(2); tft.drawString(detail, tft.width() / 2, tft.height() / 2 + 14, 1); tft.setTextSize(1);
}

static bool runProvisioningGate(uint32_t normalProbeMs) {
    tooling::dev_serial_input::resetProvisioningState();
    tooling::dev_serial_input::begin();

    bool buttonA = false;
    bool buttonB = false;
    const bool buttonsReadable = hal::io::readButtonsSnapshot(&buttonA, &buttonB);
    const bool manualWindow = buttonsReadable && buttonA && buttonB;
    const uint32_t timeoutMs = manualWindow ? kManualProvisionWindowMs : normalProbeMs;
    bool provisioningVisible = false;
    if (manualWindow) {
        paintProvisioningScreen("Provisioning", "Waiting for host...");
        hal::display::rampBacklight(120);
        provisioningVisible = true;
        Serial.println("PROVISION MANUAL A+B");
    }
    Serial.printf("PROVISION WAIT %lu\n", (unsigned long)timeoutMs);

    const uint32_t start = millis();
    while (!tooling::dev_serial_input::provisioningRequested() &&
           (uint32_t)(millis() - start) < timeoutMs) {
        tooling::dev_serial_input::service(millis());
        delay(1);
    }

    if (!tooling::dev_serial_input::provisioningRequested()) {
        Serial.println("PROVISION SKIP normal_boot");
        return false;
    }

    paintProvisioningScreen("Provisioning", "Copying SD files...");
    if (!provisioningVisible) {
        hal::display::rampBacklight(120);
        provisioningVisible = true;
    }
    Serial.println("PROVISION MODE active");
    while (!tooling::dev_serial_input::provisioningComplete()) {
        tooling::dev_serial_input::service(millis());
        delay(1);
    }

    Serial.println("PROVISION MODE complete");
    paintProvisioningScreen("Provisioning", "Complete");
    delay(500);
    return true;
}

// Arduino-ESP32 bakes CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=1 into its sdkconfig,
// so every TLS handshake allocates its ~16 KB record buffers from DRAM, where
// the largest free block is too small (~15 KB) -> MBEDTLS_ERR_SSL_ALLOC_FAILED
// (-32512). Redirect all mbedTLS allocations to PSRAM before any TLS context is
// created. (Regression guard: previously removed by 2f82b21, broke the agent.)
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
// setup.reset from the phone app's developer option: the same owners as the
// serial `wifi forget all`, `station unlink CONFIRM` and onboarding reset.
// phone_link restarts Kami into phone setup after answering.
static bool phoneDevReset() {
    (void)services::wifi_provision::forgetAll();
    const bool unlinked = core::secrets::setApiKey("") && core::secrets::setDeviceToken("");
    // Back to this build's default backend: a saved selection from another
    // build would otherwise send the phone's (staging) key to production.
    (void)services::agent_transport::selectServerMode(core::release_policy::stagingBuild
        ? core::secrets::ServerMode::Staging : core::secrets::ServerMode::Prod);
    // Keep onboarding "offered": development boards without a passed factory
    // checklist otherwise boot into the factory test instead of phone setup.
    const bool reset = services::onboarding_progress::resetForDevelopment() &&
                       services::onboarding_progress::markOffered();
    Serial.printf("[phone-link] setup reset wifi=%d unlinked=%u onboarding=%u\n",
                  core::secrets::wifiNetworkCount(), unlinked ? 1u : 0u, reset ? 1u : 0u);
    return unlinked && reset;
}
#endif

#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Dev diagnostics: name every failed heap allocation (size + caps) so internal
// RAM shortfalls show what actually failed, not just the downstream error.
static void IRAM_ATTR logFailedAlloc(size_t size, uint32_t caps, const char* fn) {
    // Libraries probe internal RAM then fall back (the camera driver does so
    // every frame); report each (size, caps) once in a row, not per frame.
    static size_t lastSize = 0; static uint32_t lastCaps = 0;
    if (size == lastSize && caps == lastCaps) return;
    lastSize = size; lastCaps = caps;
    esp_rom_printf("[heap-fail] %s size=%u caps=0x%x internal_largest=%u\n", fn ? fn : "?",
                   (unsigned)size, (unsigned)caps,
                   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
#endif

static void* mbedtlsPsramCalloc(size_t n, size_t size) {
    return heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void setup() {
    // Set the shared allocation policy before drivers and workers allocate.
    if (psramFound()) heap_caps_malloc_extmem_enable(cfg::memory::kGeneralInternalLimit);
    const bool shippingWakeAuthorized = services::shipping::bootGate();
    hal::ble::configureFileReceiver(services::ble_files::receiver);
    services::phone_link::configure({apps::tutorial::phoneLeap, apps::tutorial::phoneLessons,
                                     apps::tutorial::phonePhoto, apps::tutorial::phoneFinish,
                                     apps::tutorial::phoneSetupActive, apps::tutorial::phoneSetupDone,
                                     apps::tutorial::phoneSetupVisible,
                                     apps::tutorial::phoneSetupPhase, apps::tutorial::phoneCoveredBy,
                                     apps::tutorial::phoneLesson, apps::tutorial::phoneSync,
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
                                     phoneDevReset,
#else
                                     nullptr,
#endif
                                     []() {
                                         auto& nav = NavHandler::instance();
                                         if (!nav.isAtRoot() || nav.systemScreenActive() ||
                                             apps::tutorial::phoneSetupActive()) return false;
                                         nav.push(&apps::connect_phone::app);
                                         return services::phone_link::visitState() != services::phone_link::VisitState::Closed;
                                     }});
    mbedtls_platform_set_calloc_free(mbedtlsPsramCalloc, heap_caps_free);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    heap_caps_register_failed_alloc_callback(logFailedAlloc);
#endif

    if (!core::board::bringupMenuHardware(shippingWakeAuthorized)) {
        Serial.println("[menu] board bringup FAILED — halting");
        while (1) delay(1000);
    }
    Serial.printf("[boot-phase] bringup done at %lu ms\n", (unsigned long)millis());
    // A deep-sleep wake reboots the board. Light the panel on the sleeping eyes
    // as soon as it is up instead of after the rest of boot; the boot screen then
    // greets from that pose as before.
    const bool deepSleepWake = esp_reset_reason() == ESP_RST_DEEPSLEEP;
    bool backlightLit = false;
    if (deepSleepWake) {
        ui::home_eyes::drawSleepingPose(hal::display::tft());
        hal::display::rampBacklight(120);
        backlightLit = true;
        Serial.printf("[boot-time] deep-sleep wake frame visible at %lu ms\n",
                      (unsigned long)millis());
    }
    Serial.println("\n======== Origami Menu (serial trace) ========");
    services::screen_brightness::initialize();
    services::stopwatch::restoreAtBoot();  // a running stopwatch continues across deep sleep
    // Build the shared CA bundle index before any network task can connect.
    services::tls::init();

    // Decide whether the clock the RTC timer carried across deep sleep / reset
    // descends from a trusted SNTP sync (keep it, no Wi-Fi needed) or must be
    // forced to "unset" before anything reads it; also applies the timezone.
    Serial.printf("[boot-phase] tls done at %lu ms\n", (unsigned long)millis());
    core::time::init();
    // Alarm queue entries are RAM-only; tell the alarm rebuild which target a
    // deep-sleep alarm wake was aimed at so a late boot rings it, not tomorrow.
    services::alarms::noteDeepSleepAlarmWake((time_t)core::board::alarmWakeTarget());

    // A host provisioning session never starts from a deep-sleep wake; the A+B
    // manual window still opens if those buttons are held.
    runProvisioningGate(deepSleepWake ? 0u : kNormalProvisionProbeMs);

    services::ota_client::init();

    core::secrets::init();
    services::morning_quote::begin();
    // Composition layer wires optional morning-routine hooks; standard alarms
    // and automation scheduling carry zero direct dependency on morning quote
    // or morning_routine_app.
    services::alarms::setMorningScheduledHook([](time_t fire) {
        services::morning_quote::requestForEpoch(fire);
    });
    services::automation::setMorningHooks(
        [](time_t fire) { services::morning_quote::requestForEpoch(fire); },
        []() { s_morningRoutineLaunchPending = true; }
    );
    services::net_actor::setWidgetSyncHooks({
        widgets::sync::hasForegroundWork,
        widgets::sync::hasWorkDue,
        widgets::sync::step,
    });
    services::automation::begin();

    // Warm the cached device_id while we're single-threaded, before background
    // tasks (net_poll, heartbeat) read it concurrently.
    Serial.printf("[boot] device_id=%s fw=%s\n",
                  core::device::id(), core::device::firmwareVersion());

    // Telemetry: ring/breadcrumb first, then the SD-backed queue (SD was mounted
    // by board bringup above).
    core::telemetry::init();
    core::telemetry_queue::init(shippingWakeAuthorized || !services::manufacturing::awaitingShipment());
    core::board::reportDeepSleep();
    // Report a prior crash/freeze. MUST run before watchdog::init() (which clears
    // the hung-task attribution table) so a TASK_WDT reset names the stalest task.
    core::crash_report::reportBootReason();
    core::watchdog::init();

    Serial.printf("[boot] agent buffers deferred — PSRAM contig=%u KB total=%u KB\n",
                  (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024u),
                  (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024u));

    Serial.printf("[boot-phase] pre_services done at %lu ms\n", (unsigned long)millis());
    services::init();

    hal::input::resetRotaryEncoderPins();
    hal::input::beginRotaryInterrupts();
    hal::input::resyncRotaryQuadrature();

    if (!services::sys_hw::start()) {
        Serial.println("[menu] WARNING: sys_hw_task failed to start — falling back to inline I2C");
    }
    if (!services::storage_actor::start()) {
        Serial.println("[menu] WARNING: storage_task failed to start — falling back to inline NVS/SD");
    }

    // Boot is the initial lightweight root. Initializing Kami first loads its
    // large SD-backed eye sheet and starts transport work before any boot pixels
    // can be shown. The boot screen replaces itself with Kami on completion.
    Serial.printf("[boot-phase] services done at %lu ms\n", (unsigned long)millis());
    sfx::loadVolume();
    NavHandler::instance().init(&apps::boot::app);
    NavHandler::instance().armInputBlock(400u);

    NavHandler::instance().chrome().service(millis());
    NavHandler::instance().invalidateChrome();
    NavHandler::instance().chrome().paint(hal::display::tft());

    const auto& uiSpec = kernel::tasks::actorSpec(kernel::tasks::ActorId::Ui);
    TaskHandle_t uiHandle = s_uiActorStorage.create(uiSpec, uiTask, nullptr);
    if (!uiHandle) {
        Serial.println("[menu] critical static ui_task creation failed — halting");
        while (1) delay(1000);
    }
    hal::tasks::registerBootHandle(hal::tasks::Id::Ui, uiHandle);

    s_uiTaskEnabled = true;

    // Keep the LEDs dark until the UI task has produced and flushed a valid
    // boot frame. This turns the former white interval into useful animation.
    const uint32_t firstFrameDeadline = millis() + 500u;
    while (!backlightLit && hal::display::lastFlushUs() == 0u &&
           (int32_t)(millis() - firstFrameDeadline) < 0) {
        delay(1);
    }
    if (!backlightLit) hal::display::rampBacklight(120);
    Serial.printf("[boot-time] first frame visible at %lu ms flush_us=%lu\n",
                  (unsigned long)millis(),
                  (unsigned long)hal::display::lastFlushUs());

    // The animation is fully embedded and needs none of the work below. Keep
    // SD hashing, the Lua diagnostic, Wi-Fi, and periodic background services
    // out of its critical three-second render window.
    const uint32_t bootVisibleAt = millis();
    const uint32_t bootHoldMs = esp_reset_reason() == ESP_RST_DEEPSLEEP ? 0u : kBootSequenceAndHoldMs;
    while ((uint32_t)(millis() - bootVisibleAt) < bootHoldMs) {
        delay(10);
    }

#if defined(LUA_PROBE) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
    widgets::probeRun();  // Development diagnostic, deferred beyond first paint.
#endif

    // Permanent BT/NimBLE controller hold (Step 4.2): initialize the BT
    // controller, NimBLE host, and GATT services ONCE while boot internal DRAM
    // is contiguous and unfragmented (advertising stays OFF until needed).
    // Subsequent BLE visits resume in-place with zero controller teardown and
    // zero esp_restart() reboots.
    (void)hal::ble::initPermanent(BLE_DEVICE_NAME);
    s_setupHealthy = services::startBackgroundTasks();
    if (!s_setupHealthy) {
        Serial.println("[menu] background services unavailable; UI remains active");
    }
    Serial.printf("Setup complete at %lu ms\n", (unsigned long)millis());
}

void loop() {
    vTaskDelete(nullptr);
}

#endif  // MENU_APP
