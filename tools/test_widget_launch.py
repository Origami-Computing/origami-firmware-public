"""Run the production widget event bridge and loading tick under failure/re-entry."""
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
#include "widgets/launch.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
uint32_t clockMs=0,s_loadingStartMs=0,s_loadingErrMs=0;
uint32_t millis(){return clockMs;}
constexpr size_t kSlugLen=40;
char s_loadingTitle[40]={},s_loadingErr[80]={},s_remoteId[40]={},s_remoteSlug[kSlugLen]={};
bool s_loadRequested=false,s_externalSelected=false;
uint32_t s_launchJob=0;
const int kScreenPicker=1,kScreenLua=2;
int screen=0,fetches=0,loads=0;bool failFetch=false,jobDone=false;
namespace services {
void notifyUserActivity(){}
namespace custom_apps {
enum class Result { Ok, Network, Io };
struct Identity { char id[32]{}; };
struct Package { uint8_t* bytes=nullptr; size_t size=0; void reset(){ bytes=nullptr; size=0; } };
const char* resultName(Result r){ return r==Result::Ok?"ok":r==Result::Network?"fetch failed":"io error"; }
}
}
namespace custom = services::custom_apps;
custom::Identity s_selected;
custom::Package s_readyPackage;
namespace hal {namespace display {void markAllDirty(){}}}
namespace storage {
enum class Operation { Load, Sync };
uint32_t nextJob=1;
uint32_t request(Operation op,const custom::Identity&,const uint8_t* =nullptr,size_t =0,const char* =nullptr,const char* =nullptr){
    if(op==Operation::Sync)++fetches;
    else ++loads;
    return nextJob++;
}
bool take(uint32_t job,custom::Result& out,custom::Package* =nullptr,void* =nullptr,custom::Identity* =nullptr){
    if(!job || !jobDone)return false;
    out=failFetch?custom::Result::Network:custom::Result::Ok;
    return true;
}
}
void showWidgetScreen(const int* next){screen=*next;}
'''
code += fn('loadingEnter') + '\n' + fn('loadingTick')
code += r'''
void reset(uint32_t now=100){clockMs=now;s_loadingStartMs=now;s_loadingTitle[0]=0;s_loadingErr[0]=0;s_loadingErrMs=0;s_remoteId[0]=0;s_remoteSlug[0]=0;s_loadRequested=false;s_externalSelected=false;s_launchJob=0;screen=0;jobDone=false;failFetch=false;}
int main(){
 using namespace widgets::launch;
 // A cancelled previous build must not launch its stale ready in the next build.
 notifyLoading("old");takeLoadingRequest();notifyReady("old-id","old");
 notifyLoading("new");takeLoadingRequest();reset();loadingEnter();
 assert(!strcmp(s_loadingTitle,"new"));
 loadingTick(101);
 assert(fetches==0 && screen==0 && s_launchJob==0);
 loadingTick(99);assert(!s_loadingErr[0]&&screen==0);
 // Old failure must not poison the next operation either.
 notifyError("old failure");notifyLoading("next");takeLoadingRequest();reset();loadingEnter();loadingTick(102);
 assert(!s_loadingErr[0]);
 // Ready event queues async storage Sync job; completion launches Lua screen.
 notifyReady("new-id","new");loadingTick(103);assert(fetches==1&&s_launchJob!=0&&screen==0);
 jobDone=true;loadingTick(104);assert(screen==kScreenLua&&s_externalSelected&&s_launchJob==0);
 // Failed download sets error and lingers 2200ms before returning to picker.
 notifyLoading("failed download");takeLoadingRequest();reset();loadingEnter();failFetch=true;
 notifyReady("id","slug");loadingTick(104);assert(fetches==2&&s_launchJob!=0);
 jobDone=true;loadingTick(4104);assert(s_loadingErr[0]&&screen==0&&s_launchJob==0);
 loadingTick(4105);assert(screen==0);loadingTick(6303);assert(screen==0);loadingTick(6304);assert(screen==kScreenPicker);
 // Server error push lingers 2200ms across millis() wraparound before returning to picker.
 notifyLoading("err-wrap");takeLoadingRequest();reset(0xfffffff0u);loadingEnter();
 assert(s_loadingStartMs==0xfffffff0u);
 notifyError("generation failed");
 loadingTick(0xfffffff0u);assert(!strcmp(s_loadingErr,"generation failed")&&screen==0);
 loadingTick(uint32_t(0xfffffff0u+2199u));assert(screen==0);
 loadingTick(uint32_t(0xfffffff0u+2200u));assert(screen==kScreenPicker);
 // Local app load queues storage::Operation::Load and enters Lua on completion.
 reset();s_loadRequested=true;loadingTick(200);assert(loads==1&&!s_loadRequested&&s_launchJob!=0&&screen==0);
 jobDone=true;loadingTick(201);assert(screen==kScreenLua&&s_externalSelected&&s_launchJob==0);
}
'''
with tempfile.TemporaryDirectory() as d:
    p=Path(d);(p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(p/'test.cpp'),str(ROOT/'src/widgets/launch.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS widget launch: stale events, ready, download failure, lost completion, clock wrap')
