#include "hal/hal_tasks.h"
#include "hal/task_slot.h"
#include "kernel/static_tasks.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_freertos_hooks.h>
#include <atomic>

namespace hal {
namespace tasks {

// Central task registry — one row per task.
// To change a task's core, priority, or stack: edit this table only.
// The row order MUST match the Id enum in hal_tasks.h.
static constexpr Spec kSpecs[] = {
    //  name          core        priority          stackBytes
    // Sized from on-device minimum-free watermarks on fully assembled N16R8.
    // Task stacks consume scarce internal DRAM (not the 8 MB PSRAM), so large
    // speculative margins here directly starve camera/I2S/TLS DMA allocations.
    { "ui_task",      CORE_UI,    PRIO_REALTIME,    12288 },  // Static .bss actor (kernel::tasks::ActorId::Ui): pure 53 Hz display pipeline
    { "sys_hw_task",  CORE_UI,    PRIO_HARDWARE,     4096 },  // Static .bss actor (kernel::tasks::ActorId::SysHw): I2C polling + 1 ms haptics
    { "storage_task", CORE_SVC,   PRIO_SERVICE,      6144 },  // Static .bss actor (kernel::tasks::ActorId::Storage): sole NVS writer, /kami/outbox.log, serialized SD writes
    { "net_task",     CORE_SVC,   PRIO_NETWORK,     14336 },  // Static .bss actor (kernel::tasks::ActorId::Net): Agent WS, net_poll, UploadQueue/outbox, widgets::sync, ota_notice
    { "wifi_mgr",     CORE_SVC,   PRIO_SERVICE,      4096 },  // Id::WifiMgr
    { "qr_scan",      CORE_SVC,   PRIO_SERVICE,      8192 },  // Id::QrScan (static transient_heavy slot; 22KB decode scratch moved to PSRAM)
    // Exclusive realtime audio workers share the frozen 6 KiB static .bss
    // audio_rt slot (kernel::tasks::kAudioRtTaskStackBytes), eliminating dynamic
    // stack allocation and giving MP3/WAV/mic capture full 6,144 B headroom.
    { "mp3_play",     CORE_SVC,   PRIO_REALTIME,     6144 },  // Id::Mp3Play (static audio_rt slot)
    { "wav_play",     CORE_SVC,   PRIO_REALTIME,     6144 },  // Id::WavPlay (static audio_rt slot)
    // Preserve certificate-verification headroom for OTA firmware downloads
    // in the mutually-exclusive 12 KiB static .bss transient_heavy slot.
    { "ota_download", CORE_SVC,   PRIO_BACKGROUND,  12288 },  // Id::OtaDownload (static transient_heavy slot)
    // Move 4096 B PCM scratch to PSRAM, preserving the measured 2820 B margin
    // while sharing the 12 KiB static .bss transient_heavy slot across
    // Camera-fragmented internal heaps.
    { "ggwave_rx",    CORE_SVC,   PRIO_SERVICE,      4096 },  // Id::GgWave (static transient_heavy slot)
    { "video_write",  CORE_SVC,   PRIO_BACKGROUND,   4096 },
    { "video_read",   CORE_SVC,   PRIO_BACKGROUND,   4096 },
    // Probe WAV finalization left only 336 B free at 4096 on rev4; retains
    // full 6,144 B in the shared static audio_rt slot.
    { "camera_audio", CORE_SVC,   PRIO_REALTIME,     6144 },  // Id::VideoMic (static audio_rt slot)
    { "video_capture",CORE_SVC,   PRIO_SERVICE,      4096 },  // Id::VideoCapture (static cam_cap slot)
    { "video_preview",CORE_SVC,   PRIO_BACKGROUND,   6144 },
};

static_assert(sizeof(kSpecs) / sizeof(kSpecs[0]) == (size_t)Id::_Count,
              "kSpecs row count must match hal::tasks::Id enum");

struct Observation {
    std::atomic<TaskHandle_t> handle{nullptr};
    std::atomic<uint32_t> completedMinimumPlusOne{0};
};
static Observation s_observations[(size_t)Id::_Count];
// Frozen 6-actor static .bss stack alignment (46 KiB = 47,104 B actor budget):
//   ui_task (12 KiB in main_menu.cpp) + net_task (14 KiB in net_actor.cpp) +
//   storage_task (6 KiB in storage_actor.cpp) + sys_hw_task (4 KiB in sys_hw.cpp) +
//   shared Core 0 worker pool (12 KiB total here = +2 KiB over audio_rt 6 KiB + cam_cap 4 KiB).
//
// In split mode, audio_rt (6 KiB) and cam_cap (4 KiB) execute concurrently
// (e.g., Video recording: camera_audio + video_capture).
// In mutually-exclusive heavy mode, ota_download (12 KiB), qr_scan (8 KiB), or
// ggwave_rx (4 KiB) claims the full 12 KiB static .bss union with 0 B heap stack
// allocation while preserving internal DRAM headroom for BLE light-sleep restore
// and Section 5A DRAM/DMA floors.
static constexpr size_t kAudioRtStackBytes        = kernel::tasks::kAudioRtTaskStackBytes;
static constexpr size_t kCamCapStackBytes         = kernel::tasks::kCamCapTaskStackBytes;
static constexpr size_t kTransientHeavyStackBytes = 12288u;
union SharedCore0WorkerPool {
    struct {
        alignas(16) StackType_t audioRt[kAudioRtStackBytes / sizeof(StackType_t)];
        alignas(16) StackType_t camCap[kCamCapStackBytes / sizeof(StackType_t)];
    } split;
    alignas(16) StackType_t transientHeavy[kTransientHeavyStackBytes / sizeof(StackType_t)];
};
static_assert(sizeof(SharedCore0WorkerPool) == kTransientHeavyStackBytes,
              "Shared Core 0 worker pool must occupy exact 12 KiB static .bss");
static_assert(kAudioRtStackBytes + kCamCapStackBytes <= kTransientHeavyStackBytes,
              "Split audio_rt + cam_cap must fit disjointly within 12 KiB shared worker pool");
alignas(16) static SharedCore0WorkerPool s_sharedWorkerPool;
static StaticTask_t s_audioRtOrHeavyTcb;
static StaticTask_t s_camCapTcb;
static SharedWorkerPoolState s_sharedPoolState(
    kAudioRtStackBytes, kCamCapStackBytes, kTransientHeavyStackBytes);
static std::atomic<bool> s_core0ReclaimHookRegistered{false};

static constexpr bool matchesActorSpec(const Spec& s, const kernel::tasks::ActorSpec& a) {
    return s.core == a.core && s.priority == a.priority && s.stackBytes == a.stackBytes;
}
static_assert(matchesActorSpec(kSpecs[(size_t)Id::Ui], kernel::tasks::actorSpec(kernel::tasks::ActorId::Ui)) &&
              matchesActorSpec(kSpecs[(size_t)Id::Net], kernel::tasks::actorSpec(kernel::tasks::ActorId::Net)) &&
              matchesActorSpec(kSpecs[(size_t)Id::Storage], kernel::tasks::actorSpec(kernel::tasks::ActorId::Storage)) &&
              matchesActorSpec(kSpecs[(size_t)Id::SysHw], kernel::tasks::actorSpec(kernel::tasks::ActorId::SysHw)),
              "Boot static actor specs (core, priority, stackBytes) must match kernel/static_tasks.h");
static_assert(matchesActorSpec(kSpecs[(size_t)Id::Mp3Play], kernel::tasks::actorSpec(kernel::tasks::ActorId::AudioRt)) &&
              matchesActorSpec(kSpecs[(size_t)Id::WavPlay], kernel::tasks::actorSpec(kernel::tasks::ActorId::AudioRt)) &&
              matchesActorSpec(kSpecs[(size_t)Id::VideoMic], kernel::tasks::actorSpec(kernel::tasks::ActorId::AudioRt)) &&
              kSpecs[(size_t)Id::Mp3Play].core == CORE_SVC,
              "Exclusive audio_rt workers must match ActorId::AudioRt on CORE_SVC");
static_assert(matchesActorSpec(kSpecs[(size_t)Id::VideoCapture], kernel::tasks::actorSpec(kernel::tasks::ActorId::CamCap)) &&
              kSpecs[(size_t)Id::VideoCapture].core == CORE_SVC,
              "video_capture must match ActorId::CamCap (4 KiB static cam_cap stack on CORE_SVC)");
static_assert(kTransientHeavyStackBytes == 12288u &&
              (kTransientHeavyStackBytes % 16u) == 0u,
              "Transient heavy static stack slot must be 12 KiB (16-byte aligned)");
static_assert(kSpecs[(size_t)Id::OtaDownload].stackBytes == kTransientHeavyStackBytes &&
              kSpecs[(size_t)Id::QrScan].stackBytes <= kTransientHeavyStackBytes &&
              kSpecs[(size_t)Id::GgWave].stackBytes <= kTransientHeavyStackBytes &&
              kSpecs[(size_t)Id::OtaDownload].core == CORE_SVC &&
              kSpecs[(size_t)Id::QrScan].core == CORE_SVC &&
              kSpecs[(size_t)Id::GgWave].core == CORE_SVC,
              "Transient heavy workers (ota_download, qr_scan, ggwave_rx) must fit the 12 KiB static slot on CORE_SVC");
static_assert(kernel::tasks::kUiTaskStackBytes + kernel::tasks::kNetTaskStackBytes +
              kernel::tasks::kStorageTaskStackBytes + kAudioRtStackBytes +
              kernel::tasks::kSysHwTaskStackBytes + kCamCapStackBytes ==
              kernel::tasks::kTotalActorStackBytes,
              "Total 6-actor static .bss stacks must equal exact 46 KiB");

struct PoolBinding {
    PoolLane lane;
    StackType_t* stack;
    StaticTask_t* tcb;
};

static bool retainedPoolBinding(Id id, PoolBinding& out) {
    if (id == Id::Mp3Play || id == Id::WavPlay || id == Id::VideoMic) {
        out = { PoolLane::AudioRt, s_sharedWorkerPool.split.audioRt, &s_audioRtOrHeavyTcb };
        return true;
    }
    if (id == Id::VideoCapture) {
        out = { PoolLane::CamCap, s_sharedWorkerPool.split.camCap, &s_camCapTcb };
        return true;
    }
    if (id == Id::OtaDownload || id == Id::QrScan || id == Id::GgWave) {
        out = { PoolLane::TransientHeavy, s_sharedWorkerPool.transientHeavy, &s_audioRtOrHeavyTcb };
        return true;
    }
    return false;
}
static bool reclaimRetainedStacksCore0() {
    // IDF's same-core idle task cleans deleted TCBs before idle hooks.
    // Use TWO observations: retirement can preempt an idle iteration after its
    // cleanup but before this hook. The next iteration necessarily cleans it.
    s_sharedPoolState.reclaimIdlePass();
    return true;
}
static bool bootLifetime(Id id) {
    return id == Id::Ui || id == Id::SysHw || id == Id::Storage || id == Id::Net ||
           id == Id::WifiMgr;
}

const Spec& spec(Id id) {
    return kSpecs[(size_t)id];
}

TaskHandle_t spawn(Id id, TaskFunction_t fn, void* arg) {
    const Spec& s = spec(id);
    const size_t dramFreeBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t dramLargestBefore =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    TaskHandle_t handle = nullptr;
    BaseType_t ok = pdFAIL;
    PoolBinding binding{};
    if (retainedPoolBinding(id, binding)) {
        if (!s_sharedPoolState.tryAcquire(binding.lane, s.stackBytes)) return nullptr;
        bool hookOk = s_core0ReclaimHookRegistered.load(std::memory_order_acquire);
        if (!hookOk) {
            hookOk = esp_register_freertos_idle_hook_for_cpu(
                reclaimRetainedStacksCore0, CORE_SVC) == ESP_OK;
            if (hookOk) s_core0ReclaimHookRegistered.store(true, std::memory_order_release);
        }
        if (hookOk) {
            handle = xTaskCreateStaticPinnedToCore(
                fn, s.name, static_cast<uint32_t>(s.stackBytes / sizeof(StackType_t)),
                arg, s.priority, binding.stack, binding.tcb, s.core);
        }
        if (handle) ok = pdPASS;
        else s_sharedPoolState.rollbackAcquire(binding.lane);
    } else {
        ok = xTaskCreatePinnedToCore(fn, s.name, s.stackBytes, arg, s.priority, &handle, s.core);
    }
    if (ok != pdPASS) {
        Serial.printf("[tasks] FAILED to spawn '%s' (core=%d prio=%u stack=%u) "
                      "dramFree=%u dramLargest=%u\n",
                      s.name, (int)s.core, (unsigned)s.priority,
                      (unsigned)s.stackBytes, (unsigned)dramFreeBefore,
                      (unsigned)dramLargestBefore);
        return nullptr;
    }
    Serial.printf("[tasks] spawned '%s' core=%d prio=%u stack=%uB "
                  "dramFreeBefore=%u dramLargestBefore=%u\n",
                  s.name, (int)s.core, (unsigned)s.priority,
                  (unsigned)s.stackBytes, (unsigned)dramFreeBefore,
                  (unsigned)dramLargestBefore);
    // Restartable workers may self-delete. Only boot-lifetime handles remain
    // valid for later cross-task watermark queries.
    if (bootLifetime(id)) s_observations[(size_t)id].handle.store(handle);
    return handle;
}

void registerBootHandle(Id id, TaskHandle_t handle) {
    if ((size_t)id >= (size_t)Id::_Count || !handle) return;
    const Spec& s = spec(id);
    if (bootLifetime(id)) s_observations[(size_t)id].handle.store(handle);
    Serial.printf("[tasks] registered static '%s' core=%d prio=%u stack=%uB\n",
                  s.name, (int)s.core, (unsigned)s.priority, (unsigned)s.stackBytes);
}

void deleteCurrent(Id id) {
    PoolBinding binding{};
    if (retainedPoolBinding(id, binding)) {
        s_sharedPoolState.retire(binding.lane);
    }
    s_observations[(size_t)id].handle.store(nullptr);
    // No blocking operation between publication and deletion: all shared-slot workers are
    // pinned above idle priority on CORE_SVC. The idle hook owns actual reuse.
    vTaskDelete(nullptr);
}

void recordCurrentStack(Id id) {
    const uint32_t minimum = uxTaskGetStackHighWaterMark(nullptr);
    s_observations[(size_t)id].completedMinimumPlusOne.store(minimum + 1u);
}

void dumpStackWatermarks() {
    for (size_t i = 0; i < (size_t)Id::_Count; ++i) {
        const Spec& s = kSpecs[i];
        if (!bootLifetime((Id)i)) {
            const uint32_t saved = s_observations[i].completedMinimumPlusOne.load();
            if (saved) Serial.printf("[tasks] %-11s configured=%uB minFree=%uB completed=1\n",
                                     s.name, (unsigned)s.stackBytes, (unsigned)(saved - 1u));
            else Serial.printf("[tasks] %-11s watermark unavailable configured=%uB\n",
                               s.name, (unsigned)s.stackBytes);
            continue;
        }
        TaskHandle_t h = s_observations[i].handle.load();
        if (!h) {
            Serial.printf("[tasks] %-11s not running configured=%uB\n",
                          s.name, (unsigned)s.stackBytes);
            continue;
        }
        Serial.printf("[tasks] %-11s configured=%uB minFree=%uB\n",
                      s.name, (unsigned)s.stackBytes,
                      (unsigned)uxTaskGetStackHighWaterMark(h));
    }
}

namespace {
constexpr uint32_t kUiFrameBudgetUs = 19000u;  // ~53 Hz target frame budget (18.87 ms)
std::atomic<uint32_t> s_uiHz{0u};
std::atomic<uint32_t> s_uiLastUs{0u};
std::atomic<uint32_t> s_uiAvgUs{0u};
std::atomic<uint32_t> s_uiWindowMaxUs{0u};
std::atomic<uint32_t> s_uiPeakUs{0u};
std::atomic<uint32_t> s_uiOverBudget{0u};
std::atomic<uint32_t> s_uiIterations{0u};
// UI-task-only window accumulators.
uint32_t s_uiWinStartMs = 0u;
uint32_t s_uiWinIters   = 0u;
uint64_t s_uiWinSumUs   = 0u;
uint32_t s_uiWinMaxUs   = 0u;
}  // namespace

void recordUiLoopUs(uint32_t loopUs, uint32_t nowMs) {
    s_uiLastUs.store(loopUs, std::memory_order_relaxed);
    s_uiIterations.fetch_add(1u, std::memory_order_relaxed);
    if (loopUs > kUiFrameBudgetUs) {
        s_uiOverBudget.fetch_add(1u, std::memory_order_relaxed);
    }
    uint32_t prevPeak = s_uiPeakUs.load(std::memory_order_relaxed);
    while (loopUs > prevPeak &&
           !s_uiPeakUs.compare_exchange_weak(prevPeak, loopUs, std::memory_order_relaxed)) {}

    if (s_uiWinStartMs == 0u) s_uiWinStartMs = nowMs ? nowMs : 1u;
    ++s_uiWinIters;
    s_uiWinSumUs += loopUs;
    if (loopUs > s_uiWinMaxUs) s_uiWinMaxUs = loopUs;

    const uint32_t elapsedMs = (uint32_t)(nowMs - s_uiWinStartMs);
    if (elapsedMs >= 1000u && s_uiWinIters > 0u) {
        const uint32_t hz = (uint32_t)(((uint64_t)s_uiWinIters * 1000ull) / elapsedMs);
        const uint32_t avg = (uint32_t)(s_uiWinSumUs / s_uiWinIters);
        s_uiHz.store(hz, std::memory_order_relaxed);
        s_uiAvgUs.store(avg, std::memory_order_relaxed);
        s_uiWindowMaxUs.store(s_uiWinMaxUs, std::memory_order_relaxed);
        s_uiWinStartMs = nowMs ? nowMs : 1u;
        s_uiWinIters   = 0u;
        s_uiWinSumUs   = 0u;
        s_uiWinMaxUs   = 0u;
    }
}

UiLoopStats uiLoopStats() {
    UiLoopStats out{};
    out.hz              = s_uiHz.load(std::memory_order_relaxed);
    out.lastUs          = s_uiLastUs.load(std::memory_order_relaxed);
    out.avgUs           = s_uiAvgUs.load(std::memory_order_relaxed);
    out.windowMaxUs     = s_uiWindowMaxUs.load(std::memory_order_relaxed);
    out.peakUs          = s_uiPeakUs.load(std::memory_order_relaxed);
    out.overBudgetCount = s_uiOverBudget.load(std::memory_order_relaxed);
    out.iterations      = s_uiIterations.load(std::memory_order_relaxed);
    return out;
}

void resetUiLoopPeak() {
    s_uiPeakUs.store(0u, std::memory_order_relaxed);
    s_uiOverBudget.store(0u, std::memory_order_relaxed);
}

}  // namespace tasks
}  // namespace hal
