"""Actual account identity/decision service: key rotation, switches, reboot and I/O faults."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as d:
 p=Path(d)
 def put(name,value):
  f=p/name;f.parent.mkdir(parents=True,exist_ok=True);f.write_text(value)
 put('freertos/FreeRTOS.h','''#pragma once
#define portMUX_TYPE int
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)0)
#define portEXIT_CRITICAL(x) ((void)0)
#define pdMS_TO_TICKS(x) (x)
''')
 put('freertos/task.h','#pragma once\ninline void vTaskDelay(unsigned){}\ninline unsigned ticks=0;inline unsigned xTaskGetTickCount(){return ticks;}\n')
 put('services/video_upload_state.h','''#pragma once
#include "core/secrets.h"
namespace services {namespace video_upload {bool binding(const core::secrets::BackendConfig&,char (&)[65]);}}
''')
 put('core/upload_receipt.h','''#pragma once
#include <cstring>
namespace core {namespace uploads {inline bool validReceiptId(const char*s){return s&&strlen(s)==36;}}}
''')
 put('hal/hal_sd.h','''#pragma once
#include <cstddef>
#include <cstdint>
namespace hal {namespace sd {
 bool exists(const char*);bool ensureDir(const char*);size_t readFile(const char*,char*,size_t);
 bool writeFile(const char*,const uint8_t*,size_t);bool replaceFile(const char*,const char*);
}}
''')
 put('test.cpp',r'''
#include <map>
#include <vector>
#include <string>
#include <cstring>
#include <cassert>
#include <cstdio>
#include <algorithm>
#include "services/video_upload_accounts.h"
#include "core/store.h"
std::map<std::string,std::vector<uint8_t>> files;
std::vector<uint8_t> nvs;
bool failWrite=false,failReadback=false,failRename=false,failNvs=false;
core::secrets::BackendRequest config;
namespace core {namespace secrets {BackendRequest backendRequest(){return config;}BackendConfig backendConfig(){return config.backend;}} namespace store {
 bool putBlob(const char*,const char*,const void* p,size_t n){if(failNvs)return false;auto*b=static_cast<const uint8_t*>(p);nvs.assign(b,b+n);return true;}
 bool getBlob(const char*,const char*,void* p,size_t n){if(failReadback||nvs.size()!=n)return false;memcpy(p,nvs.data(),n);return true;}
}}
namespace hal {namespace sd {
 bool exists(const char*p){return files.count(p);}bool ensureDir(const char*){return true;}
 size_t readFile(const char*p,char*out,size_t n){if(failReadback||!files.count(p))return 0;auto&v=files[p];size_t k=std::min(n,v.size());memcpy(out,v.data(),k);return k;}
 bool writeFile(const char*p,const uint8_t* data,size_t n){if(failWrite)return false;files[p]={data,data+n};return true;}
 bool replaceFile(const char*a,const char*b){if(failRename||!files.count(a))return false;files[b]=files[a];files.erase(a);return true;}
}}
namespace services {namespace video_upload {
 // Collision-free identities for this controlled fixture, including origin.
 bool binding(const core::secrets::BackendConfig& b,char (&out)[65]){
  if(!b.url[0]||!b.apiKey[0])return false;
  unsigned v=0;for(const char*p=b.url;*p;++p)v=v*31+*p;for(const char*p=b.apiKey;*p;++p)v=v*31+*p;
  for(int i=0;i<8;++i)snprintf(out+8*i,9,"%08x",v);return true;
 }
}}
// Include the actual owner once; same-TU reboot clears only its RAM, preserving
// simulated NVS/SD. Production code, not a copied policy implementation.
#include "SOURCE"
using namespace services::video_upload_accounts;
const char* A="aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
const char* B="bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
void credentials(const char* key,const char* url="https://api.fixture.invalid"){
 strcpy(config.backend.url,url);strcpy(config.backend.apiKey,key);strcpy(config.token,"token");++config.revision;
}
void reboot(){using namespace services::video_upload_accounts;loaded=false;state=State{};published=Published{};}
int main(){
 credentials("a1");auto initial=config;char a1[65];services::video_upload::binding(config.backend,a1);
 assert(access(config,a1)==Access::Unavailable&&!review().pending);
 assert(observe(config,A,"A")&&access(config,a1)==Access::SameAccount);
 assert(!observe(config,"not-an-id","bad"));
 credentials("a2");assert(access(config,a1)==Access::Unavailable);
 assert(!observe(initial,A,"stale"));assert(observe(config,A,"A")&&access(config,a1)==Access::SameAccount);
 // Logout clears credentials and immediately hides prompts/access, but does
 // not discard the verified owner mapping or silently choose Send.
 credentials("");assert(access(config,a1)==Access::Unavailable&&!review().pending);
 credentials("a-after-logout");assert(observe(config,A,"A")&&access(config,a1)==Access::SameAccount);
 credentials("b1");assert(observe(config,B,"B")&&access(config,a1)==Access::Review);
 assert(requestReview(config)==Access::Review);auto prompt=review();assert(prompt.pending&&!strcmp(prompt.account,"B"));
 failNvs=true;assert(!decide(prompt,true)&&review().pending);failNvs=false;
 assert(decide(prompt,false)&&!review().pending&&access(config,a1)==Access::Keep);
 assert(requestReview(config)==Access::Keep&&!review().pending);
 reboot();assert(observe(config,B,"B")&&access(config,a1)==Access::Keep&&!review().pending);
 credentials("");assert(!review().pending&&access(config,a1)==Access::Unavailable);
 credentials("b2");assert(observe(config,B,"B")&&access(config,a1)==Access::Keep);
 credentials("a3");assert(observe(config,A,"A")&&access(config,a1)==Access::SameAccount);
 credentials("b3");assert(observe(config,B,"B")&&requestReview(config)==Access::Review);
 auto next=review();assert(next.epoch!=prompt.epoch&&!decide(prompt,true));assert(decide(next,true));
 assert(access(config,a1)==Access::Send);reboot();assert(observe(config,B,"B")&&access(config,a1)==Access::Send);
 // A stale UI decision cannot authorize another account, even before profile returns.
 credentials("a4");assert(!decide(next,true)&&!review().pending);assert(observe(config,A,"A"));
 // Same UUID on a different backend is a different owner.
 credentials("a5","https://other.fixture.invalid");assert(observe(config,A,"A")&&access(config,a1)==Access::Review);
 char legacy[65];memset(legacy,'e',64);legacy[64]=0;assert(access(config,legacy)==Access::UnknownAccount);
 assert(rememberVerifiedLegacy(config,legacy)&&access(config,legacy)==Access::SameAccount);
 // Failure to persist a new identity never authorizes it or republishes old UI.
 credentials("a6");failWrite=true;assert(!observe(config,A,"A")&&access(config,a1)==Access::Unavailable);failWrite=false;
 failRename=true;assert(!observe(config,A,"A"));failRename=false;
 assert(observe(config,A,"A"));
 credentials("b4");assert(observe(config,B,"B"));assert(requestReview(config)==Access::Review);
 auto uncertain=review();failReadback=true;assert(!decide(uncertain,true));failReadback=false;
 // A complete but unacknowledged durable choice is recovered after reboot.
 reboot();assert(observe(config,B,"B")&&access(config,a1)==Access::Send&&!review().pending);
 // Corrupt saved decision fails closed, and must ask again.
 nvs[0]^=1;reboot();assert(observe(config,B,"B")&&requestReview(config)==Access::Review);
 // Identity gate for uploads/discovery: unknown until /api/profile is observed for
 // this credential, or its key -> account record is on SD (survives reboot).
 credentials("k1");assert(!identityKnown());ticks+=1000;assert(!identityKnown());
 assert(observe(config,A,"A")&&identityKnown());
 reboot();credentials("k1");assert(identityKnown());          // from the SD record, no profile yet
 credentials("k2");assert(!identityKnown());                    // never verified: wait for profile
 credentials("");assert(!identityKnown());                      // signed out
 credentials("k1");failReadback=true;assert(!identityKnown());  // unreadable record: unknown, not "another account"
 failReadback=false;ticks+=1000;assert(!identityKnown());       // cached for 5 s while unknown
 ticks+=5000;assert(identityKnown());                           // then re-read
 puts("PASS account service: stable identity, origin scope, one-time send/keep, stale responses, reboot, legacy proof and persistence faults");
 // Phone hello identity: key hash always, owner only once verified for these credentials.
 {char key[65],owner[65],expect[65];
  credentials("");phoneIdentity(key,owner);assert(!key[0]&&!owner[0]);
  credentials("c1");phoneIdentity(key,owner);services::video_upload::binding(config.backend,expect);
  assert(!strcmp(key,expect)&&!owner[0]);
  assert(observe(config,A,"A"));phoneIdentity(key,owner);assert(!strcmp(key,expect)&&strlen(owner)==64);
  char ownerA[65];strcpy(ownerA,owner);
  credentials("c2");phoneIdentity(key,owner);assert(key[0]&&strcmp(key,expect)&&!owner[0]);
  assert(observe(config,A,"A"));phoneIdentity(key,owner);assert(!strcmp(owner,ownerA));
  credentials("c3");assert(observe(config,B,"B"));phoneIdentity(key,owner);assert(owner[0]&&strcmp(owner,ownerA));}
 puts("PASS account service: stable identity, origin scope, one-time send/keep, stale responses, reboot, legacy proof, persistence faults, identity gate and phone hello identity");
}
'''.replace('SOURCE',str(ROOT/'src/services/video_upload_accounts.cpp')))
 subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(p),'-I'+str(ROOT/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
