"""Verify upload worker lifetime using actual production method bodies.

Controlled fake scheduler; no SD/network/device operations. Default checks the
repair; --source-ref b03a5052 characterizes the original failures. Neither mode
is evidence of device crash frequency or FreeRTOS stack reclamation.
"""
from pathlib import Path
import argparse
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source-ref', help='Characterize the old methods at a pinned git revision')
parser.add_argument('--thread-sanitizer', action='store_true')
args = parser.parse_args()
source = subprocess.check_output(['git','show',args.source_ref+':src/upload_queue.cpp'],cwd=ROOT,text=True) if args.source_ref else (ROOT / 'src/upload_queue.cpp').read_text()

def method(marker):
    start = source.index(marker)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
struct Task {bool alive=true;};
using TaskHandle_t=Task*;using TickType_t=uint32_t;
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
constexpr int WL_CONNECTED=1;
struct {int status(){return WL_CONNECTED;}} WiFi;
struct {void println(const char*){}template<class... A>void printf(const char*,A...){}} Serial;
unsigned now=0,staleNotifications=0,releases=0;
Task task;TaskHandle_t current=nullptr;
std::function<void()> duringSpawn,beforeNotify;
void invoke(std::function<void()>& hook){if(hook){auto f=hook;hook=nullptr;f();}}
uint32_t millis(){return now;}
void vTaskDelay(uint32_t n){now+=n;}
unsigned ulTaskNotifyTake(int,uint32_t){return 0;}
unsigned uxTaskGetStackHighWaterMark(TaskHandle_t){return 1024;}
void vTaskDelete(TaskHandle_t h){assert(!h&&current);current->alive=false;current=nullptr;}
void xTaskNotifyGive(TaskHandle_t h){invoke(beforeNotify);if(!h||!h->alive)++staleNotifications;}
unsigned heap_caps_get_free_size(int){return 65536;}
unsigned heap_caps_get_largest_free_block(int){return 32768;}
namespace core {namespace watchdog {void subscribe(){}void feed(){}void unsubscribe(){}}}
namespace upload_queue_policy {bool deadlinePending(uint32_t now,uint32_t deadline){return deadline&&int32_t(now-deadline)<0;}}
namespace hal {namespace tasks {
enum class Id {UploadQ};
void recordCurrentStack(Id){} // Diagnostic-only HAL observation; no scheduling effect.
void deleteCurrent(Id){vTaskDelete(nullptr);}
TaskHandle_t spawn(Id,void(*)(void*),void*){task={};invoke(duringSpawn);return &task;}
}}
class UploadQueue {public:
 bool m_initialized=true,m_uploadPaused=false,m_workerStop=false,m_networkHeld=false;
 TaskHandle_t m_worker=nullptr;uint32_t m_nextWorkerStartAt=0;
 bool (*m_networkAcquire)(uint32_t)=nullptr;void (*m_networkRelease)()=nullptr;
 bool hasRunnableItem(){return true;}int pendingCount(){return 0;}
 bool processOnePending(){assert(false);return false;}
 static void workerTaskTrampoline(void*);
 void workerLoop();bool startWorker();bool stopWorkerForVoice(uint32_t);
};
'''
if args.source_ref:
    code += '\n'.join(method(marker) for marker in (
        'void UploadQueue::workerTaskTrampoline(',
        'void UploadQueue::workerLoop(',
        'bool UploadQueue::startWorker(',
        'bool UploadQueue::stopWorkerForVoice(',
    ))
    code += r'''
void reset(){task={};now=staleNotifications=releases=0;current=nullptr;duringSpawn=beforeNotify=nullptr;}
void run(UploadQueue& q){current=&task;q.workerLoop();}
void lease(UploadQueue& q){q.m_networkAcquire=[](uint32_t){return true;};q.m_networkRelease=[](){++releases;};}
int main(){
 reset();UploadQueue first;lease(first);
 duringSpawn=[&]{run(first);};
 bool started=first.startWorker();
 assert(started&&first.m_worker&&!task.alive&&staleNotifications==1&&releases==1);
 puts("REPRODUCED: worker exits before spawn returns; creator publishes and notifies deleted handle");

 reset();UploadQueue second;lease(second);bool stopped=false;
 duringSpawn=[&]{stopped=second.stopWorkerForVoice(0);};
 assert(second.startWorker());
 assert(stopped&&second.m_worker&&task.alive&&second.m_networkHeld&&releases==0);
 puts("REPRODUCED: stop reports success during creation while worker/network lease remain active");
 run(second);assert(releases==1);

 reset();UploadQueue third;lease(third);assert(third.startWorker());
 beforeNotify=[&]{run(third);};
 assert(third.stopWorkerForVoice(10));
 assert(staleNotifications==1&&!task.alive&&releases==1);
 puts("REPRODUCED: stop copies handle, worker exits, then notification uses deleted handle");
}
'''
else:
    code = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>
using TaskHandle_t = void*;
using TickType_t = uint32_t;
#define pdMS_TO_TICKS(x) (x)
struct { void println(const char*) {} template<class... A> void printf(const char*, A...) {} } Serial;
std::atomic<uint32_t> now{1000};
std::atomic<unsigned> wakes{0}, releases{0}, processCalls{0}, bgScopes{0};
thread_local bool isActor = false;
uint32_t millis() { return now.load(); }
void vTaskDelay(uint32_t n) { now.fetch_add(n); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
TaskHandle_t xTaskGetCurrentTaskHandle() { static int tok = 0; return &tok; }
namespace core { namespace watchdog { inline void feed() {} } }
namespace hal { namespace wifi { inline bool connected() { return true; } } }
namespace upload_queue_policy {
constexpr uint8_t kLowMemoryDeferralSteps = 5;
inline uint32_t lowMemoryAdmissionDelayMs(uint8_t step) {
    static constexpr uint32_t kDelays[] = {2000u, 4000u, 8000u, 16000u, 32000u, 60000u};
    return kDelays[step < 6 ? step : 5];
}
}
namespace services {
namespace net_actor {
inline void wake() { wakes.fetch_add(1); }
inline bool isActorTask() { return isActor; }
}
namespace agent_coordination {
struct BackgroundIoScope {
    BackgroundIoScope() { bgScopes.fetch_add(1); }
    ~BackgroundIoScope() { bgScopes.fetch_sub(1); }
};
}
}
using portMUX_TYPE = std::mutex;
#define portENTER_CRITICAL(p) (p)->lock()
#define portEXIT_CRITICAL(p) (p)->unlock()

class UploadQueue {
public:
    enum class NetworkAdmission { Acquired, Busy, LowMemory };
    enum class WorkerPhase { Idle, Starting, Running, Retiring };
    mutable portMUX_TYPE m_workerMux;
    WorkerPhase m_workerPhase = WorkerPhase::Idle;
    bool m_initialized = true;
    std::atomic<bool> m_uploadPaused{false};
    std::atomic<bool> m_workerStop{false};
    bool m_networkHeld = false;
    TaskHandle_t m_worker = nullptr;
    uint32_t m_nextWorkerStartAt = 0;
    uint8_t m_lowMemoryDeferrals = 0;
    bool workReady = true;
    std::function<NetworkAdmission(uint32_t)> m_networkAcquire;
    std::function<void()> m_networkRelease;
    std::function<bool()> onProcess;
    bool hasWorkReady() { return workReady && !m_uploadPaused && !workerRunning(); }
    bool processOnePending() {
        processCalls.fetch_add(1);
        return onProcess ? onProcess() : true;
    }
    bool stepUpload();
    bool workerRunning() const;
    void notifyWorker();
    void retireWorker();
    void requestStopForVoice();
    bool stopWorkerForVoice(uint32_t timeoutMs);
    bool resumeWorker();
};
''' + '\n'.join(method(marker) for marker in (
        'bool UploadQueue::stepUpload(',
        'bool UploadQueue::workerRunning(',
        'void UploadQueue::notifyWorker(',
        'void UploadQueue::retireWorker(',
        'void UploadQueue::requestStopForVoice(',
        'bool UploadQueue::stopWorkerForVoice(',
        'bool UploadQueue::resumeWorker(',
    )) + r'''
void resetGlobals() { now = 1000; wakes = 0; releases = 0; processCalls = 0; bgScopes = 0; }
void attachLease(UploadQueue& q) {
    q.m_networkAcquire = [](uint32_t) { return UploadQueue::NetworkAdmission::Acquired; };
    q.m_networkRelease = []() { releases.fetch_add(1); };
}

int main() {
    // 1. Concurrent stopWorkerForVoice waits for active stepUpload to retire and release lease.
    {
        resetGlobals();
        UploadQueue q; attachLease(q);
        std::atomic<bool> inProcess{false}, allowFinish{false};
        q.onProcess = [&]() {
            inProcess = true;
            while (!allowFinish.load() && !q.m_workerStop.load()) {
                std::this_thread::yield();
            }
            return true;
        };
        std::thread actor([&]() { isActor = true; assert(q.stepUpload()); isActor = false; });
        while (!inProcess.load()) std::this_thread::yield();
        assert(q.workerRunning());
        assert(q.stopWorkerForVoice(1000));
        actor.join();
        assert(!q.workerRunning() && releases == 1 && processCalls == 1 && bgScopes == 0 && wakes > 0);
        puts("PASS concurrent stop waits for single-actor stepUpload retirement and lease release");
    }

    // 2. Stop during Starting with zero timeout times out honestly and preserves resume policy.
    {
        resetGlobals();
        UploadQueue q; attachLease(q);
        bool stopped = true;
        q.m_networkAcquire = [&](uint32_t) {
            assert(q.workerRunning());
            stopped = q.stopWorkerForVoice(0);
            return UploadQueue::NetworkAdmission::Acquired;
        };
        assert(q.stepUpload());
        assert(!stopped && !q.workerRunning() && !q.m_uploadPaused && releases == 1 && processCalls == 1);
        puts("PASS stop during Starting times out honestly and preserves resume policy");
    }

    // 3. Pause requested while acquiring network aborts before processOnePending and releases once.
    {
        resetGlobals();
        UploadQueue q; attachLease(q);
        q.m_networkAcquire = [&](uint32_t) {
            q.requestStopForVoice();
            return UploadQueue::NetworkAdmission::Acquired;
        };
        assert(!q.stepUpload());
        assert(!q.workerRunning() && q.m_uploadPaused && releases == 1 && processCalls == 0 && bgScopes == 0);
        puts("PASS pause during admission skips upload and releases lease once");
    }

    // 4. Busy and LowMemory admission rejections defer cleanly without releasing unheld lease.
    {
        resetGlobals();
        UploadQueue q; attachLease(q);
        q.m_networkAcquire = [](uint32_t) { return UploadQueue::NetworkAdmission::Busy; };
        assert(!q.stepUpload());
        assert(!q.workerRunning() && releases == 0 && q.m_nextWorkerStartAt == 3000u && q.m_lowMemoryDeferrals == 0);

        q.m_networkAcquire = [](uint32_t) { return UploadQueue::NetworkAdmission::LowMemory; };
        assert(!q.stepUpload());
        assert(!q.workerRunning() && releases == 0 && q.m_nextWorkerStartAt == 3000u && q.m_lowMemoryDeferrals == 1);
        assert(!q.stepUpload());
        assert(q.m_nextWorkerStartAt == 5000u && q.m_lowMemoryDeferrals == 2);
        puts("PASS Busy/LowMemory admission deferral backoff and zero spurious release");
    }

    // 5. Idle stop pauses future steps; resumeWorker clears pause and wakes actor.
    {
        resetGlobals();
        UploadQueue q; attachLease(q);
        assert(q.stopWorkerForVoice(0) && q.m_uploadPaused);
        assert(!q.stepUpload() && processCalls == 0);
        assert(q.resumeWorker() && !q.m_uploadPaused && !q.m_workerStop);
        assert(q.stepUpload() && processCalls == 1 && releases == 1);
        puts("PASS idle pause blocks stepUpload and resumeWorker restores execution");
    }

    // 6. Calling stopWorkerForVoice from the actor task itself never deadlocks.
    {
        resetGlobals();
        UploadQueue q; attachLease(q);
        bool selfStopResult = true;
        q.onProcess = [&]() {
            selfStopResult = q.stopWorkerForVoice(500);
            return true;
        };
        isActor = true;
        assert(q.stepUpload());
        isActor = false;
        assert(!selfStopResult && !q.workerRunning() && releases == 1);
        puts("PASS actor self-stop returns without deadlock and retires cleanly");
    }
}
'''
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    (path / 'probe.cpp').write_text(code)
    subprocess.run(['c++', '-std=c++14', '-pthread', '-fsanitize='+('thread' if args.thread_sanitizer else 'address,undefined'),
                    str(path / 'probe.cpp'), '-o', str(path / 'probe')], check=True)
    subprocess.run([str(path / 'probe')], check=True, timeout=30)
