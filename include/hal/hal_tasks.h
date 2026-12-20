#pragma once

/**
 * @file hal_tasks.h
 * @brief Central task registry for all FreeRTOS tasks in the firmware.
 *
 * Every task that runs on this device is described here: name, core, priority,
 * and stack size.  Call sites use hal::tasks::spawn() instead of calling
 * xTaskCreatePinnedToCore directly, so the entire concurrency model is visible
 * in one place.
 *
 * Priority model (FreeRTOS: higher number = higher urgency):
 *
 *   PRIO_BACKGROUND (1) — work that can always yield: file upload I/O
 *   PRIO_SERVICE    (2) — periodic background services: WiFi, OTA check, QR decode
 *   PRIO_NETWORK    (4) — persistent user-facing network transport: kami_ws
 *   PRIO_REALTIME   (5) — display pipeline and audio playback
 *   PRIO_HARDWARE   (6) — Core 1 system hardware actor (sys_hw_task: 8 ms buttons, 1 ms haptics)
 *
 * Core assignments:
 *
 *   CORE_UI  (1) — owns the display pipeline; no blocking I/O allowed here
 *   CORE_SVC (0) — all background and network tasks
 *
 * ESP-IDF reserves priorities 19-24 for its own tasks (WiFi driver, timer,
 * event loop).  Keep application tasks at or below PRIO_HARDWARE (6).
 */

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace hal {
namespace tasks {

// ── Priority levels ──────────────────────────────────────────────────────────
// Use these names everywhere — never raw integers.

static constexpr UBaseType_t PRIO_BACKGROUND = 1;  // uploadq
static constexpr UBaseType_t PRIO_SERVICE    = 2;  // wifi_mgr, svc, qr_scan
static constexpr UBaseType_t PRIO_NETWORK    = 4;  // kami_ws (user waiting for reply)
static constexpr UBaseType_t PRIO_REALTIME   = 5;  // ui_task, mp3_play
static constexpr UBaseType_t PRIO_HARDWARE   = 6;  // sys_hw_task (8 ms I2C buttons, 1 ms haptics; preempts ui_task)

// ── Core assignments ─────────────────────────────────────────────────────────
static constexpr BaseType_t CORE_UI  = 1;  // display pipeline / display-safe helpers
static constexpr BaseType_t CORE_SVC = 0;  // all background tasks

// The pinned camera SDK owns/deletes cam_task outside our application registry.
// Its 2 KiB default overflowed in diagnostic vfprintf on COM56. The local linker
// adapter supplies 4 KiB; this memory exists only while the camera is initialized.
static constexpr uint32_t CAMERA_DRIVER_STACK_BYTES = 4096;

// ── Task identifiers ─────────────────────────────────────────────────────────
// One entry per FreeRTOS task.  The enum order must match kSpecs[] in hal_tasks.cpp.

enum class Id : uint8_t {
    // Core 1
    Ui,         // Display pipeline: input → nav → draw → flush
    SysHw,      // Static 4 KiB actor: Wire/Wire1 polling, <=1 Hz fuel gauge, 1 ms haptics

    // Core 0
    Storage,    // Static 6 KiB actor: sole NVS writer, /kami/outbox.log, serialized SD writes
    Net,        // Static 10 KiB actor: Agent WS, net_poll, UploadQueue/outbox, widgets::sync, ota_notice, housekeeping
    WifiMgr,    // WiFi boot, join backoff, pending-restore
    QrScan,     // Camera QR decode (quirc)
    Mp3Play,    // MP3 decode + I2S DMA playback
    WavPlay,    // WAV SD stream + I2S DMA playback

    OtaDownload, // Signed HTTPS firmware download and flash worker

    GgWave, // Audio data receiver, active only while its view is visible

    VideoWrite, // Camera JPEG queue -> SD AVI; only while recording/finalizing
    VideoRead,  // SD AVI -> bounded JPEG queue; decoded/presented on UI
    VideoMic, // Concurrent video microphone RX; same camera_audio task profile
    VideoCapture, // Exclusive camera reader -> recording queue / latest preview
    VideoPreview, // Optional camera/playback JPEG decode; no display access
    _Count      // sentinel — do not use
};

// ── Per-task specification ───────────────────────────────────────────────────

struct Spec {
    const char*   name;        // FreeRTOS task name (shown in monitor, WDT logs)
    BaseType_t    core;        // CORE_UI or CORE_SVC
    UBaseType_t   priority;    // PRIO_* constant
    uint32_t      stackBytes;  // task stack in bytes
};

// ── Public API ───────────────────────────────────────────────────────────────

/** Return the Spec for the given task id. */
const Spec& spec(Id id);

/**
 * Create a FreeRTOS task using the centrally-registered spec.
 *
 * @param id    Task identifier (must match the entry in kSpecs[]).
 * @param fn    Task function (signature: void fn(void*)).
 * @param arg   Optional argument forwarded to fn.
 * @return      Task handle on success; nullptr on allocation failure.
 *
 * Logs the spawn (name, core, priority, stack) on success, and an error on
 * failure — useful for catching priority / stack misconfiguration at boot.
 */
TaskHandle_t spawn(Id id, TaskFunction_t fn, void* arg = nullptr);

/** Register a boot-lifetime task created via kernel::tasks::StaticActorStorage
 * so stack watermarks and diagnostics include it alongside spawn()-created tasks. */
void registerBootHandle(Id id, TaskHandle_t handle);

/** Self-delete after publishing service quiescence. Retained static .bss
 * stack slots on CORE_SVC:
 *   - audio_rt (6144 B, kernel::tasks::kAudioRtTaskStackBytes):
 *     Mp3Play, WavPlay, VideoMic
 *   - cam_cap (4096 B, kernel::tasks::kCamCapTaskStackBytes):
 *     VideoCapture
 *   - transient_heavy (12288 B, mutually exclusive):
 *     OtaDownload (12 KiB), QrScan (8 KiB), GgWave (4 KiB)
 * Every retained slot transitions to Retiring here and becomes reusable only
 * after two same-core (Core 0) idle observations. Other transient workers
 * retain ordinary dynamic allocation/deletion.
 * Never returns. */
void deleteCurrent(Id id);

/** Lightweight lock-free UI loop frame-budget telemetry (recorded on ui_task). */
struct UiLoopStats {
    uint32_t hz;              // Iterations/sec over the last 1 s window
    uint32_t lastUs;          // Most recent active loop body duration (us)
    uint32_t avgUs;           // Mean active loop body duration over last 1 s window (us)
    uint32_t windowMaxUs;     // Max active loop body duration over last 1 s window (us)
    uint32_t peakUs;          // All-time max active loop body duration since boot/reset (us)
    uint32_t overBudgetCount; // Iterations exceeding 19,000 us (~53 Hz frame budget)
    uint32_t iterations;      // Total ui_task loop iterations
};

/** Record one ui_task iteration's active duration (before vTaskDelay). UI task only. */
void recordUiLoopUs(uint32_t loopUs, uint32_t nowMs);
/** Lock-free snapshot of UI loop timing stats. Safe from any task. */
UiLoopStats uiLoopStats();
/** Reset peakUs and overBudgetCount for focused steady-state measurement. */
void resetUiLoopPeak();

/** Worker-only, after its final work, before retirement publication/deletion.
 * Saves a value instead of lending its short-lived task handle to diagnostics. */
void recordCurrentStack(Id id);
/** Print live boot-task watermarks or explicitly labelled completed-worker samples. */
void dumpStackWatermarks();

}  // namespace tasks
}  // namespace hal
