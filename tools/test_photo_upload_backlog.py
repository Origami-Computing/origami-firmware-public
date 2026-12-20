"""Compile the real SD discovery owner with bounded fake storage and queue.

Tests overflow, refill, receipts, cancellation, failed admission and cached UI,
plus the receipt ownership rules (docs/architecture/media-sync-ownership.md):
videos, unowned claim, another account's media, adoption Yes/No/re-offer and
identity-change rescans. Device SPI timing and backend delivery are separate.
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
#define UPLOAD_QUEUE_RESERVED_SLOTS 4
#define UPLOAD_QUEUE_CAPACITY (UPLOAD_QUEUE_MAX_ITEMS + UPLOAD_QUEUE_RESERVED_SLOTS)
struct QueueItem {char filePath[96],id[32];};
struct UploadQueue {
 struct Counts {int total=0,photos=0;uint32_t confirmedPhotos=0;};
 std::set<std::string> items;uint32_t confirmed=0;bool paused=false,fail=false;
 int size()const{return items.size();}bool containsFile(const char*p)const{return items.count(p);}
 bool uploadPaused()const{return paused;}bool workerRunning()const{return false;}
 bool hasSlotFor(bool)const{return size()<UPLOAD_QUEUE_CAPACITY;}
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
    write('services/video_upload_accounts.h',r'''#pragma once
#include <cstdint>
namespace services {namespace video_upload_accounts {uint32_t revision();bool identityKnown();}}
''')
    write('main.cpp',r'''
#include "Arduino.h"
#include "services/photo_upload_backlog.h"
#include "services/gallery_receipt.h"
#include "services/video_upload_accounts.h"
#include "hal/hal_sd.h"
#include "core/secrets.h"
#include "core/cine_exif.h"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <map>
#include <vector>
#include <algorithm>
Logger Serial;uint32_t now=0,account=1,identity=1;unsigned reads=0,opens=0;bool sd=true,openOk=true,closeOk=true;
uint8_t jpeg[1024]={0xff,0xd8};size_t jpegBytes=0;uint32_t expectedCapture=0;
std::map<std::string,std::vector<std::string>> folders;   // "/photos", "/videos" -> names
std::set<std::string> receipts,held;
std::map<std::string,char> owner;   // 'F' another account, 'D' declined here, 'U' unowned; absent = this account's
std::vector<std::string>* listing=nullptr;size_t cursor=0;int claims=0;
int unownedClaims=0;std::set<std::string> ownedOnReread;
uint32_t millis(){return now;}
namespace core {namespace secrets {Request backendRequest(){return {account};}}}
namespace services {
bool known=true;
namespace video_upload_accounts {uint32_t revision(){return identity;}bool identityKnown(){return known;}}
namespace gallery_receipt {
Ownership classify(const char*p,bool upgrade){assert(upgrade);if(receipts.count(p))return Ownership::SentHere;
 auto i=owner.find(p);if(i==owner.end())return Ownership::Mine;
 return i->second=='F'?Ownership::Foreign:i->second=='D'?Ownership::Declined:Ownership::Unowned;}
bool claim(const char*p){++claims;owner.erase(p);return true;}
// Re-reads under the lock: refuses media whose receipt turns out to have an owner.

bool claimUnowned(const char*p){++unownedClaims;if(ownedOnReread.count(p))return false;owner.erase(p);return true;}
bool decline(const char*p){owner[p]='D';return true;}
std::set<std::string> failedHere;
Status inspect(const char*p,bool upgrade){Status s;s.owner=classify(p,upgrade);s.suppressed=held.count(p);s.failed=failedHere.count(p);return s;}
}}
namespace hal {namespace sd {
bool mounted(){return ::sd;}bool exists(const char* path){return openOk&&folders.count(path);}
size_t readFile(const char*,char* out,size_t cap){assert(jpegBytes<cap);memcpy(out,jpeg,jpegBytes);return jpegBytes;}
bool openDirectory(const char* path,DirectoryReader&d){assert(!d.handle);++opens;if(!openOk||!folders.count(path))return false;listing=&folders[path];cursor=0;d.handle=&cursor;return true;}
DirectoryResult nextDirectoryEntry(DirectoryReader&,char*n,size_t cap,bool&dir){++reads;dir=false;if(cursor==listing->size())return DirectoryResult::End;assert((*listing)[cursor].size()<cap);strcpy(n,(*listing)[cursor++].c_str());return DirectoryResult::Entry;}
void closeDirectory(DirectoryReader&d){if(closeOk)d.handle=nullptr;}
}}
bool UploadQueue::enqueue(const char*kind,const char*p,const char*mime,bool owned,uint32_t stamp,bool automatic){
 const bool video=!strncmp(p,"/videos/",8);
 assert(video ? (!strcmp(kind,"video")&&!strcmp(mime,"video/x-msvideo")&&stamp==0)
              : (!strcmp(kind,"image")&&!strcmp(mime,"image/jpeg")&&stamp==expectedCapture));
 assert(!owned&&automatic);
 assert(size()<UPLOAD_QUEUE_CAPACITY);if(fail||held.count(p))return false;assert(!containsFile(p));items.insert(p);return true;
}
void ticks(UploadQueue&q,unsigned n=40){for(unsigned i=0;i<n;++i){now+=250;unsigned before=reads;services::photo_upload_backlog::tick(q);assert(reads-before<=4);assert(q.size()<=UPLOAD_QUEUE_CAPACITY);}}
void deliverAll(UploadQueue& q){while(!q.items.empty()){auto path=*q.items.begin();receipts.insert(path);q.items.erase(path);++q.confirmed;ticks(q);}}
int main(){
 using namespace services::photo_upload_backlog;
 auto& photos=folders["/photos"];
 for(int i=0;i<37;++i){char name[32];snprintf(name,sizeof(name),"IMG_%05d.jpg",i);photos.emplace_back(name);}
 std::reverse(photos.begin(),photos.end());photos.push_back("notes.txt");
 UploadQueue q;q.paused=true;ticks(q);assert(!reads&&q.size()==0);q.paused=false;
 // Identity unknown (no /api/profile yet): nothing can be decided, so no scan at all.
 services::known=false;ticks(q);assert(!reads&&!opens&&q.size()==0);services::known=true;
 q.fail=true;ticks(q);assert(q.size()==0&&pending(q.counts())==37);q.fail=false;
 changed();ticks(q);assert(q.size()==UPLOAD_QUEUE_CAPACITY&&pending(q.counts())==37);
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
 assert(reboot.size()==UPLOAD_QUEUE_CAPACITY&&pending(reboot.counts())==36&&!reboot.containsFile("/photos/IMG_00000.jpg"));
 const auto saved=reads;sd=false;ticks(reboot);assert(reads==saved);sd=true;
 // Overflow discovery recovers UTC from the original, not current wall time.
 reboot.items.clear();expectedCapture=1700000000;
 core::cine::ExifInfo info{"fixture","Natural",1000,2048,1536,true,expectedCapture};
 jpegBytes=2+core::cine::buildExif(jpeg+2,sizeof(jpeg)-4,info);jpeg[jpegBytes++]=0xff;jpeg[jpegBytes++]=0xd9;
 changed();ticks(reboot);assert(reboot.size()==UPLOAD_QUEUE_CAPACITY);

 // ---- Receipt ownership (spec) ----
 // Start clean: every photo delivered to this account, no queue.
 UploadQueue m;held.clear();for(auto& n:photos)receipts.insert("/photos/"+n);changed();ticks(m);
 assert(m.size()==0&&pending(m.counts())==0&&adoption().foreign==0);
 // Videos are discovered too; an unfinished capture (.avi.part) is not.
 folders["/videos"]={"VID_C_00001.avi","VID_C_00002.avi.part"};changed();ticks(m);
 assert(m.containsFile("/videos/VID_C_00001.avi")&&!m.containsFile("/videos/VID_C_00002.avi.part")&&pending(m.counts())==1);
 deliverAll(m);assert(pending(m.counts())==0);
 // Media saved signed out (or by older firmware) is claimed by this account, then queued.
 receipts.erase("/photos/IMG_00001.jpg");owner["/photos/IMG_00001.jpg"]='U';claims=0;changed();ticks(m);
 assert(claims==0&&unownedClaims==1&&m.containsFile("/photos/IMG_00001.jpg")&&!owner.count("/photos/IMG_00001.jpg"));
 deliverAll(m);
 // Device 2026-12-02: a delivered photo of another account looked unowned (failed read)
 // and was claimed and uploaded. The claim re-reads; an owner found then means no claim
 // and nothing queued.
 receipts.erase("/photos/IMG_00001.jpg");owner["/photos/IMG_00001.jpg"]='U';ownedOnReread.insert("/photos/IMG_00001.jpg");
 changed();ticks(m);
 assert(unownedClaims==2&&claims==0&&!m.containsFile("/photos/IMG_00001.jpg")&&m.size()==0);
 ownedOnReread.clear();owner.erase("/photos/IMG_00001.jpg");receipts.insert("/photos/IMG_00001.jpg");changed();ticks(m);
 // Another account's media: never queued or counted on the badge; counted for the prompt.
 for(const char* f:{"/photos/IMG_00002.jpg","/photos/IMG_00003.jpg","/videos/VID_C_00001.avi"}){receipts.erase(f);owner[f]='F';}
 receipts.erase("/photos/IMG_00004.jpg");owner["/photos/IMG_00004.jpg"]='D';
 const unsigned scansBefore=adoption().scans;changed();ticks(m);
 assert(m.size()==0&&pending(m.counts())==0);
 assert(adoption().foreign==3&&adoption().declined==1&&adoption().scans>scansBefore);
 // "No": every such file is declined for this account, then never offered again.
 requestAdoption(false,false);assert(adoptionPending());ticks(m);
 assert(!adoptionPending()&&adoption().foreign==0&&adoption().declined==4&&m.size()==0);
 // Settings "Find photos from other accounts" + "Yes": declined files are claimed and queued.
 requestAdoption(true,true);ticks(m);
 assert(!adoptionPending()&&adoption().foreign==0&&adoption().declined==0&&m.size()==4&&pending(m.counts())==4);
 deliverAll(m);
 // Prompt "Yes" (not including declined): only undecided files are claimed.
 owner["/photos/IMG_00005.jpg"]='F';receipts.erase("/photos/IMG_00005.jpg");
 owner["/photos/IMG_00006.jpg"]='D';receipts.erase("/photos/IMG_00006.jpg");
 changed();ticks(m);assert(adoption().foreign==1&&adoption().declined==1);
 requestAdoption(true,false);ticks(m);
 assert(m.containsFile("/photos/IMG_00005.jpg")&&!m.containsFile("/photos/IMG_00006.jpg")&&adoption().declined==1);
 // An answer requested while the card cannot be read waits for a full pass.
 openOk=false;requestAdoption(false,true);ticks(m);assert(adoptionPending());openOk=true;ticks(m);
 assert(!adoptionPending()&&owner["/photos/IMG_00006.jpg"]=='D');
 // An answer survives a pass that restarts part-way. (Device, COM35: "Yes" claimed the
 // photos, their uploads finished mid-pass, the pass restarted, and the video in
 // /videos never got the answer while pending() already reported it done.)
 deliverAll(m);
 for(const char* f:{"/photos/IMG_00007.jpg","/videos/VID_C_00001.avi"}){receipts.erase(f);owner[f]='F';}
 changed();ticks(m);assert(adoption().foreign==2);
 requestAdoption(true,false);ticks(m,1);assert(adoptionPending());   // pass started, still in /photos
 ++m.confirmed;                                                        // an upload completes: restart
 ticks(m);
 assert(!adoptionPending()&&adoption().foreign==0&&!owner.count("/videos/VID_C_00001.avi")&&
        m.containsFile("/videos/VID_C_00001.avi")&&m.containsFile("/photos/IMG_00007.jpg"));
 deliverAll(m);
 // A newer answer replaces one still in flight (latest decision wins).
 owner["/photos/IMG_00008.jpg"]='F';receipts.erase("/photos/IMG_00008.jpg");changed();ticks(m);
 requestAdoption(true,false);ticks(m,1);requestAdoption(false,false);ticks(m);
 assert(!adoptionPending()&&owner["/photos/IMG_00008.jpg"]=='D');
 // A newly verified account identity triggers a rescan without any other change.
 const unsigned scans=adoption().scans;now+=1000;ticks(m);assert(adoption().scans==scans); // no change, no rescan within 60 s
 ++identity;ticks(m);assert(adoption().scans>scans);
 puts("PASS 37 photos / 24 photo-capable slots, bounded scans, failed admission, refill to completion, cached count, receipts/reboot, cancellation, SD absence; "
      "videos (not .part), unowned claimed, other account's media only counted for the prompt, adoption No/Yes/re-offer, deferred answer, identity rescan");
}
''')
    binary=p/'check'
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+temp,'-I'+str(ROOT/'include'),str(ROOT/'src/services/photo_upload_backlog.cpp'),str(ROOT/'src/core/cine_exif.cpp'),str(p/'main.cpp'),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
