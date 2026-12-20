"""Fault-test actual queue result application and scheduling with deterministic I/O/time.

Compiles production processOnePending/helpers; persistence and network are fakes.
Checks no-attempt prerequisite/cancellation, turn fairness, auth, response loss,
file ownership and stable identity during concurrent enqueue/cancel callbacks.
"""
from pathlib import Path
import subprocess, tempfile
ROOT=Path(__file__).resolve().parents[1]
source=(ROOT/'src/upload_queue.cpp').read_text(); header=(ROOT/'include/upload_queue.h').read_text()
def block(text, marker):
    a=text.index(marker); b=text.index('{',a)+1; depth=1
    while depth: depth+=(text[b]=='{')-(text[b]=='}'); b+=1
    return text[a:b]
methods='\n'.join(block(source, marker) for marker in [
    'static bool isGalleryMedia(', 'static void clearRetryState(', 'static bool receiptBacked(', 'static void dropVideoRecord(', 'void UploadQueue::retireFailedUnlocked(', 'bool UploadQueue::processOnePending(',
    'int UploadQueue::findRunnableIndexUnlocked(', 'bool UploadQueue::videoOpenUnlocked(', 'int UploadQueue::forcedIndexUnlocked(',
    'bool UploadQueue::applyResetAfterFlightUnlocked(', 'bool UploadQueue::isRetryable(',
    'void UploadQueue::removeItemAtUnlocked(', 'void UploadQueue::rotateItemToBackUnlocked(',
    'void UploadQueue::deleteFileIfOwnedUnlocked(', 'void UploadQueue::watchDelivery(',
    'UploadQueue::Delivery UploadQueue::delivery('])
code=r'''
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "upload_queue_policy.h"
constexpr unsigned MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
inline void* heap_caps_malloc(size_t n,unsigned){return malloc(n);}
inline void heap_caps_free(void* p){free(p);}
enum QueueItemStatus:uint8_t {QSTATUS_PENDING,QSTATUS_UPLOADING,QSTATUS_COMPLETED,QSTATUS_FAILED};
uint32_t now=100;uint32_t millis(){return now;}
struct MutexGuard {bool taken=true;MutexGuard(int){}};
struct {
 std::string log;
 void printf(const char* fmt, ...){
  char buf[512]; va_list ap; va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
  log += buf;
 }
}Serial;
std::vector<std::string> deletedFiles;
namespace hal {namespace sd {bool removeFile(const char* p){deletedFiles.emplace_back(p);return true;}}}
bool linked=true;
namespace core {namespace secrets {struct BackendConfig {char url[16]="https://x";char apiKey[16]="key";};
BackendConfig backendConfig(){BackendConfig c;if(!linked)c.apiKey[0]=0;return c;}
struct BackendRequest {uint32_t revision;};uint32_t credentials=1;BackendRequest backendRequest(){return {credentials};}}}
std::vector<std::string> failures,forgotten,recordsErased;bool recordOk=true;int rescans=0;
namespace services {
namespace gallery_receipt {bool tracked(const char* p){return !strncmp(p,"/photos/",8)||!strncmp(p,"/videos/",8)||!strncmp(p,"/recordings/",12);}
bool recordFailure(const char* p,bool tooLarge,const char* message){if(!recordOk)return false;failures.push_back(std::string(p)+(tooLarge?"|large|":"|refused|")+message);return true;}}
namespace media_upload_index {bool forget(const char* p){forgotten.push_back(p);return true;}}
namespace video_upload {bool erase(const char* id){recordsErased.push_back(id);return true;}}
namespace photo_upload_backlog {void changed(){++rescans;}}
namespace failed_media {void changed(){++rescans;}}
}
'''+block(header,'struct QueueItem {')+';\n'+r'''
class UploadQueue {public:
'''+block(header,'    enum class UploadResultKind')+';\n'+block(header,'    struct UploadResult {')+';\n'+r'''
 QueueItem m_items[20]{};int m_count=0,m_mutex=0;
 bool m_uploadPaused=false,m_videosHeld=false,m_phoneRoute=false,m_testFixturesOnly=false,m_resetAfterFlight=false,m_deliveryConfirmed=false;
 char m_deliveryPath[96]{},m_deliveryError[48]{};
 struct Delivery {bool confirmed=false;char error[48]{};};
 void watchDelivery(const char*);Delivery delivery(const char*)const;
 uint32_t m_nextNetworkRetryAt=0;
 uint8_t m_externalTransientStreak=0,m_transientTurn=0,m_signInRefusals=0;uint32_t m_signInRevision=0;
 void retireFailedUnlocked(int,int,uint32_t);
 uint8_t m_sessionRetries[20]{};
 char m_openVideoId[32]{};bool m_quickTurnDue=false;uint8_t m_videoRefusals=0;uint32_t m_videoStartsAt=0;
 bool videoOpenUnlocked(const QueueItem&)const;std::vector<std::string> order;
 char m_forcedItemId[24]{},m_inFlightId[24]{},m_inFlightPath[96]{},m_lastStatus[64]{};
 uint32_t m_confirmedCount=0,m_confirmedPhotos=0;
 int requests=0,saves=0;std::function<void()> duringUpload;
 UploadResult result{UploadResultKind::HttpResponse,200,true,0};
 UploadResult uploadWithGalleryReceipt(QueueItem& item){++requests;order.emplace_back(item.id);assert(!strcmp(m_inFlightId,item.id));if(duringUpload)duringUpload();assert(!strcmp(m_inFlightId,item.id));strcpy(item.lastError,"injected");return result;}
 bool saveManifestUnlocked(){++saves;return true;}
 uint32_t jitteredDelayMs(uint32_t n){return n;}
 bool processOnePending();int findRunnableIndexUnlocked(uint32_t)const;int forcedIndexUnlocked()const;
 bool applyResetAfterFlightUnlocked(QueueItem&,bool);bool isRetryable(int);
 void removeItemAtUnlocked(int);void rotateItemToBackUnlocked(int);void deleteFileIfOwnedUnlocked(const QueueItem&);
 void add(const char* id,bool owned=false){auto& item=m_items[m_count++];item=QueueItem{};strcpy(item.id,id);strcpy(item.filePath,id);item.deleteAfterUpload=owned;}
 void addVideo(const char* id){add(id);strcpy(m_items[m_count-1].type,"video");}
 int at(const char* id)const{for(int i=0;i<m_count;++i)if(!strcmp(m_items[i].id,id))return i;return -1;}
};
'''+methods+r'''
int main(){
 // Low-memory admission back-off: 2, 4, 8, 16, 32 s, then a 60 s cap.
 {using namespace upload_queue_policy;
  const uint32_t expected[]={2000,4000,8000,16000,32000,60000,60000};
  for(uint8_t i=0;i<7;++i)assert(lowMemoryAdmissionDelayMs(i)==expected[i]);
  assert(lowMemoryAdmissionDelayMs(255)==60000);}
 // Signed out: no attempt starts and the item is left exactly as it was (no
 // request, attempt, error or status change); it runs once an account is linked.
 {UploadQueue q;q.add("photo");linked=false;
  for(int i=0;i<3;++i)assert(!q.processOnePending());
  assert(q.requests==0&&q.m_count==1&&q.m_items[0].status==QSTATUS_PENDING&&q.m_items[0].attempts==0&&
         !q.m_items[0].lastError[0]&&!q.m_inFlightId[0]&&q.saves==0);
  linked=true;q.result={UploadQueue::UploadResultKind::HttpResponse,200,true,0};
  assert(q.processOnePending()&&q.requests==1&&q.m_count==0);}
 // Withdrawn (another account's media): leaves the queue, keeps the original,
 // counts as neither a delivery nor an attempt; the next item still runs.
 {UploadQueue q;q.add("/photos/A.jpg",true);q.add("/photos/B.jpg");
  q.result={UploadQueue::UploadResultKind::Withdrawn,0,false,0};
  assert(q.processOnePending()&&q.m_count==1&&!strcmp(q.m_items[0].id,"/photos/B.jpg"));
  assert(deletedFiles.empty()&&q.m_confirmedCount==0&&q.m_confirmedPhotos==0);
  q.result={UploadQueue::UploadResultKind::HttpResponse,200,true,0};
  assert(q.processOnePending()&&q.m_count==0&&q.m_confirmedCount==1&&q.m_confirmedPhotos==1);}
 {UploadQueue q;q.add("video",true);strcpy(q.m_items[0].type,"video");q.deleteFileIfOwnedUnlocked(q.m_items[0]);assert(deletedFiles.empty());}
 {UploadQueue q;q.add("video");q.duringUpload=[&]{q.removeItemAtUnlocked(0);assert(!strcmp(q.m_inFlightId,"video"));};assert(q.processOnePending()&&!q.m_inFlightId[0]);}
using Kind=UploadQueue::UploadResultKind;
 // Media with a receipt: a refusal leaves the queue at once, its reason goes to the
 // receipt, its video record and pending request go, and the file stays.
 for(int code:{400,404,413,415}){
  failures.clear();forgotten.clear();recordsErased.clear();rescans=0;
  UploadQueue q;q.add("/photos/A.jpg");q.add("/photos/B.jpg");q.result={Kind::HttpResponse,code,true,0};
  assert(q.processOnePending()&&q.m_count==1&&!strcmp(q.m_items[0].id,"/photos/B.jpg"));
  assert(failures.size()==1&&failures[0]==std::string("/photos/A.jpg|")+(code==413?"large":"refused")+"|injected");
  assert(forgotten.size()==1&&rescans==2&&recordsErased.empty()&&deletedFiles.empty());}
 {failures.clear();recordsErased.clear();UploadQueue q;q.add("/videos/V.avi");strcpy(q.m_items[0].type,"video");
  q.result={Kind::PermanentItemFailure,413,false,0};assert(q.processOnePending()&&!q.m_count&&recordsErased.size()==1&&failures.size()==1);}
 // Twenty refused items in a full queue: every place is free afterwards.
 {UploadQueue q;char name[32];for(int i=0;i<20;++i){snprintf(name,sizeof(name),"/photos/%d.jpg",i);q.add(name);}
  q.result={Kind::HttpResponse,400,true,0};for(int i=0;i<20;++i)assert(q.processOnePending());assert(!q.m_count);}
 // The reason could not be written: the item waits for hours at the back instead.
 {recordOk=false;UploadQueue q;q.add("/photos/A.jpg");q.add("/photos/B.jpg");q.result={Kind::HttpResponse,400,true,0};
  assert(q.processOnePending()&&q.m_count==2&&!strcmp(q.m_items[1].id,"/photos/A.jpg"));
  assert(q.m_items[1].status==QSTATUS_PENDING&&q.m_items[1].nextEligibleAt==now+21600000u);
  recordOk=true;q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending()&&q.m_count==1&&!q.processOnePending());}
 // A receipt, file or video-record fault is an attempt: four, then the back with a
 // cooldown while others upload; twenty, then failed. (Before: the whole queue waited.)
 {failures.clear();UploadQueue q;q.add("/photos/A.jpg");q.add("/photos/B.jpg");
  for(int n=1;n<=4;++n){q.result={Kind::LocalFailure,0,false,0};assert(q.processOnePending()&&!q.m_nextNetworkRetryAt);
   if(n<4){assert(q.m_items[0].attempts==n);now=q.m_items[0].nextEligibleAt;}}
  assert(!strcmp(q.m_items[1].id,"/photos/A.jpg")&&q.m_items[1].attempts==4&&q.m_items[1].nextEligibleAt==now+300000u);
  q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending()&&q.m_count==1);
  q.result={Kind::LocalFailure,0,false,0};int tries=4;
  while(q.m_count){now=q.m_items[0].nextEligibleAt;assert(q.processOnePending());++tries;}
  assert(tries==20&&failures.size()==1&&failures[0]=="/photos/A.jpg|refused|injected");}
 // An unusable video record is replaced once; a second time without progress fails it.
 {failures.clear();UploadQueue q;q.add("/videos/V.avi");strcpy(q.m_items[0].type,"video");
  UploadQueue::UploadResult restarted(Kind::SessionRetry,0,false,250);restarted.restarted=true;
  q.result=restarted;q.processOnePending();assert(q.m_count==1&&failures.empty());
  now=q.m_items[0].nextEligibleAt;q.processOnePending();assert(!q.m_count&&failures.size()==1);
  q.add("/videos/V.avi");strcpy(q.m_items[0].type,"video");q.m_sessionRetries[0]=0;q.processOnePending();
  now=q.m_items[0].nextEligibleAt;q.result=UploadQueue::UploadResult(Kind::Progress,204,false,250,0,"tus_patch",9,9,9,1,0,true);
  q.processOnePending();now=q.m_items[0].nextEligibleAt;q.result=restarted;q.processOnePending();assert(q.m_count==1);}
 // A rejected video remains inspectable without running again or blocking the
 // next item. Explicit retry uses the existing force/reset pending transition.
 {UploadQueue q;q.add("video");strcpy(q.m_items[0].type,"video");q.add("photo");
  q.result={Kind::PermanentItemFailure,413,false,0};assert(q.processOnePending());
  assert(q.m_count==2&&q.m_items[0].status==QSTATUS_FAILED&&!strcmp(q.m_items[0].lastError,"injected"));
  assert(q.m_items[0].attempts==0&&deletedFiles.empty());
  q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending());
  assert(q.m_count==1&&q.m_items[0].status==QSTATUS_FAILED&&!q.processOnePending()&&q.requests==2);
  clearRetryState(q.m_items[0]);assert(q.processOnePending()&&q.m_count==0&&deletedFiles.empty());}
 // The UI retains a reason after a terminal item disappears; a new watched
 // attempt clears both its error and success, and never reports another file.
 for(auto kind:{Kind::HttpResponse,Kind::PermanentItemFailure,Kind::RetryableFailure}){
  UploadQueue q;q.add("photo");q.watchDelivery("photo");q.result={kind,404,true,0};
  q.processOnePending();assert(!q.delivery("photo").confirmed&&!strcmp(q.delivery("photo").error,"injected"));
  assert(!q.delivery("other").error[0]&&!q.delivery(nullptr).confirmed);
  q.watchDelivery("new-photo");assert(!q.delivery("new-photo").error[0]&&!q.delivery("new-photo").confirmed);
 }
 {UploadQueue q;q.add("photo");q.watchDelivery("photo");q.result={Kind::Aborted,-1,false,0};
  q.processOnePending();assert(!q.delivery("photo").error[0]&&!q.delivery("photo").confirmed);}
 for(auto kind:{Kind::GlobalDeferral,Kind::Aborted}){
  UploadQueue q;q.add("a",true);q.result={kind,-1,false,5000};
  assert(!q.processOnePending());assert(q.m_count==1&&q.m_items[0].status==QSTATUS_PENDING);
  assert(q.m_items[0].attempts==0&&deletedFiles.empty());
  if(kind==Kind::GlobalDeferral){assert(q.m_nextNetworkRetryAt==now+5000);assert(!q.processOnePending()&&q.requests==1);}
 }
 for(int code:{200,201,204})for(bool owned:{false,true}){
  deletedFiles.clear();UploadQueue q;q.add("a",owned);strcpy(q.m_deliveryPath,"a");q.result={Kind::HttpResponse,code,true,0};
  assert(q.processOnePending()&&q.m_count==0&&q.m_deliveryConfirmed&&q.m_confirmedCount==1);assert(deletedFiles.size()==(owned?1:0));
  assert(q.delivery("a").confirmed&&!q.delivery("other").confirmed);
 }
 deletedFiles.clear();
 // Chunk/session progress cannot delete media or consume the failure budget.
 // Strictly advancing progress resets BOTH attemptsThisTurn and attempts = 0.
 for(uint32_t defer:{0u,1000u,0xffffffffu}) {
  UploadQueue q;q.add("video",true);strcpy(q.m_items[0].type,"video");q.add("photo",true);
  q.m_items[0].attempts=19;q.m_items[0].attemptsThisTurn=2;
  q.result={Kind::Progress,204,true,defer};
  assert(!q.processOnePending()&&q.m_count==2&&deletedFiles.empty());
  // The video keeps its place; the photo goes before its next piece.
  const auto& video=q.m_items[0];
  assert(!strcmp(video.id,"video")&&video.status==QSTATUS_PENDING);
  assert(video.attempts==0&&video.attemptsThisTurn==0&&!video.lastError[0]);
  assert(video.nextEligibleAt==now+(defer<250?250:defer>300000?300000:defer));
  assert(q.m_nextNetworkRetryAt==0&&q.saves>0);
  q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending());
  assert(q.order.back()=="photo"&&q.m_count==1&&!strcmp(q.m_items[0].id,"video")&&deletedFiles.size()==1);
  assert(!q.processOnePending());now=q.m_items[0].nextEligibleAt;
  assert(q.processOnePending()&&q.m_count==0&&deletedFiles.size()==1);deletedFiles.clear();
 }
 // One video open at a time. Queue V1 P1 P2 V2 V3: V1, P1, V1, P2, V1, V1 (done), V2.
 {UploadQueue q;q.addVideo("V1");q.add("P1");q.add("P2");q.addVideo("V2");q.addVideo("V3");
  const auto piece=UploadQueue::UploadResult(Kind::Progress,204,false,250,0,"tus_patch",9,3,3,10,0,true);
  const auto done=UploadQueue::UploadResult(Kind::HttpResponse,200,true,0);
  auto step=[&](UploadQueue::UploadResult r){q.result=r;const int v=q.at("V1");if(v>=0&&q.m_items[v].nextEligibleAt>now)now=q.m_items[v].nextEligibleAt;q.processOnePending();};
  step(piece);step(done);step(piece);step(done);step(piece);
  // No photo left: V1 waits for its pause, and V2 does not open meanwhile.
  q.result=piece;assert(!q.processOnePending()&&q.order.size()==5);
  step(piece);step(done);step(piece);
  const std::vector<std::string> expected{"V1","P1","V1","P2","V1","V1","V1","V2"};
  assert(q.order==expected&&q.at("V1")<0&&!strcmp(q.m_openVideoId,"V2"));
  // A photo queued while V2 is open goes in the next gap.
  q.add("P3");now=q.m_items[q.at("V2")].nextEligibleAt;q.result=done;q.processOnePending();
  assert(q.order.back()=="P3");
  // All videos: V2 to the end, then V3.
  step(piece);now=q.m_items[q.at("V2")].nextEligibleAt;q.result=done;q.processOnePending();
  q.result=piece;q.processOnePending();assert(q.order.back()=="V3"&&q.at("V2")<0);}
 // Kami has no room to open another video (HTTP 429 at admit): only new videos
 // wait, 1, 2, 4, 8, then 15 min; photos carry on, no whole-queue pause, no attempt.
 {Serial.log.clear();UploadQueue q;q.addVideo("V1");q.add("P1");q.addVideo("V2");q.add("P2");
  const auto full=UploadQueue::UploadResult(Kind::HttpResponse,429,true,0,0,"admit",9,0,0,10,0,false);
  q.result=full;assert(q.processOnePending()&&!q.m_nextNetworkRetryAt&&!q.m_openVideoId[0]);
  const int v1=q.at("V1");assert(v1==q.m_count-1&&q.m_items[v1].attempts==0&&q.m_items[v1].nextEligibleAt==now+60000u);
  assert(q.m_videoStartsAt==now+60000u&&Serial.log.find("Kami has no room to open V1")!=std::string::npos);
  q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending()&&q.order.back()=="P1");
  assert(q.processOnePending()&&q.order.back()=="P2");
  assert(!q.processOnePending()&&q.order.size()==3);  // V2 waits too
  now+=60000u;q.result=full;q.processOnePending();assert(q.order.back()=="V2"&&q.m_videoStartsAt==now+120000u);
  for(uint32_t wait:{240000u,480000u,900000u,900000u}){now=q.m_videoStartsAt;q.processOnePending();assert(q.m_videoStartsAt==now+wait);}
  now=q.m_videoStartsAt;q.result=UploadQueue::UploadResult(Kind::Progress,204,false,250,0,"tus_patch",9,3,3,10,0,true);
  q.processOnePending();assert(q.m_videoRefusals==0&&q.m_openVideoId[0]);}
 // A 429 after a video is open is the usual short whole-queue wait.
 {UploadQueue q;q.addVideo("V1");q.add("P1");
  q.result=UploadQueue::UploadResult(Kind::HttpResponse,429,true,0,0,"tus_patch",9,3,0,10,0,false);
  assert(!q.processOnePending()&&q.m_nextNetworkRetryAt>now&&!q.m_videoStartsAt&&!strcmp(q.m_openVideoId,"V1"));}
 // Stalled State::Verifying poll (madeProgress=false) must NOT reset attempts=0.
 {UploadQueue q;q.add("video",true);strcpy(q.m_items[0].type,"video");
  q.m_items[0].attempts=5;q.m_items[0].attemptsThisTurn=2;
  q.result=UploadQueue::UploadResult(Kind::Progress,200,false,5000,0,"status",1000,1000,0,50,0,false);
  assert(!q.processOnePending()&&q.m_items[0].attempts==5&&q.m_items[0].attemptsThisTurn==0);
  assert(q.m_items[0].nextEligibleAt==now+5000);}
 {UploadQueue q;q.add("video",true);q.m_resetAfterFlight=true;q.result={Kind::Progress,200,true,1000};
  assert(q.processOnePending()&&q.m_count==1&&q.m_items[0].attempts==0&&deletedFiles.empty());}
 {UploadQueue q;q.add("video",true);q.add("photo");q.result={Kind::Progress,204,true,1000};
  q.duringUpload=[&]{q.removeItemAtUnlocked(0);};assert(q.processOnePending());
  assert(q.m_count==1&&!strcmp(q.m_items[0].id,"photo")&&deletedFiles.empty());}
 // Successful HTTP without a verified receipt is a transfer failure, not
 // permission to remove the item or its queue-owned source.
 {UploadQueue q;q.add("unconfirmed",true);q.result={Kind::RetryableFailure,200,true,0};
  assert(q.processOnePending());assert(q.m_count==1&&q.m_items[0].attempts==1&&deletedFiles.empty());}
 for(int code:{400,404,413,415}){
  UploadQueue q;q.add("a",true);q.result={Kind::HttpResponse,code,true,0};
  assert(q.processOnePending()&&q.m_count==1&&q.m_items[0].status==QSTATUS_FAILED&&deletedFiles.empty());
 }
 // ExternalTransient: 0, -1, 100, 302, 408, 429, 5xx use short bounded network backoff,
 // never charge attempts/attemptsThisTurn, and never trigger 5-60 min cooldowns.
 for(int code:{-1,0,100,302,408,429,500,503}){
  UploadQueue q;q.add("a");q.add("b");q.result={Kind::HttpResponse,code,true,0};
  for(int n=1;n<=6;++n){
   // Four in a row, then the next item gets its turn.
   assert(q.m_items[0].id[0]==(n<=4?'a':'b'));
   assert(!q.processOnePending());
   for(int i=0;i<2;++i)assert(q.m_items[i].attempts==0&&q.m_items[i].attemptsThisTurn==0&&
                              q.m_items[i].status==QSTATUS_PENDING&&q.m_items[i].nextEligibleAt==0);
   assert(q.m_nextNetworkRetryAt>now&&q.m_nextNetworkRetryAt<=now+30000u);
   assert(!q.processOnePending());
   now=q.m_nextNetworkRetryAt;
  }
  q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending());
  assert(q.m_count==1&&q.m_items[0].id[0]=='a');
  assert(q.processOnePending()&&q.m_count==0);
 }
 // Kami refuses the account: the whole queue waits (15 s, 1 min, then every 5 min),
 // however long it lasts; no item is charged, moved or failed.
 for(int code:{401,403}){
  UploadQueue q;q.add("/photos/A.jpg");q.add("/photos/B.jpg");q.result={Kind::HttpResponse,code,true,0};
  for(int s=0;s<40;++s){
   assert(!q.processOnePending()&&q.m_count==2&&!strcmp(q.m_items[0].id,"/photos/A.jpg"));
   assert(q.m_items[0].attempts==0&&q.m_items[0].attemptsThisTurn==0&&q.m_items[0].status==QSTATUS_PENDING&&!q.m_sessionRetries[0]);
   assert(q.m_nextNetworkRetryAt==now+(s==0?15000u:s==1?60000u:300000u)&&!strcmp(q.m_lastStatus,"Sign in again"));
   const int before=q.requests;assert(!q.processOnePending()&&q.requests==before);
   now=q.m_nextNetworkRetryAt;
  }
  q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending()&&!q.m_signInRefusals);
 }
 // Video SessionRetry (401/403 storage or 404/410 expired URL) uses item-local
 // short wait, rotates fairly behind photos, resets on Progress, and bounds retries.
 {UploadQueue q;q.add("VID_1.avi");strcpy(q.m_items[0].type,"video");q.add("photo");
  q.result=UploadQueue::UploadResult(Kind::SessionRetry,410,false,2000,0,"tus_patch",1000,500,0,100,0,false);
  assert(q.processOnePending()&&q.m_count==2&&q.m_items[0].id[0]=='p');
  assert(q.m_items[1].attempts==0&&q.m_items[1].status==QSTATUS_PENDING&&q.m_nextNetworkRetryAt==0);
  q.result={Kind::HttpResponse,200,true,0};assert(q.processOnePending()&&q.m_count==1);
  now=q.m_items[0].nextEligibleAt;
  q.result=UploadQueue::UploadResult(Kind::Progress,204,false,250,0,"tus_patch",1000,1000,500,100,0,true);
  assert(!q.processOnePending()&&q.m_sessionRetries[0]==0&&q.m_items[0].attempts==0);
 }
 // Structured [video-upload-trace] telemetry check across buckets.
 {Serial.log.clear();
  UploadQueue q;q.add("VID_tr.avi");strcpy(q.m_items[0].type,"video");
  q.result=UploadQueue::UploadResult(Kind::RetryableFailure,0,true,0,0,"tus_patch",12000,4000,0,250,-76,false);
  assert(!q.processOnePending());
  assert(Serial.log.find("[video-upload-trace] id=VID_tr.avi size=12000 stage=tus_patch offset=4000 chunkBytes=0 elapsedMs=250 kbps=0 httpStatus=0 tlsErr=-76 wifiRssi=0 dramLargest=0 errorClass=external_transient itemCharged=0")!=std::string::npos);
  Serial.log.clear();
  now=q.m_nextNetworkRetryAt;
  q.result=UploadQueue::UploadResult(Kind::Progress,204,false,250,0,"tus_patch",12000,8000,4000,500,0,true);
  assert(!q.processOnePending());
  assert(Serial.log.find("[video-upload-trace] id=VID_tr.avi size=12000 stage=tus_patch offset=8000 chunkBytes=4000 elapsedMs=500 kbps=64 httpStatus=204 tlsErr=0 wifiRssi=0 dramLargest=0 errorClass=progress itemCharged=0")!=std::string::npos);
 }
 // External -1 at attempts=19 does NOT exhaust lifetime; item-caused 200 (missing receipt) at attempts=19 DOES.
 {UploadQueue q;q.add("a",true);q.m_items[0].attempts=19;q.result={Kind::RetryableFailure,-1,true,0};
  assert(!q.processOnePending()&&q.m_count==1&&q.m_items[0].status==QSTATUS_PENDING&&q.m_items[0].attempts==19);
  now=q.m_nextNetworkRetryAt;
  q.result={Kind::RetryableFailure,200,true,0};
  assert(q.processOnePending()&&q.m_count==1&&q.m_items[0].status==QSTATUS_FAILED&&q.m_items[0].attempts==20&&deletedFiles.empty());}
 {UploadQueue q;q.add("a");q.duringUpload=[&]{q.add("b");};assert(q.processOnePending());
  assert(q.m_count==1&&!strcmp(q.m_items[0].id,"b"));}
 {UploadQueue q;q.add("a");q.add("b");q.duringUpload=[&]{q.removeItemAtUnlocked(0);};
  assert(q.processOnePending()&&q.m_count==1&&!strcmp(q.m_items[0].id,"b"));}
 for(bool success:{false,true}){
  UploadQueue q;q.add("a");q.m_resetAfterFlight=true;q.result={Kind::HttpResponse,success?200:503,true,0};
  assert(q.processOnePending());assert(q.m_count==(success?0:1));
  if(!success)assert(q.m_items[0].attempts==0&&q.m_items[0].status==QSTATUS_PENDING);
 }
 {UploadQueue q;q.add("a");q.m_uploadPaused=true;assert(!q.processOnePending()&&q.requests==0);}
 // Video hold (charger policy): held videos are skipped, never pin the turn, and
 // other items keep moving; releasing the hold sends the video.
 {UploadQueue q;q.add("v");strcpy(q.m_items[0].type,"video");q.m_items[0].attemptsThisTurn=1;q.add("p");q.m_videosHeld=true;
  q.result={Kind::HttpResponse,200,true,0};
  assert(q.findRunnableIndexUnlocked(now)==1&&q.processOnePending()&&q.m_count==1&&!strcmp(q.m_items[0].id,"v"));
  assert(q.findRunnableIndexUnlocked(now)==-1&&!q.processOnePending());
  q.m_videosHeld=false;assert(q.findRunnableIndexUnlocked(now)==0&&q.processOnePending()&&q.m_count==0);}
 {UploadQueue q;q.add("a");now=0xfffffff0u;q.m_items[0].nextEligibleAt=0x10u;
  assert(!q.processOnePending());now=0x10u;assert(q.processOnePending());}
 puts("PASS actual retry application: all result classes, fairness, auth backoff, lifetime cap, ownership, enqueue/cancel/reset during upload, video hold and millis wrap");
}
'''
with tempfile.TemporaryDirectory() as directory:
    root=Path(directory);(root/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I',str(ROOT/'include'),str(root/'test.cpp'),'-o',str(root/'test')],check=True)
    subprocess.run([str(root/'test')],check=True)
