"""Compile real photo storage against faultable SD and upload queue operations."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
    root=Path(directory)
    def write(name,text):
        p=root/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(text)
    write('services/uploads.h',r'''#pragma once
#include <stddef.h>
#include <stdint.h>
struct Queue {struct Counts{};Counts counts(){return {};}uint32_t generatePath(const char*,const char*,char*,size_t);bool advanceImageSequenceAtLeast(uint32_t);bool enqueue(const char*,const char*,const char*,bool,uint32_t);};
namespace services {namespace uploads {bool ensureInit();Queue& queue();inline Queue* readyQueue(){return &queue();}}}
''')
    write('services/photo_upload_backlog.h','#include "services/uploads.h"\nnamespace services {namespace photo_upload_backlog {inline void changed(){}inline void saved(const Queue::Counts&) {}}}')
    write('services/gallery_receipt.h','#include <string>\nextern bool reviewHeld; extern std::string ownerRecorded; namespace services {namespace gallery_receipt {inline bool suppressed(const char*){return reviewHeld;}inline bool recordOwnerAtCapture(const char* p){ownerRecorded=p;return true;}}}')
    write('services/media_upload_index.h','namespace services {namespace media_upload_index {inline bool remember(const char*,const char*,const char*,bool,unsigned){return true;}}}')
    write('hal/hal_sd.h',r'''#pragma once
#include <stddef.h>
#include <stdint.h>
namespace hal {namespace sd {
bool ensureDir(const char*);bool ensureMediaMounted();bool mounted();bool exists(const char*);bool writeFile(const char*,const uint8_t*,size_t);struct FilePart{const uint8_t* data;size_t length;};bool writeFileParts(const char*,const FilePart*,size_t);bool removeFile(const char*);
struct DirectoryReader { void* handle = nullptr; };
enum class DirectoryResult { Entry, End, Error };
bool openDirectory(const char* path, DirectoryReader& reader);
DirectoryResult nextDirectoryEntry(DirectoryReader& reader, char* name, size_t capacity, bool& directory);
void closeDirectory(DirectoryReader& reader);
}}
''')
    write('core/board_time.h', '#pragma once\n#include <time.h>\nnamespace core {namespace time {bool isSynced();}}\n')
    write('main.cpp',r'''
#include "services/photo_storage.h"
#include "hal/hal_sd.h"
#include "services/uploads.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
bool synced=true,reviewHeld=false; uint32_t sentCapture=0; std::string ownerRecorded;
namespace core {namespace time {bool isSynced(){return synced;}}}
bool mounted=true,dirOk=true,initOk=true,writeOk=true,queueOk=true;
int initializes=0,directories=0,writes=0,deletes=0,queued=0;
uint32_t seq=42;std::string generated="/upload/IMG_00042.jpg";bool counting=false;int generatedCount=0;
std::map<std::string,std::string> files;Queue q;
namespace services {namespace uploads {bool ensureInit(){++initializes;return initOk;}Queue& queue(){return q;}}}
uint32_t Queue::generatePath(const char* prefix,const char* ext,char*out,size_t cap){assert(!strcmp(prefix,"IMG")&&!strcmp(ext,".jpg"));++generatedCount;
 if(counting){snprintf(out,cap,"/upload_queue/IMG_%05u.jpg",(unsigned)seq);return seq++;}
 snprintf(out,cap,"%s",generated.c_str());return seq;}
bool Queue::advanceImageSequenceAtLeast(uint32_t minNext){if(seq<minNext)seq=minNext;return true;}
bool Queue::enqueue(const char* kind,const char* path,const char* mime,bool remove,uint32_t capture){sentCapture=capture;++queued;assert(!strcmp(kind,"image")&&!strcmp(mime,"image/jpeg")&&!remove);assert(files.count(path));return queueOk;}
namespace hal {namespace sd {
bool mountSucceeds=true;bool openDirSucceeds=true;
bool ensureMediaMounted(){return ::mounted || (::mounted=mountSucceeds);}
bool mounted(){return ::mounted;}
bool ensureDir(const char*p){++directories;assert(!strcmp(p,"/photos"));return dirOk;}
bool exists(const char*p){return files.count(p);}
bool writeFile(const char*p,const uint8_t*data,size_t n){++writes;files[p]=writeOk?std::string((const char*)data,n):"partial";return writeOk;}
bool writeFileParts(const char*,const FilePart*,size_t){assert(false);return false;}
bool removeFile(const char*p){++deletes;return files.erase(p);}
struct DirState{std::map<std::string,std::string>::iterator it;};
bool openDirectory(const char* p, DirectoryReader& reader){if(!openDirSucceeds||strcmp(p,"/photos")!=0)return false;reader.handle=new DirState{files.begin()};return true;}
DirectoryResult nextDirectoryEntry(DirectoryReader& reader,char* name,size_t cap,bool& directory){
 auto* st=static_cast<DirState*>(reader.handle);
 while(st&&st->it!=files.end()){
  const std::string& full=st->it->first;++st->it;
  if(full.rfind("/photos/",0)!=0)continue;
  const std::string base=full.substr(8);
  snprintf(name,cap,"%s",base.c_str());directory=false;return DirectoryResult::Entry;
 }
 return DirectoryResult::End;
}
void closeDirectory(DirectoryReader& reader){delete static_cast<DirState*>(reader.handle);reader.handle=nullptr;}
}}
int main(){namespace photos=services::photos;
mounted=false;hal::sd::mountSucceeds=false;
assert(!photos::initialize() && initializes==0 && directories==0);
hal::sd::mountSucceeds=true;
assert(photos::initialize()&&mounted&&initializes==1&&directories==1);
initOk=false;assert(photos::initialize()&&directories==2);dirOk=false;assert(!photos::initialize());
assert(photos::available());mounted=false;assert(!photos::available());
auto target=photos::prepare();assert(target.valid()&&target.sequence==42&&!strcmp(target.path,"/photos/IMG_00042.jpg"));
assert(target.capturedAtUnix==0);photos::markCaptured(target);assert(target.capturedAtUnix>1700000000);
const auto captured=target.capturedAtUnix;
synced=false; // Losing time later must not overwrite the original capture.
uint8_t jpeg[]={0xff,0xd8,1,0xff,0xd9};
assert(photos::write(target,jpeg,sizeof(jpeg)));assert(files[target.path].size()==sizeof(jpeg));
assert(ownerRecorded==target.path); // owner recorded at save time
assert(photos::enqueue(target)&&queued==1&&sentCapture==captured);
queueOk=false;assert(photos::enqueue(target)&&files.count(target.path)&&sentCapture==captured);
reviewHeld=true;assert(!photos::enqueue(target)); // Failed approval-marker removal is not accepted backlog work.
reviewHeld=false;
auto unknown=target;photos::markCaptured(unknown);assert(unknown.capturedAtUnix==0);
assert(!photos::prepare().valid());assert(writes==1&&deletes==0); // collision leaves existing photo untouched
files.clear();ownerRecorded.clear();writeOk=false;assert(!photos::write(target,jpeg,sizeof(jpeg)));assert(files.empty()&&deletes==1);
assert(ownerRecorded.empty()); // no receipt for a photo that was not saved
seq=0;auto invalid=photos::prepare();assert(!invalid.valid());int beforeWrites=writes,beforeDeletes=deletes,beforeQueue=queued;
assert(!photos::write(invalid,jpeg,sizeof(jpeg))&&!photos::enqueue(invalid));assert(writes==beforeWrites&&deletes==beforeDeletes&&queued==beforeQueue);
seq=43;generated="/upload/";assert(!photos::prepare().valid());
generated=std::string(63,'x');assert(!photos::prepare().valid());
generated="IMG_00043.jpg";target=photos::prepare();assert(target.valid()&&!strcmp(target.path,"/photos/IMG_00043.jpg"));
// A sequence behind the card (lost/restored manifest): taken names are skipped, never
// overwritten, and the shot still saves (device: IMG_00063/64 existed, nextImg=62).
files.clear();counting=true;seq=62;files["/photos/IMG_00062.jpg"]="old";files["/photos/IMG_00063.jpg"]="old";
target=photos::prepare();assert(target.valid()&&target.sequence==64&&!strcmp(target.path,"/photos/IMG_00064.jpg"));
assert(files["/photos/IMG_00062.jpg"]=="old"&&files["/photos/IMG_00063.jpg"]=="old");
// High-water-mark scan: 16+ taken names in a row fast-forwards past highest existing photo on first collision.
files.clear();seq=100;for(unsigned i=100;i<120;++i){char p[40];snprintf(p,sizeof(p),"/photos/IMG_%05u.jpg",i);files[p]="old";}
generatedCount=0;target=photos::prepare();assert(target.valid()&&target.sequence==120&&generatedCount==2);
// Bounded fallback when /photos/ cannot be scanned: 16 taken names in a row is a failure, not an endless scan.
hal::sd::openDirSucceeds=false;seq=100;generatedCount=0;assert(!photos::prepare().valid()&&generatedCount==16);
hal::sd::openDirSucceeds=true;seq=120;target=photos::prepare();assert(target.valid()&&target.sequence==120);
}
''')
    subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined','-I'+str(root),'-I'+str(ROOT/'include'),str(ROOT/'src/services/photo_storage.cpp'),str(ROOT/'src/core/cine_exif.cpp'),str(root/'main.cpp'),'-o',str(root/'test')],check=True)
    subprocess.run([str(root/'test')],check=True)
print('PASS photo naming/metadata, owner recorded only for saved photos, collisions (skips taken names, bounded), path bounds, partial-write cleanup and queue-failure retention under sanitizers')
