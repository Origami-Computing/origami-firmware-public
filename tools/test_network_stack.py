"""Compile the actual HAL to test retained stack handoff and idle quarantine.

The controlled scheduler models cleanup ordering, including an idle iteration
preempted AFTER its cleanup. The device suite validates actual IDF scheduling.
"""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
    t=Path(directory)
    def write(path,text):
        p=t/path;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(text)
    write('freertos/FreeRTOS.h', '''#pragma once
#include <stdint.h>
using BaseType_t=int;using UBaseType_t=unsigned;using StackType_t=uint8_t;
using TaskFunction_t=void(*)(void*);using TaskHandle_t=void*;struct StaticTask_t{int value;};
#define pdPASS 1
#define pdFAIL 0
''')
    write('freertos/task.h', '''#pragma once
#include "freertos/FreeRTOS.h"
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t,const char*,uint32_t,void*,UBaseType_t,TaskHandle_t*,BaseType_t);
TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t,const char*,uint32_t,void*,UBaseType_t,StackType_t*,StaticTask_t*,BaseType_t);
unsigned uxTaskGetStackHighWaterMark(TaskHandle_t);void vTaskDelete(TaskHandle_t);
''')
    write('Arduino.h', '''#pragma once
struct Logger{template<class...A>void printf(const char*,A...) {}};extern Logger Serial;
''')
    write('esp_heap_caps.h', '''#pragma once
#include <stddef.h>
#define MALLOC_CAP_INTERNAL 1
inline size_t heap_caps_get_free_size(int){return 38000;}
inline size_t heap_caps_get_largest_free_block(int){return 3060;}
''')
    write('esp_freertos_hooks.h', '''#pragma once
#define ESP_OK 0
int esp_register_freertos_idle_hook_for_cpu(bool(*)(),unsigned);
''')
    write('test.cpp', r'''
#include "hal/hal_tasks.h"
#include "Arduino.h"
#include <cassert>
#include <cstdio>
#include <cstring>
Logger Serial;
bool (*core0Hook)()=nullptr;bool registerFails=true,createFails=false;
bool audioPendingCleanup=false, camPendingCleanup=false;
unsigned staticCalls=0,dynamicCalls=0;
StackType_t* audioStack=nullptr;StaticTask_t* audioTcb=nullptr;
StackType_t* camStack=nullptr;StaticTask_t* camTcb=nullptr;
int esp_register_freertos_idle_hook_for_cpu(bool(*fn)(),unsigned core){
 assert(core==0);if(registerFails)return -1;core0Hook=fn;return 0;
}
TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t,const char* name,uint32_t bytes,void*,UBaseType_t priority,StackType_t* stack,StaticTask_t* tcb,BaseType_t core){
 ++staticCalls;assert(core==0);
 if(!strcmp(name,"video_capture")){
  assert(!camPendingCleanup && bytes==4096 && priority==2);
  if(!camStack){camStack=stack;camTcb=tcb;}
  assert(stack==camStack&&tcb==camTcb);
  return createFails?nullptr:tcb;
 }
 assert(!audioPendingCleanup && bytes==6144 && priority==5);
 if(!audioStack){audioStack=stack;audioTcb=tcb;}
 assert(stack==audioStack&&tcb==audioTcb);
 return createFails?nullptr:tcb;
}
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t,const char*,uint32_t,void*,UBaseType_t,TaskHandle_t* h,BaseType_t){
 ++dynamicCalls;
 if(createFails)return pdFAIL;
 static int dummy;if(h)*h=&dummy;
 return pdPASS;
}
unsigned uxTaskGetStackHighWaterMark(TaskHandle_t){return 3000;}
bool deletingCam=false;
void vTaskDelete(TaskHandle_t task){
 assert(!task);
 if(deletingCam){assert(!camPendingCleanup);camPendingCleanup=true;}
 else {assert(!audioPendingCleanup);audioPendingCleanup=true;}
}
void entry(void*){}
int main(){using namespace hal::tasks;
 // Verify 6-actor static .bss registry entries (exact 46 KiB total):
 assert(!strcmp(spec(Id::Ui).name,"ui_task") && spec(Id::Ui).core==CORE_UI && spec(Id::Ui).priority==PRIO_REALTIME && spec(Id::Ui).stackBytes==12288);
 assert(!strcmp(spec(Id::Net).name,"net_task") && spec(Id::Net).core==CORE_SVC && spec(Id::Net).priority==PRIO_NETWORK && spec(Id::Net).stackBytes==14336);
 assert(!strcmp(spec(Id::Storage).name,"storage_task") && spec(Id::Storage).core==CORE_SVC && spec(Id::Storage).priority==PRIO_SERVICE && spec(Id::Storage).stackBytes==6144);
 assert(!strcmp(spec(Id::SysHw).name,"sys_hw_task") && spec(Id::SysHw).core==CORE_UI && spec(Id::SysHw).priority==PRIO_HARDWARE && spec(Id::SysHw).priority>spec(Id::Ui).priority && spec(Id::SysHw).stackBytes==4096);
 assert(spec(Id::Mp3Play).stackBytes==6144 && spec(Id::WavPlay).stackBytes==6144 && spec(Id::VideoMic).stackBytes==6144);
 assert(spec(Id::VideoCapture).stackBytes==4096);
 static int uiDummy, netDummy;
 registerBootHandle(Id::Ui, &uiDummy);
 registerBootHandle(Id::Net, &netDummy);

 // Remaining dynamic workers (VideoWrite, VideoRead, VideoPreview) allocate dynamically.
 assert(spawn(Id::VideoWrite,entry));
 assert(spawn(Id::VideoRead,entry));
 assert(spawn(Id::VideoPreview,entry));
 assert(dynamicCalls==3 && staticCalls==0);

 // F01: OtaDownload (12K), QrScan (8K) & GgWave (4K) share static s_transientHeavySlot:
 assert(!spawn(Id::OtaDownload,entry)); // Hook failure rolls back ownership.
 assert(!spawn(Id::QrScan,entry));
 assert(!spawn(Id::GgWave,entry));

 // Static audio_rt (6 KiB .bss: Mp3Play/WavPlay/VideoMic) + cam_cap (4 KiB .bss: VideoCapture):
 assert(!spawn(Id::Mp3Play,entry)); // Hook failure rolls back ownership.
 registerFails=false;createFails=true;assert(!spawn(Id::WavPlay,entry));
 createFails=false;assert(spawn(Id::Mp3Play,entry));assert(core0Hook);
 assert(!spawn(Id::WavPlay,entry)&&!spawn(Id::Mp3Play,entry)&&!spawn(Id::VideoMic,entry));
 // cam_cap slot is independent of audio_rt and can run concurrently!
 assert(spawn(Id::VideoCapture,entry));
 assert(!spawn(Id::VideoCapture,entry));
 assert(camStack!=audioStack);

 // Verify 2-idle-pass quarantine for cam_cap independently:
 deletingCam=true;deleteCurrent(Id::VideoCapture);assert(camPendingCleanup);
 core0Hook();assert(!spawn(Id::VideoCapture,entry));
 camPendingCleanup=false;core0Hook();assert(spawn(Id::VideoCapture,entry));
 deletingCam=true;deleteCurrent(Id::VideoCapture);core0Hook();camPendingCleanup=false;core0Hook();
 deletingCam=false;

 // Verify 2-idle-pass quarantine across Mp3Play / WavPlay / VideoMic on audio_rt:
 deleteCurrent(Id::Mp3Play);assert(audioPendingCleanup);
 core0Hook();assert(!spawn(Id::WavPlay,entry)&&!spawn(Id::VideoMic,entry));
 audioPendingCleanup=false;core0Hook();assert(spawn(Id::VideoMic,entry));
 const Id audioIds[3]={Id::Mp3Play,Id::WavPlay,Id::VideoMic};
 deleteCurrent(Id::VideoMic);core0Hook();audioPendingCleanup=false;core0Hook();
 for(unsigned i=0;i<999;++i){
  const Id id=audioIds[i%3];
  assert(spawn(id,entry));
  assert(!spawn(audioIds[(i+1)%3],entry));
  deleteCurrent(id);
  core0Hook();assert(!spawn(id,entry));
  audioPendingCleanup=false;core0Hook();
 }
 assert(dynamicCalls==3);

 // Verify lightweight UiLoopStats tracking:
 recordUiLoopUs(8000, 100);
 recordUiLoopUs(12000, 110);
 recordUiLoopUs(21000, 1120);
 auto st=uiLoopStats();
 assert(st.iterations==3 && st.peakUs==21000 && st.overBudgetCount==1 && st.hz>0);
 resetUiLoopPeak();
 st=uiLoopStats();
 assert(st.peakUs==0 && st.overBudgetCount==0);
 puts("PASS 6-actor static .bss registry (46 KiB), audio_rt/cam_cap quarantine handoffs, and UI loop stats");
}
''')
    subprocess.run(['c++','-std=c++14','-fsanitize=address,undefined','-g','-I'+str(t),'-I'+str(ROOT/'include'),str(t/'test.cpp'),str(ROOT/'src/hal/hal_tasks.cpp'),'-o',str(t/'test')],check=True)
    subprocess.run([str(t/'test')],check=True)
