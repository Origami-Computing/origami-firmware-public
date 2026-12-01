"""Execute the pinned camera task adapter: scoped stack repair, exact forwarding."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
 p=Path(tmp);(p/'hal').mkdir()
 (p/'hal/hal_tasks.h').write_text('''#pragma once
#include <cstdint>
using BaseType_t=int;using UBaseType_t=unsigned;using TaskFunction_t=void(*)(void*);using TaskHandle_t=void*;
namespace hal {namespace tasks {constexpr uint32_t CAMERA_DRIVER_STACK_BYTES=4096;}}
''')
 (p/'esp_arduino_version.h').write_text('#define ESP_ARDUINO_VERSION_VAL(a,b,c) ((a)*10000+(b)*100+(c))\n#define ESP_ARDUINO_VERSION 20017\n')
 (p/'main.cpp').write_text(r'''
#include "hal/hal_tasks.h"
#include <cassert>
#include <cstring>
void task(void*){};unsigned expected=0,calls=0;int result=1;TaskHandle_t slot=nullptr;int context=42;
extern "C" BaseType_t __real_xTaskCreatePinnedToCore(TaskFunction_t entry,const char*,uint32_t bytes,void* arg,UBaseType_t priority,TaskHandle_t* handle,BaseType_t core){
 ++calls;assert(entry==task&&bytes==expected&&arg==&context&&priority==23&&handle==&slot&&core==0);return result;
}
extern "C" BaseType_t __wrap_xTaskCreatePinnedToCore(TaskFunction_t,const char*,uint32_t,void*,UBaseType_t,TaskHandle_t*,BaseType_t);
void check(const char* name,unsigned bytes,unsigned adjusted){expected=adjusted;unsigned before=calls;assert(__wrap_xTaskCreatePinnedToCore(task,name,bytes,&context,23,&slot,0)==result);assert(calls==before+1);}
int main(){check("cam_task",2048,4096);result=0;check("cam_task",2048,4096);result=1;check("cam_task",8192,8192);check("uploadq",2048,2048);check(nullptr,2048,2048);check("cam_task_other",2048,2048);}
''')
 binary=p/'test'
 subprocess.run(['c++','-std=c++17','-UNDEBUG','-I'+tmp,str(root/'src/hal/camera_task_compat.cpp'),str(p/'main.cpp'),'-o',str(binary)],check=True)
 subprocess.run([str(binary)],check=True)
print('PASS camera SDK stack adapter: exact task/depth match, non-camera isolation, forwarded arguments and allocation failure')
