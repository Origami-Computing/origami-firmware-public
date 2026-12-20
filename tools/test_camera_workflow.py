"""Exercise the sole Camera's actual workflow with faultable device adapters."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'src/apps/cine_camera_app.cpp').read_text(encoding='utf8')

def function(signature):
    a = source.index(signature)
    b = source.index('{', a) + 1
    depth = 1
    while depth:
        depth += (source[b] == '{') - (source[b] == '}')
        b += 1
    return source[a:b]

assert not (ROOT / 'src/apps/camera_menu_app.cpp').exists()
assert not (ROOT / 'include/apps/camera_menu_app.h').exists()
for path in ['src/apps/menu_app.cpp', 'src/apps/agent/screen_eyes.cpp',
             'src/apps/tutorial_app.cpp', 'src/tooling/dev_serial_input.cpp']:
    text = (ROOT / path).read_text(encoding='utf8')
    assert 'cine_camera' in text and 'camera_menu' not in text, path

code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "core/cine_controls.h"
#include "core/haptic_catalog.h"
std::string trace;
void advanceShutter();
uint32_t clockMs=0;void delay(unsigned ms){clockMs+=ms;}uint32_t millis(){return clockMs;}uint32_t micros(){return clockMs*1000;}
bool soundOk=true,startOk=true,captureOk=true,queueOk=true,hapticsOn=true,hapticOk=true;
bool inputFeedbackSuppressed=false;
namespace services { namespace vibration {
void suppressInputFeedback(){inputFeedbackSuppressed=true;}
bool hapticsEnabled(){return hapticsOn;}
bool playEffect(const core::haptic::Effect&){trace+="haptic;";return hapticOk;}
}}
struct TFT_eSprite{};
namespace hal {namespace display {
TFT_eSprite& canvas(){static TFT_eSprite c;return c;}
extern bool paintRecorded;void flush(){if(paintRecorded)trace+="flush;";}
} namespace input {
enum class EventType{ButtonB_Press,ButtonB_Release,ButtonB_Tap,ButtonA_Press,ButtonC_Press,Other};
struct InputEvent{EventType type;};bool a=false,b=false,c=false,pendingEvents=false;unsigned serviceCalls=0;
void service(uint32_t){++serviceCalls;}
bool hasPendingEvents(){return pendingEvents;}
bool buttonADown(){return a;}bool buttonBDown(){return b;}bool buttonCDown(){return c;}
}namespace camera{struct CineIspRequest{int color=3;};}}
struct {template<class... T>void printf(const char*,T...){} void println(const char*){} }Serial;
namespace sfx{struct PcmClip{const int* samples;size_t frames;};
const PcmClip kCameraShutter{nullptr,7497},kRecordingStart{nullptr,1},kRecordingStop{nullptr,2};
bool play(const PcmClip&){trace+="photo;";return soundOk;}
bool playAndRelease(const PcmClip& cue,void(*progress)()){
 assert(cue.frames!=7497);assert(trace.size()>=6&&trace.substr(trace.size()-6)=="flush;");
 trace+=cue.frames==1?"start;":"stop;";if(soundOk)for(int i=0;i<8;++i){clockMs+=23;progress();}return soundOk;}}
namespace services {namespace camera {
enum class CaptureResolution{Vga,Hd};
struct VideoRecording{
 enum class State{Saved,Failed};static constexpr unsigned kMaxDurationMs=300000;
 bool active=false,saved=true;unsigned stops=0,closes=0;
 bool busy(){return active;}void stop(){++stops;trace+="stop-request;";}
 void close(){++closes;active=false;trace+="close;";}
 State state(){return saved?State::Saved:State::Failed;}
 struct Stats{unsigned unique=3,maxChunkWriteMs=1,maxQueued=1;};
 Stats captureStats(){return{};}Stats writerStats(){return{};}Stats submissionStats(){return{};}
 unsigned frames(){return 3;}unsigned repeatedFrames(){return 0;}unsigned audioSamples(){return 100;}unsigned dropped(){return 0;}
 const char* path(){return "/clip.avi";}const char* error(){return "";}
};}
namespace photos{struct Target{unsigned sequence=0,capturedAtUnix=0;char path[64]={};};}
namespace gallery_receipt{bool recordOwnerAtCapture(const char* p){trace+=std::string("owner:")+p+";";return true;}}
namespace uploads{bool ensureInit(){return true;}struct Queue{void enqueueVideo(const char*){trace+="queue;";}};Queue& queue(){static Queue q;return q;}}
}
services::camera::VideoRecording recorder;
struct {services::camera::CaptureResolution capture=services::camera::CaptureResolution::Vga;}cameraSettings;
struct Session{
 enum class Preparation{Ready,Pending,Failed};Preparation preparation=Preparation::Ready;
 Preparation prepareOpen(){return preparation;}
 struct Status{bool queued=false;unsigned sequence=5,capturedAtUnix=42;char photoPath[64]="/photo.jpg";const char* message="";}s;
 hal::camera::CineIspRequest captureSettings(){return{};}
 bool beginClip(services::camera::VideoRecording& r,bool hd,bool mic){trace+="acquire;";lastHd=hd;lastMic=mic;r.active=startOk;return startOk;}
 bool lastHd=false,lastMic=false;
 bool capture(void(*feedback)(),bool enqueue){s.queued=false;trace+="expose;";if(!captureOk)return false;feedback();trace+="write;";s.queued=enqueue&&queueOk;return true;}
 const Status& status(){return s;}bool open(void(*)()=nullptr){trace+="open;";return true;}
 bool warmRestoreOk=true;
 bool restoreStillFromClip(hal::camera::CineIspRequest){trace+="warm-restore;";return warmRestoreOk;}
 bool restoreSettings(hal::camera::CineIspRequest){trace+="restore;";return true;}
 bool previewClip(services::camera::VideoRecording&){return false;}
 bool preview(bool(*)(void*)){return false;}void close(){trace+="sensor-close;";}
 bool asyncSaveFailed=false;
 bool pollAsyncSaveFailure(){const bool f=asyncSaveFailed;asyncSaveFailed=false;return f;}
}session;
namespace cine {using Session=::Session;}
enum class View{Menu,Opening,Preview,Error};View current=View::Preview;
bool microphone=true,clipActive=false,stopping=false,transitionPulse=false,tutorialCapture=false;
bool shutterHeld=false,cancelTap=false,restoreAfterClip=false,freshPreview=false;
uint32_t clipStartedAt=0,videoStopReqAt=0,shutterPressedAt=0,feedbackStage=0,feedbackAt=0,lastPreview=0,previewDecodeUs=0;
constexpr uint32_t kIdleReturnMs=60000u;
constexpr uint32_t kVideoHoldMs=450u;
uint32_t lastCameraActivityAt=0,errorShownAt=0;
hal::camera::CineIspRequest clipSettings;core::cine::WheelControl wheel;
services::photos::Target tutorialPhoto;
bool transitionFlushPending=false;
uint32_t transitionAt=0,transitionPaintAt=0,transitionPaintMaxUs=0;
namespace hal{namespace display{bool paintRecorded=true;}}
bool renderingCue=false;
void invalidate(){}void draw(TFT_eSprite&){
 hal::display::paintRecorded=true;
 if(transitionPulse){if(!renderingCue)trace+="white;";else hal::display::paintRecorded=false;renderingCue=true;}
 else if(renderingCue){renderingCue=false;trace+="clear;";}
 else trace+="draw;";
}
void paintOpening(){}
struct NavHandler{static NavHandler& instance(){static NavHandler n;return n;}void pop(){session.close();trace+="pop;";}void popToRoot(){trace+="home;";}};
'''
for sig in ['void advanceShutter()', 'void presentCue(', 'void photoFeedback()', 'void snap()', 'bool finishClip()',
            'bool previewShouldAbort(', 'bool restoreStill(', 'bool beginVideo()', 'void tick(uint32_t)']:
    code += function(sig) + '\n'
code += r'''
void input(hal::input::InputEvent e){if(e.type==hal::input::EventType::ButtonB_Tap)snap();}
'''+function('void shutterInput(')+r'''
void reset(){trace.clear();clockMs=100;current=View::Preview;clipActive=stopping=shutterHeld=cancelTap=tutorialCapture=false;
 inputFeedbackSuppressed=false;errorShownAt=0;videoStopReqAt=0;renderingCue=false;transitionPulse=transitionFlushPending=false;
 session.warmRestoreOk=true;
 recorder={};hal::input::a=hal::input::b=hal::input::c=hal::input::pendingEvents=false;hal::input::serviceCalls=0;startOk=soundOk=captureOk=queueOk=hapticsOn=hapticOk=true;feedbackStage=0;lastCameraActivityAt=clockMs;}
void press(){hal::input::b=true;shutterInput({hal::input::EventType::ButtonB_Press});}
void release(){hal::input::b=false;shutterInput({hal::input::EventType::ButtonB_Release});shutterInput({hal::input::EventType::ButtonB_Tap});}
int main(){
 // previewShouldAbort polls lock-free RAM immediately (no 20 ms throttle) and aborts on queued taps even after release.
 reset();assert(!previewShouldAbort(nullptr)&&hal::input::serviceCalls==1);
 assert(!previewShouldAbort(nullptr)&&hal::input::serviceCalls==2);
 hal::input::pendingEvents=true;assert(previewShouldAbort(nullptr)&&hal::input::serviceCalls==3);
 hal::input::pendingEvents=false;hal::input::b=true;assert(previewShouldAbort(nullptr));
 reset();current=View::Opening;session.preparation=Session::Preparation::Pending;
 tick(0);tick(0);assert(current==View::Opening&&trace.empty());
 session.preparation=Session::Preparation::Ready;tick(0);assert(current==View::Preview&&trace=="open;");
 reset();current=View::Opening;session.preparation=Session::Preparation::Failed;
 tick(0);assert(current==View::Error&&trace=="sensor-close;");session.preparation=Session::Preparation::Ready;
 for(bool audio:{false,true})for(bool hd:{false,true})for(bool sound:{false,true}){
  reset();microphone=audio;soundOk=sound;cameraSettings.capture=hd?services::camera::CaptureResolution::Hd:services::camera::CaptureResolution::Vga;
  press();clockMs+=449;tick(0);assert(!clipActive&&trace.empty());++clockMs;tick(0);
  assert(clipActive&&trace=="white;flush;start;clear;flush;acquire;"&&!session.lastHd&&cameraSettings.capture==services::camera::CaptureResolution::Vga&&session.lastMic==audio);
  release();assert(clipActive&&!recorder.stops);press();release();assert(recorder.stops==1&&stopping);
  recorder.active=false;tick(0);assert(!clipActive);
  assert(trace=="white;flush;start;clear;flush;acquire;haptic;stop-request;draw;flush;close;owner:/clip.avi;queue;white;flush;stop;clear;flush;warm-restore;");
  trace.clear();tick(0);assert(trace.empty());
 }
 // Warm restore failure falls back cleanly to cold open()+restoreSettings().
 reset();session.warmRestoreOk=false;press();clockMs+=450;tick(0);release();press();release();
 recorder.active=false;tick(0);assert(!clipActive&&current==View::Preview);
 assert(trace=="white;flush;start;clear;flush;acquire;haptic;stop-request;draw;flush;close;owner:/clip.avi;queue;white;flush;stop;clear;flush;warm-restore;open;restore;");
 reset();startOk=false;press();clockMs+=450;tick(0);release();assert(!clipActive);
 assert(trace=="white;flush;start;clear;flush;acquire;close;warm-restore;");
 reset();press();hal::input::a=true;clockMs+=450;tick(0);release();assert(trace.empty()&&!clipActive);
 for(bool sound:{false,true})for(bool admitted:{false,true}){
  reset();soundOk=sound;hapticOk=admitted;press();clockMs+=200;release();
  assert(trace=="haptic;white;flush;expose;clear;flush;photo;write;draw;flush;");
  assert(inputFeedbackSuppressed); // No delayed navigator Select after capture.
 }
 reset();hapticsOn=false;press();release();assert(trace=="white;flush;expose;clear;flush;photo;write;draw;flush;");
 reset();queueOk=false;press();release();assert(feedbackStage==8);
 reset();captureOk=false;press();release();assert(trace=="haptic;white;flush;expose;clear;flush;");
 assert(inputFeedbackSuppressed); // Failed captures must not announce success and must clear the flash overlay.
 reset();session.asyncSaveFailed=true;clockMs+=10;tick(0);assert(feedbackStage==6);
 reset();tutorialCapture=true;press();clockMs+=600;tick(0);assert(!clipActive);release();
 assert(trace=="haptic;white;flush;expose;clear;flush;photo;write;sensor-close;pop;");
 assert(tutorialPhoto.sequence==5&&tutorialPhoto.capturedAtUnix==42&&!strcmp(tutorialPhoto.path,"/photo.jpg"));
 reset();assert(beginVideo());recorder.saved=false;recorder.active=false;trace.clear();tick(0);
 assert(trace=="close;warm-restore;"); // Failed recordings do not announce a saved clip.
 reset();clockMs+=59999;tick(0);assert(trace.empty());++clockMs;tick(0);assert(trace=="home;");
 reset();tutorialCapture=true;clockMs+=60000;tick(0);assert(trace=="sensor-close;pop;");
 reset();tutorialCapture=true;current=View::Error;errorShownAt=clockMs;
 clockMs+=2999;tick(0);assert(trace.empty());++clockMs;tick(0);assert(trace=="sensor-close;pop;");
 reset();clockMs+=59000;shutterInput({hal::input::EventType::Other});
 clockMs+=59999;tick(0);assert(trace.empty());++clockMs;tick(0);assert(trace=="home;");
 reset();clockMs+=59000;press();clockMs+=200;release();trace.clear();
 clockMs+=59999;tick(0);assert(trace.empty());++clockMs;tick(0);assert(trace=="home;");
 reset();assert(beginVideo());trace.clear();clockMs+=90000;tick(0);assert(clipActive&&trace.empty());
 recorder.active=false;tick(0);assert(!clipActive);trace.clear();
 clockMs=lastCameraActivityAt+59999;tick(0);assert(trace.empty());++clockMs;tick(0);assert(trace=="home;");
}
'''
with tempfile.TemporaryDirectory(prefix='camera-workflow-') as td:
    p = Path(td)
    (p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined',
                    '-I'+str(ROOT/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)

# Also compile real src/hal/hal_input.cpp under ASan/UBSan to verify hasPendingEvents()
# detects a fast press+release edge from sys_hw_task even after the button is already up.
with tempfile.TemporaryDirectory(prefix='hal-input-pending-') as td:
    p = Path(td)
    (p/'driver').mkdir(); (p/'hal').mkdir()
    (p/'Arduino.h').write_text('#pragma once\n#include <stdint.h>\n#define HIGH 1\n#define INPUT_PULLUP 0\n#define CHANGE 1\n#define IRAM_ATTR\ninline void pinMode(int,int){}\ninline int digitalRead(int){return 1;}\ninline int digitalPinToInterrupt(int x){return x;}\ninline void attachInterrupt(int,void(*)(),int){}\ninline void detachInterrupt(int){}\n')
    (p/'esp_heap_caps.h').write_text('#pragma once\n')
    (p/'Pins.h').write_text('#pragma once\n#define ROTARY_A_PIN -1\n#define ROTARY_B_PIN -1\n')
    (p/'driver/gpio.h').write_text('#pragma once\nusing gpio_num_t=int;\ninline void gpio_reset_pin(int){}\n')
    (p/'hal/hal_encoder_trace.h').write_text('#pragma once\nenum class TraceKind{QueueFull,Queue,Poll,Clear,Suppressed,Edge,Drain,Resync,Start,Menu};\ninline void encoderTrace(TraceKind,unsigned=0,int=0,int=0,int=0,int=0){}\ninline void encoderTraceService(){}\n')
    (p/'hal/hal_io.h').write_text('#pragma once\nnamespace hal{namespace io{inline bool readButtonsSnapshot(bool*,bool*,bool*){return true;}inline bool takeChordAB(){return false;}}}\n')
    (p/'freertos').mkdir()
    (p/'hal_input_test.cpp').write_text(r'''
#define portMUX_TYPE int
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
#include "hal/hal_input.h"
#include <cassert>
#include <deque>
static std::deque<hal::input::HardwareButtonSample> g_edges;
static hal::input::HardwareButtonSample g_snap{true, false, false, false, 0, 100};
static bool readSnap(hal::input::HardwareButtonSample& out) { out = g_snap; return true; }
static bool popEdge(hal::input::HardwareButtonSample& out) {
  if (g_edges.empty()) return false;
  out = g_edges.front(); g_edges.pop_front(); return true;
}
static void flushEdges() { g_edges.clear(); }
int main() {
  using namespace hal::input;
  const HardwareButtonSource src{readSnap, popEdge, flushEdges};
  setHardwareButtonSource(&src);
  // Clear initial wake suppression with idle buttons.
  service(100);
  assert(!hasPendingEvents() && !buttonBDown());
  // Simulate a fast 60 ms B tap captured by sys_hw_task and already released before previewShouldAbort runs.
  g_edges.push_back({true, false, true,  false, 0, 110});
  g_edges.push_back({true, false, false, false, 0, 170});
  g_snap = {true, false, false, false, 0, 180};
  service(180);
  assert(!buttonBDown());            // Physical button is already released!
  assert(hasPendingEvents());        // Yet queued tap events MUST abort preview!
  InputEvent ev{};
  bool sawTap = false;
  while (poll(ev)) { if (ev.type == EventType::ButtonB_Tap) sawTap = true; }
  assert(sawTap && !hasPendingEvents());
  return 0;
}
''')
    # Inject stub portMUX macros via -include so src/hal/hal_input.cpp compiles standalone on host.
    (p/'port_stub.h').write_text('#pragma once\nusing portMUX_TYPE=int;\n#define portMUX_INITIALIZER_UNLOCKED 0\n#define portENTER_CRITICAL(x) ((void)(x))\n#define portEXIT_CRITICAL(x) ((void)(x))\n')
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-include',str(p/'port_stub.h'),
                    '-I'+str(p),'-I'+str(ROOT/'include'),
                    str(ROOT/'src/hal/hal_input.cpp'),str(p/'hal_input_test.cpp'),'-o',str(p/'hal_input_test')],check=True)
    subprocess.run([str(p/'hal_input_test')],check=True)
print('PASS sole Camera: photo/video workflow, real hal::input::hasPendingEvents queued-tap abort, warm/cold clip restore, 450ms video hold, 60s idle return; ASan/UBSan')
