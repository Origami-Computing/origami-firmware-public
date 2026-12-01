"""Characterize the actual saved-network removal contract before extraction.

Failure currently permits RAM mutation; tail-key deletion errors are ignored.
These are baseline observations, not endorsements or atomicity guarantees.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]
source=(ROOT/'src/core/secrets.cpp').read_text()
a=source.index('bool removeWifiNetwork(int i) {');b=source.index('{',a)+1;depth=1
while depth:
    depth+=(source[b]=='{')-(source[b]=='}');b+=1
function=source[a:b]
provision=(ROOT/'src/services/wifi_provision.cpp').read_text()
def body(signature):
    a=provision.index(signature);b=provision.index('{',a)+1;depth=1
    while depth:
        depth+=(provision[b]=='{')-(provision[b]=='}');b+=1
    return provision[a:b]+'\n'
# The radio-pause state, its UI-task release, single and bulk forget.
state=provision[provision.index('namespace {'):provision.index('void service() {')]
forget=state+body('void service() {')+body('bool forgetSaved(int index) {')+body('int forgetAll() {')
code=r'''
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
constexpr int kMaxWifiNetworks=4;
constexpr const char* kKeyWifiLastOk="last";
char g_wifiSsid[4][33],g_wifiPass[4][65],g_wifiLastOk[33];
int g_wifiCount=0,failSlot=-1;
bool failErase=false;
std::vector<std::string> trace;
struct Logger {template<class... T>void printf(const char*,T...){}} Serial;
void copyClamped(char* dst,size_t cap,const char* src){snprintf(dst,cap,"%s",src);}
bool writeStringToNvs(const char* key,const char* value){assert(!value[0]);trace.push_back(std::string("erase:")+key);return !failErase;}
bool persistSlot(int i){trace.push_back("slot:"+std::to_string(i));return i!=failSlot;}
void slotKeys(int i,char* ssid,char* pass){snprintf(ssid,16,"ssid%d",i);snprintf(pass,16,"pass%d",i);}
void reset(){
 memset(g_wifiSsid,0,sizeof(g_wifiSsid));memset(g_wifiPass,0,sizeof(g_wifiPass));
 strcpy(g_wifiSsid[0],"fixture-a");strcpy(g_wifiSsid[1],"fixture-b");strcpy(g_wifiSsid[2],"fixture-c");
 strcpy(g_wifiPass[0],"a");strcpy(g_wifiPass[1],"b");strcpy(g_wifiPass[2],"c");
 strcpy(g_wifiLastOk,"fixture-b");g_wifiCount=3;failSlot=-1;failErase=false;trace.clear();
}
void compacted(){assert(g_wifiCount==2&&std::string(g_wifiSsid[1])=="fixture-c");assert(std::string(g_wifiPass[1])=="c");assert(!g_wifiSsid[2][0]&&!g_wifiPass[2][0]&&!g_wifiLastOk[0]);}
'''+function+r'''
namespace core {namespace secrets {bool removeWifiNetwork(int index){return ::removeWifiNetwork(index);}
 int wifiNetworkCount(){return g_wifiCount;}}}
bool reconciling=false,pauseBusy=false;int pauses=0;
namespace hal {namespace wifi {void requestCredentialsChanged(){trace.push_back("reconcile");reconciling=true;}
 bool credentialsChangePending(){return reconciling;}}}
namespace background_network {struct RadioPause {
 enum class Result {Acquired,Busy};bool held=false;
 Result acquire(){if(pauseBusy)return Result::Busy;assert(!held);held=true;++pauses;trace.push_back("pause");return Result::Acquired;}
 void release(){if(held)trace.push_back("resume");held=false;}};}
'''+forget+r'''
void settle(){reconciling=false;service();}
int main(){
 reset();assert(!removeWifiNetwork(-1)&&!removeWifiNetwork(3));assert(trace.empty()&&g_wifiCount==3);
 reset();assert(removeWifiNetwork(1));compacted();
 const std::vector<std::string> expected={"erase:last","slot:0","slot:1","erase:ssid2","erase:pass2","erase:ssid3","erase:pass3"};
 assert(trace==expected);
 // Failed slot persistence returns false after mutating RAM and attempts all
 // remaining writes. A caller must not infer that failure leaves the list intact.
 reset();failSlot=0;assert(!removeWifiNetwork(1));compacted();assert(trace==expected);
 reset();failSlot=1;assert(!removeWifiNetwork(1));compacted();assert(trace==expected);
 // Last-connected/tail deletion return values are ignored by the baseline.
 reset();failErase=true;assert(removeWifiNetwork(1));compacted();assert(trace==expected);
 // Execute the real provisioning operation over the real storage removal.
 // Every forget pauses network owners first, removes, requests reconciliation
 // and resumes only after the manager finishes (Wi-Fi RX pbufs can outlive TLS).
 auto paused=expected;paused.insert(paused.begin(),"pause");
 auto requested=paused;requested.push_back("reconcile");
 reset();assert(!forgetSaved(-1));assert(trace==std::vector<std::string>({"pause","resume"}));
 reset();assert(forgetSaved(1));compacted();assert(trace==requested);
 assert(!forgetSaved(0)&&g_wifiCount==2);              // refused while reconciling
 service();assert(trace==requested);                   // still held
 settle();auto resumed=requested;resumed.push_back("resume");assert(trace==resumed);
 reset();failSlot=0;assert(!forgetSaved(1));compacted();auto failed=paused;failed.push_back("resume");assert(trace==failed);
 reset();failErase=true;assert(forgetSaved(1));compacted();assert(trace==requested);settle();
 reset();pauseBusy=true;assert(!forgetSaved(1)&&g_wifiCount==3&&trace.empty());pauseBusy=false;
 // forgetAll: every network under one pause and one reconciliation.
 reset();pauses=0;assert(forgetAll()==3&&g_wifiCount==0&&pauses==1);
 assert(std::count(trace.begin(),trace.end(),"reconcile")==1&&trace.front()=="pause");
 assert(forgetAll()==0);settle();assert(trace.back()=="resume");
 reset();assert(forgetAll()==3);settle();g_wifiCount=0;trace.clear();assert(forgetAll()==0&&trace.empty());
 reset();pauseBusy=true;assert(forgetAll()==0&&g_wifiCount==3);pauseBusy=false;
}
'''
with tempfile.TemporaryDirectory() as directory:
    root=Path(directory);(root/'main.cpp').write_text(code)
    subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined',str(root/'main.cpp'),'-o',str(root/'test')],check=True)
    subprocess.run([str(root/'test')],check=True)
print('PASS Wi-Fi removal: compaction, partial persistence failure, ignored key-deletion failure; forget/forgetAll radio pause held until reconciliation')
