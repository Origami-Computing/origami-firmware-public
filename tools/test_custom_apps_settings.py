"""Run the production app-management workflow with controlled storage completions."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
 p=Path(directory)
 for name in ['Arduino.h','assets/menu_icons.h','config/ui_theme.h','hal/hal_display.h','hal/hal_input.h','nav_handler.h','scene/screen.h','ui/list_view.h','ui/menu_confirm.h','ui/menu_list.h','ui/menu_icon_colors.h','ui/nav_controls.h','ui/scene.h','esp_heap_caps.h']:
  f=p/name;f.parent.mkdir(parents=True,exist_ok=True);f.write_text('#pragma once\n')
 (p/'test.cpp').write_text(r'''
#include "app.h"
#include "widgets/storage.h"
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <string>
uint32_t millis(){return 0;}
constexpr uint16_t kUiBg=0,kUiFg=1,kUiMuted=2,kUiSelBg=3,kUiSelFg=4;
namespace assets {namespace menu_icons {static const uint8_t kStub[1]={};const uint8_t* const kPong=kStub,* const kTennis=kStub,* const kBowling=kStub,* const kGolf=kStub,* const kBlocks=kStub,* const kDinosaur=kStub,* const kJump=kStub,* const kBird=kStub,* const kGames=kStub,* const kCode=kStub,* const kSdCard=kStub;}}
bool noMemory=false;int allocations=0;
constexpr int MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
void* heap_caps_malloc(size_t n,int){if(noMemory)return nullptr;++allocations;return malloc(n);}
void heap_caps_free(void* p){if(p)--allocations;free(p);}
class TFT_eSprite{};
namespace hal {namespace input {enum class EventType{Enter,Back,Scroll};struct InputEvent{EventType type;int delta=0;};}namespace display {void markAllDirty(){}void markDirtyRect(int,int,int,int){}}}
namespace ui {
struct Rect{int x,y,w,h;};struct ListItem{const char* label="";int fg=0;bool opensScreen=false;const uint8_t* icon=nullptr;uint8_t iconSize=0;uint16_t spinColor=0;};
namespace menu_icon_colors {inline uint16_t spinColor(const uint8_t* icon){return icon?1:0;}}
namespace scene {enum class TextAlign{TopCenter};struct Scene {std::string message;void clear(){message.clear();}void addRect(const char*,Rect,int){}void addLabel(const char* id,Rect,const char* t,int,int,int,TextAlign){if(!strcmp(id,"apps.message"))message=t;}void render(TFT_eSprite&,int,int){}};Scene& scratchScene(){static Scene s;return s;}}
struct ListView{int selected=0,scrollFirst=0,totalItems=0,visibleRows=4;void clampScroll(){if(selected>=totalItems)selected=totalItems?totalItems-1:0;}void scroll(int n){selected+=n;if(selected<0)selected=0;clampScroll();}void buildScene(scene::Scene&,int,int,int,int,ListItem(*fn)(int,void*),void* c,int,int,int,int,int){for(int i=0;i<totalItems;++i){assert(fn(i,c).label);assert(!fn(i,c).icon||fn(i,c).spinColor);}}};
namespace menu_list {struct Band{int y0=0,y1=0;explicit operator bool()const{return false;}};struct State{template<class F>Band draw(TFT_eSprite&,const ListView&,F,uint32_t,bool){return {};}};}
namespace menu_confirm {struct Row{static Row info(const char*,const char*){return {};}};using Rows=Row[4];void fitValue(char*,size_t){}void twoChoice(Rows&,const Row&,const Row&,const char*,const char*,int){}void buildScene(scene::Scene&,const char*,int16_t,int16_t,const Rows&){}void draw(TFT_eSprite&,const Rows&){}}
namespace nav {bool isBackTap(hal::input::InputEvent e){return e.type==hal::input::EventType::Back;}bool isEnterTap(hal::input::InputEvent e){return e.type==hal::input::EventType::Enter;}}
}
namespace scene {struct Screen{const char* name;void(*enter)();void(*exit)();void(*tick)(uint32_t);void(*input)(hal::input::InputEvent);bool(*chord)();void(*draw)(TFT_eSprite&);const char* id;void(*build)(ui::scene::Scene&,int16_t,int16_t);};}
struct NavHandler{static NavHandler& instance(){static NavHandler n;return n;}void runtimePolicyChanged(){}void pop(){}};
namespace services {namespace custom_apps {const char* resultName(Result){return "storage error";}}}
namespace widgets {namespace storage {
Catalog fixture;Identity removed;Operation last;unsigned next=0,abandoned=0,removes=0;bool busy=false,ready=false;Result result=Result::Ok;
uint32_t request(Operation op,const Identity& id,const uint8_t*,size_t,const char*,const char*){if(busy)return 0;last=op;if(op==Operation::Remove){removed=id;++removes;}return ++next;}
bool take(uint32_t,Result& r,Package*,Catalog* c,Identity*){if(!ready)return false;ready=false;r=result;if(c)*c=fixture;return true;}
void abandon(uint32_t id){abandoned=id;}
}}
'''+'\n#include "'+str(ROOT/'src/apps/custom_apps_settings_app.cpp')+'"\n'+r'''
int main(){using namespace apps::custom_apps_settings;using E=hal::input::EventType;
 noMemory=true;app.onEnter();assert(mode==Mode::Error&&!job);noMemory=false;
 jobs::busy=true;input({E::Enter});assert(mode==Mode::Error&&!job);jobs::busy=false;input({E::Enter});assert(mode==Mode::Loading&&job);
 jobs::fixture.count=3;strcpy(jobs::fixture.entries[0].name,"Lua counter");strcpy(jobs::fixture.entries[0].identity.id,"counter");
 strcpy(jobs::fixture.entries[1].name,"Pong");strcpy(jobs::fixture.entries[1].identity.id,"pong");jobs::fixture.entries[1].native=true;
 jobs::fixture.entries[2].identity.legacy=true;
 jobs::ready=true;tick(1);assert(mode==Mode::List&&catalog->count==2);
 input({E::Enter});assert(mode==Mode::Confirm&&actions.selected==0);input({E::Enter});assert(mode==Mode::List&&!jobs::removes);
 input({E::Scroll,1});input({E::Enter});app.onCover();assert(mode==Mode::List&&!jobs::removes);
 input({E::Enter});input({E::Back});assert(mode==Mode::List&&!jobs::removes);
 input({E::Enter});input({E::Scroll,1});input({E::Enter});assert(mode==Mode::Deleting&&jobs::removes==1&&!strcmp(jobs::removed.id,"pong"));
 jobs::ready=true;tick(2);assert(mode==Mode::Loading);jobs::fixture.count=0;jobs::ready=true;tick(3);assert(mode==Mode::List&&catalog->count==0);
 ui::scene::Scene s;build(s,280,240);assert(s.message=="No installed apps");
 input({E::Enter});assert(!job&&jobs::removes==1);app.onExit();assert(!allocations&&!catalog);
 app.onEnter();unsigned pending=job;app.onExit();assert(jobs::abandoned==pending&&!allocations);
 app.onEnter();jobs::result=custom::Result::Io;jobs::ready=true;tick(4);assert(mode==Mode::Error&&!job);app.onExit();assert(!allocations);
 puts("PASS manage apps: allocation/busy failures, Lua/native list, confirmation, cover/Back, delete, empty state, errors and exit cleanup");
}
''')
 subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(p),'-I'+str(ROOT/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
