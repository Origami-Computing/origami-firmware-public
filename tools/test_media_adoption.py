"""Compile the real adoption bottom sheet (src/apps/media_adoption_app.cpp) with
controlled navigation, input, discovery and account owners, and paint it with the
real proportional font and rounded fill onto a fake canvas.

Spec: docs/architecture/media-sync-ownership.md (one-time prompt, copy, Home only,
after a full scan, Back is not a decision, Settings re-offer includes declined)."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    def put(name, s):
        f = p / name; f.parent.mkdir(parents=True, exist_ok=True); f.write_text(s)
    put('Arduino.h', '#pragma once\n#include <cstdint>\nextern uint32_t nowMs;inline uint32_t millis(){return nowMs;}\n')
    put('app.h', '''#pragma once
#include <stdint.h>
#include <vector>
class TFT_eSprite {public:std::vector<uint16_t> px=std::vector<uint16_t>(280*240,0x1234);int width(){return 280;}int height(){return 240;}
 void fillRect(int x,int y,int w,int h,uint16_t c){for(int j=y;j<y+h;++j)for(int i=x;i<x+w;++i)if(i>=0&&i<280&&j>=0&&j<240)px[j*280+i]=c;}
 uint16_t at(int x,int y)const{return px[y*280+x];}void* getPointer(){return px.data();}};
namespace scene {struct Screen;}
struct App {const scene::Screen* initialScreen;void (*onEnter)();void (*onExit)();};
#define SCENE_APP_CATALOG_LIFECYCLE(NAME,ID,SCREEN,ENTER,EXIT,SOURCE,SCREENS) {SCREEN,ENTER,EXIT}
''')
    put('services.h', '#pragma once\n#include <cstdint>\nextern uint32_t nowMs;namespace services {extern int activity;extern uint32_t lastActivity;inline void notifyUserActivity(){++activity;lastActivity=nowMs;}inline uint32_t lastActivityMs(){return lastActivity;}}\n')
    put('hal/hal_input.h', '''#pragma once
namespace hal {namespace input {enum class EventType {Scroll,ButtonA_Tap,ButtonA_Press,ButtonB_Tap,ButtonC_Tap,ButtonC_Press};struct InputEvent {EventType type;int delta=0;};}}
''')
    put('ui/nav_controls.h', '''#pragma once
#include "hal/hal_input.h"
namespace ui {namespace nav {inline bool isBackTap(hal::input::InputEvent e){return e.type==hal::input::EventType::ButtonA_Tap;}
inline bool isEnterTap(hal::input::InputEvent e){return e.type==hal::input::EventType::ButtonC_Tap;}}}
''')
    put('scene/screen.h', '''#pragma once
#include "app.h"
#include "hal/hal_input.h"
namespace ui {namespace scene {class Scene;}}
namespace scene {struct Screen {const char* name;void(*onEnter)();void(*onExit)();void(*onTick)(uint32_t);void(*onInput)(hal::input::InputEvent);bool(*onChord)();void(*onDraw)(TFT_eSprite&);const char* id;void(*build)(ui::scene::Scene&,int16_t,int16_t);};}
''')
    put('ui/scene.h', '''#pragma once
#include "app.h"
#include <cassert>
#include <string>
#include <map>
namespace ui {namespace scene {enum class TextAlign{MiddleCenter};struct Bounds {int16_t x,y,w,h;};
class Scene {public:std::map<std::string,std::string> text;void clear(){text.clear();}void addRect(const char*,Bounds b,int,int,int){assert(b.x>=0&&b.y>=0&&b.x+b.w<=280&&b.y+b.h<=240);}
 void addLabel(const char* id,Bounds b,const char* s,int,int,int,TextAlign,int){assert(b.x>=0&&b.y>=0&&b.x+b.w<=280&&b.y+b.h<=240);text[id]=s;}};}}
''')
    put('nav_handler.h', '''#pragma once
#include "app.h"
struct NavHandler {int level=1,pushes=0,pops=0;bool system=false;App* top=nullptr;static NavHandler& instance(){static NavHandler n;return n;}
 int depth(){return level;}bool systemScreenActive(){return system;}void push(App*a){++pushes;++level;top=a;a->onEnter();}void pop(){++pops;--level;if(top&&top->onExit)top->onExit();top=nullptr;}};
''')
    put('apps/agent_app.h', '#pragma once\nnamespace apps {namespace agent {extern bool home;inline bool isAtHomescreen(){return home;}}}\n')
    put('services/automation.h', '#pragma once\nnamespace services {namespace automation {extern bool alert;inline bool wantsInputCapture(){return alert;}}}\n')
    put('services/uploads.h', '#pragma once\nnamespace services {namespace uploads {extern bool linked;inline bool accountLinked(){return linked;}}}\n')
    put('services/account_info.h', '#pragma once\nnamespace services {namespace account_info {struct Snapshot {char name[96];};extern Snapshot current;inline Snapshot snapshot(){return current;}}}\n')
    put('services/photo_upload_backlog.h', '''#pragma once
#include <cstdint>
namespace services {namespace photo_upload_backlog {struct Adoption {uint32_t foreign=0,declined=0,scans=0;};
extern Adoption found;extern bool pending;extern int requests;extern bool lastYes,lastInclude;
inline Adoption adoption(){return found;}inline bool adoptionPending(){return pending;}
inline void requestAdoption(bool yes,bool include){++requests;lastYes=yes;lastInclude=include;pending=true;}}}
''')
    put('hal/hal_display.h', '#pragma once\n#include "app.h"\n#include <map>\n#include <utility>\nnamespace hal {namespace display {extern TFT_eSprite frame;extern int dirty;extern std::map<int,std::pair<int,int>> bands;constexpr int kDirtyBandHeight=8;inline TFT_eSprite& canvas(){return frame;}inline void markDirtyRect(int,int,int,int){++dirty;}\ninline bool dirtyBand(int b,int& l,int& r){auto i=bands.find(b);if(i==bands.end())return false;l=i->second.first;r=i->second.second;return true;}}}\n')
    put('ui/home_eyes.h', '#pragma once\nnamespace ui {namespace home_eyes {extern int invalidations,floor;inline void invalidatePaint(){++invalidations;}inline void setPaintFloor(int y){floor=y;}}}\n')
    put('config/ui_theme.h', '#pragma once\n#include <cstdint>\nconstexpr uint16_t kUiFg=0x0000,kUiBg=0xFFFF,kUiSelBg=0x0000,kUiSelFg=0xFFFF;\n')
    put('sfx/sfx_lib.h', '#pragma once\n')
    put('sfx/sfx.h', '#pragma once\nnamespace sfx {constexpr int kSfxAlarmSave=1,kSfxAlarmNavigate=2;extern int plays;inline void play(int){++plays;}}\n')
    put('main.cpp', r'''
#include "Arduino.h"
#include "services.h"
#include "apps/agent_app.h"
#include "services/automation.h"
#include "services/uploads.h"
#include "services/account_info.h"
#include "services/photo_upload_backlog.h"
#include "sfx/sfx.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "ui/scene.h"
#include <cassert>
#include <cstring>
#include <cstdio>
uint32_t nowMs=1000;
namespace apps {namespace agent {bool home=true;}}
namespace sfx {int plays=0;}
namespace hal {namespace display {TFT_eSprite frame;int dirty=0;std::map<int,std::pair<int,int>> bands;}}
namespace ui {namespace home_eyes {int invalidations=0,floor=0;}}
namespace services {int activity=0;uint32_t lastActivity=0;namespace automation {bool alert=false;}namespace uploads {bool linked=true;}
namespace account_info {Snapshot current={"Alex"};}
namespace photo_upload_backlog {Adoption found;bool pending=false;int requests=0;bool lastYes=false,lastInclude=false;}}
#include "SOURCE"
using E=hal::input::EventType;namespace pb=services::photo_upload_backlog;namespace view=apps::media_adoption;
void tap(E t,int delta=0){view::screen.onInput({t,delta});}
std::map<std::string,std::string> labels(){ui::scene::Scene s;view::screen.build(s,280,240);return s.text;}
int main(){
 auto& nav=NavHandler::instance();
 const uint16_t SHEET=0xD69A;  // darker than Home's white (owner request 2026-12-02; was 0xEF5D)
 // Never offered: no complete scan, nothing foreign, signed out, off Home, over system/alerts, answer pending.
 view::serviceOffer();assert(!view::homeSheetOpen());
 pb::found={24,0,0};view::serviceOffer();assert(!view::homeSheetOpen());              // scan not complete yet
 pb::found={0,3,1};view::serviceOffer();assert(!view::homeSheetOpen());               // only declined: not offered again
 pb::found={24,0,1};services::uploads::linked=false;view::serviceOffer();assert(!view::homeSheetOpen());services::uploads::linked=true;
 nav.system=true;view::serviceOffer();assert(!view::homeSheetOpen());nav.system=false;
 apps::agent::home=false;view::serviceOffer();assert(!view::homeSheetOpen());apps::agent::home=true;
 services::automation::alert=true;view::serviceOffer();assert(!view::homeSheetOpen());services::automation::alert=false;
 pb::pending=true;view::serviceOffer();assert(!view::homeSheetOpen());pb::pending=false;
 // Closed sheet: Home keeps its input and paints nothing extra.
 {TFT_eSprite c;view::drawOverHome(c);assert(c.at(140,200)==0x1234);assert(!view::homeInput({E::Scroll,1}));}
 // Offered at idle Home, drawn by Home itself (no screen pushed: the eyes keep animating
 // above it instead of freezing in whatever pose they had). Copy as specified.
 view::serviceOffer();assert(view::homeSheetOpen()&&nav.pushes==0&&nav.level==1&&services::activity==1);
 assert(ui::home_eyes::floor==140);                                             // open eyes stop at the sheet's edge
 auto t=labels();
 assert(t["adoption.line1"]=="24 files found captured"&&t["adoption.line2"]=="by another account."&&t["adoption.line3"]=="Sync these files to Alex?");
 assert(t["adoption.yes"]=="Yes, sync"&&t["adoption.no"]=="No");
 // Painted over Home on EVERY frame: the eyes and Home's hint repaint their own rows
 // each frame and must never show through. Rows above the sheet are Home's. Frame 2+
 // comes from the cached sheet (drawing it costs ~7 ms on device), byte-identical.
 std::vector<uint16_t> first;
 TFT_eSprite canvas;  // the framebuffer persists between frames
 for(int frame=0;frame<2;++frame){
  view::drawOverHome(canvas);
  assert(canvas.at(140,10)==0x1234&&canvas.at(140,139)==0x1234);              // Home (eyes) stays visible
  assert(canvas.at(140,144)==SHEET);                                            // darker sheet
  assert(canvas.at(30,221)==0x0000&&canvas.at(160,221)==SHEET);                 // Yes pill black, No unselected
  if(frame==0)first=canvas.px;else assert(canvas.px==first);
 }
 // Later frames restore only what the view beneath repainted (dirty 8-row bands):
 // Home's hint scribbled rows 216..223, x 40..120 and marked that band dirty; rows it
 // did not mark keep the canvas as is (already the sheet on the panel).
 {TFT_eSprite c=TFT_eSprite();c.px=first;c.fillRect(40,216,80,8,0x1111);c.fillRect(200,180,10,4,0x2222);
  hal::display::bands[27]={40,120};view::drawOverHome(c);hal::display::bands.clear();
  assert(c.at(60,220)==first[220*280+60]&&c.at(205,181)==0x2222);}
 // While open, Home's controls belong to the sheet: nothing reaches Home (camera, recorder, menu).
 assert(view::homeInput({E::ButtonB_Tap})&&view::homeInput({E::ButtonA_Press}));
 // Back is not a decision: no request; Home's rows under the sheet are restored and the
 // eyes repaint their whole rectangle. Using Home right after does not bring it back.
 hal::display::frame.fillRect(0,140,280,100,SHEET);const int inval=ui::home_eyes::invalidations;
 assert(view::homeInput({E::ButtonA_Tap}));assert(!view::homeSheetOpen()&&pb::requests==0);
 assert(hal::display::frame.at(140,200)==0xFFFF&&ui::home_eyes::invalidations==inval+1&&ui::home_eyes::floor==0);
 services::notifyUserActivity();view::serviceOffer();assert(!view::homeSheetOpen());
 // Unattended: no timer re-offer, so the device can idle and sleep.
 for(int i=0;i<30;++i){nowMs+=60*1000;view::serviceOffer();}assert(!view::homeSheetOpen()&&services::activity==2);
 // The next time the device is used after being idle (e.g. woken from sleep): offered again.
 services::notifyUserActivity();view::serviceOffer();assert(view::homeSheetOpen());
 // Unanswered for 60 s: it closes (Decision B), then the device idles and sleeps as usual.
 nowMs+=59*1000;view::serviceOffer();assert(view::homeSheetOpen());
 nowMs+=1000;view::serviceOffer();assert(!view::homeSheetOpen()&&pb::requests==0);
 for(int i=0;i<30;++i){nowMs+=60*1000;view::serviceOffer();}assert(!view::homeSheetOpen());
 services::notifyUserActivity();view::serviceOffer();assert(view::homeSheetOpen());
 // Home stops being idle Home while open (a screen pushed, an alert): closed unanswered.
 nav.level=2;view::serviceOffer();assert(!view::homeSheetOpen()&&pb::requests==0);nav.level=1;
 view::serviceOffer();assert(view::homeSheetOpen());                            // Home left and re-entered
 view::closeHomeSheet();assert(!view::homeSheetOpen()&&pb::requests==0);       // sleep: unanswered
 apps::agent::home=false;view::serviceOffer();apps::agent::home=true;view::serviceOffer();assert(view::homeSheetOpen());
 // Yes (default) applies to undecided files only.
 assert(view::homeInput({E::ButtonC_Tap}));assert(pb::requests==1&&pb::lastYes&&!pb::lastInclude&&!view::homeSheetOpen());
 view::serviceOffer();assert(!view::homeSheetOpen());                           // answer pending: not offered
 // No: turn to "No" and select.
 pb::pending=false;view::serviceOffer();assert(view::homeSheetOpen());
 view::homeInput({E::Scroll,1});{TFT_eSprite c2;view::drawOverHome(c2);assert(c2.at(160,221)==0x0000&&c2.at(30,221)==SHEET);}
 view::homeInput({E::Scroll,1});view::homeInput({E::Scroll,-1});view::homeInput({E::Scroll,1});  // no wrap
 view::homeInput({E::ButtonC_Tap});assert(pb::requests==2&&!pb::lastYes&&!pb::lastInclude);
 // Singular copy, and a long name shortened to fit.
 pb::pending=false;pb::found={1,0,2};strcpy(services::account_info::current.name,"Alexandria Montgomery-Featherstonehaugh");
 apps::agent::home=false;view::serviceOffer();apps::agent::home=true;
 view::serviceOffer();t=labels();assert(t["adoption.line1"]=="1 file found captured");
 assert(t["adoption.line3"].find("...?")!=std::string::npos&&t["adoption.line3"].rfind("Sync this file to Alexandria",0)==0);
 // Opened before the profile check finished (just signed in): the name arrives while
 // the sheet is open and the question updates. (Device: the sheet said "this account".)
 view::closeHomeSheet();strcpy(services::account_info::current.name,"Checking...");
 apps::agent::home=false;view::serviceOffer();apps::agent::home=true;view::serviceOffer();
 assert(labels()["adoption.line3"]=="Sync this file to this account?");
 strcpy(services::account_info::current.name,"Cole");view::serviceOffer();
 assert(labels()["adoption.line3"]=="Sync this file to Cole?");
 // Signed out while open: closes without a decision.
 services::uploads::linked=false;view::serviceOffer();assert(!view::homeSheetOpen()&&pb::requests==2);services::uploads::linked=true;
 // Settings re-offer: the same sheet as its own screen over Settings (no eyes there),
 // counting declined files and applying Yes to them too.
 pb::found={2,5,3};pb::pending=false;assert(view::offerFromSettings());assert(nav.pushes==1&&!view::homeSheetOpen());
 assert(labels()["adoption.line1"]=="7 files found captured");
 {TFT_eSprite c3;view::screen.onDraw(c3);assert(c3.at(140,144)==SHEET&&c3.at(140,10)==0x1234);}
 tap(E::ButtonC_Tap);assert(pb::requests==3&&pb::lastYes&&pb::lastInclude&&nav.pops==1);
 pb::pending=false;pb::found={0,0,4};assert(!view::offerFromSettings());
 puts("ok");
}
'''.replace('SOURCE', str(ROOT / 'src/apps/media_adoption_app.cpp')))
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', '-I' + d, '-I' + str(ROOT / 'include'),
                    str(p / 'main.cpp'), '-o', str(p / 'test')], check=True)
    subprocess.run([str(p / 'test')], check=True)
# Settings > Uploads row (user copy, 2026-12-02): one fixed label; selecting it opens the
# same sheet from the latest completed scan, or a notice when nothing is found.
settings = (ROOT / 'src/apps/settings_menu_app.cpp').read_text()
assert '"Search for unsynced photos"' in settings and 'Other accounts' not in settings
assert 'smallAction?1:2' in settings and 'apps::media_adoption::offerFromSettings()' in settings and '"No unsynced photos found"' in settings
print('PASS adoption sheet: Home-only offer after a full scan, copy (plural/singular, long name), drawn by Home over its live eyes '
      '(repainted every frame, Home input routed to it, Home restored on close), darker sheet, Yes default/No, Back/60 s idle/leaving Home/sleep close '
      'not a decision (returns on use after idle or Home re-entry, never on a timer), pending answer, sign-out close, Settings re-offer as its own screen')
