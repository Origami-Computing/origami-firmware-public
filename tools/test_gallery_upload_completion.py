"""Fault the real gallery completion boundary: the worker re-reads the media
receipt right before sending (docs/architecture/media-sync-ownership.md) and
never reports success without a durable receipt."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
source=(root/'src/upload_queue.cpp').read_text()
body=source[source.index('UploadQueue::UploadResult UploadQueue::uploadWithGalleryReceipt('):source.index('UploadQueue::UploadResult UploadQueue::doUpload(')]
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    cpp=path/'test.cpp'
    cpp.write_text(r'''
#include <cassert>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
size_t strlcpy(char* d,const char* s,size_t n){snprintf(d,n,"%s",s);return strlen(s);}
bool known=true,cardIn=true;int fileState=0;bool metadata=true,persist=true,changeAccount=false,retire=true,claimOk=true;uint32_t revision=1;
size_t fileBytes=123;unsigned requests=0,receipts=0,forgets=0,claims=0;int response=200;
struct QueueItem {char id[32]="IMG_00001.jpg",type[8]="image",filePath[64]="/photos/test.jpg",lastError[96]{};bool deleteAfterUpload=false;};
class UploadQueue {public:
 enum class UploadResultKind{HttpResponse,GlobalDeferral,Withdrawn,LocalFailure,PermanentItemFailure};
 struct UploadResult{UploadResultKind kind;int httpCode;bool requestStarted;uint32_t delay;};
 UploadResult uploadWithGalleryReceipt(QueueItem&);
 UploadResult doUpload(QueueItem&,const void* =nullptr){++requests;if(changeAccount)++revision;return {UploadResultKind::HttpResponse,response,true,0};}
 UploadResult doVideoUpload(QueueItem& i){return doUpload(i);}
};
namespace core {namespace secrets {struct Request{uint32_t revision;};Request backendRequest(){return {::revision};}}}
namespace hal {namespace sd {enum class PathState{Present,Absent,Error};bool mounted(){return cardIn;}
PathState pathState(const char*,size_t* n=nullptr){if(n)*n=fileBytes;return PathState(fileState);}
bool fileInfo(const char*,size_t& bytes,uint32_t& modified){bytes=fileBytes;modified=42;return metadata;}}}
namespace services {
namespace video_upload_accounts {bool identityKnown(){return known;}}
namespace media_upload_index {bool forget(const char*){++forgets;return retire;}}
namespace media_upload {struct Progress{void set(int,int){}};Progress& current(){static Progress p;return p;}}
namespace video_upload {struct Resume{char backendBinding[65]{};};enum class Load{Ready,Missing};bool haveResume=false;
 Load load(const char*,Resume& r){if(!haveResume)return Load::Missing;strcpy(r.backendBinding,"old");return Load::Ready;}}
namespace gallery_receipt {
enum class Ownership{Unavailable,SentHere,Unowned,Mine,Declined,Foreign};
Ownership owner=Ownership::Mine;
bool tracked(const char* p){return !strncmp(p,"/photos/",8)||!strncmp(p,"/videos/",8)||!strncmp(p,"/recordings/",12);}
Ownership classify(const char*,bool upgrade){assert(upgrade);return owner;}
bool claim(const char*){assert(!"the worker never overrides an owner");return false;}
bool claimUnowned(const char*){++claims;return claimOk;}
Ownership legacy=Ownership::Foreign;int legacies=0;
Ownership adoptLegacyRequest(const char*,const char* b){++legacies;assert(!strcmp(b,"old"));return legacy;}
bool remember(const char*,uint32_t bytes,uint32_t modified){++receipts;assert(bytes==123&&modified==42);return persist;}
}}
struct Log {template<class...T>void printf(const char*,T...){}} Serial;
static bool receiptBacked(const char* path){return services::gallery_receipt::tracked(path);}
''' + body + r'''
int main(){
 using Own=services::gallery_receipt::Ownership;using Kind=UploadQueue::UploadResultKind;
 auto& owner=services::gallery_receipt::owner;
 UploadQueue queue;QueueItem item;
 auto deferred=[&](){auto r=queue.uploadWithGalleryReceipt(item);assert(r.kind==Kind::GlobalDeferral&&!r.requestStarted&&r.delay==5000);};
 // One attempt for this item; the queue goes on with the others.
 auto charged=[&](const char* reason){auto r=queue.uploadWithGalleryReceipt(item);assert(r.kind==Kind::LocalFailure&&!r.requestStarted&&!strcmp(item.lastError,reason));};
 // No card: wait. Unreadable file: charged. File gone: dropped. Empty: refused.
 cardIn=false;deferred();cardIn=true;
 fileState=2;charged("Cannot read media file");
 fileState=1;{auto r=queue.uploadWithGalleryReceipt(item);assert(r.kind==Kind::Withdrawn&&forgets==1);}
 retire=false;charged("Cannot retire pending request");retire=true;fileState=0;
 fileBytes=0;{auto r=queue.uploadWithGalleryReceipt(item);assert(r.kind==Kind::PermanentItemFailure&&!strcmp(item.lastError,"File is empty"));}fileBytes=123;
 // Unidentifiable original: charged, never sent. While the account itself is not
 // identified yet, the same failure says nothing about the item.
 metadata=false;charged("Cannot identify upload original");assert(!requests&&!receipts);metadata=true;
 owner=Own::Unavailable;charged("Cannot identify upload original");
 known=false;deferred();known=true;assert(!requests);owner=Own::Mine;
 // Receipt write failure or account change during the request: no success.
 persist=false;charged("Cannot persist upload receipt");assert(requests==1&&receipts==1);persist=true;
 changeAccount=true;deferred();assert(requests==2&&receipts==1);changeAccount=false;
 auto r=queue.uploadWithGalleryReceipt(item);assert(r.httpCode==200&&r.kind==Kind::HttpResponse&&receipts==2);
 response=503;r=queue.uploadWithGalleryReceipt(item);assert(r.httpCode==503&&receipts==2);response=200;
 retire=false;charged("Cannot persist upload receipt");retire=true; // Server success cannot hide a failed index retirement.
 unsigned before=requests,f=forgets;
 // Already delivered to this account: retired without a request; the index forgets it.
 owner=Own::SentHere;r=queue.uploadWithGalleryReceipt(item);
 assert(r.kind==Kind::HttpResponse&&r.httpCode==200&&!r.requestStarted&&requests==before&&forgets==f+1);
 retire=false;charged("Cannot retire pending request");assert(requests==before);retire=true;
 // Another account's media (not adopted) and declined media: withdrawn, never sent.
 for(Own o:{Own::Foreign,Own::Declined}){owner=o;f=forgets;r=queue.uploadWithGalleryReceipt(item);
   assert(r.kind==Kind::Withdrawn&&!r.requestStarted&&requests==before&&forgets==f+1&&!strcmp(item.lastError,"Owned by another account"));
   retire=false;charged("Cannot retire pending request");assert(requests==before);retire=true;}
 // Unowned: claimed for this account first, then sent; a failed claim sends nothing.
 owner=Own::Unowned;claimOk=false;charged("Cannot record media owner");assert(requests==before&&claims==1);claimOk=true;
 r=queue.uploadWithGalleryReceipt(item);assert(claims==2&&requests==before+1&&r.httpCode==200);
 // Videos are never short-circuited: admission returns any existing receipt first.
 owner=Own::SentHere;strcpy(item.type,"video");strcpy(item.filePath,"/videos/VID.avi");
 r=queue.uploadWithGalleryReceipt(item);assert(requests==before+2);
 owner=Own::Foreign;r=queue.uploadWithGalleryReceipt(item);assert(r.kind==Kind::Withdrawn&&requests==before+2);
 // An unowned video queued by older firmware: its resume record names the account.
 using services::gallery_receipt::legacy;using services::gallery_receipt::legacies;
 owner=Own::Unowned;services::video_upload::haveResume=true;legacy=Own::Foreign;
 r=queue.uploadWithGalleryReceipt(item);assert(legacies==1&&r.kind==Kind::Withdrawn&&requests==before+2);
 legacy=Own::Declined;r=queue.uploadWithGalleryReceipt(item);assert(r.kind==Kind::Withdrawn&&requests==before+2);
 legacy=Own::Mine;r=queue.uploadWithGalleryReceipt(item);assert(requests==before+3&&r.httpCode==200);
 services::video_upload::haveResume=false;r=queue.uploadWithGalleryReceipt(item);assert(legacies==3&&requests==before+4); // no record: first account claims
 before+=2;
 // Voice recordings follow the same receipt path.
 owner=Own::Mine;strcpy(item.type,"audio");strcpy(item.filePath,"/recordings/REC_1.wav");
 unsigned rc=receipts;r=queue.uploadWithGalleryReceipt(item);assert(requests==before+3&&receipts==rc+1);
 // Queue-owned temporaries and fixtures have no receipt: sent directly.
 owner=Own::Foreign;item.deleteAfterUpload=true;r=queue.uploadWithGalleryReceipt(item);assert(requests==before+4&&receipts==rc+1);
 item.deleteAfterUpload=false;strcpy(item.filePath,"/upload_queue/test-a.jpg");
 r=queue.uploadWithGalleryReceipt(item);assert(requests==before+5&&receipts==rc+1);
}
''')
    subprocess.run(['c++','-std=c++17','-UNDEBUG',str(cpp),'-o',str(path/'test')],check=True)
    subprocess.run([str(path/'test')],check=True)
print('PASS gallery completion: unidentifiable/failed receipt never succeeds, delivered photo retired without a request, '
      'other account\'s or declined media withdrawn, unowned claimed first, videos not short-circuited, recordings and fixtures')
