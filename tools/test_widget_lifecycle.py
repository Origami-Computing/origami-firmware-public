"""Exercise actual Lua app transitions with a faultable VM and screen lifecycle."""
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
s = (ROOT / 'src/widgets/app.cpp').read_text()
def fn(name):
    start = s.index('void ' + name + '(')
    end = s.index('{', start) + 1
    depth = 1
    while depth:
        depth += (s[end] == '{') - (s[end] == '}')
        end += 1
    return s[start:end]
code = r'''
#include "app.h"
#include <cassert>
#include <cstddef>
namespace scene { enum class ScreenTransition{Automatic,Forward,Back,Silent}; struct Screen {void(*onEnter)();};
void switchTo(App* a,const Screen* s,ScreenTransition=ScreenTransition::Automatic){a->currentScreen=s;if(s->onEnter)s->onEnter();}}
struct NavHandler {static NavHandler& instance(){static NavHandler n;return n;}void runtimePolicyChanged(){}};
int opens,loads,starts,stops,closes,dirty,loadingCancels,appCloses,scriptReleases,cueStops;
bool failOpen,failLoad,s_running,loadingActive;
struct Damage {void release(){}} s_frameDamage;
constexpr size_t kMemCeilingBytes=128*1024;
struct Vm {
 bool opened=false,fault=false;
 bool isOpen(){return opened;} bool faulted(){return fault;}
 bool open(size_t cap){assert(cap==kMemCeilingBytes);++opens;fault=failOpen;return opened=!failOpen;}
 void close(){++closes;opened=false;fault=false;}
 void callStart(){if(!fault)++starts;}
 void callStop(){++stops;} const char* error(){return "failure";}
} s_vm;
struct Log {void printf(const char*,const char*){}} Serial;
namespace hal {namespace display {void markAllDirty(){++dirty;}}}
namespace services {namespace vibration {void stopWidgetCue(){++cueStops;}}}
void loadWidgetScript(){++loads;s_vm.fault=failLoad;}
void releaseLoadedScript(){++scriptReleases;}
void cancelLoading(){++loadingCancels;loadingActive=false;}
void closeAppWork(){++appCloses;cancelLoading();}
extern App app;extern const scene::Screen kScreenLua,kScreenPicker,kScreenLoading;
'''
for name in ['startWidget','stopWidget','exitWorkflow','showWidgetScreen','resumeWorkflow','runnerEnter']:
    code += fn(name) + '\n'
code += r'''
const scene::Screen kScreenLua={runnerEnter},kScreenPicker={nullptr},kScreenLoading={nullptr};
const scene::Screen* const kScreens[]={&kScreenPicker,&kScreenLua,&kScreenLoading};
'''
a=s.index('App app = {')
code+=s[a:s.index(';',a)+1]+'\n'
code+=r'''
int main(){
// Direct presentation entry never allocates/reloads a VM.
runnerEnter();runnerEnter();assert(opens==0&&loads==0&&dirty==2);
showWidgetScreen(&kScreenLua);assert(s_running&&s_vm.opened&&opens==1&&starts==1);
runnerEnter();assert(opens==1&&starts==1);
// Overlay resume preserves the established reload in the same VM.
app.onResume();runnerEnter();assert(opens==1&&loads==2&&starts==2&&stops==0);
// Entering Loading preserves active loading work while stopping any running VM.
loadingActive=true;showWidgetScreen(&kScreenLoading);assert(loadingActive&&!s_running&&!s_vm.opened&&stops==1);
// Default runtime policy (no custom override) allows background uploads/updates.
assert(app.runtimePolicy==nullptr);
// Entering Lua from Loading preserves pending load ownership until script starts.
showWidgetScreen(&kScreenLua);assert(loadingActive&&opens==2&&starts==3);
// Returning to picker cancels loading, stops VM and releases loaded script.
showWidgetScreen(&kScreenPicker);assert(!loadingActive&&!s_running&&!s_vm.opened&&stops==2&&scriptReleases>0);
// Uncover resets navigation to picker: no orphan VM remains.
showWidgetScreen(&kScreenLua);app.currentScreen=&kScreenPicker;app.onResume();
assert(!s_running&&!s_vm.opened&&stops==3);
showWidgetScreen(&kScreenLua);app.onExit();int stopped=stops;app.onExit();assert(stops==stopped&&!s_running&&appCloses==2);
// Loading ownership survives a system overlay, but not uncover or terminal pop.
showWidgetScreen(&kScreenLoading);loadingActive=true;app.onResume();assert(loadingActive);
app.currentScreen=&kScreenPicker;app.onResume();assert(!loadingActive);
showWidgetScreen(&kScreenLoading);loadingActive=true;app.onExit();assert(!loadingActive);
// Cover hook stops widget vibration cue.
assert(app.onCover!=nullptr);app.onCover();assert(cueStops==1);
// Open and script failures remain visible until explicit back/retry.
failOpen=true;showWidgetScreen(&kScreenLua);assert(s_running&&!s_vm.opened&&s_vm.fault);
int attempts=opens;runnerEnter();assert(opens==attempts);
showWidgetScreen(&kScreenPicker);failOpen=false;failLoad=true;
int started=starts;showWidgetScreen(&kScreenLua);assert(s_vm.fault&&starts==started);
showWidgetScreen(&kScreenPicker);failLoad=false;showWidgetScreen(&kScreenLua);
assert(s_running&&s_vm.opened&&!s_vm.fault&&starts==started+1);app.onExit();
}
'''
with tempfile.TemporaryDirectory() as directory:
    p=Path(directory);(p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS Lua app transitions: view-only entry, overlay reload, back/loading/uncover/pop cleanup, failed startup and explicit retry')
