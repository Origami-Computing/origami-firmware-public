#include "apps/custom_apps_settings_app.h"
#include "assets/menu_icons.h"
#include "widgets/storage.h"
#include "config/ui_theme.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "ui/list_view.h"
#include "ui/menu_confirm.h"
#include "ui/menu_list.h"
#include "ui/menu_icon_colors.h"
#include "ui/nav_controls.h"
#include "ui/scene.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <new>
#include <cstdio>
#include <cstring>

namespace apps { namespace custom_apps_settings {
namespace {
namespace jobs=widgets::storage;
namespace custom=services::custom_apps;
enum class Mode { Loading, List, Confirm, Deleting, Error };
Mode mode=Mode::Loading;
custom::Catalog* catalog=nullptr;
uint8_t* icons=nullptr;
custom::Identity selected;
char selectedName[80]{},message[80]{};
uint32_t job=0;
ui::ListView list,actions;
ui::menu_list::State listView;
bool needRedraw=true;
void show(Mode next){
 mode=next;
 needRedraw=true;
 if(next==Mode::List)listView=ui::menu_list::State{};
 NavHandler::instance().runtimePolicyChanged();
 hal::display::markAllDirty();
}
void fail(const char* text){snprintf(message,sizeof(message),"%s",text);show(Mode::Error);}
void refresh(){
 if(!catalog){
  void* memory=heap_caps_malloc(sizeof(custom::Catalog),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
  if(!memory){fail("Not enough memory. Try again");return;}
  catalog=new(memory) custom::Catalog{};
 }
 job=jobs::request(jobs::Operation::Catalog);
 if(!job){fail("Storage busy. Try again");return;}
 show(Mode::Loading);
}
void enter(){list.selected=list.scrollFirst=0;listView=ui::menu_list::State{};refresh();}
void screenEnter(){
 needRedraw=true;
 if(mode==Mode::List)listView=ui::menu_list::State{};
 hal::display::markAllDirty();
}
void exit(){
 if(job)jobs::abandon(job);
 job=0;
 heap_caps_free(icons);icons=nullptr;
 heap_caps_free(catalog);catalog=nullptr;
}
void cover(){if(mode==Mode::Confirm)show(Mode::List);}
void tick(uint32_t){
 if(!job)return;
 custom::Result result;
 if(!jobs::take(job,result,nullptr,mode==Mode::Loading?catalog:nullptr))return;
 job=0;
 if(result!=custom::Result::Ok){fail(custom::resultName(result));return;}
 if(mode==Mode::Deleting){refresh();return;}
 // Legacy SD scripts are read-only through the persistent package owner.
 size_t kept=0;
 for(size_t i=0;i<catalog->count;++i)if(!catalog->entries[i].identity.legacy)catalog->entries[kept++]=catalog->entries[i];
 catalog->count=kept;
 bool needsIcons=false;
 for(size_t i=0;i<kept;++i)needsIcons|=catalog->entries[i].hasIcon;
 if(needsIcons&&!icons){
  icons=static_cast<uint8_t*>(heap_caps_malloc(custom::kCatalogEntries*200,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
 }
 if(icons){
  for(size_t i=0;i<kept;++i){
   const auto& e=catalog->entries[i];
   if(!e.hasIcon)continue;
   for(unsigned j=0;j<200;++j){
    const unsigned pixel=j*2;
    const bool hi=(e.icon[pixel/8]&(0x80>>(pixel%8)))!=0;
    const bool lo=(e.icon[(pixel+1)/8]&(0x80>>((pixel+1)%8)))!=0;
    icons[i*200+j]=(hi?0xf0:0)|(lo?0x0f:0);
   }
  }
 }
 list.visibleRows=4;
 list.totalItems=int(kept);
 if(list.selected>=int(kept))list.selected=kept?int(kept)-1:0;
 list.clampScroll();show(Mode::List);
}
void input(hal::input::InputEvent ev){
 if(ui::nav::isBackTap(ev)){
  if(mode==Mode::Confirm){show(Mode::List);return;}
  NavHandler::instance().pop();return;
 }
 if(ev.type==hal::input::EventType::Scroll){
  if(mode==Mode::List&&catalog&&catalog->count){
   list.visibleRows=4;list.totalItems=int(catalog->count);list.scroll(ev.delta);
  }
  if(mode==Mode::Confirm){
   actions.scroll(ev.delta);needRedraw=true;hal::display::markAllDirty();
  }
  return;
 }
 if(!ui::nav::isEnterTap(ev))return;
 if(mode==Mode::Error){refresh();return;}
 if(mode==Mode::List&&catalog&&catalog->count){
  const auto& entry=catalog->entries[list.selected];selected=entry.identity;
  snprintf(selectedName,sizeof(selectedName),"%s",entry.name);
  actions.selected=actions.scrollFirst=0;actions.totalItems=2;show(Mode::Confirm);return;
 }
 if(mode==Mode::Confirm){
  if(actions.selected==0){show(Mode::List);return;}
  job=jobs::request(jobs::Operation::Remove,selected);
  if(!job){fail("Storage busy. Try again");return;}
  show(Mode::Deleting);
 }
}
ui::ListItem item(int index,void*){
 ui::ListItem row;
 if(!catalog||index<0||size_t(index)>=catalog->count)return row;
 const auto& entry=catalog->entries[index];
 row.label=entry.name;
 row.fg=kUiFg;
 row.opensScreen=true;
 row.iconSize=20;
 namespace ic=assets::menu_icons;
 if(entry.hasIcon&&icons){
  row.icon=icons+index*200;
 }else if(entry.native||entry.isGame){
  const char* id=entry.identity.id;
  if(!strcmp(id,"pong"))row.icon=ic::kPong;
  else if(!strcmp(id,"tennis"))row.icon=ic::kTennis;
  else if(!strcmp(id,"bowling"))row.icon=ic::kBowling;
  else if(!strcmp(id,"golf"))row.icon=ic::kGolf;
  else if(!strcmp(id,"tetris"))row.icon=ic::kBlocks;
  else if(!strcmp(id,"t-rex")||!strcmp(id,"trex"))row.icon=ic::kDinosaur;
  else if(!strcmp(id,"doodle-jump")||!strcmp(id,"doodle_jump"))row.icon=ic::kJump;
  else if(!strcmp(id,"dumb-flappy-bird")||!strcmp(id,"dumb_flappy_bird"))row.icon=ic::kBird;
  else row.icon=entry.isGame?ic::kGames:ic::kCode;
 }else{
  row.icon=ic::kSdCard;
 }
 row.spinColor=ui::menu_icon_colors::spinColor(row.icon);
 return row;
}
void confirmRows(char (&name)[80],ui::menu_confirm::Rows& rows){
 snprintf(name,sizeof(name),"%s",selectedName[0]?selectedName:"App");
 ui::menu_confirm::fitValue(name,sizeof(name));
 using Row=ui::menu_confirm::Row;
 ui::menu_confirm::twoChoice(rows,
                             Row::info("App",name),
                             Row::info("Saved data","Kept"),
                             "Keep","Delete",
                             actions.selected);
}
void build(ui::scene::Scene& s,int16_t width,int16_t height){
 s.clear();
 if(mode==Mode::Confirm){
  char name[80];
  ui::menu_confirm::Rows rows;
  confirmRows(name,rows);
  ui::menu_confirm::buildScene(s,"apps.confirm",width,height,rows);
  return;
 }
 s.addRect("apps.bg",{0,0,width,height},kUiBg);
 if(mode==Mode::List&&catalog&&catalog->count){
  list.buildScene(s,0,16,280,218,item,nullptr,kUiSelBg,kUiSelFg,kUiBg,kUiMuted,kUiFg);return;
 }
 const char* title="Manage apps";
 const char* text=mode==Mode::Loading?"Loading apps...":mode==Mode::Deleting?"Deleting app...":mode==Mode::Error?message:"No installed apps";
 s.addLabel("apps.title",{16,56,248,28},title,kUiFg,kUiBg,2,ui::scene::TextAlign::TopCenter);
 s.addLabel("apps.message",{16,96,248,24},text,kUiMuted,kUiBg,1,ui::scene::TextAlign::TopCenter);
 if(mode==Mode::Error)s.addLabel("apps.retry",{16,176,248,20},"C: retry   A: back",kUiFg,kUiBg,1,ui::scene::TextAlign::TopCenter);
}
void draw(TFT_eSprite& canvas){
 if(mode==Mode::List&&catalog&&catalog->count){
  list.totalItems=int(catalog->count);
  if(const auto band=listView.draw(canvas,list,[](int i){return item(i,nullptr);},millis(),needRedraw)){
   hal::display::markDirtyRect(0,band.y0,280,band.y1-band.y0);
  }
  needRedraw=false;
  return;
 }
 if(!needRedraw)return;
 needRedraw=false;
 if(mode==Mode::Confirm){
  char name[80];
  ui::menu_confirm::Rows rows;
  confirmRows(name,rows);
  ui::menu_confirm::draw(canvas,rows);
  hal::display::markAllDirty();
  return;
 }
 auto& s=ui::scene::scratchScene();build(s,280,240);s.render(canvas,0,0);hal::display::markAllDirty();
}
AppPresentation presentation(){return AppPresentation{true,true,AppPresentation::StatusBar::Hidden};}
core::health::RuntimePolicy policy(){return core::health::whileBusy(mode==Mode::Loading||mode==Mode::Deleting);}
const ::scene::Screen screen={"Manage apps",screenEnter,nullptr,tick,input,nullptr,draw,"manage-apps",build};
const ::scene::Screen* const screens[]={&screen};
}
App app=[] {App a=SCENE_APP_CATALOG_LIFECYCLE_POLICIES("Manage apps","manage-apps",&screen,enter,exit,"src/apps/custom_apps_settings_app.cpp",screens,presentation,policy);a.onCover=cover;return a;}();
} }
