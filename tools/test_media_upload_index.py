"""Exercise the production durable index with an in-memory SD fault fixture."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
 p=Path(tmp)
 def write(name,text):
  f=p/name;f.parent.mkdir(parents=True,exist_ok=True);f.write_text(text)
 write('Arduino.h','''#pragma once
#include <stdint.h>
#define pdMS_TO_TICKS(x) (x)
inline void vTaskDelay(unsigned){}
uint32_t millis();
''')
 write('esp_heap_caps.h','''#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
extern bool failAllocation;
inline void* heap_caps_malloc(size_t n,int){return failAllocation?nullptr:malloc(n);}
inline void heap_caps_free(void*p){free(p);}
''')
 write('upload_queue.h','''#pragma once
#include <string>
#include <set>
#define UPLOAD_QUEUE_MAX_ITEMS 20
class UploadQueue {public:
 std::set<std::string> items;bool running=false,paused=false;
 bool workerRunning(){return running;}bool uploadPaused(){return paused;}
 int size(){return items.size();}bool containsFile(const char*p){return items.count(p);}
 bool enqueue(const char*,const char*p,const char*,bool,unsigned,bool){items.insert(p);return true;}
};
''')
 write('services/video_upload_state.h','''#pragma once
namespace core {namespace secrets {inline int backendConfig(){return 0;}}}
namespace services {namespace video_upload {bool binding(int,char (&)[65]);}}
''')
 write('services/gallery_receipt.h','''#pragma once
namespace services {namespace gallery_receipt {bool confirmed(const char*);bool suppressed(const char*);}}
''')
 write('hal/hal_sd.h','''#pragma once
#include <stddef.h>
#include <stdint.h>
namespace hal {namespace sd {
struct DirectoryReader{void* handle=nullptr;};enum class DirectoryResult{Entry,End,Error};
bool fileInfo(const char*,size_t&,uint32_t&);bool exists(const char*);bool ensureDir(const char*);
bool writeFile(const char*,const uint8_t*,size_t);bool removeFile(const char*);bool replaceFile(const char*,const char*);
size_t readFile(const char*,char*,size_t);bool openDirectory(const char*,DirectoryReader&);
DirectoryResult nextDirectoryEntry(DirectoryReader&,char*,size_t,bool&);void closeDirectory(DirectoryReader&);
}}
''')
 write('main.cpp',r'''
#include "services/media_upload_index.h"
#include "upload_queue.h"
#include "hal/hal_sd.h"
#include <map>
#include <vector>
#include <cstring>
#include <cassert>
#include <cstdio>
std::map<std::string,std::string> disk;std::set<std::string> confirmed,held;
uint32_t now=0;bool failWrite=false,failRemove=false,failAllocation=false;unsigned reads=0;
uint32_t millis(){return now;}
namespace services {namespace video_upload {bool binding(int,char (&out)[65]){strcpy(out,"account");return true;}}
namespace gallery_receipt {bool confirmed(const char*p){return ::confirmed.count(p);}bool suppressed(const char*p){return held.count(p);}}}
namespace hal {namespace sd {
bool fileInfo(const char*p,size_t&n,uint32_t&m){auto i=disk.find(p);if(i==disk.end())return false;n=i->second.size();m=42;return true;}
bool exists(const char*p){return !strcmp(p,"/upload_pending")||disk.count(p);}bool ensureDir(const char*){return true;}
bool writeFile(const char*p,const uint8_t*b,size_t n){disk[p]=std::string((const char*)b,failWrite?n/2:n);return !failWrite;}
bool removeFile(const char*p){if(failRemove)return false;disk.erase(p);return true;}
bool replaceFile(const char*a,const char*b){disk[b]=disk[a];disk.erase(a);return true;}
size_t readFile(const char*p,char*b,size_t n){++reads;auto i=disk.find(p);if(i==disk.end())return 0;size_t size=i->second.size();if(size>=n)size=n-1;memcpy(b,i->second.data(),size);b[size]=0;return size;}
struct Cursor{std::vector<std::string> names;size_t at=0;};
bool openDirectory(const char*,DirectoryReader&d){auto*c=new Cursor;for(auto&i:disk)if(i.first.find("/upload_pending/")==0)c->names.push_back(i.first.substr(16));d.handle=c;return true;}
DirectoryResult nextDirectoryEntry(DirectoryReader&d,char*n,size_t cap,bool&dir){auto*c=(Cursor*)d.handle;if(c->at==c->names.size())return DirectoryResult::End;snprintf(n,cap,"%s",c->names[c->at++].c_str());dir=false;return DirectoryResult::Entry;}
void closeDirectory(DirectoryReader&d){delete (Cursor*)d.handle;d.handle=nullptr;}
}}
void ticks(UploadQueue&q){for(int i=0;i<30;++i){now+=250;services::media_upload_index::tick(q);}}
int main(){using namespace services::media_upload_index;
 disk["/photos/a.jpg"]="jpeg";failAllocation=true;assert(!remember("image","/photos/a.jpg","image/jpeg",false,123));assert(disk.size()==1);failAllocation=false;
 assert(remember("image","/photos/a.jpg","image/jpeg",false,123));
 UploadQueue q;q.running=true;unsigned before=reads;ticks(q);assert(reads==before&&q.items.empty());
 q.running=false;ticks(q);assert(q.items.count("/photos/a.jpg"));
 // A failed transfer leaves the pending record; a fresh queue recovers it.
 UploadQueue reboot;ticks(reboot);assert(reboot.items.count("/photos/a.jpg"));
 failRemove=true;assert(!forget("/photos/a.jpg"));failRemove=false;
 confirmed.insert("/photos/a.jpg");assert(forget("/photos/a.jpg"));UploadQueue complete;ticks(complete);assert(complete.items.empty());
 disk["/photos/b.jpg"]="jpeg";failWrite=true;assert(!remember("image","/photos/b.jpg","image/jpeg",false,124));failWrite=false;
 ticks(complete);assert(complete.items.empty()); // Torn record cannot schedule media.
 assert(remember("image","/photos/b.jpg","image/jpeg",false,124));ticks(complete);assert(complete.items.count("/photos/b.jpg"));
 assert(!prepareMutation("/photos",false)); // Overflow participates in mutation protection.
 disk["/photos/b.jpg"]="replacement bytes";UploadQueue replaced;ticks(replaced);assert(replaced.items.empty());
 assert(prepareMutation("/photos",true));
 puts("PASS durable index: pending persistence, fresh-queue recovery, failure retention, completion removal, torn record rejection, changed source rejection, no active-worker discovery");
}
''')
 binary=p/'check'
 subprocess.run(['c++','-std=c++17','-I'+tmp,'-I'+str(root/'include'),str(root/'src/services/media_upload_index.cpp'),str(p/'main.cpp'),'-o',str(binary)],check=True)
 subprocess.run([str(binary)],check=True)
