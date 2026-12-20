"""Exercise the production durable index backed by single /kami/outbox.log with an in-memory SD fault fixture."""
from pathlib import Path
import subprocess, tempfile
root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
 p = Path(tmp)
 def write(name, text):
  f = p / name; f.parent.mkdir(parents=True, exist_ok=True); f.write_text(text)
 write('Arduino.h', '''#pragma once
#include <stdint.h>
#define pdMS_TO_TICKS(x) (x)
inline void vTaskDelay(unsigned){}
uint32_t millis();
''')
 write('esp_heap_caps.h', '''#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
extern bool failAllocation;
inline void* heap_caps_malloc(size_t n,int){return failAllocation?nullptr:malloc(n);}
inline void heap_caps_free(void*p){free(p);}
''')
 write('upload_queue.h', '''#pragma once
#include <string>
#include <set>
#define UPLOAD_QUEUE_MAX_ITEMS 20
#define UPLOAD_QUEUE_RESERVED_SLOTS 4
#define UPLOAD_QUEUE_CAPACITY (UPLOAD_QUEUE_MAX_ITEMS + UPLOAD_QUEUE_RESERVED_SLOTS)
class UploadQueue {public:
 std::set<std::string> items;bool running=false,paused=false;
 bool workerRunning(){return running;}bool uploadPaused(){return paused;}
 int size(){return items.size();}bool containsFile(const char*p){return items.count(p);}
 bool enqueue(const char*,const char*p,const char*,bool,unsigned,bool){items.insert(p);return true;}
};
''')
 write('services/video_upload_state.h', '''#pragma once
namespace core {namespace secrets {struct BackendRequest {int backend;};inline int backendConfig(){return 0;}inline BackendRequest backendRequest(){return {0};}}}
namespace services {namespace video_upload {bool binding(int,char (&)[65]);}}
''')
 write('services/video_upload_accounts.h', '''#pragma once
#include "services/video_upload_state.h"
namespace services {namespace video_upload_accounts {
enum class Access {Unavailable,SameAccount,UnknownAccount,Review,Send,Keep};
extern Access result;extern int reviews;
inline Access access(const core::secrets::BackendRequest&,const char*){return result;}
inline Access requestReview(const core::secrets::BackendRequest&){++reviews;return result;}
}}
''')
 write('services/gallery_receipt.h', '''#pragma once
#include <cstring>
namespace services {namespace gallery_receipt {
enum class Ownership {Unavailable,SentHere,Unowned,Mine,Declined,Foreign};
inline bool tracked(const char* p){return !strncmp(p,"/photos/",8)||!strncmp(p,"/videos/",8)||!strncmp(p,"/recordings/",12);}
struct Status {Ownership owner;bool suppressed,failed;};
Status inspect(const char*,bool);inline bool suppressed(const char*){return false;}Ownership adoptLegacyRequest(const char*,const char*);}}
''')
 write('hal/hal_sd.h', '''#pragma once
#include <stddef.h>
#include <stdint.h>
namespace hal {namespace sd {
bool fileInfo(const char*,size_t&,uint32_t&);
}}
''')
 write('main.cpp', r'''
#include "services/media_upload_index.h"
#include "services/outbox.h"
#include "services/video_upload_accounts.h"
#include "upload_queue.h"
#include "services/gallery_receipt.h"
#include "hal/hal_sd.h"
#include <map>
#include <vector>
#include <cstring>
#include <cassert>
#include <cstdio>
std::map<std::string,std::string> disk;std::set<std::string> confirmed,held;
std::map<std::string,services::gallery_receipt::Ownership> owners; // default: owned by this account
uint32_t now=0;bool failWrite=false,failRemove=false,failAllocation=false;unsigned reads=0;
uint32_t millis(){return now;}
const char* account="account";
namespace services {namespace video_upload_accounts {Access result=Access::Review;int reviews=0;}
namespace video_upload {bool binding(int,char (&out)[65]){strcpy(out,account);return true;}}
std::set<std::string> failedMedia;
namespace gallery_receipt {static Ownership classify(const char*p,bool){if(::confirmed.count(p))return Ownership::SentHere;auto i=owners.find(p);return i==owners.end()?Ownership::Mine:i->second;}
Status inspect(const char*p,bool upgrade){return {classify(p,upgrade),held.count(p)>0,failedMedia.count(p)>0};}
Ownership adoptLegacyRequest(const char* p,const char* binding){assert(binding&&binding[0]);return owners[std::string(p)+"#legacy"]==Ownership::Foreign?Ownership::Foreign:Ownership::Mine;}}}
namespace hal {namespace sd {
bool fileInfo(const char*p,size_t&n,uint32_t&m){++reads;auto i=disk.find(p);if(i==disk.end())return false;n=i->second.size();m=42;return true;}
}}

static bool ioMounted(){return true;}
static bool ioEnsureDir(const char*){return true;}
static bool ioExists(const char* p){return disk.count(p)>0u;}
static size_t ioReadAll(const char* p,char* b,size_t n){++reads;auto i=disk.find(p);if(i==disk.end()||n==0u)return 0u;size_t sz=i->second.size();if(sz>=n)sz=n-1u;memcpy(b,i->second.data(),sz);b[sz]=0;return sz;}
static bool ioAppend(const char* p,const uint8_t* b,size_t n){if(failWrite||failRemove)return false;disk[p].append(reinterpret_cast<const char*>(b),n);return true;}
static bool ioSwap(const char* tmp,const char* bak,const char* dst,const uint8_t* b,size_t n){if(failWrite||failRemove)return false;disk[tmp]=std::string(reinterpret_cast<const char*>(b),n);if(disk.count(dst)){disk[bak]=disk[dst];disk.erase(dst);}disk[dst]=disk[tmp];disk.erase(tmp);disk.erase(bak);return true;}
static bool ioPromote(const char* bak,const char* dst){if(!disk.count(dst)&&disk.count(bak)){disk[dst]=disk[bak];disk.erase(bak);}return true;}
static bool ioRunAsync(void(*fn)(void*),void* ctx){if(fn)fn(ctx);return true;}
static bool ioRunSync(bool(*fn)(void*),void* ctx,uint32_t){return fn?fn(ctx):false;}
static uint32_t ioNowMs(){return now;}
static const services::outbox::IoBackend kIo={
 ioMounted,ioEnsureDir,ioExists,ioReadAll,ioAppend,ioSwap,ioPromote,ioRunAsync,ioRunSync,ioNowMs,
 nullptr,nullptr,nullptr,nullptr,ioAppend
};

void assertNoLegacyPendingFiles(){
 for(const auto& kv:disk){
  assert(kv.first.find("/upload_pending/")==std::string::npos);
  assert(kv.first.find(".pending")==std::string::npos);
 }
}
void ticks(UploadQueue&q){for(int i=0;i<30;++i){now+=250;services::media_upload_index::tick(q);}}
int main(){using namespace services::media_upload_index;
 services::outbox::setIoBackendForTest(&kIo);
 services::outbox::resetForTest();
 assert(services::outbox::init());

 disk["/photos/a.jpg"]="jpeg";failAllocation=true;assert(!remember("image","/photos/a.jpg","image/jpeg",false,123));assert(disk.size()==1);failAllocation=false;
 assert(remember("image","/photos/a.jpg","image/jpeg",false,123));
 assertNoLegacyPendingFiles();
 assert(disk.count(services::outbox::kOutboxLogPath)==1u);

 UploadQueue q;q.running=true;unsigned before=reads;ticks(q);assert(reads==before&&q.items.empty());
 q.running=false;ticks(q);assert(q.items.count("/photos/a.jpg"));
 // A failed transfer leaves the pending record; a fresh queue recovers it across simulated reboot.
 services::outbox::resetForTest();assert(services::outbox::init());
 UploadQueue reboot;ticks(reboot);assert(reboot.items.count("/photos/a.jpg"));
 failRemove=true;assert(!forget("/photos/a.jpg"));failRemove=false;
 confirmed.insert("/photos/a.jpg");assert(forget("/photos/a.jpg"));UploadQueue complete;ticks(complete);assert(complete.items.empty());

 disk["/photos/b.jpg"]="jpeg";failWrite=true;assert(!remember("image","/photos/b.jpg","image/jpeg",false,124));failWrite=false;
 ticks(complete);assert(complete.items.empty()); // Failed write cannot schedule media.
 assert(remember("image","/photos/b.jpg","image/jpeg",false,124));ticks(complete);assert(complete.items.count("/photos/b.jpg"));
 assert(!prepareMutation("/photos",false)); // Overflow participates in mutation protection.
 disk["/photos/b.jpg"]="replacement bytes";UploadQueue replaced;ticks(replaced);assert(replaced.items.empty());
 assert(prepareMutation("/photos",true));

 disk["/videos/old.avi"]="avi";assert(remember("video","/videos/old.avi","video/x-msvideo",false,0));
 account="new-account";UploadQueue videos;
 // The receipt decides, not the key recorded with the request (spec: media-sync-ownership).
 using O=services::gallery_receipt::Ownership;
 owners["/videos/old.avi"]=O::Foreign;ticks(videos);assert(videos.items.empty());   // waits for the adoption prompt
 owners["/videos/old.avi"]=O::Declined;ticks(videos);assert(videos.items.empty());
 owners["/videos/old.avi"]=O::Mine;ticks(videos);assert(videos.items.count("/videos/old.avi")); // adopted
 UploadQueue unowned;owners["/videos/old.avi"]=O::Unowned;ticks(unowned);assert(unowned.items.count("/videos/old.avi"));
 // Unowned but recorded by another account's key: migration makes it that account's.
 UploadQueue legacyOther;owners["/videos/old.avi#legacy"]=O::Foreign;ticks(legacyOther);assert(legacyOther.items.empty());
 owners.erase("/videos/old.avi#legacy");
 assert(services::video_upload_accounts::reviews==0);
 // Delivered media retires its request; held media too.
 confirmed.insert("/videos/old.avi");UploadQueue done;ticks(done);assert(done.items.empty());
 // Media whose failure is recorded leaves the index; failed_media retries it.
 disk["/photos/f.jpg"]="jpeg";assert(remember("image","/photos/f.jpg","image/jpeg",false,1));services::failedMedia.insert("/photos/f.jpg");
 {UploadQueue none;ticks(none);assert(none.items.empty());services::failedMedia.clear();ticks(none);assert(none.items.empty());}
 // Untracked fixtures keep the recorded-key check.
 disk["/upload_queue/test-x.jpg"]="jpeg";account="account";assert(remember("image","/upload_queue/test-x.jpg","image/jpeg",false,1));
 account="other";UploadQueue fixtures;ticks(fixtures);assert(!fixtures.items.count("/upload_queue/test-x.jpg"));
 account="account";ticks(fixtures);assert(fixtures.items.count("/upload_queue/test-x.jpg"));

 assertNoLegacyPendingFiles();
 services::outbox::resetForTest();
 services::outbox::setIoBackendForTest(nullptr);
 puts("PASS durable index (Single Outbox): pending persistence, reboot recovery, failure retention, completion removal, write fault rejection, changed source rejection, no active-worker discovery, receipt ownership, ZERO legacy .pending files");
}
''')
 binary = p / 'check'
 subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', '-I' + tmp, '-I' + str(root / 'include'),
                 str(root / 'src/services/outbox.cpp'),
                 str(root / 'src/services/media_upload_index.cpp'),
                 str(p / 'main.cpp'), '-o', str(binary)], check=True)
 subprocess.run([str(binary)], check=True)
