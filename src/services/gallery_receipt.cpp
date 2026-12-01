#include "services/gallery_receipt.h"
#include "services/video_upload_state.h"
#include "hal/hal_sd.h"
#include <cstdio>
#include <cstring>
namespace services { namespace gallery_receipt {
namespace {
bool describe(const char* path,const char* account,uint32_t bytes,uint32_t modified,
              char (&marker)[128],char (&contents)[112]) {
    if(!path || !account || !account[0] || !bytes ||
       (strncmp(path,"/photos/",8) && strncmp(path,"/videos/",8))) return false;
    const int n=snprintf(marker,sizeof(marker),"/upload_queue/%c-%s.receipt",path[1],path+8);
    if(n<0 || size_t(n)>=sizeof(marker)) return false;
    snprintf(contents,sizeof(contents),"v1 %s %lu %lu\n",account,(unsigned long)bytes,(unsigned long)modified);
    return true;
}
}
static bool matches(const char* path,bool cancelled) {
    char account[65],marker[128],expected[112],actual[113];
    size_t bytes=0; uint32_t modified=0;
    if(!video_upload::binding(core::secrets::backendConfig(),account) ||
       !hal::sd::fileInfo(path,bytes,modified) ||
       !describe(path,account,bytes,modified,marker,expected)) return false;
    if(cancelled) {if(strlen(marker)+5>=sizeof(marker))return false;strcat(marker,".hold");}
    // Missing receipts are the normal pending state, not an SD read failure.
    // Avoid the SDK's error logging for an expected absent optional marker.
    if(!hal::sd::exists(marker)) return false;
    const size_t n=hal::sd::readFile(marker,actual,sizeof(actual));
    return n==strlen(expected) && !memcmp(actual,expected,n);
}
bool confirmed(const char* path) {return matches(path,false);}
bool suppressed(const char* path) {
    if(path && !strncmp(path,"/photos/",8)) {
        char marker[128];const int n=snprintf(marker,sizeof(marker),"/upload_queue/p-%s.review",path+8);
        if(n>0 && size_t(n)<sizeof(marker) && hal::sd::exists(marker))return true;
    }
    return matches(path,true);
}
bool holdForReview(const char* path) {
    if(!path || strncmp(path,"/photos/",8))return false;
    char marker[128];const int n=snprintf(marker,sizeof(marker),"/upload_queue/p-%s.review",path+8);
    const uint8_t held=1;
    return n>0 && size_t(n)<sizeof(marker) && hal::sd::writeFile(marker,&held,1) && hal::sd::exists(marker);
}
bool remember(const char* path,const char* account,uint32_t bytes,uint32_t modified) {
    char marker[128],contents[112];
    if(!describe(path,account,bytes,modified,marker,contents))return false;
    if(!hal::sd::writeFile(marker,reinterpret_cast<const uint8_t*>(contents),strlen(contents)))return false;
    char actual[113];
    const size_t n=hal::sd::readFile(marker,actual,sizeof(actual));
    return n==strlen(contents) && !memcmp(actual,contents,n);
}
bool suppress(const char* path) {
    if(!path || strncmp(path,"/photos/",8))return true;
    char account[65],marker[128],contents[112];size_t bytes=0;uint32_t modified=0;
    if(!video_upload::binding(core::secrets::backendConfig(),account) ||
       !hal::sd::fileInfo(path,bytes,modified) ||
       !describe(path,account,bytes,modified,marker,contents) || strlen(marker)+5>=sizeof(marker))return false;
    strcat(marker,".hold");
    return hal::sd::writeFile(marker,reinterpret_cast<const uint8_t*>(contents),strlen(contents)) && suppressed(path);
}
bool clearSuppression(const char* path) {
    if(!path || strncmp(path,"/photos/",8))return true;
    char marker[128];
    const int review=snprintf(marker,sizeof(marker),"/upload_queue/p-%s.review",path+8);
    if(review<0 || size_t(review)>=sizeof(marker) || (hal::sd::exists(marker) && !hal::sd::removeFile(marker)))return false;
    const int n=snprintf(marker,sizeof(marker),"/upload_queue/p-%s.receipt.hold",path+8);
    return n>0 && size_t(n)<sizeof(marker) && (!hal::sd::exists(marker) || hal::sd::removeFile(marker));
}
} }
