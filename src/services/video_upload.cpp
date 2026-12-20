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
const char* stageName(BackendOperation op){
    switch(op){
        case BackendOperation::Admit:return "admit";
        case BackendOperation::Status:return "status";
        case BackendOperation::Complete:return "complete";
        case BackendOperation::Recover:return "recover";
    }
    return "none";
}
Result progress(const char* stage,uint32_t size,uint32_t offset,uint32_t chunkBytes,
                uint32_t elapsedMs,bool madeProgress,uint32_t wait=250){
    return Result(Step::Progress,0,wait,"Video progress saved",stage,size,offset,chunkBytes,elapsedMs,0,madeProgress,false);
}
Result sessionRetry(unsigned httpStatus,const char* reason,const char* stage,uint32_t size,
                    uint32_t offset,uint32_t elapsedMs,int tlsErr=0,uint32_t wait=2000){
    return Result(Step::Retry,httpStatus,wait,reason,stage,size,offset,0,elapsedMs,tlsErr,false,true);
}
Result deferred(const char* reason,const char* stage="none",uint32_t size=0,uint32_t offset=0,
                uint32_t elapsedMs=0,int tlsErr=0,uint32_t wait=5000){
    return Result(Step::Deferred,0,wait,reason,stage,size,offset,0,elapsedMs,tlsErr,false,false);
}
// The card, or the record on it, could not be read or written.
Result storageFault(const char* reason,const char* stage="none",uint32_t size=0,uint32_t offset=0,
                    uint32_t elapsedMs=0,int tlsErr=0){
    return Result(Step::LocalFault,0,0,reason,stage,size,offset,0,elapsedMs,tlsErr,false,false);
}
// Kami itself (not the storage provider) refused this account or device.
Result signIn(unsigned httpStatus,const char* reason,const char* stage,uint32_t size,uint32_t elapsedMs,int tlsErr){
    return Result(Step::SignIn,httpStatus,0,reason,stage,size,0,0,elapsedMs,tlsErr,false,false);
}
Result rejected(const char* reason,const char* stage="none",uint32_t size=0,uint32_t offset=0,
                uint32_t elapsedMs=0,int tlsErr=0,unsigned httpStatus=0){
    return Result(Step::Rejected,httpStatus,0,reason,stage,size,offset,0,elapsedMs,tlsErr,false,false);
}
Result cancelled(const char* stage="none",uint32_t size=0,uint32_t offset=0,uint32_t chunkBytes=0,
                 uint32_t elapsedMs=0,int tlsErr=0){
    return Result(Step::Cancelled,0,0,"Video paused",stage,size,offset,chunkBytes,elapsedMs,tlsErr,false,false);
}
Result backendFailure(Work& w,BackendOperation op,const BackendResult& result){
    const char* stage=stageName(op);
    const uint32_t size=w.record.media.bytes;
    if(result.outcome==BackendOutcome::Cancelled)return cancelled(stage,size,0,0,result.elapsedMs,result.tlsErr);
    if(result.outcome==BackendOutcome::NoMemory)return deferred("Video memory unavailable",stage,size,0,result.elapsedMs,result.tlsErr);
    if(result.outcome==BackendOutcome::Invalid)return rejected("Video binding invalid",stage,size,0,result.elapsedMs,result.tlsErr);
    if(result.outcome==BackendOutcome::HttpError){
        if(result.httpStatus==413)return rejected("Video too large",stage,size,0,result.elapsedMs,result.tlsErr,413);
        if(result.httpStatus==401){
            core::secrets::setDeviceTokenFor(w.backend,"");
            return signIn(401,"Device registration required",stage,size,result.elapsedMs,result.tlsErr);
        }
        if(result.httpStatus==403)return signIn(403,"Video account unavailable",stage,size,result.elapsedMs,result.tlsErr);
        if(result.httpStatus==404)return rejected("Video session unavailable",stage,size,0,result.elapsedMs,result.tlsErr,404);
        if(result.httpStatus==400)return rejected("Video request rejected",stage,size,0,result.elapsedMs,result.tlsErr,400);
    }
    return Result(Step::Retry,result.httpStatus,0,
        result.httpStatus==429?"Server busy; retrying":
        result.httpStatus>=500?"Server unavailable":
        result.httpStatus==408?"Server timeout":
        result.httpStatus==0?"Connection failed":"Video backend retry",
        stage,size,0,0,result.elapsedMs,result.tlsErr,false,false);
}
Result finishReply(Work& w,const char* stage,uint32_t offset,uint32_t chunkBytes,
                   uint32_t elapsedMs,bool newlyVerified){
    if(w.response.state==State::Complete)
        return Result(Step::Complete,200,0,"Video receipt verified",stage,w.record.media.bytes,w.record.media.bytes,chunkBytes,elapsedMs,0,true,false);
    return progress(stage,w.record.media.bytes,offset,chunkBytes,elapsedMs,newlyVerified,5000u);
}
// The saved record is missing, damaged or describes different bytes: replace it
// with an empty one, so the next turn fingerprints the file and asks for a new session.
Result startOver(Work& w,const char* id,const char* path,const char* stage){
    const char* name=strrchr(path,'/');
    if(!name||!erase(id)||restart(id,name+1,w.backend.backend)!=Save::Saved)
        return storageFault("Video record not saved",stage);
    return Result(Step::Restarted,0,250u,"Video upload restarted",stage);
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
    if(!id||!path||!checkpoint)return rejected("Video request invalid","init");
    Owned owned(checkpoint,context);if(!owned.value)return deferred("Video memory unavailable","init");
    Work& w=*owned.value;
    if(!w.ready())return cancelled("init");
    const Load loaded=load(id,w.record);
    if(loaded==Load::InvalidId)return rejected("Video name not supported","init");
    if(loaded==Load::NoMemory)return deferred("Video memory unavailable","init");
    if(loaded==Load::Unavailable)return storageFault("Video storage unavailable","init");
    char fingerprint[65];
    if(!binding(w.backend.backend,fingerprint))return deferred("Backend account required","account",w.record.media.bytes,0,0,0,60000u);
    if(loaded!=Load::Ready)return startOver(w,id,path,"init");
    // Video transfer is HTTPS-only. A plain-http backend (the development RAM
    // override) waits instead of failing the video permanently.
    if(strncmp(w.backend.backend.url,"https://",8))
        return deferred("Video upload needs an https backend","account",w.record.media.bytes,0,0,0,600000u);
    namespace accounts=video_upload_accounts;
    auto access=accounts::access(w.backend,w.record.backendBinding);
    // Unchanged credentials already identify the explicitly queued destination.
    // Profile identity is needed to authorize a changed binding, not ordinary
    // uploads or explicit Send file now on older backends without profile.id.
    if(strcmp(fingerprint,w.record.backendBinding)) {
        if(access==accounts::Access::Unavailable)return deferred("Checking video account","account",w.record.media.bytes,0,0,0,15000u);
        if(!w.backend.token[0])return deferred("Device registration required","account",w.record.media.bytes,0,0,0,60000u);
        if(access==accounts::Access::UnknownAccount && w.record.session[0]) {
            // Legacy v1 records have no verified owner mapping. A successful
            // Status reply proves this exact session/media belongs to the
            // current authenticated account/device. Never infer ownership from
            // a 404, an email/name, or a credential string.
            char oldBinding[65];strcpy(oldBinding,w.record.backendBinding);
            strcpy(w.record.backendBinding,fingerprint);
            const auto proof=w.call(BackendOperation::Status);
            if(proof.outcome==BackendOutcome::Reply) {
                if(!accounts::rememberVerifiedLegacy(w.backend,oldBinding))return storageFault("Video account identity not saved","account",w.record.media.bytes,0,proof.elapsedMs);
                access=accounts::Access::SameAccount;
                if(w.response.state==State::Complete||w.response.state==State::Verifying)
                    return finishReply(w,"status",w.record.media.bytes,0,proof.elapsedMs,false);
            } else if(!(proof.outcome==BackendOutcome::HttpError && (proof.httpStatus==403||proof.httpStatus==404))) {
                return backendFailure(w,BackendOperation::Status,proof);
            }
        }
        if(access==accounts::Access::Unavailable)return deferred("Checking video account","account",w.record.media.bytes,0,0,0,15000u);
        // Ownership is settled by the media receipt before this runs: the queue
        // withdraws videos owned by another account and not adopted here. A
        // different credential binding for another person therefore means this
        // account owns or adopted the video: start a fresh session for it.
        if(access!=accounts::Access::SameAccount)access=accounts::Access::Send;
        if(!w.ready())return cancelled("account",w.record.media.bytes);
        const auto saved=access==accounts::Access::SameAccount
            ? reauthorize(id,w.backend.backend)
            : restart(id,w.record.media.name,w.backend.backend);
        if(saved!=Save::Saved)return storageFault("Video account request not saved","account",w.record.media.bytes);
        return w.ready()?progress("account",w.record.media.bytes,0,0,0,false):cancelled("account",w.record.media.bytes);
    }
    if(!w.record.media.bytes){
        const Identify identified=identify(path,w.record,Work::check,&w);
        if(identified==Identify::Cancelled)return cancelled("identify");
        if(identified==Identify::Changed)return startOver(w,id,path,"identify");
        if(identified==Identify::Invalid)return rejected("Video file not supported","identify");
        if(identified==Identify::NoMemory)return deferred("Video memory unavailable","identify");
        if(identified!=Identify::Ready)return storageFault("Video identity unavailable","identify");
        if(!w.ready())return cancelled("identify",w.record.media.bytes);
        if(save(id,w.record)!=Save::Saved)return storageFault("Video identity not saved","identify",w.record.media.bytes);
    }
    if(!w.backend.token[0])return deferred("Device registration required","account",w.record.media.bytes,0,0,0,60000u);
    bool admitted=false;
    BackendResult result{BackendOutcome::Invalid,0};
    if(!w.record.session[0]){
        result=w.call(BackendOperation::Admit);
        if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,BackendOperation::Admit,result);
        if(w.response.state==State::Complete||w.response.state==State::Verifying)
            return finishReply(w,"admit",w.record.media.bytes,0,result.elapsedMs,false);
        if(!w.ready())return cancelled("admit",w.record.media.bytes);
        if(!saveResponse(id,w))return storageFault("Video session not saved","admit",w.record.media.bytes,0,result.elapsedMs);
        admitted=true;
    }
    // Newly admitted credentials are already current and the identity/session
    // have been read back from storage. Do not reopen TLS just to renew them.
    if(!admitted){
        result=w.call(BackendOperation::Status);
        if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,BackendOperation::Status,result);
        if(w.response.generation!=w.record.generation){
            // Recover a lost recovery reply without reusing an old object's URL.
            if(!w.ready())return cancelled("status",w.record.media.bytes);
            if(!saveResponse(id,w))return storageFault("Video generation not saved","status",w.record.media.bytes,0,result.elapsedMs);
            return progress("status",w.record.media.bytes,0,0,result.elapsedMs,true);
        }
        if(w.response.state==State::Complete||w.response.state==State::Verifying)
            return finishReply(w,"status",w.record.media.bytes,0,result.elapsedMs,false);
        if(w.response.state==State::Failed){
            if(w.record.generation>=3)return rejected("Video recovery limit reached","recover",w.record.media.bytes,0,result.elapsedMs);
            result=w.call(BackendOperation::Recover);
            if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,BackendOperation::Recover,result);
            if(w.response.state==State::Complete)return finishReply(w,"recover",w.record.media.bytes,0,result.elapsedMs,false);
            if(w.response.generation==w.record.generation)
                return sessionRetry(0,"Video recovery pending","recover",w.record.media.bytes,0,result.elapsedMs,0,2000u);
            if(!w.ready())return cancelled("recover",w.record.media.bytes);
            if(!saveResponse(id,w))return storageFault("Video recovery not saved","recover",w.record.media.bytes,0,result.elapsedMs);
            return progress("recover",w.record.media.bytes,0,0,result.elapsedMs,true);
        }
        // Renew only scoped credentials, retaining the exact saved session identity.
        result=w.call(BackendOperation::Admit);
        if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,BackendOperation::Admit,result);
        if(w.response.state==State::Complete||w.response.state==State::Verifying)
            return finishReply(w,"admit",w.record.media.bytes,0,result.elapsedMs,false);
    }
    if(w.response.state!=State::Pending||!w.response.hasUpload)
        return sessionRetry(0,"Video credentials unavailable","admit",w.record.media.bytes,0,result.elapsedMs,0,2000u);
    if(!w.record.endpoint[0]){
        if(!w.ready())return cancelled("admit",w.record.media.bytes);
        if(!saveResponse(id,w))return storageFault("Video endpoint not saved","admit",w.record.media.bytes,0,result.elapsedMs);
    } else if(strcmp(w.record.endpoint,w.response.endpoint))
        return rejected("Video storage destination changed","admit",w.record.media.bytes,0,result.elapsedMs);
    if(!w.ready())return cancelled("admit",w.record.media.bytes);
    const bool creating=!w.record.location[0];
    w.onProgress=onProgress;
    auto sent=transfer(id,path,w.record,w.response,Work::check,&w,Work::report);
    // Empty TUS creation durably saves its URL before returning. Use the same
    // scoped admission for the first chunk; do not stop/restart the worker and
    // renew authorization for an object created moments ago. Still one PATCH
    // per turn, and cancellation/credential revision is checked at the boundary.
    if(creating&&sent.outcome==Transfer::Progress&&w.record.location[0]){
        if(!w.ready())return cancelled(sent.stage,w.record.media.bytes,sent.offset,sent.chunkBytes,sent.elapsedMs,sent.tlsErr);
        sent=transfer(id,path,w.record,w.response,Work::check,&w,Work::report);
    }
    if(!w.ready())return cancelled(sent.stage,w.record.media.bytes,sent.offset,sent.chunkBytes,sent.elapsedMs,sent.tlsErr);
    if(sent.outcome==Transfer::Cancelled)return cancelled(sent.stage,w.record.media.bytes,sent.offset,sent.chunkBytes,sent.elapsedMs,sent.tlsErr);
    if(sent.outcome==Transfer::NoMemory)return deferred("Video memory unavailable",sent.stage,w.record.media.bytes,sent.offset,sent.elapsedMs,sent.tlsErr);
    if(sent.outcome==Transfer::Storage)return storageFault("Video storage unavailable",sent.stage,w.record.media.bytes,sent.offset,sent.elapsedMs,sent.tlsErr);
    if(sent.outcome==Transfer::Invalid)return startOver(w,id,path,sent.stage);
    if(sent.outcome==Transfer::Progress)
        return progress(sent.stage,w.record.media.bytes,sent.offset,sent.chunkBytes,sent.elapsedMs,true);
    if(sent.httpStatus==413)return rejected("Video too large",sent.stage,w.record.media.bytes,sent.offset,sent.elapsedMs,sent.tlsErr,413);
    const bool expired=sent.httpStatus==404||sent.httpStatus==410;
    const bool possiblyStored=sent.outcome==Transfer::Uncertain||expired||sent.httpStatus==409||sent.httpStatus==400;
    if(sent.outcome!=Transfer::Verify&&!possiblyStored){
        if(sent.httpStatus==401||sent.httpStatus==403)
            return sessionRetry(sent.httpStatus,"Storage access denied",sent.stage,w.record.media.bytes,sent.offset,sent.elapsedMs,sent.tlsErr,2000u);
        return Result(Step::Retry,sent.httpStatus,0,
            sent.httpStatus==429?"Storage busy; retrying":
            sent.httpStatus==408?"Storage timeout":
            sent.httpStatus>=500?"Storage unavailable":
            sent.httpStatus==0?"Connection failed":"Storage reply invalid",
            sent.stage,w.record.media.bytes,sent.offset,sent.chunkBytes,sent.elapsedMs,sent.tlsErr,false,false);
    }
    // Provider resource expiry/conflict can also mean the object already exists.
    // Ask the backend to verify before allocating another resource URL.
    result=w.call(BackendOperation::Complete);
    const uint32_t totalElapsed=sent.elapsedMs+result.elapsedMs;
    if(result.outcome==BackendOutcome::Reply&&
       (w.response.state==State::Complete||w.response.state==State::Verifying))
        return finishReply(w,sent.outcome==Transfer::Verify?"complete":sent.stage,sent.offset,sent.chunkBytes,totalElapsed,sent.chunkBytes>0);
    if(expired&&result.outcome!=BackendOutcome::Cancelled&&w.ready()){
        w.record.location[0]=0;
        if(save(id,w.record)!=Save::Saved)return storageFault("Expired video URL not cleared",sent.stage,w.record.media.bytes,sent.offset,totalElapsed,sent.tlsErr);
        if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,BackendOperation::Complete,result);
        return sessionRetry(sent.httpStatus,"Expired video URL cleared",sent.stage,w.record.media.bytes,sent.offset,totalElapsed,sent.tlsErr,2000u);
    }
    if(result.outcome!=BackendOutcome::Reply)return backendFailure(w,BackendOperation::Complete,result);
    if(sent.httpStatus==400)return rejected("Storage request rejected",sent.stage,w.record.media.bytes,sent.offset,totalElapsed,sent.tlsErr,400);
    return sessionRetry(sent.httpStatus,"Video verification pending","complete",w.record.media.bytes,sent.offset,totalElapsed,sent.tlsErr,5000u);
}
} }
