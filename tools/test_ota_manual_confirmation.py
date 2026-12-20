"""Execute the real OTA app transitions: metadata never authorizes a download."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
source=(ROOT/'src/apps/ota_update_app.cpp').read_text()
def function(marker):
 a=source.index(marker);b=source.index('{',a)+1;depth=1
 while depth:
  depth+=(source[b]=='{')-(source[b]=='}');b+=1
 return source[a:b]
code=r'''
#include <cassert>
#include <cstdint>
enum State{ST_CONFIRM,ST_CHECKING,ST_FOUND,ST_UP_TO_DATE,ST_NO_WIFI,ST_DOWNLOADING,ST_FLASHING,ST_SUCCESS,ST_ERROR};
State s_state=ST_CONFIRM;
bool s_appActive=false,s_flashBegun=false,s_needRedraw=false,s_topFocus=true;
int s_written=0,s_total=0,s_checkRetries=0;
uint32_t s_retryAfterMs=0,s_progressRedrawMs=0,s_successMs=0;
const char* s_resourceError=nullptr;
bool wifi=true,cached=false,busy=false,newer=true,fetchOk=true,running=true;
int fetches=0,downloads=0,activations=0,cancels=0,pops=0;
uint32_t clockMs=100;uint32_t millis(){return clockMs;}
void delay(int){}struct Esp{void restart(){assert(false);}}ESP;
struct Release{char tag[32];}s_release;
namespace services {namespace firmware_update {
struct Session {
 enum class Result{Ready,Waiting,BackgroundBusy,AgentBusy};
 Result result=Result::Ready;
 Result pollNetwork(){return result;}
 void cancel(){++cancels;}
};
}}
services::firmware_update::Session s_session;
using Admission=services::firmware_update::Session::Result;
static bool isListState(State st);  // real definition extracted below
// Mirrors the app: list screens keep focus within a state; every change repaints.
void setState(State st){if(st!=s_state||!isListState(st))s_topFocus=true;s_state=st;s_needRedraw=true;}
namespace sfx{struct SfxDef{};constexpr SfxDef kSfxAlarmNavigate{};void play(const SfxDef&){}}
namespace core{namespace store{inline bool flushSync(uint32_t=0){return true;}}}
namespace services {
namespace firmware_update{bool noticeBusy(){return busy;}bool cancelPendingNotice(){return false;}bool settingsUpdateAvailable(){return cached;}
void copySettingsRelease(Release*){}}
namespace ota_client{
enum class ReleaseChannel{Production,Staging};
ReleaseChannel releaseChannel(){return ReleaseChannel::Production;}
void abortFlash(){++cancels;}
bool fetchLatestRelease(ReleaseChannel,Release*){++fetches;return fetchOk;}
bool isReleaseNewer(ReleaseChannel,const char*){return newer;}
bool beginFlash(const Release&){++downloads;return true;}
bool pumpFlash(int*,int*){return running;}
const char* lastError(){return "";}
bool finishFlash(){++activations;return true;}
}}
services::ota_client::ReleaseChannel s_channel=services::ota_client::ReleaseChannel::Production;
namespace hal {
namespace display{void markAllDirty(){}}
namespace wifi{bool connected(){return ::wifi;}enum class WifiNeed:unsigned char{VideoUpload=1,Ota=2,Setup=4};inline void setWifiNeeded(WifiNeed,bool){}inline void setPhoneCarries(bool){}inline bool parkedForPhone(){return false;}inline bool connecting(){return false;}}
namespace input{enum class EventType{ButtonA_Tap,ButtonC_Tap,Scroll,Other};struct InputEvent{EventType type;int delta;};}}
namespace ui{namespace nav{
bool isEnterTap(hal::input::InputEvent e){return e.type==hal::input::EventType::ButtonC_Tap;}
bool isBackTap(hal::input::InputEvent e){return e.type==hal::input::EventType::ButtonA_Tap;}
}}
struct NavHandler{static NavHandler& instance(){static NavHandler n;return n;}void pop(){++pops;}};
'''+function('static bool isListState(State st)')+function('void enter()')+function('static bool reserveNetwork()')+function('void tick()')+function('void onInput(')+r'''
// One displayed frame: the view paints (clearing the redraw), then the screen ticks.
void frame(){s_needRedraw=false;tick();}
int main(){
 using E=hal::input::EventType;
 enter();assert(s_state==ST_CONFIRM);for(int i=0;i<100;++i)tick();assert(!fetches&&!downloads);
 onInput({E::ButtonC_Tap});tick();assert(s_state==ST_CHECKING&&!fetches); // Checking... paints before the blocking fetch
 onInput({E::ButtonC_Tap});assert(s_state==ST_CHECKING&&!fetches&&!downloads); // C on Checking... waits
 s_session.result=Admission::Waiting;
 for(int i=0;i<10;++i)frame();
 assert(!fetches&&s_state==ST_CHECKING&&!s_resourceError);
 s_session.result=Admission::Ready;
 frame();assert(fetches==1&&s_state==ST_FOUND&&!downloads);
 for(int i=0;i<100;++i)tick();onInput({E::Other});assert(!downloads&&!activations);
 onInput({E::ButtonA_Tap});assert(pops==1&&!downloads);
 cached=true;enter();assert(s_state==ST_FOUND);for(int i=0;i<100;++i)tick();assert(!downloads);
 onInput({E::ButtonC_Tap});assert(s_state==ST_DOWNLOADING&&!downloads);
 s_session.result=Admission::Waiting;
 tick();tick();assert(!downloads&&s_state==ST_DOWNLOADING);
 s_session.result=Admission::Ready;
 tick();tick();assert(downloads==1&&!activations);
 running=false;tick();assert(s_state==ST_FLASHING&&!activations);
 tick();assert(activations==1&&s_state==ST_SUCCESS);
 cached=false;newer=false;enter();onInput({E::ButtonC_Tap});frame();assert(s_state==ST_UP_TO_DATE);
 onInput({E::ButtonC_Tap});tick();assert(downloads==1&&activations==1);
 busy=true;enter();frame();assert(s_state==ST_CHECKING&&fetches==2);
 busy=false;newer=true;frame();assert(s_state==ST_FOUND&&downloads==1);
 wifi=false;enter();onInput({E::ButtonC_Tap});tick();assert(s_state==ST_NO_WIFI&&downloads==1);
 // Exit (encoder down, then C) leaves Check for update and Install now without checking or downloading.
 wifi=true;newer=true;int before=pops;enter();assert(s_state==ST_CONFIRM&&s_topFocus);
 onInput({E::Scroll,1});assert(!s_topFocus);onInput({E::Scroll,1});assert(!s_topFocus);
 onInput({E::Scroll,-1});assert(s_topFocus);onInput({E::Scroll,1});
 onInput({E::ButtonC_Tap});for(int i=0;i<10;++i)frame();assert(pops==before+1&&fetches==3&&s_state==ST_CONFIRM);
 cached=true;enter();assert(s_state==ST_FOUND&&s_topFocus);onInput({E::Scroll,1});onInput({E::ButtonC_Tap});
 for(int i=0;i<10;++i)frame();assert(pops==before+2&&downloads==1&&s_state==ST_FOUND);
 cached=false;enter();onInput({E::ButtonC_Tap});
 s_session.result=Admission::BackgroundBusy;frame();
 assert(s_state==ST_ERROR&&s_resourceError&&fetches==3);
 onInput({E::ButtonC_Tap});s_session.result=Admission::Waiting;frame();
 assert(s_state==ST_CHECKING&&!s_resourceError);
 s_session.result=Admission::Ready;frame();assert(fetches==4&&s_state==ST_FOUND);
}
'''
with tempfile.TemporaryDirectory() as folder:
 path=Path(folder);(path/'test.cpp').write_text(code)
 subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined',str(path/'test.cpp'),'-o',str(path/'test')],check=True)
 subprocess.run([str(path/'test')],check=True)
print('PASS actual OTA app: explicit check and separate download confirmation; Checking paints before fetch; cached/idle/back/Exit/current/offline cases never download')
