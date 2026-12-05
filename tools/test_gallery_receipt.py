"""Receipt v2 (owner + sent + declined) against the spec in
docs/architecture/media-sync-ownership.md: capture, claim, delivery, decline,
account switches, v1 compatibility and upgrade, key rotation via the verified
owner mapping, dedupe, ceiling, torn lines, .tmp recovery and write failures."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    for name, body in {
        'core/secrets.h': '''
#pragma once
namespace core { namespace secrets { struct BackendConfig { char url[32]; char apiKey[32]; }; BackendConfig backendConfig(); } }
''',
        'services/video_upload_state.h': '''
#pragma once
#include "core/secrets.h"
namespace services { namespace video_upload { bool binding(const core::secrets::BackendConfig&,char (&)[65]); } }
''',
        'services/video_upload_accounts.h': '''
#pragma once
namespace services { namespace video_upload_accounts {
bool currentOwner(char (&)[65]); bool ownerOfBinding(const char*,char (&)[65]);
enum class LegacyChoice : unsigned char { Undecided, Send, Keep }; LegacyChoice legacyChoice(); } }
''',
        'freertos/FreeRTOS.h': '#pragma once\n',
        'freertos/task.h': '#pragma once\ninline void vTaskDelay(int){}\n',
        'hal/hal_sd.h': '''
#pragma once
#include <cstddef>
#include <cstdint>
namespace hal { namespace sd {
bool fileInfo(const char*,size_t&,uint32_t&); size_t readFile(const char*,char*,size_t);
bool writeFile(const char*,const uint8_t*,size_t); bool replaceFile(const char*,const char*);
bool exists(const char*); bool removeFile(const char*); bool ensureDir(const char*);
enum class PathState : uint8_t { Present, Absent, Error }; PathState pathState(const char*,size_t* =nullptr);
} }
''',
        'main.cpp': r'''
#include "services/gallery_receipt.h"
#include "services/video_upload_state.h"
#include "services/video_upload_accounts.h"
#include "hal/hal_sd.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
using namespace services::gallery_receipt;
std::map<std::string,std::string> files;
std::map<std::string,std::string> mapping;   // key tag -> verified owner tag on this backend
std::string keyTag,idTag;bool linked=true;    // the current account
uint32_t length=123,stamp=456;bool failWrite=false,failReplace=false,failRead=false;
std::set<std::string> ioError;  // paths whose lookup fails (card/bus error), not "absent"
// Tags are 64 lowercase hex; each test letter names one distinct account tag.
std::string tag(char c){const char* names="cCaAKonxkb";const char* hex="1c2a345678";const char* p=strchr(names,c);assert(p);return std::string(64,hex[p-names]);}
void as(char key,char id){keyTag=tag(key);idTag=id?tag(id):"";linked=true;}
namespace core { namespace secrets { BackendConfig backendConfig(){return {};} } }
namespace services {
namespace video_upload { bool binding(const core::secrets::BackendConfig&,char (&out)[65]){if(!linked)return false;strcpy(out,keyTag.c_str());return true;} }
namespace video_upload_accounts {
bool currentOwner(char (&out)[65]){if(!linked||idTag.empty())return false;strcpy(out,idTag.c_str());return true;}
bool ownerOfBinding(const char* b,char (&out)[65]){auto it=mapping.find(b);if(it==mapping.end())return false;strcpy(out,it->second.c_str());return true;}
LegacyChoice choice=LegacyChoice::Undecided;LegacyChoice legacyChoice(){return choice;}
} }
namespace hal { namespace sd {
bool exists(const char* p){return !ioError.count(p)&&files.count(p);}
PathState pathState(const char* p,size_t* n){if(ioError.count(p))return PathState::Error;auto it=files.find(p);if(it==files.end())return PathState::Absent;if(n)*n=it->second.size();return PathState::Present;}
bool removeFile(const char* p){files.erase(p);return true;}
bool ensureDir(const char*){return true;}
bool fileInfo(const char*,size_t& size,uint32_t& m){size=length;m=stamp;return true;}
size_t readFile(const char* p,char* dst,size_t cap){if(failRead||ioError.count(p))return 0;auto it=files.find(p);if(it==files.end())return 0;auto n=it->second.copy(dst,cap-1);dst[n]=0;return n;}
bool writeFile(const char* p,const uint8_t* src,size_t n){if(failWrite)return false;files[p]=std::string((const char*)src,n);return true;}
bool replaceFile(const char* t,const char* d){if(failReplace||!files.count(t))return false;files[d]=files[t];files.erase(t);return true;}
} }
const char* P="/photos/IMG_123.jpg";const char* R="/upload_queue/p-IMG_123.jpg.receipt";
int lines(const std::string& s,const char* prefix){int n=0;size_t at=0;std::string k=std::string("\n")+prefix;while((at=s.find(k,at))!=std::string::npos){++n;++at;}return n;}
int main(){
 // Signed out: nothing to decide; capture still records "no owner".
 linked=false;assert(classify(P,true)==Ownership::Unavailable&&!claim(P)&&!decline(P)&&!remember(P,length,stamp));
 assert(recordOwnerAtCapture(P)&&files[R]=="v2\nowner -\n");
 // First account to look claims unowned media; then it is Mine, then SentHere.
 as('c','C');assert(classify(P,true)==Ownership::Unowned);
 assert(claim(P)&&classify(P,true)==Ownership::Mine&&files[R]=="v2\nowner "+tag('C')+"\n");
 assert(remember(P,length,stamp)&&classify(P,true)==Ownership::SentHere&&confirmed(P));
 assert(files[R]=="v2\nowner "+tag('C')+"\nsent "+tag('C')+" 123 456\n");
 assert(remember(P,length,stamp)&&lines(files[R],"sent ")==1);              // no duplicate line
 ++stamp;assert(classify(P,true)==Ownership::Mine);                          // edited original: not sent
 assert(remember(P,length,stamp)&&lines(files[R],"sent ")==1&&confirmed(P));  // replaced, not appended
 // Capture never overwrites an existing receipt.
 std::string before=files[R];assert(recordOwnerAtCapture(P)&&files[R]==before);
 // Another account: Cole's photo is Foreign to Alex until Alex decides.
 as('a','A');assert(classify(P,true)==Ownership::Foreign&&!confirmed(P));
 assert(decline(P)&&classify(P,true)==Ownership::Declined&&decline(P)&&lines(files[R],"declined ")==1);
 as('c','C');assert(classify(P,true)==Ownership::SentHere);                  // Cole unaffected by Alex's "No"
 as('a','A');assert(claim(P)&&classify(P,true)==Ownership::Mine&&lines(files[R],"declined ")==0);
 assert(remember(P,length,stamp)&&classify(P,true)==Ownership::SentHere&&lines(files[R],"sent ")==2);
 as('c','C');assert(classify(P,true)==Ownership::SentHere);                  // both deliveries kept
 // Stable ID: Cole rotates his key (c -> K); the owner tag is unchanged.
 as('K','C');assert(classify(P,true)==Ownership::SentHere);
 // v1 receipt (key tag only) for the current key: sent, and upgraded only when asked.
 files.clear();files[R]="v1 "+tag('c')+" 123 457\n";
 as('c',0);assert(classify(P,false)==Ownership::SentHere&&files[R][1]=='1');
 assert(classify(P,true)==Ownership::SentHere&&files[R]=="v2\nowner "+tag('c')+"\nsent "+tag('c')+" 123 457\n");
 // Once the owner tag is known, key-tag lines are rewritten to it.
 as('c','C');assert(classify(P,true)==Ownership::SentHere&&files[R]=="v2\nowner "+tag('C')+"\nsent "+tag('C')+" 123 457\n");
 // Key rotated before the upgrade: the verified mapping old-key -> owner keeps it sent.
 files[R]="v1 "+tag('o')+" 123 457\n";mapping[tag('o')]=tag('C');
 as('n','C');assert(classify(P,true)==Ownership::SentHere&&files[R].find(tag('o'))==std::string::npos);
 // ... without a mapping it is another account's v1 file: Foreign and left untouched.
 files[R]="v1 "+tag('x')+" 123 457\n";before=files[R];
 assert(classify(P,true)==Ownership::Foreign&&files[R]==before);
 // Signed in again, profile not re-checked yet (identity not current). A verified
 // mapping for this exact key stands in for it: own owner-tag media stays this
 // account's and new lines use the owner tag. (Device: 32 own files counted foreign.)
 files[R]="v2\nowner "+tag('C')+"\nsent "+tag('C')+" 123 457\n";mapping[tag('n')]=tag('C');
 as('n',0);assert(classify(P,true)==Ownership::SentHere);
 files.erase(R);assert(claim(P)&&files[R]=="v2\nowner "+tag('C')+"\n");
 // No verified identity at all: another tag cannot be judged. Unavailable, never Foreign.
 mapping.clear();files[R]="v2\nowner "+tag('C')+"\n";before=files[R];
 assert(classify(P,true)==Ownership::Unavailable&&files[R]==before);
 files[R]="v1 "+tag('x')+" 123 457\n";assert(classify(P,true)==Ownership::Unavailable);
 // ... while this key's own lines and unowned media are still decided.
 files[R]="v2\nowner "+tag('n')+"\n";assert(classify(P,true)==Ownership::Mine);
 files[R]="v2\nowner -\n";assert(classify(P,true)==Ownership::Unowned);
 files[R]="v2\nowner "+tag('C')+"\ndeclined "+tag('n')+"\n";assert(classify(P,true)==Ownership::Declined);
 as('n','C');
 // Torn last line is ignored; unknown formats read as no receipt.
 files[R]="v2\nowner "+tag('C')+"\nsent "+tag('C')+" 123 4";assert(classify(P,false)==Ownership::Mine);
 files[R]="v1 "+tag('n').substr(0,20);assert(classify(P,false)==Ownership::Unowned);
 files[R]="garbage\n";assert(classify(P,false)==Ownership::Unowned);
 // Power cut inside replace: only the .tmp survives and is used.
 files.clear();files[std::string(R)+".tmp"]="v2\nowner "+tag('C')+"\n";assert(classify(P,false)==Ownership::Mine);
 // Write failures report false and leave the previous receipt.
 files.clear();assert(claim(P));before=files[R];
 failWrite=true;assert(!remember(P,length,stamp)&&files[R]==before);failWrite=false;
 failReplace=true;assert(!decline(P));failReplace=false;assert(classify(P,false)==Ownership::Mine);
 // Ceiling: 70 distinct accounts deliver; the file keeps the newest 64 sent lines.
 files.clear();mapping.clear();
 for(int i=0;i<70;++i){char b[65];snprintf(b,sizeof(b),"%064x",i+1);keyTag=b;idTag="";linked=true;assert(remember(P,length,stamp));}
 assert(lines(files[R],"sent ")==64&&confirmed(P));
 {char first[65];snprintf(first,sizeof(first),"%064x",1);keyTag=first;assert(classify(P,false)!=Ownership::SentHere);}
 // Recordings use the r- receipt; unsupported paths are unavailable.
 as('c','C');assert(recordOwnerAtCapture("/recordings/REC_00001.wav")&&files.count("/upload_queue/r-REC_00001.wav.receipt"));
 assert(classify("/recordings/REC_00001.wav",true)==Ownership::Mine);
 assert(classify("/upload_queue/x.jpg",true)==Ownership::Unavailable&&!claim("/notes/a.txt"));
 // Migration: media queued by older firmware (no owner line) belongs to the account
 // whose key is stored with the request; the old Send/Keep answer is honoured.
 using services::video_upload_accounts::LegacyChoice;auto& choice=services::video_upload_accounts::choice;
 const char* V="/videos/V.avi";const char* VR="/upload_queue/v-V.avi.receipt";
 files.clear();mapping.clear();as('a','A');
 assert(adoptLegacyRequest(V,tag('a').c_str())==Ownership::Mine&&files[VR].find("owner "+tag('A'))!=std::string::npos); // queued by this account
 files.clear();assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Foreign&&files[VR]=="v2\nowner "+tag('c')+"\n");
 files.clear();mapping[tag('c')]=tag('C');assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Foreign&&files[VR]=="v2\nowner "+tag('C')+"\n");
 files.clear();choice=LegacyChoice::Keep;assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Declined&&classify(V,false)==Ownership::Declined);
 files.clear();choice=LegacyChoice::Send;assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Mine);
 choice=LegacyChoice::Undecided;files.clear();assert(claim(V));assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Mine); // owned: unchanged
 files.clear();assert(adoptLegacyRequest(V,"not-a-tag")==Ownership::Unowned&&files.empty());
 // Device 2026-12-02: right after signing in as Alex, one of Cole's delivered photos was
 // claimed by Alex and uploaded. A receipt that could not be read looked like "no
 // receipt" (Unowned), and claim() then overwrote Cole's owner. A read error is not
 // "no owner": nothing is decided and nothing is written over the unread receipt.
 const std::string cole="v2\nowner "+tag('C')+"\nsent "+tag('C')+" 123 456\n";
 const std::string RT=std::string(R)+".tmp";
 files.clear();mapping.clear();as('a','A');
 for(int mode=0;mode<3;++mode){  // lookup error on the receipt, on its .tmp, or a failed read
  files[R]=cole;ioError.clear();failRead=false;
  if(mode==0)ioError.insert(R);
  if(mode==1){files.erase(R);ioError.insert(RT);}  // receipt absent, .tmp unreadable
  if(mode==2)failRead=true;
  const std::string was=files.count(R)?files[R]:"";
  assert(classify(P,true)==Ownership::Unavailable);
  assert(!claimUnowned(P)&&!claim(P)&&!decline(P)&&!remember(P,length,stamp)&&!recordOwnerAtCapture(P));
  assert((files.count(R)?files[R]:"")==was);
 }
 ioError.clear();failRead=false;files[R]=cole;
 assert(classify(P,true)==Ownership::Foreign);                             // readable again: Cole's
 // Automatic claims re-read under the lock and only take media that is still unowned.
 assert(!claimUnowned(P)&&files[R]==cole);
 files[R]="v2\nowner -\n";assert(claimUnowned(P)&&files[R]=="v2\nowner "+tag('A')+"\n");
 files.erase(R);assert(claimUnowned(P)&&files[R]=="v2\nowner "+tag('A')+"\n");
 files[R]="garbage\n";assert(classify(P,false)==Ownership::Unowned&&claimUnowned(P));  // readable, unknown format: as before
 linked=false;files.erase(R);assert(!claimUnowned(P));as('a','A');
 // Legacy review/hold markers keep their behaviour.
 files.clear();as('k',0);
 assert(!suppressed(P)&&suppress(P)&&suppressed(P));
 // A cancelled upload stays cancelled whichever account is signed in (found 2026-12-03:
 // holds written under one key were ignored after an account switch, so the next
 // account claimed and uploaded the cancelled photos). Only a changed file is new.
 as('b',0);assert(suppressed(P));linked=false;assert(suppressed(P));as('k',0);
 ++stamp;assert(!suppressed(P));--stamp;assert(suppressed(P));
 files["/upload_queue/p-IMG_123.jpg.receipt.hold"]="v1 x\n";assert(!suppressed(P));assert(suppress(P)&&suppressed(P));
 assert(clearSuppression(P)&&!suppressed(P));
 failWrite=true;assert(!holdForReview(P));failWrite=false;
 assert(holdForReview(P)&&suppressed(P));as('b',0);assert(suppressed(P));as('k',0);
 assert(clearSuppression(P)&&!suppressed(P));
}
''',
    }.items():
        file = path / name
        file.parent.mkdir(exist_ok=True, parents=True)
        file.write_text(body)
    exe = path / 'check'
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', '-I' + tmp, '-I' + str(root / 'include'),
                    str(root / 'src/services/gallery_receipt.cpp'), str(path / 'main.cpp'),
                    '-o', str(exe)], check=True)
    subprocess.run([exe], check=True)
print('PASS receipt v2: capture, claim, delivery, decline, account switch, v1 read/upgrade, key rotation '
      'via owner mapping, dedupe, 64-account ceiling, torn line, .tmp recovery, write failures, recordings, legacy request migration (Send/Keep), hold/review, '
      'unreadable receipt is never unowned and never overwritten, automatic claim only of unowned media')
