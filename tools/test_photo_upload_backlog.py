"""Compile the real SD backlog owner with bounded fake storage and queue.

Tests overflow, refill, receipts, cancellation, failed admission and cached UI.
Device SPI timing and backend delivery are tested separately.
"""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as temp:
    p=Path(temp)
    def write(name,body):
        f=p/name;f.parent.mkdir(parents=True,exist_ok=True);f.write_text(body)
    write('Arduino.h',r'''#pragma once
#include <cstdint>
#include <mutex>
using portMUX_TYPE=std::mutex;
#define portMUX_INITIALIZER_UNLOCKED {}
#define portENTER_CRITICAL(p) (p)->lock()
#define portEXIT_CRITICAL(p) (p)->unlock()
struct Logger {template<class... T>void printf(const char*,T...) {}};extern Logger Serial;
uint32_t millis();
''')
    write('upload_queue.h',r'''#pragma once
#include <cstdint>
#include <string>
#include <set>
#define UPLOAD_QUEUE_MAX_ITEMS 20
struct QueueItem {char filePath[96],id[32];};
struct UploadQueue {
 struct Counts {int total=0,photos=0;uint32_t confirmedPhotos=0;};
 std::set<std::string> items;uint32_t confirmed=0;bool paused=false,fail=false;
 int size()const{return items.size();}bool containsFile(const char*p)const{return items.count(p);}
 bool uploadPaused()const{return paused;}bool workerRunning()const{return false;}
 Counts counts()const{return {size(),size(),confirmed};}
 bool enqueue(const char*,const char*,const char*,bool,uint32_t,bool);
};
''')
    write('hal/hal_sd.h',r'''#pragma once
#include <cstddef>
namespace hal {namespace sd {
struct DirectoryReader {void* handle=nullptr;};enum class DirectoryResult{Entry,End,Error};
bool mounted();bool exists(const char*);bool openDirectory(const char*,DirectoryReader&);
size_t readFile(const char*,char*,size_t);
DirectoryResult nextDirectoryEntry(DirectoryReader&,char*,size_t,bool&);void closeDirectory(DirectoryReader&);
}}
''')
    write('core/secrets.h',r'''#pragma once
#include <cstdint>
namespace core {namespace secrets {struct Request{uint32_t revision;};Request backendRequest();}}
''')
    write('main.cpp',r'''
#include "Arduino.h"
#include "services/photo_upload_backlog.h"
#include "services/gallery_receipt.h"
#include "hal/hal_sd.h"
#include "core/secrets.h"
#include "core/cine_exif.h"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <vector>
#include <algorithm>
Logger Serial;uint32_t now=0,account=1;unsigned reads=0,opens=0;bool sd=true,openOk=true,closeOk=true;
uint8_t jpeg[1024]={0xff,0xd8};size_t jpegBytes=0;uint32_t expectedCapture=0;
std::vector<std::string> files;std::set<std::string> receipts,held;size_t cursor=0;
uint32_t millis(){return now;}
namespace core {namespace secrets {Request backendRequest(){return {account};}}}
namespace services {namespace gallery_receipt {
bool confirmed(const char*p){return receipts.count(p);}bool suppressed(const char*p){return held.count(p);}
}}
namespace hal {namespace sd {
bool mounted(){return ::sd;}bool exists(const char*){return openOk;}
size_t readFile(const char*,char* out,size_t cap){assert(jpegBytes<cap);memcpy(out,jpeg,jpegBytes);return jpegBytes;}
bool openDirectory(const char*,DirectoryReader&d){assert(!d.handle);++opens;if(!openOk)return false;cursor=0;d.handle=&cursor;return true;}
DirectoryResult nextDirectoryEntry(DirectoryReader&,char*n,size_t cap,bool&dir){++reads;dir=false;if(cursor==files.size())return DirectoryResult::End;assert(files[cursor].size()<cap);strcpy(n,files[cursor++].c_str());return DirectoryResult::Entry;}
void closeDirectory(DirectoryReader&d){if(closeOk)d.handle=nullptr;}
}}
bool UploadQueue::enqueue(const char*kind,const char*p,const char*mime,bool owned,uint32_t stamp,bool automatic){
 assert(!strcmp(kind,"image")&&!strcmp(mime,"image/jpeg")&&!owned&&stamp==expectedCapture&&automatic);
 assert(size()<20);if(fail||held.count(p))return false;assert(!containsFile(p));items.insert(p);return true;
}
void ticks(UploadQueue&q,unsigned n=40){for(unsigned i=0;i<n;++i){now+=250;unsigned before=reads;services::photo_upload_backlog::tick(q);assert(reads-before<=4);assert(q.size()<=20);}}
int main(){
 using namespace services::photo_upload_backlog;
 for(int i=0;i<37;++i){char name[32];snprintf(name,sizeof(name),"IMG_%05d.jpg",i);files.emplace_back(name);}
 std::reverse(files.begin(),files.end());files.push_back("notes.txt");
 UploadQueue q;q.paused=true;ticks(q);assert(!reads&&q.size()==0);q.paused=false;
 q.fail=true;ticks(q);assert(q.size()==0&&pending(q.counts())==37);q.fail=false;
 changed();ticks(q);assert(q.size()==20&&pending(q.counts())==37);
 const auto beforeReads=reads;for(int i=0;i<100;++i)assert(pending(q.counts())==37);assert(reads==beforeReads);
 q.paused=true;saved(q.counts());assert(pending(q.counts())==38&&reads==beforeReads);
 // A new capture deleted before the next scan is reconciled back to 37.
 q.paused=false;changed();ticks(q);assert(pending(q.counts())==37);
 // Transient lookup/open failure must not replace the backlog with queue size.
 changed();closeOk=false;ticks(q,1);changed();ticks(q,2);assert(pending(q.counts())==37);
 closeOk=true;openOk=false;changed();ticks(q);assert(pending(q.counts())==37);
 openOk=true;changed();ticks(q);assert(pending(q.counts())==37);
 unsigned delivered=0;
 while(!q.items.empty()) {
   auto path=*q.items.begin();receipts.insert(path);q.items.erase(path);++q.confirmed;++delivered;
   ticks(q);assert(pending(q.counts())==37-delivered);
 }
 assert(delivered==37&&receipts.size()==37&&pending(q.counts())==0);
 // Durable receipts survive a new queue instance and repeated reconciliation.
 UploadQueue reboot;changed();ticks(reboot);assert(reboot.size()==0&&pending(reboot.counts())==0);
 receipts.clear();held.insert("/photos/IMG_00000.jpg");++account;changed();ticks(reboot);
 assert(reboot.size()==20&&pending(reboot.counts())==36&&!reboot.containsFile("/photos/IMG_00000.jpg"));
 const auto saved=reads;sd=false;ticks(reboot);assert(reads==saved);sd=true;
 // Overflow discovery recovers UTC from the original, not current wall time.
 reboot.items.clear();expectedCapture=1700000000;
 core::cine::ExifInfo info{"fixture","Natural",1000,2048,1536,true,expectedCapture};
 jpegBytes=2+core::cine::buildExif(jpeg+2,sizeof(jpeg)-4,info);jpeg[jpegBytes++]=0xff;jpeg[jpegBytes++]=0xd9;
 changed();ticks(reboot);assert(reboot.size()==20);
 puts("PASS 37 photos / 20 slots, bounded scans, failed admission, refill to completion, cached count, receipts/reboot, cancellation and SD absence");
}
''')
    binary=p/'check'
    subprocess.run(['c++','-std=c++17','-I'+temp,'-I'+str(ROOT/'include'),str(ROOT/'src/services/photo_upload_backlog.cpp'),str(ROOT/'src/core/cine_exif.cpp'),str(p/'main.cpp'),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
