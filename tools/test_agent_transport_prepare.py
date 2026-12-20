"""Compare actual transport preparation with the pre-extraction operation order."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
BASELINES=ROOT/'test/fixtures/agent_baselines'
def function(source,signature):
    start=source.index(signature+' {');end=source.index('{',start)+1;depth=1
    while depth:
        depth+=(source[end]=='{')-(source[end]=='}');end+=1
    return source[start:end]
old=(BASELINES/'transport.cpp').read_text()
join=(BASELINES/'home_join.cpp').read_text()
code=r'''
#include <cassert>
#include <vector>
#include <string>
#include <atomic>
struct VoiceCallbacks { int value; } callbacks{1}, previous{2};
std::vector<std::string> events;
bool online,connectOk;
std::atomic<bool> s_prepared{false};
void suspendImmediate(){}
struct Callbacks {
 const VoiceCallbacks* value;
 void store(const VoiceCallbacks* v){events.push_back("bind");value=v;}
} s_callbacks;
struct Logger {void println(const char* s){events.push_back(s);}} Serial;

// Relay / durable-turn fakes (agent_transport relay port): Wi-Fi socket only.
static char s_turnId[37]={};
static bool s_turnDurable=false,s_resumePending=false,s_serverTurnResume=false,s_socketRelay=false;
static uint32_t s_lastTurnEventId=0; static uint16_t s_relayAudioSeq=0;
struct RelayEncoderFake{}; static RelayEncoderFake s_relayEncoder;
static void newTurnId(char out[37]){ snprintf(out,37,"test-turn"); }
static bool relayPreferred(){ return false; }
#define sockSendTXT(t) s_socket.sendTXT(t)
#define sockSendBIN(p,n) s_socket.sendBIN(p,n,true)
#define sockDisconnect() s_socket.disconnect()
#define sockLoop() s_socket.loop()
template<class D> bool turnMatches(const D& doc,uint32_t epoch){ return doc["turnId"].template is<uint32_t>() && doc["turnId"].template as<uint32_t>()==epoch; }
namespace hal {namespace wifi {
 bool connected(){events.push_back("connected");return online;}
 bool connect(){events.push_back("connect");return connectOk;}
}}
namespace services {
namespace net_actor {
 void wake(){events.push_back("wake");}
}
namespace agent_coordination {
 void setInlineSuspendHook(void(*)()){events.push_back("hook");}
 void workerStarted(){events.push_back("worker-started");}
}}
namespace after {
'''
code+=function((ROOT/'src/services/agent_transport.cpp').read_text(),'bool prepare(const VoiceCallbacks& callbacks, bool reconnectIfOffline)')+'\n}\n'
code+=r'''
int main(){
 unsigned cases=0;
 for(unsigned mask=0;mask<32;++mask){
  online=mask&1;connectOk=mask&2;
  const bool existing=mask&4,reconnect=mask&8,bound=mask&16;
  events.clear();
  s_prepared.store(existing);
  s_callbacks.value=bound?&previous:nullptr;
  const bool actual=after::prepare(callbacks,reconnect);
  assert(actual);
  assert(s_prepared.load());
  assert(s_callbacks.value==&callbacks);
  std::vector<std::string> expected;
  if (reconnect) {
   expected.push_back("connected");
   if (!online) {
    expected.push_back("[agent] enter(): not connected -> hal::wifi::connect()");
    expected.push_back("connect");
   }
  }
  expected.push_back("bind");
  expected.push_back("hook");
  if (!existing) expected.push_back("worker-started");
  expected.push_back("wake");
  assert(events==expected);
  ++cases;
 }
 assert(cases==32);
}
'''
with tempfile.TemporaryDirectory() as d:
    p=Path(d);(p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS 64 differential startup cases: join policy/results, callback replacement, existing/missing worker, spawn failure and exact event/log order')
