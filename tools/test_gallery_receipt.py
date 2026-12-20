"""Receipts (owner + sent + declined + holds), one small file per piece of media:
capture, claim, delivery, decline, account switches, key rotation, the 64-account
ceiling, torn writes, read errors that never look like "no owner", and the move of
receipts older firmware kept in /kami/outbox.log (at most 256) or /upload_queue."""
from receipt_card_fixture import FAKE_CARD, HAL_SD_H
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
        'hal/hal_sd.h': HAL_SD_H,
        'main.cpp': r'''
#include "services/gallery_receipt.h"
#include "services/outbox.h"
#include "services/video_upload_state.h"
#include "services/video_upload_accounts.h"
''' + FAKE_CARD + r'''
#include "services/receipt_store.h"
using namespace services::gallery_receipt;
namespace store=services::receipt_store;
std::map<std::string,std::string> mapping;   // key tag -> verified owner tag on this backend
std::string keyTag,idTag;bool linked=true;    // the current account
uint32_t length=123,stamp=456;

// Tags are 64 lowercase hex; each test letter names one distinct account tag.
std::string tag(char c){const char* names="cCaAKonxkb";const char* hex="1c2a345678";const char* p=strchr(names,c);assert(p);return std::string(64,hex[p-names]);}
void as(char key,char id){keyTag=tag(key);idTag=id?tag(id):"";linked=true;}
std::string firmware="v0.1.240";bool clockSet=true;
namespace core { namespace time { bool isSynced(){return clockSet;} } namespace device { const char* firmwareVersion(){return firmware.c_str();} } }
namespace core { namespace secrets { BackendConfig backendConfig(){return {};} } }
namespace services {
namespace video_upload { bool binding(const core::secrets::BackendConfig&,char (&out)[65]){if(!linked)return false;strcpy(out,keyTag.c_str());return true;} }
namespace video_upload_accounts {
bool currentOwner(char (&out)[65]){if(!linked||idTag.empty())return false;strcpy(out,idTag.c_str());return true;}
bool ownerOfBinding(const char* b,char (&out)[65]){auto it=mapping.find(b);if(it==mapping.end())return false;strcpy(out,it->second.c_str());return true;}
LegacyChoice choice=LegacyChoice::Undecided;LegacyChoice legacyChoice(){return choice;}
} }
namespace hal { namespace sd {
bool fileInfo(const char*,size_t& size,uint32_t& m){if(!sdMounted)return false;size=length;m=stamp;return true;}
} }


void reboot(){
  store::resetForTest();
  services::outbox::resetForTest();
  assert(services::outbox::init());
}
void wipe(){files.clear();folders={"/upload_queue","/upload_queue/accounts"};reboot();}
std::string fileOf(const char* media){char path[160];assert(store::pathForTest(media,path,sizeof(path)));return path;}
store::Record record(const char* media){store::Record r;assert(store::load(media,r)==store::Read::Ok);return r;}
uint32_t clockMs=0;
void moveAll(){for(int i=0;i<4000&&!store::moveFinished();++i)moveOlderReceipts(clockMs);}

const char* P="/photos/IMG_123.jpg";
const char* R="/upload_queue/p-IMG_123.jpg.receipt";

int main(){
  services::outbox::setIoBackendForTest(&kIo);
  wipe();

  // Signed out: nothing to decide; capture still records "no owner".
  linked=false;
  assert(classify(P,true)==Ownership::Unavailable&&!claim(P)&&!decline(P)&&!remember(P,length,stamp));
  assert(recordOwnerAtCapture(P));
  assert(files.at(fileOf(P))=="v2\nowner -\nend\n");

  // First account to look claims unowned media; then it is Mine, then SentHere.
  as('c','C');assert(classify(P,true)==Ownership::Unowned);
  assert(claim(P)&&classify(P,true)==Ownership::Mine);
  assert(remember(P,length,stamp)&&classify(P,true)==Ownership::SentHere&&confirmed(P));
  assert(remember(P,length,stamp));  // dedupe: no duplicate sent entry
  {
    const auto rd=record(P);
    assert(rd.sentCount==1u);
  }
  ++stamp;assert(classify(P,true)==Ownership::Mine);  // edited original: not sent
  assert(remember(P,length,stamp)&&confirmed(P));
  {
    const auto rd=record(P);
    assert(rd.sentCount==1u);
  }
  // Survives reboot cleanly
  reboot();
  assert(classify(P,true)==Ownership::SentHere&&confirmed(P));

  // Capture never overwrites an existing receipt.
  assert(recordOwnerAtCapture(P)&&classify(P,false)==Ownership::SentHere);

  // Another account: Cole's photo is Foreign to Alex until Alex decides.
  as('a','A');assert(classify(P,true)==Ownership::Foreign&&!confirmed(P));
  assert(decline(P)&&classify(P,true)==Ownership::Declined&&decline(P));
  {
    const auto rd=record(P);
    assert(rd.declinedCount==1u);
  }
  as('c','C');assert(classify(P,true)==Ownership::SentHere);  // Cole unaffected by Alex's "No"
  as('a','A');assert(claim(P)&&classify(P,true)==Ownership::Mine);
  {
    const auto rd=record(P);
    assert(rd.declinedCount==0u);
  }
  assert(remember(P,length,stamp)&&classify(P,true)==Ownership::SentHere);
  {
    const auto rd=record(P);
    assert(rd.sentCount==2u);
  }
  as('c','C');assert(classify(P,true)==Ownership::SentHere);  // both deliveries kept
  // Stable ID: Cole rotates his key (c -> K); the owner tag is unchanged.
  as('K','C');assert(classify(P,true)==Ownership::SentHere);

  // Legacy v1 receipt migrated cleanly on boot into /kami/outbox.log and legacy file removed!
  wipe();files[R]="v1 "+tag('c')+" 123 457\n";
  reboot();
  as('c',0);assert(classify(P,false)==Ownership::SentHere);
  as('c','C');assert(classify(P,true)==Ownership::SentHere);
  {
    const auto rd=record(P);
    assert(rd.owner==tag('C'));
  }

  // Key rotated before upgrade: verified mapping old-key -> owner keeps it sent.
  wipe();files[R]="v1 "+tag('o')+" 123 457\n";mapping[tag('o')]=tag('C');
  reboot();
  as('n','C');assert(classify(P,true)==Ownership::SentHere);
  {
    const auto rd=record(P);
    assert(rd.owner==tag('C'));
  }
  // Without a mapping it is another account's v1 file: Foreign and left untouched.
  wipe();files[R]="v1 "+tag('x')+" 123 457\n";
  reboot();
  assert(classify(P,true)==Ownership::Foreign);

  // Signed in again, profile not re-checked yet: verified key mapping stands in.
  wipe();files[R]="v2\nowner "+tag('C')+"\nsent "+tag('C')+" 123 457\n";mapping[tag('n')]=tag('C');
  reboot();
  as('n',0);assert(classify(P,true)==Ownership::SentHere);
  wipe();
  assert(claim(P));
  {
    const auto rd=record(P);
    assert(rd.owner==tag('C'));
  }

  // No verified identity at all: another tag cannot be judged -> Unavailable, never Foreign.
  mapping.clear();wipe();files[R]="v2\nowner "+tag('C')+"\n";reboot();
  assert(classify(P,true)==Ownership::Unavailable);
  wipe();files[R]="v1 "+tag('x')+" 123 457\n";reboot();
  assert(classify(P,true)==Ownership::Unavailable);
  // While this key's own lines and unowned media are still decided.
  wipe();files[R]="v2\nowner "+tag('n')+"\n";reboot();assert(classify(P,true)==Ownership::Mine);
  wipe();files[R]="v2\nowner -\n";reboot();assert(classify(P,true)==Ownership::Unowned);
  wipe();files[R]="v2\nowner "+tag('C')+"\ndeclined "+tag('n')+"\n";reboot();assert(classify(P,true)==Ownership::Declined);
  as('n','C');

  // Legacy .tmp surviving power cut is imported on boot migration.
  wipe();files[std::string(R)+".tmp"]="v2\nowner "+tag('C')+"\n";reboot();
  assert(classify(P,false)==Ownership::Mine);

  // Write failures report false and leave previous receipt intact!
  wipe();
  assert(claim(P));
  failWrite=true;assert(!remember(P,length,stamp));failWrite=false;
  assert(classify(P,false)==Ownership::Mine);
  failWrite=true;assert(!decline(P));failWrite=false;
  assert(classify(P,false)==Ownership::Mine);

  // Ceiling: 70 distinct accounts deliver; keeps the newest 64 sent entries.
  mapping.clear();wipe();
  for(int i=0;i<70;++i){
    char b[65];snprintf(b,sizeof(b),"%064x",i+1);keyTag=b;idTag="";linked=true;
    assert(remember(P,length,stamp));
  }
  {
    const auto rd=record(P);
    assert(rd.sentCount==64u&&confirmed(P));
  }
  {char first[65];snprintf(first,sizeof(first),"%064x",1);keyTag=first;assert(classify(P,false)!=Ownership::SentHere);}

  // Recordings are tracked; unsupported paths are unavailable.
  as('c','C');assert(recordOwnerAtCapture("/recordings/REC_00001.wav"));
  assert(classify("/recordings/REC_00001.wav",true)==Ownership::Mine);
  assert(classify("/upload_queue/x.jpg",true)==Ownership::Unavailable&&!claim("/notes/a.txt"));

  // Legacy request migration (Send/Keep/Undecided).
  using services::video_upload_accounts::LegacyChoice;auto& choice=services::video_upload_accounts::choice;
  const char* V="/videos/V.avi";
  mapping.clear();wipe();as('a','A');
  assert(adoptLegacyRequest(V,tag('a').c_str())==Ownership::Mine);
  wipe();assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Foreign);
  mapping[tag('c')]=tag('C');wipe();assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Foreign);
  choice=LegacyChoice::Keep;wipe();assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Declined&&classify(V,false)==Ownership::Declined);
  choice=LegacyChoice::Send;wipe();assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Mine);
  choice=LegacyChoice::Undecided;wipe();assert(claim(V));assert(adoptLegacyRequest(V,tag('c').c_str())==Ownership::Mine);
  wipe();assert(adoptLegacyRequest(V,"not-a-tag")==Ownership::Unowned);

  // Storage unavailable / unreadable fails closed — never claims or overwrites Cole's photo!
  mapping.clear();wipe();
  as('c','C');assert(remember(P,length,stamp));
  as('a','A');
  sdMounted=false;
  assert(classify(P,true)==Ownership::Unavailable);
  assert(!claimUnowned(P)&&!claim(P)&&!decline(P)&&!remember(P,length,stamp)&&!recordOwnerAtCapture(P));
  sdMounted=true;
  assert(classify(P,true)==Ownership::Foreign);
  assert(!claimUnowned(P));

  // Unowned media claimed atomically.
  wipe();
  linked=false;assert(recordOwnerAtCapture(P));
  as('a','A');assert(claimUnowned(P)&&classify(P,false)==Ownership::Mine);
  linked=false;wipe();assert(!claimUnowned(P));as('a','A');

  // Review/hold suppression .
  wipe();as('k',0);
  assert(!suppressed(P)&&suppress(P)&&suppressed(P));
  // Hold survives account switch & reboot!
  as('b',0);assert(suppressed(P));linked=false;assert(suppressed(P));
  reboot();assert(suppressed(P));as('k',0);
  ++stamp;assert(!suppressed(P));--stamp;assert(suppressed(P));
  assert(clearSuppression(P)&&!suppressed(P));
  failWrite=true;assert(!holdForReview(P));failWrite=false;
  assert(holdForReview(P)&&suppressed(P));as('b',0);assert(suppressed(P));
  // Owner-at-capture after holdForReview preserves review hold AND sets owner!
  as('k',0);assert(recordOwnerAtCapture(P)&&suppressed(P)&&classify(P,false)==Ownership::Mine);
  assert(clearSuppression(P)&&!suppressed(P));

  // ---- Files -------------------------------------------------------------
  // Same media in any letter case is one receipt file; names pick a fixed folder.
  as('c','C');wipe();assert(claim(P));
  assert(fileOf(P).substr(0,15)=="/kami/receipts/"&&fileOf(P).substr(17)=="/p-IMG_123.jpg.receipt");
  assert(fileOf("/photos/img_123.jpg").substr(0,18)==fileOf(P).substr(0,18));
  // Fixed for good: cards in use depend on it.
  assert(fileOf("/photos/IMG_00001.jpg")=="/kami/receipts/21/p-IMG_00001.jpg.receipt");

  // Power cut at every card change while replacing a receipt: the old or the new
  // contents survive, never "no owner".
  for(int cut=0;cut<4;++cut){
    wipe();as('c','C');assert(remember(P,length,stamp));
    as('a','A');writesUntilPowerCut=cut;const bool saved=decline(P);writesUntilPowerCut=-1;reboot();
    as('c','C');assert(classify(P,false)==Ownership::SentHere);
    as('a','A');const auto after=classify(P,false);
    assert(after==Ownership::Declined||(!saved&&after==Ownership::Foreign));
    assert(decline(P)&&classify(P,false)==Ownership::Declined);  // and it can be saved again
  }
  // First receipt ever torn while being written: still "no receipt", not half of one.
  wipe();as('c','C');folders.insert("/kami/receipts");folders.insert(parent(fileOf(P)));
  writesUntilPowerCut=0;assert(!remember(P,length,stamp));writesUntilPowerCut=-1;reboot();
  assert(files.count(fileOf(P)+".tmp")&&classify(P,false)==Ownership::Unowned);

  // A card error, and a receipt whose text is cut off, are never "no owner".
  wipe();as('c','C');assert(remember(P,length,stamp));as('a','A');
  unreadable=".receipt";
  assert(classify(P,true)==Ownership::Unavailable&&!claimUnowned(P)&&!claim(P)&&!remember(P,length,stamp));
  unreadable="";assert(classify(P,true)==Ownership::Foreign);
  files[fileOf(P)]="v2\nowner "+tag('C').substr(0,20);
  assert(classify(P,true)==Ownership::Unavailable&&!claimUnowned(P)&&!recordOwnerAtCapture(P));
  assert(claim(P)&&classify(P,true)==Ownership::Mine);  // the user asked to send it

  // Deleting media removes every copy of its receipt; another receipt stays.
  wipe();as('c','C');assert(remember(P,length,stamp)&&claim("/photos/OTHER.jpg"));
  files[R]="v1 "+tag('c')+" 1 2\n";assert(forget(P)&&!files.count(R)&&!files.count(fileOf(P)));
  assert(classify(P,false)==Ownership::Unowned&&classify("/photos/OTHER.jpg",false)==Ownership::Mine);
  assert(forget(P)&&forget("/notes/a.txt"));

  // Failure line: stored, listed by a marker, and not disturbed by other updates.
  {
    auto r=record("/photos/OTHER.jpg");
    r.failure.reason=store::Reason::Rejected;strcpy(r.failure.account,tag('C').c_str());
    r.failure.bytes=7;r.failure.modified=8;r.failure.retries=1;r.failure.at=1765000000;
    strcpy(r.failure.firmware,"v0.1.240");strcpy(r.failure.message,"HTTP 400: bad\tname");
    assert(store::store("/photos/OTHER.jpg",r)&&files.count("/kami/receipts/failed/p-OTHER.jpg"));
    assert(suppress("/photos/OTHER.jpg")&&clearSuppression("/photos/OTHER.jpg"));reboot();
    const auto f=record("/photos/OTHER.jpg").failure;
    assert(f.reason==store::Reason::Rejected&&f.account==tag('C')&&f.bytes==7&&f.modified==8&&f.retries==1&&
           f.at==1765000000&&!strcmp(f.firmware,"v0.1.240")&&!strcmp(f.message,"HTTP 400: bad name"));
    char media[96];assert(store::mediaPathFromMarker("p-OTHER.jpg",media,sizeof(media))&&!strcmp(media,"/photos/OTHER.jpg"));
    assert(!store::mediaPathFromMarker("x-OTHER.jpg",media,sizeof(media))&&!store::mediaPathFromMarker("p-",media,sizeof(media)));
    assert(forget("/photos/OTHER.jpg")&&!files.count("/kami/receipts/failed/p-OTHER.jpg"));
  }

  // Failed uploads: the reason belongs to this exact file and this account.
  {
    wipe();as('c','C');assert(claim(P)&&!inspect(P,false).failed);
    assert(recordFailure(P,false,"HTTP 400: refused"));
    auto s=inspect(P,false);
    assert(s.failed&&s.owner==Ownership::Mine&&!s.suppressed&&s.failure.reason==store::Reason::Rejected&&s.failure.retries==0);
    assert(s.failure.bytes==length&&s.failure.modified==stamp&&s.failure.at&&s.failure.firmware==firmware);
    // A timed retry is counted, and failing again keeps that count.
    firmware="v0.1.241";assert(recordRetry(P,s.failure,true)&&inspect(P,false).failure.retries==1);
    assert(recordFailure(P,false,"HTTP 400: refused")&&inspect(P,false).failure.retries==1);
    assert(recordRetry(P,inspect(P,false).failure,false)&&inspect(P,false).failure.retries==1);
    reboot();assert(inspect(P,false).failed);
    as('a','A');assert(!inspect(P,false).failed);as('c','C');       // another account: not its failure
    ++stamp;assert(!inspect(P,false).failed);                         // edited file: a new one
    assert(recordFailure(P,true,"HTTP 413")&&inspect(P,false).failure.reason==store::Reason::TooLarge&&inspect(P,false).failure.retries==0);
    // Delivery, a manual send and an explicit clear each end it. The first two leave
    // the marker for the failed list's next pass, so they cost no extra card write.
    const std::string marker="/kami/receipts/failed/p-IMG_123.jpg";
    assert(files.count(marker)&&remember(P,length,stamp)&&!inspect(P,false).failed&&dropStaleMarker(P)&&!files.count(marker));
    assert(recordFailure(P,false,"x")&&claim(P)&&!inspect(P,false).failed&&dropStaleMarker(P)&&!files.count(marker));
    assert(recordFailure(P,false,"x")&&clearFailure(P)&&!files.count(marker)&&!inspect(P,false).failed);
    length=0;assert(recordFailure(P,false,"File is empty")&&record(P).failure.reason==store::Reason::Empty);length=123;
    // Nothing is claimed as saved when the card refuses, and signed out records nothing.
    wipe();failWrite=true;assert(!recordFailure(P,false,"x"));failWrite=false;
    linked=false;assert(!recordFailure(P,false,"x"));linked=true;
    // A marker whose receipt holds no failure is stale; a real one is kept.
    assert(claim(P));put(marker,"");assert(dropStaleMarker(P)&&!files.count(marker));
    assert(recordFailure(P,false,"x")&&!dropStaleMarker(P)&&files.count(marker));
    clockSet=false;assert(recordFailure(P,false,"x")&&inspect(P,false).failure.at==0);clockSet=true;
    firmware="v0.1.240";stamp=456;
  }

  // ---- Moving receipts stored by older firmware ---------------------------
  // The real fault: 256 receipts in the log and more media than that.
  auto name=[](int i){char n[64];snprintf(n,sizeof(n),"/photos/IMG_%05d.jpg",i);return std::string(n);};
  auto fullLog=[&]{std::string log=logStart();for(int i=0;i<256;++i)log+=logReceipt(name(i),tag('C'),tag('C'),length,stamp);return log;};
  mapping.clear();as('c','C');wipe();put("/kami/outbox.log",fullLog());
  files["/upload_queue/p-IMG_00300.jpg.receipt"]="v1 "+tag('c')+" 123 "+std::to_string(stamp)+"\n";
  files["/upload_queue/p-IMG_00301.jpg.receipt.hold"]="v1 "+tag('c')+" 123 "+std::to_string(stamp)+"\n";
  files["/upload_queue/p-IMG_00302.jpg.review"]="1";
  files["/upload_queue/r-REC_1.wav.receipt"]="v2\nowner "+tag('C')+"\n";
  files["/upload_queue/p-BROKEN.jpg.receipt"]="";
  files["/upload_queue/manifest.json"]="{}";
  reboot();assert(services::outbox::status().receiptCount==256u);
  // Before anything moved: read from the old places, and new receipts can be saved.
  assert(classify(name(3).c_str(),false)==Ownership::SentHere&&classify(name(300).c_str(),false)==Ownership::SentHere);
  assert(classify(name(400).c_str(),true)==Ownership::Unowned&&claimUnowned(name(400).c_str())&&remember(name(400).c_str(),length,stamp));
  // Decisions made on an unmoved receipt win over the old copy.
  as('a','A');assert(decline(name(5).c_str()));as('c','C');
  moveAll();assert(store::moveFinished());
  assert(services::outbox::status().receiptCount==0u);
  assert(files["/kami/outbox.log"].find("RC\t")==std::string::npos);
  for(int i=0;i<256;++i)assert(files.count(fileOf(name(i).c_str()))&&classify(name(i).c_str(),false)==Ownership::SentHere);
  as('a','A');assert(classify(name(5).c_str(),false)==Ownership::Declined);as('c','C');
  assert(classify(name(300).c_str(),false)==Ownership::SentHere&&classify(name(400).c_str(),false)==Ownership::SentHere);
  assert(suppressed(name(301).c_str())&&suppressed(name(302).c_str())&&classify("/recordings/REC_1.wav",false)==Ownership::Mine);
  for(const auto& f:files)if(!f.first.compare(0,14,"/upload_queue/"))
    assert(f.first=="/upload_queue/manifest.json"||f.first=="/upload_queue/p-BROKEN.jpg.receipt");
  for(int i=500;i<2500;++i)assert(claimUnowned(name(i).c_str()));  // no limit any more
  reboot();assert(classify(name(2499).c_str(),false)==Ownership::Mine);

  // Power cut after every possible card change during a move: nothing is lost, and
  // the move still finishes afterwards.
  for(int cut=0;cut<60;++cut){
    wipe();std::string log=logStart();
    for(int i=0;i<4;++i)log+=logReceipt(name(i),tag('C'),tag('C'),length,stamp);
    put("/kami/outbox.log",log);
    for(int i=4;i<8;++i)files["/upload_queue/p-"+name(i).substr(8)+".receipt"]="v1 "+tag('c')+" 123 "+std::to_string(stamp)+"\n";
    reboot();writesUntilPowerCut=cut;
    for(int i=0;i<20;++i)moveOlderReceipts(0);
    writesUntilPowerCut=-1;reboot();
    for(int i=0;i<8;++i)assert(classify(name(i).c_str(),false)==Ownership::SentHere);
    moveAll();assert(store::moveFinished());
    for(int i=0;i<8;++i)assert(classify(name(i).c_str(),false)==Ownership::SentHere&&files.count(fileOf(name(i).c_str())));
  }

  // An old receipt the card cannot read is kept, does not stop the others, and is
  // tried again a minute later. Meanwhile scans for unsent media may run.
  wipe();files["/upload_queue/p-A.jpg.receipt"]="v1 "+tag('c')+" 123 "+std::to_string(stamp)+"\n";
  files["/upload_queue/p-B.jpg.receipt"]="v1 "+tag('c')+" 123 "+std::to_string(stamp)+"\n";
  unreadable="p-A.jpg";clockMs=1000;
  for(int i=0;i<20;++i)moveOlderReceipts(clockMs);
  assert(!store::moveFinished()&&files.count("/upload_queue/p-A.jpg.receipt")&&!files.count("/upload_queue/p-B.jpg.receipt"));
  assert(!moveOlderReceipts(clockMs)&&classify("/photos/A.jpg",true)==Ownership::Unavailable&&!claimUnowned("/photos/A.jpg"));
  unreadable="";clockMs+=59000;assert(!moveOlderReceipts(clockMs)&&!store::moveFinished());
  clockMs+=1000;moveAll();assert(store::moveFinished()&&classify("/photos/A.jpg",false)==Ownership::SentHere);

  wipe();services::outbox::resetForTest();
  services::outbox::setIoBackendForTest(nullptr);
}
''',
    }.items():
        file = path / name
        file.parent.mkdir(exist_ok=True, parents=True)
        file.write_text(body)
    exe = path / 'check'
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', '-DORIGAMI_RECEIPT_STORE_TEST', '-I' + tmp, '-I' + str(root / 'include'),
                    str(root / 'src/services/outbox.cpp'),
                    str(root / 'src/services/receipt_store.cpp'),
                    str(root / 'src/services/gallery_receipt.cpp'),
                    str(path / 'main.cpp'),
                    '-o', str(exe)], check=True)
    subprocess.run([exe], check=True)
print('PASS receipts: one file each, no count limit, account rules, 64-account ceiling, power cuts, card errors, '
      'deletion, failure line, and the move from a full log and from /upload_queue')
