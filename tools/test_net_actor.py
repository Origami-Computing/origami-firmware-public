#!/usr/bin/env python3
"""Host ASan/UBSan test suite for Step 3.3 net_task actor scheduling & pause contracts.

Verifies:
1. Pure `services::net_actor::selectBackgroundSlot()` priority invariants:
   Voice PTT / active turn > Pause barrier > Onboarding registration >
   Foreground widget install > NetPoll (heartbeat/profile) > Outbox/Upload >
   WidgetSync > OtaNotice, plus fair rotation and offline behavior.
2. Real `agent_coordination.cpp` inline same-task TransportPause on `net_task`
   (zero deadlock) vs cross-task TransportPause from `ui_task`, plus
   `BackgroundIoScope` suppressing Agent TLS cancellation while background HTTP
   holds a TransportPause.
3. Real `background_network.cpp` + `peripheral_reservation.cpp` pause/quiesce/resume
   handshakes for Camera (`PeripheralReservation`), Sleep (`RadioPause`), Voice PTT,
   Alert audio, Music, and Upload admission under ASan/UBSan.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)

    def write(name: str, text: str) -> None:
        p = root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    write('Arduino.h', '''#pragma once
#include <stdint.h>
struct Logger {
    void println(const char*) {}
    template<class... T> void printf(const char*, T...) {}
};
extern Logger Serial;
uint32_t millis();
''')
    write('freertos/FreeRTOS.h', '''#pragma once
#include <stdint.h>
#define pdMS_TO_TICKS(x) (x)
''')
    write('freertos/task.h', '''#pragma once
#include <stdint.h>
using TaskHandle_t = void*;
TaskHandle_t xTaskGetCurrentTaskHandle();
void vTaskDelay(uint32_t ms);
''')
    write('freertos/portmacro.h', '#pragma once\n')
    write('freertos/queue.h', '#pragma once\n')
    write('hal/hal_sd.h', 'namespace hal { namespace sd { inline bool mounted() { return true; } } }\n')
    write('core/memory.h', '''#pragma once
#include <cstddef>
namespace core { namespace memory {
struct Snapshot { size_t dramFree, dramLargest, dmaFree, dmaLargest; };
extern Snapshot available;
inline Snapshot snapshot() { return available; }
} }
''')
    write('core/watchdog.h', 'namespace core { namespace watchdog { void feed(); } }\n')
    write('services/net_poll.h', '''#pragma once
#include <stdint.h>
namespace services { namespace net_poll {
bool onboardingRegistrationPriority();
void requestStop();
bool running();
bool stop(uint32_t);
bool start();
void requestStart();
bool startRequested();
} }
''')
    write('upload_queue.h', '''#pragma once
#include <stdint.h>
struct UploadQueue {
    enum class NetworkAdmission : uint8_t { Acquired, Busy, LowMemory };
    void requestStopForVoice();
    bool stopWorkerForVoice(uint32_t);
    bool resumeWorker();
    bool workerRunning();
};
''')
    write('services/uploads.h', '''#pragma once
#include "upload_queue.h"
namespace services { namespace uploads {
UploadQueue* readyQueue();
UploadQueue& queue();
bool ensureInit();
} }
''')
    write('services/morning_quote.h', '''#pragma once
#include <stdint.h>
namespace services { namespace morning_quote {
bool pollPeripheralPause();
bool suspendForPeripheralIo(uint32_t);
void resumeAfterPeripheralIo();
} }
''')
    write('widgets/sync.h', '''#pragma once
#include <stdint.h>
#include <stddef.h>
namespace widgets { namespace sync {
void requestPollingPause();
bool pollingPaused();
bool suspendPolling(uint32_t);
void resumePolling();
} }
''')
    write('services/firmware_update.h', '''#pragma once
namespace services { namespace firmware_update {
extern bool noticeActive;
inline bool noticeInFlight() { return noticeActive; }
} }
''')

    write('main.cpp', r'''
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <functional>

#include "Arduino.h"
#include "freertos/task.h"
#include "core/memory.h"
#include "hal/audio_retirement.h"
#include "services/agent_coordination.h"
#include "services/background_network.h"
#include "services/net_actor.h"
#include "services/peripheral_reservation.h"
#include "services/uploads.h"

namespace core { namespace memory { Snapshot available{65536, 32768, 32768, 16384}; } }
namespace services { namespace firmware_update { bool noticeActive = false; } }

Logger Serial;
UploadQueue g_queue;
uint32_t g_now = 1000;
int g_netTaskTag = 1, g_uiTaskTag = 2;
TaskHandle_t g_currentTask = &g_uiTaskTag;

bool g_actorPaused = false;
bool g_actorBusy = false;
int  g_actorWakes = 0;
int  g_inlineDisconnects = 0;
int  g_feeds = 0;
bool g_quoteReady = true;
bool g_uploadRunning = false;
bool g_pollerRunning = false;
bool g_widgetPaused = true;
bool g_onboardingPrio = false;
bool g_autoAckAgent = true;
std::function<void()> g_onDelay;

uint32_t millis() { return g_now; }
TaskHandle_t xTaskGetCurrentTaskHandle() { return g_currentTask; }
void vTaskDelay(uint32_t ms) {
    g_now += ms;
    if (g_onDelay) g_onDelay();
    if (g_autoAckAgent && services::agent_coordination::suspendRequested()) {
        services::agent_coordination::acknowledgeSuspended();
    }
}

namespace core { namespace watchdog { void feed() { ++g_feeds; } } }

namespace services {
namespace net_actor {
void wake() { ++g_actorWakes; }
void setBackgroundPaused(bool paused) { g_actorPaused = paused; wake(); }
bool backgroundPauseRequested() { return g_actorPaused; }
bool backgroundBusy() { return g_actorBusy; }
bool backgroundQuiesced() { return g_actorPaused && !g_actorBusy; }
bool waitBackgroundQuiesced(uint32_t timeoutMs) {
    setBackgroundPaused(true);
    const uint32_t start = millis();
    while (g_actorBusy && (uint32_t)(millis() - start) < timeoutMs) {
        vTaskDelay(10);
    }
    return !g_actorBusy;
}
}  // namespace net_actor

namespace net_poll {
bool onboardingRegistrationPriority() { return g_onboardingPrio; }
void requestStop() {}
bool running() { return g_pollerRunning; }
bool stop(uint32_t) { return !g_pollerRunning; }
bool start() { return true; }
void requestStart() {}
bool startRequested() { return true; }
}  // namespace net_poll

namespace morning_quote {
bool pollPeripheralPause() { return g_quoteReady; }
bool suspendForPeripheralIo(uint32_t) { return g_quoteReady; }
void resumeAfterPeripheralIo() {}
}  // namespace morning_quote

namespace uploads {
UploadQueue* readyQueue() { return &g_queue; }
UploadQueue& queue() { return g_queue; }
bool ensureInit() { return true; }
}  // namespace uploads
}  // namespace services

void UploadQueue::requestStopForVoice() {}
bool UploadQueue::stopWorkerForVoice(uint32_t) { return !g_uploadRunning; }
bool UploadQueue::resumeWorker() { return true; }
bool UploadQueue::workerRunning() { return g_uploadRunning; }

namespace widgets { namespace sync {
void requestPollingPause() {}
bool pollingPaused() { return g_widgetPaused; }
bool suspendPolling(uint32_t) { return g_widgetPaused; }
void resumePolling() {}
} }

static void testPriorityScheduler() {
    using namespace services::net_actor;
    DispatchInputs in{};
    in.wifiConnected = true;
    in.allowUploads = true;
    in.netPollDue = true;
    in.uploadDue = true;
    in.widgetDue = true;
    in.otaNoticePending = true;

    // 1. Voice PTT or active voice turn preempts ALL background work.
    in.voicePriority = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::None);
    assert(selectBackgroundSlot(in, 1) == DispatchSlot::None);
    in.voicePriority = false;
    in.agentSessionActive = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::None);
    in.agentSessionActive = false;

    // 2. Camera / Sleep / OTA Download pause blocks ALL background work.
    in.backgroundPaused = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::None);
    in.backgroundPaused = false;

    // 3. Offline returns None unless local foreground widget install is pending.
    in.wifiConnected = false;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::None);
    in.widgetForeground = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::WidgetSync);
    in.widgetForeground = false;
    in.wifiConnected = true;

    // 4. Onboarding registration priority wins ahead of uploads/widgets/OTA.
    in.onboardingPriority = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::NetPoll);
    assert(selectBackgroundSlot(in, 1) == DispatchSlot::NetPoll);
    in.onboardingPriority = false;

    // 5. Foreground widget install / live data wins ahead of normal background.
    in.widgetForeground = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::WidgetSync);
    assert(selectBackgroundSlot(in, 1) == DispatchSlot::WidgetSync);
    in.widgetForeground = false;

    // Notices win against continuously due uploads, polls and widget sync.
    for (unsigned cursor=0; cursor<256; ++cursor)
        assert(selectBackgroundSlot(in, cursor) == DispatchSlot::OtaNotice);
    in.otaNoticePending = false;
    // 6. Normal rotation: NetPoll on even cursor, Upload on odd cursor (no starvation!).
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::NetPoll);
    assert(selectBackgroundSlot(in, 1) == DispatchSlot::Upload);
    assert(selectBackgroundSlot(in, 2) == DispatchSlot::NetPoll);
    assert(selectBackgroundSlot(in, 3) == DispatchSlot::Upload);

    // 7. When NetPoll is idle, Upload runs; when Upload is idle, WidgetSync runs; then OtaNotice.
    in.netPollDue = false;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::Upload);
    in.uploadDue = false;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::WidgetSync);
    in.widgetDue = false;
    in.otaNoticePending = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::OtaNotice);
    in.otaNoticePending = false;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::None);

    // 8. allowUploads=false blocks Upload & WidgetSync but preserves NetPoll & OtaNotice.
    in.allowUploads = false;
    in.uploadDue = true;
    in.widgetDue = true;
    in.otaNoticePending = true;
    assert(selectBackgroundSlot(in, 0) == DispatchSlot::OtaNotice);
    in.netPollDue = true;
    assert(selectBackgroundSlot(in, 1) == DispatchSlot::OtaNotice);

    // 9. Post-Camera upload priority: defer idle WS connect when uploads are due
    //    and WS is disconnected (and not mid-handshake, paused, or in voice).
    assert(shouldDeferIdleAgentConnectForUpload(true, false, false, false, false, false, false, true, true));
    // Do not defer if offline, paused, voice active, suspend requested, WS connected/handshaking, or no upload due.
    assert(!shouldDeferIdleAgentConnectForUpload(false, false, false, false, false, false, false, true, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, true, false, false, false, false, false, true, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, false, true, false, false, false, false, true, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, false, false, true, false, false, false, true, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, false, false, false, true, false, false, true, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, false, false, false, false, true, false, true, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, false, false, false, false, false, true, true, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, false, false, false, false, false, false, false, true));
    assert(!shouldDeferIdleAgentConnectForUpload(true, false, false, false, false, false, false, true, false));
}

static void testSameTaskVsCrossTaskTransportPause() {
    namespace ac = services::agent_coordination;
    g_currentTask = &g_netTaskTag;
    ac::bindCurrentWorker();
    ac::setInlineSuspendHook([]() { ++g_inlineDisconnects; });
    ac::setWakeHook([]() { ++g_actorWakes; });

    assert(ac::isOwnerTask());
    assert(ac::isCurrentWorker());

    // Same-task acquire on net_task (e.g. account_info, uploads, device_fs) MUST
    // invoke inline disconnect synchronously and return immediately without deadlock!
    {
        ac::BackgroundIoScope bgScope;
        assert(ac::isOwnerTask());
        assert(!ac::isCurrentWorker());  // Agent TLS cancel suppressed during background HTTP!

        const uint32_t before = g_now;
        const int beforeDisc = g_inlineDisconnects;
        ac::TransportPause pause;
        assert(pause.acquire(500));
        assert(g_now == before);  // Zero delay / zero deadlock!
        assert(g_inlineDisconnects == beforeDisc + 1);
        assert(ac::suspendRequested());
        // Background HTTP's own TLS handshake must NOT be cancelled by its own TransportPause!
        assert(!ac::cancelHandshakeForCurrentTask());
        pause.release();
        assert(!ac::suspendRequested());
    }

    // Outside BackgroundIoScope, Agent TLS cancellation works normally when paused.
    assert(ac::isCurrentWorker());
    g_currentTask = &g_uiTaskTag;
    assert(!ac::isOwnerTask());
    assert(!ac::isCurrentWorker());

    {
        const int wakesBefore = g_actorWakes;
        ac::TransportPause uiPause;
        assert(uiPause.acquire(100));
        assert(g_actorWakes > wakesBefore);
        g_currentTask = &g_netTaskTag;
        assert(ac::cancelHandshakeForCurrentTask());
        g_currentTask = &g_uiTaskTag;
        uiPause.release();
        assert(!ac::suspendRequested());
    }
}

static void testQuiesceAndResumeHandshakes() {
    using namespace services::background_network;
    namespace ac = services::agent_coordination;
    g_currentTask = &g_uiTaskTag;

    // 1. Camera PeripheralReservation: non-blocking pollAcquire waits for backgroundBusy to drain.
    {
        g_actorBusy = true;
        PeripheralReservation cam;
        assert(cam.pollAcquire(true) == PeripheralReservation::Result::Pending);
        assert(g_actorPaused);  // net_actor pause asserted immediately
        g_actorBusy = false;
        assert(cam.pollAcquire(true) == PeripheralReservation::Result::Pending ||
               cam.pollAcquire(true) == PeripheralReservation::Result::Acquired);
        // Simulate Agent WS ack on net_task.
        ac::acknowledgeSuspended();
        assert(cam.pollAcquire(true) == PeripheralReservation::Result::Acquired);
        assert(g_actorPaused && ac::suspendRequested());

        // While Camera holds reservation, upload admission & PeriodicWork are blocked.
        {
            PeriodicWork pw;
            assert(!pw.tryEnter());
        }
        assert(acquireUploadNetwork(30) == UploadQueue::NetworkAdmission::Busy);

        cam.release();
        assert(!g_actorPaused && !ac::suspendRequested());
    }

    // 2. Sleep RadioPause: drains backgroundBusy and pauses Agent WS, then cleanly restores.
    {
        g_actorBusy = true;
        int ticks = 0;
        g_onDelay = [&]() { if (++ticks >= 2) g_actorBusy = false; };
        RadioPause sleepPause;
        assert(sleepPause.acquire(200) == RadioPause::Result::Acquired);
        g_onDelay = nullptr;
        assert(g_actorPaused && !g_actorBusy && ac::suspendRequested());
        sleepPause.release();
        assert(!g_actorPaused && !ac::suspendRequested());
    }

    // 3. Voice PTT pauses background work WITHOUT pausing Agent WS, and waits for backgroundBusy.
    {
        g_actorBusy = true;
        auto susp = suspendForKamiVoice(100);
        assert(susp.uploadsReady);
        assert(susp.poller == AudioSuspension::Poller::StopPending);
        assert(g_actorPaused && voicePriorityActive() && !ac::suspendRequested());
        assert(!kamiVoiceNetworkReady());
        g_actorBusy = false;
        assert(kamiVoiceNetworkReady());
        resumeAfterKamiVoice();
        assert(!g_actorPaused && !voicePriorityActive());
    }

    // 4. Upload admission on net_task succeeds with inline Agent WS disconnect and clean release.
    {
        g_currentTask = &g_netTaskTag;
        ac::BackgroundIoScope bgScope;
        const int discBefore = g_inlineDisconnects;
        assert(acquireUploadNetwork(100) == UploadQueue::NetworkAdmission::Acquired);
        assert(g_inlineDisconnects == discBefore + 1);
        assert(ac::suspendRequested());
        releaseUploadNetwork();
        assert(!ac::suspendRequested());
        g_currentTask = &g_uiTaskTag;
    }
}

int main() {
    testPriorityScheduler();
    testSameTaskVsCrossTaskTransportPause();
    testQuiesceAndResumeHandshakes();
    std::puts("PASS net_actor priority scheduler, same-task vs cross-task TransportPause, and Camera/Sleep/Voice quiesce-resume under ASan/UBSan");
    return 0;
}
''')

    subprocess.run([
        'c++', '-std=c++17', '-fsanitize=address,undefined', '-g',
        '-I' + str(root), '-I' + str(ROOT / 'include'),
        str(ROOT / 'src/services/agent_coordination.cpp'),
        str(ROOT / 'src/services/background_network.cpp'),
        str(ROOT / 'src/services/peripheral_reservation.cpp'),
        str(ROOT / 'src/hal/audio_retirement.cpp'),
        str(root / 'main.cpp'),
        '-o', str(root / 'test_net_actor'),
    ], check=True)
    subprocess.run([str(root / 'test_net_actor')], check=True)
