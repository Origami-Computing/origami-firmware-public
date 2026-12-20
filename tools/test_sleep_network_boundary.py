"""Execute the real battery-sleep orchestration with fake hardware.

Covers refusal (never powers down), USB sleep, the event-driven shallow loop
(interrupt/timer wakes, no fixed polling), the one-hour deep-sleep handoff,
alarm targets, the screen-off upload drain and the interrupt-storm fallback.
"""
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[1]
s=(ROOT/'src/services.cpp').read_text()
def extract(signature):
    a=s.index(signature);b=s.index('{',a)+1;depth=1
    while depth:
        depth+=(s[b]=='{')-(s[b]=='}');b+=1
    return s[a:b]
helpers='\n'.join(extract(sig) for sig in (
    'static bool testWakeDue() {','static bool sleepWakeRequested() {',
    'static bool readSleepInputs(core::sleep_wake::Inputs& out) {'))
a=s.index('// Shallow sleep wakes instantly')
end=extract('bool doBatterySleep() {')
region=s[a:s.index(end)+len(end)]
code=r'''
#include <cassert>
#include "hal/audio_retirement.h"
hal::audio::RetirementBlock retiring;bool retireOnExit=false;
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
#include <ctime>
#include "core/sleep_wake.h"
#define ORIGAMI_DEV_SERIAL_INPUT
#define ESP_SLEEP_WAKEUP_EXT0 2
#define ESP_SLEEP_WAKEUP_TIMER 4
#define GPIO_NUM_1 1
#define ESP_OK 0
#define TFT_WHITE 65535
#define LOGI(...) ((void)0)


#define pdMS_TO_TICKS(x) (x)
using esp_err_t=int;using gpio_num_t=int;
std::vector<std::string> events;void note(const char* name){events.push_back(name);}
auto ran=[](const char* name){return std::count(events.begin(),events.end(),name);};
auto at=[](const char* name){auto it=std::find(events.begin(),events.end(),name);assert(it!=events.end());return it-events.begin();};
uint32_t clockMs=100;uint32_t millis(){return clockMs;}
void delay(int ms){clockMs+=ms;}void vTaskDelay(int ms){clockMs+=ms;}
// Light sleep: the armed timer elapses unless the scripted cause is an interrupt.
uint64_t armedTimerUs=0;bool ext0Armed=false;int lightSleeps=0;int cause=ESP_SLEEP_WAKEUP_TIMER;
bool interruptStorm=false;std::vector<uint64_t> naps;
void esp_sleep_enable_timer_wakeup(uint64_t us){armedTimerUs=us;}
int esp_sleep_enable_ext0_wakeup(int,int){ext0Armed=true;return 0;}
void esp_sleep_disable_wakeup_source(int source){if(source==ESP_SLEEP_WAKEUP_EXT0)ext0Armed=false;}
namespace hal {namespace sleep_pins {
bool lightSleepPinsHeld=false;int lightSleepHoldCalls=0,lightSleepReleaseCalls=0;
int armExpanderWake(){return esp_sleep_enable_ext0_wakeup(1,0);}
void holdForLightSleep(){assert(!lightSleepPinsHeld);lightSleepPinsHeld=true;++lightSleepHoldCalls;}
void releaseAfterLightSleep(){assert(lightSleepPinsHeld);lightSleepPinsHeld=false;++lightSleepReleaseCalls;}
}}
void esp_light_sleep_start(){
 assert(hal::sleep_pins::lightSleepPinsHeld);
 ++lightSleeps;naps.push_back(armedTimerUs);
 if(interruptStorm&&ext0Armed){cause=ESP_SLEEP_WAKEUP_EXT0;clockMs+=1;}
 else{cause=ESP_SLEEP_WAKEUP_TIMER;clockMs+=(uint32_t)(armedTimerUs/1000);}
}
int esp_sleep_get_wakeup_cause(){return cause;}
// Expander inputs: all idle high; a press appears after pressAfterSleeps naps.
int pressAfterSleeps=1<<30;bool pressNow=false;uint8_t port0Toggle=0xFF;int reads=0,pressAfterReads=-1,releaseAfterReads=-1;
namespace hal {namespace io {bool readExpanderInputs(uint8_t* p0,uint8_t* p1,uint8_t* p2){
 *p0=port0Toggle;if(interruptStorm)port0Toggle^=0x01;
 ++reads;if(releaseAfterReads>=0&&reads>=releaseAfterReads)pressNow=false;
 const bool down=pressNow||lightSleeps>=pressAfterSleeps||(pressAfterReads>=0&&reads>=pressAfterReads);
 *p1=down?(uint8_t)~core::sleep_wake::portBit(IOX_BUTTON_C):0xFF;*p2=0xFF;return true;}
bool reinitAfterI2CRestart(){return false;}
bool pgFloats=false;uint32_t parkFloatingInputs(uint32_t c){note("park");return pgFloats?(c&(1u<<IOX_CHARGER_PG)):0;}
void restoreParkedInputs(){note("unpark");}}}
namespace ui {namespace home_eyes {void sleepTransition(int){note("sleep-transition");}} namespace kami_expression {enum class Action {Wake};} namespace kami_motion {void reset(){}void trigger(kami_expression::Action,unsigned){}}}
bool onExternalPower=true,alarmScheduled=false,wifiConnected=false;long fireAt=0,nowEpoch=(long)time(nullptr),armedWake=-1;
namespace core{namespace time{inline long long scheduledWakeStageSeconds(long long r){return r<=90?0:r-r/50-60;}}}
struct Logger{void println(const char*){}void flush(){}template<class... T>void printf(const char*,T...){}} Serial;
struct WireType{void end(){}void begin(int,int){}} Wire;
struct FakeQueue{struct Counts{int total=0,pending=0,failed=0,active=0,retrying=0;};Counts c;int drainAfterChecks=-1;
 Counts counts(){if(drainAfterChecks>=0&&drainAfterChecks--==0)c=Counts{};return c;}} uploadQueue;
namespace services {namespace uploads{FakeQueue* readyQueue(){return &uploadQueue;}}}
namespace services {namespace background_network {
struct RadioPause {
 enum class Result{Acquired,PollerBusy,PlaybackBusy};static bool ready;bool held=false;
 Result acquire(){note("acquire");if(hal::audio::retirementPending())return Result::PlaybackBusy;held=ready;return ready?Result::Acquired:Result::PollerBusy;}
 void release(){if(held){note("release");held=false;}}~RadioPause(){release();}
};bool RadioPause::ready=false;
const char* resultName(RadioPause::Result){return "test";}
}}
namespace services {namespace automation{void prepareForBatterySleep(){note("lan-stop");}bool nextScheduledFire(time_t* out){*out=fireAt;return alarmScheduled;}bool wallClockSynced(){return true;}bool shouldExitBatterySleepLoop(){return false;}}}
namespace services {namespace phone_link{void prepareForSleep(){}}}
namespace services {namespace vibration{void stopAll(){}}}
namespace services {namespace sys_hw{void pauseForSleep(){note("sys-hw-pause");}void resumeAfterSleep(){note("sys-hw-resume");}}}
namespace services {namespace storage_actor{bool flush(uint32_t){note("storage-flush");return true;}}}
namespace core {
namespace store{bool flushSync(uint32_t){note("nvs-flush");return true;}}
namespace sleep_timer{unsigned seconds(){return 60;}}
namespace watchdog{bool subscribed=true;int subscribes=0;void feed(){}void subscribe(){subscribed=true;++subscribes;}void unsubscribe(){subscribed=false;}}
}
namespace hal {
namespace power {using Status=int;int reads=0;int read(){++reads;return 1;}
struct FuelGaugeTelemetry{int16_t current_ma;};int16_t gaugeMa=-15;bool readFuelGauge(FuelGaugeTelemetry& t){t.current_ma=gaugeMa;return true;}bool externalPowerPresent(int){return onExternalPower;}void saveFuelWorkaroundBeforeSleep(){}}
namespace ble {void suspend(){note("ble-suspend");}void shutdownForSleep(bool reserve){note(reserve?"ble-off-hold":"ble-off");}void restoreAfterSleep(){note("ble-on");}}
namespace wifi {bool powerSave=false;void setScreenOffPowerSave(bool on){powerSave=on;note(on?"modem-save":"modem-normal");}bool connected(){return wifiConnected;}void stop(){note("wifi-off");}void restore(){note("wifi-on");}}
namespace display {void clearContentArea(int){}int tft(){return 0;}void setBacklight(bool on){note(on?"display-on":"display-off");}void setPanelSleep(bool on){assert(!hal::sleep_pins::lightSleepPinsHeld);note(on?"panel-sleep":"panel-awake");}}
namespace audio {void invalidateForWake(){note("audio-invalidate");}void powerDownForSleep(){note("codec-off");}}
namespace imu {bool setSleepMode(bool on){note(on?"imu-low":"imu-awake");return true;}}
namespace input {void suppressUntilButtonsReleased(){note("suppress");}void resetRotaryEncoderPins(){}void beginRotaryInterrupts(){}void resyncRotaryQuadrature(){}}
}
struct NavHandler {
 static NavHandler& instance(){static NavHandler nav;return nav;}
 void shutdown(){assert(!hal::sleep_pins::lightSleepPinsHeld);note("nav-shutdown");}void prepareForSleep(){note("prepare-root");if(retireOnExit)retiring.acquire();}void reenterRoot(){assert(!hal::sleep_pins::lightSleepPinsHeld);note("root");}
 void armInputBlock(unsigned){note("block");}void invalidateChrome(){}
};
namespace sfx {constexpr int kSfxBoot=0;void play(int){note("chime");}}
bool wakeButtonHeld(){return false;}
bool s_sleepDrainForTest=true,s_sleepReserveForTest=true;uint32_t s_wakeAt=0,s_wakeBleAt=0,s_wakeWifiAt=0,s_wakeReportAt=0;
unsigned s_shallowTestMs=0;uint32_t s_sleepTestWakeAt=0;void notifyUserActivity(){note("activity");}
void enterDeepSleep(long long wake){assert(!hal::sleep_pins::lightSleepPinsHeld);armedWake=wake;note("deep-sleep");pressNow=true;}
'''+helpers+'\n'+region+r'''
void reset(){events.clear();lightSleeps=0;pressAfterSleeps=1<<30;pressNow=false;naps.clear();armedWake=-1;
 hal::sleep_pins::lightSleepPinsHeld=false;hal::sleep_pins::lightSleepHoldCalls=0;hal::sleep_pins::lightSleepReleaseCalls=0;
 interruptStorm=false;port0Toggle=0xFF;hal::io::pgFloats=false;hal::power::gaugeMa=-15;reads=0;pressAfterReads=-1;releaseAfterReads=-1;uploadQueue=FakeQueue{};s_sleepTestWakeAt=0;core::watchdog::subscribes=0;}
int main(){
 using services::background_network::RadioPause;
 // Refusal: nothing powers down; the root and input are restored.
 reset();
 doBatterySleep();
 assert((events==std::vector<std::string>{"nvs-flush","prepare-root","acquire","root","block","suppress","activity"}));
 assert(core::watchdog::subscribed);
 reset();RadioPause::ready=true;retireOnExit=true;doBatterySleep();
 assert(hal::audio::retirementPending());
 assert((events==std::vector<std::string>{"nvs-flush","prepare-root","acquire","root","block","suppress","activity"}));
 retiring.release();retireOnExit=false;
 // USB: radio paused before Wi-Fi off; Wi-Fi off before BLE suspend; BLE restored before Wi-Fi on.
 reset();s_sleepTestWakeAt=clockMs+5000;
 doBatterySleep();
 assert(at("acquire")<at("wifi-off")&&at("wifi-off")<at("ble-suspend")&&at("display-off")<at("panel-sleep"));
 assert(ran("codec-off")==1&&ran("imu-low")==1&&ran("imu-awake")==1&&ran("panel-awake")==1);
 assert(at("panel-awake")<at("display-on")&&at("ble-on")<at("wifi-on")&&at("wifi-on")<at("release")&&at("root")<at("release"));
 assert(at("release")<at("chime")&&at("chime")<at("activity"));
 assert(ran("release")==1&&ran("deep-sleep")==0&&lightSleeps==0);
 assert(hal::sleep_pins::lightSleepHoldCalls==0&&hal::sleep_pins::lightSleepReleaseCalls==0&&!hal::sleep_pins::lightSleepPinsHeld);
 assert(core::watchdog::subscribed&&core::watchdog::subscribes==1&&s_sleepTestWakeAt==0);
 // Battery: waits on the interrupt with a 60 s backstop, never a fixed 150 ms poll.
 reset();onExternalPower=false;pressAfterSleeps=5;
 hal::power::reads=0;doBatterySleep();
 assert(ran("deep-sleep")==0&&ran("wifi-on")==1&&ran("ble-off-hold")==1&&lightSleeps==5&&ext0Armed==false);
 assert(hal::sleep_pins::lightSleepHoldCalls==5&&hal::sleep_pins::lightSleepReleaseCalls==5&&!hal::sleep_pins::lightSleepPinsHeld);
 for(auto us:naps)assert(us==60000000ull);
 assert(hal::power::reads<=1+5);
 // One hour of shallow sleep moves on to deep sleep with the screen still dark.
 reset();alarmScheduled=false;
 doBatterySleep();
 assert(ran("deep-sleep")==1&&armedWake==0&&at("nav-shutdown")<at("deep-sleep")&&at("wifi-off")<at("deep-sleep"));
 assert(lightSleeps==61);  // 60 one-minute naps reach the hour; the fake deep sleep returns once more
 assert(hal::sleep_pins::lightSleepHoldCalls==61&&hal::sleep_pins::lightSleepReleaseCalls==61&&!hal::sleep_pins::lightSleepPinsHeld);
 // A far-off alarm is carried into deep sleep as the timer target.
 reset();alarmScheduled=true;fireAt=nowEpoch+7200;
 doBatterySleep();
 assert(ran("deep-sleep")==1&&armedWake==fireAt);
 // A close alarm keeps shallow sleep and aims the nap at it.
 reset();fireAt=nowEpoch+30;pressAfterSleeps=40;
 doBatterySleep();
 assert(ran("deep-sleep")==0);
 assert(naps.front()<=30000000ull);
 alarmScheduled=false;
 // Interrupt storm: a toggling non-button input falls back to timer-only naps.
 reset();interruptStorm=true;pressAfterSleeps=40;
 doBatterySleep();
 assert(ran("deep-sleep")==0&&naps.back()==250000ull);
 // Upload drain: screen dark first, Wi-Fi left up until the queue empties.
 reset();wifiConnected=true;uploadQueue.c.pending=2;uploadQueue.drainAfterChecks=3;pressAfterSleeps=2;
 doBatterySleep();
 assert(at("display-off")<at("acquire")&&ran("display-off")==1&&ran("panel-sleep")==1);
 assert(at("acquire")<at("wifi-off")&&ran("wifi-on")==1&&ran("release")==1);
 // Items only waiting out a retry backoff do not hold Wi-Fi up.
 reset();uploadQueue.c.pending=1;uploadQueue.c.retrying=1;pressAfterSleeps=1;
 doBatterySleep();
 assert(at("acquire")<at("display-off"));
 // The C sleep hold still down at entry does not end the drain on release.
 reset();uploadQueue.c.pending=1;uploadQueue.drainAfterChecks=4;pressNow=true;releaseAfterReads=4;pressAfterSleeps=1;
 doBatterySleep();
 assert(ran("acquire")==1&&ran("wifi-off")==1&&at("modem-save")<at("modem-normal")&&at("modem-normal")<at("acquire"));
 // A fresh press during the drain wakes without ever pausing or stopping Wi-Fi or BLE.
 reset();uploadQueue.c.active=1;pressAfterReads=6;
 doBatterySleep();
 assert(ran("acquire")==0&&ran("wifi-off")==0&&ran("ble-off-hold")==0&&ran("ble-on")==0&&ran("wifi-on")==0&&ran("release")==0);
 assert(ran("display-on")==1&&ran("panel-awake")==1&&core::watchdog::subscribes==0&&core::watchdog::subscribed);
 wifiConnected=false;
 // A floating ~PG is parked; plug-in is then read from the gauge at the backstop.
 reset();hal::io::pgFloats=true;hal::power::gaugeMa=-15;pressAfterSleeps=3;
 doBatterySleep();
 assert(ran("park")==1&&ran("unpark")==1&&lightSleeps==3&&ran("deep-sleep")==0);
 reset();hal::io::pgFloats=true;hal::power::gaugeMa=250;
 doBatterySleep();
 assert(lightSleeps==1&&ran("deep-sleep")==0&&at("park")<at("unpark")&&at("unpark")<at("root"));
 // A biased ~PG keeps its edge wake; the gauge is not consulted for plug-in.
 reset();hal::power::gaugeMa=250;pressAfterSleeps=2;
 doBatterySleep();
 assert(lightSleeps==2);
}
'''
with tempfile.TemporaryDirectory() as directory:
    root=Path(directory);(root/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++14','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(ROOT/'src/hal/audio_retirement.cpp'),str(root/'test.cpp'),'-o',str(root/'test')],check=True)
    subprocess.run([str(root/'test')],check=True)
print('PASS real sleep orchestration: refusal, USB, event-driven shallow loop, 60-minute handoff, alarms, upload drain, interrupt-storm fallback, floating ~PG parked with gauge plug-in')
