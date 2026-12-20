#include "services/video_upload_accounts.h"
#include "services/video_upload_state.h"
#include "core/store.h"
#include "core/upload_receipt.h"
#include "hal/hal_sd.h"
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cstddef>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace services { namespace video_upload_accounts {
namespace {
constexpr uint32_t kMagic=0x56414331;
enum : uint8_t { Undecided, Send, Keep };
struct State {uint32_t magic=kMagic,epoch=0;char owner[65]{};uint8_t choice=Undecided,reserved[2]{};uint32_t crc=0;};
struct Mapping {char owner[65]{};uint8_t reserved[3]{};uint32_t crc=0;};
struct Published {Review review;char binding[65]{},owner[65]{};uint8_t choice=Undecided;bool ready=false;};
Published published;
State state;
bool loaded=false;
std::atomic<uint32_t> changed{1};
std::atomic_flag busy=ATOMIC_FLAG_INIT;
portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
struct Guard {Guard(){while(busy.test_and_set())vTaskDelay(pdMS_TO_TICKS(1));}~Guard(){busy.clear();}};
uint32_t checksum(const void* value,size_t size) {
    uint32_t hash=2166136261u;const auto* p=static_cast<const uint8_t*>(value);
    for(size_t i=0;i<size;++i)hash=(hash^p[i])*16777619u;
    return hash;
}
bool hash(const char* value) {
    if(!value||strnlen(value,65)!=64)return false;
    for(unsigned i=0;i<64;++i)if(!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f')))return false;
    return true;
}
bool valid(const State& s){return s.magic==kMagic&&hash(s.owner)&&s.choice<=Keep&&s.crc==checksum(&s,offsetof(State,crc));}
bool store(State next) {
    next.crc=checksum(&next,offsetof(State,crc));State verify;
    if(!core::store::putBlob("video_accounts","active",&next,sizeof(next))||
       !core::store::getBlob("video_accounts","active",&verify,sizeof(verify))||memcmp(&next,&verify,sizeof(next)))return false;
    state=next;return true;
}
Published snapshot(){portENTER_CRITICAL(&mux);auto value=published;portEXIT_CRITICAL(&mux);return value;}
void publish(const Published& value){
    portENTER_CRITICAL(&mux);
    const bool wake=published.ready!=value.ready||published.review.revision!=value.review.revision||
        published.review.epoch!=value.review.epoch||published.choice!=value.choice;
    published=value;portEXIT_CRITICAL(&mux);if(wake)changed.fetch_add(1);
}
bool current(const core::secrets::BackendRequest& request,const Published& value){
    return value.ready&&request.revision==value.review.revision&&
        request.revision==core::secrets::backendRequest().revision;
}
bool mappingPath(const char* binding,char (&path)[112]) {
    if(!hash(binding))return false;
    snprintf(path,sizeof(path),"/upload_queue/accounts/%s.owner",binding);return true;
}
bool lookup(const char* binding,Mapping& out) {
    char path[112];if(!mappingPath(binding,path)||!hal::sd::exists(path))return false;
    uint8_t data[sizeof(Mapping)+1];
    if(hal::sd::readFile(path,reinterpret_cast<char*>(data),sizeof(data))!=sizeof(Mapping))return false;
    memcpy(&out,data,sizeof(out));return hash(out.owner)&&out.crc==checksum(&out,offsetof(Mapping,crc));
}
bool remember(const char* binding,const char* owner) {
    Mapping old;if(lookup(binding,old))return !strcmp(old.owner,owner);
    char path[112];if(!mappingPath(binding,path)||!hash(owner))return false;
    Mapping next;strcpy(next.owner,owner);next.crc=checksum(&next,offsetof(Mapping,crc));
    if(!hal::sd::ensureDir("/upload_queue")||!hal::sd::ensureDir("/upload_queue/accounts"))return false;
    char temporary[120];snprintf(temporary,sizeof(temporary),"%s.tmp",path);
    if(!hal::sd::writeFile(temporary,reinterpret_cast<const uint8_t*>(&next),sizeof(next))||
       !hal::sd::replaceFile(temporary,path)||!lookup(binding,old))return false;
    return !memcmp(&next,&old,sizeof(next));
}
Access decision(const Published& value){return value.choice==Send?Access::Send:value.choice==Keep?Access::Keep:Access::Review;}
// Records `owner` as the verified account of the current credentials (SD
// mapping, active-owner state, published snapshot). Shared by the two sources
// of a verified identity: /api/profile (observe) and the phone that just
// handed Kami its key (adoptLinkedOwner).
bool adopt(const core::secrets::BackendRequest& request,const char* credential,const char* owner,const char* name) {
    Guard guard;
    if(request.revision!=core::secrets::backendRequest().revision||!remember(credential,owner))return false;
    if(!loaded){State disk;if(core::store::getBlob("video_accounts","active",&disk,sizeof(disk))&&valid(disk))state=disk;loaded=true;}
    if(strcmp(state.owner,owner)) {
        State next;next.epoch=state.epoch+1;strcpy(next.owner,owner);
        if(!store(next))return false;
    }
    if(request.revision!=core::secrets::backendRequest().revision)return false;
    auto next=snapshot();const bool same=next.ready&&next.review.epoch==state.epoch;
    next.ready=true;next.review.pending=same&&next.review.pending&&state.choice==Undecided;
    next.review.revision=request.revision;next.review.epoch=state.epoch;
    snprintf(next.review.account,sizeof(next.review.account),"%s",name?name:"");
    strcpy(next.binding,credential);strcpy(next.owner,owner);next.choice=state.choice;
    publish(next);return true;
}
}
bool adoptLinkedOwner(const core::secrets::BackendRequest& request,const char* owner) {
    if(!hash(owner)||request.revision!=core::secrets::backendRequest().revision)return false;
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
    if(core::secrets::devBackendOverrideActive())return false;
#endif
    char credential[65];
    if(!video_upload::binding(request.backend,credential))return false;
    // Keep a name /api/profile already supplied for this account.
    const auto value=snapshot();
    const char* name=current(request,value)&&!strcmp(value.owner,owner)?value.review.account:"";
    char kept[sizeof(value.review.account)];snprintf(kept,sizeof(kept),"%s",name);
    return adopt(request,credential,owner,kept);
}
bool observe(const core::secrets::BackendRequest& request,const char* userId,const char* name) {
    if(!core::uploads::validReceiptId(userId)||!name||request.revision!=core::secrets::backendRequest().revision)return false;
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
    // A RAM-only test backend's account is never recorded (NVS/SD) as an owner.
    if(core::secrets::devBackendOverrideActive())return false;
#endif
    char credential[65],owner[65];
    if(!video_upload::binding(request.backend,credential))return false;
    // Separate stable identity from authentication: same user UUID on another
    // backend is a different owner. Never persist the raw API key or bearer.
    auto identity=request.backend;
    snprintf(identity.apiKey,sizeof(identity.apiKey),"user:%s",userId);
    for(char* p=identity.apiKey;*p;++p)if(*p>='A'&&*p<='F')*p+=32;
    if(!video_upload::binding(identity,owner))return false;
    return adopt(request,credential,owner,name);
}
bool currentOwner(char (&owner)[65]) {
    owner[0]=0;const auto value=snapshot();
    if(!current(core::secrets::backendRequest(),value)||!hash(value.owner))return false;
    strcpy(owner,value.owner);return true;
}
LegacyChoice legacyChoice() {
    const auto value=snapshot();
    if(!current(core::secrets::backendRequest(),value))return LegacyChoice::Undecided;
    return value.choice==Send?LegacyChoice::Send:value.choice==Keep?LegacyChoice::Keep:LegacyChoice::Undecided;
}
bool ownerOfBinding(const char* binding,char (&owner)[65]) {
    owner[0]=0;Mapping mapped;
    if(!lookup(binding,mapped))return false;
    strcpy(owner,mapped.owner);return true;
}
bool identityKnown() {
    // Changes only with the credentials (config revision) or observe() (changed).
    struct Cache {uint32_t credentials=0,accounts=0,checkedAt=0;bool valid=false,known=false;};
    static Cache cache;static portMUX_TYPE cacheMux=portMUX_INITIALIZER_UNLOCKED;
    const uint32_t credentials=core::secrets::backendRequest().revision,accounts=changed.load();
    const uint32_t now=xTaskGetTickCount();
    portENTER_CRITICAL(&cacheMux);const Cache seen=cache;portEXIT_CRITICAL(&cacheMux);
    if(seen.valid&&seen.credentials==credentials&&seen.accounts==accounts&&
       (seen.known||now-seen.checkedAt<pdMS_TO_TICKS(5000)))return seen.known;
    char owner[65],credential[65];
    const bool known=currentOwner(owner)||
        (video_upload::binding(core::secrets::backendConfig(),credential)&&ownerOfBinding(credential,owner));
    portENTER_CRITICAL(&cacheMux);
    cache.credentials=credentials;cache.accounts=accounts;cache.checkedAt=now;
    cache.valid=true;cache.known=known;
    portEXIT_CRITICAL(&cacheMux);
    return known;
}
Access access(const core::secrets::BackendRequest& request,const char* savedBinding) {
    Guard guard;const auto value=snapshot();if(!current(request,value))return Access::Unavailable;
    if(!strcmp(value.binding,savedBinding))return Access::SameAccount;
    Mapping mapped;if(!lookup(savedBinding,mapped))return Access::UnknownAccount;
    if(!strcmp(mapped.owner,value.owner))return Access::SameAccount;
    return decision(value);
}
bool rememberVerifiedLegacy(const core::secrets::BackendRequest& request,const char* savedBinding) {
    Guard guard;const auto value=snapshot();
    return current(request,value)&&remember(savedBinding,value.owner)&&current(request,value);
}
Access requestReview(const core::secrets::BackendRequest& request) {
    Guard guard;auto value=snapshot();if(!current(request,value))return Access::Unavailable;
    if(value.choice==Undecided){value.review.pending=true;publish(value);}
    return decision(value);
}
uint32_t revision(){return changed.load();}
void phoneIdentity(char (&key)[65],char (&owner)[65]) {
    key[0]=owner[0]=0;
    const auto request=core::secrets::backendRequest();
    if(!video_upload::binding(request.backend,key)){key[0]=0;return;}
    const auto value=snapshot();
    if(current(request,value)&&!strcmp(value.binding,key))strcpy(owner,value.owner);
    // Same sources as identityKnown(): an owner verified earlier for this key
    // (SD record) counts too, so "verified" and the phone's same-account check
    // never disagree.
    else if(!ownerOfBinding(key,owner))owner[0]=0;
}
Review review(){const auto value=snapshot();return current(core::secrets::backendRequest(),value)?value.review:Review{};}
bool decide(const Review& expected,bool send) {
    Guard guard;auto value=snapshot();
    if(!current(core::secrets::backendRequest(),value)||!value.review.pending||
       expected.revision!=value.review.revision||expected.epoch!=value.review.epoch)return false;
    State next=state;next.choice=send?Send:Keep;
    if(!store(next))return false;
    if(!current(core::secrets::backendRequest(),value))return false;
    value.choice=next.choice;value.review.pending=false;publish(value);return true;
}
} }
