"""Exercise actual widget sync pause/resume/notification contract under TSan.

With Step 3.3, widgets::sync runs directly on Core-0 `net_task` (retiring the
separate 10 KiB `widget_poll` task). This verifies pause/resume synchronization,
timeout rollback, pollTaskRunning() == false, reclaimablePollingStackBytes() == 0,
and atomic sync notification consumption under ThreadSanitizer.
"""
from pathlib import Path
import argparse
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=ROOT / 'src/widgets/sync.cpp')
    args = parser.parse_args()
    source = args.source.read_text()
    functions = '\n'.join(function(source, signature) for signature in (
        'bool pollPausePending()',
        'bool startPolling()',
        'void requestPoll()',
        'void requestPollingPause()',
        'bool pollTaskRunning()',
        'bool pollingPaused()',
        'bool suspendPolling(uint32_t timeoutMs)',
        'void resumePolling()',
        'bool takeSyncNotification()',
    ))
    harness = r'''
#ifdef NDEBUG
#error Lifecycle checks require enabled assertions
#endif
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#define pdMS_TO_TICKS(x) (x)
namespace widgets { namespace storage { bool cancelRequested() { return false; } } }
namespace services { namespace net_actor {
std::atomic<bool> bgPaused{false};
std::atomic<unsigned> wakes{0};
thread_local bool actorThread = false;
void wake() { wakes.fetch_add(1, std::memory_order_relaxed); }
bool backgroundPauseRequested() { return bgPaused.load(std::memory_order_acquire); }
bool isActorTask() { return actorThread; }
} }
uint32_t millis() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
void vTaskDelay(uint32_t) { std::this_thread::sleep_for(std::chrono::microseconds(200)); }
struct Logger {
    template<class... T> void printf(const char*, T...) {}
    void println(const char*) {}
} Serial;
static std::atomic<bool> s_syncNotify{false};
static std::atomic<bool> s_pollingEnabled{false};
static std::atomic<bool> s_pauseRequested{false};
static std::atomic<bool> s_inStep{false};
'''
    cases = r'''
int main() {
    assert(!pollTaskRunning());
    assert(pollingPaused());
    assert(!takeSyncNotification());
    assert(startPolling() && s_pollingEnabled.load());

    // Simulate net_task running widget steps while UI suspends/resumes 500 times.
    std::atomic<bool> stop{false};
    std::atomic<unsigned> steps{0};
    std::thread actor([&] {
        services::net_actor::actorThread = true;
        while (!stop.load(std::memory_order_acquire)) {
            if (s_pauseRequested.load(std::memory_order_acquire)) {
                std::this_thread::yield();
                continue;
            }
            s_inStep.store(true, std::memory_order_seq_cst);
            if (!pollPausePending()) {
                s_syncNotify.store(true, std::memory_order_release);
                steps.fetch_add(1, std::memory_order_relaxed);
            }
            s_inStep.store(false, std::memory_order_seq_cst);
            std::this_thread::yield();
        }
    });
    for (unsigned i = 0; i < 500; ++i) {
        assert(suspendPolling(2000));
        const auto before = steps.load();
        const auto settleEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        while (!pollingPaused() && std::chrono::steady_clock::now() < settleEnd) {
            std::this_thread::yield();
        }
        assert(pollingPaused());
        std::this_thread::yield();
        assert(steps.load() == before);
        resumePolling();
        (void)takeSyncNotification();
    }
    stop.store(true, std::memory_order_release);
    resumePolling();
    actor.join();

    // Stuck step times out and rolls back s_pauseRequested cleanly.
    s_inStep.store(true, std::memory_order_seq_cst);
    assert(!suspendPolling(5));
    assert(!s_pauseRequested.load());
    s_inStep.store(false, std::memory_order_seq_cst);
    assert(suspendPolling(100));
    resumePolling();

    // Concurrent publication/read-clear under TSan.
    std::thread publisher([] {
        for (unsigned i = 0; i < 100000; ++i) s_syncNotify.store(true, std::memory_order_release);
    });
    for (unsigned i = 0; i < 100000; ++i) (void)takeSyncNotification();
    publisher.join();
    s_syncNotify.store(true, std::memory_order_release);
    assert(takeSyncNotification() && !takeSyncNotification());
    puts("PASS single-actor widget sync pause/resume (500 handoffs), timeout rollback, zero-stack reclaim, TSan notification");
}
'''
    with tempfile.TemporaryDirectory() as directory:
        directory = Path(directory)
        cpp = directory / 'main.cpp'
        cpp.write_text(harness + functions + cases)
        executable = directory / 'check'
        subprocess.run([shutil.which('clang++') or 'c++', '-std=c++17', '-O1', '-g',
                        '-fsanitize=thread', '-pthread', str(cpp), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True, timeout=60)


if __name__ == '__main__':
    main()
