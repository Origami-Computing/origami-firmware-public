#!/usr/bin/env python3
"""Host behavioral and contract test for M1 (BUG-1, BUG-2A, BUG-2C, BUG-2D).

Compiles the real src/services/phone_link.cpp against deterministic stubs in a
temporary directory and exercises hello/device.state, account.verify (fast path,
BLE-paused Core-0 handoff, error codes, reconnect replay), setup.sync, and
post-photo-drain BLE resume without premature auto-finish. Also verifies M1
wiring contracts in account_info, net_poll, tutorial_app, and main_menu.
"""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def find_arduino_json_include() -> Path:
    for candidate in sorted((ROOT / ".pio/libdeps").glob("*/ArduinoJson/src")):
        if (candidate / "ArduinoJson.h").is_file():
            return candidate
    raise RuntimeError("ArduinoJson header directory not found under .pio/libdeps")


def run_phone_link_cpp_suite() -> None:
    arduino_json_inc = find_arduino_json_include()
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)

        def write(rel: str, text: str) -> None:
            p = temp / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding="utf-8")

        write(
            "Arduino.h",
            """#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
extern uint32_t g_nowMs;
inline uint32_t millis() { return g_nowMs; }
struct SerialStub {
  template<class... T> void printf(const char*, T...) {}
  void print(const char*) {}
  void println(const char*) {}
  void flush() {}
};
extern SerialStub Serial;
struct EspStub {
  int restarts = 0;
  void restart() { ++restarts; }
};
extern EspStub ESP;
""",
        )
        write(
            "esp_heap_caps.h",
            """#pragma once
#include <stdlib.h>
#include <stdint.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
inline void* heap_caps_malloc(size_t n, unsigned) { return malloc(n); }
inline void heap_caps_free(void* p) { free(p); }
inline size_t heap_caps_get_free_size(unsigned) { return 65536; }
inline size_t heap_caps_get_largest_free_block(unsigned) { return 32768; }
inline void heap_caps_print_heap_info(unsigned) {}
""",
        )
        write(
            "mbedtls/sha256.h",
            """#pragma once
#include <stddef.h>
#include <stdint.h>
struct mbedtls_sha256_context { int dummy; };
inline void mbedtls_sha256_init(mbedtls_sha256_context*) {}
inline void mbedtls_sha256_starts(mbedtls_sha256_context*, int) {}
inline void mbedtls_sha256_update(mbedtls_sha256_context*, const unsigned char*, size_t) {}
inline void mbedtls_sha256_finish(mbedtls_sha256_context*, unsigned char out[32]) {
  for (int i = 0; i < 32; ++i) out[i] = 0;
}
inline void mbedtls_sha256_free(mbedtls_sha256_context*) {}
""",
        )
        write("core/menu_config.h", '#pragma once\n#define BLE_DEVICE_NAME "Kami"\n')
        # Agent relay tunnel: a single-threaded FIFO stand-in for FreeRTOS
        # message buffers (whole-message semantics), and the outbox lookup.
        write(
            "freertos/FreeRTOS.h",
            """#pragma once
#include <stddef.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
inline void portENTER_CRITICAL(portMUX_TYPE*) {}
inline void portEXIT_CRITICAL(portMUX_TYPE*) {}
""",
        )
        write(
            "freertos/message_buffer.h",
            """#pragma once
#include <deque>
#include <string>
#include <string.h>
struct StaticMessageBuffer_t {};
struct FakeMessageBuffer { size_t capacity; size_t used = 0; std::deque<std::string> q; };
typedef FakeMessageBuffer* MessageBufferHandle_t;
inline MessageBufferHandle_t xMessageBufferCreateStatic(size_t bytes, unsigned char*, StaticMessageBuffer_t*) {
  return new FakeMessageBuffer{bytes};
}
inline size_t xMessageBufferSpacesAvailable(MessageBufferHandle_t b) { return b->capacity - b->used; }
inline size_t xMessageBufferSend(MessageBufferHandle_t b, const void* data, size_t n, int) {
  if (n + sizeof(size_t) > b->capacity - b->used) return 0;
  b->q.emplace_back(static_cast<const char*>(data), n); b->used += n + sizeof(size_t); return n;
}
inline size_t xMessageBufferReceive(MessageBufferHandle_t b, void* out, size_t cap, int) {
  if (b->q.empty() || b->q.front().size() > cap) return 0;
  const size_t n = b->q.front().size(); memcpy(out, b->q.front().data(), n);
  b->used -= n + sizeof(size_t); b->q.pop_front(); return n;
}
""",
        )
        write(
            "services/video_hotspot.h",
            """#pragma once
#include <stddef.h>
#include <stdint.h>
namespace services { namespace video_hotspot {
constexpr size_t kMaxItems = 4;
enum class StartResult : uint8_t { Accepted, Busy, Invalid, NotFound, LowBattery, Memory, Unavailable };
inline const char* startResultName(StartResult) { return "unavailable"; }
inline StartResult start(const char* const*, size_t, bool, const char**, bool = false) { return StartResult::Unavailable; }
inline void cancel(const char*) {}
inline bool active() { return false; }
inline bool stopNow(const char*, uint32_t) { return true; }
inline void serviceUi(uint32_t) {}
inline bool takeEvent(char*, size_t) { return false; }
}}
""",
        )
        write(
            "services/agent_coordination.h",
            "#pragma once\nnamespace services { namespace agent_coordination { inline bool isSessionActive() { return false; } }}\n",
        )
        write(
            "services/outbox.h",
            """#pragma once
#include <stddef.h>
namespace services { namespace outbox {
inline bool getClientMediaIdByPath(const char*, char* out, size_t cap) { if (cap) out[0] = 0; return false; }
}}
""",
        )
        write("hal/hal_io.h", "#pragma once\nnamespace hal { namespace io { inline bool backlightReadback() { return true; } }}\n")
        write("esp_attr.h", "#pragma once\n#define RTC_NOINIT_ATTR\n")
        write("esp_system.h", "#pragma once\ninline void esp_restart() {}\n")
        write(
            "services/peripheral_reservation.h",
            """#pragma once
#include <stdint.h>
namespace services { namespace background_network {
struct PeripheralReservation {
  enum class Result { Acquired, PeripheralBusy, AgentBusy, Pending };
  Result acquire(bool = false, uint32_t = 5000) { return Result::Acquired; }
  void release() {}
};
}}
""",
        )
        write(
            "core/device_id.h",
            """#pragma once
namespace core { namespace device {
inline const char* firmwareVersion() { return "0.1.238-test"; }
inline const char* id() { return "dev-1234"; }
}}
""",
        )
        write(
            "core/board_time.h",
            """#pragma once
extern bool g_timeSynced;
namespace core { namespace time {
inline bool isSynced() { return g_timeSynced; }
enum class Source : unsigned char { Unset, Retained, Network, Phone };
inline Source source() { return g_timeSynced ? Source::Network : Source::Unset; }
inline const char* sourceName(Source) { return "network"; }
inline bool setFromPhone(long long) { return false; }
inline bool setTimezoneFromPhone(const char*) { return true; }
inline const char* timezonePosix() { return "PST8PDT,M3.2.0,M11.1.0"; }
}}
""",
        )
        write(
            "core/secrets.h",
            """#pragma once
#include <stdint.h>
struct MockSecrets {
  char url[64] = "https://staging.example";
  char apiKey[64] = "api_key_123";
  char token[64] = "dev_token_123";
  uint32_t revision = 7;
  int wifiCount = 1;
};
extern MockSecrets g_secrets;
namespace core { namespace secrets {
struct BackendConfig { char url[64]; char apiKey[64]; };
struct BackendRequest { BackendConfig backend; char token[64]; uint32_t revision; };
inline BackendConfig backendConfig() {
  BackendConfig c{};
  snprintf(c.url, sizeof(c.url), "%s", g_secrets.url);
  snprintf(c.apiKey, sizeof(c.apiKey), "%s", g_secrets.apiKey);
  return c;
}
inline BackendRequest backendRequest() {
  BackendRequest r{};
  r.backend = backendConfig();
  snprintf(r.token, sizeof(r.token), "%s", g_secrets.token);
  r.revision = g_secrets.revision;
  return r;
}
inline int wifiNetworkCount() { return g_secrets.wifiCount; }
inline const char* wifiNetworkSSID(int i) { return i == 0 ? "HomeWiFi" : nullptr; }
inline bool hasDeviceToken() { return g_secrets.token[0] != 0; }
inline bool linkAccountIfUnlinked(const char*, const char*, bool* accepted) {
  if (accepted) *accepted = true;
  return true;
}
}}
""",
        )
        write(
            "core/wifi_qr_parser.h",
            """#pragma once
namespace core { namespace wifi_qr {
struct Credentials { char ssid[33]; char pass[65]; };
}}
""",
        )
        write(
            "core/app_store_qr.h",
            """#pragma once
namespace core { namespace app_store {
struct Download { char code[8]; char url[192]; char sha256[65]; };
inline bool parse(const char*, Download&) { return false; }
}}
""",
        )
        write(
            "services/video_upload_accounts.h",
            """#pragma once
#include <stdio.h>
extern bool g_identityKnown;
extern char g_adoptedOwner[65];
extern int g_adoptCalls;
namespace services { namespace video_upload_accounts {
inline bool identityKnown() { return g_identityKnown; }
inline void phoneIdentity(char (&key)[65], char (&owner)[65]) {
  snprintf(key, sizeof(key), "%s", "1111");
  snprintf(owner, sizeof(owner), "%s", g_adoptedOwner[0] ? g_adoptedOwner : g_identityKnown ? "2222" : "");
}
template<class Request> inline bool adoptLinkedOwner(const Request&, const char* owner) {
  ++g_adoptCalls; snprintf(g_adoptedOwner, sizeof(g_adoptedOwner), "%s", owner); return true;
}
}}
""",
        )
        write(
            "services/net_poll.h",
            (ROOT / "include/services/net_poll.h").read_text(encoding="utf-8"),
        )
        write(
            "services/uploads.h",
            """#pragma once
#include <stdint.h>
struct QueueItem { char id[32]; char type[8]; char filePath[96]; char mimeType[24]; char fileName[32]; uint32_t capturedAtUnix = 0; };
struct UploadQueue {
  struct Counts { int pending = 0; int active = 0; };
  Counts c{};
  Counts counts() const { return c; }
  bool phoneRoute() const { return false; }
  bool claimForPhone(QueueItem&, bool = true) { return false; }
  void phoneTransferDone(const char*, bool, uint32_t = 5000) {}
  bool markDeliveredByPhone(const char*) { return true; }
};
extern UploadQueue g_uploadQueue;
namespace services { namespace uploads {
inline UploadQueue* readyQueue() { return &g_uploadQueue; }
inline bool accountLinked() { return true; }
}}
""",
        )
        write(
            "services/wifi_qr_session.h",
            """#pragma once
#include <stdint.h>
#include "core/wifi_qr_parser.h"
namespace services { namespace wifi_qr {
struct Session {
  enum class Startup { Pending, Ready, Busy };
  enum class Join { Accepted, Rejected, Wait };
  static Session& instance() { static Session s; return s; }
  uint32_t mockId = 0;
  uint32_t id() const { return mockId; }
  Startup pollBegin(bool = false) { mockId = 1; return Startup::Ready; }
  void cancelPendingBegin() { mockId = 0; }
  Join join(const core::wifi_qr::Credentials&, uint32_t) { return Join::Accepted; }
  bool releaseStopped() { mockId = 0; return true; }
};
}}
""",
        )
        write(
            "widgets/storage.h",
            """#pragma once
#include <stdint.h>
#include <stddef.h>
namespace services { namespace custom_apps {
constexpr size_t kPackageBytes = 1024 * 1024;
enum class Result { Ok, Failed };
struct Catalog {
  struct Entry { struct { char id[32]; } identity; char name[32]; } entries[1];
  size_t count = 0;
};
inline bool validId(const char* s) { return s && s[0]; }
inline const char* resultName(Result r) { return r == Result::Ok ? "ok" : "failed"; }
}}
namespace widgets { namespace storage {
enum class Operation { Catalog };
struct DownloadProgress { enum class Phase { Idle, Downloading, Installing } phase = Phase::Idle; int percent = -1; };
inline uint32_t request(Operation) { return 0; }
inline uint32_t requestReceived(const uint8_t*, size_t, const char*, const char*) { return 0; }
inline uint32_t requestDownload(const char*) { return 0; }
inline DownloadProgress downloadProgress(uint32_t) { return {}; }
inline bool take(uint32_t, services::custom_apps::Result&, void* = nullptr, services::custom_apps::Catalog* = nullptr) { return false; }
inline void abandon(uint32_t) {}
}}
""",
        )
        write(
            "hal/hal_power.h",
            """#pragma once
#include <stdint.h>
namespace hal { namespace power {
struct Status { uint8_t battery_percent = 85; bool usb = false; };
inline Status read() { return {}; }
inline bool charging(const Status&) { return false; }
}}
""",
        )
        write(
            "hal/hal_sd.h",
            """#pragma once
#include <stddef.h>
#include <stdint.h>
namespace hal { namespace sd {
struct StreamReader { size_t size = 0; };
inline bool openStream(const char*, StreamReader*) { return false; }
inline size_t readStream(StreamReader*, uint8_t*, size_t) { return 0; }
inline void closeStream(StreamReader*) {}
inline bool fileInfo(const char*, size_t& b, uint32_t& m) { b = 1; m = 1; return true; }
}}
""",
        )
        write("services/gallery_receipt.h", """#pragma once
#include <stdint.h>
namespace services { namespace gallery_receipt {
enum class Ownership { Unavailable, SentHere, Unowned, Mine, Declined, Foreign };
inline bool tracked(const char*) { return false; }
inline Ownership classify(const char*, bool) { return Ownership::Mine; }
inline bool claimUnowned(const char*) { return true; }
inline bool remember(const char*, uint32_t, uint32_t) { return true; }
}}
""")
        write("services/kami_location.h", """#pragma once
#include <stddef.h>
#include <stdint.h>
namespace services { namespace kami_location {
struct Fix { bool known = false; char reason[24] = ""; double lat = 0, lon = 0; float accuracy = 0; bool precise = false; bool exact = false; uint64_t atMs = 0; };
inline void setPhoneConnected(bool) {}
inline bool nextOutgoing(char*, size_t) { return false; }
inline bool onPhoneResult(uint32_t, const Fix&) { return false; }
}}
""")
        write("services/media_upload_index.h", """#pragma once
namespace services { namespace media_upload_index { inline bool forget(const char*) { return true; } } }
""")
        write(
            "hal/hal_ble.h",
            """#pragma once
#include <stddef.h>
#include <stdint.h>
#include <vector>
namespace hal { namespace ble {
constexpr size_t kLinkFrameMax = 514;
struct LinkStatus {
  bool connected = false;
  bool encrypted = false;
  uint16_t mtu = 200;
  uint32_t epoch = 0;
};
enum class LinkSend : uint8_t { Sent, Busy, Closed };
LinkStatus linkStatus();
const char* advertisedName();
size_t takeLinkFrame(uint8_t* out, size_t capacity, uint32_t* epoch);
LinkSend sendLink(const uint8_t* frame, size_t length);
bool started();
bool controllerActive();
bool suspended();
int bondCount();
bool init(const char* device_name);
void suspend();
uint32_t memoryDeferredSince();
size_t controllerBlockBytes();
bool clearBonds();
}}
""",
        )
        write(
            "services/background_network.h",
            """#pragma once
#include <stdint.h>
namespace services { namespace background_network {
class RadioPause {
public:
  enum class Result : uint8_t { Acquired, Busy };
  Result acquire(uint32_t = 0) { return Result::Acquired; }
  void release() {}
};
}}
""",
        )
        write(
            "freertos/FreeRTOS.h",
            "#pragma once\n#include <stdint.h>\n#ifndef pdMS_TO_TICKS\n#define pdMS_TO_TICKS(x) (x)\n#endif\n"
            "typedef int portMUX_TYPE;\n#define portMUX_INITIALIZER_UNLOCKED 0\n"
            "inline void portENTER_CRITICAL(portMUX_TYPE*) {}\ninline void portEXIT_CRITICAL(portMUX_TYPE*) {}\n",
        )
        write(
            "freertos/task.h",
            "#pragma once\n#include <stdint.h>\ninline void vTaskDelay(uint32_t) {}\n",
        )
        write(
            "hal/hal_wifi.h",
            """#pragma once
#include <stddef.h>
#include <stdint.h>
namespace hal { namespace wifi {
enum class WifiNeed:unsigned char{VideoUpload=1,Ota=2,Setup=4};inline void setWifiNeeded(WifiNeed,bool){}inline void setPhoneCarries(bool){}inline bool parkedForPhone(){return false;}
enum class QrPhase : uint8_t { Preparing, Scanning, Connecting, Joined, Failed };
enum class QrError : uint8_t { None, NetworkNotFound, Authentication, Timeout, NoIp, NetworksFull, SaveFailed, Radio };
struct QrStatus { uint32_t id = 0; QrPhase phase = QrPhase::Preparing; QrError error = QrError::None; };
struct PhoneNetwork { char ssid[33]; int8_t rssi; bool secure; };
constexpr int kPhoneNetworksMax = 30;
bool connected();
bool suspended();
void stop();
void restore();
const char* getSTASSID();
bool taskBooted();
void applyModemSleepPolicy();
void setPhoneSession(bool active);
void pausePhoneBle(bool paused);
void scheduleRestore();
void stop();
bool requestPhoneScan();
int staCredentialCount();
int takePhoneScan(PhoneNetwork* out, int max);
QrStatus qrStatus();
}}
""",
        )
        write(
            "main.cpp",
            r"""
#include <Arduino.h>
#include <ArduinoJson.h>
#include <assert.h>
#include <string>
#include <vector>
#include <cstring>

#include "core/phone_link_frame.h"
#include "services/phone_link.h"
#include "services/net_poll.h"
#include "hal/hal_ble.h"
#include "hal/hal_wifi.h"
#include "services/uploads.h"
#include "core/secrets.h"

uint32_t g_nowMs = 1000;
SerialStub Serial;
EspStub ESP;
bool g_timeSynced = false;
bool g_identityKnown = false;
char g_adoptedOwner[65] = {};
int g_adoptCalls = 0;
MockSecrets g_secrets;
UploadQueue g_uploadQueue;

// Mock HAL state
static hal::ble::LinkStatus g_linkStatus{true, true, 200, 1};
static bool g_bleStarted = true;
static bool g_bleControllerActive = true;
static bool g_bleSuspended = false;
static bool g_wifiConnected = true;
static bool g_wifiSuspended = false;
static int g_wifiStops = 0, g_wifiRestores = 0;
static bool g_bleNeedsWifiStop = false;
static bool g_phoneSession = false;
static hal::wifi::QrStatus g_qrStatus{};
static std::vector<bool> g_pauseLog;
static std::vector<std::vector<uint8_t>> g_rxFrames;
static std::vector<std::string> g_txMessages;
static core::phone_link::Reassembler g_txAsm(new char[4096], 4096);
static uint16_t g_rxSeq = 0;

// Mock net_poll verification state
static int g_verifyReqCount = 0;
static int g_verifyClearedCount = 0;
static uint32_t g_verifySeq = 0;
static services::net_poll::VerifyStatus g_verifyStatus{};

namespace services { namespace net_poll {
bool ownedByAnotherAccount() { return false; }
void requestOnboardingRegistration() {}
uint32_t requestOnboardingVerification() {
  ++g_verifyReqCount;
  if (++g_verifySeq == 0u) ++g_verifySeq;
  g_verifyStatus = { VerifyOutcome::Pending, 0, g_verifySeq };
  return g_verifySeq;
}
VerifyStatus onboardingVerificationStatus() { return g_verifyStatus; }
void clearOnboardingVerification() {
  ++g_verifyClearedCount;
  g_verifyStatus = { VerifyOutcome::Idle, 0, 0 };
}
}}

namespace hal {
namespace ble {
LinkStatus linkStatus() { return g_linkStatus; }
int bondCount() { return 1; }
const char* advertisedName() { return "Kami-TEST"; }
size_t takeLinkFrame(uint8_t* out, size_t capacity, uint32_t* epoch) {
  if (g_rxFrames.empty()) return 0;
  auto frame = g_rxFrames.front();
  g_rxFrames.erase(g_rxFrames.begin());
  if (frame.size() > capacity) return 0;
  memcpy(out, frame.data(), frame.size());
  if (epoch) *epoch = g_linkStatus.epoch;
  return frame.size();
}
LinkSend sendLink(const uint8_t* frame, size_t length) {
  if (!g_linkStatus.connected) return LinkSend::Closed;
  core::phone_link::Header h{};
  assert(core::phone_link::parseHeader(frame, length, h));
  const auto res = g_txAsm.feed(h.type, h.flags & core::phone_link::kMore,
                                frame + core::phone_link::kHeaderBytes,
                                length - core::phone_link::kHeaderBytes);
  if (res == core::phone_link::Reassembler::Result::Complete) {
    g_txMessages.emplace_back(g_txAsm.message(), g_txAsm.length());
    g_txAsm.reset();
  }
  return LinkSend::Sent;
}
bool started() { return g_bleStarted; }
bool controllerActive() { return g_bleControllerActive; }
bool suspended() { return g_bleSuspended; }
bool init(const char*) {
  if (g_bleNeedsWifiStop && !g_wifiSuspended) return false;
  g_bleControllerActive = true;
  g_bleStarted = true;
  return true;
}
void suspend() { g_bleStarted = false; }
uint32_t memoryDeferredSince() { return 0; }
size_t controllerBlockBytes() { return 0x7800 + 256; }
int g_bleBondClears = 0;
bool clearBonds() {
  if (!g_bleControllerActive) return false;
  ++g_bleBondClears;
  return true;
}
}
namespace wifi {
bool connected() { return g_wifiConnected && !g_wifiSuspended; }
bool suspended() { return g_wifiSuspended; }
void stop() { ++g_wifiStops; g_wifiSuspended = true; }
void restore() { ++g_wifiRestores; g_wifiSuspended = false; }
const char* getSTASSID() { return "HomeWiFi"; }
bool taskBooted() { return true; }
void applyModemSleepPolicy() {}
void setPhoneSession(bool active) { g_phoneSession = active; }
void pausePhoneBle(bool paused) {
  g_pauseLog.push_back(paused);
  if (paused) {
    g_bleStarted = false;
    g_linkStatus.connected = false;
    ++g_linkStatus.epoch;
  }
}
void scheduleRestore() {}
bool requestPhoneScan() { return false; }
int staCredentialCount() { return 0; }
int takePhoneScan(PhoneNetwork*, int) { return -1; }
QrStatus qrStatus() { return g_qrStatus; }
}
}

static void pushRequest(uint32_t id, const char* op, const char* argsJson = "{}") {
  std::string msg = std::string("{\"id\":") + std::to_string(id) + ",\"op\":\"" + op + "\",\"args\":" + argsJson + "}";
  const size_t maxChunk = core::phone_link::jsonChunk(g_linkStatus.mtu);
  size_t off = 0;
  while (off < msg.size()) {
    size_t n = msg.size() - off;
    if (n > maxChunk) n = maxChunk;
    const bool more = (off + n) < msg.size();
    std::vector<uint8_t> frame(core::phone_link::kHeaderBytes + n);
    core::phone_link::writeHeader(frame.data(), core::phone_link::Request, more ? core::phone_link::kMore : 0, g_rxSeq++);
    memcpy(frame.data() + core::phone_link::kHeaderBytes, msg.data() + off, n);
    g_rxFrames.push_back(std::move(frame));
    off += n;
  }
}

static void tick(uint32_t dtMs = 20, int steps = 1) {
  for (int i = 0; i < steps; ++i) {
    g_nowMs += dtMs;
    services::phone_link::service(g_nowMs);
  }
}

static JsonDocument popMsg(const char* label = "") {
  if (g_txMessages.empty()) {
    fprintf(stderr, "popMsg empty at: %s (now=%u connected=%d out_pending?)\n", label, g_nowMs, (int)g_linkStatus.connected);
  }
  assert(!g_txMessages.empty());
  JsonDocument d;
  auto err = deserializeJson(d, g_txMessages.front());
  assert(err == DeserializationError::Ok);
  g_txMessages.erase(g_txMessages.begin());
  return d;
}

// Mock hooks state
static bool g_setupActive = true;
static bool g_setupDone = false;
static bool g_setupVisible = true;
static const char* g_setupPhase = "leap_idle";
static const char* g_coveredBy = "none";
static std::string g_lesson = "none";
static int g_finishCalls = 0;
static std::string g_lastSyncPhase;
static std::string g_lastSyncLesson;
static bool g_lastSyncCompleted = false;
static services::phone_link::SyncStatus g_syncReturn = services::phone_link::SyncStatus::Ok;

int main() {
  services::phone_link::Hooks hooks{};
  hooks.openConnect = []() {
    services::phone_link::openVisit(services::phone_link::Visit::Connect); return true;
  };
  hooks.leap = [](uint32_t) { g_setupPhase = "leap_idle"; g_lesson = "none"; return true; };
  hooks.lessons = []() { g_setupPhase = "controls"; g_lesson = "press_a"; return true; };
  hooks.photo = []() { g_setupPhase = "photo"; g_coveredBy = "camera"; g_lesson = "none"; return true; };
  hooks.finish = []() { ++g_finishCalls; g_setupDone = true; g_setupPhase = "done"; g_coveredBy = "none"; g_lesson = "done"; return true; };
  hooks.setupActive = []() { return g_setupActive; };
  hooks.setupDone = []() { return g_setupDone; };
  hooks.setupVisible = []() { return g_setupVisible; };
  hooks.setupPhase = []() { return g_setupPhase; };
  hooks.coveredBy = []() { return g_coveredBy; };
  hooks.lesson = []() { return g_lesson.c_str(); };
  hooks.sync = [](const char* phase, bool completed, const char* lesson) -> services::phone_link::SyncOutcome {
    g_lastSyncPhase = phase ? phase : "";
    g_lastSyncLesson = lesson ? lesson : "";
    g_lastSyncCompleted = completed;
    if (g_syncReturn != services::phone_link::SyncStatus::Ok) {
      return { g_syncReturn, "mock sync error" };
    }
    if (completed || !strcmp(phase, "done")) {
      g_setupDone = true; g_setupPhase = "done"; g_coveredBy = "none"; g_lesson = "done";
    } else if (!strcmp(phase, "leap_idle")) {
      g_setupPhase = "leap_idle"; g_coveredBy = "none"; g_lesson = "none";
    } else if (!strcmp(phase, "controls")) {
      const bool alreadyInLesson = !strcmp(g_setupPhase, "controls") && g_lesson != "none" && g_lesson != "done";
      g_setupPhase = "controls"; g_coveredBy = "none";
      if (!alreadyInLesson && !(g_lesson == "done" && lesson && lesson[0])) {
        g_lesson = (lesson && lesson[0]) ? lesson : "press_a";
      }
    } else if (!strcmp(phase, "photo")) {
      g_setupPhase = "photo"; g_coveredBy = "camera"; g_lesson = "none";
    }
    return { services::phone_link::SyncStatus::Ok, nullptr };
  };
  services::phone_link::configure(hooks);

  // Initial service pass establishes connected session
  tick(20, 1);

  // 1. BUG-2A: hello and device.state include setup_phase, covered_by, lesson, account.verified, time_synced
  g_coveredBy = "menu";
  g_setupPhase = "controls";
  g_lesson = "menu_back";
  g_identityKnown = false;
  g_timeSynced = false;
  pushRequest(1, "hello", "{\"app\":\"ios\",\"v\":1}");
  tick(20, 2);
  {
    auto d = popMsg();
    assert(d["id"] == 1 && d["ok"] == true);
    auto r = d["result"];
    assert(!strcmp(r["setup"] | "", "in_setup"));
    assert(!strcmp(r["setup_phase"] | "", "controls"));
    assert(!strcmp(r["covered_by"] | "", "menu"));
    assert(!strcmp(r["lesson"] | "", "menu_back"));
    assert(r["account"]["linked"] == true);
    assert(r["account"]["verified"] == false);
    assert(r["time_synced"] == false);
  }
  g_identityKnown = true;
  g_timeSynced = true;
  g_coveredBy = "none";
  g_setupPhase = "leap_idle";
  g_lesson = "none";
  pushRequest(2, "device.state");
  tick(20, 2);
  {
    auto d = popMsg();
    assert(d["id"] == 2 && d["ok"] == true);
    auto r = d["result"];
    assert(!strcmp(r["setup_phase"] | "", "leap_idle"));
    assert(!strcmp(r["covered_by"] | "", "none"));
    assert(!strcmp(r["lesson"] | "", "none"));
    assert(r["account"]["verified"] == true);
    assert(r["time_synced"] == true);
  }

  // 2. BUG-1: account.verify fast path when identityKnown && timeSynced
  pushRequest(3, "account.verify");
  tick(20, 2);
  {
    auto r = popMsg();
    assert(r["id"] == 3 && r["ok"] == true);
    assert(r["result"]["verified"] == true);
    assert(r["result"]["time_synced"] == true);
    auto ev = popMsg();
    assert(!strcmp(ev["ev"] | "", "account.status"));
    assert(!strcmp(ev["phase"] | "", "verified"));
    assert(g_pauseLog.empty());
  }

  // 3. BUG-1: account.verify async path (unverified -> respond verified:false first -> pause BLE -> Core-0 -> resume BLE + retained ev)
  g_identityKnown = false;
  g_timeSynced = false;
  g_pauseLog.clear();
  pushRequest(4, "account.verify");
  tick(20, 1);
  {
    // Response verified:false MUST arrive BEFORE BLE is paused
    auto r = popMsg();
    assert(r["id"] == 4 && r["ok"] == true);
    assert(r["result"]["verified"] == false);
    assert(g_pauseLog.empty());
  }
  tick(20, 6);  // >= 80 ms flush hold
  assert(g_pauseLog.size() == 1 && g_pauseLog[0] == true);
  assert(g_verifyReqCount == 1);
  // Core-0 registration completes mid-verify (bumping backendRequest().revision) and then profile check succeeds (200)
  ++g_secrets.revision;
  g_identityKnown = true;
  g_timeSynced = true;
  g_verifyStatus = { services::net_poll::VerifyOutcome::Verified, 200, g_verifySeq };
  tick(20, 1);
  assert(g_pauseLog.size() == 2 && g_pauseLog[1] == false);
  assert(g_verifyClearedCount == 1);
  // Reconnect delivers retained ev: account.status { phase: "verified" } after 800ms grace
  g_linkStatus.connected = true;
  ++g_linkStatus.epoch;
  g_bleStarted = true;
  tick(20, 1);
  tick(900, 1);
  {
    auto ev = popMsg();
    assert(!strcmp(ev["ev"] | "", "account.status"));
    assert(!strcmp(ev["phase"] | "", "verified"));
    assert(ev["error"].isNull());
  }

  // 4. BUG-1: error mapping (403 -> unverified, 401 -> auth, clock -> clock, net -> network, timeout -> timeout)
  struct ErrCase { services::net_poll::VerifyOutcome outcome; int http; const char* err; };
  ErrCase cases[] = {
    { services::net_poll::VerifyOutcome::Unverified, 403, "unverified" },
    { services::net_poll::VerifyOutcome::Unverified, 401, "auth" },
    { services::net_poll::VerifyOutcome::ClockTimeout, 0, "clock" },
    { services::net_poll::VerifyOutcome::NetworkError, -1, "network" },
  };
  uint32_t reqId = 10;
  for (const auto& c : cases) {
    g_identityKnown = false;
    g_pauseLog.clear();
    pushRequest(reqId, "account.verify");
    tick(20, 1);
    auto r = popMsg();
    assert(r["id"] == reqId && r["ok"] == true && r["result"]["verified"] == false);
    tick(20, 6);
    assert(g_pauseLog.size() == 1 && g_pauseLog[0] == true);
    g_verifyStatus = { c.outcome, c.http, g_verifySeq };
    tick(20, 1);
    assert(g_pauseLog.size() == 2 && g_pauseLog[1] == false);
    g_linkStatus.connected = true; ++g_linkStatus.epoch; g_bleStarted = true;
    tick(20, 1); tick(900, 1);
    auto ev = popMsg();
    assert(!strcmp(ev["ev"] | "", "account.status"));
    assert(!strcmp(ev["phase"] | "", "failed"));
    assert(!strcmp(ev["error"] | "", c.err));
    ++reqId;
  }

  // Timeout case (~32s; must not time out at 24.5s)
  g_identityKnown = false;
  g_pauseLog.clear();
  pushRequest(20, "account.verify");
  tick(20, 1);
  (void)popMsg();
  tick(20, 6);
  assert(g_pauseLog.size() == 1 && g_pauseLog[0] == true);
  tick(24500, 1);
  assert(g_pauseLog.size() == 1);
  tick(8000, 1);
  assert(g_pauseLog.size() == 2 && g_pauseLog[1] == false);
  g_linkStatus.connected = true; ++g_linkStatus.epoch; g_bleStarted = true;
  tick(20, 1); tick(900, 1);
  {
    auto ev = popMsg();
    assert(!strcmp(ev["phase"] | "", "failed"));
    assert(!strcmp(ev["error"] | "", "timeout"));
  }

  // Phone session stays active across BLE-paused account.verify even when setupActive() is false
  g_setupActive = false;
  g_setupDone = false;
  g_identityKnown = false;
  g_pauseLog.clear();
  pushRequest(21, "account.verify");
  tick(20, 1);
  (void)popMsg();
  tick(20, 6);
  assert(g_pauseLog.size() == 1 && g_pauseLog[0] == true);
  assert(!g_linkStatus.connected);
  assert(g_phoneSession);
  g_identityKnown = true;
  g_timeSynced = true;
  g_verifyStatus = { services::net_poll::VerifyOutcome::Verified, 200, g_verifySeq };
  tick(20, 1);
  assert(g_pauseLog.size() == 2 && g_pauseLog[1] == false);
  assert(g_phoneSession);
  g_linkStatus.connected = true; ++g_linkStatus.epoch; g_bleStarted = true;
  tick(20, 1); tick(900, 1);
  {
    auto ev = popMsg();
    assert(!strcmp(ev["ev"] | "", "account.status"));
    assert(!strcmp(ev["phase"] | "", "verified"));
  }
  g_setupActive = true;

  // 5. BUG-1: wifi.join does NOT pause BLE
  g_pauseLog.clear();
  pushRequest(30, "wifi.join", "{\"ssid\":\"Home\",\"pass\":\"secret123\"}");
  tick(20, 3);
  {
    auto r = popMsg("wifi.join resp"); assert(r["id"] == 30 && r["ok"] == true);
    auto ev = popMsg("wifi.join connecting"); assert(!strcmp(ev["ev"] | "", "wifi.status") && !strcmp(ev["phase"] | "", "connecting"));
  }
  g_qrStatus = { 1, hal::wifi::QrPhase::Scanning, hal::wifi::QrError::None };
  tick(20, 2);
  g_qrStatus = { 1, hal::wifi::QrPhase::Joined, hal::wifi::QrError::None };
  tick(20, 3);
  {
    auto ev = popMsg("wifi.join joined"); assert(!strcmp(ev["ev"] | "", "wifi.status") && !strcmp(ev["phase"] | "", "joined"));
    assert(g_pauseLog.empty());
  }

  // 6. BUG-2C + photo uploading feedback: photo.taken flushes BEFORE BLE pauses,
  //    then photo drain resumes BLE and does NOT auto-finish setup
  g_pauseLog.clear();
  g_finishCalls = 0;
  g_setupDone = false;
  g_uploadQueue.c = { 1, 0 };  // photo queued
  services::phone_link::notePhotoTaken(42, nullptr);
  {
    auto ev = popMsg("photo.taken before pause");
    assert(!strcmp(ev["ev"] | "", "photo.taken"));
    assert(ev["id"] == 42);
    assert(g_pauseLog.empty());  // BLE stays up until photo.taken flushes
  }
  tick(20, 20);  // >= 350 ms notify grace window
  assert(g_pauseLog.size() == 1 && g_pauseLog[0] == true);
  g_uploadQueue.c = { 0, 0 };  // drained
  tick(20, 1);
  assert(g_pauseLog.size() == 2 && g_pauseLog[1] == false);
  assert(g_finishCalls == 0);
  assert(!g_setupDone);

  // Reconnect for setup.sync checks
  g_linkStatus.connected = true; ++g_linkStatus.epoch; g_bleStarted = true;
  tick(20, 1); tick(900, 1);
  while (!g_txMessages.empty()) (void)popMsg();

  // 7. BUG-2A: setup.sync transitions & photo precondition gate & idempotent done
  g_identityKnown = false;
  g_timeSynced = false;
  pushRequest(40, "setup.sync", "{\"phase\":\"photo\",\"completed\":false}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 40");
    assert(r["id"] == 40 && r["ok"] == false && !strcmp(r["error"] | "", "unavailable"));
  }

  g_identityKnown = true;
  g_timeSynced = true;
  pushRequest(41, "setup.sync", "{\"phase\":\"photo\",\"completed\":false}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 41");
    assert(r["id"] == 41 && r["ok"] == true);
    assert(!strcmp(r["result"]["setup_phase"] | "", "photo"));
    assert(!strcmp(r["result"]["covered_by"] | "", "camera"));
  }

  pushRequest(42, "setup.sync", "{\"phase\":\"leap_idle\",\"completed\":false}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 42");
    assert(r["id"] == 42 && r["ok"] == true);
    assert(!strcmp(r["result"]["setup_phase"] | "", "leap_idle"));
    assert(!strcmp(r["result"]["covered_by"] | "", "none"));
  }

  pushRequest(43, "setup.sync", "{\"phase\":\"done\",\"completed\":true}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 43");
    assert(r["id"] == 43 && r["ok"] == true);
    assert(!strcmp(r["result"]["setup"] | "", "done"));
    assert(!strcmp(r["result"]["setup_phase"] | "", "done"));
    assert(!strcmp(r["result"]["covered_by"] | "", "none"));
  }

  // Idempotent repeat when setupDone() is already true
  pushRequest(44, "setup.sync", "{\"phase\":\"done\",\"completed\":true}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 44");
    assert(r["id"] == 44 && r["ok"] == true);
    assert(!strcmp(r["result"]["setup"] | "", "done"));
    assert(!strcmp(r["result"]["setup_phase"] | "", "done"));
    assert(!strcmp(r["result"]["covered_by"] | "", "none"));
  }

  // 8. Lesson replay must be cleared on setup.sync transitions out of controls
  //    ("leap_idle", "photo", "done") and via clearLesson() so BLE reconnects
  //    do not replay a stale ev:lesson.
  auto reconnectAndCollect = [&]() {
    g_linkStatus.connected = false;
    ++g_linkStatus.epoch;
    tick(20, 1);
    g_linkStatus.connected = true;
    ++g_linkStatus.epoch;
    g_bleStarted = true;
    tick(20, 1);
    tick(900, 1);
  };

  // Baseline: mid-lesson reconnect DOES replay the current lesson.
  g_setupDone = false;
  g_setupActive = true;
  g_setupPhase = "controls";
  g_coveredBy = "none";
  g_identityKnown = true;
  g_timeSynced = true;
  services::phone_link::publishLesson("press_a");
  tick(20, 1);
  {
    auto ev = popMsg("lesson baseline");
    assert(!strcmp(ev["ev"] | "", "lesson"));
    assert(!strcmp(ev["page"] | "", "press_a"));
  }
  reconnectAndCollect();
  {
    auto ev = popMsg("lesson mid-lesson reconnect replay");
    assert(!strcmp(ev["ev"] | "", "lesson"));
    assert(!strcmp(ev["page"] | "", "press_a"));
  }

  // Transition to leap_idle clears cached lesson.
  services::phone_link::publishLesson("press_b");
  tick(20, 1);
  (void)popMsg("lesson press_b");
  pushRequest(45, "setup.sync", "{\"phase\":\"leap_idle\",\"completed\":false}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 45 leap_idle");
    assert(r["id"] == 45 && r["ok"] == true);
  }
  reconnectAndCollect();
  assert(g_txMessages.empty());

  // Transition to photo clears cached lesson.
  g_setupPhase = "controls";
  services::phone_link::publishLesson("spin_c");
  tick(20, 1);
  (void)popMsg("lesson spin_c");
  pushRequest(46, "setup.sync", "{\"phase\":\"photo\",\"completed\":false}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 46 photo");
    assert(r["id"] == 46 && r["ok"] == true);
  }
  reconnectAndCollect();
  assert(g_txMessages.empty());

  // Transition to done clears cached lesson (even with reply text cached).
  g_setupPhase = "controls";
  services::phone_link::publishLesson("done", "Nice to meet you!");
  tick(20, 1);
  (void)popMsg("lesson done");
  pushRequest(47, "setup.sync", "{\"phase\":\"done\",\"completed\":true}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 47 done");
    assert(r["id"] == 47 && r["ok"] == true);
  }
  reconnectAndCollect();
  assert(g_txMessages.empty());

  // Idempotent done (setupDone() == true) and direct clearLesson() clear cached lesson.
  services::phone_link::publishLesson("talk");
  tick(20, 1);
  (void)popMsg("lesson talk");
  pushRequest(48, "setup.sync", "{\"phase\":\"done\",\"completed\":true}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync 48 idempotent done");
    assert(r["id"] == 48 && r["ok"] == true);
  }
  reconnectAndCollect();
  assert(g_txMessages.empty());

  services::phone_link::publishLesson("menu");
  tick(20, 1);
  (void)popMsg("lesson menu");
  services::phone_link::clearLesson();
  reconnectAndCollect();
  assert(g_txMessages.empty());

  // 9. Home lessons protocol: lesson field in hello/setup.sync, restart -> "none",
  //    optional lesson resume in setup.sync, never pulling backwards, and "done".
  g_setupDone = false;
  g_setupActive = true;
  g_setupPhase = "leap_idle";
  g_coveredBy = "none";
  g_lesson = "none";
  pushRequest(50, "hello", "{\"app\":\"ios\",\"v\":1}");
  tick(20, 2);
  {
    auto r = popMsg("hello after restart");
    assert(r["id"] == 50 && r["ok"] == true);
    assert(!strcmp(r["result"]["lesson"] | "", "none"));
  }
  // Phone sends setup.sync controls with lesson="home" to resume after restart.
  pushRequest(51, "setup.sync", "{\"phase\":\"controls\",\"completed\":false,\"lesson\":\"home\"}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync resume home");
    assert(r["id"] == 51 && r["ok"] == true);
    assert(g_lastSyncLesson == "home");
    assert(!strcmp(r["result"]["setup_phase"] | "", "controls"));
    assert(!strcmp(r["result"]["lesson"] | "", "home"));
  }
  // Kami advances to menu_back; stale setup.sync with lesson="home" must NOT pull it backwards.
  g_lesson = "menu_back";
  pushRequest(52, "setup.sync", "{\"phase\":\"controls\",\"completed\":false,\"lesson\":\"home\"}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync no backwards");
    assert(r["id"] == 52 && r["ok"] == true);
    assert(!strcmp(r["result"]["lesson"] | "", "menu_back"));
  }
  // Lessons finished while phone was away: hello reports "done", stale resume keeps "done".
  g_setupPhase = "leap_idle";
  g_lesson = "done";
  pushRequest(53, "hello", "{\"app\":\"ios\",\"v\":1}");
  tick(20, 2);
  {
    auto r = popMsg("hello lessons done");
    assert(r["id"] == 53 && r["ok"] == true);
    assert(!strcmp(r["result"]["lesson"] | "", "done"));
  }
  pushRequest(54, "setup.sync", "{\"phase\":\"controls\",\"completed\":false,\"lesson\":\"open_menu\"}");
  tick(20, 2);
  {
    auto r = popMsg("setup.sync done not pulled backwards");
    assert(r["id"] == 54 && r["ok"] == true);
    assert(!strcmp(r["result"]["lesson"] | "", "done"));
  }

  g_setupDone = true;
  g_linkStatus.connected = true;
  g_linkStatus.encrypted = true;
  const int clearsBeforePrepare = hal::ble::g_bleBondClears;
  pushRequest(60, "connect.prepare", "{}"); tick(20, 2);
  assert(popMsg("prepare from Home")["ok"] == true);
  assert(hal::ble::g_bleBondClears == clearsBeforePrepare);  // active connect.prepare keeps current bond
  pushRequest(61, "leap.begin", "{\"land_in_ms\":900}"); tick(20, 2);
  assert(popMsg("confirmed landing")["ok"] == true);
  assert(services::phone_link::visitLeapAt() != 0);
  services::phone_link::closeVisit();
  pushRequest(62, "account.link", "{\"backend\":\"https://wrong.example\",\"api_key\":\"example\"}"); tick(20, 2);
  assert(popMsg("reject wrong backend")["ok"] == false);
  g_setupDone = false;
  pushRequest(63, "connect.prepare", "{}"); tick(20, 2);
  assert(popMsg("do not bypass fresh setup")["ok"] == false);
  assert(services::phone_link::visitState() == services::phone_link::VisitState::Closed);
  {
    // The phone that hands Kami its key stated its account tag in hello: Kami
    // records it as the key's owner at once (uploads need no Wi-Fi profile).
    const bool knownBefore = g_identityKnown;
    g_identityKnown = false;   // a freshly switched account: Kami has no verified owner yet
    const char* tag = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    std::string hello = std::string("{\"app\":\"ios\",\"v\":1,\"account\":{\"owner\":\"") + tag + "\"}}";
    pushRequest(66, "hello", hello.c_str()); tick(20, 2); (void)popMsg("hello with account tag");
    assert(g_adoptCalls == 0);   // hello alone adopts nothing
    pushRequest(67, "account.link", "{\"api_key\":\"example\",\"device_token\":\"tok\"}"); tick(20, 2);
    assert(popMsg("link with phone token")["ok"] == true);
    assert(!strcmp(popMsg("linked event")["phase"] | "", "linked"));
    assert(g_adoptCalls == 1 && !strcmp(g_adoptedOwner, tag));
    g_adoptedOwner[0] = 0;
    // The app proves its account only after Kami's hello reply carries an
    // owner field: an empty one asks for it, and the repeated hello arrives
    // after account.link. It is adopted then too.
    pushRequest(68, "hello", "{\"app\":\"ios\",\"v\":1}"); tick(20, 2);
    { auto r = popMsg("hello asks for the owner");  assert(r["result"]["account"]["owner"].is<const char*>()); }
    pushRequest(69, "hello", hello.c_str()); tick(20, 2); (void)popMsg("repeated hello with tag");
    assert(g_adoptCalls == 2 && !strcmp(g_adoptedOwner, tag));
    g_adoptedOwner[0] = 0;
    g_identityKnown = knownBefore;
  }

  // 10. Visit recovery & bond clearing policy:
  //     - User Visit::Connect clears BLE bonds (immediately if controllerActive, or right after
  //       recovery if !controllerActive).
  //     - Visit::Apps, Visit::WiFi, and active connect.prepare preserve existing BLE bonds.
  g_bleStarted = false;
  g_bleControllerActive = false;
  g_bleNeedsWifiStop = true;
  g_wifiSuspended = false;
  g_wifiStops = g_wifiRestores = 0;
  const int clearsBeforeRecovery = hal::ble::g_bleBondClears;
  services::phone_link::openVisit(services::phone_link::Visit::Connect);
  assert(hal::ble::g_bleBondClears == clearsBeforeRecovery);  // deferred until controller recovers
  tick(20, 2);
  assert(services::phone_link::visitState() == services::phone_link::VisitState::Ready);
  assert(g_bleStarted && g_bleControllerActive);
  assert(g_wifiStops == 1 && g_wifiRestores == 1 && !g_wifiSuspended);
  assert(hal::ble::g_bleBondClears == clearsBeforeRecovery + 1);
  services::phone_link::closeVisit();
  g_bleNeedsWifiStop = false;

  // Immediate bond clear on Visit::Connect when controller is already active.
  g_bleStarted = false;
  services::phone_link::openVisit(services::phone_link::Visit::Connect);
  assert(hal::ble::g_bleBondClears == clearsBeforeRecovery + 2);
  tick(20, 2);
  assert(hal::ble::g_bleBondClears == clearsBeforeRecovery + 2);  // not cleared twice
  services::phone_link::closeVisit();

  // Visit::Apps and Visit::WiFi must NOT clear bonds.
  g_bleStarted = false;
  services::phone_link::openVisit(services::phone_link::Visit::Apps);
  tick(20, 2);
  assert(hal::ble::g_bleBondClears == clearsBeforeRecovery + 2);
  services::phone_link::closeVisit();

  g_bleStarted = false;
  services::phone_link::openVisit(services::phone_link::Visit::WiFi);
  tick(20, 2);
  assert(hal::ble::g_bleBondClears == clearsBeforeRecovery + 2);
  services::phone_link::closeVisit();

  // 11. Agent relay lifetime across hello:
  //     - In-session hello polls (relay_open: true) preserve an open relay and epoch.
  //     - Fresh app launches (relay_open: false) close an orphaned relay.
  //     - Older iOS builds (omitting relay_open) preserve an open relay on higher
  //       in-session request IDs (id > relayOpenId) and close it on restarted IDs (id <= relayOpenId).
  g_linkStatus.connected = true;
  g_linkStatus.encrypted = true;
  g_bleStarted = true;
  tick(20, 2);
  while (!g_txMessages.empty()) (void)popMsg();
  pushRequest(70, "agent.relay", "{\"open\":true}"); tick(20, 2);
  assert(popMsg("relay open 70")["ok"] == true);
  assert(services::phone_link::agentRelayOpen());
  const uint32_t relayEpoch1 = services::phone_link::agentRelayEpoch();
  pushRequest(71, "hello", "{\"app\":\"ios\",\"v\":1,\"relay\":true,\"relay_open\":true}"); tick(20, 2);
  assert(popMsg("hello relay_open true")["ok"] == true);
  assert(services::phone_link::agentRelayOpen());
  assert(services::phone_link::agentRelayEpoch() == relayEpoch1);
  pushRequest(72, "hello", "{\"app\":\"ios\",\"v\":1,\"relay\":true,\"relay_open\":false}"); tick(20, 2);
  assert(popMsg("hello relay_open false")["ok"] == true);
  assert(!services::phone_link::agentRelayOpen());
  assert(services::phone_link::agentRelayEpoch() != relayEpoch1);
  pushRequest(73, "agent.relay", "{\"open\":true}"); tick(20, 2);
  assert(popMsg("relay reopen 73")["ok"] == true);
  assert(services::phone_link::agentRelayOpen());
  const uint32_t relayEpoch2 = services::phone_link::agentRelayEpoch();
  // Legacy iOS in-session poll (omits relay_open, id 74 > 73): preserves open relay.
  pushRequest(74, "hello", "{\"app\":\"ios\",\"v\":1,\"relay\":true}"); tick(20, 2);
  assert(popMsg("hello legacy in-session")["ok"] == true);
  assert(services::phone_link::agentRelayOpen());
  assert(services::phone_link::agentRelayEpoch() == relayEpoch2);
  // Legacy iOS process restart (omits relay_open, id reset to 1 <= 73): closes orphaned relay.
  pushRequest(1, "hello", "{\"app\":\"ios\",\"v\":1,\"relay\":true}"); tick(20, 2);
  assert(popMsg("hello legacy restarted")["ok"] == true);
  assert(!services::phone_link::agentRelayOpen());

  // 12. Deterministic non-colliding queue uplink handles across reboot/deep sleep:
  //     - Always >= 1000 and <= 0x7FFFFFFF (never overlaps raw photo sequence IDs).
  //     - Identical file metadata + owner produces the same handle for byte-offset resume.
  //     - Different file path, size, mtime, timestamp, or account owner yields a distinct handle.
  const uint32_t h1 = services::phone_link::queueUplinkHandle("/photos/IMG_00001.jpg", 97233, 100, 1797626929, "ownerA");
  const uint32_t h1Again = services::phone_link::queueUplinkHandle("/photos/IMG_00001.jpg", 97233, 100, 1797626929, "ownerA");
  const uint32_t h2 = services::phone_link::queueUplinkHandle("/photos/IMG_00002.jpg", 120411, 200, 1797634000, "ownerA");
  const uint32_t hSameNameNewSize = services::phone_link::queueUplinkHandle("/photos/IMG_00001.jpg", 110500, 100, 1797626929, "ownerA");
  const uint32_t hSameFileNewOwner = services::phone_link::queueUplinkHandle("/photos/IMG_00001.jpg", 97233, 100, 1797626929, "ownerB");
  assert(h1 >= 1000u && h1 < 0x7FFFFFFFu);
  assert(h2 >= 1000u && h2 < 0x7FFFFFFFu);
  assert(h1 == h1Again);
  assert(h1 != h2);
  assert(h1 != hSameNameNewSize);
  assert(h1 != hSameFileNewOwner);

  // 13. Bluetooth sleep keep-awake policy (shouldKeepAwake):
  //     - Idle background BLE link + passive polls (hello, device.state, relay.status, wifi.scan)
  //       must NOT keep Kami awake.
  //     - Active foreground phone visit keeps Kami awake for up to kVisitKeepAwakeMs (6 min);
  //       passive polls do not extend the cap, while physical input (noteUserInput) does.
  //     - Active operations (e.g. wifi.join) keep Kami awake while in flight.
  services::phone_link::closeVisit();
  g_linkStatus.connected = true;
  g_linkStatus.encrypted = true;
  g_bleStarted = true;
  tick(20, 2);
  while (!g_txMessages.empty()) (void)popMsg();
  assert(services::phone_link::connected());
  assert(!services::phone_link::shouldKeepAwake(g_nowMs));
  pushRequest(80, "hello", "{\"app\":\"ios\",\"v\":1,\"relay\":true}"); tick(20, 2); (void)popMsg("idle hello");
  pushRequest(81, "device.state", "{}"); tick(20, 2); (void)popMsg("idle device.state");
  pushRequest(82, "relay.status", "{\"upstream\":true}"); tick(20, 2); (void)popMsg("idle relay.status");
  assert(!services::phone_link::shouldKeepAwake(g_nowMs));

  // Open foreground visit (Join Wi-Fi) while connected: awake for 6 min.
  services::phone_link::openVisit(services::phone_link::Visit::WiFi);
  tick(20, 1);
  assert(services::phone_link::shouldKeepAwake(g_nowMs));
  const uint32_t visitStart = g_nowMs;
  // Advance 3 min and send passive polls: must NOT extend the 6-min cap.
  g_nowMs = visitStart + 180000u;
  pushRequest(83, "hello", "{\"app\":\"ios\",\"v\":1}"); tick(20, 2); (void)popMsg("visit hello");
  pushRequest(84, "device.state", "{}"); tick(20, 2); (void)popMsg("visit device.state");
  assert(services::phone_link::shouldKeepAwake(g_nowMs));
  // Past 6 min from visit open -> visit keep-awake expires.
  g_nowMs = visitStart + services::phone_link::kVisitKeepAwakeMs + 100u;
  assert(!services::phone_link::shouldKeepAwake(g_nowMs));
  // Physical user input resets the 6-min visit cap.
  services::phone_link::noteUserInput(g_nowMs);
  assert(services::phone_link::shouldKeepAwake(g_nowMs));
  g_nowMs += services::phone_link::kVisitKeepAwakeMs + 1u;
  assert(!services::phone_link::shouldKeepAwake(g_nowMs));
  // Active wifi.join keeps Kami awake even after visit closes, until idle.
  services::phone_link::closeVisit();
  assert(!services::phone_link::shouldKeepAwake(g_nowMs));
  pushRequest(85, "wifi.join", "{\"ssid\":\"TestNet\",\"pass\":\"secret123\"}");
  tick(10, 1);
  assert(services::phone_link::shouldKeepAwake(g_nowMs));

  return 0;
}
""",
        )

        compiler = shutil.which("c++") or shutil.which("g++") or "c++"
        exe = temp / "phone_link_test"
        subprocess.run(
            [
                compiler,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Wno-unused-parameter",
                f"-I{temp}",
                f"-I{ROOT / 'include'}",
                f"-I{arduino_json_inc}",
                str(ROOT / "src/services/phone_link.cpp"),
                str(temp / "main.cpp"),
                "-o",
                str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


def run_net_poll_cpp_suite() -> None:
    arduino_json_inc = find_arduino_json_include()
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)

        def write(rel: str, text: str) -> None:
            p = temp / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding="utf-8")

        write(
            "Arduino.h",
            """#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <string>
extern uint32_t g_nowMs;
inline uint32_t millis() { return g_nowMs; }
struct String {
  std::string s;
  size_t pos = 0;
  String() = default;
  String(const char* p) : s(p ? p : "") {}
  String(const std::string& v) : s(v) {}
  const char* c_str() const { return s.c_str(); }
  size_t length() const { return s.size(); }
  bool startsWith(const char* p) const { return p && s.rfind(p, 0) == 0; }
  size_t write(uint8_t c) { s.push_back(char(c)); return 1; }
  size_t write(const uint8_t* p, size_t n) { s.append(reinterpret_cast<const char*>(p), n); return n; }
  int read() const { return -1; }
  size_t readBytes(char*, size_t) const { return 0; }
  int read() { return pos < s.size() ? static_cast<unsigned char>(s[pos++]) : -1; }
  size_t readBytes(char* buf, size_t n) {
    size_t avail = pos < s.size() ? s.size() - pos : 0;
    if (n > avail) n = avail;
    if (n) { memcpy(buf, s.data() + pos, n); pos += n; }
    return n;
  }
  String operator+(const String& o) const { return String(s + o.s); }
  String& operator+=(const char* p) { if (p) s += p; return *this; }
  bool operator==(const String& o) const { return s == o.s; }
  bool operator!=(const String& o) const { return s != o.s; }
};
class Print {
public:
  template<class... T> void printf(const char*, T...) {}
};
struct SerialStub : Print {
  void println(const char*) {}
};
extern SerialStub Serial;
struct EspStub {
  size_t getFreeHeap() { return 65536; }
};
extern EspStub ESP;
""",
        )
        write(
            "freertos/FreeRTOS.h",
            """#pragma once
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
inline void portENTER_CRITICAL(portMUX_TYPE*) {}
inline void portEXIT_CRITICAL(portMUX_TYPE*) {}
""",
        )
        write("freertos/task.h", "#pragma once\n")
        write("esp_random.h", "#pragma once\n#include <stdint.h>\ninline uint32_t esp_random() { return 1; }\n")
        write(
            "esp_heap_caps.h",
            """#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
inline void* heap_caps_malloc(size_t n, unsigned) { return malloc(n); }
inline void heap_caps_free(void* p) { free(p); }
""",
        )
        write(
            "WiFiClient.h",
            """#pragma once
#include <stdint.h>
#include <stddef.h>
struct WiFiClient {
  virtual ~WiFiClient() = default;
  virtual int connect(const char*, uint16_t, int32_t) { return 0; }
  virtual size_t write(const uint8_t*, size_t) { return 0; }
  virtual int available() { return 0; }
  virtual uint8_t connected() { return 0; }
  virtual void stop() {}
};
""",
        )
        write(
            "WiFiClientSecure.h",
            """#pragma once
#include "WiFiClient.h"
struct WiFiClientSecure : public WiFiClient {
  void setHandshakeTimeout(int) {}
  int lastError(char* buf, size_t len) { if (buf && len) buf[0] = 0; return 0; }
};
""",
        )
        write(
            "HTTPClient.h",
            """#pragma once
#include <Arduino.h>
#include "WiFiClient.h"
constexpr int HTTPC_DISABLE_FOLLOW_REDIRECTS = 0;
struct HTTPClient {
  void setConnectTimeout(int) {}
  void setTimeout(int) {}
  bool begin(WiFiClient&, const String&) { return false; }
  void collectHeaders(const char*[], int) {}
  void addHeader(const char*, const char*) {}
  void addHeader(const char*, const String&) {}
  int POST(const String&) { return -1; }
  int GET() { return -1; }
  void setFollowRedirects(int) {}
  String header(const char*) { return ""; }
  String getString() { return ""; }
  int getSize() { return -1; }
  void end() {}
};
""",
        )
        write("services/tls_trust.h", "#pragma once\nnamespace services { namespace tls { template<class T> inline void useRootBundle(T&) {} }}")
        write("services/net_actor.h", "#pragma once\nnamespace services { namespace net_actor { inline void wake() {} }}")
        write(
            "services/account_info.h",
            (ROOT / "include/services/account_info.h").read_text(encoding="utf-8"),
        )
        write(
            "services/video_upload_accounts.h",
            "#pragma once\nextern bool g_identityKnown;\nnamespace services { namespace video_upload_accounts { inline bool identityKnown() { return g_identityKnown; } }}",
        )
        write(
            "services/agent_coordination.h",
            "#pragma once\n#include <stdint.h>\nnamespace services { namespace agent_coordination { struct BackgroundIoScope {}; struct TransportPause { bool acquire(uint32_t = 0) { return true; } }; inline bool isSessionActive() { return false; } }}",
        )
        write(
            "services/automation.h",
            "#pragma once\nnamespace services { namespace automation { inline void pollTransportNow() {} }}",
        )
        write(
            "services/device_fs.h",
            "#pragma once\nnamespace services { namespace device_fs { inline void poll() {} }}",
        )
        write(
            "services/background_network.h",
            """#pragma once
#include <stdint.h>
namespace services { namespace background_network {
struct PeriodicWork {
  bool tryEnter(bool = false, bool = true) { return true; }
  static bool hasTlsDmaFloor() { return true; }
  static bool shouldYield() { return false; }
};
struct AdmissionState { bool owned=false, paused=false, audio=false, install=false, reserve=false; unsigned peripheralHolders=0; };
inline AdmissionState admissionState() { return {}; }
}}
""",
        )
        write("core/device_id.h", '#pragma once\nnamespace core { namespace device { inline const char* id() { return "dev-1234"; } inline const char* firmwareVersion() { return "0.1.238"; } }}')
        write(
            "core/board_time.h",
            """#pragma once
#include <stdint.h>
extern bool g_timeSynced;
namespace core { namespace time {
inline bool isSynced() { return g_timeSynced; }
inline void service(uint32_t) {}
}}
""",
        )
        write(
            "core/menu_config.h",
            """#pragma once
#define DEVICE_REGISTER_PATH "/api/device/register"
#define TELEMETRY_HEARTBEAT_PATH "/api/device/heartbeat"
#define TELEMETRY_LOGS_PATH "/api/device/logs"
#define TELEMETRY_CRASH_PATH "/api/device/crash"
#define AUTOMATION_POLL_INTERVAL_MS 0u
#define TELEMETRY_DRAIN_INTERVAL_MS 0u
#define DEVICE_FS_POLL_INTERVAL_MS 0u
""",
        )
        write(
            "core/secrets.h",
            """#pragma once
#include <stdint.h>
#include <stdio.h>
struct MockNetSecrets {
  char url[64] = "https://staging.example";
  char apiKey[64] = "api_key_123";
  char token[64] = "";
  uint32_t revision = 4;
};
extern MockNetSecrets g_netSecrets;
namespace core { namespace secrets {
struct BackendConfig { char url[64]; char apiKey[64]; };
struct BackendRequest { BackendConfig backend; char token[64]; uint32_t revision; };
inline BackendConfig backendConfig() {
  BackendConfig c{};
  snprintf(c.url, sizeof(c.url), "%s", g_netSecrets.url);
  snprintf(c.apiKey, sizeof(c.apiKey), "%s", g_netSecrets.apiKey);
  return c;
}
inline BackendRequest backendRequest() {
  BackendRequest r{};
  r.backend = backendConfig();
  snprintf(r.token, sizeof(r.token), "%s", g_netSecrets.token);
  r.revision = g_netSecrets.revision;
  return r;
}
inline bool hasDeviceToken() { return g_netSecrets.token[0] != 0; }
inline bool setDeviceTokenFor(const BackendRequest&, const char* t) {
  snprintf(g_netSecrets.token, sizeof(g_netSecrets.token), "%s", t ? t : "");
  ++g_netSecrets.revision;
  return true;
}
}}
""",
        )
        write(
            "core/telemetry_queue.h",
            "#pragma once\n#define KIND_LOG 1\n#define KIND_VERBOSE 2\n#define KIND_USAGE 3\n#define KIND_CRASH 4\n#define TELEMETRY_BATCH_MAX 4\nnamespace core { namespace telemetry_queue { struct Item { int kind=0; char json[8]{}; }; struct Stats { unsigned long queued=0, droppedVerbose=0, droppedDurable=0; }; inline bool hasPending() { return false; } inline int snapshot(Item*, int) { return 0; } inline void ack(int) {} inline Stats stats() { return {}; } }}",
        )
        write("core/telemetry.h", '#pragma once\n#define LOGW(...)\n#define LOGI(...)\n')
        write("core/watchdog.h", '#pragma once\nnamespace core { namespace watchdog { inline void feed() {} }}')
        write("hal/hal_tasks.h", "#pragma once\n")
        write("hal/hal_wifi.h", "#pragma once\nnamespace hal { namespace wifi { inline bool connected() { return true; } inline void logCoexHeap(const char*) {} }}")
        write(
            "main.cpp",
            r"""
#include <Arduino.h>
#include <assert.h>
#include <vector>
#include "services/net_poll.h"
#include "services/account_info.h"
#include "core/secrets.h"
#include "net_poll_lifecycle.h"

uint32_t g_nowMs = 1000;
SerialStub Serial;
EspStub ESP;
bool g_timeSynced = true;
bool g_identityKnown = false;
MockNetSecrets g_netSecrets;

static std::vector<services::account_info::PollStatus> g_pollScript;
static int g_pollCalls = 0;

namespace services {
namespace account_info {
void poll() {}
PollStatus pollWithStatus(bool bypassCooldown) {
  assert(bypassCooldown);
  ++g_pollCalls;
  if (g_pollScript.empty()) return { PollOutcome::NetworkError, -1 };
  auto out = g_pollScript.front();
  g_pollScript.erase(g_pollScript.begin());
  if (out.outcome == PollOutcome::Verified) g_identityKnown = true;
  return out;
}
}
namespace net_poll {
namespace lifecycle {
bool enabled() { return true; }
StepScope::StepScope() : entered_(true) {}
StepScope::~StepScope() {}
}
bool start() { return true; }
bool running() { return true; }
bool stopRequested() { return false; }
}
}

int main() {
  using namespace services::net_poll;
  using PO = services::account_info::PollOutcome;

  // 1. Transient NetworkError on attempt 1 retries after 400ms cooldown and succeeds on attempt 2 -> Verified
  g_nowMs = 1000;
  g_pollCalls = 0;
  g_pollScript = { {PO::NetworkError, -1}, {PO::Verified, 200} };
  const uint32_t seq1 = requestOnboardingVerification();
  assert(seq1 != 0);
  assert(hasWorkDue(g_nowMs));
  assert(step(g_nowMs));
  assert(g_pollCalls == 1);
  assert(onboardingVerificationStatus().outcome == VerifyOutcome::Pending);
  assert(onboardingVerificationStatus().revision == seq1);
  // Cooldown (400ms): must NOT spin in hasWorkDue or step before cooldown expires
  g_nowMs += 200;
  assert(!hasWorkDue(g_nowMs));
  assert(!step(g_nowMs));
  assert(g_pollCalls == 1);
  // After cooldown (>= 400ms), retry runs and resolves to Verified immediately
  g_nowMs += 250;
  assert(hasWorkDue(g_nowMs));
  assert(step(g_nowMs));
  assert(g_pollCalls == 2);
  assert(onboardingVerificationStatus().outcome == VerifyOutcome::Verified);
  assert(onboardingVerificationStatus().httpStatus == 200);
  assert(onboardingVerificationStatus().revision == seq1);
  clearOnboardingVerification();

  // 2. Unverified (403) resolves immediately on attempt 1 without waiting
  g_nowMs = 5000;
  g_pollCalls = 0;
  g_pollScript = { {PO::Unverified, 403} };
  const uint32_t seq2 = requestOnboardingVerification();
  assert(hasWorkDue(g_nowMs));
  assert(step(g_nowMs));
  assert(g_pollCalls == 1);
  assert(onboardingVerificationStatus().outcome == VerifyOutcome::Unverified);
  assert(onboardingVerificationStatus().httpStatus == 403);
  assert(onboardingVerificationStatus().revision == seq2);
  clearOnboardingVerification();

  // 3. AuthError (401) resolves immediately on attempt 1 without waiting
  g_nowMs = 6000;
  g_pollCalls = 0;
  g_pollScript = { {PO::AuthError, 401} };
  const uint32_t seq3 = requestOnboardingVerification();
  assert(hasWorkDue(g_nowMs));
  assert(step(g_nowMs));
  assert(g_pollCalls == 1);
  assert(onboardingVerificationStatus().outcome == VerifyOutcome::Unverified);
  assert(onboardingVerificationStatus().httpStatus == 401);
  assert(onboardingVerificationStatus().revision == seq3);
  clearOnboardingVerification();

  // 4. Persistent NetworkError past 22000ms budget resolves to NetworkError
  g_nowMs = 10000;
  g_pollCalls = 0;
  g_pollScript = { {PO::NetworkError, -1} };
  const uint32_t seq4 = requestOnboardingVerification();
  g_nowMs += 22000;
  assert(hasWorkDue(g_nowMs));
  assert(step(g_nowMs));
  assert(g_pollCalls == 1);
  assert(onboardingVerificationStatus().outcome == VerifyOutcome::NetworkError);
  assert(onboardingVerificationStatus().httpStatus == -1);
  assert(onboardingVerificationStatus().revision == seq4);
  clearOnboardingVerification();

  return 0;
}
""",
        )

        compiler = shutil.which("c++") or shutil.which("g++") or "c++"
        exe = temp / "net_poll_test"
        subprocess.run(
            [
                compiler,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Wno-unused-parameter",
                f"-I{temp}",
                f"-I{ROOT / 'include'}",
                f"-I{ROOT / 'src/services'}",
                f"-I{arduino_json_inc}",
                str(ROOT / "src/services/net_poll.cpp"),
                str(temp / "main.cpp"),
                "-o",
                str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


def run_static_contract_checks() -> None:
    account_info = (ROOT / "src/services/account_info.cpp").read_text(encoding="utf-8")
    assert 'addHeader("X-Device-Id",core::device::id())' in account_info or 'addHeader("X-Device-Id", core::device::id())' in account_info
    assert 'filter["onboarding_status"]=true' in account_info or 'filter["onboarding_status"] = true' in account_info
    assert "bool onboardingCompleted()" in account_info
    assert "PollStatus pollWithStatus(bool bypassCooldown)" in account_info
    assert "8000u" in account_info
    assert "setConnectTimeout(8000)" in account_info
    assert "setTimeout(8000)" in account_info

    net_poll = (ROOT / "src/services/net_poll.cpp").read_text(encoding="utf-8")
    assert "uint32_t requestOnboardingVerification()" in net_poll
    assert "s_verifyActiveSeq" in net_poll
    assert "setConnectTimeout(8000)" in net_poll
    assert "setTimeout(8000)" in net_poll
    assert "setConnectTimeout(5000)" not in net_poll
    assert "kVerifyNetworkRetryBudgetMs = 22000u" in net_poll
    assert "(void)start();" in net_poll
    assert "VerifyStatus onboardingVerificationStatus()" in net_poll
    assert "services::account_info::pollWithStatus(true)" in net_poll
    assert "core::time::isSynced()" in net_poll
    assert net_poll.index("if (verifyPending)") < net_poll.index("if (needsReg")
    assert "s_registrationRetry.ready(now)" in net_poll[net_poll.index("if (needsReg"):]

    tutorial = (ROOT / "src/apps/tutorial_app.cpp").read_text(encoding="utf-8")
    assert "apps::agent::setOnboardingTalkMode(true)" in tutorial
    assert "apps::agent::setOnboardingTalkMode(false)" in tutorial
    # Regression guard: never auto-finish onboarding from server onboarding_status
    # while BLE is transiently paused (account.verify, Talk to Kami, photo upload).
    assert "services::account_info::onboardingCompleted()" not in tutorial
    assert "chordHeldMs()>=3000u" in tutorial
    assert "kPhoneGoneMs" in tutorial
    assert "phoneRecoveryPrompt" in tutorial
    assert "const char* phoneSetupPhase()" in tutorial
    assert "const char* phoneCoveredBy()" in tutorial
    assert "const char* phoneLesson()" in tutorial
    assert "phoneSync(const char* phase,bool completed,const char* lesson)" in tutorial

    exit_prompt = (ROOT / "include/ui/onboarding_exit_prompt.h").read_text(encoding="utf-8")
    assert "Finish on Kami" in exit_prompt
    assert "Set up on Kami" in exit_prompt

    main_menu = (ROOT / "src/main_menu.cpp").read_text(encoding="utf-8")
    assert "apps::tutorial::phoneSetupPhase" in main_menu
    assert "apps::tutorial::phoneCoveredBy" in main_menu
    assert "apps::tutorial::phoneLesson" in main_menu
    assert "apps::tutorial::phoneSync" in main_menu
    assert "services::phone_link::shouldKeepAwake(now)" in main_menu
    assert "services::phone_link::noteUserInput(now)" in main_menu
    assert "if (services::phone_link::connected()) services::notifyUserActivity();" not in main_menu

    phone_link = (ROOT / "src/services/phone_link.cpp").read_text(encoding="utf-8")
    assert "setup finished on Kami after the photo uploaded" not in phone_link


def main() -> None:
    run_phone_link_cpp_suite()
    run_net_poll_cpp_suite()
    run_static_contract_checks()
    print("PASS M1 phone_link + net_poll C++ behavioral suites + account_info/net_poll/tutorial contracts")


if __name__ == "__main__":
    main()
