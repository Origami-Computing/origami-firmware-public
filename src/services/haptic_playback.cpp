#include "services/haptic_playback.h"
#include "hal/hal_io.h"
#include <Arduino.h>
#include <freertos/semphr.h>
#include <atomic>

namespace services { namespace haptic_playback {
namespace {
// Stepped at 1 ms cadence by sys_hw_task whenever an effect is active or
// retrying a failed OFF write; idle between effects with zero dedicated stack.
// At 1 kHz an alternating pattern costs at most 1000 three-byte I2C writes/s;
// ordinary 0/100% pulses only write their edges.
static_assert(configTICK_RATE_HZ == 1000, "Haptic slots require a 1 ms RTOS tick");
StaticSemaphore_t storage{};
std::atomic<SemaphoreHandle_t> mutex{nullptr};
#if defined(portMUX_INITIALIZER_UNLOCKED)
portMUX_TYPE initMux = portMUX_INITIALIZER_UNLOCKED;
#else
std::atomic_flag initSpin = ATOMIC_FLAG_INIT;
#endif
std::atomic<void(*)()> wakeCallback{nullptr};
core::haptic::Effect effect;
Status value;
bool output=false, pendingOff=false, looping=false;
uint32_t leaseAt=0,loopMaximumMs=0;
uint32_t started=0, last=0, accounted=0;

SemaphoreHandle_t ensureMutex() {
  SemaphoreHandle_t handle = mutex.load(std::memory_order_acquire);
  if (handle) return handle;
#if defined(portMUX_INITIALIZER_UNLOCKED)
  portENTER_CRITICAL(&initMux);
  handle = mutex.load(std::memory_order_relaxed);
  if (!handle) {
    handle = xSemaphoreCreateMutexStatic(&storage);
    mutex.store(handle, std::memory_order_release);
  }
  portEXIT_CRITICAL(&initMux);
#else
  while (initSpin.test_and_set(std::memory_order_acquire)) {}
  handle = mutex.load(std::memory_order_relaxed);
  if (!handle) {
    handle = xSemaphoreCreateMutexStatic(&storage);
    mutex.store(handle, std::memory_order_release);
  }
  initSpin.clear(std::memory_order_release);
#endif
  return handle;
}

void account(uint32_t now) {
  if(output)value.highUs+=now-accounted;
  value.elapsedUs=now-started;
  accounted=now;
}
bool write(bool on) {
  const bool ok=hal::io::writeVibration(on);
  account(micros());
  if(!ok) {++value.errors;return false;}
  if(on!=output)++value.transitions;
  output=on;
  return true;
}
void finish() {
  value.playing=false;
  pendingOff=!write(false);
}
void wakeWorker() {
  if(auto fn=wakeCallback.load(std::memory_order_acquire)) fn();
}
bool init() {
  return ensureMutex()!=nullptr && wakeCallback.load(std::memory_order_acquire)!=nullptr;
}
}
void setWakeCallback(void (*wakeFn)()) {
  (void)ensureMutex();
  wakeCallback.store(wakeFn,std::memory_order_release);
}
bool serviceStep() {
  SemaphoreHandle_t lock=mutex.load(std::memory_order_acquire);
  if(!lock)return false;
  xSemaphoreTake(lock,portMAX_DELAY);
  if(value.playing) {
    const uint32_t now=micros(), gap=now-last;
    if(gap>value.maxGapUs)value.maxGapUs=gap;
    last=now;
    const uint32_t elapsed=(now-started)/1000;
    if((looping && (uint32_t(now-leaseAt)>=100000 || elapsed>=loopMaximumMs)) ||
       (!looping && elapsed>=core::haptic::duration(effect)))finish();
    else {
      const bool on=core::haptic::driveAt(effect,looping ? elapsed%core::haptic::duration(effect) : elapsed);
      if(on!=output && !write(on))finish();
    }
  } else if(pendingOff)pendingOff=!write(false);
  const bool active=value.playing || pendingOff;
  xSemaphoreGive(lock);
  return active;
}
static bool startMode(const core::haptic::Effect& next,bool loop,uint32_t maximumMs=0) {
  if(loop && (!maximumMs || maximumMs>10000))return false;
  if(!core::haptic::valid(next) || !init())return false;
  SemaphoreHandle_t lock=ensureMutex();
  if(!lock)return false;
  xSemaphoreTake(lock,portMAX_DELAY);
  if(value.playing || pendingOff)finish();
  if(pendingOff) {xSemaphoreGive(lock);return false;}
  effect=next;value=Status{};output=false;looping=loop;loopMaximumMs=maximumMs;leaseAt=micros();
  started=last=accounted=micros();
  value.playing=true;
  const bool ok=write(core::haptic::driveAt(effect,0));
  if(!ok)finish();
  xSemaphoreGive(lock);
  wakeWorker();
  return ok;
}
bool start(const core::haptic::Effect& next) {return startMode(next,false);}
bool startLoop(const core::haptic::Effect& next,uint32_t maximumMs) {return startMode(next,true,maximumMs);}
void renewLoop() {
  SemaphoreHandle_t lock=mutex.load(std::memory_order_acquire);
  if(!lock)return;
  xSemaphoreTake(lock,portMAX_DELAY);
  if(value.playing && looping)leaseAt=micros();
  xSemaphoreGive(lock);
}
void stop(bool handingOff) {
  SemaphoreHandle_t lock=mutex.load(std::memory_order_acquire);
  if(!lock)return;
  xSemaphoreTake(lock,portMAX_DELAY);
  if(value.playing || pendingOff)finish();
  // Only a handoff cancels OFF retries: they must not overwrite the next
  // owner. An ordinary stop retains cleanup if the bus is temporarily busy.
  if(handingOff)pendingOff=false;
  const bool retry=pendingOff;
  xSemaphoreGive(lock);
  if(retry)wakeWorker();
}
Status status() {
  SemaphoreHandle_t lock=mutex.load(std::memory_order_acquire);
  if(!lock)return Status{};
  xSemaphoreTake(lock,portMAX_DELAY);
  Status result=value;
  if(value.playing) {
    const uint32_t now=micros();
    result.elapsedUs=now-started;
    if(output)result.highUs+=now-accounted;
  }
  xSemaphoreGive(lock);
  return result;
}
} }
