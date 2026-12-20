"""Real queue tick: avoid spending HTTPS retry turns before the boot clock is valid."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
s=(root/'src/upload_queue.cpp').read_text()
def block(marker):
 a=s.index(marker);b=s.index('{',a)+1;depth=1
 while depth:depth+=(s[b]=='{')-(s[b]=='}');b+=1
 return s[a:b]
methods=block('void UploadQueue::tick() {')+'\n'+block('bool UploadQueue::hasWorkReady() {')
with tempfile.TemporaryDirectory() as temp:
 p=Path(temp)
 (p/'test.cpp').write_text(r'''
#include <cassert>
#include <cstdint>
#include <cstring>
bool synced=false;const char* backend="https://api.kami.so";const char* key="fixture-key";
uint32_t millis(){return 1000;}
namespace upload_queue_policy {inline bool deadlinePending(uint32_t now,uint32_t at){return at!=0 && int32_t(at-now)>0;}}
namespace core {namespace time {bool isSynced(){return synced;}} namespace secrets {struct Config {const char* url;const char* apiKey;};Config backendConfig(){return {backend,key};}struct Request{uint32_t revision;};uint32_t credentials=1;Request backendRequest(){return {credentials};}}}
struct MutexGuard {bool taken=true;MutexGuard(int){}};
bool known=true;namespace services {namespace video_upload_accounts {bool identityKnown(){return known;}}}
constexpr int WL_CONNECTED=1;struct Wifi {int state=1;int status(){return state;}} WiFi;
namespace hal {namespace wifi {inline bool connected(){return WiFi.status()==WL_CONNECTED;}}}
struct UploadQueue {bool m_initialized=true,m_uploadPaused=false,running=false,runnable=true,gallery=false;uint32_t m_nextWorkerStartAt=0,m_nextNetworkRetryAt=0,m_signInRevision=1;uint8_t m_signInRefusals=0;int m_mutex=0;int notified=0;bool nextRunnableIsGalleryMedia(){return gallery;}bool workerRunning(){return running;}bool hasRunnableItem(){return runnable;}void notifyWorker(){++notified;}bool hasWorkReady();void tick();};
''' + methods + r'''
int main(){
 UploadQueue q;q.tick();assert(!q.notified);synced=true;q.tick();assert(q.notified==1);
 synced=false;backend="http://127.0.0.1:8080";q.tick();assert(q.notified==2);
 backend="https://api.kami.so";q.running=true;q.tick();assert(q.notified==2);
 q.m_uploadPaused=true;q.tick();assert(q.notified==2);q.running=false;synced=true;q.tick();assert(q.notified==2);
 q.m_uploadPaused=false;WiFi.state=0;q.tick();assert(q.notified==2);WiFi.state=1;
 q.runnable=false;q.tick();assert(q.notified==2);q.runnable=true;q.m_initialized=false;q.tick();assert(q.notified==2);
 // Gallery media waits for the account identity; receipt-less fixtures do not.
 q.m_initialized=true;q.gallery=true;known=false;q.tick();assert(q.notified==2);
 known=true;q.tick();assert(q.notified==3);
 q.gallery=false;known=false;q.tick();assert(q.notified==4);
 // Missing API key or pending backoff deadline defers admission without waking worker.
 key="";q.tick();assert(q.notified==4);key="fixture-key";
 q.m_nextWorkerStartAt=5000;q.tick();assert(q.notified==4);q.m_nextWorkerStartAt=0;q.tick();assert(q.notified==5);
 // Kami refused the account: the pause lasts until its deadline or new credentials.
 q.m_signInRefusals=3;q.m_nextNetworkRetryAt=9000;q.tick();assert(q.m_nextNetworkRetryAt==9000&&q.m_signInRefusals==3);
 core::secrets::credentials=2;q.tick();assert(!q.m_nextNetworkRetryAt&&!q.m_signInRefusals);
}
''')
 subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('PASS real queue clock admission: HTTPS waits without a retry, plain HTTP works, running/paused/offline/empty/uninitialized behavior preserved')
