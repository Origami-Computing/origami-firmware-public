"""Execute the production boot/escape adapter with a clock, pin and navigation fixture."""
from pathlib import Path
import subprocess,tempfile,os,shlex
root=Path(__file__).resolve().parents[1]
source=(root/'src/apps/tutorial_app.cpp').read_text()
start=source.index('void serviceBootOffer(){');end=source.index('{',start)+1;depth=1
while depth:
    depth+=(source[end]=='{')-(source[end]=='}');end+=1
code=r'''
#include <stdint.h>
#include <initializer_list>
#include <cassert>
bool s_active=false,s_talkPending=false,s_agentStarted=false,s_bootChecked=false;
uint32_t now=0;
unsigned pushed=0,popped=0,saved=0,stopped=0,suppressed=0,marks=0;
int app;
struct Flow {static constexpr unsigned kPowerResume=165;};
namespace ui {namespace kami_motion {bool playing=false;bool active(unsigned){return playing;}}}
namespace services {namespace automation {bool capture=false;bool wantsInputCapture(){return capture;}}}
unsigned returned=0,landed=0,phases=0;bool s_phoneLessons=false;
struct {bool wifiOnly=false;void agentReturned(){++returned;}}s_flow;
void showLanded(){++landed;}void publishTalkPhase(){++phases;}
bool setupRestart=false;unsigned doneSent=0;
char s_talkReply[8]="hi";const char* s_lastLesson=nullptr;
namespace services {namespace phone_link {bool takeSetupRestart(){const bool r=setupRestart;setupRestart=false;return r;}void publishLesson(const char*,const char* =nullptr){++doneSent;}}}
uint32_t millis(){return now;}void save(){++saved;}void stopSpeech(){++stopped;}
struct {void println(const char*){}}Serial;
namespace hal {namespace input {bool a=false,b=false;bool buttonADown(){return a;}bool buttonBDown(){return b;}void suppressUntilButtonsReleased(){++suppressed;}}}
namespace services {void notifyUserActivity(){} namespace onboarding_progress {
struct Progress {bool offered=false,completed=false;unsigned page=0,interest=0;bool account=false,joinWifi=false,setupPublished=false,connected=false;};Progress progress;bool writeOk=true;
Progress load(){return progress;}
bool save(unsigned p,bool,unsigned,bool,bool,bool,bool){if(writeOk)progress.page=p;return writeOk;}
bool markOffered(){++marks;if(writeOk)progress.offered=true;return writeOk;}
}}
namespace apps {namespace agent {bool home=true;bool isAtHomescreen(){return home;}}}
struct NavHandler {
 int levels=1;bool overlay=false;
 static NavHandler& instance(){static NavHandler nav;return nav;}
 int depth(){return levels;}bool systemScreenActive(){return overlay;}
 void setWorkflowPolicy(std::initializer_list<bool>){}
 void push(int*){++pushed;++levels;}
 void popToRoot(){++popped;levels=1;s_active=false;}
};
void load(){}
unsigned phoneOffers=0;void offerPhoneSetup(){++phoneOffers;}
'''+source[start:end]+r'''
int main(){
 auto& nav=NavHandler::instance();
 serviceBootOffer();assert(pushed==1&&marks==1&&s_active&&phoneOffers==1);
 nav.levels=1;s_active=false;s_bootChecked=false;serviceBootOffer();assert(pushed==2&&marks==1); // Reboot resumes unfinished tutorial.
 services::onboarding_progress::progress.offered=false;
 services::onboarding_progress::progress.completed=true;
 s_bootChecked=false;serviceBootOffer();assert(pushed==2); // Completed legacy.
 nav.levels=1;services::onboarding_progress::progress.completed=false;services::onboarding_progress::progress.page=165;s_bootChecked=false;
 ui::kami_motion::playing=true;serviceBootOffer();assert(pushed==2&&!s_bootChecked);
 ui::kami_motion::playing=false;services::automation::capture=true;serviceBootOffer();assert(pushed==2);
 services::automation::capture=false;services::onboarding_progress::writeOk=false;serviceBootOffer();assert(pushed==2);
 services::onboarding_progress::writeOk=true;serviceBootOffer();assert(pushed==3&&services::onboarding_progress::progress.page==140);
 s_active=true;nav.levels=3;hal::input::a=hal::input::b=true;
 for(now=100;now<=60100;now+=500)serviceBootOffer();
 assert(popped==0&&s_active&&saved==0); // Holding A+B never leaves onboarding.
 now=0xfffffff0u;serviceBootOffer();now+=10000;serviceBootOffer();assert(popped==0&&s_active);
 // Talk lesson: the agent's turn is mirrored, then the return goes to the
 // device outro, or back to the phone when the phone started the lessons.
 for(int phone=0;phone<2;++phone){
  nav.levels=1;s_talkPending=true;s_agentStarted=false;s_phoneLessons=phone;apps::agent::home=false;
  const unsigned p0=pushed,ph0=phases,r0=returned,l0=landed,d0=doneSent;serviceBootOffer();assert(s_agentStarted&&s_talkPending&&phases==ph0+1&&pushed==p0);
  apps::agent::home=true;serviceBootOffer();
  assert(!s_talkPending&&pushed==p0+1&&!s_phoneLessons&&returned==r0+(phone?0u:1u)&&landed==l0+(phone?1u:0u)&&doneSent==d0+(phone?1u:0u));
 }
 // A setup restart (BLE first after the talk lesson) lands back on the phone page.
 {services::onboarding_progress::progress=services::onboarding_progress::Progress{};services::onboarding_progress::writeOk=true;
  const unsigned l0=landed,d0=doneSent;nav.levels=1;s_active=false;s_bootChecked=false;s_talkPending=false;setupRestart=true;serviceBootOffer();
  assert(landed==l0+1&&doneSent==d0+1&&s_active&&!setupRestart);}
}
'''
with tempfile.TemporaryDirectory(dir=root/".cache") as directory:
    p=Path(directory);(p/'test.cpp').write_text(code)
    subprocess.run(shlex.split(os.environ.get('CXX','c++'))+['-std=c++14',str(p/'test.cpp'),'-o',str(p/'test.exe')],check=True)
    subprocess.run([str(p/'test.exe')],check=True,timeout=10)
print('PASS first boot and unfinished reboot resume, completed migration, and no A+B hold exit from onboarding')

# Execute the production policy, including explicit manual C-hold sleep admission.
policy_start=source.index('static core::health::RuntimePolicy runtimePolicy() {')
policy_end=source.index('\n}',policy_start)+2
policy=source[policy_start:policy_end]
with tempfile.TemporaryDirectory(dir=root/".cache") as directory:
    p=Path(directory)
    (p/'policy.cpp').write_text('#include "core/health_policy.h"\n#include <cassert>\nbool active; bool sessionActive(){return active;}\n'+policy+'\nint main(){active=true;auto p=runtimePolicy();assert(!p.allowPowerSleep&&!p.allowBatterySleep&&!p.allowIdleReturn);active=false;p=runtimePolicy();assert(p.allowPowerSleep&&p.allowBatterySleep);}')
    subprocess.run(shlex.split(os.environ.get('CXX','c++'))+['-std=c++14','-I'+str(root/'include'),str(p/'policy.cpp'),'-o',str(p/'policy.exe')],check=True)
    subprocess.run([str(p/'policy.exe')],check=True)
print('PASS active tutorial blocks manual and idle sleep; inactive tutorial releases policy')
