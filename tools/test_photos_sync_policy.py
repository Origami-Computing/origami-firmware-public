"""Real Photos lifecycle/cover/runtime policy from src/apps/photos_app.cpp."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1];source=(root/'src/apps/photos_app.cpp').read_text()
def function(name):
 start=source.index(name);brace=source.index('{',start);depth=1;end=brace+1
 while depth:
  depth += (source[end]=='{')-(source[end]=='}');end+=1
 return source[start:end]
with tempfile.TemporaryDirectory() as temp:
 p=Path(temp)
 code=r'''
#include <cassert>
#include <cstring>
#include "apps/photos_flow.h"
#include "core/health_policy.h"
namespace flow = apps::photos::flow;
static flow::Model s_m;
static int s_thumbnailIndex=0,closed=0,cleared=0,saved=0,previewClosed=0;
static bool s_loaderPainted=true,s_browsePending=false;
static uint32_t s_noticeUntil=123;
static char s_resumePath[272]={};
struct Preview {void close(){++previewClosed;}} s_preview;
struct File {const char* path="/videos/fixture.avi";};
struct Library {File file;const File& operator[](int){return file;}void close(){++closed;}} s_library;
struct Thumbnail {void clear(){++cleared;}} s_thumbnail;
static const File& current(){return s_library[s_m.index];}
static void saveCards(){++saved;}
#if !defined(__APPLE__) && !defined(__FreeBSD__)
static size_t strlcpy(char* out,const char* in,size_t n){if(n){std::strncpy(out,in,n-1);out[n-1]=0;}return std::strlen(in);}
#endif
'''
 for name in ['static void closeGallery(bool save)', 'static void exitApp()', 'static void coverGallery()', 'static core::health::RuntimePolicy runtimePolicy()']:
  code+=function(name)+'\n'
 code+=r'''
int main(){
 flow::loaded(s_m, 1, 0);
 auto policy=runtimePolicy();
 assert(policy.allowIdleReturn && !policy.reportActivity && policy.allowBackgroundUploads && policy.allowPowerSleep);
 s_browsePending=true;
 policy=runtimePolicy();
 assert(policy.allowIdleReturn && policy.reportActivity && policy.allowBackgroundUploads && policy.allowPowerSleep);
 coverGallery();
 policy=runtimePolicy();
 assert(policy.allowIdleReturn && !policy.reportActivity);
 assert(closed==1 && cleared==1 && previewClosed==1 && saved==0);
 assert(s_m.count==0 && !s_m.viewing() && s_thumbnailIndex==-1 && !s_loaderPainted && s_noticeUntil==0);
 assert(!std::strcmp(s_resumePath,"/videos/fixture.avi"));
 flow::loaded(s_m, 2, 0);
 s_browsePending=true;
 exitApp();
 policy=runtimePolicy();
 assert(policy.allowIdleReturn && !policy.reportActivity);
 assert(closed==2 && cleared==2 && previewClosed==2 && saved==1 && s_m.count==0);
}
'''
 (p/'test.cpp').write_text(code)
 subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(root/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('PASS actual Photos policy: browse activity reporting, background uploads/sleep allowed, cover preserves resume path without saving cards, exit saves cards and releases resources')
