"""Execute BLE init/deinit with each synchronization allocation failing.

NimBLE and allocators are fakes: this proves rollback/retry and call ordering,
not physical radio operation or concurrent callbacks.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]
source=(ROOT/'src/hal/hal_ble.cpp').read_text()
transfer=(ROOT/'src/services/ble_files.cpp').read_text()
def function(signature, source=source):
    start=source.index(signature+' {');end=source.index('{',start)+1;depth=1
    while depth:
        depth+=(source[end]=='{')-(source[end]=='}');end+=1
    return source[start:end]
helper=function('void releaseSessionResources()') if 'void releaseSessionResources()' in source else ''
defines=source[source.index('#define BLE_SVC_NOTIFY_UUID'):source.index('namespace hal')]
state=source[source.index('NimBLEServer* s_server'):source.index('// ---- BLE callbacks')]
state+=transfer[transfer.index('enum class FileState'):transfer.index('bool start()')]
helper=function('bool start()',transfer)+function('void stop()',transfer)+helper
reserve=source[source.index('static constexpr size_t kControllerBlock'):source.index('bool initPermanent(const char* device_name) {')]
prelude=r'''
#include <cstdint>
static uint32_t g_fakeMillis=0; static inline uint32_t millis(){return g_fakeMillis;}

#include "hal/hal_ble.h"
using hal::ble::FileWrite; using hal::ble::FileReceiver;
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include <string>
#include <set>
std::vector<std::string> events;
int failMask=0,allocationIndex=0,nextHandle=0;
std::set<int> live;
using SemaphoreHandle_t=int*;using QueueHandle_t=int*;
int* allocate(){int bit=1<<allocationIndex++;if(failMask&bit)return nullptr;int* h=new int(++nextHandle);live.insert(*h);return h;}
int* xSemaphoreCreateMutex(){return allocate();}
int* xQueueCreate(unsigned n,unsigned bytes){assert(n==8&&bytes==258);return allocate();}
void release(int* p){assert(p&&live.erase(*p)==1);delete p;events.emplace_back("release");}
void vQueueDelete(int* p){release(p);}
void vSemaphoreDelete(int* p){release(p);}
inline void vTaskDelay(unsigned){}
inline unsigned pdMS_TO_TICKS(unsigned ms){return ms;}
struct File {bool open=false;explicit operator bool(){return open;}void close(){open=false;events.emplace_back("close file");}};
namespace hal {namespace bus {void lockSpi(){events.emplace_back("lock SPI");}void unlockSpi(){events.emplace_back("unlock SPI");}}}
struct Logger{void println(const char*){}template<class... T>void printf(const char*,T...){}}Serial;
struct ServerCB{};struct NotifyWriteCB{};struct FileWriteCB{FileWrite kind;explicit FileWriteCB(FileWrite value):kind(value){}};
std::vector<std::pair<std::string,FileWrite>> writes;
struct NimBLECharacteristic{
 std::string uuid;
 template<class T>void setCallbacks(T* p){assert(p);}
 void setCallbacks(FileWriteCB* p){writes.emplace_back(uuid,p->kind);}
};
struct NimBLEService{
 NimBLECharacteristic* createCharacteristic(const char* uuid,int){static NimBLECharacteristic c;c.uuid=uuid;return &c;}
 const char* getUUID(){return "notification";}
};
struct NimBLEServer{
 template<class T>void setCallbacks(T* p,bool owns){assert(p&&!owns);}
 NimBLEService* createService(const char*){static NimBLEService s;return &s;}
 void start(){events.emplace_back("server start");}
 std::vector<uint16_t> getPeerDevices() const {return {};}
 void disconnect(uint16_t) const {}
 uint8_t getConnectedCount() const {return 0;}
};
struct NimBLEAdvertising{void setName(const char*){}void addServiceUUID(const char*){}void start(){events.emplace_back("advertise");}void stop(){events.emplace_back("adv stop");}};
int nimbleInits=0,nimbleDeinits=0;
struct NimBLEDevice{
 static bool init(const char*){++nimbleInits;events.emplace_back("BLE init");return true;}
 static void setMTU(int n){assert(n==517);}
 static NimBLEServer* createServer(){static NimBLEServer s;return &s;}
 static NimBLEAdvertising* getAdvertising(){static NimBLEAdvertising a;return &a;}
 static void deinit(bool release){assert(release);++nimbleDeinits;events.emplace_back("BLE full stop");}
};
namespace NIMBLE_PROPERTY {constexpr int WRITE=1,WRITE_NR=2;}
// Kami Link helpers live outside the extracted init/deinit; stub them here.
// Lifecycle lock stand-in: single-threaded host test, so it always holds.
using TickType_t=unsigned;constexpr TickType_t portMAX_DELAY=~0u;
struct LifecycleGuard{bool held=true;explicit LifecycleGuard(TickType_t){}};
#include <atomic>
constexpr int MALLOC_CAP_INTERNAL=1,MALLOC_CAP_8BIT=2;
int holds=0;std::set<void*> holdPtrs;void* heap_caps_malloc(size_t n,int){char* p=new char[n];if(n>=0x7800){++holds;holdPtrs.insert(p);}return p;}void heap_caps_free(void* p){if(p){if(holdPtrs.erase(p))--holds;delete[] static_cast<char*>(p);}}
unsigned heap_caps_get_free_size(int){return 1;}unsigned largestBlock=0x10000;unsigned heap_caps_get_largest_free_block(int){return largestBlock;}
std::atomic<bool> s_suspended{false};char s_name[24]="Kami-TEST";constexpr int kLinkMtu=517;
NimBLECharacteristic* s_linkTxChar=nullptr;
bool linkStorage=true;int linkCreates=0,linkEnables=0,linkCloses=0;
bool ensureLinkStorage(){return linkStorage;}
const char* linkName(const char*){return s_name;}
void configureSecurity(){}
void observeLinkParameters(){}
void startAdvertising(const char*){events.emplace_back("advertise");}
void createLinkService(NimBLEServer*){++linkCreates;}
void enableLink(){++linkEnables;}
void advertise(NimBLEService*){events.emplace_back("advertise");}
void closeLink(){++linkCloses;}
'''
checks=r'''
void receive(FileWrite,const uint8_t*,size_t){}
void processFileTransfer(uint32_t){}
RECEIVER_TABLE
int main(){
 assert(!init("unconfigured")&&allocationIndex==0);
 ::configureFileReceiver(receiver);
 // No 30 KB controller block: refuse before allocating or touching NimBLE
 // (the controller asserts instead of failing), then succeed once it exists.
 largestBlock=0x7800;allocationIndex=0;events.clear();
 assert(!init("test")&&!s_started&&!s_stackReady&&allocationIndex==0&&events.empty()&&live.empty());
 largestBlock=0x10000;
 // Default (invariant 8): light sleep keeps the stack and its RAM; only the
 // session stops, and init() resumes without a new block or NimBLE init.
 assert(init("hold"));assert(s_stackReady&&s_started&&nimbleInits==1&&nimbleDeinits==0);
 shutdownForSleep(true);assert(s_stackReady&&!s_started&&holds==0&&nimbleDeinits==0);
 assert(init("hold"));assert(s_stackReady&&s_started&&nimbleInits==1);
 // Legacy (keep off): light sleep deinitialises and reserves the block; init() hands it back.
 s_keepAcrossSleep.store(false);
 shutdownForSleep(true);assert(!s_stackReady&&!s_started&&holds==1&&nimbleDeinits==1);
 assert(init("hold"));assert(s_stackReady&&s_started&&holds==0&&nimbleInits==2);
 shutdownForSleep(false);assert(!s_stackReady&&!s_started&&holds==0&&nimbleDeinits==2);
 s_keepAcrossSleep.store(true);
 linkCreates=linkEnables=linkCloses=nimbleInits=nimbleDeinits=0;
 events.clear();
 // All seven sync-primitive failure combinations, followed by successful retry and
 // non-destructive suspend (controller retained across restarts!).
 for(int mask=1;mask<8;++mask){
  failMask=mask;allocationIndex=0;events.clear();
  assert(!init("test"));assert(!s_started&&allocationIndex==3);
  assert(live.empty()&&!s_notifMtx&&!s_fileMtx&&!s_chunkQ);
  for(const auto& event:events)assert(event=="release"); // Never start/stop NimBLE on allocation failure.
  const auto before=events.size();deinit();assert(events.size()==before);
  failMask=0;allocationIndex=0;events.clear();writes.clear();assert(init("test"));
  assert(s_started&&s_stackReady&&live.size()==3&&allocationIndex==3);
  if(mask==1){
   assert(writes.size()==3);
   assert(writes[0].first==BLE_CHR_FILE_BEGIN&&writes[0].second==FileWrite::Begin);
   assert(writes[1].first==BLE_CHR_FILE_DATA&&writes[1].second==FileWrite::Data);
   assert(writes[2].first==BLE_CHR_FILE_END&&writes[2].second==FileWrite::End);
   assert((events==std::vector<std::string>{"BLE init","server start","advertise"}));
  } else {
   // Subsequent cycles reuse the permanent stack with zero BLE init/server recreate!
   assert((events==std::vector<std::string>{"advertise"}));
  }
  assert(init("ignored"));assert(allocationIndex==3);
  s_file.open=true;s_notifPending=true;s_fileState=FileState::Active;
  s_filePath[0]='x';s_fileLastActivityMs=20;s_connCount=1;
  events.clear();deinit();
  assert((events==std::vector<std::string>{"adv stop","lock SPI","close file","unlock SPI","release","release","release"}));
  assert(live.empty()&&!s_notifMtx&&!s_fileMtx&&!s_chunkQ&&s_server&&s_stackReady&&!s_started);
  assert(!s_notifPending&&s_fileState==FileState::Idle&&!s_filePath[0]&&!s_fileLastActivityMs&&!s_connCount);
  const auto after=events.size();deinit();assert(events.size()==after);
 }
 assert(nimbleInits==1&&nimbleDeinits==0); // permanent controller initialized once, never torn down in runtime!
 assert(linkCreates==1&&linkEnables==7&&linkCloses==7);
 linkStorage=false;allocationIndex=0;events.clear();assert(!init("no-link")&&allocationIndex==0&&events.empty());linkStorage=true;
 s_suspended=true;assert(!init("held")&&allocationIndex==0);s_suspended=false;
 for(int i=0;i<1000;++i){
  allocationIndex=0;events.clear();writes.clear();
  assert(init("repeat"));deinit();assert(live.empty());
 }
 assert(nimbleInits==1&&nimbleDeinits==0);
 puts("PASS BLE allocation failures, retry, non-destructive suspend and 1000 zero-deinit radio cycles");
}
'''
checks=checks.replace('RECEIVER_TABLE',transfer[transfer.index('const hal::ble::FileReceiver receiver'):transfer.index('} }  // namespace')])
with tempfile.TemporaryDirectory(prefix='kami-ble-init-') as directory:
    path=Path(directory);cpp=path/'check.cpp';binary=path/'check'
    callbacks=source[source.index('static ServerCB s_serverCallbacks;'):source.index('// ---- main-loop processing')]
    cpp.write_text(prelude+defines+state+callbacks+helper+function('void configureFileReceiver(const FileReceiver& receiver)')+reserve+function('bool initPermanent(const char* device_name)')+function('bool init(const char* device_name)')+function('void suspend()')+function('void deinit()')+function('void shutdownForSleep(bool reserveBlock)')+function('void setReserveWhileStopped(bool reserve)')+checks)
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(cpp),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
