"""Resume records of videos no longer queued are removed, so their 32 places cannot run
out. Compiles the real UploadQueue::cleanVideoRecords and outbox."""
from receipt_card_fixture import FAKE_CARD, HAL_SD_H
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'src/upload_queue.cpp').read_text(encoding='utf8')
start = source.index('void UploadQueue::cleanVideoRecords(')
end = source.index('{', start) + 1
depth = 1
while depth:
    depth += (source[end] == '{') - (source[end] == '}')
    end += 1
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    for name, body in {
        'freertos/FreeRTOS.h': '#pragma once\n',
        'freertos/task.h': '#pragma once\ninline void vTaskDelay(int){}\n',
        'hal/hal_sd.h': HAL_SD_H,
        'main.cpp': FAKE_CARD + r'''
#include "upload_queue_policy.h"
#include <strings.h>
struct {template <class... T> void printf(const char*,T...){}} Serial;
struct MutexGuard {bool taken=true;MutexGuard(int){}};
struct QueueItem {char id[32],filePath[96];};
std::map<std::string,std::string> adopted;bool known=true;
namespace services {
namespace gallery_receipt {
enum class Ownership {Unavailable,SentHere,Unowned,Mine,Declined,Foreign};
Ownership adoptLegacyRequest(const char* p,const char* binding){if(!known)return Ownership::Unavailable;adopted[p]=binding;return Ownership::Foreign;}
}
namespace video_upload {bool erase(const char* id){return outbox::eraseVideoResume(id);}}
}
struct UploadQueue {
  bool m_initialized=true;uint32_t m_nextRecordCleanAt=0;uint16_t m_recordCursor=0;int m_mutex=0,m_count=0;
  char m_inFlightId[32]="";QueueItem m_items[20]{};
  void cleanVideoRecords(uint32_t);
};
''' + source[start:end] + r'''
using namespace services;
std::string video(int i){return "VID_"+std::to_string(i)+".avi";}
bool add(int i){outbox::VideoResumeData r;snprintf(r.mediaName,sizeof(r.mediaName),"%s",video(i).c_str());memset(r.backendBinding,'b',64);return outbox::putVideoResume(video(i).c_str(),r);}
unsigned records(){return outbox::status().videoResumeCount;}
int main(){
  outbox::setIoBackendForTest(&kIo);folders={"/upload_queue"};assert(outbox::init());
  for(int i=0;i<32;++i){assert(add(i));put("/videos/"+video(i),"x");}
  assert(records()==32&&!add(32));                        // the fault: no place for another video
  UploadQueue q;strcpy(q.m_items[0].id,"vid_3.avi");strcpy(q.m_inFlightId,"VID_7.avi");q.m_count=1;
  files.erase("/videos/VID_9.avi");                        // deleted long ago
  unreadable="VID_11.avi";                                 // the card cannot say

  // Whose the videos are is not known yet: nothing but the deleted one goes.
  known=false;for(int i=0;i<40;++i)q.cleanVideoRecords(0);assert(records()==31);
  // Once it is, the owner goes to the receipt before the record goes.
  known=true;for(int i=0;i<40;++i)q.cleanVideoRecords(59999);assert(records()==31);   // one pass a minute
  for(int i=0;i<40;++i)q.cleanVideoRecords(60000);
  assert(records()==3&&adopted.size()==28&&adopted["/videos/VID_1.avi"]==std::string(64,'b')&&!adopted.count("/videos/VID_9.avi"));
  outbox::VideoResumeData r;
  for(int kept:{3,7,11})assert(outbox::getVideoResume(video(kept).c_str(),r)==outbox::ResumeRead::Ok);
  unreadable="";for(int i=0;i<40;++i)q.cleanVideoRecords(120000);assert(records()==2);

  // Many more than 32 videos over time, each leaving its record behind.
  uint32_t at=180000;
  for(int i=100;i<200;++i){assert(add(i));put("/videos/"+video(i),"x");for(int n=0;n<5;++n)q.cleanVideoRecords(at);at+=60000;}
  assert(records()<=3);
  outbox::resetForTest();outbox::setIoBackendForTest(nullptr);
}
''',
    }.items():
        file = path / name
        file.parent.mkdir(exist_ok=True, parents=True)
        file.write_text(body)
    exe = path / 'check'
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', '-DORIGAMI_RECEIPT_STORE_TEST', '-I' + tmp, '-I' + str(root / 'include'),
                    str(root / 'src/services/outbox.cpp'), str(path / 'main.cpp'), '-o', str(exe)], check=True)
    subprocess.run([exe], check=True)
print('PASS video records: leftovers removed after ownership is written, queued/in-flight/unreadable ones kept, 100 videos through 32 places')
