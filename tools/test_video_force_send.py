"""Exercise actual force-send scheduling with persistence and in-flight faults."""
from pathlib import Path
import os, subprocess, tempfile
ROOT=Path(__file__).resolve().parents[1]
source=(ROOT/'src/upload_queue.cpp').read_text(); header=(ROOT/'include/upload_queue.h').read_text()
def block(text, marker):
    a=text.index(marker); b=text.index('{',a)+1; depth=1
    while depth: depth+=(text[b]=='{')-(text[b]=='}'); b+=1
    return text[a:b]
code=r'''
#include "services/video_upload_state.h"
#include <cassert>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <vector>
#include <string>
struct MutexGuard {bool taken=true;explicit MutexGuard(int){}};
struct {template<class... T>void printf(const char*,T...){}}Serial;
std::vector<std::string> calls;
core::secrets::BackendConfig config;
services::video_upload::Save saved=services::video_upload::Save::Saved;
namespace core {namespace secrets {BackendConfig backendConfig(){return config;}}}
namespace services {namespace video_upload {
Save restart(const char* id,const char* name,const core::secrets::BackendConfig& backend){
 assert(!strcmp(id,"VID_test.avi")&&!strcmp(name,id)&&!strcmp(backend.apiKey,"current-account"));
 calls.emplace_back("restart");return saved;
}
}}
enum QueueItemStatus:uint8_t {QSTATUS_PENDING,QSTATUS_UPLOADING,QSTATUS_COMPLETED,QSTATUS_FAILED};
'''+block(header,'struct QueueItem {')+';\n'+block(source,'static void clearRetryState(')+r'''
class UploadQueue {public:
'''+block(header,'    enum class ForceResult')+r''';
 QueueItem m_items[2]{};uint8_t m_sessionRetries[2]{};int m_count=1,m_mutex=0;
 char m_forcedItemId[32]{},m_inFlightId[32]{},m_lastStatus[64]{};
 uint32_t m_nextWorkerStartAt=100;std::atomic<bool> m_uploadPaused{false},m_testFixturesOnly{false};
 bool manifestOk=true;
 bool saveManifestUnlocked(){calls.emplace_back("manifest");return manifestOk;}
 void notifyWorker(){calls.emplace_back("notify");}
 int forcedIndexUnlocked()const;
 ForceResult forceSend(const char*);
 UploadQueue(){auto& item=m_items[0];strcpy(item.id,"VID_test.avi");strcpy(item.fileName,item.id);
 strcpy(item.filePath,"/videos/VID_test.avi");strcpy(item.type,"video");item.status=QSTATUS_FAILED;
 item.attempts=32;item.attemptsThisTurn=4;item.nextEligibleAt=999;strcpy(item.lastError,"Video account changed; requeue required");}
};
'''+block(source,'int UploadQueue::forcedIndexUnlocked(')+'\n'+block(source,'UploadQueue::ForceResult UploadQueue::forceSend(')+r'''
int main(){
 using F=UploadQueue::ForceResult;strcpy(config.apiKey,"current-account");
 {UploadQueue q;assert(q.forceSend("VID_test.avi")==F::Scheduled);
 assert((calls==std::vector<std::string>{"restart","manifest","notify"}));
 assert(q.m_items[0].status==QSTATUS_PENDING&&!q.m_items[0].attempts&&!q.m_items[0].attemptsThisTurn&&!q.m_items[0].lastError[0]);
 assert(!q.m_items[0].nextEligibleAt&&q.forcedIndexUnlocked()==0);}
 calls.clear();{UploadQueue q;q.m_items[0].status=QSTATUS_UPLOADING;assert(q.forceSend("VID_test.avi")==F::AlreadyUploading&&calls.empty());}
 {UploadQueue q;strcpy(q.m_inFlightId,"VID_test.avi");assert(q.forceSend("VID_test.avi")==F::AlreadyUploading&&calls.empty());}
 {UploadQueue q;config.apiKey[0]=0;assert(q.forceSend("VID_test.avi")==F::AccountRequired&&calls.empty());strcpy(config.apiKey,"current-account");}
 {UploadQueue q;saved=services::video_upload::Save::Unavailable;assert(q.forceSend("VID_test.avi")==F::StorageUnavailable);
 assert(calls.size()==1&&q.m_items[0].status==QSTATUS_FAILED&&!q.m_forcedItemId[0]);saved=services::video_upload::Save::Saved;}
 calls.clear();{UploadQueue q;q.manifestOk=false;assert(q.forceSend("VID_test.avi")==F::StorageUnavailable);
 assert(calls.size()==2&&q.m_items[0].status==QSTATUS_FAILED&&q.m_items[0].attempts==32&&!q.m_forcedItemId[0]);}
 calls.clear();{UploadQueue q;strcpy(q.m_items[0].type,"image");assert(q.forceSend("VID_test.avi")==F::Scheduled);
 assert((calls==std::vector<std::string>{"manifest","notify"}));assert(q.m_items[0].attempts==32);}
 calls.clear();{UploadQueue q;assert(q.forceSend("missing")==F::Missing&&calls.empty());}
 puts("PASS Send file now: fresh video request, retry reset, durable scheduling, in-flight fencing and faults");
}
'''
with tempfile.TemporaryDirectory() as d:
    p=Path(d);(p/'main.cpp').write_text(code)
    json=Path(os.environ.get('ARDUINOJSON_SRC', ROOT/'.pio/libdeps/esp32-s3-menu-n16r8/ArduinoJson/src'))
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(ROOT/'include'),'-I'+str(json),str(p/'main.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
