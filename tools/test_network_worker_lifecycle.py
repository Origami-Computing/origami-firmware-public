"""Compile actual single-actor net_poll_lifecycle.cpp and verify start/stop/TLS
cancellation and concurrent StepScope handoffs under ASan/UBSan or TSan.
"""
from pathlib import Path
import argparse
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--thread-sanitizer', action='store_true')
p.add_argument('--restart-admission-probe', action='store_true')
args = p.parse_args()

with tempfile.TemporaryDirectory() as directory:
    temp = Path(directory)

    def write(name, data):
        f = temp / name
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text(data)

    write('freertos/FreeRTOS.h', '#pragma once\n#include <stdint.h>\n#define pdMS_TO_TICKS(x) (x)\n')
    write('freertos/task.h', '''#pragma once
#include <stdint.h>
using TaskHandle_t = void*;
TaskHandle_t xTaskGetCurrentTaskHandle();
void vTaskDelay(uint32_t);
''')
    write('freertos/portmacro.h', '''#pragma once
#include <mutex>
using portMUX_TYPE = std::mutex;
#define portMUX_INITIALIZER_UNLOCKED {}
inline void portENTER_CRITICAL(portMUX_TYPE* m) { m->lock(); }
inline void portEXIT_CRITICAL(portMUX_TYPE* m) { m->unlock(); }
''')
    write('Arduino.h', '''#pragma once
#include <stdint.h>
struct Logger { void println(const char*) {} template<class... A> void printf(const char*, A...) {} };
extern Logger Serial;
uint32_t millis();
''')
    write('core/telemetry.h', '#pragma once\n#define LOGI(...) ((void)0)\n')
    write('services/net_actor.h', '''#pragma once
#include <atomic>
namespace services { namespace net_actor {
extern std::atomic<bool> bgPaused;
extern std::atomic<unsigned> wakes;
extern thread_local bool isActor;
inline void wake() { wakes.fetch_add(1, std::memory_order_relaxed); }
inline bool backgroundPauseRequested() { return bgPaused.load(std::memory_order_acquire); }
inline bool isActorTask() { return isActor; }
} }
''')
    write('test.cpp', r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>
#include "Arduino.h"
#include "freertos/task.h"
#include "services/net_poll.h"
#include "services/net_actor.h"
#include "net_poll_lifecycle.h"

Logger Serial;
namespace services { namespace net_actor {
std::atomic<bool> bgPaused{false};
std::atomic<unsigned> wakes{0};
thread_local bool isActor = false;
} }
int actorId = 1, uiId = 2;
thread_local TaskHandle_t currentHandle = &uiId;
TaskHandle_t xTaskGetCurrentTaskHandle() { return currentHandle; }
uint32_t millis() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
void vTaskDelay(uint32_t) { std::this_thread::sleep_for(std::chrono::microseconds(200)); }

int main() {
    using namespace services::net_poll;
    assert(!lifecycle::enabled());
    assert(!running());
    assert(!startRequested());

    // Coalesced requestStart() -> startRequested() enables polling.
    requestStart();
    assert(startRequested());
    assert(lifecycle::enabled());
    assert(!startRequested());  // Consumed once.

    // Stop cancels pending start request before admission.
    requestStart();
    requestStop();
    assert(!startRequested());
    assert(!lifecycle::enabled());
    assert(stopRequested());

    // StepScope identifies current net_task worker and TLS handshake cancellation.
    assert(start());
    assert(lifecycle::enabled() && !stopRequested());
    {
        currentHandle = &actorId;
        services::net_actor::isActor = true;
        lifecycle::StepScope scope;
        assert(running());
        assert(isCurrentWorker());
        assert(!cancelHandshakeForCurrentTask());

        // Another task sees isCurrentWorker() == false.
        currentHandle = &uiId;
        assert(!isCurrentWorker());
        assert(!cancelHandshakeForCurrentTask());

        // Background pause triggers stopRequested() and TLS cancel on actor task.
        services::net_actor::bgPaused.store(true);
        currentHandle = &actorId;
        assert(stopRequested());
        assert(cancelHandshakeForCurrentTask());
        services::net_actor::bgPaused.store(false);
        assert(!cancelHandshakeForCurrentTask());
    }
    assert(!running());
    assert(!isCurrentWorker());

    // Concurrent stop/start handoff across UI and net_task under sanitizer.
    currentHandle = &uiId;
    services::net_actor::isActor = false;
    std::atomic<bool> done{false};
    std::thread actor([&] {
        currentHandle = &actorId;
        services::net_actor::isActor = true;
        while (!done.load(std::memory_order_acquire)) {
            if (lifecycle::enabled() && !stopRequested()) {
                lifecycle::StepScope scope;
                std::this_thread::yield();
            } else {
                std::this_thread::yield();
            }
        }
    });
    for (int i = 0; i < 400; ++i) {
        assert(start());
        std::this_thread::yield();
        assert(stop(2000));
        assert(!running());
    }
    done.store(true, std::memory_order_release);
    actor.join();
    puts("PASS single-actor net_poll_lifecycle: coalescing, StepScope TLS cancel, 400 concurrent start/stop handoffs");
    return 0;
}
''')
    subprocess.run([
        'c++', '-std=c++14', '-pthread', '-g',
        '-fsanitize=' + ('thread' if args.thread_sanitizer else 'address,undefined'),
        '-I' + str(temp), '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'src/services'),
        str(temp / 'test.cpp'), str(ROOT / 'src/services/net_poll_lifecycle.cpp'),
        '-o', str(temp / 'test'),
    ], check=True)
    subprocess.run([str(temp / 'test')], check=True, timeout=45)
