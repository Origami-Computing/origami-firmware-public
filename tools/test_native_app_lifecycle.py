"""Exercise production native navigation composition and deferred code retirement (legacy App* and C ABI v1)."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
 p=Path(directory)
 for sub in ('scene','hal','ui'):
  (p/sub).mkdir(parents=True,exist_ok=True)
 (p/'Arduino.h').write_text('#pragma once\n#include <stdint.h>\n#include <stddef.h>\n')
 (p/'TB_TFT_eSPI.h').write_text('#pragma once\nstruct TFT_eSprite;\n')
 (p/'hal/hal_display.h').write_text('''#pragma once
#include <stdint.h>
struct TFT_eSprite {
 uint16_t buf[4]{};
 void* getPointer() { return buf; }
 int width() const { return 2; }
 int height() const { return 2; }
};
namespace hal { namespace display { inline int dirtyCalls=0; inline void markAllDirty(){++dirtyCalls;} } }
''')
 (p/'ui/nav_controls.h').write_text('#pragma once\n')
 (p/'nav_handler.h').write_text('''#pragma once
#include "app.h"
struct NavHandler {static NavHandler& instance();bool open(App*);};
''')
 (p/'main.cpp').write_text('''
#include "app.h"
#include "scene/screen.h"
#include "nav_handler.h"
#include "control/native_apps.h"
#include "services/native_apps.h"
#include "services/kapp_abi.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include <cassert>
#include <cstring>
namespace {
bool ready=true,active=false,retired=false,inCallback=false,deny=false;
int exits=0,frees=0;
void* nextDescriptor=nullptr;
App* lastOpened=nullptr;
scene::Screen screen{"Game",nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,"game",nullptr};
void original(){assert(inCallback);++exits;}
App game{"Game",&screen,nullptr,nullptr,original,"game","test",nullptr,0,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr};

int cappEnters=0,cappTicks=0,cappInputs=0,cappChords=0,cappDraws=0,cappExits=0;
int32_t lastInputCode=0,lastInputDelta=0;
uint32_t lastTickMs=0;
KamiAppAbiV1 fakeAbi{KAMI_KAPP_ABI_VERSION,sizeof(KamiAppAbiV1)};
void onCappEnter(const KamiAppAbiV1* abi){assert(abi==&fakeAbi);++cappEnters;}
void onCappTick(uint32_t ms){++cappTicks;lastTickMs=ms;}
void onCappInput(int32_t code,int32_t delta){++cappInputs;lastInputCode=code;lastInputDelta=delta;}
bool onCappChord(){++cappChords;return true;}
void onCappDraw(uint16_t* fb,int16_t w,int16_t h){assert(fb&&w==2&&h==2);fb[0]=0x1234;++cappDraws;}
void onCappExit(){assert(inCallback);++cappExits;}
KamiCAppDescriptor cappDesc{
 KAMI_CAPP_MAGIC,KAMI_KAPP_ABI_VERSION,"snake","Snake",
 onCappEnter,onCappExit,onCappTick,onCappInput,onCappChord,onCappDraw
};
}
extern "C" const KamiAppAbiV1* kami_kapp_abi_v1(){return &fakeAbi;}
NavHandler& NavHandler::instance(){static NavHandler n;return n;}
bool NavHandler::open(App* app){lastOpened=app;return !deny;}
namespace services {namespace native_apps {
bool activate(void*& out){if(!ready)return false;ready=false;active=true;out=nextDescriptor;return true;}
void retire(){assert(active);retired=true;}
void collect(){if(retired){assert(!inCallback);++frees;active=retired=false;}}
}}
int main(){
 // 1. Legacy C++ App* path.
 nextDescriptor=&game;
 assert(control::native_apps::openPrepared());assert(active && lastOpened==&game);
 // This is the dangerous case: module input calls pop and is still on stack.
 inCallback=true;game.onExit();assert(exits==1&&retired&&frees==0);
 inCallback=false;control::native_apps::collect();assert(frees==1&&!active);
 game.onExit=original;ready=true;deny=true;
 assert(!control::native_apps::openPrepared());assert(retired&&game.onExit==original);
 control::native_apps::collect();assert(frees==2&&exits==1);
 deny=false;
 ready=false;assert(!control::native_apps::openPrepared());

 // 2. KamiCAppDescriptor C ABI v1 path.
 nextDescriptor=&cappDesc;ready=true;
 assert(control::native_apps::openPrepared());
 assert(active && lastOpened && !strcmp(lastOpened->name,"Snake") && !strcmp(lastOpened->id,"snake"));
 assert(lastOpened->initialScreen);
 lastOpened->initialScreen->onEnter();assert(cappEnters==1&&hal::display::dirtyCalls==1);
 lastOpened->initialScreen->onTick(420);assert(cappTicks==1&&lastTickMs==420);
 hal::input::InputEvent ev{hal::input::EventType::Scroll,3};
 lastOpened->initialScreen->onInput(ev);assert(cappInputs==1&&lastInputCode==KAMI_INPUT_SCROLL&&lastInputDelta==3);
 assert(lastOpened->initialScreen->onChord()&&cappChords==1);
 TFT_eSprite sprite;lastOpened->initialScreen->onDraw(sprite);assert(cappDraws==1&&sprite.buf[0]==0x1234);
 inCallback=true;lastOpened->onExit();assert(cappExits==1&&retired&&frees==2);
 inCallback=false;control::native_apps::collect();assert(frees==3&&!active);

 // Wrong ABI version rejected and retired cleanly.
 KamiCAppDescriptor badDesc=cappDesc;badDesc.abi_version=99;
 nextDescriptor=&badDesc;ready=true;
 assert(!control::native_apps::openPrepared()&&retired);
 control::native_apps::collect();assert(frees==4&&!active);

 // NavHandler::open failure retires cleanly.
 nextDescriptor=&cappDesc;ready=true;deny=true;
 assert(!control::native_apps::openPrepared()&&retired);
 control::native_apps::collect();assert(frees==5&&!active);
}
''')
 out=p/'test';subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-DORIGAMI_NATIVE_APPS',
  '-I'+str(p),'-I'+str(ROOT/'include'),str(ROOT/'src/control/native_apps.cpp'),str(p/'main.cpp'),'-o',str(out)],check=True)
 subprocess.run([str(out)],check=True)
 print('PASS native lifecycle: legacy App* + KamiCAppDescriptor C ABI v1 callbacks, deferred collection, ABI/nav failure rollback')
