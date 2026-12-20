"""Exercise the actual upload tick's SD/HTTP admission and release ordering."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
source=(root/'src/services/uploads.cpp').read_text()
start=source.index('void tick() {');end=source.index('{',start)+1;depth=1
while depth:
    depth+=(source[end]=='{')-(source[end]=='}');end+=1
code=r'''
#include <cassert>
#include <cstdint>
int cleans=0,failedPasses=0;
bool peer=false,held=false,audio=false,active=false,work=false,waiter=false,contended=false;
int ticks=0,scans=0,attempts=0,moves=0;bool moving=false;uint32_t now_ms=0;uint32_t millis(){return now_ms;}
struct UploadQueue {void cleanVideoRecords(uint32_t){assert(held&&!peer&&!active);++cleans;}void tick(){assert(!held);++ticks;if(work)active=true;}bool workerRunning(){return active;}};
namespace services {
namespace background_network {
bool audioPriorityActive(){return audio;}
struct PeriodicWork {
 bool own=false;
 static bool waiterPending(){return waiter;}
 bool tryEnter(bool install,bool network){assert(!install&&!network);++attempts;if(peer)return false;assert(!held);return own=held=true;}
 ~PeriodicWork(){if(own)held=false;}
 static bool takeContention(){bool c=contended;contended=false;return c;}
};
}
namespace gallery_receipt {bool moveOlderReceipts(uint32_t){assert(held&&!peer&&!active);++moves;return moving;}}
namespace media_upload_index {void tick(UploadQueue&){assert(held&&!peer&&!active);++scans;work=true;}}
namespace photo_upload_backlog {void tick(UploadQueue&){assert(held&&!peer&&!active);++scans;}}
namespace failed_media {void tick(UploadQueue&){assert(held&&!peer&&!active);++failedPasses;}}
namespace uploads {
bool s_inited=true,linked=true;UploadQueue s_queue;bool accountLinked(){return linked;}
'''+source[start:end]+r'''
}}
int main(){
 using services::uploads::tick;
 peer=true;tick();assert(scans==0&&attempts==1&&ticks==2&&!held&&!active);
 peer=false;tick();assert(scans==2&&attempts==2&&ticks==4&&!held&&active&&cleans==1&&failedPasses==1);
 tick();assert(scans==2&&attempts==2&&ticks==5); // Active upload excludes discovery.
 active=false;work=false;audio=true;tick();assert(ticks==5);
 audio=false;services::uploads::s_inited=false;tick();assert(ticks==5);
 // Signed out: no discovery scan, no index refill, no worker start, no admission.
 services::uploads::s_inited=true;services::uploads::linked=false;
 const int s=scans,a=attempts,c=cleans;
 for(int i=0;i<3;++i)tick();
 assert(scans==s&&attempts==a&&ticks==5&&cleans==c&&failedPasses==c&&!held);
 services::uploads::linked=true;tick();assert(ticks==7&&scans==s+2);
 // net_poll waiting for the slot: discovery skips its turn without trying.
 active=false;work=false;waiter=true;{const int s2=scans,a2=attempts;tick();assert(scans==s2&&attempts==a2&&!held);}
 waiter=false;{const int s2=scans;tick();assert(scans==s2+2);}
 // A peer waited during a scan: discovery stands aside for 1.5 s, then resumes.
 active=false;work=false;contended=true;const int before=scans;tick();assert(scans==before+2);
 active=false;work=false;const int a2=attempts;now_ms+=1000;tick();assert(scans==before+2&&attempts==a2&&!held);
 active=false;work=false;now_ms+=500;tick();assert(scans==before+4&&attempts==a2+1);
 // Older receipts are still being moved: scans for unsent media wait their turn, but
 // leftover video records are cleared, or a full table would keep new videos waiting.
 moving=true;active=false;work=false;now_ms+=5000;{const int s2=scans,m2=moves,c2=cleans,f2=failedPasses;tick();assert(scans==s2&&cleans==c2+1&&failedPasses==f2&&moves==m2+1&&!held);}
 moving=false;{const int s2=scans;tick();assert(scans==s2+2);}
}
'''
with tempfile.TemporaryDirectory() as tmp:
    p=Path(tmp);(p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-UNDEBUG',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS discovery: HTTP exclusion, local-work admission, release before upload, active-worker/audio/uninitialized guards, nothing at all while signed out, and a 1.5 s back-off after a peer waited')
