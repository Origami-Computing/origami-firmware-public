#include "core/watchdog.h"

#include <Arduino.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

#include "core/menu_config.h"  // TWDT_TIMEOUT_MS

namespace core {
namespace watchdog {

namespace {

constexpr uint32_t kMagic    = 0x57445347;  // 'WDSG'
constexpr int      kMaxTasks = 6;  // ui, svc, net_poll, uploadq (+headroom)

struct Entry {
  TaskHandle_t      handle;       // valid only within the run that set it
  char              name[16];
  volatile uint32_t lastFeedMs;
  bool              active;       // false once unsubscribed (dynamic tasks) — excluded from blame
};

struct State {
  uint32_t magic;
  int      count;
  Entry    e[kMaxTasks];
};

// RTC_NOINIT: survives panic/WDT/soft reset (lost only on full power-off), so a
// crash can attribute the hung task on the next boot.
RTC_NOINIT_ATTR State s_wd;

// Protects all cross-core / cross-task reads and writes of s_wd. Critical
// sections touch only in-memory state — never Serial, esp_task_wdt_*, or blocking APIs.
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

int clampedCountLocked() {
  if (s_wd.magic != kMagic || s_wd.count <= 0) return 0;
  return s_wd.count > kMaxTasks ? kMaxTasks : s_wd.count;
}

int indexOfCurrentTaskLocked(TaskHandle_t h) {
  const int count = clampedCountLocked();
  for (int i = 0; i < count; i++) {
    // Retained worker stacks also reuse their StaticTask_t address. A retired
    // task's handle must not capture feeds from its successor under a new name.
    if (s_wd.e[i].active && s_wd.e[i].handle == h) return i;
  }
  return -1;
}

}  // namespace

void init() {
  // Convert ms→s (legacy API granularity); never below 1 s.
  uint32_t sec = (TWDT_TIMEOUT_MS + 999u) / 1000u;
  if (sec < 1) sec = 1;
  // Core 0 runs every TLS consumer. Verified handshakes are CPU-bound (about
  // 6 s each on a P-384 chain), so two overlapping workers can legitimately
  // keep core 0 busy past the timeout without anything hanging. Starvation of
  // the idle task is therefore not a fault signal on Core 0. Every worker still
  // subscribes itself and keeps its own deadline, so a real hang still resets.
  esp_task_wdt_config_t cfg{};
  cfg.timeout_ms = sec * 1000u;
  cfg.idle_core_mask = (1u << 1);  // Monitor Core 1 IDLE only (Core 0 runs TLS)
  cfg.trigger_panic = true;
  esp_err_t err = esp_task_wdt_reconfigure(&cfg);
  if (err == ESP_ERR_INVALID_STATE) {
    err = esp_task_wdt_init(&cfg);
  }
  Serial.printf("[wdt] init timeout=%us panic=1 idle_mask=0x%x (err=%d)\n",
                (unsigned)sec, (unsigned)cfg.idle_core_mask, (int)err);

  // Reset the attribution table for THIS run (previous run already read).
  portENTER_CRITICAL(&s_mux);
  s_wd.magic = kMagic;
  s_wd.count = 0;
  portEXIT_CRITICAL(&s_mux);
}

void subscribe() {
  if (esp_task_wdt_add(NULL) != ESP_OK) {
    Serial.println("[wdt] subscribe failed");
  }
  TaskHandle_t h  = xTaskGetCurrentTaskHandle();
  const char*  nm = pcTaskGetName(NULL);
  if (!nm) nm = "?";
  const uint32_t now = millis();

  char logName[sizeof(Entry::name)] = {};
  uint8_t state = 0;  // 0 = full/not recorded, 1 = re-subscribed, 2 = subscribed
  portENTER_CRITICAL(&s_mux);
  if (s_wd.magic != kMagic) {
    s_wd.magic = kMagic;
    s_wd.count = 0;
  }
  const int count = clampedCountLocked();
  // Reuse a slot with the same name so tasks that are destroyed and recreated
  // (e.g. uploadq across voice interactions) don't grow the table unbounded.
  for (int i = 0; i < count; i++) {
    if (strcmp(s_wd.e[i].name, nm) == 0) {
      s_wd.e[i].handle     = h;
      s_wd.e[i].lastFeedMs = now;
      s_wd.e[i].active     = true;
      strlcpy(logName, s_wd.e[i].name, sizeof(logName));
      state = 1;
      break;
    }
  }
  if (state == 0 && count < kMaxTasks) {
    Entry& e = s_wd.e[count];
    s_wd.count = count + 1;
    e.handle = h;
    strlcpy(e.name, nm, sizeof(e.name));
    e.lastFeedMs = now;
    e.active = true;
    strlcpy(logName, e.name, sizeof(logName));
    state = 2;
  }
  portEXIT_CRITICAL(&s_mux);

  if (state == 1) {
    Serial.printf("[wdt] re-subscribed '%s'\n", logName);
  } else if (state == 2) {
    Serial.printf("[wdt] subscribed '%s'\n", logName);
  }
}

void unsubscribe() {
  // Dynamic tasks (uploadq) MUST call this before vTaskDelete, else the TWDT
  // keeps expecting the now-dead task to feed and would falsely reset.
  esp_task_wdt_delete(NULL);
  TaskHandle_t h = xTaskGetCurrentTaskHandle();
  portENTER_CRITICAL(&s_mux);
  const int count = clampedCountLocked();
  for (int i = 0; i < count; i++) {
    if (s_wd.e[i].active && s_wd.e[i].handle == h) {
      s_wd.e[i].active = false;
      s_wd.e[i].handle = nullptr;
      break;
    }
  }
  portEXIT_CRITICAL(&s_mux);
}

void feed() {
  esp_task_wdt_reset();
  TaskHandle_t   h   = xTaskGetCurrentTaskHandle();
  const uint32_t now = millis();
  portENTER_CRITICAL(&s_mux);
  const int i = indexOfCurrentTaskLocked(h);
  if (i >= 0) s_wd.e[i].lastFeedMs = now;
  portEXIT_CRITICAL(&s_mux);
}

const char* hungTaskGuess() {
  static char s_guess[sizeof(Entry::name)] = {};
  bool found = false;
  portENTER_CRITICAL(&s_mux);
  if (s_wd.magic == kMagic && s_wd.count > 0 && s_wd.count <= kMaxTasks) {
    int      stalest = -1;
    uint32_t oldest  = 0;
    for (int i = 0; i < s_wd.count; i++) {
      if (!s_wd.e[i].active) continue;  // a task that unsubscribed wasn't being watched
      if (stalest < 0 || s_wd.e[i].lastFeedMs < oldest) {
        oldest  = s_wd.e[i].lastFeedMs;
        stalest = i;
      }
    }
    if (stalest >= 0) {
      // Ensure NUL termination even if RTC_NOINIT bytes were partially corrupted.
      memcpy(s_guess, s_wd.e[stalest].name, sizeof(s_guess) - 1);
      s_guess[sizeof(s_guess) - 1] = '\0';
      found = true;
    }
  }
  portEXIT_CRITICAL(&s_mux);
  return found ? s_guess : "";
}

}  // namespace watchdog
}  // namespace core
