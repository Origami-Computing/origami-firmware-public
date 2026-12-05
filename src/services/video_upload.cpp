#include "services/video_upload.h"
#include "services/video_upload_transfer.h"
#include "services/video_upload_accounts.h"
#include <esp_heap_caps.h>
#include <new>

namespace services { namespace video_upload {
namespace {
using core::video_upload::State;
struct Work {
    Resume record;
    core::video_upload::Response response;
    core::secrets::BackendRequest backend;
    bool (*checkpoint)(void*);void* context;ProgressFn onProgress=nullptr;
    Work(bool (*check)(void*),void* user):backend(core::secrets::backendRequest()),checkpoint(check),context(user){}
    static void report(void* value,uint32_t sent,uint32_t total){
        auto& w=*static_cast<Work*>(value);if(w.onProgress)w.onProgress(w.context,sent,total);}
    bool ready(){
        if(!checkpoint(context))return false;
        // Do not continue a multi-request turn after credentials changed. The
        // next turn obtains a new coherent snapshot and rechecks account binding.
        return core::secrets::backendRequest().revision==backend.revision;
    }
    static bool check(void* value){auto& w=*static_cast<Work*>(value);return w.ready();}
    BackendResult call(BackendOperation op){
        if(!ready())return {BackendOutcome::Cancelled,0};
        const auto result=request(op,backend,record,response,check,this);
        return ready()?result:BackendResult{BackendOutcome::Cancelled,result.httpStatus};
    }
};
struct Owned {
    Work* value;
    Owned(bool (*check)(void*),void* user):value(static_cast<Work*>(heap_caps_malloc(sizeof(Work),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT))){if(value)new(value)Work(check,user);}
    ~Owned(){if(value){value->~Work();heap_caps_free(value);}}
};
Result progress(uint32_t wait=250){return {Step::Progress,0,wait,"Video progress saved"};}
Result deferred(const char* reason){return {Step::Deferred,0,5000,reason};}
Result rejected(const char* reason){return {Step::Rejected,0,0,reason};}
Result cancelled(){return {Step::Cancelled,0,0,"Video paused"};}
Result backendFailure(Work& w,const BackendResult& result){
    if(result.outcome==BackendOutcome::Cancelled)return cancelled();
    if(result.outcome==BackendOutcome::NoMemory)return deferred("Video memory unavailable");
    if(result.outcome==BackendOutcome::Invalid)return rejected("Video binding invalid");
    if(result.outcome==BackendOutcome::HttpError){
        if(result.httpStatus==413)return {Step::Rejected,413,0,"Video too large"};
        if(result.httpStatus==401){
            core::secrets::setDeviceTokenFor(w.backend,"");
            return {Step::Deferred,401,60000,"Device registration required"};
        }
        if(result.httpStatus==403)return {Step::Deferred,403,60000,"Video account unavailable"};
        if(result.httpStatus==404)return rejected("Video session unavailable");
        if(result.httpStatus==400)return rejected("Video request rejected");
    }
    return {Step::Retry,result.httpStatus,0,result.httpStatus==429?"Server busy; retrying":
        result.httpStatus>=500?"Server unavailable":
        result.httpStatus==0?"Connection failed":"Video backend retry"};
}
Result finishReply(Work& w){
    if(w.response.state==State::Complete)return {Step::Complete,200,0,"Video receipt verified"};
    return progress(5000);
}
bool saveResponse(const char* id,Work& w){
    if(w.response.generation!=w.record.generation) {
        w.record.location[0]=0;w.record.endpoint[0]=0;
    }
    strcpy(w.record.session,w.response.session);w.record.generation=w.response.generation;
    if(w.response.hasUpload)strcpy(w.record.endpoint,w.response.endpoint);
    return save(id,w.record)==Save::Saved;
}
}
Result advance(const char* id,const char* path,bool (*checkpoint)(void*),void* context,ProgressFn onProgress){
    if(!id||!path||!checkpoint)return rejected("Video request invalid");
    Owned owned(checkpoint,context);if(!owned.value)return deferred("Video memory unavailable");
    Work& w=*owned.value;
    if(!w.ready())return cancelled();
    const Load loaded=load(id,w.record);
    if(loaded==Load::Missing||loaded==Load::Corrupt||loaded==Load::InvalidId)return rejected("Video resume state missing or corrupt");
    if(loaded!=Load::Ready)return deferred("Video storage unavailable");
    char fingerprint[65];
    if(!binding(w.backend.backend,fingerprint))return {Step::Deferred,0,60000,"Backend account required"};
    namespace accounts=video_upload_accounts;
    auto access=accounts::access(w.backend,w.record.backendBinding);
    // Unchanged credentials already identify the explicitly queued destination.
    // Profile identity is needed to authorize a changed binding, not ordinary
    // uploads or explicit Send file now on older backends without profile.id.
    if(strcmp(fingerprint,w.record.backendBinding)) {
        if(access==accounts::Access::Unavailable)return {Step::Deferred,0,15000,"Checking video account"};
        if(!w.backend.token[0])return {Step::Deferred,0,60000,"Device registration required"};
        if(access==accounts::Access::UnknownAccount && w.record.session[0]) {
            // Legacy v1 records have no verified owner mapping. A successful
            // Status reply proves this exact session/media belongs to the
            // current authenticated account/device. Never infer ownership from
            // a 404, an email/name, or a credential string.
            char oldBinding[65];strcpy(oldBinding,w.record.backendBinding);
            strcpy(w.record.backendBinding,fingerprint);
            const auto proof=w.call(BackendOperation::Status);
            if(proof.outcome==BackendOutcome::Reply) {
                if(!accounts::rememberVerifiedLegacy(w.backend,oldBinding))return deferred("Video account identity not saved");
                access=accounts::Access::SameAccount;
                if(w.response.state==State::Complete||w.response.state==State::Verifying)return finishReply(w);
            } else if(!(proof.outcome==BackendOutcome::HttpError && (proof.httpStatus==403||proof.httpStatus==404))) {
                return backendFailure(w,proof);
            }
        }
        if(access==accounts::Access::Unavailable)return {Step::Deferred,0,15000,"Checking video account"};
        // Ownership is settled by the media receipt before this runs: the queue
        // withdraws videos owned by another account and not adopted here. A
        // different credential binding for another person therefore means this
        // account owns or adopted the video: start a fresh session for it.
        if(access!=accounts::Access::SameAccount)access=accounts::Access::Send;
        if(!w.ready())return cancelled();
        const auto saved=access==accounts::Access::SameAccount
            ? reauthorize(id,w.backend.backend)
            : restart(id,w.record.media.name,w.backend.backend);
        if(saved!=Save::Saved)return deferred("Video account request not saved");
        return w.ready()?progress():cancelled();
    }
    if(!w.record.media.bytes){
        const Identify identified=identify(path,w.record,Work::check,&w);
        if(identified==Identify::Cancelled)return cancelled();
        if(identified==Identify::Invalid||identified==Identify::Changed)return rejected("Video source changed or invalid");
        if(identified!=Identify::Ready)return deferred("Video identity unavailable");
        if(!w.ready())return cancelled();
        if(save(id,w.record)!=Save::Saved)return deferred("Video identity not saved");
    }
    if(!w.backend.token[0])return {Step::Deferred,0,60000,"Device registration required"};
    bool admitted=false;
    BackendResult result{BackendOutcome::Invalid,0};
    if(!w.record.session[0]){
        result=w.call(BackendOperation::Admit);
        if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,result);
        if(w.response.state==State::Complete||w.response.state==State::Verifying)return finishReply(w);
        if(!w.ready())return cancelled();
        if(!saveResponse(id,w))return deferred("Video session not saved");
        admitted=true;
    }
    // Newly admitted credentials are already current and the identity/session
    // have been read back from storage. Do not reopen TLS just to renew them.
    if(!admitted){
        result=w.call(BackendOperation::Status);
        if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,result);
        if(w.response.generation!=w.record.generation){
            // Recover a lost recovery reply without reusing an old object's URL.
            if(!w.ready())return cancelled();
            if(!saveResponse(id,w))return deferred("Video generation not saved");
            return progress();
        }
        if(w.response.state==State::Complete||w.response.state==State::Verifying)return finishReply(w);
        if(w.response.state==State::Failed){
            if(w.record.generation>=3)return rejected("Video recovery limit reached");
            result=w.call(BackendOperation::Recover);
            if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,result);
            if(w.response.state==State::Complete)return finishReply(w);
            if(w.response.generation==w.record.generation)return {Step::Retry,0,0,"Video recovery pending"};
            if(!w.ready())return cancelled();
            if(!saveResponse(id,w))return deferred("Video recovery not saved");
            return progress();
        }
        // Renew only scoped credentials, retaining the exact saved session identity.
        result=w.call(BackendOperation::Admit);
        if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,result);
        if(w.response.state==State::Complete||w.response.state==State::Verifying)return finishReply(w);
    }
    if(w.response.state!=State::Pending||!w.response.hasUpload)return {Step::Retry,0,0,"Video credentials unavailable"};
    if(!w.record.endpoint[0]){
        if(!w.ready())return cancelled();
        if(!saveResponse(id,w))return deferred("Video endpoint not saved");
    } else if(strcmp(w.record.endpoint,w.response.endpoint))return rejected("Video storage destination changed");
    if(!w.ready())return cancelled();
    const bool creating=!w.record.location[0];
    w.onProgress=onProgress;
    auto sent=transfer(id,path,w.record,w.response,Work::check,&w,Work::report);
    // Empty TUS creation durably saves its URL before returning. Use the same
    // scoped admission for the first chunk; do not stop/restart the worker and
    // renew authorization for an object created moments ago. Still one PATCH
    // per turn, and cancellation/credential revision is checked at the boundary.
    if(creating&&sent.outcome==Transfer::Progress&&w.record.location[0]){
        if(!w.ready())return cancelled();
        sent=transfer(id,path,w.record,w.response,Work::check,&w,Work::report);
    }
    if(!w.ready())return cancelled();
    if(sent.outcome==Transfer::Cancelled)return cancelled();
    if(sent.outcome==Transfer::NoMemory)return deferred("Video memory unavailable");
    if(sent.outcome==Transfer::Storage)return deferred("Video storage unavailable");
    if(sent.outcome==Transfer::Invalid)return rejected("Video transfer state invalid");
    if(sent.outcome==Transfer::Progress)return progress();
    if(sent.httpStatus==413)return {Step::Rejected,413,0,"Video too large"};
    const bool expired=sent.httpStatus==404||sent.httpStatus==410;
    const bool possiblyStored=sent.outcome==Transfer::Uncertain||expired||sent.httpStatus==409||sent.httpStatus==400;
    if(sent.outcome!=Transfer::Verify&&!possiblyStored)return {Step::Retry,sent.httpStatus,0,
        sent.httpStatus==401||sent.httpStatus==403?"Storage access denied":
        sent.httpStatus==429?"Storage busy; retrying":
        sent.httpStatus>=500?"Storage unavailable":
        sent.httpStatus==0?"Connection failed":"Storage reply invalid"};
    // Provider resource expiry/conflict can also mean the object already exists.
    // Ask the backend to verify before allocating another resource URL.
    result=w.call(BackendOperation::Complete);
    if(result.outcome==BackendOutcome::Reply&&
       (w.response.state==State::Complete||w.response.state==State::Verifying))return finishReply(w);
    if(expired&&result.outcome!=BackendOutcome::Cancelled&&w.ready()){
        w.record.location[0]=0;
        if(save(id,w.record)!=Save::Saved)return deferred("Expired video URL not cleared");
    }
    if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,result);
    return progress(5000);
}
} }
