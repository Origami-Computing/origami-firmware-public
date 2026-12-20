"""Execute real SW1 orchestration with fake hardware: rollback and terminal order."""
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
enter_fn=extract('[[noreturn]] static void enterDeepSleep(int64_t wakeEpoch) {').replace('[[noreturn]] ','')
enter_fn=enter_fn.replace('for (;;) {}','')
shutdown_fn=extract('void doPowerSwitchShutdown(int64_t wakeEpoch) {')
function=enter_fn+'\n'+shutdown_fn
code=r'''
#include <cassert>
#include "hal/audio_retirement.h"
hal::audio::RetirementBlock retiring;bool retireOnExit=false;
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
#define ESP_SLEEP_WAKEUP_ALL 0
#define ESP_PD_DOMAIN_RC_FAST 3
#define ESP_PD_OPTION_ON 1
#define ESP_SLEEP_RTC_USE_RC_FAST_MODE 0
#define CONFIG_RTC_CLK_SRC_INT_8MD256 1
#define GPIO_NUM_1 1
#define IOX_CHARGER_PG 0
#define IOX_CHARGER_CHG 1
#define IOX_SD_DETECT 2
using esp_err_t=int;
static constexpr uint32_t kDeepSleepParkCandidates=(1u<<IOX_CHARGER_PG)|(1u<<IOX_CHARGER_CHG)|(1u<<IOX_SD_DETECT);
std::vector<std::string> events;void note(const char* name){events.push_back(name);}
struct Logger{void println(const char*){}void flush(){}template<class... T>void printf(const char*,T...){}} Serial;
void delay(int){}
bool radioHeld=false;
namespace services {namespace background_network {
struct RadioPause {
 enum class Result{Acquired,PollerBusy,PlaybackBusy};static bool ready;
 Result acquire(){note("acquire");if(hal::audio::retirementPending())return Result::PlaybackBusy;radioHeld=ready;return ready?Result::Acquired:Result::PollerBusy;}
};bool RadioPause::ready=false;
const char* resultName(RadioPause::Result){return "test";}
}}
namespace services {namespace automation{void prepareForBatterySleep(){note("lan-stop");}}}
namespace services {namespace sys_hw{void pauseForSleep(){note("sys-hw-pause");}}}
namespace services {namespace storage_actor{bool flush(uint32_t){note("storage-flush");return true;}}}
namespace core {
namespace board{
 void armDeepSleepWake(int64_t){}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
 int armDevShutdownTestWake(uint64_t us){assert(us==8000000);note("timer");return 0;}
 void clearDevShutdownTestWake(){note("timer-clear");}
#endif
 void noteDeepSleepEntry(uint8_t,uint32_t){}
}
namespace time{void prepareForDeepSleep(){}}
namespace watchdog{
 bool subscribed=true;
 void feed(){assert(subscribed);}
 void subscribe(){assert(!subscribed);subscribed=true;note("subscribe");}
 void unsubscribe(){assert(subscribed);subscribed=false;note("unsubscribe");}
}}
void off(const char* name){assert(radioHeld);note(name);}
namespace hal {
namespace power {struct Status{uint8_t battery_percent=80;};Status read(){return {};}}
namespace io {uint32_t parkFloatingInputs(uint32_t){return 0;}}
namespace ble {void shutdownForSleep(bool reserve){assert(!reserve);off("ble-off");}}
namespace wifi {void powerDown(){off("wifi-off");}}
namespace camera {void deinit(){off("camera-off");}}
namespace audio {void deinitMic(){off("mic-off");}}
namespace sd {void end(){off("sd-off");}}
namespace input {void suppressUntilButtonsReleased(){note("suppress");}}
}
struct App{};App home;
struct NavHandler {
 App* current=&home;
 static NavHandler& instance(){static NavHandler nav;return nav;}
 App* root(){return current;}
 void shutdown(){assert(!core::watchdog::subscribed);note("shutdown");current=nullptr;if(retireOnExit)retiring.acquire();}
 void init(App* app){assert(app==&home);current=app;note("root");}
 void armInputBlock(unsigned){note("block");}
};
uint64_t s_shutdownTestWakeUs=8000000;
void notifyUserActivity(){note("activity");}
void safeOffAccessoryOutputs(){off("rails-off");}
void waitForPowerSwitchRelease(){assert(core::watchdog::subscribed);note("switch-release");}
namespace hal{namespace sleep_pins{int armExpanderWake(){note("gpio-wake");return 0;}void parkForRailsOff(){off("pins-held");}}}
void esp_sleep_disable_wakeup_source(int){note("wake-reset");}
int esp_sleep_pd_config(int domain,int option){
 if(domain==ESP_PD_DOMAIN_RC_FAST&&option==ESP_PD_OPTION_ON)note("pd-rc-fast-on");
 return 0;
}
int esp_sleep_sub_mode_config(int mode,bool activate){
 if(mode==ESP_SLEEP_RTC_USE_RC_FAST_MODE&&activate)note("submode-rc-fast-on");
 return 0;
}
int esp_sleep_enable_timer_wakeup(uint64_t us){assert(us==8000000);note("timer");return 0;}
int esp_sleep_enable_ext0_wakeup(int pin,int level){assert(pin==1&&level==0);note("gpio-wake");return 0;}
void esp_deep_sleep_start(){assert(radioHeld&&!core::watchdog::subscribed);note("deep");}
'''+function+r'''
int main(){
 doPowerSwitchShutdown(0);
 assert((events==std::vector<std::string>{"unsubscribe","shutdown","subscribe","acquire","root","block","suppress","activity"}));
 assert(core::watchdog::subscribed&&!radioHeld&&NavHandler::instance().root()==&home);
 // A failed attempt must release the shutdown guard for a later real press.
 events.clear();services::background_network::RadioPause::ready=true;
 retireOnExit=true;doPowerSwitchShutdown(0);
 assert(hal::audio::retirementPending() && core::watchdog::subscribed && !radioHeld);
 assert((events==std::vector<std::string>{"unsubscribe","shutdown","subscribe","acquire","root","block","suppress","activity"}));
 retiring.release();retireOnExit=false;events.clear();
 doPowerSwitchShutdown(0);
 auto at=[](const char* name){auto it=std::find(events.begin(),events.end(),name);assert(it!=events.end());return it-events.begin();};
 assert(at("shutdown")<at("acquire")&&at("acquire")<at("sys-hw-pause")&&at("sys-hw-pause")<at("lan-stop"));
 assert(at("acquire")<at("wifi-off")&&at("wifi-off")<at("ble-off")&&at("ble-off")<at("storage-flush")&&at("storage-flush")<at("sd-off"));
 assert(at("sd-off")<at("rails-off")&&at("rails-off")<at("switch-release"));
 assert(at("switch-release")<at("wake-reset")&&at("pins-held")<at("deep"));
 assert(at("gpio-wake")<at("deep"));
 assert(at("pd-rc-fast-on")<at("deep")&&at("submode-rc-fast-on")<at("deep"));
#ifdef ORIGAMI_DEV_SERIAL_INPUT
 assert(at("wake-reset")<at("timer")&&at("timer")<at("deep"));
#else
 assert(std::find(events.begin(),events.end(),"timer")==events.end());
#endif
 auto previous=events;doPowerSwitchShutdown(0);assert(events==previous);
}
'''
with tempfile.TemporaryDirectory() as directory:
    root=Path(directory);(root/'test.cpp').write_text(code)
    for development in (False,True):
        extra=['-DORIGAMI_DEV_SERIAL_INPUT'] if development else []
        subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(ROOT/'src/hal/audio_retirement.cpp'),*extra,str(root/'test.cpp'),'-o',str(root/'test')],check=True)
        subprocess.run([str(root/'test')],check=True)

# Verify RTC dev shutdown-test timer wake survival across spurious EXT0 wakes
# in real src/core/board_bringup.cpp (US-18 Defect 2).
bringup_src=(ROOT/'src/core/board_bringup.cpp').read_text()
def extract_from(text, signature):
    a=text.index(signature);b=text.index('{',a)+1;depth=1
    while depth:
        depth+=(text[b]=='{')-(text[b]=='}');b+=1
    return text[a:b]

rtc_region=bringup_src[bringup_src.index('// Survives deep sleep; garbage after power-on'):bringup_src.index('bool bringupMenuHardware(')]
bringup_test=r'''
#include <cassert>
#include <cstdint>
#include <ctime>
#include "core/sleep_wake.h"
#define ORIGAMI_DEV_SERIAL_INPUT
#define RTC_NOINIT_ATTR
#define ESP_OK 0
#define ESP_SLEEP_WAKEUP_ALL 0
#define ESP_SLEEP_WAKEUP_EXT0 2
#define ESP_SLEEP_WAKEUP_TIMER 4
#define ESP_PD_DOMAIN_RC_FAST 3
#define ESP_PD_OPTION_ON 1
#define ESP_SLEEP_RTC_USE_RC_FAST_MODE 0
#define CONFIG_RTC_CLK_SRC_INT_8MD256 1
#define LOGI(...) ((void)0)
using esp_err_t=int;
using esp_sleep_wakeup_cause_t=int;
uint64_t g_rtcUs=10000000ULL;
uint64_t esp_clk_rtc_time(){return g_rtcUs;}
uint64_t g_lastTimerUs=0;
int g_timerArms=0,g_deepSleeps=0,g_wakeCause=ESP_SLEEP_WAKEUP_EXT0;
bool g_rcFastOn=false,g_rcFastSubModeOn=false;
uint8_t g_wirePort0=0xFE;
int esp_sleep_disable_wakeup_source(int){g_lastTimerUs=0;return 0;}
int esp_sleep_pd_config(int domain,int option){
 if(domain==ESP_PD_DOMAIN_RC_FAST&&option==ESP_PD_OPTION_ON)g_rcFastOn=true;
 return 0;
}
int esp_sleep_sub_mode_config(int mode,bool activate){
 if(mode==ESP_SLEEP_RTC_USE_RC_FAST_MODE&&activate)g_rcFastSubModeOn=true;
 return 0;
}
int esp_sleep_enable_timer_wakeup(uint64_t us){g_lastTimerUs=us;++g_timerArms;return 0;}
int esp_sleep_get_wakeup_cause(){return g_wakeCause;}
void esp_deep_sleep_start(){assert(g_rcFastOn&&g_rcFastSubModeOn);++g_deepSleeps;}
void delay(int){}
struct Logger{void println(const char*){}void flush(){}template<class... T>void printf(const char*,T...){}} Serial;
struct WireMock{
 uint8_t port=0;
 void begin(int,int){}
 void setTimeOut(int){}
 void beginTransmission(int){}
 void write(uint8_t p){port=p;}
 int endTransmission(bool){return 0;}
 int requestFrom(int,int){return 1;}
 int read(){return port==0?g_wirePort0:0xFF;} // port0 changes (charger edge), no button pressed
} Wire;
namespace hal{namespace sleep_pins{int armExpanderWake(){return 0;}}}
namespace core{namespace time{inline int64_t scheduledWakeStageSeconds(int64_t r){return r<=90?0:r-r/50-60;}}}
'''+rtc_region+r'''
int main(){
 // 1. Arm an 8 s dev shutdown-test wake at RTC t=10 s (deadline=18 s).
 g_rtcUs=10000000ULL;
 g_timerArms=0;g_deepSleeps=0;
 assert(armDevShutdownTestWake(8000000ULL)==ESP_OK);
 assert(g_lastTimerUs==8000000ULL && devShutdownWakeDeadlineUs()==18000000ULL);
 rememberSleepInputs(0xFF,0xFF);
 // 2. Spurious charger EXT0 wake at t=12 s: filterDeepSleepWake() -> resumeDeepSleep()
 //    must NOT erase the timer; it must re-arm remaining 6 s and return to deep sleep.
 g_rtcUs=12000000ULL;
 g_wirePort0=0xFE;
 g_wakeCause=ESP_SLEEP_WAKEUP_EXT0;
 g_deepSleeps=0;g_rcFastOn=false;g_rcFastSubModeOn=false;
 filterDeepSleepWake();
 assert(g_deepSleeps==1&&g_rcFastOn&&g_rcFastSubModeOn);
 assert(g_lastTimerUs==6000000ULL);
 assert(devShutdownWakeDeadlineUs()==18000000ULL);
 // 3. Spurious EXT0 wake after deadline elapsed (t=19 s >= 18 s): resumeDeepSleep()
 //    must clear the RTC test deadline and return to boot (0 deep sleep re-entry!).
 g_rtcUs=19000000ULL;
 g_wirePort0=0xFC;
 g_wakeCause=ESP_SLEEP_WAKEUP_EXT0;
 g_deepSleeps=0;
 filterDeepSleepWake();
 assert(g_deepSleeps==0);
 assert(devShutdownWakeDeadlineUs()==0ULL);
 // 4. Real timer wake with dev shutdown-test deadline (even if an alarm epoch is set)
 //    clears the test deadline and boots immediately without sleeping on.
 g_rtcUs=20000000ULL;
 armDeepSleepWake((int64_t)::time(nullptr)+7200);
 assert(armDevShutdownTestWake(8000000ULL)==ESP_OK);
 g_rtcUs=28000000ULL;
 g_wakeCause=ESP_SLEEP_WAKEUP_TIMER;
 g_deepSleeps=0;
 filterDeepSleepWake();
 assert(g_deepSleeps==0);
 assert(devShutdownWakeDeadlineUs()==0ULL);
 return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    root=Path(directory);(root/'rtc_test.cpp').write_text(bringup_test)
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(root/'rtc_test.cpp'),'-o',str(root/'rtc_test')],check=True)
    subprocess.run([str(root/'rtc_test')],check=True)
print('PASS real shutdown: cancellation before handoff, no hardware-off on refusal, retry/root/watchdog recovery, quiescent hardware teardown, production GPIO wake, dev-only timer, and RTC dev-timer survival across spurious EXT0 wakes')
