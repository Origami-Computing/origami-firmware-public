#include "services/media_upload_index.h"
#include "services/gallery_receipt.h"
#include "services/video_upload_state.h"
#include "services/video_upload_accounts.h"
#include "hal/hal_sd.h"
#include "upload_queue.h"
#include <Arduino.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <stddef.h>
#include <esp_heap_caps.h>
#include <new>

namespace services { namespace media_upload_index {
namespace {
constexpr const char* folder="/upload_pending";
// Zero-initialized fixed representation; version and checksum reject torn writes.
struct Record {
    uint32_t version=1,captured=0,bytes=0,modified=0;
    char path[96]={},type[8]={},mime[24]={},account[65]={};
    uint8_t owned=0,reserved[2]={};
    uint32_t crc=0;
};
static_assert(sizeof(Record)==216,"Pending-index format changes require a version migration");
std::atomic_flag busy=ATOMIC_FLAG_INIT;
std::atomic<uint32_t> generation{1};
struct Guard {
    Guard(){while(busy.test_and_set())vTaskDelay(pdMS_TO_TICKS(1));}
    ~Guard(){busy.clear();}
};
uint32_t checksum(const Record& r) {
    uint32_t crc=~0u;const auto* p=reinterpret_cast<const uint8_t*>(&r);
    for(size_t i=0;i<offsetof(Record,crc);++i){crc^=p[i];for(unsigned b=0;b<8;++b)crc=(crc>>1)^((crc&1)?0xedb88320u:0);}
    return ~crc;
}
bool key(const char* path,char (&out)[128]) {
    if(!path||path[0]!='/'||strlen(path)>=sizeof(Record::path))return false;
    const char* name=strrchr(path,'/');if(!name||!name[1])return false;++name;
    for(const char* p=name;*p;++p)if(!((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||*p=='_'||*p=='-'||*p=='.'))return false;
    // Queue IDs are already globally unique basenames. A collision with a
    // different path is rejected, never allowed to overwrite another request.
    return snprintf(out,sizeof(out),"%s/%s.pending",folder,name)>0;
}
bool read(const char* path,Record& r,char* data) {
    if(hal::sd::readFile(path,data,sizeof(Record)+1)!=sizeof(Record))return false;
    memcpy(&r,data,sizeof(r));
    return r.version==1&&r.crc==checksum(r)&&r.owned<=1&&
      memchr(r.path,0,sizeof(r.path))&&memchr(r.type,0,sizeof(r.type))&&
      memchr(r.mime,0,sizeof(r.mime))&&memchr(r.account,0,sizeof(r.account));
}
bool read(const char* path,Record& r) {
    char data[sizeof(Record)+1];return read(path,r,data);
}
// Camera writes originals on its constrained capture stack. Index publication
// must not add multiple full records/readback buffers to that stack.
struct Work {Record record,other;char bytes[sizeof(Record)+1];};
struct Scratch {
    Work* value=static_cast<Work*>(heap_caps_malloc(sizeof(Work),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    Scratch(){if(value)new(value) Work;}
    ~Scratch(){if(value){value->~Work();heap_caps_free(value);}}
};
hal::sd::DirectoryReader directory;
uint32_t observed=0,next=0;
}
bool remember(const char* type,const char* path,const char* mime,bool owned,uint32_t captured) {
    char destination[128];
    if(!key(path,destination)||!type||!mime||strlen(type)>=sizeof(Record::type)||strlen(mime)>=sizeof(Record::mime))return false;
    Scratch scratch;if(!scratch.value)return false;
    auto& record=scratch.value->record;auto& other=scratch.value->other;auto* buffer=scratch.value->bytes;
    strcpy(record.path,path);strcpy(record.type,type);strcpy(record.mime,mime);record.owned=owned;record.captured=captured;
    size_t bytes=0;
    if(!hal::sd::fileInfo(path,bytes,record.modified)||!bytes||bytes>UINT32_MAX)return false;
    record.bytes=uint32_t(bytes);
    video_upload::binding(core::secrets::backendConfig(),record.account);
    record.crc=checksum(record);
    Guard guard;
    if(hal::sd::exists(destination)&&read(destination,other,buffer)) {
        if(strcmp(other.path,path))return false;
        if(!memcmp(&record,&other,sizeof(record)))return true;
    }
    if(!hal::sd::ensureDir(folder))return false;
    char temporary[144];snprintf(temporary,sizeof(temporary),"%s.tmp",destination);
    if(!hal::sd::writeFile(temporary,reinterpret_cast<const uint8_t*>(&record),sizeof(record)))return false;
    if(!read(temporary,other,buffer)||memcmp(&record,&other,sizeof(record))||!hal::sd::replaceFile(temporary,destination)||!read(destination,other,buffer)||memcmp(&record,&other,sizeof(record)))return false;
    generation.fetch_add(1);return true;
}
bool forget(const char* path) {
    char destination[128];if(!key(path,destination))return false;
    Guard guard;
    if(hal::sd::exists(destination)&&!hal::sd::removeFile(destination))return false;
    char temporary[144];snprintf(temporary,sizeof(temporary),"%s.tmp",destination);
    if(hal::sd::exists(temporary)&&!hal::sd::removeFile(temporary))return false;
    generation.fetch_add(1);return true;
}
bool prepareMutation(const char* path,bool removePending) {
    Guard guard;
    if(!hal::sd::ensureDir(folder))return false;
    hal::sd::DirectoryReader reader;
    if(!hal::sd::openDirectory(folder,reader))return false;
    bool ok=true;const size_t length=strlen(path);
    while(ok) {
        char name[128];bool dir=false;
        const auto result=hal::sd::nextDirectoryEntry(reader,name,sizeof(name),dir);
        if(result!=hal::sd::DirectoryResult::Entry){ok=result==hal::sd::DirectoryResult::End;break;}
        if(dir)continue;
        char location[160];snprintf(location,sizeof(location),"%s/%s",folder,name);
        Record record;if(!read(location,record))continue;
        if(strcmp(path,"/")&& (strncmp(record.path,path,length)||(record.path[length]&&record.path[length]!='/')))continue;
        if(!removePending||!hal::sd::removeFile(location)){ok=false;break;}
        generation.fetch_add(1);
    }
    hal::sd::closeDirectory(reader);return ok&&!reader.handle;
}
void tick(UploadQueue& queue) {
    if(queue.workerRunning()||queue.uploadPaused()||queue.size()>=UPLOAD_QUEUE_MAX_ITEMS)return;
    const uint32_t current=generation.load();
    if(!directory.handle) {
        if(observed==current&&int32_t(millis()-next)<0)return;
        if(!hal::sd::ensureDir(folder)||!hal::sd::openDirectory(folder,directory))return;
        observed=current;
    }
    char name[128];bool isDirectory=false;
    const auto result=hal::sd::nextDirectoryEntry(directory,name,sizeof(name),isDirectory);
    if(result!=hal::sd::DirectoryResult::Entry){hal::sd::closeDirectory(directory);next=millis()+5000;return;}
    if(isDirectory||!strstr(name,".pending"))return;
    char location[160];snprintf(location,sizeof(location),"%s/%s",folder,name);
    Record record;
    {Guard guard;if(!read(location,record))return;}
    if(queue.containsFile(record.path))return; // Preserve retry/failure history.
    const auto backend=core::secrets::backendRequest();
    char account[65];if(!video_upload::binding(backend.backend,account))return;
    if(gallery_receipt::tracked(record.path)) {
        // The media receipt decides (owner, sent, declined), not the key that was
        // current when the request was recorded. Another account's media waits
        // for the adoption prompt; a delivered or held file retires its request.
        using Ownership=gallery_receipt::Ownership;
        auto owner=gallery_receipt::classify(record.path,true);
        // Recorded by firmware without owner lines: the request's key names its account.
        if(owner==Ownership::Unowned&&record.account[0])
            owner=gallery_receipt::adoptLegacyRequest(record.path,record.account);
        if(owner==Ownership::SentHere||gallery_receipt::suppressed(record.path)) {forget(record.path);return;}
        if(owner!=Ownership::Mine&&owner!=Ownership::Unowned)return;
    } else {
        if(record.account[0]&&strcmp(account,record.account))return;
        if(gallery_receipt::suppressed(record.path)) {forget(record.path);return;}
    }
    size_t bytes=0;uint32_t modified=0;
    if(!hal::sd::fileInfo(record.path,bytes,modified)||bytes!=record.bytes||modified!=record.modified)return;
    queue.enqueue(record.type,record.path,record.mime,record.owned,record.captured,true);
}
} }
