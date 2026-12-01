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
bool peer=false,held=false,audio=false,active=false,work=false;
int ticks=0,scans=0,attempts=0;
struct UploadQueue {void tick(){assert(!held);++ticks;if(work)active=true;}bool workerRunning(){return active;}};
namespace services {
namespace background_network {
bool audioPriorityActive(){return audio;}
struct PeriodicWork {
 bool own=false;
 bool tryEnter(bool install,bool network){assert(!install&&!network);++attempts;if(peer)return false;assert(!held);return own=held=true;}
 ~PeriodicWork(){if(own)held=false;}
};
}
namespace media_upload_index {void tick(UploadQueue&){assert(held&&!peer&&!active);++scans;work=true;}}
namespace photo_upload_backlog {void tick(UploadQueue&){assert(held&&!peer&&!active);++scans;}}
namespace uploads {
bool s_inited=true;UploadQueue s_queue;
'''+source[start:end]+r'''
}}
int main(){
 using services::uploads::tick;
 peer=true;tick();assert(scans==0&&attempts==1&&ticks==2&&!held&&!active);
 peer=false;tick();assert(scans==2&&attempts==2&&ticks==4&&!held&&active);
 tick();assert(scans==2&&attempts==2&&ticks==5); // Active upload excludes discovery.
 active=false;work=false;audio=true;tick();assert(ticks==5);
 audio=false;services::uploads::s_inited=false;tick();assert(ticks==5);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    p=Path(tmp);(p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-UNDEBUG',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS discovery: HTTP exclusion, local-work admission, release before upload, active-worker/audio/uninitialized guards')
