#include "net_poll_lifecycle.h"
#include "services/net_poll.h"
#include "services/net_actor.h"
#include "core/telemetry.h"
#include <Arduino.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/task.h>

namespace services { namespace net_poll {
namespace {
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
bool s_enabled = false;
bool s_restartPending = false;
std::atomic<bool> s_stopIntent{false};
std::atomic<bool> s_inStep{false};
std::atomic<TaskHandle_t> s_stepHandle{nullptr};

bool tryEnable(bool requestedOnly) {
  bool wake = false;
  portENTER_CRITICAL(&mux);
  if (requestedOnly && !s_restartPending) {
    portEXIT_CRITICAL(&mux);
    return false;
  }
  s_restartPending = false;
  s_stopIntent.store(false);
  if (!s_enabled) {
    s_enabled = true;
    wake = true;
  }
  portEXIT_CRITICAL(&mux);
  if (wake) services::net_actor::wake();
  return true;
}

} // namespace

bool start() { return tryEnable(false); }
bool startRequested() { return tryEnable(true); }

bool isCurrentWorker() {
  if (!s_inStep.load(std::memory_order_acquire)) return false;
  const TaskHandle_t h = s_stepHandle.load(std::memory_order_acquire);
  return h != nullptr && h == xTaskGetCurrentTaskHandle();
}

bool cancelHandshakeForCurrentTask() {
  return isCurrentWorker() && stopRequested();
}

void requestStart() {
  portENTER_CRITICAL(&mux);
  s_restartPending = true;
  portEXIT_CRITICAL(&mux);
  services::net_actor::wake();
}

void requestStop() {
  portENTER_CRITICAL(&mux);
  s_restartPending = false;
  s_enabled = false;
  s_stopIntent.store(true);
  portEXIT_CRITICAL(&mux);
  services::net_actor::wake();
}

bool stop(uint32_t timeoutMs) {
  requestStop();
  if (services::net_actor::isActorTask()) {
    return !running();
  }
  const uint32_t startedMs = millis();
  while (running() && uint32_t(millis() - startedMs) < timeoutMs) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  if (running()) {
    Serial.printf("[net_poll] stop timed out after %lu ms\n", (unsigned long)(millis() - startedMs));
    return false;
  }
  if (uint32_t(millis() - startedMs) > 0u) {
    Serial.printf("[net_poll] stopped in %lu ms\n", (unsigned long)(millis() - startedMs));
  }
  return true;
}

bool running() {
  return s_inStep.load(std::memory_order_acquire);
}

bool stopRequested() {
  return s_stopIntent.load(std::memory_order_acquire) ||
         services::net_actor::backgroundPauseRequested();
}

namespace lifecycle {

bool enabled() {
  portENTER_CRITICAL(&mux);
  const bool ok = s_enabled && !s_stopIntent.load(std::memory_order_relaxed);
  portEXIT_CRITICAL(&mux);
  return ok;
}

StepScope::StepScope() {
  portENTER_CRITICAL(&mux);
  if (s_enabled && !s_stopIntent.load(std::memory_order_relaxed)) {
    s_stepHandle.store(xTaskGetCurrentTaskHandle(), std::memory_order_release);
    s_inStep.store(true, std::memory_order_release);
    entered_ = true;
  }
  portEXIT_CRITICAL(&mux);
}

StepScope::~StepScope() {
  if (!entered_) return;
  portENTER_CRITICAL(&mux);
  s_inStep.store(false, std::memory_order_release);
  s_stepHandle.store(nullptr, std::memory_order_release);
  portEXIT_CRITICAL(&mux);
}

} // namespace lifecycle
} }
