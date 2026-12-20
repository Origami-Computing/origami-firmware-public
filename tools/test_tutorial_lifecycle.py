"""Test Tutorial's actual lifecycle hooks/descriptor against the real flow model.

Persistence and Wi-Fi result delivery are modeled; drawing is not executed.
"""
from pathlib import Path
import subprocess,os,shlex
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT/'src/apps/tutorial_app.cpp').read_text()

def function(name):
    start = source.index('void '+name+'(){')
    end = source.index('{', start)+1
    depth = 1
    while depth:
        depth += (source[end]=='{')-(source[end]=='}')
        end += 1
    return source[start:end]

descriptor = next(line for line in source.splitlines() if line.startswith('App app ='))
screen = next(line for line in source.splitlines() if line.startswith('const ::scene::Screen kScreen='))
code = r'''
#include "app.h"
#include "apps/onboarding_flow.h"
#include "apps/onboarding_controls.h"
#include "services/photo_storage.h"
#include <cassert>
#include <cstring>
namespace scene {
struct Screen {
 const char* name; void (*onEnter)(); void (*onExit)();
 void (*onTick)(uint32_t); void (*onInput)(int); bool (*onChord)();
 void (*onDraw)(TFT_eSprite&); const char* id; void (*buildScene)();
};
}
namespace ui {void setNativeFrameOverlay(void(*)(uint16_t*)) {}}
static void compositeNavigationHint(uint16_t*){}
using apps::onboarding::Flow;
using apps::onboarding::WifiResult;
Flow s_flow;
enum class PhoneRecovery { Closed, Action, Wait };
PhoneRecovery s_phoneRecovery=PhoneRecovery::Closed;
bool s_phoneCached=false,s_phoneLessons=false,s_phoneLessonsDone=false,s_phonePhoto=false,s_phoneReturnable=false,s_completed=false;
struct HomeMenuListStub {
 int totalItems=0,visibleRows=3,selected=0,scrollFirst=0;
 void scroll(int delta){
  selected+=delta;
  if(selected<0)selected=0;
  if(selected>=totalItems)selected=totalItems-1;
 }
} s_homeMenuList;
bool s_homeMenuDirty=false,s_homeMenuIconDirty=false;
unsigned s_homeMenuMotionStart=0,s_homeMenuMotionFrame=0,s_homeMenuResets=0;
void resetHomeMenu(){s_homeMenuList.totalItems=8;s_homeMenuList.selected=0;s_homeMenuList.scrollFirst=0;s_homeMenuDirty=true;++s_homeMenuResets;}
const char* lastPublishedLesson=nullptr;
void publishLessonPage(){}void showLanded(){s_flow.setPage(Flow::kLeap);}void phoneFinish(){}
bool talkReady=false;bool phoneCanTalk(){return talkReady;}
const char* photoFailure=nullptr;bool sdMounted=true;namespace hal {namespace sd {bool mounted(){return sdMounted;}}}
namespace services {namespace phone_link {bool connected(){return false;}void publishInput(char,bool){}void publishLesson(const char* p,const char* =nullptr){lastPublishedLesson=p;}void notePhotoTaken(unsigned,const char*){}void notePhotoFailed(const char* r){photoFailure=r;}} namespace account_info {bool onboardingCompleted(){return false;}} namespace photos {bool enqueue(const Target&){return true;}}}
unsigned s_usbSuccessAt=0;bool s_controlSuccessDrawn=false;bool s_catalogRequested=false;
namespace core {namespace secrets {struct Config{char apiKey[2]={};};Config& backendConfig(){static Config c;return c;}}}
namespace hal {namespace wifi {bool connected(){return false;}}namespace input {bool cDown=false;bool buttonCDown(){return cDown;} unsigned suppressed=0; void suppressUntilButtonsReleased(){++suppressed;}}}
namespace services {namespace vibration {enum class Cue{Scroll,Select,Back};unsigned ticks=0,suppressed=0;void navigationFeedback(Cue){++ticks;}void suppressInputFeedback(){++suppressed;}}}
namespace apps {namespace menu {int mainEntryCount(){return 8;}} namespace app_store {enum class TutorialResult{None,Back,Skipped,Installed};TutorialResult takeTutorialResult(){return TutorialResult::Skipped;}}}

apps::onboarding::Controls s_controls;
enum class ExitChoice { Closed, Resume, Exit };
ExitChoice s_exitChoice=ExitChoice::Closed;
bool s_preview=false;bool s_active=false,s_frozen=false,s_dirty=false,s_bootChecked=true;
extern App app;void changed();
bool s_reviewCached=true,s_photoQueued=true;
services::photos::Target s_photo,photoResult;
struct {unsigned releases=0;void release(){++releases;}} s_photoTransport;
unsigned photoTakes=0,copyRefreshes=0,motionPreparations=0;
void refreshCopy(){++copyRefreshes;}
void prepareMotion(){++motionPreparations;}
struct {void println(const char*){} template<class...T>void printf(const char*,T...){} } Serial;
namespace apps {namespace cine_camera {
services::photos::Target takeTutorialPhoto(){++photoTakes;auto result=photoResult;photoResult={};return result;}
}}
unsigned s_started=0,s_lastDraw=99,now=1234,loads=0,saves=0,takes=0,savedPage=99;
apps::onboarding::TextPlayback s_text;
unsigned s_speechLetters=0,s_speechBlips=0,s_scanAfter=0;
int s_scrollFrom=0,s_scrollTarget=0;uint32_t s_scrollAt=0;
constexpr unsigned kScanReadingPauseMs=2200;
unsigned readyAt(){return 100;}void stopSpeech(){}void releaseDialogue(){}
unsigned millis(){return now;}unsigned elapsed(){return now-s_started;}
namespace services {unsigned slept=0;bool woke=true;bool doBatterySleep(){++slept;return woke;}
namespace onboarding_progress {bool writeOk=true;unsigned checkpoint=0;bool save(unsigned p,bool,unsigned,bool,bool,bool,bool){if(writeOk)checkpoint=p;return writeOk;}}}

bool load(){++loads;s_flow.page=8;return true;}
void save(){++saves;savedPage=s_flow.page;}
WifiResult wifiResult=WifiResult::None;
namespace apps {namespace wifi_setup {
WifiResult takeTutorialResult(){++takes;auto result=wifiResult;wifiResult=WifiResult::None;return result;}
}}
void exitApp(){} void tick(uint32_t){} void onInput(int){} bool onChord(){return true;}
void draw(TFT_eSprite&){} void buildScene(){}
AppPresentation presentationPolicy(){return {};}
core::health::RuntimePolicy runtimePolicy(){return {};}
'''
sample = source[source.index('void tick(uint32_t now){'):source.index(' if(s_flow.wifiOnly && s_flow.page==Flow::kFinished)')]+'}\n'
code = code.replace('void tick(uint32_t){}',sample)
code += '\n'.join(function(name) for name in ['enterView','changed','prepareWorkflow'])
code += '\n'+screen+'\nconst scene::Screen* const kScreens[]={&kScreen};\n'+descriptor
code += r'''
void activate(){app.currentScreen=app.initialScreen;app.onEnter();app.currentScreen->onEnter();}
void resume(){app.onResume();app.currentScreen->onEnter();}
int main(){
 s_flow.page=5;s_controls.reset(5);hal::input::cDown=true;tick(0);tick(1500);
 assert(s_controls.held&&!s_controls.success&&services::vibration::ticks==0);
 hal::input::cDown=false;tick(1600);tick(1700);
 assert(s_controls.success&&!s_controls.held&&services::vibration::ticks==1);
 s_flow.page=Flow::kPowerHome;hal::input::cDown=true;now=2000;tick(now);assert(s_flow.page==Flow::kPowerHeld);
 now=3999;hal::input::cDown=false;tick(now);assert(s_flow.page==Flow::kPowerHome&&services::slept==0);
 hal::input::cDown=true;now=4000;tick(now);hal::input::cDown=false;now=6000;tick(now);assert(s_flow.page==Flow::kPowerReturn);
 now=6699;tick(now);assert(services::slept==0);
 services::onboarding_progress::writeOk=false;now=6700;tick(now);assert(services::slept==0&&s_flow.page==Flow::kPowerHome);
 services::onboarding_progress::writeOk=true;
 s_flow.page=Flow::kPowerReturn;s_started=now-700;tick(now);assert(services::slept==1&&!s_bootChecked&&services::onboarding_progress::checkpoint==165);
 services::woke=false;s_flow.page=Flow::kPowerReturn;tick(now);assert(services::slept==2&&services::onboarding_progress::checkpoint==160);
 s_flow.reset();saves=0;
 assert(app.onEnter&&app.onResume&&app.initialScreen->onEnter);
 activate();assert(s_active&&loads==1&&saves==1&&s_flow.page==0&&savedPage==0);
 assert(!s_frozen&&s_dirty&&s_lastDraw==0&&s_started==now);
 // Boot offer has already loaded a checkpoint; activation must retain it.
 for(unsigned page=0;page<=49;++page){
  if(page==12||page==19||page==30)continue;
  s_flow.page=page;const auto before=loads;activate();
  assert(loads==before&&s_flow.page==page&&savedPage==page);
 }
 // A presentation-only re-entry must not consume workflow results or save.
 for(unsigned page=0;page<=49;++page){
  s_flow.page=page;s_flow.practiced=true;wifiResult=WifiResult::Joined;
  const auto oldSaves=saves,oldTakes=takes,oldLoads=loads,oldPhotos=photoTakes;
  app.currentScreen->onEnter();
  assert(s_flow.page==page&&s_flow.practiced&&saves==oldSaves&&takes==oldTakes&&loads==oldLoads);
  assert(photoTakes==oldPhotos&&!s_reviewCached);
 }
 const WifiResult results[]={WifiResult::None,WifiResult::Back,WifiResult::Skipped,WifiResult::Failed,WifiResult::Joined};
 const unsigned pages[]={41,41,41,41,120};
 for(unsigned i=0;i<5;++i){
  s_flow.page=12;wifiResult=results[i];const auto before=takes;resume();
  assert(s_flow.page==pages[i]&&savedPage==pages[i]&&takes==before+1);
  resume();assert(takes==before+1); // A subsequent overlay return cannot consume twice.
 }
 for(bool practiced:{false,true}){
  s_flow.page=19;s_flow.practiced=practiced;resume();
  assert(s_flow.page==(practiced?122u:18u)&&savedPage==s_flow.page);
 }
 s_flow.page=19;s_flow.account=true;s_flow.connected=true;s_flow.practiced=true;resume();assert(s_flow.page==25);
 s_flow.account=false;s_flow.connected=false;
 for(bool captured:{false,true}) {
  s_flow.page=30;s_photoQueued=true;photoResult={};const auto releases=s_photoTransport.releases;
  if(captured){photoResult.sequence=42;std::strcpy(photoResult.path,"/photos/test-fixture.jpg");}
  const auto before=photoTakes;resume();
  assert(s_flow.page==(captured?31u:40u)&&savedPage==s_flow.page&&photoTakes==before+1);
  if(captured)assert(s_photo.sequence==42&&s_photo.valid()&&!s_photoQueued);
  assert(s_photoTransport.releases==releases+(captured?0:1));
  resume();assert(photoTakes==before+1);
 }
 s_phoneLessons=true;s_flow.page=Flow::kInterest;changed();assert(s_phoneLessons&&s_flow.page==Flow::kHome);
 // Phone-led home lessons order: 36 -> 50 (home) -> 51 (open_menu) -> 52 (menu_back).
 assert(!s_flow.turn(1)&&s_flow.page==Flow::kHome);
 assert(s_flow.input(apps::onboarding::Input::A)&&s_flow.page==Flow::kOpenMenu);
 assert(!s_flow.input(apps::onboarding::Input::A)&&!s_flow.input(apps::onboarding::Input::B)&&!s_flow.input(apps::onboarding::Input::C));
 assert(s_flow.turn(1)&&s_flow.page==Flow::kMenuBack);
 const unsigned resetsBefore=s_homeMenuResets;
 changed();
 assert(s_homeMenuResets==resetsBefore+1&&s_homeMenuList.selected==0);
 // On menu_back (52), Flow::input ignores A/B/C/Rotate (only A+B chord advances).
 assert(!s_flow.input(apps::onboarding::Input::A)&&!s_flow.input(apps::onboarding::Input::B)&&!s_flow.input(apps::onboarding::Input::C)&&!s_flow.turn(1));
 // Phone-led home lessons do not hijack the non-phone route (s_phoneLessons=false).
 s_phoneLessons=false;s_flow.page=Flow::kInterest;changed();assert(s_flow.page==Flow::kInterest);
 s_phoneLessons=false;talkReady=false;
 s_phonePhoto=true;s_flow.page=30;photoResult.sequence=43;std::strcpy(photoResult.path,"/photos/phone.jpg");resume();
 assert(!s_phonePhoto&&s_flow.page==Flow::kLeap);
 // No photo (camera closed, or no SD card): the phone is told why.
 photoResult=decltype(photoResult){};
 s_phonePhoto=true;s_flow.page=30;sdMounted=false;resume();
 assert(!s_phonePhoto&&s_flow.page==Flow::kLeap&&photoFailure&&!std::strcmp(photoFailure,"sd"));
 s_phonePhoto=true;s_flow.page=30;sdMounted=true;resume();
 assert(!std::strcmp(photoFailure,"cancelled"));
 s_flow.page=7;const auto before=saves;changed();assert(saves==before+1&&savedPage==7);
}
'''
with tempfile.TemporaryDirectory() as directory:
    path=Path(directory)
    (path/'test.cpp').write_text(code)
    subprocess.run(shlex.split(os.environ.get('CXX','c++'))+['-std=c++14','-DORIGAMI_DEV_SERIAL_INPUT','-include','initializer_list',
                    '-I'+str(ROOT/'include'),
                    str(path/'test.cpp'),'-o',str(path/'test.exe')],check=True)
    subprocess.run([str(path/'test.exe')],check=True,timeout=10)
print('PASS Tutorial activation/checkpoint retention, view-only refresh, Wi-Fi/menu/Camera returns, one-shot photo handoff and workflow save')

def extract_fn(signature):
    start = source.index(signature)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

behavior_code = r'''
#include "apps/onboarding_flow.h"
#include "apps/onboarding_controls.h"
#include "services/photo_storage.h"
#include <cassert>
#include <cstring>
#include <string>
using apps::onboarding::Flow;
using apps::onboarding::Input;
namespace onboarding = apps::onboarding;
namespace ui { namespace home_lessons { constexpr int kVisibleRows = 3; } }
unsigned textRows(){ return 3; }
Flow s_flow;
apps::onboarding::Controls s_controls;
apps::onboarding::TextPlayback s_text;
enum class ExitChoice { Closed, Resume, Exit };
ExitChoice s_exitChoice = ExitChoice::Closed;
enum class PhoneRecovery { Closed, Action, Wait };
PhoneRecovery s_phoneRecovery = PhoneRecovery::Closed;
bool s_phoneCached=false, s_phoneLessons=false, s_phoneLessonsDone=false, s_phonePhoto=false, s_completed=false, s_active=true, s_dirty=false, s_reviewCached=false, s_talkPending=false, s_agentStarted=false, s_photoQueued=false;
const char* s_lastLesson = nullptr;
char s_talkReply[400] = {};
char s_photoError[80] = {};
enum class PhotoStop { None, Review, Failure, Retake };
PhotoStop s_photoStop = PhotoStop::None;
services::photos::Target s_photo;
struct HomeMenuListStub {
 int totalItems=0, visibleRows=3, selected=0, scrollFirst=0;
 void scroll(int delta){
  selected += delta;
  if(selected < 0) selected = 0;
  if(selected >= totalItems) selected = totalItems - 1;
 }
} s_homeMenuList;
bool s_homeMenuDirty=false, s_homeMenuIconDirty=false;
uint32_t s_homeMenuMotionStart=0, s_promptOpenedAt=0, s_started=100, s_usbSuccessAt=0, now=500;
uint8_t s_homeMenuMotionFrame=0;
unsigned s_backCount=0, s_changedCount=0, s_suppressedButtons=0, s_suppressedFeedback=0, s_persistedPage=999;
uint32_t millis(){ return now; }
unsigned elapsed(){ return now - s_started; }
unsigned readyAt(){ return 0; }
const char* dialogueCopy(){ return ""; }
bool g_hasApiKey = false, g_wifiConnected = false, g_setupDone = false;
namespace core { namespace secrets {
 struct BackendConfig { char apiKey[8]; };
 BackendConfig backendConfig(){ BackendConfig c{}; if(g_hasApiKey) std::strcpy(c.apiKey, "k"); return c; }
}}
namespace hal {
 namespace wifi { bool connected(){ return g_wifiConnected; } }
 namespace sd { void removeFile(const char*){} }
 namespace input {
  enum class EventType { ButtonA_Tap, ButtonB_Tap, ButtonC_Tap, ButtonA_Press, ButtonA_Release, ButtonB_Press, ButtonB_Release, ButtonC_Press, ButtonC_Release, Scroll, Chord_AB, Other };
  struct InputEvent { EventType type; int delta=0; bool rotaryUndo=false; };
  void suppressUntilButtonsReleased(){ ++s_suppressedButtons; }
 }
}
namespace services {
 namespace vibration {
  enum class Cue { Scroll, Select, Back };
  unsigned cues=0;
  void navigationFeedback(Cue){ ++cues; }
  void suppressInputFeedback(){ ++s_suppressedFeedback; }
 }
 namespace phone_link {
  const char* lastEv = nullptr;
  char lastText[400] = {};
  unsigned clearCount = 0;
  void publishInput(char, bool){}
  void publishWheel(int){}
  void publishLesson(const char* p, const char* t = nullptr){ lastEv = p; std::snprintf(lastText, sizeof(lastText), "%s", t ? t : ""); }
  void clearLesson(){ ++clearCount; lastEv = nullptr; lastText[0] = 0; }
  enum class SyncStatus { Ok, Unavailable, Failed };
  struct SyncOutcome { SyncStatus status; const char* detail; };
 }
 namespace onboarding_progress {
  struct Progress { bool completed = false; };
  Progress load(){ return {g_setupDone}; }
  bool save(unsigned p, bool, unsigned, bool, bool, bool, bool){ s_persistedPage = p; return true; }
 }
 namespace uploads { struct Q { void watchDelivery(const char*){} }; Q& queue(){ static Q q; return q; } }
 namespace photos { bool enqueue(const services::photos::Target&){ return true; } }
 namespace video_upload_accounts { bool identityKnown(){ return true; } }
 namespace agent_transport { bool relay = false; bool relayAvailable(){ return relay; } }
}
namespace core { namespace time { bool isSynced(){ return true; } } }
namespace ui {
 namespace onboarding_intro { unsigned lineCount(const char*){ return 1; } }
 void setNativeFrameOverlay(void(*)(uint16_t*)){}
}
namespace widgets { namespace storage { void abandon(uint32_t){} } }
static uint32_t s_catalogJob = 0;
struct Catalog { ~Catalog(){} } *s_apps = nullptr;
static void heap_caps_free(void*){}
struct TransportStub { void release(){} } s_photoTransport;
struct MotionStub { void close(){} } s_motion;
struct SpriteStub { void deleteSprite(){} } s_navHint;
static int s_hintStyle = -1;
struct App {};
App app;
namespace apps {
 namespace menu { App app; int mainEntryCount(){ return 8; } }
 namespace cine_camera { App app; }
 namespace wifi_setup { void beginTutorial(bool = false){} }
 namespace agent {
  App app;
  enum class Stage { Eyes, Recording, Thinking, Reply, Error };
  Stage stage = Stage::Eyes;
  bool onboardingTalk = false;
  char replyText[400] = {};
  unsigned returnHomeCalls = 0;
  bool isRecording(){ return stage == Stage::Recording; }
  bool isSending(){ return stage == Stage::Thinking; }
  bool isShowingError(){ return stage == Stage::Error; }
  bool isOnReplyScreen(){ return stage == Stage::Reply; }
  bool isAtHomescreen(){ return stage == Stage::Eyes; }
  void setOnboardingTalkMode(bool enabled){ onboardingTalk = enabled; }
  void returnToHomescreen(){ ++returnHomeCalls; stage = Stage::Eyes; }
  size_t copyReplyText(char* out, size_t cap){
   if(!out || !cap) return 0;
   if(stage != Stage::Reply){ out[0] = 0; return 0; }
   std::snprintf(out, cap, "%s", replyText);
   return std::strlen(out);
  }
 }
}
void exitApp();
struct NavHandler {
 App* stack[4] = {&apps::agent::app};
 int sz = 2;
 NavHandler(){ stack[1] = &app; }
 static NavHandler& instance(){ static NavHandler n; return n; }
 int depth() const { return sz; }
 App* top() const { return stack[sz - 1]; }
 bool systemScreenActive() const { return false; }
 void pop(){ if(sz > 1){ App* old = stack[--sz]; if(old == &app) exitApp(); } }
 void popToRoot(){ while(sz > 1) pop(); }
 void push(App* a){ if(sz < 4) stack[sz++] = a; }
 void dispatch(hal::input::InputEvent ev){
  if(ev.type == hal::input::EventType::Chord_AB) apps::agent::stage = apps::agent::Stage::Recording;
 }
 void setWorkflowPolicy(std::initializer_list<bool>){}
};
bool isActive(){ return s_active && NavHandler::instance().top() == &app; }
struct SerialStub { void println(const char*){} } Serial;
void stopSpeech(){} void releaseDialogue(){} void finish(){}
bool releasePhotoQueue(){ return true; }
void describePhotoError(const char*){}
bool phoneLinkedAndWifi(){ return g_hasApiKey && g_wifiConnected; }
bool phoneFinish(){ return true; }
bool phonePhoto(){ return true; }
bool phoneSetupDone(){ return g_setupDone; }
void showLanded(){ s_flow.setPage(Flow::kLeap); }
void resetHomeMenu(){ s_homeMenuList.totalItems=8; s_homeMenuList.selected=0; s_homeMenuList.scrollFirst=0; s_homeMenuDirty=true; }
bool s_bootChecked = true;
bool load(){ return true; }
namespace services { void notifyUserActivity(){} }
''' + extract_fn('const char* lessonName(unsigned p){') + '\n' \
  + extract_fn('unsigned pageForLessonName(const char* name){') + '\n' \
  + extract_fn('void publishLessonName(const char* name,const char* text=nullptr){') + '\n' \
  + extract_fn('void publishLessonPage(){') + '\n' \
  + extract_fn('bool phoneCanTalk(){') + '\n' \
  + extract_fn('void publishTalkPhase(){') + '\n' \
  + extract_fn('void save(){') + '\n' \
  + extract_fn('void exitApp(){') + '\n' \
  + 'void changed(){ if(s_phoneLessons && s_flow.page==Flow::kInterest) s_flow.setPage(Flow::kHome); if(s_flow.page==Flow::kMenuBack) resetHomeMenu(); publishLessonPage(); s_started=millis(); ++s_changedCount; save(); }\n' \
  + extract_fn('void onInput(hal::input::InputEvent ev){') + '\n' \
  + extract_fn('bool onChord(){') + '\n' \
  + extract_fn('static bool phoneTarget(){') + '\n' \
  + extract_fn('static bool phoneLessonsAt(const char* resumeLesson){') + '\n' \
  + extract_fn('const char* phoneLesson(){') + '\n' \
  + extract_fn('static bool unwindToTutorial(bool keepPhoto){') + '\n' \
  + extract_fn('services::phone_link::SyncOutcome phoneSync(const char* phase,bool completed,const char* lesson){') + '\n' \
  + 'void serviceTalkReturn(){ auto& nav=NavHandler::instance(); ' \
  + source[source.index('if(s_talkPending){'):source.index('if(s_bootChecked||nav.depth()!=1')].strip() + '\n}\n' + r'''
int main(){
 using ET = hal::input::EventType;
 // 1. Order 36 -> 50 -> 51 -> 52 -> 25 with account + Wi-Fi.
 g_hasApiKey = true; g_wifiConnected = true;
 s_phoneLessons = true; s_phoneLessonsDone = false; s_flow.setPage(Flow::kSelect); s_flow.selection = 1;
 onInput({ET::ButtonC_Tap});
 assert(s_flow.page == Flow::kHome && !std::strcmp(phoneLesson(), "home"));
 assert(s_persistedPage == 0); // Phone lessons persist page 0 so restart never strands on 50..52.

 // Page 50 (home): wheel ignored, A+B ignored, A/B/C each advance to 51.
 onInput({ET::Scroll, 1}); assert(s_flow.page == Flow::kHome);
 assert(onChord() && s_flow.page == Flow::kHome);
 for(ET btn : {ET::ButtonA_Tap, ET::ButtonB_Tap, ET::ButtonC_Tap}){
  s_flow.setPage(Flow::kHome);
  onInput({btn});
  assert(s_flow.page == Flow::kOpenMenu && !std::strcmp(phoneLesson(), "open_menu"));
 }

 // Page 51 (open_menu): A/B/C/A+B ignored, wheel +1 or -1 advances to 52.
 for(ET btn : {ET::ButtonA_Tap, ET::ButtonB_Tap, ET::ButtonC_Tap}){
  onInput({btn}); assert(s_flow.page == Flow::kOpenMenu);
 }
 assert(onChord() && s_flow.page == Flow::kOpenMenu);
 onInput({ET::Scroll, -1});
 assert(s_flow.page == Flow::kMenuBack && !std::strcmp(phoneLesson(), "menu_back") && s_homeMenuList.selected == 0);

 // Page 52 (menu_back): wheel scrolls entire menu without resetting s_started; A/B/C ignored.
 const uint32_t startedAt = s_started;
 const unsigned changesBefore = s_changedCount;
 now = 900;
 for(int i = 0; i < 10; ++i) onInput({ET::Scroll, 1});
 assert(s_flow.page == Flow::kMenuBack && s_homeMenuList.selected == 7 && s_flow.selection == 7);
 assert(s_started == startedAt && s_changedCount == changesBefore); // Text fade never restarted.
 for(ET btn : {ET::ButtonA_Tap, ET::ButtonB_Tap, ET::ButtonC_Tap}){
  onInput({btn}); assert(s_flow.page == Flow::kMenuBack && s_homeMenuList.selected == 7);
 }
 onInput({ET::Scroll, -1}); assert(s_homeMenuList.selected == 6);

 // Page 52 A+B with account + Wi-Fi -> suppresses buttons and moves to page 25 (talk).
 const unsigned supBefore = s_suppressedButtons;
 assert(onChord());
 assert(s_suppressedButtons == supBefore + 1);
 assert(s_flow.page == 25 && s_phoneLessons && !std::strcmp(phoneLesson(), "talk"));

 // Phone-led page 25 ignores A tap (never drops to legacy page 18).
 onInput({ET::ButtonA_Tap});
 assert(s_flow.page == 25);

 // Talk handoff regression: A+B on page 25 runs nav.popToRoot() -> exitApp(),
 // yet MUST preserve s_phoneLessons, enable onboardingTalk, report listening/reply,
 // ignore reconnect setup.sync(controls, talk), and emit done when A exits Reply.
 assert(onChord());
 assert(s_active && s_phoneLessons && s_talkPending && s_agentStarted);
 assert(apps::agent::onboardingTalk);
 assert(!std::strcmp(phoneLesson(), "listening"));
 assert(services::phone_link::lastEv && !std::strcmp(services::phone_link::lastEv, "listening"));

 // Transition to Thinking -> Reply; reconnect setup.sync must NOT kill AgentApp.
 apps::agent::stage = apps::agent::Stage::Thinking;
 serviceTalkReturn();
 assert(!std::strcmp(phoneLesson(), "thinking"));
 std::snprintf(apps::agent::replyText, sizeof(apps::agent::replyText), "76 hot dogs in 10 minutes");
 apps::agent::stage = apps::agent::Stage::Reply;
 serviceTalkReturn();
 assert(!std::strcmp(phoneLesson(), "reply"));
 assert(!std::strcmp(services::phone_link::lastText, "76 hot dogs in 10 minutes"));
 const unsigned returnCallsBefore = apps::agent::returnHomeCalls;
 auto syncRes = phoneSync("controls", false, "talk");
 assert(syncRes.status == services::phone_link::SyncStatus::Ok);
 assert(s_talkPending && apps::agent::stage == apps::agent::Stage::Reply);
 assert(apps::agent::returnHomeCalls == returnCallsBefore);
 assert(NavHandler::instance().top() == &apps::agent::app);

 // Pressing A on AgentApp reply returns to Stage::Eyes -> finishes lessons with done + reply text.
 apps::agent::stage = apps::agent::Stage::Eyes;
 serviceTalkReturn();
 assert(!s_talkPending && !s_phoneLessons && s_phoneLessonsDone);
 assert(!apps::agent::onboardingTalk);
 assert(NavHandler::instance().top() == &app && s_flow.page == Flow::kLeap);
 assert(!std::strcmp(phoneLesson(), "done"));
 assert(services::phone_link::lastEv && !std::strcmp(services::phone_link::lastEv, "done"));
 assert(!std::strcmp(services::phone_link::lastText, "76 hot dogs in 10 minutes"));

 // Talk error + A: also completes lessons (with empty reply) without unwinding on reconnect.
 s_phoneLessons = true; s_phoneLessonsDone = false; s_flow.setPage(25); s_lastLesson = "talk";
 assert(onChord());
 apps::agent::stage = apps::agent::Stage::Error;
 serviceTalkReturn();
 assert(!std::strcmp(phoneLesson(), "talk_error"));
 assert(phoneSync("controls", false, "talk").status == services::phone_link::SyncStatus::Ok);
 assert(s_talkPending && apps::agent::stage == apps::agent::Stage::Error);
 apps::agent::stage = apps::agent::Stage::Eyes;
 serviceTalkReturn();
 assert(!s_talkPending && !s_phoneLessons && s_phoneLessonsDone && s_flow.page == Flow::kLeap);
 assert(!std::strcmp(phoneLesson(), "done") && services::phone_link::lastText[0] == 0);

 // Silent/cancelled release (Eyes directly from listening): returns cleanly to page 25 (talk).
 s_phoneLessons = true; s_phoneLessonsDone = false; s_flow.setPage(25); s_lastLesson = "talk";
 assert(onChord());
 apps::agent::stage = apps::agent::Stage::Eyes;
 serviceTalkReturn();
 assert(!s_talkPending && s_phoneLessons && !s_phoneLessonsDone);
 assert(NavHandler::instance().top() == &app && s_flow.page == 25);
 assert(!std::strcmp(phoneLesson(), "talk"));

 // No-account exit from menu_back -> done + kLeap.
 g_hasApiKey = false; g_wifiConnected = true;
 s_phoneLessons = true; s_phoneLessonsDone = false; s_flow.setPage(Flow::kMenuBack); s_lastLesson = "menu_back";
 assert(onChord());
 assert(!s_phoneLessons && s_phoneLessonsDone && s_flow.page == Flow::kLeap);
 assert(!std::strcmp(phoneLesson(), "done") && !std::strcmp(services::phone_link::lastEv, "done"));

 // No-Wi-Fi and no-relay exit from menu_back -> done + kLeap.
 g_hasApiKey = true; g_wifiConnected = false; services::agent_transport::relay = false;
 s_phoneLessons = true; s_phoneLessonsDone = false; s_flow.setPage(Flow::kMenuBack); s_lastLesson = "menu_back";
 assert(onChord());
 assert(!s_phoneLessons && s_phoneLessonsDone && s_flow.page == Flow::kLeap);
 assert(!std::strcmp(phoneLesson(), "done") && !std::strcmp(services::phone_link::lastEv, "done"));

 // Wi-Fi parked but BLE phone relay available -> menu_back enters page 25 (talk).
 g_hasApiKey = true; g_wifiConnected = false; services::agent_transport::relay = true;
 s_phoneLessons = true; s_phoneLessonsDone = false; s_flow.setPage(Flow::kMenuBack); s_lastLesson = "menu_back";
 assert(onChord());
 assert(s_phoneLessons && !s_phoneLessonsDone && s_flow.page == 25);
 assert(!std::strcmp(phoneLesson(), "talk"));
 services::agent_transport::relay = false;

 // Restart state (s_phoneLessons=false, s_phoneLessonsDone=false, page=0) reports lesson="none".
 s_phoneLessons = false; s_phoneLessonsDone = false; s_flow.setPage(0);
 assert(!std::strcmp(phoneLesson(), "none"));
}
'''
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    (path/'behavior.cpp').write_text(behavior_code)
    subprocess.run(shlex.split(os.environ.get('CXX','c++'))+['-std=c++17','-include','initializer_list',
                    '-I'+str(ROOT/'include'), str(path/'behavior.cpp'),'-o',str(path/'behavior.exe')],check=True)
    subprocess.run([str(path/'behavior.exe')],check=True,timeout=10)
print('PASS Home lessons order 36->50->51->52->25, talk handoff across exitApp/reconnect/reply/error/cancel, menu_back scroll/C-ignored/no-fade-reset, no-account/no-Wi-Fi exits, restart lesson=none')
