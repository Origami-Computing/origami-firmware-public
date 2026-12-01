#include "hal/hal_tasks.h"
#include <esp_arduino_version.h>
#include <cstring>

// Arduino 2.0.17 bundles a camera worker with 2048 stack bytes. Its error-log
// path reaches SDK diagnostics/newlib vfprintf and has tripped the stack canary.
// Keep the repair in source, not the installed SDK cache. ESP-IDF stack depth
// is bytes. Revalidate the task name/default depth on any framework upgrade.
static_assert(ESP_ARDUINO_VERSION == ESP_ARDUINO_VERSION_VAL(2,0,17),
              "Revalidate pinned camera task stack adapter");
extern "C" BaseType_t __real_xTaskCreatePinnedToCore(TaskFunction_t,const char*,
    uint32_t,void*,UBaseType_t,TaskHandle_t*,BaseType_t);
extern "C" BaseType_t __wrap_xTaskCreatePinnedToCore(TaskFunction_t entry,const char* name,
    uint32_t bytes,void* argument,UBaseType_t priority,TaskHandle_t* handle,BaseType_t core) {
    if(name && !strcmp(name,"cam_task") && bytes==2048)
        bytes=hal::tasks::CAMERA_DRIVER_STACK_BYTES;
    return __real_xTaskCreatePinnedToCore(entry,name,bytes,argument,priority,handle,core);
}
