"""Fault the real gallery completion boundary: no success without durable identity."""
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
size_t strlcpy(char* d,const char* s,size_t n){snprintf(d,n,"%s",s);return strlen(s);}
bool identity=true,metadata=true,persist=true,changeAccount=false,retire=true;uint32_t revision=1;
size_t fileBytes=123;unsigned requests=0,receipts=0;int response=200;
struct QueueItem {char type[8]="image",filePath[64]="/photos/test.jpg",lastError[96]{};bool deleteAfterUpload=false;};
class UploadQueue {public:
 enum class UploadResultKind{HttpResponse,GlobalDeferral};
 struct UploadResult{UploadResultKind kind;int httpCode;bool requestStarted;uint32_t delay;};
 UploadResult uploadWithGalleryReceipt(QueueItem&);
 UploadResult doUpload(QueueItem&){++requests;if(changeAccount)++revision;return {UploadResultKind::HttpResponse,response,true,0};}
 UploadResult doVideoUpload(QueueItem& i){return doUpload(i);}
};
namespace core {namespace secrets {struct Request{uint32_t revision;};Request backendRequest(){return {::revision};}int backendConfig(){return 1;}}}
namespace hal {namespace sd {bool fileInfo(const char*,size_t& bytes,uint32_t& modified){bytes=fileBytes;modified=42;return metadata;}}}
namespace services {
namespace media_upload_index {bool forget(const char*){return retire;}}
namespace media_upload {struct Progress{void set(int,int){}};Progress& current(){static Progress p;return p;}}
namespace video_upload {bool binding(int,char (&s)[65]){strcpy(s,"account");return identity;}}
namespace gallery_receipt {bool remember(const char*,const char* account,size_t bytes,uint32_t modified){++receipts;assert(!strcmp(account,"account")&&bytes==123&&modified==42);return persist;}}
}
''' + body + r'''
int main(){
 UploadQueue queue;QueueItem item;
 auto deferred=[&](){auto r=queue.uploadWithGalleryReceipt(item);assert(r.kind==UploadQueue::UploadResultKind::GlobalDeferral&&!r.requestStarted&&r.delay==5000);};
 metadata=false;deferred();assert(!requests&&!receipts);metadata=true;
 identity=false;deferred();assert(!requests&&!receipts);identity=true;
 fileBytes=0;deferred();assert(!requests&&!receipts);fileBytes=123;
 persist=false;deferred();assert(requests==1&&receipts==1);persist=true;
 changeAccount=true;deferred();assert(requests==2&&receipts==1);changeAccount=false;
 auto r=queue.uploadWithGalleryReceipt(item);assert(r.httpCode==200&&r.kind==UploadQueue::UploadResultKind::HttpResponse&&receipts==2);
 response=503;r=queue.uploadWithGalleryReceipt(item);assert(r.httpCode==503&&receipts==2);
 response=200;strcpy(item.type,"video");r=queue.uploadWithGalleryReceipt(item);assert(r.httpCode==200&&receipts==3);
 item.deleteAfterUpload=true;metadata=false;r=queue.uploadWithGalleryReceipt(item);assert(r.httpCode==200&&receipts==3);
 retire=false;deferred(); // Server success cannot hide a failed index retirement.
}
''')
    subprocess.run(['c++','-std=c++17','-UNDEBUG',str(cpp),'-o',str(path/'test')],check=True)
    subprocess.run([str(path/'test')],check=True)
print('PASS gallery completion: metadata failure, empty original, account change, receipt failure and successful photo/video delivery')
