#include "services/net_poll.h"
#include "services/net_actor.h"
#include "services/account_info.h"
#include "services/video_upload_accounts.h"
#include "services/agent_coordination.h"
#include "net_poll_lifecycle.h"
#include "registration_retry.h"
#include <new>
#include <atomic>
#include <time.h>
#include <stdlib.h>

#include <Arduino.h>
#include <esp_random.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <esp_heap_caps.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include "services/tls_trust.h"
#include "services/watchdog_client.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "services/automation.h"
#include "services/device_fs.h"
#include "core/device_id.h"
#include "core/board_time.h"
#include "core/menu_config.h"
#include "core/secrets.h"
#include "core/telemetry_queue.h"
#include "core/telemetry.h"
#include "core/watchdog.h"
#include "services/background_network.h"
#include "hal/hal_tasks.h"
#include "hal/hal_wifi.h"

namespace services {
namespace net_poll {

namespace {

// Loop cadence. Short enough that "due" jobs fire promptly, long enough that an
// idle device barely costs anything. All real waiting is this vTaskDelay; the
// blocking HTTP happens inside the jobs themselves.
constexpr uint32_t kTickMs = 1000;
static RegistrationRetry s_registrationRetry;
static bool s_onboardingRegistration = false;
static bool s_confirmOnboarding = false;

// Retry-After supports delta seconds and the standard IMF-fixdate HTTP date.
// Saturate below the wrap-safe millisecond horizon rather than overflowing.
uint32_t retryAfterMs(const String& value) {
  if (!value.length()) return 0;
  char* end = nullptr;
  unsigned long long seconds = strtoull(value.c_str(), &end, 10);
  if (end == value.c_str() || *end) {
    struct tm date = {};
    char* tail = strptime(value.c_str(), "%a, %d %b %Y %H:%M:%S GMT", &date);
    if (!tail || *tail) return 0;
    const time_t now = time(nullptr);
    if (now < 1700000000) return 86400000; // no trustworthy clock: defer conservatively
    // Gregorian civil date to UTC days; independent of the device's TZ.
    int year = date.tm_year + 1900;
    const unsigned month = date.tm_mon + 1;
    year -= month <= 2;
    const int era = year / 400;
    const unsigned yoe = year - era * 400;
    const unsigned doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + date.tm_mday - 1;
    const int64_t days = era * 146097LL + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    const int64_t target = days * 86400 + date.tm_hour * 3600 + date.tm_min * 60 + date.tm_sec;
    seconds = target > now ? static_cast<unsigned long long>(target - now) : 0;
  }
  return seconds > 2147483 ? 2147483000u : static_cast<uint32_t>(seconds * 1000);
}

static portMUX_TYPE s_healthMux = portMUX_INITIALIZER_UNLOCKED;
static bool s_onboardingPriority = false;
static uint32_t s_onboardingPriorityAt = 0;
static constexpr uint32_t kVerifyClockTimeoutMs = 8000u;
static constexpr uint32_t kVerifyNetworkRetryBudgetMs = 22000u;
static constexpr uint32_t kVerifyNetworkRetryCooldownMs = 400u;
static bool s_verifyPending = false;
static uint32_t s_verifyRequestedAt = 0;
static uint32_t s_verifyNextRetryAt = 0;
static uint32_t s_verifySeq = 0;
static uint32_t s_verifyActiveSeq = 0;
static VerifyStatus s_verifyStatus{};
bool onboardingRequestPending() {
  portENTER_CRITICAL(&s_healthMux);
  const bool pending = s_onboardingRegistration;
  portEXIT_CRITICAL(&s_healthMux);
  return pending;
}
bool onboardingVerifyPending() {
  portENTER_CRITICAL(&s_healthMux);
  const bool pending = s_verifyPending;
  portEXIT_CRITICAL(&s_healthMux);
  return pending;
}
uint32_t verifyRequestedAt() {
  portENTER_CRITICAL(&s_healthMux);
  const uint32_t at = s_verifyRequestedAt;
  portEXIT_CRITICAL(&s_healthMux);
  return at;
}
uint32_t verifyActiveSeq() {
  portENTER_CRITICAL(&s_healthMux);
  const uint32_t seq = s_verifyActiveSeq;
  portEXIT_CRITICAL(&s_healthMux);
  return seq;
}
bool verifyRetryReady(uint32_t now) {
  portENTER_CRITICAL(&s_healthMux);
  const uint32_t nextAt = s_verifyNextRetryAt;
  portEXIT_CRITICAL(&s_healthMux);
  return nextAt == 0u || int32_t(now - nextAt) >= 0;
}
void publishRegistrationPriority(bool active) {
  portENTER_CRITICAL(&s_healthMux);
  s_onboardingPriority = active || s_onboardingRegistration;
  portEXIT_CRITICAL(&s_healthMux);
}
// Keep HTTP/TLS client objects off net_task's 10 KiB internal stack.
template<typename T>
struct PsramScratch {
  T* ptr = nullptr;
  template<typename... Args>
  explicit PsramScratch(Args&&... args) {
    void* mem = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mem) mem = malloc(sizeof(T));
    if (mem) ptr = new (mem) T(args...);
  }
  ~PsramScratch() {
    if (ptr) { ptr->~T(); heap_caps_free(ptr); }
  }
  PsramScratch(const PsramScratch&) = delete;
  PsramScratch& operator=(const PsramScratch&) = delete;
  T* operator->() { return ptr; }
  T& operator*() { return *ptr; }
  explicit operator bool() const { return ptr != nullptr; }
};

static char s_healthJson[512] = {};
static char s_healthScratch[512] = {};
static uint32_t s_healthSequence = 0;
static bool s_healthPending = false;
static uint32_t s_lastHeartbeatSentMs = 0;
static const char* s_phase="not_started";
static uint32_t s_phaseSince=0;
static uint32_t s_lastAutomationPoll = 0;
static uint32_t s_lastHealthAttempt = 0;
static uint32_t s_lastTelemetryDrain = 0;
static uint32_t s_lastFsPoll = 0;
static uint32_t s_lastAccountAttempt = 0;
static uint32_t s_lastPollTickMs = 0;
// ---- network usability probe (STA joined != internet usable) ----
#ifndef KAMI_NET_HEALTH_PROBE
#define KAMI_NET_HEALTH_PROBE 1
#endif
std::atomic<bool> s_probeEnabled{KAMI_NET_HEALTH_PROBE != 0};
std::atomic<bool> s_probeNeeded{true};           // set on every STA loss
std::atomic<uint8_t> s_netState{uint8_t(NetState::Unknown)};
static uint32_t s_lastProbeAttempt = 0;
// Backend revision (| 1) at which registration returned 409 owned-by-another-account; 0 = none.
// The backend revision that answered 409, plus one (0 = none). Any later
// revision (a new key or backend) clears it; `revision | 1` would have merged
// adjacent revisions, so switching back to the owner's key kept the block.
std::atomic<uint32_t> s_ownedElsewhereRevision{0};
bool ownedElsewhere(uint32_t revision) {
  const uint32_t r = s_ownedElsewhereRevision.load();
  return r && r == revision + 1u;
}
// Admission policy (net task): a joined network is used only after /health
// succeeds. Failures back off 2 s -> 5 min with full jitter; two failures in a
// row mark it degraded (not admitted). An HTTP answer that is not the backend's
// 200 (a captive portal, or a proxy) skips the network for 30 min. A network
// that was degraded (or dropped while not yet usable) needs a second success
// 30 s after the first before it is admitted again (flapping at the edge of
// range); a usable network that drops and rejoins stays admitted.
constexpr uint32_t kProbeBaseMs = 2000, kProbeCapMs = 300000;
constexpr uint32_t kCaptiveSkipMs = 30u * 60u * 1000u, kReadmitHoldMs = 30000;
uint32_t s_probeDelayMs = 0;        // wait before the next probe (0 = now)
uint8_t s_probeFailures = 0;
bool s_readmitHold = false;         // next success only arms the hold
uint32_t s_readmitAt = 0;
bool s_staWasUp = false;           // net task: STA edge detector
bool s_captiveSkip = false;         // the last failure was a captive answer (30 min skip)
std::atomic<bool> s_withheld{false};  // re-admission pending: not admitted while Unknown
uint32_t probeBackoff(uint8_t failures) {
  uint32_t cap = kProbeBaseMs;
  for (uint8_t i = 1; i < failures && cap < kProbeCapMs; ++i) cap *= 2;
  if (cap > kProbeCapMs) cap = kProbeCapMs;
  return 1000u + esp_random() % cap;   // full jitter (>= 1 s)
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
char s_probeUrlOverride[128] = "";   // dev fault injection (e.g. a bogus host)
#endif

// net task. One read-only GET <backend>/health (the factory-test endpoint).
void runHealthProbe() {
  const auto backend = core::secrets::backendConfig();
  char url[sizeof(backend.url) + 8];
  snprintf(url, sizeof(url), "%s/health", backend.url);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if (s_probeUrlOverride[0]) snprintf(url, sizeof(url), "%s", s_probeUrlOverride);
#endif
  const uint32_t started = millis();
  int code = 0;
  {
    const bool https = !strncmp(url, "https://", 8);
    WiFiClientSecure secure;
    WiFiClient plain;   // development http:// backends
    if (https) services::tls::useRootBundle(secure);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(8000);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (http.begin(https ? static_cast<WiFiClient&>(secure) : plain, url)) code = http.GET();
    http.end();
  }
  const bool ok = code == 200;
  const char* verdict;
  if (ok) s_captiveSkip = false;
  if (ok && s_readmitHold) {
    // First success after a degraded/dropped network: hold before admitting.
    s_readmitHold = false;
    s_readmitAt = millis();
    s_probeDelayMs = kReadmitHoldMs;
    verdict = "hold";
  } else if (ok) {
    s_netState.store(uint8_t(NetState::Usable));
    s_withheld.store(false);
    s_captiveSkip = false;
    s_probeNeeded.store(false);
    s_probeFailures = 0;
    s_probeDelayMs = 0;
    verdict = "usable";
  } else {
    ++s_probeFailures;
    const bool captive = code > 0;   // something answered, but not the backend's 200
    s_captiveSkip = captive;
    if (captive) s_probeDelayMs = kCaptiveSkipMs;
    else s_probeDelayMs = probeBackoff(s_probeFailures);
    if (captive || s_probeFailures >= 2) {
      s_netState.store(uint8_t(NetState::Degraded));
      s_readmitHold = true;
      s_withheld.store(true);
    }
    verdict = captive ? "captive" : s_probeFailures >= 2 ? "degraded" : "retry";
  }
  Serial.printf("[net-probe] %s http=%d ms=%lu failures=%u next_ms=%lu url=%s\n", verdict, code,
                (unsigned long)(millis() - started), (unsigned)s_probeFailures, (unsigned long)s_probeDelayMs, url);
  hal::wifi::logCoexHeap("health probe done");
}

void phase(const char* name) {
  portENTER_CRITICAL(&s_healthMux);
  s_phase=name;s_phaseSince=millis();
  portEXIT_CRITICAL(&s_healthMux);
}

// Returns true once `intervalMs` has elapsed since `*lastMs`, and arms the next
// window. `*lastMs == 0` (the initial state) fires immediately on first tick.
bool due(uint32_t now, uint32_t* lastMs, uint32_t intervalMs) {
  if (intervalMs == 0) return false;  // 0 == disabled
  if (*lastMs != 0 && (uint32_t)(now - *lastMs) < intervalMs) return false;
  *lastMs = now;
  return true;
}

// First-boot registration: exchange the per-user X-Api-Key + stable device_id
// for a per-device bearer token, persisted in NVS. Idempotent server-side
// (upsert keyed on device_id), so a re-register after factoryReset just returns
// the same row. Returns true once a token is held (already or newly).
bool ensureRegistered() {
  const auto request = core::secrets::backendRequest();
  portENTER_CRITICAL(&s_healthMux);
  const bool onboarding = s_onboardingRegistration;
  s_onboardingRegistration = false;
  portEXIT_CRITICAL(&s_healthMux);
  if (onboarding) { s_confirmOnboarding = true; s_registrationRetry.onboarding(millis()); }
  if (request.token[0] && !s_confirmOnboarding) { s_registrationRetry.success(); return true; }
  // Certificate dates cannot be verified until SNTP has set a trusted clock.
  // Waiting here does not consume a transient-network retry. Local HTTP is unchanged.
  if (!strncmp(request.backend.url, "https://", 8) && !core::time::isSynced()) return false;
  if (!s_registrationRetry.ready(millis())) return false;
  const char* apiKey = request.backend.apiKey;
  if (!apiKey || !apiKey[0]) { s_registrationRetry.success(); return false; }                 // no user key yet → can't register

  // A fresh scan must publish last_seen even with an existing bearer token.
  // Avoid competing with the idle Agent handshake during this short exchange.
  services::agent_coordination::TransportPause registrationPause;
  if (s_confirmOnboarding) {
    if (services::agent_coordination::isSessionActive() || !registrationPause.acquire(500)) return false;
  }
  struct RegIo {
    WatchdogClient<WiFiClientSecure> secClient{8000u, 25000u, stopRequested};
    WatchdogClient<WiFiClient>       plainClient{8000u, 25000u, stopRequested};
    HTTPClient                       http;
    char                             tlsError[96] = {};
  };
  PsramScratch<RegIo> io;
  if (!io) return false;
  String           url = String(request.backend.url) + String(DEVICE_REGISTER_PATH);
  const bool       https = url.startsWith("https://");
  if (https) {
    io->secClient.useRootBundle();
    io->secClient.setHandshakeTimeout(8); // seconds — cap TLS handshake under TWDT
  }
  WiFiClient& wc = https ? static_cast<WiFiClient&>(io->secClient)
                         : static_cast<WiFiClient&>(io->plainClient);

  io->http.setConnectTimeout(8000);
  io->http.setTimeout(8000);
  const uint32_t started = millis();
  Serial.printf("[registration] start ms=%lu revision=%lu priority=%d heap=%u\n",
    (unsigned long)started, (unsigned long)request.revision,
    s_registrationRetry.priority(started), (unsigned)ESP.getFreeHeap());
  if (!io->http.begin(wc, url)) {
    s_registrationRetry.failed(millis(), 400); return false;
  }
  const char* headers[] = {"Retry-After"};
  io->http.collectHeaders(headers, 1);
  io->http.addHeader("Content-Type", "application/json");
  io->http.addHeader("X-Api-Key", apiKey);
  io->http.addHeader("X-Device-Id", core::device::id());

  JsonDocument body;
  body["device_id"] = core::device::id();
  body["fw"]        = core::device::firmwareVersion();
  String payload;
  serializeJson(body, payload);

  core::watchdog::feed();
  const int code = io->http.POST(payload);
  core::watchdog::feed();
  if (code == 409) {
    // The server says this device id belongs to another account. Registering
    // again cannot help until the account key or backend changes.
    const String conflict = io->http.getString();
    if (strstr(conflict.c_str(), "device_owned_by_another_account")) {
      io->http.end();
      s_ownedElsewhereRevision.store(request.revision + 1u);
      s_registrationRetry.success();   // no retry loop; the revision gate holds it
      Serial.printf("[registration] owned by another account (HTTP 409); waiting for an account change\n");
      return false;
    }
  }
  if (code != 200 && code != 201) {
    const uint32_t serverDelay = retryAfterMs(io->http.header("Retry-After"));
    const uint32_t delay = s_registrationRetry.failed(millis(), code, serverDelay);
    const int tlsCode = https ? io->secClient.lastError(io->tlsError, sizeof(io->tlsError)) : 0;
    io->http.end();
    Serial.printf("[registration] failed HTTP=%d tls=%d elapsed_ms=%lu retry_ms=%lu priority=%d\n",
      code, tlsCode, (unsigned long)(millis()-started), (unsigned long)delay,
      s_registrationRetry.priority(millis()));
    LOGW("net_poll", "Registration failed HTTP %d", code);
    return false;
  }
  const String resp = io->http.getString();
  const bool timedOut = io->secClient.timedOut() || io->plainClient.timedOut();
  core::watchdog::feed();
  io->http.end();
  if (timedOut) {
    s_registrationRetry.failed(millis(), -1);
    LOGW("net_poll", "Registration body timed out");
    return false;
  }

  JsonDocument doc;
  if (deserializeJson(doc, resp)) { s_registrationRetry.failed(millis(), 400); return false; }
  const char* token = doc["token"] | "";
  if (!token[0]) { s_registrationRetry.failed(millis(), 400); return false; }
  if (!core::secrets::setDeviceTokenFor(request, token)) { s_registrationRetry.failed(millis(), 400); return false; }
  s_confirmOnboarding = false;
  s_registrationRetry.success();
  Serial.printf("[registration] success elapsed_ms=%lu\n", (unsigned long)(millis()-started));
  LOGI("net_poll", "Registered device %s", core::device::id());
  return true;
}

// POST a JSON body to {backend}{path} with device auth. Prefers the per-device
// bearer token; falls back to the shared X-Api-Key until the device registers.
// Returns the HTTP status (or -1 on transport failure).
int postJson(const char* path, const String& body, const String* expectedReceipt = nullptr) {
  const auto request = core::secrets::backendRequest();
  struct PostIo {
    WatchdogClient<WiFiClientSecure> secClient{8000u, 25000u, stopRequested};
    WatchdogClient<WiFiClient>       plainClient{8000u, 25000u, stopRequested};
    HTTPClient                       http;
  };
  PsramScratch<PostIo> io;
  if (!io) return -1;
  String           url = String(request.backend.url) + String(path);
  const bool       https = url.startsWith("https://");
  if (https) {
    io->secClient.useRootBundle();
    io->secClient.setHandshakeTimeout(8); // seconds — cap TLS handshake under TWDT
  }
  WiFiClient& wc = https ? static_cast<WiFiClient&>(io->secClient)
                         : static_cast<WiFiClient&>(io->plainClient);

  io->http.setConnectTimeout(8000);
  io->http.setTimeout(8000);
  if (!io->http.begin(wc, url)) return -1;
  io->http.addHeader("Content-Type", "application/json");
  io->http.addHeader("X-Device-Id", core::device::id());
  const char* token = request.token;
  if (token[0]) {
    io->http.addHeader("Authorization", String("Bearer ") + token);
  } else {
    io->http.addHeader("X-Api-Key", request.backend.apiKey);
  }
  core::watchdog::feed();
  int code = io->http.POST(const_cast<String&>(body));
  core::watchdog::feed();
  if (code >= 200 && code < 300 && expectedReceipt) {
    // Reject empty, truncated, oversized or unrelated success responses.
    const int size = io->http.getSize();
    if (size != (int)expectedReceipt->length() || io->http.getString() != *expectedReceipt ||
        io->secClient.timedOut() || io->plainClient.timedOut()) code = -1;
    core::watchdog::feed();
  }
  if (code < 200 || code >= 300) Serial.printf("[net_poll] POST %s HTTP %d bytes=%u heap=%u\n", path, code, (unsigned)body.length(), (unsigned)ESP.getFreeHeap());
  io->http.end();
  if (code == 401) core::secrets::setDeviceTokenFor(request, "");
  return code;
}

bool ok2xx(int code) { return code >= 200 && code < 300; }
// Drop poison-pill batches the server rejects as malformed so we do not loop forever.
// Preserve events on 401 (re-register), throttling and transient failures.
bool retryable(int code) { return code < 0 || code == 0 || code >= 500 || code == 401 || code == 408 || code == 429; }

// Build {device_id, fw, logs:[...]} from a run of KIND_LOG items.
String buildLogsBody(const core::telemetry_queue::Item* items, int n) {
  JsonDocument doc;
  doc["device_id"] = core::device::id();
  doc["fw"]        = core::device::firmwareVersion();
  JsonArray logs = doc["logs"].to<JsonArray>();
  for (int i = 0; i < n; i++) {
    JsonDocument entry;
    if (deserializeJson(entry, items[i].json) == DeserializationError::Ok) {
      logs.add(entry);
    }
  }
  String out;
  serializeJson(doc, out);
  return out;
}

// Health is a latest-value mailbox, independent of the diagnostic FIFO. A
// successful in-flight send must not clear a newer sample published by the UI.
void sendLatestHealth() {
  uint32_t sequence;
  portENTER_CRITICAL(&s_healthMux);
  const bool pending = s_healthPending;
  sequence = s_healthSequence;
  memcpy(s_healthScratch, s_healthJson, sizeof(s_healthScratch));
  portEXIT_CRITICAL(&s_healthMux);
  if (!pending) return;
  if (!ok2xx(postJson(TELEMETRY_HEARTBEAT_PATH, String(s_healthScratch)))) return;
  portENTER_CRITICAL(&s_healthMux);
  if (sequence == s_healthSequence) s_healthPending = false;
  s_lastHeartbeatSentMs = millis();
  portEXIT_CRITICAL(&s_healthMux);
}

// At most four events and <800 bytes, preserving prefix acknowledgement and the
// small TLS write budget. Receipt nonce identifies this attempt, event identities
// identify durable records across retries/reboots.
int postUsageBatch(const core::telemetry_queue::Item* items, const int* indices, int count) {
  char nonce[17];
  snprintf(nonce, sizeof(nonce), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
  String body = "{\"batch\":\""; body += nonce; body += "\",\"events\":[";
  for (int i=0;i<count;++i) { if(i) body += ","; body += items[indices[i]].json; }
  body += "]}";
  char receipt[96];
  snprintf(receipt,sizeof(receipt),"{\"ok\":true,\"batch\":\"%s\",\"count\":%d}",nonce,count);
  const String expected(receipt);
  return postJson("/api/device/events",body,&expected);
}

// Drain at most ONE telemetry HTTP batch/item per call so net_task returns
// promptly to Agent WS heartbeats, Voice PTT, and Camera/Sleep pauses between
// every POST. Returns true if the drain should pause until the next interval
// (queue empty or POST failed), false if more items remain ready to ship.
bool drainTelemetryOne() {
  using namespace core::telemetry_queue;
  if (!hasPending()) return true;
  Item* batch = static_cast<Item*>(heap_caps_malloc(sizeof(Item) * TELEMETRY_BATCH_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!batch) return true;
  const int n = snapshot(batch, TELEMETRY_BATCH_MAX);
  int sent = 0;
  bool doneForNow = true;
  if (n > 0 && !stopRequested() && !background_network::PeriodicWork::shouldYield()) {
    core::watchdog::feed();
    if (batch[0].kind == KIND_LOG || batch[0].kind == KIND_VERBOSE) {
      int j = 0;
      size_t payloadBytes = 0;
      while (j < n && (batch[j].kind == KIND_LOG || batch[j].kind == KIND_VERBOSE)) {
        const size_t bytes = strlen(batch[j].json) + 1;
        if (j > 0 && payloadBytes + bytes > 800) break;
        payloadBytes += bytes;
        j++;
      }
      const int code = postJson(TELEMETRY_LOGS_PATH, buildLogsBody(&batch[0], j));
      if (ok2xx(code) || !retryable(code)) {
        sent = j;
        doneForNow = (j >= n);
      }
    } else if (batch[0].kind == KIND_USAGE) {
      int indices[4], count = 0;
      size_t bytes = 42;
      for (int j = 0; j < n && count < 4; ++j) {
        if (batch[j].kind != KIND_USAGE) continue;
        const size_t extra = strlen(batch[j].json) + 1;
        if (count && bytes + extra > 800) break;
        bytes += extra;
        indices[count++] = j;
      }
      const int code = postUsageBatch(batch, indices, count);
      if (ok2xx(code)) {
        // Ack contiguous accepted usage prefix starting at index 0.
        int prefix = 0;
        for (int k = 0; k < count && indices[k] == prefix; ++k) ++prefix;
        sent = prefix > 0 ? prefix : 1;
        doneForNow = (sent >= n);
      }
    } else {
      const char* path = (batch[0].kind == KIND_CRASH) ? TELEMETRY_CRASH_PATH
                                                       : TELEMETRY_HEARTBEAT_PATH;
      const int code = postJson(path, String(batch[0].json));
      if (ok2xx(code) || !retryable(code)) {
        sent = 1;
        doneForNow = (n <= 1);
      }
    }
  }
  if (sent > 0) {
    ack(sent);
    const auto stats = core::telemetry_queue::stats();
    Serial.printf("[telemetry] sent=%d queued=%lu drop_v=%lu drop_d=%lu\n", sent,
         (unsigned long)stats.queued, (unsigned long)stats.droppedVerbose,
         (unsigned long)stats.droppedDurable);
  }
  heap_caps_free(batch);
  return doneForNow;
}

} // namespace

void requestOnboardingRegistration() {
  portENTER_CRITICAL(&s_healthMux);
  s_onboardingRegistration = true;
  s_onboardingPriorityAt = millis();
  s_onboardingPriority = true;
  portEXIT_CRITICAL(&s_healthMux);
  services::net_actor::wake();
}

uint32_t requestOnboardingVerification() {
  portENTER_CRITICAL(&s_healthMux);
  if (++s_verifySeq == 0u) ++s_verifySeq;
  const uint32_t seq = s_verifySeq;
  s_verifyActiveSeq = seq;
  s_verifyPending = true;
  s_verifyRequestedAt = millis();
  s_verifyNextRetryAt = 0;
  s_verifyStatus = { VerifyOutcome::Pending, 0, seq };
  s_onboardingPriorityAt = s_verifyRequestedAt;
  s_onboardingPriority = true;
  portEXIT_CRITICAL(&s_healthMux);
  (void)start();
  services::net_actor::wake();
  return seq;
}

VerifyStatus onboardingVerificationStatus() {
  portENTER_CRITICAL(&s_healthMux);
  const VerifyStatus status = s_verifyStatus;
  portEXIT_CRITICAL(&s_healthMux);
  return status;
}

void clearOnboardingVerification() {
  portENTER_CRITICAL(&s_healthMux);
  s_verifyPending = false;
  s_verifyRequestedAt = 0;
  s_verifyNextRetryAt = 0;
  s_verifyActiveSeq = 0;
  s_verifyStatus = { VerifyOutcome::Idle, 0, 0 };
  portEXIT_CRITICAL(&s_healthMux);
}

bool onboardingRegistrationPriority() {
  portENTER_CRITICAL(&s_healthMux);
  const bool active = s_onboardingPriority && uint32_t(millis()-s_onboardingPriorityAt)<45000u;
  portEXIT_CRITICAL(&s_healthMux);
  return active;
}

namespace {
bool healthPendingNow() {
  portENTER_CRITICAL(&s_healthMux);
  const bool p = s_healthPending;
  portEXIT_CRITICAL(&s_healthMux);
  return p;
}

bool timerReady(uint32_t now, uint32_t lastMs, uint32_t intervalMs) {
  if (intervalMs == 0) return false;
  return lastMs == 0 || (uint32_t)(now - lastMs) >= intervalMs;
}
}  // namespace

bool hasWorkDue(uint32_t now) {
#ifdef AUDIO_UPLOAD_DISABLE_NET_POLL_DIAGNOSTIC
  (void)now;
  return false;
#else
  const bool staUp = hal::wifi::connected();
  if (!staUp && s_staWasUp) {
    // A lost association: re-probe on the next join, but keep a network that
    // was usable admitted meanwhile (Unknown). Only a degraded or captive
    // network waits for the 30 s re-admission hold. Withholding every rejoin
    // left a voice turn waiting with Wi-Fi up: net_poll pauses for voice, so
    // the second probe never ran during the turn. A captive skip keeps its
    // 30 min timer across rejoins.
    s_probeNeeded.store(true);
    const bool wasUsable = NetState(s_netState.load()) == NetState::Usable;
    s_netState.store(uint8_t(NetState::Unknown));
    s_probeFailures = 0;
    if (!s_captiveSkip) { s_lastProbeAttempt = 0; s_probeDelayMs = 0; }
    if (!wasUsable) {
      s_readmitHold = true;
      s_withheld.store(true);
    }
  }
  s_staWasUp = staUp;
  if (!lifecycle::enabled() || stopRequested() || !hal::wifi::connected()) return false;
  const bool verifyPending = onboardingVerifyPending();
  // Pace periodic checks to at most once per second unless onboarding priority is active.
  if (!onboardingRequestPending() && !verifyPending && s_lastPollTickMs != 0 &&
      (uint32_t)(now - s_lastPollTickMs) < kTickMs) {
    return false;
  }
  if (verifyPending) {
    if (!core::time::isSynced()) {
      core::time::service(now);
      return uint32_t(now - verifyRequestedAt()) >= kVerifyClockTimeoutMs;
    }
    return verifyRetryReady(now);
  }
  const auto request = core::secrets::backendRequest();
  // Do not start HTTPS requests before SNTP establishes wall clock time for X509 validation.
  if (strncmp(request.backend.url, "https://", 8) == 0 && !core::time::isSynced()) return false;
  const bool needsReg = !ownedElsewhere(request.revision) && (onboardingRequestPending() || s_confirmOnboarding ||
                        (!request.token[0] && request.backend.apiKey[0]));
  if (needsReg) {
    if (s_registrationRetry.ready(now)) return true;
  }
  if (!services::video_upload_accounts::identityKnown() && request.backend.apiKey[0] &&
      timerReady(now, s_lastAccountAttempt, 5000u)) {
    return true;
  }
  if (s_probeEnabled.load() && s_probeNeeded.load() &&
      (s_lastProbeAttempt == 0 || uint32_t(now - s_lastProbeAttempt) >= s_probeDelayMs)) return true;
  const bool registered = request.token[0] != '\0';
  if (registered && healthPendingNow() && timerReady(now, s_lastHealthAttempt, 5000u)) return true;
  if (request.backend.apiKey[0] && timerReady(now, s_lastAccountAttempt, 60000u)) return true;
  if (timerReady(now, s_lastAutomationPoll, AUTOMATION_POLL_INTERVAL_MS)) return true;
  if (registered && core::telemetry_queue::hasPending() &&
      timerReady(now, s_lastTelemetryDrain, TELEMETRY_DRAIN_INTERVAL_MS)) return true;
  if (registered && timerReady(now, s_lastFsPoll, DEVICE_FS_POLL_INTERVAL_MS)) return true;
  return false;
#endif
}

bool step(uint32_t now) {
#ifdef AUDIO_UPLOAD_DISABLE_NET_POLL_DIAGNOSTIC
  (void)now;
  return false;
#else
  if (!lifecycle::enabled() || stopRequested() || !hal::wifi::connected()) return false;
  s_lastPollTickMs = now;

  // Scope: identify net_poll as the active TLS owner while suppressing Agent's
  // handshake cancellation hook (account/registration/fs may hold TransportPause).
  services::agent_coordination::BackgroundIoScope bgIoScope;
  lifecycle::StepScope stepScope;
  if (!stepScope) return false;

  background_network::PeriodicWork periodic;
  const bool verifyPending = onboardingVerifyPending();
  const bool registrationOnly = !verifyPending && !background_network::PeriodicWork::hasTlsDmaFloor() &&
      (onboardingRequestPending() ||
       (!core::secrets::hasDeviceToken() && core::secrets::backendConfig().apiKey[0]));
  if (!(registrationOnly ? periodic.tryEnter(false, false) : periodic.tryEnter())) {
    phase("periodic_wait");
    return false;
  }

  // Execute AT MOST ONE blocking HTTP job per step so net_task returns immediately
  // to Agent WS / Voice PTT / Camera pause checks between requests.

  // 1a. Explicit Step 6b account verification (prioritized ahead of registration
  // backoff so BLE-paused verification is never starved or invalidated by token bumps).
  const auto req = core::secrets::backendRequest();
  if (verifyPending) {
    const uint32_t verifySeq = verifyActiveSeq();
    phase("account_verify");
    if (!core::time::isSynced()) {
      core::time::service(now);
      if (uint32_t(now - verifyRequestedAt()) >= kVerifyClockTimeoutMs) {
        portENTER_CRITICAL(&s_healthMux);
        if (s_verifyPending && s_verifyActiveSeq == verifySeq) {
          s_verifyPending = false;
          s_verifyStatus = { VerifyOutcome::ClockTimeout, 0, verifySeq };
        }
        portEXIT_CRITICAL(&s_healthMux);
        Serial.println("[net_poll] account.verify clock timeout");
        core::watchdog::feed();
        phase("idle");
        return true;
      }
      phase("idle");
      return false;
    }
    if (!verifyRetryReady(now)) {
      phase("idle");
      return false;
    }
    const auto status = services::account_info::pollWithStatus(true);
    core::watchdog::feed();
    const uint32_t doneNow = millis();
    if (status.outcome != services::account_info::PollOutcome::Skipped) {
      if (status.outcome == services::account_info::PollOutcome::NetworkError &&
          uint32_t(doneNow - verifyRequestedAt()) < kVerifyNetworkRetryBudgetMs &&
          !stopRequested()) {
        portENTER_CRITICAL(&s_healthMux);
        if (s_verifyPending && s_verifyActiveSeq == verifySeq) {
          s_verifyNextRetryAt = (doneNow + kVerifyNetworkRetryCooldownMs) | 1u;
        }
        portEXIT_CRITICAL(&s_healthMux);
        Serial.printf("[net_poll] account.verify transient network error http=%d seq=%lu; retrying\n",
                      status.httpStatus, (unsigned long)verifySeq);
      } else {
        VerifyOutcome mapped = VerifyOutcome::NetworkError;
        if (status.outcome == services::account_info::PollOutcome::Verified) {
          mapped = VerifyOutcome::Verified;
        } else if (status.outcome == services::account_info::PollOutcome::Unverified ||
                   status.outcome == services::account_info::PollOutcome::AuthError) {
          mapped = VerifyOutcome::Unverified;
        }
        portENTER_CRITICAL(&s_healthMux);
        if (s_verifyPending && s_verifyActiveSeq == verifySeq) {
          s_verifyPending = false;
          s_verifyNextRetryAt = 0;
          s_verifyStatus = { mapped, status.httpStatus, verifySeq };
        }
        portEXIT_CRITICAL(&s_healthMux);
        Serial.printf("[net_poll] account.verify outcome=%u http=%d seq=%lu\n",
                      (unsigned)mapped, status.httpStatus, (unsigned long)verifySeq);
      }
    } else if (uint32_t(doneNow - verifyRequestedAt()) >= 12000u) {
      portENTER_CRITICAL(&s_healthMux);
      if (s_verifyPending && s_verifyActiveSeq == verifySeq) {
        s_verifyPending = false;
        s_verifyNextRetryAt = 0;
        s_verifyStatus = { VerifyOutcome::NetworkError, 0, verifySeq };
      }
      portEXIT_CRITICAL(&s_healthMux);
    } else {
      portENTER_CRITICAL(&s_healthMux);
      if (s_verifyPending && s_verifyActiveSeq == verifySeq) {
        s_verifyNextRetryAt = (doneNow + 200u) | 1u;
      }
      portEXIT_CRITICAL(&s_healthMux);
    }
    publishRegistrationPriority(false);
    phase("idle");
    return true;
  }

  // 1b. First-boot / onboarding registration
  const bool needsReg = !ownedElsewhere(req.revision) && (onboardingRequestPending() || s_confirmOnboarding ||
                        (!req.token[0] && req.backend.apiKey[0]));
  if (needsReg && (onboardingRequestPending() || s_registrationRetry.ready(now))) {
    phase("registration");
    const bool registered = ensureRegistered();
    publishRegistrationPriority(s_registrationRetry.priority(millis()));
    core::watchdog::feed();
    if (!registered && s_registrationRetry.priority(millis())) {
      phase("registration_retry_wait");
      return true;
    }
    if (registrationOnly) {
      phase("registration_only");
      return true;
    }
    phase("idle");
    return true;
  }
  publishRegistrationPriority(false);
  if (registrationOnly || stopRequested()) {
    phase("idle");
    return false;
  }

  // 1c. Network usability probe after each STA join (read-only, no policy change).
  if (s_probeEnabled.load() && s_probeNeeded.load() &&
      (s_lastProbeAttempt == 0 || uint32_t(now - s_lastProbeAttempt) >= s_probeDelayMs)) {
    s_lastProbeAttempt = now ? now : 1u;
    phase("health_probe");
    runHealthProbe();
    core::watchdog::feed();
    phase("idle");
    return true;
  }

  // 2. Account identity prerequisite (when unknown)
  if (!services::video_upload_accounts::identityKnown() && req.backend.apiKey[0] &&
      due(now, &s_lastAccountAttempt, 5000u)) {
    phase("account_identity");
    services::account_info::poll();
    core::watchdog::feed();
    phase("idle");
    return true;
  }

  const bool registered = req.token[0] != '\0';

  // 3. Health heartbeat (prioritized ahead of logs/automations/fs)
  if (registered && healthPendingNow() && due(now, &s_lastHealthAttempt, 5000u)) {
    phase("health");
    sendLatestHealth();
    core::watchdog::feed();
    phase("idle");
    return true;
  }

  // 4. Periodic account display-name refresh (60 s)
  if (req.backend.apiKey[0] && due(now, &s_lastAccountAttempt, 60000u)) {
    phase("account");
    services::account_info::poll();
    core::watchdog::feed();
    phase("idle");
    return true;
  }

  // 5. Automations GET
  if (due(now, &s_lastAutomationPoll, AUTOMATION_POLL_INTERVAL_MS)) {
    phase("automations");
    services::automation::pollTransportNow();
    core::watchdog::feed();
    phase("idle");
    return true;
  }

  // 6. Telemetry drain (at most 1 batch POST per step; keep draining on next tick if backlog remains)
  if (registered && core::telemetry_queue::hasPending() &&
      timerReady(now, s_lastTelemetryDrain, TELEMETRY_DRAIN_INTERVAL_MS)) {
    phase("telemetry");
    const bool doneForNow = drainTelemetryOne();
    if (doneForNow) s_lastTelemetryDrain = now;
    core::watchdog::feed();
    phase("idle");
    return true;
  }

  // 7. Device FS sync
  if (registered && due(now, &s_lastFsPoll, DEVICE_FS_POLL_INTERVAL_MS)) {
    phase("device_fs");
    services::device_fs::poll();
    core::watchdog::feed();
    phase("idle");
    return true;
  }

  phase("idle");
  return false;
#endif
}

uint32_t lastHeartbeatMs() {
  portENTER_CRITICAL(&s_healthMux);
  const uint32_t t = s_lastHeartbeatSentMs;
  portEXIT_CRITICAL(&s_healthMux);
  return t;
}

bool ownedByAnotherAccount() { return ownedElsewhere(core::secrets::backendRequest().revision); }
NetState networkState() { return NetState(s_netState.load()); }
void setHealthProbe(bool enabled) {
  s_probeEnabled.store(enabled);
  Serial.printf("[net-probe] enabled=%u\n", enabled ? 1u : 0u);
}
bool healthProbe() { return s_probeEnabled.load(); }
void requestHealthProbe() { s_probeNeeded.store(true); }
bool networkAdmitted() {
  // Unknown (probe pending or disabled) keeps today's behaviour; only a
  // degraded/captive network is withheld.
  if (!s_probeEnabled.load()) return true;
  const NetState state = NetState(s_netState.load());
  return state == NetState::Usable || (state == NetState::Unknown && !s_withheld.load());
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
void setHealthProbeUrlForTest(const char* url) {
  snprintf(s_probeUrlOverride, sizeof(s_probeUrlOverride), "%s", url ? url : "");
  Serial.printf("[net-probe] url override=%s\n", s_probeUrlOverride[0] ? s_probeUrlOverride : "(backend)");
}
#endif

void printStatus(Print& out) {
  portENTER_CRITICAL(&s_healthMux);
  const char* current=s_phase;const uint32_t since=s_phaseSince;
  portEXIT_CRITICAL(&s_healthMux);
  out.printf("[net-status] phase=%s age_ms=%lu running=%u stop=%u\n",current,
             (unsigned long)(millis()-since),running(),stopRequested());
  const auto slot=background_network::admissionState();
  out.printf("[net-status] admission owned=%u paused=%u audio=%u install=%u reserve=%u peripheral=%u\n",
             slot.owned,slot.paused,slot.audio,slot.install,slot.reserve,slot.peripheralHolders);
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void printRegistrationRetryCheck(Print& out) {
  RegistrationRetry retry;
  const uint32_t now = millis();
  retry.onboarding(now);
  bool pass = retry.ready(now);
  const uint32_t first = retry.failed(now, -1);
  pass &= first == 1000 && !retry.ready(now+999) && retry.ready(now+1000);
  const uint32_t second = retry.failed(now+1000, -1);
  pass &= second == 2000 && !retry.ready(now+2999) && retry.ready(now+3000);
  const uint32_t normal = retry.failed(now+3000, -1);
  pass &= normal == 15000 && !retry.priority(now+3000);
  retry.success(); retry.onboarding(now);
  pass &= retry.failed(now, 401) == 15000 && !retry.priority(now);
  retry.success(); retry.onboarding(now);
  pass &= retry.failed(now, 429, 60000) == 60000 && !retry.priority(now);
  retry.onboarding(now+1);
  pass &= !retry.ready(now+59999) && retry.ready(now+60000);
  pass &= retryAfterMs("60") == 60000 && retryAfterMs("bad") == 0;
  out.printf("[registration-policy-test] pass=%u retry_ms=%lu,%lu,%lu auth_fast=0 rate_limit_ms=60000 simulated=1\n",
    pass, (unsigned long)first, (unsigned long)second, (unsigned long)normal);
}
#endif

void setHealthSnapshot(const char* json) {
  portENTER_CRITICAL(&s_healthMux);
  strlcpy(s_healthJson, json ? json : "", sizeof(s_healthJson));
  ++s_healthSequence;
  s_healthPending = true;
  portEXIT_CRITICAL(&s_healthMux);
  services::net_actor::wake();
}

}  // namespace net_poll
}  // namespace services
