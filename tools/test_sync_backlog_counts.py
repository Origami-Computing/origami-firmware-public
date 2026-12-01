"""Exercise the production sync-indicator count/direction calculation."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
source=(root/'src/ui/system_status_bar.cpp').read_text()
code=source[source.index('struct SyncIndicatorState'):source.index('bool SystemStatusBar::paint')]
with tempfile.TemporaryDirectory() as tmp:
    p=Path(tmp)
    (p/'check.cpp').write_text(r'''
#include <cassert>
#include <cstdint>
constexpr uint8_t kSyncProgressNone=255,kSyncProgressWidth=31;
struct UploadQueue {struct Counts{int total=0,photos=0,pending=0,active=0,failed=0,retrying=0;};struct ItemProgress{bool valid=false;uint32_t sent=0,total=0;};Counts value;ItemProgress progress;Counts counts()const{return value;}ItemProgress itemProgress()const{return progress;}} queue;
uint32_t backlog=0;
namespace services {
namespace uploads {UploadQueue* readyQueue(){return &queue;}}
namespace photo_upload_backlog {uint32_t pending(const UploadQueue::Counts&){return backlog;}}
namespace device_fs {struct SyncStatus {enum class Direction {None,Upload,Download};uint32_t remaining=0;bool ok=true,active=false;Direction direction=Direction::None;};SyncStatus current;void getSyncStatus(SyncStatus& s){s=current;}}
}
'''+code+r'''
int main(){
 queue.value.total=queue.value.photos=queue.value.pending=20;backlog=30;
 auto s=syncIndicatorState(true,250);assert(s.count==30&&s.direction==1&&s.frame==15);
 assert(s.progress==255);queue.progress.valid=true;queue.progress.sent=50;queue.progress.total=100;s=syncIndicatorState(true,250);assert(s.count==30&&s.progress==15);
 queue.progress.sent=100;assert(syncIndicatorState(true,250).progress==31);
 queue.progress={};assert(syncIndicatorState(true,250).progress==255);
 queue.value.total=22;services::device_fs::current.remaining=3;
 services::device_fs::current.direction=services::device_fs::SyncStatus::Direction::Download;
 s=syncIndicatorState(true,250);assert(s.count==35&&s.direction==2);
 assert(syncIndicatorState(false,250).direction==3);
 services::device_fs::current.remaining=0;queue.value.failed=1;assert(syncIndicatorState(true,250).direction==3);
 queue.value.failed=0;queue.value.active=1;s=syncIndicatorState(true,250);assert(s.frame==2&&s.direction==1);
 backlog=300;assert(syncIndicatorState(true,250).count==100);
 queue.value={};backlog=0;s=syncIndicatorState(true,250);assert(s.count==0&&s.direction==0);
}
''')
    subprocess.run(['c++','-std=c++11',str(p/'check.cpp'),'-o',str(p/'check')],check=True)
    subprocess.run([str(p/'check')],check=True)
print('PASS real badge calculation: 30 behind 20 slots, no double counting, file transfers, offline/failure, active animation and 99+ cap')
