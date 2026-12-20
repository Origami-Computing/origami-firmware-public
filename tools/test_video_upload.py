"""Exercise the production video coordinator with deterministic state/transport owners."""
from pathlib import Path
import subprocess,tempfile,os
ROOT=Path(__file__).resolve().parents[1]
JSON=Path(os.environ.get('ARDUINOJSON_SRC',ROOT/'.pio/libdeps/esp32-s3-menu-n16r8/ArduinoJson/src'))
with tempfile.TemporaryDirectory() as directory:
 p=Path(directory)
 (p/'esp_heap_caps.h').write_text('''#pragma once
#include <stddef.h>
constexpr int MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
void* heap_caps_malloc(size_t,int);void heap_caps_free(void*);
''')
 (p/'main.cpp').write_text(r'''
#include "services/video_upload.h"
#include "services/video_upload_accounts.h"
#include "services/video_upload_transfer.h"
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <cstdio>
using namespace services::video_upload;
using core::video_upload::State;
Resume persisted;core::secrets::BackendRequest config;
bool stopped=false,noMemory=false,saveOk=true,changeDuringRequest=false,changeDuringTransfer=false,createUrl=false,cancelAfterCreate=false;
namespace accounts=services::video_upload_accounts;
accounts::Access accessResult=accounts::Access::SameAccount,reviewResult=accounts::Access::Review;
bool legacySave=true,changeDuringRestart=false;int reviews=0,restarts=0,renewals=0,legacySaves=0;
namespace services {namespace video_upload_accounts {
 Access access(const core::secrets::BackendRequest&,const char*){return accessResult;}
 Access requestReview(const core::secrets::BackendRequest&){++reviews;return reviewResult;}
 bool rememberVerifiedLegacy(const core::secrets::BackendRequest&,const char*){++legacySaves;return legacySave;}
}}
Load loaded=Load::Ready;Identify identified=Identify::Ready;
TransferResult transferred{Transfer::Progress,204};int allocations=0,saves=0,hashes=0,transfers=0,tokenClears=0;
struct Reply {BackendOperation op;BackendOutcome outcome;unsigned code;State state;unsigned generation;};
std::vector<Reply> replies;size_t at=0;
void* heap_caps_malloc(size_t n,int caps){assert(caps==3);if(noMemory)return nullptr;++allocations;return malloc(n);}
void heap_caps_free(void* p){if(p){--allocations;free(p);}}
namespace core {namespace secrets {
BackendRequest backendRequest(){return config;}
bool setDeviceTokenFor(const BackendRequest& request,const char* token){assert(request.revision==config.revision&&!token[0]);++tokenClears;config.token[0]=0;return true;}
}}
namespace services {namespace video_upload {
bool binding(const core::secrets::BackendConfig& backend,char (&out)[65]){if(!backend.apiKey[0])return false;memset(out,!strcmp(backend.apiKey,"account")?'b':'c',64);out[64]=0;return true;}
Load load(const char*,Resume& out){out=persisted;return loaded;}
Save save(const char*,const Resume& r){++saves;if(!saveOk)return Save::Unavailable;persisted=r;return Save::Saved;}
Save restart(const char*,const char* name,const core::secrets::BackendConfig& backend){
 ++restarts;if(!saveOk)return Save::Unavailable;Resume fresh;strcpy(fresh.media.name,name);
 binding(backend,fresh.backendBinding);persisted=fresh;if(changeDuringRestart)++config.revision;return Save::Saved;
}
Save reauthorize(const char*,const core::secrets::BackendConfig& backend){
 ++renewals;if(!saveOk)return Save::Unavailable;binding(backend,persisted.backendBinding);
 if(changeDuringRestart)++config.revision;return Save::Saved;
}
bool eraseOk=true;int erases=0;bool erase(const char*){++erases;return eraseOk;}
Identify identify(const char*,Resume& r,bool (*check)(void*),void* context){++hashes;if(!check(context))return Identify::Cancelled;if(identified==Identify::Ready){r.media.bytes=100;memset(r.media.sha256,'a',64);}return identified;}
BackendResult request(BackendOperation op,const core::secrets::BackendRequest&,const Resume& r,core::video_upload::Response& out,bool (*check)(void*),void* context){
 assert(check(context));assert(at<replies.size());const auto expected=replies[at++];assert(op==expected.op);
 out={};out.state=expected.state;out.generation=expected.generation;
 strcpy(out.session,"11111111-1111-4111-8111-111111111111");
 if(op==BackendOperation::Admit&&out.state==State::Pending){out.hasUpload=true;strcpy(out.endpoint,"https://storage.invalid/storage/v1/upload/resumable/sign");strcpy(out.token,"scoped");}
 if(changeDuringRequest)++config.revision;
 return {expected.outcome,expected.code};
}
TransferResult transfer(const char*,const char*,Resume& r,const core::video_upload::Response& admission,bool (*check)(void*),void* context,void (*progress)(void*,uint32_t,uint32_t)){
 assert(check(context)&&admission.hasUpload&&r.session[0]&&r.media.bytes);if(progress)progress(context,40,r.media.bytes);assert(!strcmp(persisted.endpoint,r.endpoint));++transfers;if(changeDuringTransfer){++config.revision;if(!check(context))return {Transfer::Cancelled,0};}if(createUrl&&!r.location[0]){strcpy(r.location,"https://storage.invalid/storage/v1/upload/resumable/sign/new");persisted=r;if(cancelAfterCreate)stopped=true;return {Transfer::Progress,201};}return transferred;
}
}}
bool checkpoint(void*){return !stopped;}
void reset(bool session=true){
 assert(!allocations);persisted={};config={};strcpy(config.backend.url,"https://backend.invalid");strcpy(config.backend.apiKey,"account");strcpy(config.token,"bearer");config.revision=7;
 strcpy(persisted.media.name,"VID_test.avi");persisted.media.bytes=100;memset(persisted.media.sha256,'a',64);memset(persisted.backendBinding,'b',64);
 if(session){strcpy(persisted.session,"11111111-1111-4111-8111-111111111111");strcpy(persisted.endpoint,"https://storage.invalid/storage/v1/upload/resumable/sign");strcpy(persisted.location,"https://storage.invalid/storage/v1/upload/resumable/sign/old");}
 stopped=noMemory=changeDuringRequest=changeDuringTransfer=createUrl=cancelAfterCreate=false;saveOk=true;loaded=Load::Ready;identified=Identify::Ready;
 accessResult=accounts::Access::SameAccount;reviewResult=accounts::Access::Review;
 legacySave=true;changeDuringRestart=false;reviews=restarts=renewals=legacySaves=0;
 transferred={Transfer::Progress,204};at=0;saves=hashes=transfers=tokenClears=0;replies.clear();
}
void reply(BackendOperation op,State state=State::Pending,unsigned generation=0,BackendOutcome outcome=BackendOutcome::Reply,unsigned code=200){replies.push_back({op,outcome,code,state,generation});}
Result run(){auto result=advance("VID_test.avi","/videos/VID_test.avi",checkpoint,nullptr);assert(!allocations&&at==replies.size());return result;}
int main(){
 reset(false);persisted.media.bytes=0;persisted.media.sha256[0]=0;reply(BackendOperation::Admit);assert(run().step==Step::Progress&&hashes==1&&saves==2&&persisted.media.bytes&&transfers==1);
 reset(false);persisted.media.bytes=0;persisted.media.sha256[0]=0;saveOk=false;assert(run().step==Step::LocalFault&&!persisted.media.bytes);
 reset(false);reply(BackendOperation::Admit);assert(run().step==Step::Progress&&saves==1&&persisted.session[0]&&transfers==1);
 reset(false);createUrl=true;reply(BackendOperation::Admit);reply(BackendOperation::Complete,State::Complete);transferred={Transfer::Verify,204};assert(run().step==Step::Complete&&transfers==2&&persisted.location[0]);
 reset(false);createUrl=cancelAfterCreate=true;reply(BackendOperation::Admit);assert(run().step==Step::Cancelled&&transfers==1&&persisted.location[0]);
 reset(false);reply(BackendOperation::Admit);saveOk=false;assert(run().step==Step::LocalFault&&!transfers&&!persisted.session[0]);
 reset(false);reply(BackendOperation::Admit);changeDuringRequest=true;assert(run().step==Step::Cancelled&&!transfers&&!saves);
 reset(false);reply(BackendOperation::Admit,State::Verifying);assert(run().step==Step::Progress&&!transfers);
 reset(false);reply(BackendOperation::Admit,State::Complete);assert(run().step==Step::Complete&&!transfers);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);changeDuringTransfer=true;assert(run().step==Step::Cancelled&&transfers==1);
 reset();reply(BackendOperation::Status,State::Verifying);assert(run().step==Step::Progress&&!transfers&&!saves);
 reset();reply(BackendOperation::Status,State::Complete);assert(run().step==Step::Complete&&!transfers);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);assert(run().step==Step::Progress&&transfers==1&&!hashes);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);reply(BackendOperation::Complete,State::Complete);transferred={Transfer::Verify,200};assert(run().step==Step::Complete&&transfers==1);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);reply(BackendOperation::Complete,State::Complete);transferred={Transfer::Uncertain,0};assert(run().step==Step::Complete&&transfers==1);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);reply(BackendOperation::Complete,State::Verifying);transferred={Transfer::Uncertain,0};assert(run().step==Step::Progress);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);reply(BackendOperation::Complete,State::Verifying);transferred={Transfer::Verify,200};assert(run().step==Step::Progress);
 reset();reply(BackendOperation::Status,State::Failed);reply(BackendOperation::Recover,State::Pending,1);assert(run().step==Step::Progress&&persisted.generation==1&&!persisted.location[0]&&!persisted.endpoint[0]);
 // Recovery succeeded remotely, but its reply/save was lost. Status repairs the
 // saved generation and clears old provider state before any new transfer.
 reset();reply(BackendOperation::Status,State::Pending,1);assert(run().step==Step::Progress&&persisted.generation==1&&!persisted.location[0]&&!transfers);
 reset();reply(BackendOperation::Status,State::Pending,1);saveOk=false;assert(run().step==Step::LocalFault&&persisted.generation==0&&persisted.location[0]);
 reset();persisted.generation=3;reply(BackendOperation::Status,State::Failed,3);assert(run().step==Step::Rejected);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);reply(BackendOperation::Complete,State::Complete);transferred={Transfer::Retry,404};assert(run().step==Step::Complete&&persisted.location[0]);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);reply(BackendOperation::Complete,State::Pending,0,BackendOutcome::HttpError,503);transferred={Transfer::Retry,410};assert(run().step==Step::Retry&&!persisted.location[0]);
 reset();reply(BackendOperation::Status,State::Pending,0,BackendOutcome::HttpError,401);{auto r=run();assert(r.step==Step::SignIn&&r.httpStatus==401&&!r.sessionRetry&&tokenClears==1);}
 reset();reply(BackendOperation::Status,State::Pending,0,BackendOutcome::HttpError,403);{auto r=run();assert(r.step==Step::SignIn&&r.httpStatus==403&&!tokenClears);}
 reset();reply(BackendOperation::Status,State::Pending,0,BackendOutcome::HttpError,404);assert(run().step==Step::Rejected&&!transfers);
 // Size refusal is permanent at either admission or the direct storage hop.
 reset(false);reply(BackendOperation::Admit,State::Pending,0,BackendOutcome::HttpError,413);
 {auto r=run();assert(r.step==Step::Rejected&&r.httpStatus==413&&!transfers&&!strcmp(r.reason,"Video too large"));}
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);transferred={Transfer::Retry,413};
 {auto r=run();assert(r.step==Step::Rejected&&r.httpStatus==413&&transfers==1&&!strcmp(r.reason,"Video too large"));}
 for(unsigned code:{0u,401u,403u,429u,503u}){
  reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);transferred={Transfer::Retry,code};
  auto r=run();assert(r.step==Step::Retry&&r.httpStatus==code&&strcmp(r.reason,"Video storage retry"));
 }
 reset();reply(BackendOperation::Status);changeDuringRequest=true;assert(run().step==Step::Cancelled&&!transfers&&!saves);
 reset();strcpy(config.backend.apiKey,"replacement-key");assert(run().step==Step::Progress&&renewals==1&&!restarts&&!reviews&&!transfers&&persisted.session[0]&&persisted.location[0]);
 reply(BackendOperation::Status,State::Complete);assert(run().step==Step::Complete&&!hashes);
 reset();strcpy(config.backend.apiKey,"replacement-key");saveOk=false;assert(run().step==Step::LocalFault&&persisted.session[0]&&!transfers);
 reset();strcpy(config.backend.apiKey,"replacement-key");changeDuringRestart=true;assert(run().step==Step::Cancelled&&!transfers);
 reset();accessResult=accounts::Access::Unavailable;reply(BackendOperation::Status,State::Complete);assert(run().step==Step::Complete&&!transfers&&!restarts);
 reset();accessResult=accounts::Access::Unavailable;strcpy(config.backend.apiKey,"changed-without-profile");assert(run().step==Step::Deferred&&!transfers&&!restarts&&!reviews);
 // The media receipt already decided ownership before this runs (another account's
 // videos are withdrawn by the queue). A different person's credentials here mean
 // this account owns or adopted the video: a fresh session, never the old review.
 for(auto a:{accounts::Access::Review,accounts::Access::Keep}){
  reset();strcpy(config.backend.apiKey,"different-account");accessResult=reviewResult=a;
  assert(run().step==Step::Progress&&restarts==1&&!reviews&&!transfers);}
 reset();strcpy(config.backend.apiKey,"different-account");accessResult=accounts::Access::Send;assert(run().step==Step::Progress&&restarts==1&&!reviews);
 reset();strcpy(config.backend.apiKey,"legacy-replacement");accessResult=accounts::Access::UnknownAccount;reply(BackendOperation::Status);
 assert(run().step==Step::Progress&&legacySaves==1&&renewals==1&&!restarts&&!reviews);
 reset();strcpy(config.backend.apiKey,"legacy-replacement");accessResult=accounts::Access::UnknownAccount;reply(BackendOperation::Status,State::Complete);
 assert(run().step==Step::Complete&&legacySaves==1&&!restarts&&!reviews);
 reset();strcpy(config.backend.apiKey,"legacy-replacement");accessResult=accounts::Access::UnknownAccount;reply(BackendOperation::Status);legacySave=false;
 assert(run().step==Step::LocalFault&&!restarts&&!transfers);
 reset();strcpy(config.backend.apiKey,"legacy-other");accessResult=accounts::Access::UnknownAccount;reply(BackendOperation::Status,State::Pending,0,BackendOutcome::HttpError,404);
 assert(run().step==Step::Progress&&restarts==1&&!reviews&&!legacySaves); // unproven legacy owner: fresh session for this account
 reset();strcpy(config.backend.apiKey,"legacy-other");accessResult=accounts::Access::UnknownAccount;reply(BackendOperation::Status,State::Pending,0,BackendOutcome::HttpError,503);
 assert(run().step==Step::Retry&&!reviews&&!legacySaves&&!restarts);
 reset(false);strcpy(config.backend.apiKey,"legacy-other");accessResult=accounts::Access::UnknownAccount;reviewResult=accounts::Access::Send;
 assert(run().step==Step::Progress&&restarts==1&&!legacySaves);
 reset();config.token[0]=0;assert(run().step==Step::Deferred);
 // A missing or damaged record starts over with an empty one; the card failing is a fault.
 for(auto state:{Load::Missing,Load::Corrupt}){
  reset();loaded=state;assert(run().step==Step::Restarted&&restarts==1&&!persisted.session[0]&&!persisted.media.bytes&&!strcmp(persisted.media.name,"VID_test.avi"));
  reset();loaded=state;saveOk=false;assert(run().step==Step::LocalFault);
  reset();loaded=state;eraseOk=false;assert(run().step==Step::LocalFault&&!restarts);eraseOk=true;
  reset();loaded=state;config.backend.apiKey[0]=0;assert(run().step==Step::Deferred&&!restarts);}
 reset();loaded=Load::InvalidId;assert(run().step==Step::Rejected&&!restarts);
 reset();loaded=Load::Unavailable;assert(run().step==Step::LocalFault);
 reset();loaded=Load::NoMemory;assert(run().step==Step::Deferred);
 // The same for what fingerprinting the file finds.
 {struct {Identify found;Step step;} const cases[]={{Identify::Changed,Step::Restarted},{Identify::Invalid,Step::Rejected},
   {Identify::NoMemory,Step::Deferred},{Identify::Unavailable,Step::LocalFault}};
  for(auto& c:cases){reset(false);persisted.media.bytes=0;identified=c.found;assert(run().step==c.step);}}
 for(auto outcome:{Transfer::Storage,Transfer::Invalid}){reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);transferred={outcome,0};
  assert(run().step==(outcome==Transfer::Storage?Step::LocalFault:Step::Restarted));}
 reset();noMemory=true;assert(run().step==Step::Deferred);
 reset();stopped=true;assert(run().step==Step::Cancelled);
 reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);transferred={Transfer::Cancelled,0};assert(run().step==Step::Cancelled);
 {reset();reply(BackendOperation::Status);reply(BackendOperation::Admit);uint32_t seen[2]={0,0};
  auto result=advance("VID_test.avi","/videos/VID_test.avi",checkpoint,seen,[](void* c,uint32_t sent,uint32_t total){auto* s=static_cast<uint32_t*>(c);s[0]=sent;s[1]=total;});
  assert(result.step==Step::Progress&&seen[0]==40&&seen[1]==100&&!allocations);}
 puts("PASS actual video coordinator: identity/session persistence, scoped renewal, verification, lost recovery, URL expiry, cancellation and account changes");
}
''')
 subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined','-I'+str(p),'-I'+str(ROOT/'include'),'-I'+str(JSON),str(ROOT/'src/services/video_upload.cpp'),str(p/'main.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
