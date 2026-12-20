#!/usr/bin/env python3
"""Host ASan/UBSan verification for F01 static task stack slots & 2-pass quarantine.

Compiles and runs two C++14 (-fsanitize=address,undefined -Wall -Wextra -Werror)
binaries against the actual production code:
  1. Pure unit & adversarial tests on `include/hal/task_slot.h`
     (`hal::tasks::RetainedSlotState`), including oversize/zero request rejection,
     rollback semantics, 2-pass quarantine, and multi-threaded acquire races.
  2. Full integration test compiling `src/hal/hal_tasks.cpp` directly with
     controlled FreeRTOS/ESP stubs proving:
     - Positive: `OtaDownload` (12 KiB), `QrScan` (8 KiB), and `GgWave` (4 KiB)
       all spawn from the shared 12 KiB `.bss` `s_transientHeavySlot` with 0 B
       dynamic heap stack allocation, 16-byte alignment, and clean reuse after
       2 Core 0 idle passes.
     - Independence: `s_audioRtSlot` (6 KiB) and `s_camCapSlot` (4 KiB) remain
       concurrently active and isolated from `s_transientHeavySlot`.
     - Negative/Adversarial: concurrent spawn of any pair among
       `OtaDownload` / `QrScan` / `GgWave` returns `nullptr`; respawn after 0 or
       1 Core 0 idle pass returns `nullptr`; hook/create failures roll back cleanly.
"""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SLOT_UNIT_CPP = r'''
#include "hal/task_slot.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <thread>
#include <vector>

using hal::tasks::RetainedSlotState;
using hal::tasks::StackSlot;

static void testPositiveLifecycle() {
    RetainedSlotState slot(12288u);
    assert(slot.capacityBytes == 12288u);
    assert(slot.currentState() == StackSlot::Free);

    // Extra idle passes on a Free slot are harmless no-ops.
    slot.reclaimIdlePass();
    slot.reclaimIdlePass();
    assert(slot.currentState() == StackSlot::Free);

    const size_t sizes[3] = {12288u, 8192u, 4096u};
    for (size_t sz : sizes) {
        assert(slot.tryAcquire(sz));
        assert(slot.currentState() == StackSlot::Active);

        // Idle pass while Active must NOT disturb ownership.
        slot.reclaimIdlePass();
        assert(slot.currentState() == StackSlot::Active);

        // Retire -> 0 idle passes (Retiring) -> 1 idle pass (Quarantined) -> 2 idle passes (Free).
        slot.retire();
        assert(slot.currentState() == StackSlot::Retiring);
        assert(!slot.tryAcquire(sz));
        assert(slot.currentState() == StackSlot::Retiring);

        slot.reclaimIdlePass();
        assert(slot.currentState() == StackSlot::Quarantined);
        assert(!slot.tryAcquire(sz));
        assert(slot.currentState() == StackSlot::Quarantined);

        slot.reclaimIdlePass();
        assert(slot.currentState() == StackSlot::Free);
    }

    // Rollback after acquire restores Free immediately.
    assert(slot.tryAcquire(8192u));
    assert(slot.currentState() == StackSlot::Active);
    slot.rollbackAcquire();
    assert(slot.currentState() == StackSlot::Free);
    assert(slot.tryAcquire(12288u));
    slot.rollbackAcquire();
    assert(slot.currentState() == StackSlot::Free);
}

static void testAdversarialBoundsAndStates() {
    RetainedSlotState slot(12288u);

    // Oversize requests MUST fail and restore slot to Free.
    assert(!slot.tryAcquire(12289u));
    assert(slot.currentState() == StackSlot::Free);
    assert(!slot.tryAcquire(16384u));
    assert(slot.currentState() == StackSlot::Free);
    assert(!slot.tryAcquire(std::numeric_limits<size_t>::max()));
    assert(slot.currentState() == StackSlot::Free);

    // Zero-byte request MUST fail and restore slot to Free.
    assert(!slot.tryAcquire(0u));
    assert(slot.currentState() == StackSlot::Free);

    // Slot remains usable for valid size immediately after rejected oversize requests.
    assert(slot.tryAcquire(12288u));
    assert(slot.currentState() == StackSlot::Active);

    // Oversize request while Active must NOT clobber Active state back to Free!
    assert(!slot.tryAcquire(16384u));
    assert(slot.currentState() == StackSlot::Active);
    assert(!slot.tryAcquire(0u));
    assert(slot.currentState() == StackSlot::Active);

    // Oversize request while Retiring or Quarantined must NOT clobber state.
    slot.retire();
    assert(!slot.tryAcquire(16384u));
    assert(slot.currentState() == StackSlot::Retiring);

    slot.reclaimIdlePass();
    assert(!slot.tryAcquire(16384u));
    assert(slot.currentState() == StackSlot::Quarantined);

    slot.reclaimIdlePass();
    assert(slot.currentState() == StackSlot::Free);
}

static void testConcurrentAcquireRace() {
    RetainedSlotState slot(12288u);
    constexpr unsigned kRounds = 200u;
    constexpr unsigned kThreads = 4u;

    for (unsigned round = 0; round < kRounds; ++round) {
        std::atomic<unsigned> winners{0u};
        std::atomic<bool> go{false};
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        for (unsigned t = 0; t < kThreads; ++t) {
            const size_t req = (t == 0u) ? 12288u : ((t == 1u) ? 8192u : 4096u);
            threads.emplace_back([&, req]() {
                while (!go.load(std::memory_order_acquire)) {}
                if (slot.tryAcquire(req)) {
                    winners.fetch_add(1u, std::memory_order_relaxed);
                }
            });
        }
        go.store(true, std::memory_order_release);
        for (auto& th : threads) th.join();

        assert(winners.load() == 1u);
        assert(slot.currentState() == StackSlot::Active);

        slot.retire();
        slot.reclaimIdlePass();
        assert(slot.currentState() == StackSlot::Quarantined);
        slot.reclaimIdlePass();
        assert(slot.currentState() == StackSlot::Free);
    }
}

int main() {
    testPositiveLifecycle();
    testAdversarialBoundsAndStates();
    testConcurrentAcquireRace();
    std::puts("PASS task_slot.h pure unit + adversarial bounds + concurrent acquire race (ASan/UBSan)");
    return 0;
}
'''

HAL_INTEGRATION_CPP = r'''
#include "hal/hal_tasks.h"
#include "Arduino.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

Logger Serial;

namespace {

bool (*g_core0Hook)() = nullptr;
bool g_registerFails = true;
bool g_createFails = false;

unsigned g_staticCalls = 0u;
unsigned g_dynamicCalls = 0u;

struct SlotTracker {
    StackType_t* stack = nullptr;
    StaticTask_t* tcb = nullptr;
    bool pendingCleanup = false;
    uint32_t lastDepth = 0u;
    UBaseType_t lastPrio = 0u;
};

SlotTracker g_audio;
SlotTracker g_cam;
SlotTracker g_heavy;

enum class DeleteTarget { Audio, Cam, Heavy };
DeleteTarget g_deleteTarget = DeleteTarget::Heavy;

void dummyWorker(void*) {}

bool isAligned16(const void* ptr) {
    return (reinterpret_cast<uintptr_t>(ptr) % 16u) == 0u;
}

}  // namespace

int esp_register_freertos_idle_hook_for_cpu(bool (*fn)(), unsigned core) {
    assert(core == static_cast<unsigned>(hal::tasks::CORE_SVC));
    if (g_registerFails) return -1;
    g_core0Hook = fn;
    return 0;
}

TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t fn,
                                           const char* name,
                                           uint32_t stackDepth,
                                           void*,
                                           UBaseType_t priority,
                                           StackType_t* stack,
                                           StaticTask_t* tcb,
                                           BaseType_t core) {
    ++g_staticCalls;
    assert(fn != nullptr);
    assert(name != nullptr);
    assert(stack != nullptr);
    assert(tcb != nullptr);
    assert(isAligned16(stack));
    assert(core == hal::tasks::CORE_SVC);

    if (std::strcmp(name, "ota_download") == 0 ||
        std::strcmp(name, "qr_scan") == 0 ||
        std::strcmp(name, "ggwave_rx") == 0) {
        assert(!g_heavy.pendingCleanup);
        if (std::strcmp(name, "ota_download") == 0) {
            assert(stackDepth == 12288u && priority == hal::tasks::PRIO_BACKGROUND);
        } else if (std::strcmp(name, "qr_scan") == 0) {
            assert(stackDepth == 8192u && priority == hal::tasks::PRIO_SERVICE);
        } else {
            assert(stackDepth == 4096u && priority == hal::tasks::PRIO_SERVICE);
        }
        // Touch the full requested stack range so ASan verifies bounds against s_transientHeavyStack.
        std::memset(stack, 0xA5, stackDepth * sizeof(StackType_t));
        if (!g_heavy.stack) {
            g_heavy.stack = stack;
            g_heavy.tcb = tcb;
        }
        assert(stack == g_heavy.stack && tcb == g_heavy.tcb);
        g_heavy.lastDepth = stackDepth;
        g_heavy.lastPrio = priority;
        return g_createFails ? nullptr : static_cast<TaskHandle_t>(tcb);
    }

    if (std::strcmp(name, "video_capture") == 0) {
        assert(!g_cam.pendingCleanup && stackDepth == 4096u && priority == hal::tasks::PRIO_SERVICE);
        std::memset(stack, 0x5A, stackDepth * sizeof(StackType_t));
        if (!g_cam.stack) {
            g_cam.stack = stack;
            g_cam.tcb = tcb;
        }
        assert(stack == g_cam.stack && tcb == g_cam.tcb);
        g_cam.lastDepth = stackDepth;
        g_cam.lastPrio = priority;
        return g_createFails ? nullptr : static_cast<TaskHandle_t>(tcb);
    }

    // Audio RT slot (mp3_play, wav_play, camera_audio).
    assert(!g_audio.pendingCleanup && stackDepth == 6144u && priority == hal::tasks::PRIO_REALTIME);
    std::memset(stack, 0x3C, stackDepth * sizeof(StackType_t));
    if (!g_audio.stack) {
        g_audio.stack = stack;
        g_audio.tcb = tcb;
    }
    assert(stack == g_audio.stack && tcb == g_audio.tcb);
    g_audio.lastDepth = stackDepth;
    g_audio.lastPrio = priority;
    return g_createFails ? nullptr : static_cast<TaskHandle_t>(tcb);
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t,
                                   const char*,
                                   uint32_t,
                                   void*,
                                   UBaseType_t,
                                   TaskHandle_t* handle,
                                   BaseType_t) {
    ++g_dynamicCalls;
    if (g_createFails) return pdFAIL;
    static int dynamicDummy = 0;
    if (handle) *handle = &dynamicDummy;
    return pdPASS;
}

unsigned uxTaskGetStackHighWaterMark(TaskHandle_t) { return 2048u; }

void vTaskDelete(TaskHandle_t task) {
    assert(task == nullptr);
    if (g_deleteTarget == DeleteTarget::Heavy) {
        assert(!g_heavy.pendingCleanup);
        g_heavy.pendingCleanup = true;
    } else if (g_deleteTarget == DeleteTarget::Cam) {
        assert(!g_cam.pendingCleanup);
        g_cam.pendingCleanup = true;
    } else {
        assert(!g_audio.pendingCleanup);
        g_audio.pendingCleanup = true;
    }
}

int main() {
    using namespace hal::tasks;

    // 1. Verify registry specs for all 3 transient heavy workers.
    assert(std::strcmp(spec(Id::OtaDownload).name, "ota_download") == 0);
    assert(spec(Id::OtaDownload).core == CORE_SVC && spec(Id::OtaDownload).stackBytes == 12288u);
    assert(std::strcmp(spec(Id::QrScan).name, "qr_scan") == 0);
    assert(spec(Id::QrScan).core == CORE_SVC && spec(Id::QrScan).stackBytes == 8192u);
    assert(std::strcmp(spec(Id::GgWave).name, "ggwave_rx") == 0);
    assert(spec(Id::GgWave).core == CORE_SVC && spec(Id::GgWave).stackBytes == 4096u);

    // 2. Negative: idle-hook registration failure rolls back slot cleanly to Free.
    g_registerFails = true;
    assert(spawn(Id::OtaDownload, dummyWorker) == nullptr);
    assert(g_staticCalls == 0u && g_dynamicCalls == 0u);

    // 3. Negative: xTaskCreateStaticPinnedToCore failure rolls back slot cleanly to Free.
    g_registerFails = false;
    g_createFails = true;
    assert(spawn(Id::QrScan, dummyWorker) == nullptr);
    assert(g_core0Hook != nullptr);
    assert(g_staticCalls == 1u && g_dynamicCalls == 0u);
    g_createFails = false;

    // 4. Positive + Adversarial across all 3 workers on s_transientHeavySlot:
    //    OtaDownload (12K), QrScan (8K), GgWave (4K) — 0 dynamic heap allocs,
    //    strict mutual exclusion across every pair, and strict 2-pass Core 0 quarantine.
    const Id heavyIds[3] = {Id::OtaDownload, Id::QrScan, Id::GgWave};
    const uint32_t expectedBytes[3] = {12288u, 8192u, 4096u};

    for (unsigned cycle = 0u; cycle < 3u; ++cycle) {
        for (unsigned i = 0u; i < 3u; ++i) {
            const Id activeId = heavyIds[i];
            const unsigned prevStatic = g_staticCalls;

            TaskHandle_t h = spawn(activeId, dummyWorker);
            assert(h != nullptr);
            assert(g_staticCalls == prevStatic + 1u);
            assert(g_dynamicCalls == 0u);
            assert(g_heavy.lastDepth == expectedBytes[i]);

            // Adversarial: concurrent spawn of ANY of the 3 IDs (self or peers) MUST return nullptr
            // and MUST NOT call xTaskCreateStaticPinnedToCore or xTaskCreatePinnedToCore.
            for (unsigned j = 0u; j < 3u; ++j) {
                assert(spawn(heavyIds[j], dummyWorker) == nullptr);
            }
            assert(g_staticCalls == prevStatic + 1u);
            assert(g_dynamicCalls == 0u);

            // Retire via deleteCurrent -> Retiring (0 idle passes).
            g_deleteTarget = DeleteTarget::Heavy;
            deleteCurrent(activeId);
            assert(g_heavy.pendingCleanup);

            // Adversarial: respawn with 0 idle passes (Retiring) MUST fail.
            for (unsigned j = 0u; j < 3u; ++j) {
                assert(spawn(heavyIds[j], dummyWorker) == nullptr);
            }
            assert(g_staticCalls == prevStatic + 1u);

            // Idle pass 1: Retiring -> Quarantined.
            assert(g_core0Hook());

            // Adversarial: respawn with only 1 idle pass (Quarantined) MUST STILL fail!
            for (unsigned j = 0u; j < 3u; ++j) {
                assert(spawn(heavyIds[j], dummyWorker) == nullptr);
            }
            assert(g_staticCalls == prevStatic + 1u);

            // Simulate FreeRTOS idle task completing deleted-TCB cleanup before 2nd hook pass.
            g_heavy.pendingCleanup = false;

            // Idle pass 2: Quarantined -> Free.
            assert(g_core0Hook());
        }
    }

    // 5. Partitioned 12 KiB shared Core 0 worker pool invariants:
    //    (a) Split mode: audio_rt (6K) and cam_cap (4K) CAN run concurrently on disjoint
    //        sub-ranges of the 12 KiB union with distinct TCBs (Video recording!).
    assert(spawn(Id::Mp3Play, dummyWorker) != nullptr);
    assert(spawn(Id::VideoCapture, dummyWorker) != nullptr);
    assert(g_dynamicCalls == 0u);
    assert(g_audio.stack != nullptr && g_cam.stack != nullptr);
    assert(g_audio.stack != g_cam.stack);
    assert(static_cast<size_t>(g_cam.stack - g_audio.stack) == 6144u);
    assert(g_audio.tcb != g_cam.tcb);

    //    (b) Adversarial: while EITHER audio_rt OR cam_cap is Active/Retiring/Quarantined,
    //        NONE of OtaDownload/QrScan/GgWave can overlap the pool.
    assert(spawn(Id::OtaDownload, dummyWorker) == nullptr);
    assert(spawn(Id::QrScan, dummyWorker) == nullptr);
    assert(spawn(Id::GgWave, dummyWorker) == nullptr);
    assert(spawn(Id::WavPlay, dummyWorker) == nullptr);
    assert(spawn(Id::VideoMic, dummyWorker) == nullptr);
    assert(spawn(Id::VideoCapture, dummyWorker) == nullptr);

    // Retire audio_rt only: cam_cap stays Active, heavy MUST remain blocked even after 2 idle passes.
    g_deleteTarget = DeleteTarget::Audio;
    deleteCurrent(Id::Mp3Play);
    assert(g_core0Hook());  // Audio -> Quarantined; Cam still Active.
    assert(spawn(Id::OtaDownload, dummyWorker) == nullptr);
    assert(spawn(Id::WavPlay, dummyWorker) == nullptr);
    g_audio.pendingCleanup = false;
    assert(g_core0Hook());  // Audio -> Free; Cam STILL Active!
    assert(spawn(Id::OtaDownload, dummyWorker) == nullptr);
    assert(spawn(Id::QrScan, dummyWorker) == nullptr);
    assert(spawn(Id::GgWave, dummyWorker) == nullptr);

    // Now retire cam_cap; heavy MUST stay blocked until 2 idle passes clear Cam quarantine.
    g_deleteTarget = DeleteTarget::Cam;
    deleteCurrent(Id::VideoCapture);
    assert(spawn(Id::OtaDownload, dummyWorker) == nullptr);
    assert(g_core0Hook());  // Cam -> Quarantined.
    assert(spawn(Id::OtaDownload, dummyWorker) == nullptr);
    g_cam.pendingCleanup = false;
    assert(g_core0Hook());  // Both halves Free!

    //    (c) Heavy mode: OtaDownload (12K) claims the full 12 KiB union starting at audio_rt base
    //        and MUST mutually exclude audio_rt and cam_cap until 2 idle passes clear quarantine.
    assert(spawn(Id::OtaDownload, dummyWorker) != nullptr);
    assert(g_heavy.stack == g_audio.stack);  // Exact zero-waste 12 KiB union overlay!
    assert(g_heavy.tcb == g_audio.tcb);      // Reuses audio_rt TCB (0 extra StaticTask_t).
    assert(spawn(Id::Mp3Play, dummyWorker) == nullptr);
    assert(spawn(Id::WavPlay, dummyWorker) == nullptr);
    assert(spawn(Id::VideoMic, dummyWorker) == nullptr);
    assert(spawn(Id::VideoCapture, dummyWorker) == nullptr);
    assert(spawn(Id::QrScan, dummyWorker) == nullptr);
    assert(spawn(Id::GgWave, dummyWorker) == nullptr);

    g_deleteTarget = DeleteTarget::Heavy;
    deleteCurrent(Id::OtaDownload);
    assert(spawn(Id::VideoMic, dummyWorker) == nullptr);
    assert(spawn(Id::VideoCapture, dummyWorker) == nullptr);
    assert(g_core0Hook());  // Heavy -> Quarantined.
    assert(spawn(Id::VideoMic, dummyWorker) == nullptr);
    assert(spawn(Id::VideoCapture, dummyWorker) == nullptr);
    assert(spawn(Id::GgWave, dummyWorker) == nullptr);
    g_heavy.pendingCleanup = false;
    assert(g_core0Hook());  // Heavy -> Free.

    // Split mode immediately works again after heavy quarantine clears!
    assert(spawn(Id::VideoMic, dummyWorker) != nullptr);
    assert(spawn(Id::VideoCapture, dummyWorker) != nullptr);
    assert(g_dynamicCalls == 0u);

    // 6. Unslotted transient worker (VideoPreview) still uses ordinary dynamic allocation.
    assert(spawn(Id::VideoPreview, dummyWorker) != nullptr);
    assert(g_dynamicCalls == 1u);

    std::puts(
        "PASS hal_tasks.cpp static slot integration: 12 KiB shared Core 0 worker pool "
        "(split audio_rt 6K + cam_cap 4K concurrent; heavy OtaDownload 12K / QrScan 8K / "
        "GgWave 4K mutually exclusive, 0 B heap, 2-pass Core 0 quarantine) (ASan/UBSan)");
    return 0;
}
'''


def main() -> int:
    cxx = shutil.which("c++") or "c++"
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)

        def write(rel: str, text: str) -> Path:
            path = temp / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
            return path

        # 1. Pure unit + adversarial + concurrency test on include/hal/task_slot.h
        unit_src = write("test_slot_unit.cpp", SLOT_UNIT_CPP)
        unit_bin = temp / "test_slot_unit"
        subprocess.run(
            [
                cxx,
                "-std=c++14",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-g",
                "-pthread",
                f"-I{ROOT / 'include'}",
                str(unit_src),
                "-o",
                str(unit_bin),
            ],
            check=True,
        )
        subprocess.run([str(unit_bin)], check=True)

        # 2. Full production integration test compiling src/hal/hal_tasks.cpp
        stubs = temp / "stubs"
        write(
            "stubs/freertos/FreeRTOS.h",
            "#pragma once\n"
            "#include <stdint.h>\n"
            "using BaseType_t = int;\n"
            "using UBaseType_t = unsigned;\n"
            "using StackType_t = uint8_t;\n"
            "using TaskFunction_t = void (*)(void*);\n"
            "using TaskHandle_t = void*;\n"
            "struct StaticTask_t { int value; };\n"
            "#define pdPASS 1\n"
            "#define pdFAIL 0\n",
        )
        write(
            "stubs/freertos/task.h",
            "#pragma once\n"
            '#include "freertos/FreeRTOS.h"\n'
            "BaseType_t xTaskCreatePinnedToCore(TaskFunction_t, const char*, uint32_t, void*, UBaseType_t, TaskHandle_t*, BaseType_t);\n"
            "TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t, const char*, uint32_t, void*, UBaseType_t, StackType_t*, StaticTask_t*, BaseType_t);\n"
            "unsigned uxTaskGetStackHighWaterMark(TaskHandle_t);\n"
            "void vTaskDelete(TaskHandle_t);\n",
        )
        write(
            "stubs/Arduino.h",
            "#pragma once\n"
            "struct Logger { template <class... A> void printf(const char*, A...) {} };\n"
            "extern Logger Serial;\n",
        )
        write(
            "stubs/esp_heap_caps.h",
            "#pragma once\n"
            "#include <stddef.h>\n"
            "#define MALLOC_CAP_INTERNAL 1\n"
            "inline size_t heap_caps_get_free_size(int) { return 38000; }\n"
            "inline size_t heap_caps_get_largest_free_block(int) { return 3060; }\n",
        )
        write(
            "stubs/esp_freertos_hooks.h",
            "#pragma once\n"
            "#define ESP_OK 0\n"
            "int esp_register_freertos_idle_hook_for_cpu(bool (*)(), unsigned);\n",
        )

        integ_src = write("test_hal_integration.cpp", HAL_INTEGRATION_CPP)
        integ_bin = temp / "test_hal_integration"
        subprocess.run(
            [
                cxx,
                "-std=c++14",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-g",
                f"-I{stubs}",
                f"-I{ROOT / 'include'}",
                str(integ_src),
                str(ROOT / "src/hal/hal_tasks.cpp"),
                "-o",
                str(integ_bin),
            ],
            check=True,
        )
        subprocess.run([str(integ_bin)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
