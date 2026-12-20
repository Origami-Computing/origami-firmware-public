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
#define UPLOAD_QUEUE_MAX_ITEMS 20
#define UPLOAD_QUEUE_CAPACITY 24
constexpr uint8_t kSyncProgressNone=255,kSyncProgressWidth=31;constexpr uint16_t kSyncCountCap=1000;
constexpr uint8_t kSyncBlocked=3,kSyncNoAccount=4,kSyncHeldWifi=5,kSyncHeldCharger=6;
struct UploadQueue {struct Counts{int total=0,photos=0,pending=0,active=0,failed=0,retrying=0,stalled=0,videos=0;};struct ItemProgress{bool valid=false;uint32_t sent=0,total=0;};Counts value;ItemProgress progress;Counts counts()const{return value;}ItemProgress itemProgress()const{return progress;}} queue;
uint32_t backlog=0;bool linked=true;
namespace services {
namespace uploads {enum class Route:uint8_t{None,Wifi,Hotspot,Phone};enum class VideoHold:uint8_t{None,Wifi,Charger};
struct Routing{Route route=Route::None;VideoHold videoHold=VideoHold::None;bool wifi=false;};
UploadQueue* readyQueue(){return &queue;}bool accountLinked(){return linked;}}
namespace photo_upload_backlog {uint32_t pending(const UploadQueue::Counts&){return backlog;}}
namespace device_fs {struct SyncStatus {enum class Direction {None,Upload,Download};uint32_t remaining=0;bool ok=true,active=false;Direction direction=Direction::None;};SyncStatus current;void getSyncStatus(SyncStatus& s){s=current;}}
}
'''+code+r'''
// The Wi-Fi route as services::uploads publishes it (online) or no route (offline).
static services::uploads::Routing wifiRouting(bool online){services::uploads::Routing r;r.wifi=online;
 r.route=online?services::uploads::Route::Wifi:services::uploads::Route::None;
 r.videoHold=online?services::uploads::VideoHold::None:services::uploads::VideoHold::Wifi;return r;}
static SyncIndicatorState syncIndicatorState(bool online,uint32_t now){return syncIndicatorState(wifiRouting(online),now);}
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
 // A failed item does not turn the badge red while other items can still upload.
 services::device_fs::current.remaining=0;queue.value.failed=1;assert(syncIndicatorState(true,250).direction==1);
 queue.value.failed=0;queue.value.active=1;s=syncIndicatorState(true,250);assert(s.frame==2&&s.direction==1);
 backlog=0;services::device_fs::current={};
 // A exhausted its turn and rotated back; B and C upload, so badge and meter stay blue.
 queue.value={};queue.value.total=3;queue.value.pending=2;queue.value.active=1;queue.value.retrying=1;queue.value.stalled=1;
 queue.progress.valid=true;queue.progress.sent=40;queue.progress.total=100;
 s=syncIndicatorState(true,250);assert(s.direction==1&&s.count==3&&s.progress==12&&s.frame==2);
 // Back at A alone, waiting to retry: red with a static closed cloud.
 queue.value={};queue.value.total=1;queue.value.pending=1;queue.value.retrying=1;queue.value.stalled=1;
 s=syncIndicatorState(true,250);assert(s.direction==3&&s.frame==0&&s.count==1);
 // Its retry in flight is progress: blue (it stays counted as stalled until it succeeds).
 queue.value.pending=0;queue.value.retrying=0;queue.value.active=1;assert(syncIndicatorState(true,250).direction==1);
 // In flight retry plus another failed item waiting: still blue while bytes move.
 queue.value.pending=1;queue.value.total=2;queue.value.stalled=2;assert(syncIndicatorState(true,250).direction==1);
 // Only permanently failed items remain.
 queue.value={};queue.value.total=2;queue.value.failed=2;assert(syncIndicatorState(true,250).direction==3);
 // Offline blocks everything, even fresh items.
 queue.value={};queue.value.total=3;queue.value.pending=3;assert(syncIndicatorState(false,250).direction==3);
 assert(syncIndicatorState(true,250).direction==1);
 // A file-sync error does not block healthy uploads; with nothing else it does.
 services::device_fs::current.remaining=2;services::device_fs::current.ok=false;
 assert(syncIndicatorState(true,250).direction==1);
 queue.value={};assert(syncIndicatorState(true,250).direction==3);
 services::device_fs::current={};
 // Healthy file sync keeps the badge blue even if every upload is stalled.
 queue.value.total=1;queue.value.pending=1;queue.value.stalled=1;services::device_fs::current.remaining=1;
 assert(syncIndicatorState(true,250).direction==1);services::device_fs::current={};
 // Backlog photos advance only while the bounded queue has a free slot.
 queue.value={};queue.value.total=queue.value.photos=queue.value.pending=queue.value.stalled=UPLOAD_QUEUE_CAPACITY;backlog=UPLOAD_QUEUE_CAPACITY+5;
 assert(syncIndicatorState(true,250).direction==3);
 queue.value.total=queue.value.photos=queue.value.pending=queue.value.stalled=UPLOAD_QUEUE_CAPACITY-1;assert(syncIndicatorState(true,250).direction==1);
 queue.progress={};
 backlog=300;assert(syncIndicatorState(true,250).count==300);
 backlog=1300;assert(syncIndicatorState(true,250).count==1000); // painted as "1k+"
 queue.value={};backlog=0;s=syncIndicatorState(true,250);assert(s.count==0&&s.direction==0);
 // Signed out: the no-account icon, never a count, arrow or meter, whether the
 // queue is empty, holds paused work, is offline, or has file sync pending.
 linked=false;s=syncIndicatorState(true,250);assert(s.direction==kSyncNoAccount&&s.count==0&&s.progress==255&&s.frame==0);
 queue.value.total=queue.value.photos=queue.value.pending=20;backlog=30;queue.progress.valid=true;queue.progress.sent=5;queue.progress.total=10;
 services::device_fs::current.remaining=4;
 s=syncIndicatorState(true,250);assert(s.direction==kSyncNoAccount&&s.count==0&&s.progress==255);
 assert(syncIndicatorState(false,250).direction==kSyncNoAccount);
 // Signing back in restores the normal state immediately.
 linked=true;s=syncIndicatorState(true,250);assert(s.direction==1&&s.count==34&&s.progress==15);
 // Held videos alone are grey (held for Wi-Fi), never red; beside a moving photo
 // the badge stays blue, counts only moving items and adds the held mark.
 queue.value={};queue.progress={};backlog=0;services::device_fs::current={};queue.value.total=queue.value.pending=queue.value.videos=3;
 s=syncIndicatorState(false,250);assert(s.direction==kSyncHeldWifi&&s.count==3);
 {auto r=wifiRouting(false);r.route=services::uploads::Route::Phone;queue.value.total=queue.value.pending=4;
  s=syncIndicatorState(r,250);assert(s.direction==1&&s.count==1&&s.heldMark);}
 {auto r=wifiRouting(true);r.videoHold=services::uploads::VideoHold::Charger;queue.value.total=queue.value.pending=3;
  assert(syncIndicatorState(r,250).direction==kSyncHeldCharger);}
}
''')
    subprocess.run(['c++','-std=c++11',str(p/'check.cpp'),'-o',str(p/'check')],check=True)
    subprocess.run([str(p/'check')],check=True)
print('PASS real badge calculation: 30 behind 20 slots, no double counting, file transfers, blocked-only red (offline, all items stalled or failed), blue while other items progress, active animation, 3-digit counts, 1k+ cap, and signed-out no-account state')
