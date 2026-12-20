// Join Wi-Fi: the phone is the primary path. While this view is shown Kami
// Link advertises (services::phone_link visit); the phone lists the networks
// Kami scans and sends the chosen one over BLE. QR scan stays one press away.
#include "apps/wifi_phone_app.h"
#include "apps/wifi_setup_app.h"
#include "services/phone_link.h"
#include "hal/hal_display.h"
#include "hal/hal_wifi.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "ui/nav_controls.h"
#include "ui/scene.h"
#include <Arduino.h>
#include <cstring>

namespace apps { namespace wifi_phone {
namespace {
// Same page grammar as Install app: 4 px grid, ink on paper, hairline rules.
constexpr uint16_t kPaper=0xFFFF, kInk=0x1926, kRule=0xDEFB;
uint32_t s_key=0;

void label(ui::scene::Scene& s,const char* id,ui::Rect bounds,const char* text,bool title=false){
 auto* node=s.addLabel(id,bounds,text,kInk,kPaper,title?2:1,ui::scene::TextAlign::TopCenter);
 if(node)node->font=title?1:2;
}
void open(){services::phone_link::openVisit(services::phone_link::Visit::WiFi);s_key=~0u;}
void close(){services::phone_link::closeVisit();}
void tick(uint32_t){
 const auto vs=services::phone_link::visitState();
 const uint32_t key=uint32_t(vs)|uint32_t(hal::wifi::connected())<<4|uint32_t(strlen(hal::wifi::getSTASSID()))<<8;
 if(key!=s_key){s_key=key;hal::display::markAllDirty();}
}
void input(hal::input::InputEvent ev){
 if(ui::nav::isBackTap(ev)){NavHandler::instance().pop();return;}
 if(ui::nav::isEnterTap(ev)){close();NavHandler::instance().push(&apps::wifi_setup::app);}
}
void build(ui::scene::Scene& s,int16_t,int16_t){
 using VS=services::phone_link::VisitState;
 s.clear();s.addRect("wifi.bg",{0,0,280,202},kPaper);
 label(s,"wifi.title",{16,24,248,24},"Join Wi-Fi",true);
 s.addRect("wifi.heading",{24,60,232,1},kRule);
 const auto vs=services::phone_link::visitState();
 const char* first=vs==VS::Ready?"Open Kami on your phone.":vs==VS::Unavailable?"Bluetooth unavailable.":"Turning on Bluetooth...";
 const char* second=vs==VS::Ready?"Go to the Wi-Fi section":vs==VS::Unavailable?"Scan a QR instead.":"";
 const char* third=vs==VS::Ready?"in the app to join.":"";
 label(s,"wifi.body",{16,74,248,20},first);
 if(second[0])label(s,"wifi.body2",{16,96,248,20},second);
 if(third[0])label(s,"wifi.body3",{16,118,248,20},third);
 char now[48];
 if(hal::wifi::connected()){snprintf(now,sizeof(now),"On %s",hal::wifi::getSTASSID());label(s,"wifi.current",{16,140,248,20},now);}
 s.addRect("wifi.footer",{24,164,232,1},kRule);
 label(s,"wifi.hint",{16,172,248,20},"C: scan QR   A: back");
}
void draw(TFT_eSprite& canvas){auto& s=ui::scene::scratchScene();build(s,280,202);s.render(canvas,0,38);hal::display::markAllDirty();}
const ::scene::Screen screen={"Join Wi-Fi",nullptr,nullptr,tick,input,nullptr,draw,"phone",build,&kPaper};
const ::scene::Screen* const screens[]={&screen};
core::health::RuntimePolicy policy(){auto p=core::health::whileBusy(false);p.allowAutomaticUpdate=false;return p;}
}
App app=[] { App d=SCENE_APP_CATALOG_LIFECYCLE_POLICIES("Join Wi-Fi","wifi-phone",&screen,open,close,"src/apps/wifi_phone_app.cpp",screens,nullptr,policy);
 d.onCover=close;   // QR scan or a system screen takes the radio
 d.onResume=open;
 return d;}();
} }
