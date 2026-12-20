"""Exercise real status-bar paint caching across canvas/direct-panel targets.

--source-ref REF --expect-stale reproduces the older stale-canvas behavior.
Normal mode requires a repaint after switching destinations, while stable-target
idle frames remain cached. Sensors and pixels are controlled host facades.
"""
import argparse,re,subprocess,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--source-ref');p.add_argument('--expect-stale',action='store_true');args=p.parse_args()
def read(path):return subprocess.check_output(['git','show',args.source_ref+':'+path],cwd=ROOT,text=True) if args.source_ref else (ROOT/path).read_text()
src=read('src/ui/system_status_bar.cpp');header=read('include/ui/system_status_bar.h')
def fn(name):
 m=re.search(r'(?:void|bool) SystemStatusBar::'+name+r'\([^)]*\)\s*\{',src);assert m
 i=m.end();depth=1
 while depth:depth+=(src[i]=='{')-(src[i]=='}');i+=1
 return src[m.start():i]+'\n'
code=r'''
#include "ui/system_status_bar.h"
#include "ui/battery_indicator.h"
#include "ui/rounded_fill.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
class TFT_eSPI {public:int paints=0,lastX=-1,lastW=0;uint16_t pixels=0;uint16_t rows[280*38]={};int width(){return 280;}void fillRect(int x,int y,int w,int h,uint16_t color){assert(y==0&&h==38&&x>=0&&x+w<=280);++paints;pixels=color;lastX=x;lastW=w;for(int r=y;r<y+h;++r)for(int c=x;c<x+w;++c)rows[r*280+c]=uint16_t(color>>8|color<<8);}};
static TFT_eSPI physicalPanel;static int transfers=0,locks=0;static bool allocating=true;
class TFT_eSprite:public TFT_eSPI {bool ready=false;public:TFT_eSprite(TFT_eSPI*){}void* getPointer(){return rows;}bool created(){return ready;}void setColorDepth(int){}void* createSprite(int w,int h){assert(w==280&&h==38);ready=allocating;return ready?this:nullptr;}void pushSprite(int x,int y){assert(locks==1&&x==0&&y==0);++transfers;}void pushSprite(int x,int y,int sx,int sy,int w,int h){assert(locks==1&&x==sx&&y==sy&&h==38&&x+w<=280);++transfers;}};
constexpr int kSystemStatusBarH=38;uint32_t now=1000;uint32_t millis(){return now;}
bool external=true,wifiConnected=true,bleConnected=false;int tier=4;char clockText[8]="10:16";uint8_t percent=95;
namespace hal{namespace power{struct Status{uint8_t battery_percent=95;bool battery_estimated=false;};Status read(){Status p;p.battery_percent=percent;return p;}uint8_t batterySegments(Status){return 4;}bool externalPowerPresent(Status){return external;}bool charging(Status){return true;}}
namespace wifi{bool connected(){return wifiConnected;}}namespace display{void markDirty(int,int){}void markDirtyRect(int,int,int,int){}TFT_eSPI& directTft(){return physicalPanel;}TFT_eSprite& canvas(){static TFT_eSprite c(nullptr);return c;}void beginDirectDraw(){assert(locks++==0);}void endDirectDraw(){assert(--locks==0);}}}
namespace core{namespace time{void formatClockHHMM(char* b,size_t n){snprintf(b,n,"%s",clockText);}}}
namespace services{namespace automation{bool activeAlertUsesRedStatusBar(){return false;}}}
#define UPLOAD_QUEUE_MAX_ITEMS 20
#define UPLOAD_QUEUE_RESERVED_SLOTS 4
#define UPLOAD_QUEUE_CAPACITY (UPLOAD_QUEUE_MAX_ITEMS + UPLOAD_QUEUE_RESERVED_SLOTS)
namespace services{namespace device_fs{struct SyncStatus{enum class Direction:uint8_t{None,Upload,Download};bool active=false,ok=true;uint32_t remaining=0;Direction direction=Direction::None;};SyncStatus syncState;void getSyncStatus(SyncStatus& s){s=syncState;}}}
struct UploadQueue{
 struct Counts{int pending=0,active=0,failed=0,retrying=0,stalled=0,total=0,photos=0,videos=0;};
 struct ItemProgress{bool valid=false;uint32_t sent=0,total=0;};
 Counts state; ItemProgress progress;
 Counts counts()const{return state;}
 ItemProgress itemProgress()const{return progress;}
};
UploadQueue uploadQueue;bool queueReady=false,accountLinkedFlag=true,phoneRelay=false,hotspotUp=false,lowBattery=false;uint32_t photoBacklogPending=0;
namespace services{
 namespace phone_link{enum class Presence:uint8_t{None,Paired,Linked};Presence presence(){return bleConnected?Presence::Linked:Presence::None;}}
 namespace uploads{UploadQueue* readyQueue(){return queueReady?&uploadQueue:nullptr;} bool accountLinked(){return accountLinkedFlag;}
  enum class Route:uint8_t{None,Wifi,Hotspot,Phone};enum class VideoHold:uint8_t{None,Wifi,Charger};
  struct Routing{Route route=Route::None;VideoHold videoHold=VideoHold::None;bool wifi=false;};
  // Mirrors services::uploads::serviceUi (BLE first): the facade publishes, the bar paints.
  Routing routing(){Routing r;r.route=hotspotUp?Route::Hotspot:phoneRelay?Route::Phone:wifiConnected?Route::Wifi:Route::None;r.wifi=wifiConnected;
   r.videoHold=r.route==Route::Hotspot?VideoHold::None:wifiConnected?(lowBattery?VideoHold::Charger:VideoHold::None):VideoHold::Wifi;return r;}}
 namespace photo_upload_backlog{uint32_t pending(const UploadQueue::Counts&){return photoBacklogPending;}}
}
namespace ui{
enum BarPart : uint8_t { WifiPart=1, BatteryPart=2, ClockPart=4, AllParts=7 };
static constexpr uint8_t kSyncProgressNone = 0xFF, kSyncProgressWidth = 31;
static constexpr uint16_t kSyncCountCap = 1000;
static constexpr uint8_t kSyncBlocked = 3, kSyncNoAccount = 4, kSyncHeldWifi = 5, kSyncHeldCharger = 6;
FIELD_BOUNDARIES
uint32_t batteryAnimationTime(){return millis();}
hal::power::Status batteryStatusForPaint(){return hal::power::read();}
int8_t wifiTierRawFromEnv(){return tier;}int8_t wifiTierForPaint(bool,uint32_t,int8_t tier){return tier;}
static int clocks=0,wifis=0,batteries=0;
static uint16_t syncCount=0;
static uint8_t syncDirection=0,syncFrame=0,syncProgress=kSyncProgressNone;static bool syncHeldMark=false,shownHotspot=false;
void drawBarGlyphs(TFT_eSPI&,int,int,uint8_t,uint8_t,bool,bool,bool,const char*,int8_t,bool,uint8_t,bool hotspot,bool,uint16_t count,uint8_t direction,uint8_t frame,uint8_t progress,bool heldMark,uint16_t,bool=false,uint8_t parts=AllParts){
 if(parts&ClockPart)++clocks;if(parts&WifiPart)++wifis;if(parts&BatteryPart)++batteries;
 if(parts&WifiPart){syncCount=count;syncDirection=direction;syncFrame=frame;syncProgress=progress;syncHeldMark=heldMark;shownHotspot=hotspot;}
}
'''
boundaries=re.search(r'static constexpr int kSyncFieldRight = \d+, kBatteryFieldLeft = \d+;',src)
code=code.replace('FIELD_BOUNDARIES',boundaries.group(0) if boundaries else '')
if args.source_ref:
 code=code.replace('bool,uint8_t,bool hotspot,bool,uint16_t count,uint8_t direction,uint8_t frame,uint8_t progress,bool heldMark,uint16_t','bool,bool,bool,uint16_t')
 code=code.replace(' if(parts&WifiPart){syncCount=count;syncDirection=direction;syncFrame=frame;syncProgress=progress;syncHeldMark=heldMark;shownHotspot=hotspot;}','')
 code=code.replace('namespace wifi{bool connected(){return wifiConnected;}}','namespace wifi{bool connected(){return wifiConnected;}}namespace ble{bool clientConnected(){return bleConnected;}}')
code+=fn('invalidate')+fn('setBackgroundColor')
if not args.source_ref: code+=src[src.index('struct SyncIndicatorState'):src.index('bool SystemStatusBar::paint')]
code+=fn('paint')+(src[src.index('static TFT_eSprite* retainedStrip()'):src.index('void SystemStatusBar::paintFaded')]+fn('paintFaded')+fn('paintDirect') if not args.source_ref else '')+'}\n'
code+=r'''
int main(){
 for(uint16_t alert:{uint16_t(0xf800),uint16_t(0x1234)}){
  ui::SystemStatusBar bar;TFT_eSPI canvas,panel;
  bar.paint(canvas);assert(canvas.pixels==0xffff&&canvas.paints==1);
  bar.paint(canvas);assert(canvas.paints==1); // Idle remains cheap.
  bar.setBackgroundColor(alert);bar.paint(canvas);assert(canvas.pixels==alert);
  bar.setBackgroundColor(0xffff);bar.invalidate();bar.paint(panel);
  assert(panel.pixels==0xffff&&panel.paints==1);
  bar.paint(panel);assert(panel.paints==1);
  bar.paint(canvas);
'''
code+='assert(canvas.pixels==alert&&canvas.paints==2);\n' if args.expect_stale else 'assert(canvas.pixels==0xffff&&canvas.paints==3);\n'
if not args.expect_stale:code+='bar.paint(canvas);assert(canvas.paints==3);bar.paint(panel);assert(panel.paints==2);bar.invalidate();bar.paint(panel);assert(panel.paints==3);\n'
code+='}\n'
if not args.source_ref:
 code+=r'''ui::SystemStatusBar direct;
 allocating=false;direct.paintDirect();assert(transfers==0); // No partial clear on allocation failure.
 allocating=true;direct.paintDirect();assert(transfers==1);
 direct.paintDirect();assert(transfers==1); // Cached strip makes no bus transfer.
 direct.invalidate();direct.paintDirect();assert(transfers==2);
 direct.setBackgroundColor(0x1234);direct.paintDirect();assert(transfers==3);
 const int oldClocks=ui::clocks,oldWifi=ui::wifis,oldBattery=ui::batteries;
 now+=300;direct.paintDirect();assert(transfers==4);
 assert(ui::clocks==oldClocks&&ui::wifis==oldWifi&&ui::batteries==oldBattery+1); // Charging animation remains live.
 // Hold time fixed while the bolt breathes. No Wi-Fi/clock repaint for 10 seconds.
 const int stableClock=ui::clocks,stableWifi=ui::wifis;
 for(int i=0;i<167;++i){now+=60;direct.paintDirect();}
 assert(ui::clocks==stableClock&&ui::wifis==stableWifi);
 strcpy(clockText,"10:17");direct.paintDirect();assert(ui::clocks==stableClock+1);
 int b=ui::batteries;percent=70;direct.paintDirect();assert(ui::batteries==b+1&&ui::clocks==stableClock+1);
 external=false;direct.paintDirect();b=ui::batteries;
 for(int i=0;i<100;++i){now+=60;direct.paintDirect();}assert(ui::batteries==b);
 wifiConnected=false;direct.paintDirect();assert(ui::wifis==stableWifi+1&&ui::clocks==stableClock+1);
 bleConnected=true;direct.paintDirect();assert(ui::wifis==stableWifi+2);
 percent=5;direct.paintDirect();b=ui::batteries;now+=600;direct.paintDirect();assert(ui::batteries==b+1&&ui::clocks==stableClock+1);
 direct.invalidate();direct.paintDirect();assert(ui::clocks==stableClock+2); // Restored background needs glyphs.
 assert(physicalPanel.paints==0&&locks==0); // All clears happen off-panel.
 // Fading blends the whole off-panel bar over the view's strip, every frame,
 // and leaves the framebuffer's own cached state needing a complete repaint.
 {ui::SystemStatusBar fade;TFT_eSprite& canvas=hal::display::canvas();fade.setBackgroundColor(0xffff);
  const auto swapped=[](uint16_t v){return uint16_t(v>>8|v<<8);};
  canvas.fillRect(0,0,280,38,0x1234);canvas.paints=0;
  fade.paintFaded(canvas,128);assert(canvas.paints==0);
  for(uint16_t v:canvas.rows)assert(v==swapped(ui::rounded_fill::blend(0xffff,0x1234,128)));
  canvas.fillRect(0,0,280,38,0x0000);fade.paintFaded(canvas,64);
  for(uint16_t v:canvas.rows)assert(v==swapped(ui::rounded_fill::blend(0xffff,0x0000,64)));
  TFT_eSPI other;other.fillRect(0,0,280,38,0x0000);fade.paintFaded(other,64);assert(other.rows[0]==0); // Framebuffer only.
  canvas.paints=0;fade.paint(canvas);assert(canvas.paints==1&&canvas.pixels==0xffff);}
 ui::SystemStatusBar syncBar;TFT_eSPI syncCanvas;wifiConnected=true;queueReady=true;accountLinkedFlag=true;
 auto setQueue=[&](int pending,int active,int stalled,int failed){
  uploadQueue.state={};
  uploadQueue.state.pending=pending;uploadQueue.state.active=active;
  uploadQueue.state.stalled=stalled;uploadQueue.state.failed=failed;
  uploadQueue.state.total=pending+active+failed;
 };
 services::device_fs::syncState.remaining=2;services::device_fs::syncState.active=true;
 services::device_fs::syncState.direction=services::device_fs::SyncStatus::Direction::Upload;
 setQueue(1,0,0,0);syncBar.paint(syncCanvas);
 assert(ui::syncCount==3&&ui::syncDirection==1);
 const int syncPaints=ui::wifis;now+=100;syncBar.paint(syncCanvas);
 assert(ui::wifis==syncPaints+1&&ui::syncFrame!=0);
 services::device_fs::syncState.direction=services::device_fs::SyncStatus::Direction::Download;
 syncBar.paint(syncCanvas);assert(ui::syncCount==3&&ui::syncDirection==2);
 services::device_fs::syncState.remaining=0;services::device_fs::syncState.active=false;setQueue(0,0,0,0);
 syncBar.paint(syncCanvas);assert(ui::syncCount==0&&ui::syncDirection==0);
 services::device_fs::syncState.remaining=2;services::device_fs::syncState.ok=false;
 syncBar.paint(syncCanvas);assert(ui::syncCount==2&&ui::syncDirection==3);
 services::device_fs::syncState.ok=true;wifiConnected=false;
 syncBar.paint(syncCanvas);assert(ui::syncCount==2&&ui::syncDirection==3);
 wifiConnected=true;services::device_fs::syncState.remaining=0;setQueue(2,0,0,0);
 syncBar.paint(syncCanvas);assert(ui::syncCount==2&&ui::syncDirection==1&&ui::syncFrame==15);
 setQueue(2,1,0,0);syncBar.paint(syncCanvas);
 assert(ui::syncCount==3&&ui::syncDirection==1);
 // All pending items stalled with none active -> blocked (red badge, no arrow).
 setQueue(2,0,2,0);syncBar.paint(syncCanvas);
 assert(ui::syncCount==2&&ui::syncDirection==3&&ui::syncFrame==0);
 // Failed item alongside active item still advances -> stays blue upload.
 setQueue(2,1,0,1);syncBar.paint(syncCanvas);
 assert(ui::syncCount==4&&ui::syncDirection==1);
 // Only failed items remaining -> blocked.
 setQueue(0,0,0,1);syncBar.paint(syncCanvas);
 assert(ui::syncCount==1&&ui::syncDirection==3);
 // Signed out -> no-account badge, count 0.
 accountLinkedFlag=false;syncBar.paint(syncCanvas);
 assert(ui::syncCount==0&&ui::syncDirection==4);
 accountLinkedFlag=true;setQueue(0,0,0,0);wifiConnected=false;syncBar.paint(syncCanvas);
 assert(ui::syncCount==0&&ui::syncDirection==0);
 // Route rule: a linked phone relay carries photos/voice, so Wi-Fi off is not red.
 setQueue(4,0,0,0);syncBar.paint(syncCanvas);assert(ui::syncCount==4&&ui::syncDirection==3);
 phoneRelay=true;syncBar.paint(syncCanvas);assert(ui::syncCount==4&&ui::syncDirection==1&&!ui::syncHeldMark);
 // Only videos remain without Wi-Fi: grey held cloud (camcorder), never red.
 setQueue(2,0,0,0);uploadQueue.state.videos=2;syncBar.paint(syncCanvas);
 assert(ui::syncCount==2&&ui::syncDirection==ui::kSyncHeldWifi);
 phoneRelay=false;syncBar.paint(syncCanvas);assert(ui::syncCount==2&&ui::syncDirection==ui::kSyncHeldWifi);
 // Photos with no route beside held videos: red, counting everything stuck.
 setQueue(5,0,0,0);uploadQueue.state.videos=2;syncBar.paint(syncCanvas);assert(ui::syncCount==5&&ui::syncDirection==3);
 // Mixed: photos move via the phone, videos held -> blue count of moving + held mark.
 phoneRelay=true;syncBar.paint(syncCanvas);assert(ui::syncCount==3&&ui::syncDirection==1&&ui::syncHeldMark);
 // On Wi-Fi everything moves.
 wifiConnected=true;syncBar.paint(syncCanvas);assert(ui::syncCount==5&&ui::syncDirection==1&&!ui::syncHeldMark);
 // Low on battery: videos wait for a charger (bolt); alone they are grey.
 lowBattery=true;syncBar.paint(syncCanvas);assert(ui::syncCount==3&&ui::syncHeldMark);
 setQueue(2,0,0,0);uploadQueue.state.videos=2;syncBar.paint(syncCanvas);
 assert(ui::syncCount==2&&ui::syncDirection==ui::kSyncHeldCharger);
 // A relaying phone claims photos that failed on Wi-Fi before: not red.
 setQueue(3,0,1,0);uploadQueue.state.videos=2;syncBar.paint(syncCanvas);assert(ui::syncDirection==1&&ui::syncCount==1&&ui::syncHeldMark);
 // Without the phone, held videos beside only stalled photos: red for the photos.
 phoneRelay=false;syncBar.paint(syncCanvas);assert(ui::syncDirection==3&&ui::syncCount==3);
 lowBattery=false;
 // Device case: relaying phone preferred while Wi-Fi is up. Web-file sync (Wi-Fi
 // only) and photos that failed on Wi-Fi still advance, so the capsule stays blue.
 phoneRelay=true;setQueue(0,0,0,0);services::device_fs::syncState.remaining=4;services::device_fs::syncState.active=false;
 services::device_fs::syncState.direction=services::device_fs::SyncStatus::Direction::Upload;
 syncBar.paint(syncCanvas);assert(ui::syncCount==4&&ui::syncDirection==1);
 setQueue(20,0,20,0);syncBar.paint(syncCanvas);assert(ui::syncCount==24&&ui::syncDirection==1);
 services::device_fs::syncState.remaining=0;phoneRelay=false;
 // Hotspot session: the Wi-Fi slot shows the hotspot mask; videos are not held.
 wifiConnected=false;hotspotUp=true;setQueue(2,0,0,0);uploadQueue.state.videos=2;const int hotspotPaints=ui::wifis;
 syncBar.paint(syncCanvas);assert(ui::shownHotspot&&ui::wifis==hotspotPaints+1&&ui::syncDirection==1);
 hotspotUp=false;phoneRelay=false;wifiConnected=true;setQueue(0,0,0,0);syncBar.paint(syncCanvas);assert(!ui::shownHotspot);
 // Field boundaries: a clock-only repaint clears [108,186) and never the sync
 // field, whose two-digit capsules and held mark reach x=106; sync repaints stop at 108.
 setQueue(12,0,0,0);syncBar.paint(syncCanvas);assert(syncCanvas.lastX==0&&syncCanvas.lastW==108);
 strcpy(clockText,"10:18");const int clockPaints=ui::clocks,wifiPaints=ui::wifis;syncBar.paint(syncCanvas);
 assert(ui::clocks==clockPaints+1&&ui::wifis==wifiPaints&&syncCanvas.lastX==108&&syncCanvas.lastW==78);
 percent=40;syncBar.paint(syncCanvas);assert(syncCanvas.lastX==186&&syncCanvas.lastW==94);
 '''
code+='puts("'+('REPRODUCED stale canvas after direct-panel paint' if args.expect_stale else 'PASS destination changes repaint; same-target idle cached; explicit invalidation repaints')+'");}\n'
with tempfile.TemporaryDirectory() as d:
 p=Path(d);(p/'ui').mkdir();(p/'ui/system_status_bar.h').write_text(header);(p/'test.cpp').write_text(code)
 subprocess.run(['c++','-std=c++11','-fsanitize=address,undefined','-I'+str(p),'-I'+str(ROOT/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
