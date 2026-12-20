"""Verify sys_hw_task TWDT subscription, sleep unsubscribe/resume, and >15s stall attribution.

Compiles the real src/core/watchdog.cpp and src/services/sys_hw.cpp under ASan/UBSan
with a deterministic FreeRTOS/TWDT test harness.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

FAKE_H = r'''
#pragma once
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#define RTC_NOINIT_ATTR
#define TWDT_TIMEOUT_MS 15000u

using BaseType_t   = int;
using UBaseType_t  = unsigned int;
using TickType_t   = uint32_t;
using StackType_t  = uint8_t;
using TaskHandle_t = void*;
using TaskFunction_t = void (*)(void*);
using SemaphoreHandle_t = void*;
using QueueHandle_t     = void*;
using esp_err_t = int;

constexpr BaseType_t pdTRUE  = 1;
constexpr BaseType_t pdFALSE = 0;
constexpr BaseType_t pdPASS  = 1;
constexpr TickType_t portMAX_DELAY = 0xFFFFFFFFu;
constexpr int ESP_OK = 0;
constexpr int ESP_ERR_INVALID_STATE = 0x103;
constexpr int ESP_ERR_NOT_FOUND = 0x105;

inline TickType_t pdMS_TO_TICKS(uint32_t ms) { return ms; }

struct portMUX_TYPE {
    std::mutex m;
};
#define portMUX_INITIALIZER_UNLOCKED {}
inline void portENTER_CRITICAL(portMUX_TYPE* mux) { mux->m.lock(); }
inline void portEXIT_CRITICAL(portMUX_TYPE* mux) { mux->m.unlock(); }

struct StaticTask_t { int dummy = 0; };
struct StaticSemaphore_t {
    std::mutex m;
    std::condition_variable cv;
    bool isMutex = false;
    int count = 0;
};
struct StaticQueue_t {
    std::mutex m;
    std::condition_variable cv;
    size_t capacity = 0;
    size_t itemSize = 0;
    std::queue<std::vector<uint8_t>> q;
};

// Simulated clock & thread-local FreeRTOS identity.
inline std::atomic<uint32_t> g_clockMs{1000u};
inline std::atomic<bool>     g_stopActor{false};

struct ThreadIdentity {
    TaskHandle_t handle = nullptr;
    std::string  name;
    std::mutex   notifyMux;
    std::condition_variable notifyCv;
    uint32_t     notifyCount = 0;
};

inline thread_local ThreadIdentity* tls_id = nullptr;
inline std::mutex g_identitiesMux;
inline std::map<TaskHandle_t, ThreadIdentity*> g_identities;

inline uint32_t millis() { return g_clockMs.load(std::memory_order_acquire); }
inline uint32_t micros() { return millis() * 1000u; }
inline TickType_t xTaskGetTickCount() { return millis(); }
inline TaskHandle_t xTaskGetCurrentTaskHandle() {
    assert(tls_id != nullptr);
    return tls_id->handle;
}
inline const char* pcTaskGetName(TaskHandle_t h) {
    if (!h) {
        assert(tls_id != nullptr);
        return tls_id->name.c_str();
    }
    std::lock_guard<std::mutex> lk(g_identitiesMux);
    auto it = g_identities.find(h);
    return it != g_identities.end() ? it->second->name.c_str() : "?";
}

// Simulated hardware TWDT monitor.
struct esp_task_wdt_config_t {
    uint32_t timeout_ms;
    uint32_t idle_core_mask;
    bool     trigger_panic;
};

struct TwdtSlot {
    std::string name;
    uint32_t    lastResetMs = 0u;
    uint32_t    resetCount  = 0u;
};

inline std::mutex g_twdtMux;
inline uint32_t   g_twdtTimeoutMs = 0u;
inline int        g_twdtAdds = 0;
inline int        g_twdtDeletes = 0;
inline std::map<TaskHandle_t, TwdtSlot> g_twdtSubscribed;

inline esp_err_t esp_task_wdt_reconfigure(const esp_task_wdt_config_t* cfg) {
    std::lock_guard<std::mutex> lk(g_twdtMux);
    g_twdtTimeoutMs = cfg ? cfg->timeout_ms : 0u;
    return ESP_ERR_INVALID_STATE;
}
inline esp_err_t esp_task_wdt_init(const esp_task_wdt_config_t* cfg) {
    std::lock_guard<std::mutex> lk(g_twdtMux);
    g_twdtTimeoutMs = cfg ? cfg->timeout_ms : 0u;
    return ESP_OK;
}
inline esp_err_t esp_task_wdt_add(TaskHandle_t h) {
    TaskHandle_t cur = h ? h : xTaskGetCurrentTaskHandle();
    std::lock_guard<std::mutex> lk(g_twdtMux);
    ++g_twdtAdds;
    g_twdtSubscribed[cur] = TwdtSlot{pcTaskGetName(cur), millis(), 0u};
    return ESP_OK;
}
inline esp_err_t esp_task_wdt_delete(TaskHandle_t h) {
    TaskHandle_t cur = h ? h : xTaskGetCurrentTaskHandle();
    std::lock_guard<std::mutex> lk(g_twdtMux);
    auto it = g_twdtSubscribed.find(cur);
    if (it == g_twdtSubscribed.end()) return ESP_ERR_NOT_FOUND;
    ++g_twdtDeletes;
    g_twdtSubscribed.erase(it);
    return ESP_OK;
}
inline esp_err_t esp_task_wdt_reset() {
    TaskHandle_t cur = xTaskGetCurrentTaskHandle();
    std::lock_guard<std::mutex> lk(g_twdtMux);
    auto it = g_twdtSubscribed.find(cur);
    assert(it != g_twdtSubscribed.end() && "feed() called while task is NOT subscribed to TWDT");
    it->second.lastResetMs = millis();
    ++it->second.resetCount;
    return ESP_OK;
}

// Check whether any currently subscribed task has stalled past TWDT timeout.
inline std::string findTimedOutTwdtTask(uint32_t nowMs) {
    std::lock_guard<std::mutex> lk(g_twdtMux);
    for (const auto& kv : g_twdtSubscribed) {
        if ((uint32_t)(nowMs - kv.second.lastResetMs) > g_twdtTimeoutMs) {
            return kv.second.name;
        }
    }
    return "";
}

// Semaphores & notifications.
inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t* buf) {
    buf->isMutex = true;
    buf->count = 1;
    return buf;
}
inline SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* buf) {
    buf->isMutex = false;
    buf->count = 0;
    return buf;
}
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t timeoutMs) {
    auto* s = static_cast<StaticSemaphore_t*>(h);
    std::unique_lock<std::mutex> lk(s->m);
    if (timeoutMs == 0u) {
        if (s->count > 0) { --s->count; return pdTRUE; }
        return pdFALSE;
    }
    if (timeoutMs == portMAX_DELAY) {
        s->cv.wait(lk, [&] { return s->count > 0; });
        --s->count;
        return pdTRUE;
    }
    if (s->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return s->count > 0; })) {
        --s->count;
        return pdTRUE;
    }
    return pdFALSE;
}
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t h) {
    auto* s = static_cast<StaticSemaphore_t*>(h);
    {
        std::lock_guard<std::mutex> lk(s->m);
        if (s->count < 1) ++s->count;
    }
    s->cv.notify_one();
    return pdTRUE;
}

inline QueueHandle_t xQueueCreateStatic(UBaseType_t len, UBaseType_t itemSize,
                                        uint8_t*, StaticQueue_t* buf) {
    buf->capacity = len;
    buf->itemSize = itemSize;
    return buf;
}
inline BaseType_t xQueueSend(QueueHandle_t h, const void* item, TickType_t) {
    auto* q = static_cast<StaticQueue_t*>(h);
    std::lock_guard<std::mutex> lk(q->m);
    if (q->q.size() >= q->capacity) return pdFALSE;
    const auto* b = static_cast<const uint8_t*>(item);
    q->q.emplace(b, b + q->itemSize);
    q->cv.notify_one();
    return pdTRUE;
}
inline BaseType_t xQueueOverwrite(QueueHandle_t h, const void* item) {
    auto* q = static_cast<StaticQueue_t*>(h);
    std::lock_guard<std::mutex> lk(q->m);
    while (!q->q.empty()) q->q.pop();
    const auto* b = static_cast<const uint8_t*>(item);
    q->q.emplace(b, b + q->itemSize);
    q->cv.notify_one();
    return pdTRUE;
}
inline BaseType_t xQueueReceive(QueueHandle_t h, void* out, TickType_t timeoutMs) {
    auto* q = static_cast<StaticQueue_t*>(h);
    std::unique_lock<std::mutex> lk(q->m);
    if (q->q.empty() && timeoutMs > 0u) {
        q->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return !q->q.empty(); });
    }
    if (q->q.empty()) return pdFALSE;
    std::memcpy(out, q->q.front().data(), q->itemSize);
    q->q.pop();
    return pdTRUE;
}
inline void xQueueReset(QueueHandle_t h) {
    auto* q = static_cast<StaticQueue_t*>(h);
    std::lock_guard<std::mutex> lk(q->m);
    while (!q->q.empty()) q->q.pop();
}
inline UBaseType_t uxQueueMessagesWaiting(QueueHandle_t h) {
    auto* q = static_cast<StaticQueue_t*>(h);
    std::lock_guard<std::mutex> lk(q->m);
    return static_cast<UBaseType_t>(q->q.size());
}

inline BaseType_t xTaskNotifyGive(TaskHandle_t h) {
    ThreadIdentity* id = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_identitiesMux);
        auto it = g_identities.find(h);
        if (it != g_identities.end()) id = it->second;
    }
    if (!id) return pdFALSE;
    {
        std::lock_guard<std::mutex> lk(id->notifyMux);
        ++id->notifyCount;
    }
    id->notifyCv.notify_one();
    return pdTRUE;
}

struct ActorStopException {};

inline uint32_t ulTaskNotifyTake(BaseType_t clearOnExit, TickType_t timeoutMs) {
    assert(tls_id != nullptr);
    if (g_stopActor.load(std::memory_order_acquire)) throw ActorStopException{};
    std::unique_lock<std::mutex> lk(tls_id->notifyMux);
    auto pred = [&] {
        return tls_id->notifyCount > 0u || g_stopActor.load(std::memory_order_acquire);
    };
    if (timeoutMs == portMAX_DELAY) {
        tls_id->notifyCv.wait(lk, pred);
    } else {
        // Keep test iterations snappy (cap wall sleep to 2 ms).
        const uint32_t waitMs = timeoutMs > 2u ? 2u : timeoutMs;
        tls_id->notifyCv.wait_for(lk, std::chrono::milliseconds(waitMs), pred);
    }
    if (g_stopActor.load(std::memory_order_acquire)) throw ActorStopException{};
    const uint32_t n = tls_id->notifyCount;
    if (clearOnExit) tls_id->notifyCount = 0u;
    else if (tls_id->notifyCount > 0u) --tls_id->notifyCount;
    return n;
}

inline void vTaskDelayUntil(TickType_t* prev, TickType_t inc) {
    if (g_stopActor.load(std::memory_order_acquire)) throw ActorStopException{};
    if (prev) *prev += inc;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

inline std::thread g_actorThread;
inline ThreadIdentity g_actorIdentity;

inline TaskHandle_t xTaskCreateStaticPinnedToCore(
    void (*fn)(void*), const char* name, uint32_t, void* arg, UBaseType_t,
    StackType_t*, StaticTask_t* tcb, BaseType_t) {
    TaskHandle_t h = static_cast<TaskHandle_t>(tcb);
    g_actorIdentity.handle = h;
    g_actorIdentity.name   = name ? name : "?";
    {
        std::lock_guard<std::mutex> lk(g_identitiesMux);
        g_identities[h] = &g_actorIdentity;
    }
    g_actorThread = std::thread([fn, arg]() {
        tls_id = &g_actorIdentity;
        try {
            fn(arg);
        } catch (const ActorStopException&) {
        }
    });
    return h;
}

inline size_t strlcpy(char* dst, const char* src, size_t n) {
    size_t len = std::strlen(src);
    if (n) {
        std::strncpy(dst, src, n - 1);
        dst[n - 1] = '\0';
    }
    return len;
}

struct Logger {
    template <class... T>
    void printf(const char*, T...) {}
    void println(const char*) {}
};
inline Logger Serial;

// Controllable I2C stall hook for adversarial >15s hang testing.
inline std::atomic<bool> g_stallButtons{false};
inline std::atomic<bool> g_buttonsStalledNow{false};
inline std::mutex g_stallMux;
inline std::condition_variable g_stallCv;
inline std::atomic<uint32_t> g_imuReads{0u};

// Stub HAL / services headers used by src/services/sys_hw.cpp.
namespace hal {
namespace audio {
inline std::atomic<bool> bgHeadset{false};
inline void setBackgroundHeadsetPolling(bool en) { bgHeadset.store(en); }
inline void pollHeadsetFromBus() {}
}
namespace bus {
struct Wire1PauseHandler { void (*pause)(); void (*resume)(); };
inline const Wire1PauseHandler* g_handler = nullptr;
inline std::atomic<bool> g_paused{false};
inline void setWire1PauseHandler(const Wire1PauseHandler* h) { g_handler = h; }
inline void pauseWire1ForCamera() { g_paused.store(true); if (g_handler && g_handler->pause) g_handler->pause(); }
inline void resumeWire1AfterCamera() { if (g_handler && g_handler->resume) g_handler->resume(); g_paused.store(false); }
inline bool isWire1PausedForCamera() { return g_paused.load(); }
}
namespace imu {
inline bool isReady() { return true; }
inline bool isGyroFifoActive() { return false; }
inline bool isGyroscopeEnabled() { return false; }
inline bool readAxes(int32_t a[3], int32_t g[3]) {
    g_imuReads.fetch_add(1u);
    a[0]=a[1]=a[2]=0; g[0]=g[1]=g[2]=0; return true;
}
inline bool readAcceleration(int32_t a[3]) {
    g_imuReads.fetch_add(1u);
    a[0]=0; a[1]=0; a[2]=1000; return true;
}
inline bool pollTap(uint32_t) { return false; }
}
namespace input {
struct HardwareButtonSample {
    bool valid = false;
    bool buttonA = false;
    bool buttonB = false;
    bool buttonC = false;
    uint32_t chordSeq = 0u;
    uint32_t timestampMs = 0u;
};
struct HardwareButtonSource {
    bool (*readSnapshot)(HardwareButtonSample&);
    bool (*popEdge)(HardwareButtonSample&);
    void (*flushEdges)();
};
inline const HardwareButtonSource* g_btnSource = nullptr;
inline void setHardwareButtonSource(const HardwareButtonSource* s) { g_btnSource = s; }
}
namespace io {
inline bool readButtonsAndPowerSnapshot(bool* a, bool* b, bool* c, bool* pwr) {
    if (g_stallButtons.load(std::memory_order_acquire)) {
        g_buttonsStalledNow.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lk(g_stallMux);
        g_stallCv.wait(lk, [] {
            return !g_stallButtons.load(std::memory_order_acquire) ||
                   g_stopActor.load(std::memory_order_acquire);
        });
        g_buttonsStalledNow.store(false, std::memory_order_release);
    }
    *a = false; *b = false; *c = false; *pwr = false;
    return true;
}
}
namespace power {
struct Status { uint8_t battery_percent = 90; };
struct FuelGaugeTelemetry { int16_t current_ma = 0; };
inline std::atomic<bool> bgPolling{false};
inline void setBackgroundPolling(bool en) { bgPolling.store(en); }
inline void pollFromBus(uint32_t) {}
inline Status read() { return Status{}; }
inline bool readFuelGauge(FuelGaugeTelemetry& out) { out = FuelGaugeTelemetry{}; return true; }
}
namespace tasks {
enum class Id { SysHw };
inline TaskHandle_t registeredSysHw = nullptr;
inline void registerBootHandle(Id, TaskHandle_t h) { registeredSysHw = h; }
}
}  // namespace hal

namespace services {
namespace haptic_playback {
inline void (*g_wakeCb)() = nullptr;
inline void setWakeCallback(void (*cb)()) { g_wakeCb = cb; }
inline bool serviceStep() { return false; }
}
}
'''

MAIN_CPP = r'''
#include "fake.h"
#include "watchdog_owner.cpp"
#include "sys_hw_owner.cpp"

static bool waitUntil(std::function<bool()> pred, uint32_t limitMs = 2000u) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(limitMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

static bool isTwdtSubscribed(TaskHandle_t h) {
    std::lock_guard<std::mutex> lk(g_twdtMux);
    return g_twdtSubscribed.find(h) != g_twdtSubscribed.end();
}

static uint32_t twdtResetCount(TaskHandle_t h) {
    std::lock_guard<std::mutex> lk(g_twdtMux);
    auto it = g_twdtSubscribed.find(h);
    return it != g_twdtSubscribed.end() ? it->second.resetCount : 0u;
}

static uint32_t twdtLastResetMs(TaskHandle_t h) {
    std::lock_guard<std::mutex> lk(g_twdtMux);
    auto it = g_twdtSubscribed.find(h);
    return it != g_twdtSubscribed.end() ? it->second.lastResetMs : 0u;
}

int main() {
    ThreadIdentity uiId{reinterpret_cast<TaskHandle_t>(0x1001), "ui_task"};
    ThreadIdentity netId{reinterpret_cast<TaskHandle_t>(0x1002), "net_task"};
    ThreadIdentity storageId{reinterpret_cast<TaskHandle_t>(0x1003), "storage_task"};
    {
        std::lock_guard<std::mutex> lk(g_identitiesMux);
        g_identities[uiId.handle]      = &uiId;
        g_identities[netId.handle]     = &netId;
        g_identities[storageId.handle] = &storageId;
    }

    // 1. Boot init + subscribe peer tasks (ui_task, net_task, storage_task).
    tls_id = &uiId;
    core::watchdog::init();
    assert(g_twdtTimeoutMs == 15000u);
    assert(std::strcmp(core::watchdog::hungTaskGuess(), "") == 0);

    tls_id = &uiId;      core::watchdog::subscribe();
    tls_id = &netId;     core::watchdog::subscribe();
    tls_id = &storageId; core::watchdog::subscribe();

    // 2. POSITIVE: Start sys_hw_task and prove TWDT registration + continuous feeding.
    tls_id = &uiId;
    assert(services::sys_hw::start());
    assert(services::sys_hw::running());
    TaskHandle_t sysHwH = hal::tasks::registeredSysHw;
    assert(sysHwH != nullptr);

    assert(waitUntil([&] { return isTwdtSubscribed(sysHwH) && twdtResetCount(sysHwH) >= 3u; }));
    assert(findTimedOutTwdtTask(g_clockMs.load()).empty());

    // 3. POSITIVE: Camera Wire1 SCCB pause keeps sys_hw_task subscribed & feeding.
    const uint32_t resetsBeforeCam = twdtResetCount(sysHwH);
    services::sys_hw::pauseWire1ForCamera();
    assert(services::sys_hw::isWire1PausedForCamera());
    assert(waitUntil([&] { return twdtResetCount(sysHwH) >= resetsBeforeCam + 3u; }));
    assert(isTwdtSubscribed(sysHwH));
    services::sys_hw::resumeWire1AfterCamera();
    assert(!services::sys_hw::isWire1PausedForCamera());

    // 4. POSITIVE: 3x light-sleep cycles (>15 s each) -> 0 false WDT trips & clean slot reuse.
    for (int cycle = 0; cycle < 3; ++cycle) {
        services::sys_hw::pauseForSleep();
        // Guarantee: sys_hw_task unsubscribed BEFORE pauseForSleep() returned.
        assert(!isTwdtSubscribed(sysHwH));
        // Spurious wake notification during sleep must not re-subscribe or double-unsubscribe.
        const int deletesBefore = g_twdtDeletes;
        services::sys_hw::requestBatterySample();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(!isTwdtSubscribed(sysHwH));
        assert(g_twdtDeletes == deletesBefore);

        // Simulate 20 s of sleep (> 15 s TWDT) while other active tasks keep feeding.
        for (int step = 0; step < 4; ++step) {
            g_clockMs.fetch_add(5000u, std::memory_order_acq_rel);
            tls_id = &uiId;      core::watchdog::feed();
            tls_id = &netId;     core::watchdog::feed();
            tls_id = &storageId; core::watchdog::feed();
            assert(findTimedOutTwdtTask(g_clockMs.load()).empty());
        }

        // Wake and confirm sys_hw_task re-subscribes cleanly and resumes feeding.
        tls_id = &uiId;
        services::sys_hw::resumeAfterSleep();
        assert(waitUntil([&] {
            return isTwdtSubscribed(sysHwH) &&
                   twdtLastResetMs(sysHwH) >= g_clockMs.load(std::memory_order_acquire);
        }));
        assert(findTimedOutTwdtTask(g_clockMs.load()).empty());
    }
    // Verify slot reuse in RTC_NOINIT table: still only 4 entries (<= kMaxTasks=6),
    // and exact 1:1 subscribe/unsubscribe symmetry across 3 sleep cycles.
    assert(core::watchdog::s_wd.count == 4);
    assert(g_twdtAdds == 7 && g_twdtDeletes == 3);

    // 5. NEGATIVE / ADVERSARIAL: Stall sys_hw_task past 15 s TWDT -> TWDT trips &
    //    RTC_NOINIT attribution names "sys_hw_task".
    g_clockMs.fetch_add(100u, std::memory_order_acq_rel);
    g_stallButtons.store(true, std::memory_order_release);
    // Advance clock past kButtonPollMs so sys_hw_task enters pollButtonsStep and stalls.
    assert(waitUntil([&] {
        g_clockMs.fetch_add(10u, std::memory_order_acq_rel);
        return g_buttonsStalledNow.load(std::memory_order_acquire);
    }));

    // Keep peer tasks healthy and feeding for 16 s while sys_hw_task stays hung.
    for (int s = 0; s < 16; ++s) {
        g_clockMs.fetch_add(1000u, std::memory_order_acq_rel);
        tls_id = &uiId;      core::watchdog::feed();
        tls_id = &netId;     core::watchdog::feed();
        tls_id = &storageId; core::watchdog::feed();
    }

    const std::string culprit = findTimedOutTwdtTask(g_clockMs.load());
    assert(culprit == "sys_hw_task");
    const char* guess = core::watchdog::hungTaskGuess();
    assert(std::strcmp(guess, "sys_hw_task") == 0);

    // Clean shutdown of actor thread so ASan/LSan verifies zero leaks.
    g_stopActor.store(true, std::memory_order_release);
    g_stallButtons.store(false, std::memory_order_release);
    g_stallCv.notify_all();
    xTaskNotifyGive(sysHwH);
    g_actorThread.join();

    std::puts("PASS sys_hw_task WDT: subscribe/feed, camera SCCB pause, 3x >15s sleep unsubscribe/re-subscribe, and >15s stall RTC_NOINIT attribution ('sys_hw_task')");
    return 0;
}
'''

def main():
    watchdog_src = (ROOT / 'src/core/watchdog.cpp').read_text(encoding='utf-8')
    sys_hw_src = (ROOT / 'src/services/sys_hw.cpp').read_text(encoding='utf-8')
    # Expose s_wd inside core::watchdog for slot-count assertion without modifying production code.
    watchdog_src = watchdog_src.replace('RTC_NOINIT_ATTR State s_wd;',
                                        '} // namespace\nRTC_NOINIT_ATTR State s_wd;\nnamespace {')

    stub_headers = (
        'Arduino.h',
        'esp_task_wdt.h',
        'freertos/FreeRTOS.h',
        'freertos/portmacro.h',
        'freertos/queue.h',
        'freertos/semphr.h',
        'freertos/task.h',
        'core/menu_config.h',
        'hal/hal_audio.h',
        'hal/hal_bus.h',
        'hal/hal_imu.h',
        'hal/hal_input.h',
        'hal/hal_io.h',
        'hal/hal_power.h',
        'hal/hal_tasks.h',
        'services/haptic_playback.h',
    )

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        (tmp / 'fake.h').write_text(FAKE_H, encoding='utf-8')
        for rel in stub_headers:
            p = tmp / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text('#pragma once\n#include "fake.h"\n', encoding='utf-8')
        (tmp / 'watchdog_owner.cpp').write_text(watchdog_src, encoding='utf-8')
        (tmp / 'sys_hw_owner.cpp').write_text(sys_hw_src, encoding='utf-8')
        (tmp / 'main.cpp').write_text('#include <functional>\n' + MAIN_CPP, encoding='utf-8')

        exe = tmp / 'test_sys_hw_wdt'
        subprocess.run(
            [
                'c++', '-std=c++17', '-pthread',
                '-DARDUINO=100',
                '-fsanitize=address,undefined',
                '-I' + str(tmp),
                '-I' + str(ROOT / 'include'),
                str(tmp / 'main.cpp'),
                '-o', str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
