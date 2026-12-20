"""Exercise OTA ownership without downloading or activating firmware."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    def write(name, value):
        p = root/name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(value)
    write('services/background_network.h', '#include <stdint.h>\nnamespace services {namespace background_network {void requestPeripheralIo();bool peripheralIoReady();void printPeripheralBlockers();void resumeAfterPeripheralIo();extern bool httpBusy,dmaFloorOk;struct AdmissionState{bool owned,paused,audio,install,reserve;unsigned peripheralHolders;};inline AdmissionState admissionState(){return {httpBusy,false,false,false,true,0};}class PeriodicWork{bool held=false;public:static bool hasTlsDmaFloor(){return dmaFloorOk;}bool tryEnter(){if(httpBusy)return false;return held=httpBusy=true;}void release(){if(held){held=false;httpBusy=false;}}};}}')
    write('services/ota_client.h', (ROOT/'include/services/ota_client.h').read_text())
    write('services/net_actor.h', '#pragma once\nnamespace services {namespace net_actor {void wake();}}')
    write('core/watchdog.h', '#pragma once\nnamespace core {namespace watchdog {void feed();}}')
    write('Arduino.h', '#pragma once\n#include <stdint.h>\nextern uint32_t clockMs;inline uint32_t millis(){return clockMs;}inline void delay(unsigned ms){clockMs+=ms;}inline void vTaskDelete(void*){}\nstruct Logger {template<class... T> void printf(const char*,T...){} void println(const char*){}};extern Logger Serial;')
    write('hal/hal_wifi.h', '#pragma once\nextern bool wifi;namespace hal {namespace wifi {inline bool connected(){return ::wifi;}}}')
    write('core/board_time.h', 'extern bool synced;namespace core {namespace time {inline bool isSynced(){return ::synced;}}}')
    write('core/memory.h', 'namespace core {namespace memory {void logSnapshot(const char*);}}')
    write('main.cpp', r'''
#include "services/firmware_update.h"
#include <cassert>
#include <Arduino.h>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <string>
using Session=services::firmware_update::Session;
using Result=Session::Result;
std::string trace;
Logger Serial;
uint32_t clockMs=1000;
bool synced=true,wifi=true,fetchOk=true;
int fetches=0,wakes=0,feeds=0,bgScopes=0;
using Channel=services::ota_client::ReleaseChannel;
Channel channel=Channel::Production;
bool backgroundOk=true,agentOk=true,background=false,agent=false,worker=false;
namespace core {
namespace watchdog {void feed(){++feeds;}}
}
namespace services {
namespace net_actor {void wake(){++wakes;}}
namespace background_network {
bool httpBusy=false,dmaFloorOk=true;
void requestPeripheralIo(){assert(!background);trace+='p';background=true;}
bool peripheralIoReady(){return backgroundOk;}
void printPeripheralBlockers(){}
void resumeAfterPeripheralIo(){assert(background&&!agent&&!worker);trace+='P';background=false;}
}
namespace agent_coordination {
BackgroundIoScope::BackgroundIoScope(){++bgScopes;}
BackgroundIoScope::~BackgroundIoScope(){--bgScopes;}
bool TransportPause::pollAcquire(){assert(background&&backgroundOk);if(!held_){held_=true;trace+='a';}return agent=agentOk;}
void TransportPause::release(){if(!held_)return;held_=false;assert(background&&!worker);trace+='A';agent=false;}
}}
namespace services {namespace ota_client {
void abortFlash(){trace+='x';worker=false;}
ReleaseChannel releaseChannel(){return channel;}
const char* releaseChannelName(ReleaseChannel){return "test";}
bool isReleaseNewer(ReleaseChannel,const char* tag){return !strcmp(tag,"new");}
bool fetchLatestRelease(ReleaseChannel c,ReleaseInfo* out){assert(!background&&!agent&&services::firmware_update::noticeInFlight()&&bgScopes==1);Session during;assert(during.pollNetwork()==Result::Waiting);during.close();assert(!background&&!agent);++fetches;out->channel=c;strcpy(out->tag,"new");return fetchOk;}
}}
namespace core {
namespace memory {void logSnapshot(const char* label){assert(std::string(label)=="ota.network.reserved");trace+='l';}}
}
int main(){
 {
  Session session;backgroundOk=false;
  assert(session.reserveNetwork()==Result::BackgroundBusy);assert(trace=="pP");
  trace.clear();
  assert(session.pollNetwork()==Result::Waiting);
  clockMs+=3000;
  assert(session.pollNetwork()==Result::Waiting&&trace=="p");
  session.close();assert(trace=="pxP"&&!background);
  trace.clear();
  assert(session.pollNetwork()==Result::Waiting);
  backgroundOk=true;agentOk=false;
  assert(session.pollNetwork()==Result::Waiting&&trace=="pa");
  agentOk=true;
  assert(session.pollNetwork()==Result::Ready&&trace=="pal");
  session.close();assert(trace=="palxAP");
  assert(!background&&!agent);trace.clear();backgroundOk=true;agentOk=false;
  assert(session.reserveNetwork()==Result::AgentBusy);assert(trace=="paAP");
  assert(!background&&!agent);trace.clear();agentOk=true;
  assert(session.reserveNetwork()==Result::Ready);assert(trace=="pal");
  trace.clear();assert(session.reserveNetwork()==Result::Ready);assert(trace.empty());
  worker=true;session.cancel();assert(trace=="x"&&background&&agent&&!worker);
  trace.clear();worker=true;session.close();assert(trace=="xAP");
  trace.clear();session.close();assert(trace=="x");
  trace.clear();assert(session.reserveNetwork()==Result::Ready);worker=true;
  trace.clear();
 }
 assert(trace=="xAP"&&!worker&&!background&&!agent);
 namespace update=services::firmware_update;
 trace.clear();wifi=false;update::checkSettingsNotice();assert(!update::noticePending()&&!wakes&&trace.empty());wifi=true;
 synced=false;update::checkSettingsNotice();assert(!update::noticePending()&&!wakes);synced=true;
 // If PeriodicWork is busy when net_task runs stepNotice(), it aborts cleanly without fetching.
 services::background_network::httpBusy=true;
 update::checkSettingsNotice();assert(update::noticePending()&&wakes==1&&fetches==0);
 assert(!update::stepNotice()&&!update::noticeBusy()&&fetches==0);
 services::background_network::httpBusy=false;
 clockMs+=30000;
 update::checkSettingsNotice();assert(update::noticeBusy()&&update::noticePending()&&!background&&!agent&&wakes==2&&trace.empty());
 Session foreground;assert(foreground.reserveNetwork()==Result::Ready);
 assert(!update::noticePending()&&!update::noticeBusy()&&fetches==0);
 foreground.close();
 update::checkSettingsNotice();assert(update::noticePending()&&fetches==0&&wakes==3); // UI queues; no synchronous request.
 assert(update::stepNotice()&&bgScopes==0&&feeds>=2);
 update::pollSettingsNotice();assert(!update::noticeBusy()&&!background&&!agent);
 assert(!services::background_network::httpBusy);
 assert(update::settingsUpdateAvailable());
 services::ota_client::ReleaseInfo cached{};assert(update::copySettingsRelease(&cached)&&!strcmp(cached.tag,"new"));
 update::checkSettingsNotice();assert(!update::noticePending()&&fetches==1);
 channel=Channel::Staging;assert(!update::settingsUpdateAvailable());
 update::checkSettingsNotice();assert(update::noticePending()&&update::stepNotice());update::pollSettingsNotice();
 assert(update::settingsUpdateAvailable()&&fetches==2);
 // Low TLS DMA headroom refuses admission without queuing HTTPS on UI or actor.
 update::invalidateSettingsNotice();services::background_network::dmaFloorOk=false;update::checkSettingsNotice();
 assert(!services::background_network::httpBusy);
 assert(!update::noticeBusy()&&!update::noticePending()&&fetches==2);
 services::background_network::dmaFloorOk=true;fetchOk=false;update::checkSettingsNotice();
 assert(update::noticePending()&&update::stepNotice());
 assert(!update::settingsUpdateAvailable()&&fetches==3);
 clockMs+=29999;update::checkSettingsNotice();assert(!update::noticePending());
 clockMs+=1;fetchOk=true;update::checkSettingsNotice();assert(update::noticePending()&&update::stepNotice());
 assert(update::settingsUpdateAvailable()&&fetches==4);
 update::invalidateSettingsNotice();assert(foreground.reserveNetwork()==Result::Ready);update::checkSettingsNotice();assert(!update::noticePending());foreground.close();
 // Avoid test-fixture destructor ordering.
 // All owned resources are already closed; bypass unrelated process-exit teardown.
 std::_Exit(0);
}
''')
    subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined','-I'+str(root),'-I'+str(ROOT/'include'),str(ROOT/'src/services/firmware_update.cpp'),str(root/'main.cpp'),'-o',str(root/'test')],check=True)
    subprocess.run([str(root/'test')],check=True)
print('PASS OTA resource timeouts, rollback, retry, cancellation retention, ordered close and destructor cleanup')
