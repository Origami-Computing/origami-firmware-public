#include "services/video_upload_state.h"
#include "services/outbox.h"
#include "hal/hal_sd.h"
#include <esp_heap_caps.h>
#include <new>
#include <string.h>
#include <stdio.h>
#include <mbedtls/sha256.h>

namespace services { namespace video_upload {
bool binding(const core::secrets::BackendConfig& backend,char (&out)[65]) {
    out[0]=0;
    const size_t urlBytes=strnlen(backend.url,sizeof(backend.url));
    const size_t keyBytes=strnlen(backend.apiKey,sizeof(backend.apiKey));
    if(!urlBytes||urlBytes>=sizeof(backend.url)||!keyBytes||keyBytes>=sizeof(backend.apiKey))return false;
    for(size_t i=0;i<urlBytes;++i)if(uint8_t(backend.url[i])<=32||uint8_t(backend.url[i])>126)return false;
    char key[sizeof(backend.apiKey)];memcpy(key,backend.apiKey,keyBytes+1);
    bool legacy=keyBytes==36;
    for(size_t i=0;i<keyBytes;++i) {
        const char c=key[i];
        if(uint8_t(c)<=32||uint8_t(c)>126)return false;
        if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F')||c=='-'))legacy=false;
    }
    // Match the backend's legacy UUID-shaped key normalization exactly.
    if(legacy)for(size_t i=0;i<keyBytes;++i)if(key[i]>='A'&&key[i]<='F')key[i]+=32;
    static const char domain[]="origami-video-account-v1";
    uint8_t digest[32];mbedtls_sha256_context hash;mbedtls_sha256_init(&hash);
    const bool ok=mbedtls_sha256_starts(&hash,0)==0&&
        mbedtls_sha256_update(&hash,reinterpret_cast<const uint8_t*>(domain),sizeof(domain))==0&&
        mbedtls_sha256_update(&hash,reinterpret_cast<const uint8_t*>(backend.url),urlBytes+1)==0&&
        mbedtls_sha256_update(&hash,reinterpret_cast<const uint8_t*>(key),keyBytes+1)==0&&
        mbedtls_sha256_finish(&hash,digest)==0;
    mbedtls_sha256_free(&hash);
    if(!ok)return false;
    static const char hex[]="0123456789abcdef";
    for(unsigned i=0;i<32;++i){out[i*2]=hex[digest[i]>>4];out[i*2+1]=hex[digest[i]&15];}
    out[64]=0;return true;
}
namespace {
struct Work {
    Resume candidate, selected;
    outbox::VideoResumeData raw;
};
struct Scratch {
    Work* value;
    Scratch():value(static_cast<Work*>(heap_caps_malloc(sizeof(Work),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT))) {if(value)new(value) Work;}
    ~Scratch(){if(value){value->~Work();heap_caps_free(value);}}
};
bool validQueueId(const char* id) {
    if(!id)return false;
    const size_t n=strnlen(id,kQueueIdCapacity);if(!n||n>=kQueueIdCapacity)return false;
    for(size_t i=0;i<n;++i) {
        const char c=id[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||(c=='.'&&i>0)))return false;
    }
    return true;
}
bool hash(const char* text,size_t capacity) {
    if(strnlen(text,capacity)!=64)return false;
    for(unsigned i=0;i<64;++i)if(!((text[i]>='0'&&text[i]<='9')||(text[i]>='a'&&text[i]<='f')))return false;
    return true;
}
bool valid(const Resume& r) {
    using namespace core::video_upload;
    if(!hash(r.backendBinding,sizeof(r.backendBinding))||r.generation>3||
        strnlen(r.session,sizeof(r.session))>=sizeof(r.session)||
        strnlen(r.endpoint,sizeof(r.endpoint))>=sizeof(r.endpoint)||
        strnlen(r.location,sizeof(r.location))>=sizeof(r.location))return false;
    if(!r.media.bytes) {
        Identity nameOnly=r.media;nameOnly.bytes=1;
        memset(nameOnly.sha256,'0',64);nameOnly.sha256[64]=0;
        return !r.media.sha256[0]&&validIdentity(nameOnly)&&!r.session[0]&&!r.generation&&!r.endpoint[0]&&!r.location[0];
    }
    if(!validIdentity(r.media))return false;
    if(!r.session[0])return !r.generation&&!r.endpoint[0]&&!r.location[0];
    if(!core::uploads::validReceiptId(r.session))return false;
    if(!r.endpoint[0])return !r.location[0];
    core::video_upload::detail::Url endpoint;
    if(!core::video_upload::detail::url(r.endpoint,endpoint)||strcmp(endpoint.path,"/storage/v1/upload/resumable/sign"))return false;
    if(!r.location[0])return true;
    core::video_upload::detail::Url location;
    if(!core::video_upload::detail::url(r.location,location)||strcmp(endpoint.host,location.host)||endpoint.port!=location.port)return false;
    const size_t n=strlen(endpoint.path);
    return !strncmp(location.path,endpoint.path,n)&&location.path[n]=='/'&&location.path[n+1];
}
bool compatible(const Resume& old,const Resume& next,bool renewed=false) {
    if(strcmp(old.media.name,next.media.name)||(!renewed&&strcmp(old.backendBinding,next.backendBinding)))return false;
    if(old.media.bytes && (old.media.bytes!=next.media.bytes||strcmp(old.media.sha256,next.media.sha256)))return false;
    if(!old.session[0])return true;
    if(strcmp(old.session,next.session)||next.generation<old.generation||next.generation>old.generation+1)return false;
    return next.generation==old.generation||!next.location[0];
}
bool same(const Resume& a,const Resume& b) {
    return a.media.bytes==b.media.bytes&&a.generation==b.generation&&!strcmp(a.media.name,b.media.name)&&
        !strcmp(a.media.sha256,b.media.sha256)&&!strcmp(a.backendBinding,b.backendBinding)&&
        !strcmp(a.session,b.session)&&!strcmp(a.endpoint,b.endpoint)&&!strcmp(a.location,b.location);
}
void fromOutbox(const outbox::VideoResumeData& src, Resume& dst) {
    dst = Resume{};
    dst.media.bytes = src.mediaBytes;
    dst.generation  = src.generation;
    snprintf(dst.media.name, sizeof(dst.media.name), "%s", src.mediaName);
    snprintf(dst.media.sha256, sizeof(dst.media.sha256), "%s", src.sha256);
    snprintf(dst.backendBinding, sizeof(dst.backendBinding), "%s", src.backendBinding);
    snprintf(dst.session, sizeof(dst.session), "%s", src.session);
    snprintf(dst.endpoint, sizeof(dst.endpoint), "%s", src.endpoint);
    snprintf(dst.location, sizeof(dst.location), "%s", src.location);
}
void toOutbox(const char* queueId, const Resume& src, uint32_t sequence, uint32_t tusOffset, outbox::VideoResumeData& dst) {
    dst = outbox::VideoResumeData{};
    snprintf(dst.queueId, sizeof(dst.queueId), "%s", queueId);
    snprintf(dst.mediaName, sizeof(dst.mediaName), "%s", src.media.name);
    dst.mediaBytes = src.media.bytes;
    dst.generation = src.generation;
    dst.sequence   = sequence;
    dst.tusOffset  = tusOffset;
    snprintf(dst.sha256, sizeof(dst.sha256), "%s", src.media.sha256);
    snprintf(dst.backendBinding, sizeof(dst.backendBinding), "%s", src.backendBinding);
    snprintf(dst.session, sizeof(dst.session), "%s", src.session);
    snprintf(dst.endpoint, sizeof(dst.endpoint), "%s", src.endpoint);
    snprintf(dst.location, sizeof(dst.location), "%s", src.location);
}
Load loadFromOutbox(const char* id, Resume& out, uint32_t& sequence, uint32_t& tusOffset, Work& work) {
    if(!validQueueId(id))return Load::InvalidId;
    if(!hal::sd::mounted())return Load::Unavailable;
    const auto res = outbox::getVideoResume(id, work.raw);
    if(res == outbox::ResumeRead::Error)return Load::Unavailable;
    if(res == outbox::ResumeRead::Absent)return Load::Missing;
    fromOutbox(work.raw, work.candidate);
    if(!valid(work.candidate))return Load::Corrupt;
    out       = work.candidate;
    sequence  = work.raw.sequence;
    tusOffset = work.raw.tusOffset;
    return Load::Ready;
}
}
Identify identify(const char* path,Resume& record,bool (*checkpoint)(void*),void* context) {
    if(!path||!checkpoint||!valid(record)||strnlen(path,96)>=96||path[0]!='/'||
        strstr(path,"//")||strstr(path,"/../")||strstr(path,"/./"))return Identify::Invalid;
    const char* name=strrchr(path,'/');
    if(!name||strcmp(name+1,record.media.name))return Identify::Invalid;
    if(!checkpoint(context))return Identify::Cancelled;
    size_t bytes=0;uint32_t modified=0;
    if(!hal::sd::mounted()||!hal::sd::fileInfo(path,bytes,modified))return Identify::Unavailable;
    if(!bytes||bytes>core::video_upload::kMaximumBytes)return Identify::Invalid;
    if(record.media.bytes&&record.media.bytes!=bytes)return Identify::Changed;
    struct HashWork {
        hal::sd::StreamReader reader;
        mbedtls_sha256_context hash;
        uint8_t buffer[8192],digest[32];
        HashWork(){mbedtls_sha256_init(&hash);}
        ~HashWork(){hal::sd::closeStream(&reader);mbedtls_sha256_free(&hash);}
    };
    struct Owned {
        HashWork* value;
        Owned():value(static_cast<HashWork*>(heap_caps_malloc(sizeof(HashWork),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT))){if(value)new(value) HashWork;}
        ~Owned(){if(value){value->~HashWork();heap_caps_free(value);}}
    } owned;
    if(!owned.value)return Identify::NoMemory;
    HashWork& work=*owned.value;
    if(!hal::sd::openStream(path,&work.reader))return Identify::Unavailable;
    if(work.reader.size!=bytes)return Identify::Changed;
    if(mbedtls_sha256_starts(&work.hash,0))return Identify::Unavailable;
    size_t at=0;
    while(at<bytes) {
        if(!checkpoint(context))return Identify::Cancelled;
        const size_t remaining=bytes-at;
        const size_t wanted=remaining<sizeof(work.buffer)?remaining:sizeof(work.buffer);
        const size_t got=hal::sd::readStream(&work.reader,work.buffer,wanted);
        if(!got||got>wanted||mbedtls_sha256_update(&work.hash,work.buffer,got))return Identify::Unavailable;
        at+=got;
    }
    if(!checkpoint(context))return Identify::Cancelled;
    size_t finalBytes=0;uint32_t finalModified=0;
    if(!hal::sd::fileInfo(path,finalBytes,finalModified))return Identify::Unavailable;
    if(finalBytes!=bytes||finalModified!=modified)return Identify::Changed;
    if(mbedtls_sha256_finish(&work.hash,work.digest))return Identify::Unavailable;
    char hex[65];static const char digits[]="0123456789abcdef";
    for(unsigned i=0;i<32;++i){hex[i*2]=digits[work.digest[i]>>4];hex[i*2+1]=digits[work.digest[i]&15];}
    hex[64]=0;
    if(record.media.bytes&&strcmp(record.media.sha256,hex))return Identify::Changed;
    record.media.bytes=uint32_t(bytes);memcpy(record.media.sha256,hex,sizeof(hex));
    return Identify::Ready;
}
Load load(const char* id,Resume& out) {
    if(!validQueueId(id))return Load::InvalidId;
    Scratch work;if(!work.value)return Load::NoMemory;
    uint32_t sequence=0, tusOffset=0;
    return loadFromOutbox(id,out,sequence,tusOffset,*work.value);
}
static Save store(const char* id,const Resume& record,unsigned mode) {
    if(!validQueueId(id)||!valid(record))return Save::Invalid;
    Scratch scratch;if(!scratch.value)return Save::NoMemory;
    Work& work=*scratch.value;
    uint32_t sequence=0, tusOffset=0;
    const Load status=loadFromOutbox(id,work.selected,sequence,tusOffset,work);
    if(status==Load::Corrupt)return Save::Corrupt;
    if(status!=Load::Ready&&status!=Load::Missing)return Save::Unavailable;
    if(status==Load::Ready && (mode==1 ? strcmp(work.selected.media.name,record.media.name)!=0 : !compatible(work.selected,record,mode==2)))return Save::Conflict;
    if(status==Load::Ready&&same(work.selected,record))return Save::Saved;
    ++sequence;
    const uint32_t nextOffset = (mode==1 || !record.location[0]) ? 0u : tusOffset;
    toOutbox(id, record, sequence, nextOffset, work.raw);
    if(!outbox::putVideoResume(id, work.raw, /*sync=*/true))return Save::Unavailable;
    return Save::Saved;
}
Save save(const char* id,const Resume& record) { return store(id,record,0); }
Save restart(const char* id,const char* name,const core::secrets::BackendConfig& backend) {
    Scratch scratch;if(!scratch.value)return Save::NoMemory;
    Resume& fresh=scratch.value->candidate;
    if(!name||strnlen(name,sizeof(fresh.media.name))>=sizeof(fresh.media.name))return Save::Invalid;
    strcpy(fresh.media.name,name);
    if(!binding(backend,fresh.backendBinding))return Save::Invalid;
    return store(id,fresh,1);
}
Save reauthorize(const char* id,const core::secrets::BackendConfig& backend) {
    Scratch scratch;if(!scratch.value)return Save::NoMemory;
    auto& record=scratch.value->candidate;
    if(load(id,record)!=Load::Ready)return Save::Unavailable;
    if(!binding(backend,record.backendBinding))return Save::Invalid;
    return store(id,record,2);
}
bool erase(const char* id) {
    if(!validQueueId(id)||!hal::sd::mounted())return false;
    return outbox::eraseVideoResume(id, /*sync=*/true);
}
} }
