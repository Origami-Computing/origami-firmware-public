#include "services/phone_link.h"
#include "services/kami_location.h"
#include "services/video_upload_accounts.h"
#include "services/gallery_receipt.h"
#include "services/media_upload_index.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>
#include <atomic>
#include <new>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/message_buffer.h>

#include "core/app_store_qr.h"
#include "core/board_time.h"
#include "core/device_id.h"
#include "core/menu_config.h"
#include "core/phone_link_frame.h"
#include "core/secrets.h"
#include "core/wifi_qr_parser.h"
#include "hal/hal_ble.h"
#include "hal/hal_power.h"
#include "hal/hal_sd.h"
#include "hal/hal_wifi.h"
#include "services/background_network.h"
#include "services/net_poll.h"
#include "services/outbox.h"
#include "services/video_hotspot.h"
#include "services/agent_coordination.h"
#include "services/peripheral_reservation.h"
#include "hal/hal_io.h"
#include <esp_attr.h>
#include <esp_system.h>
#include "services/uploads.h"
#include "services/wifi_qr_session.h"
#include "widgets/storage.h"

// Development-only Kami Link throughput bench (bench.* ops), compiled only
// where setup.reset is: USB dev input enabled, no release lockdown.
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
#define KAMI_LINK_BENCH 1
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

namespace services { namespace phone_link {
namespace {
namespace frame = core::phone_link;
namespace apps = services::custom_apps;
namespace jobs = widgets::storage;

constexpr size_t kOutBytes = 8192;           // queued responses/events
constexpr size_t kRequestSlots = 4;          // reassembled requests awaiting dispatch
constexpr unsigned kFramesPerPass = 16;      // rx frames drained per service()
// Notifications per service(): fill NimBLE's buffer until it reports Busy
// (mbuf pool full), bounded per pass. NimBLE has no "buffer freed" callback to
// drive sends from (BLE_GAP_EVENT_NOTIFY_TX fires synchronously inside the
// notify call), so the link keeps streaming between UI passes only from what
// is queued in the host; a 4-frame cap left the radio idle for most of a pass.
constexpr unsigned kNotifiesPerPass = 32;
constexpr size_t kSdBytesPerPass = 16 * 1024;
constexpr size_t kHashBytesPerPass = 32 * 1024;
constexpr size_t kMaxPhotoBytes = 4u * 1024u * 1024u;
constexpr uint32_t kProgressEvery = 64 * 1024;
constexpr unsigned kAckFrames = 8;            // app.recv after this many BLOB_IN frames
constexpr uint32_t kReceiveIdleMs = 15000;    // abandon an inbound app that stops arriving
uint32_t s_rebootAt = 0;
bool s_scanPending = false;   // wifi.scan accepted; wifi.networks follows
// D3: a scan asked while Wi-Fi is parked for the phone. The Setup Wi-Fi need
// brings the radio back; the scan starts once it can, or gives up after 20 s.
bool s_scanNeedsWifi = false;   // holds the Setup need until wifi.networks is sent
bool s_scanQueued = false;
uint32_t s_scanAskedAt = 0;
// The phone's Wi-Fi screen rescans every few seconds and then joins: Wi-Fi
// stays up for 60 s after the last wifi.scan, so later scans and the join
// do not find it parked again.
uint32_t s_scanHoldUntil = 0;

// PSRAM, allocated on the first phone connection and retained (no reallocation
// churn across reconnects; nothing here is borrowed by another task).
struct Buffers {
  char rx[frame::kMaxJson + 1];
  char requests[kRequestSlots][frame::kMaxJson + 1];
  char json[frame::kMaxJson + 1];
  uint8_t out[kOutBytes];  // [type][len lo][len hi][bytes]...
  uint8_t rxFrame[hal::ble::kLinkFrameMax];
  uint8_t txFrame[hal::ble::kLinkFrameMax];
};
Buffers* s_buf = nullptr;
frame::Reassembler s_rx{nullptr, 0};
Hooks s_hooks{};
uint32_t s_epoch = 0;
bool s_connected = false;
// Setup photo: Kami uploads it over Wi-Fi like any photo (the phone watches
// the account, as the web onboarding does). TLS needs the internal memory BLE
// holds during a phone session, so the link pauses after flushing `photo.taken`
// until the queue drains.
bool s_photoPaused = false;
bool s_photoPausePending = false;
uint32_t s_photoPausedAt = 0;
uint32_t s_photoPauseRequestedAt = 0;
uint32_t s_photoFlushedAt = 0;
constexpr uint32_t kPhotoPauseMaxMs = 180000;
constexpr uint32_t kPhotoPauseGraceMs = 350;
constexpr uint32_t kPhotoPauseFlushTimeoutMs = 1500;
uint32_t s_connectedAt = 0;
uint16_t s_mtu = 23;
uint16_t s_txSeq = 0;
size_t s_reqHead = 0, s_reqCount = 0;
size_t s_outLen = 0, s_outSent = 0;

void* psram(size_t bytes) { return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

bool ensureBuffers() {
  if (s_buf) return true;
  void* memory = psram(sizeof(Buffers));
  if (!memory) { Serial.println("[phone-link] buffer allocation failed"); return false; }
  s_buf = new (memory) Buffers{};
  s_rx = frame::Reassembler(s_buf->rx, sizeof(s_buf->rx));
  return true;
}

// ---- outbound JSON queue ----------------------------------------------------
bool enqueue(uint8_t type, const char* json, size_t length) {
  if (!s_buf || !s_connected || !length || length > frame::kMaxJson) return false;
  if (s_outLen + 3 + length > kOutBytes) {
    Serial.printf("[phone-link] outbound queue full; dropped type=%u bytes=%u\n", type, (unsigned)length);
    return false;
  }
  uint8_t* at = s_buf->out + s_outLen;
  at[0] = type; at[1] = uint8_t(length); at[2] = uint8_t(length >> 8);
  memcpy(at + 3, json, length);
  s_outLen += 3 + length;
  return true;
}
bool enqueueDoc(uint8_t type, const JsonDocument& doc) {
  if (!s_buf) return false;
  const size_t length = measureJson(doc);
  if (length > frame::kMaxJson) return false;
  serializeJson(doc, s_buf->json, sizeof(s_buf->json));
  return enqueue(type, s_buf->json, length);
}
void respond(uint32_t id, const JsonDocument& result) {
  JsonDocument doc;
  doc["id"] = id; doc["ok"] = true; doc["result"] = result;
  if (enqueueDoc(frame::Response, doc)) return;
  Serial.printf("[phone-link] response %lu dropped\n", (unsigned long)id);
  JsonDocument error;
  error["id"] = id; error["ok"] = false; error["error"] = "failed"; error["message"] = "response too large";
  enqueueDoc(frame::Response, error);
}
void respondEmpty(uint32_t id) {
  JsonDocument result; result.to<JsonObject>();
  respond(id, result);
}
void fail(uint32_t id, const char* code, const char* message) {
  JsonDocument doc;
  doc["id"] = id; doc["ok"] = false; doc["error"] = code; doc["message"] = message;
  enqueueDoc(frame::Response, doc);
}
void event(const JsonDocument& doc) { enqueueDoc(frame::Event, doc); }

// ---- outbound photo blob ----------------------------------------------------
struct OutBlob { uint8_t* data = nullptr; size_t size = 0, sent = 0; uint32_t id = 0; bool bench = false, uplink = false; } s_outBlob;
void releaseOutBlob() { heap_caps_free(s_outBlob.data); s_outBlob = OutBlob{}; }

// A join that finishes while the phone is away (or before the outbound queue
// flushes on disconnect) keeps its terminal status and re-sends on reconnect.
struct WifiResult {
  bool pending = false;
  bool inQueue = false;
  bool joined = false;
  char ssid[33] = "";
  const char* error = nullptr;
} s_wifiResult;

struct AccountResult {
  bool pending = false;
  bool inQueue = false;
  char phase[16] = "";
  const char* error = nullptr;
} s_accountResult;

#ifdef KAMI_LINK_BENCH
// ---- development throughput bench (docs/architecture/phone-link-protocol.md) --
// bench.tx streams BLOB_OUT with a deterministic pattern in one of three modes:
//   ui    - a PSRAM buffer through the photo.get path (until Busy, <= kNotifiesPerPass/pass)
//   burst - UI task, generated frames until NimBLE reports Busy, every pass
//   spin  - burst, but on Busy the UI task waits one tick and retries until
//           budget_ms (default 40) of the pass is used: approximates a sender
//           not limited by the UI pass rate, without a new task.
// bench.rx counts BLOB_IN frames drained by the UI task (kFramesPerPass/pass).
enum class BenchMode : uint8_t { Ui, Burst, Spin };
struct Bench {
  bool pending = false;    // response queued; start once it is flushed
  bool active = false;
  BenchMode mode = BenchMode::Ui;
  size_t bytes = 0, sent = 0;
  uint16_t mtu = 23, seq = 0;
  uint32_t budgetMs = 40;
  uint32_t startUs = 0, endUs = 0, frames = 0, busy = 0, passes = 0;
  // bench.rx
  bool rxActive = false;
  size_t rxBytes = 0, rxExpected = 0, rxReceived = 0;
  uint32_t rxFirstUs = 0, rxLastUs = 0, rxLastMs = 0, rxFrames = 0, rxGaps = 0, rxDropBase = 0, rxPasses = 0;
} s_bench;
inline uint8_t benchByte(size_t offset) { return uint8_t(offset ^ (offset >> 8) ^ (offset >> 16)); }
size_t benchFrame(uint8_t* tx, size_t offset, size_t total, uint16_t mtu, uint16_t seq, size_t* chunkOut) {
  size_t chunk = total - offset;
  if (chunk > frame::blobChunk(mtu)) chunk = frame::blobChunk(mtu);
  frame::writeHeader(tx, frame::BlobOut, offset + chunk < total ? frame::kMore : 0, seq);
  frame::writeU32(tx + frame::kHeaderBytes, uint32_t(offset));
  uint8_t* out = tx + frame::kHeaderBytes + frame::kOffsetBytes;
  for (size_t i = 0; i < chunk; ++i) out[i] = benchByte(offset + i);
  *chunkOut = chunk;
  return frame::kHeaderBytes + frame::kOffsetBytes + chunk;
}
void fillLink(JsonObject out) {
  const auto p = hal::ble::linkParams();
  out["tuning"] = hal::ble::linkTuning();
  out["phy_tx"] = p.txPhy; out["phy_rx"] = p.rxPhy;
  out["interval_us"] = uint32_t(p.interval) * 1250u;
  out["latency"] = p.latency; out["timeout_ms"] = uint32_t(p.timeout) * 10u;
  out["dle_tx"] = p.txOctets; out["dle_rx"] = p.rxOctets;
  out["mtu"] = s_mtu;
}
const char* benchModeName(BenchMode mode) {
  return mode == BenchMode::Ui ? "ui" : mode == BenchMode::Burst ? "burst" : "spin";
}
void benchFinish(const char* error) {
  const uint32_t us = s_bench.endUs - s_bench.startUs;
  JsonDocument doc;
  doc["ev"] = "bench.done"; doc["mode"] = benchModeName(s_bench.mode);
  doc["bytes"] = uint32_t(s_bench.sent); doc["frames"] = s_bench.frames;
  doc["us"] = us; doc["busy"] = s_bench.busy; doc["passes"] = s_bench.passes;
  doc["chunk"] = uint32_t(frame::blobChunk(s_bench.mtu));
  if (error) doc["error"] = error;
  fillLink(doc["link"].to<JsonObject>());
  Serial.printf("[bench] tx mode=%s bytes=%u frames=%lu us=%lu kBps=%lu busy=%lu passes=%lu%s%s\n",
                benchModeName(s_bench.mode), (unsigned)s_bench.sent, (unsigned long)s_bench.frames,
                (unsigned long)us, (unsigned long)(us ? uint64_t(s_bench.sent) * 1000000ull / us / 1024ull : 0),
                (unsigned long)s_bench.busy, (unsigned long)s_bench.passes, error ? " error=" : "", error ? error : "");
  hal::ble::logLinkParams("bench");
  s_bench.active = false;
  event(doc);
}
// UI task, once the request's response has been flushed.
void benchStart() {
  s_bench.pending = false;
  s_bench.active = true;
  s_bench.sent = s_bench.frames = s_bench.busy = s_bench.passes = 0;
  s_bench.startUs = s_bench.endUs = 0;
  s_bench.mtu = s_mtu;
  s_bench.seq = s_txSeq;
  Serial.printf("[bench] tx start mode=%s bytes=%u chunk=%u\n", benchModeName(s_bench.mode),
                (unsigned)s_bench.bytes, (unsigned)frame::blobChunk(s_mtu));
  hal::ble::logLinkParams("bench start");
  if (s_bench.mode == BenchMode::Ui) {
    uint8_t* data = static_cast<uint8_t*>(psram(s_bench.bytes));
    if (!data) { benchFinish("memory"); return; }
    for (size_t i = 0; i < s_bench.bytes; ++i) data[i] = benchByte(i);
    s_outBlob.data = data; s_outBlob.size = s_bench.bytes; s_outBlob.sent = 0; s_outBlob.bench = true;
  }
}
// UI task, every pass while active.
void benchService() {
  if (!s_bench.active) return;
  ++s_bench.passes;
  if (s_bench.mode == BenchMode::Ui || s_outLen) return;
  uint8_t* tx = s_buf->txFrame;
  const uint32_t passStart = millis();
  while (s_bench.sent < s_bench.bytes) {
    size_t chunk = 0;
    const size_t length = benchFrame(tx, s_bench.sent, s_bench.bytes, s_bench.mtu, s_txSeq, &chunk);
    const auto sendResult = hal::ble::sendLink(tx, length);
    if (sendResult == hal::ble::LinkSend::Closed) { benchFinish("closed"); return; }
    if (sendResult != hal::ble::LinkSend::Sent) {
      ++s_bench.busy;
      if (s_bench.mode == BenchMode::Burst || millis() - passStart >= s_bench.budgetMs) return;
      vTaskDelay(1);
      continue;
    }
    if (!s_bench.frames) s_bench.startUs = micros();
    s_bench.endUs = micros();
    s_bench.sent += chunk; ++s_bench.frames; ++s_txSeq;
  }
  benchFinish(nullptr);
}
// BLOB_IN while bench.rx is active (UI task, from drainFrames).
void benchReceive(const uint8_t* payload, size_t bytes) {
  if (bytes < frame::kOffsetBytes) return;
  const uint32_t offset = frame::readU32(payload);
  bytes -= frame::kOffsetBytes;
  const uint32_t nowUs = micros();
  if (!s_bench.rxFrames) s_bench.rxFirstUs = nowUs;
  s_bench.rxLastUs = nowUs;
  s_bench.rxLastMs = millis();
  ++s_bench.rxFrames;
  if (offset != s_bench.rxExpected) ++s_bench.rxGaps;
  s_bench.rxExpected = offset + bytes;
  s_bench.rxReceived += bytes;
}
void benchRxFinish(const char* error) {
  const uint32_t us = s_bench.rxLastUs - s_bench.rxFirstUs;
  JsonDocument doc;
  doc["ev"] = "bench.rx.done"; doc["bytes"] = uint32_t(s_bench.rxReceived); doc["frames"] = s_bench.rxFrames;
  doc["us"] = us; doc["gaps"] = s_bench.rxGaps; doc["passes"] = s_bench.rxPasses;
  doc["dropped"] = hal::ble::linkDroppedFrames() - s_bench.rxDropBase;
  if (error) doc["error"] = error;
  fillLink(doc["link"].to<JsonObject>());
  Serial.printf("[bench] rx bytes=%u frames=%lu us=%lu kBps=%lu gaps=%lu dropped=%lu passes=%lu%s%s\n",
                (unsigned)s_bench.rxReceived, (unsigned long)s_bench.rxFrames, (unsigned long)us,
                (unsigned long)(us ? uint64_t(s_bench.rxReceived) * 1000000ull / us / 1024ull : 0),
                (unsigned long)s_bench.rxGaps, (unsigned long)(hal::ble::linkDroppedFrames() - s_bench.rxDropBase),
                (unsigned long)s_bench.rxPasses, error ? " error=" : "", error ? error : "");
  s_bench.rxActive = false;
  event(doc);
}
void benchRxService(uint32_t nowMs) {
  if (!s_bench.rxActive) return;
  ++s_bench.rxPasses;
  if (s_bench.rxExpected >= s_bench.rxBytes) benchRxFinish(nullptr);
  // rxLastMs can be later than this pass's `now` (frames drained this pass).
  else if (s_bench.rxFrames && int32_t(nowMs - s_bench.rxLastMs) > 5000) benchRxFinish("timeout");
}
void benchReset() {
  s_bench.pending = false;
  s_bench.rxActive = false;
  s_bench.active = false;
}
#endif

void sendPending() {
  for (unsigned sent = 0; sent < kNotifiesPerPass; ++sent) {
    uint8_t* tx = s_buf->txFrame;
    size_t length;
    bool blob = false, more = false;
    size_t chunk = 0;
    if (s_outLen) {
      const uint8_t type = s_buf->out[0];
      const size_t total = size_t(s_buf->out[1]) | size_t(s_buf->out[2]) << 8;
      chunk = total - s_outSent;
      if (chunk > frame::jsonChunk(s_mtu)) chunk = frame::jsonChunk(s_mtu);
      more = s_outSent + chunk < total;
      frame::writeHeader(tx, type, more ? frame::kMore : 0, s_txSeq);
      memcpy(tx + frame::kHeaderBytes, s_buf->out + 3 + s_outSent, chunk);
      length = frame::kHeaderBytes + chunk;
    } else if (s_outBlob.data && s_outBlob.sent < s_outBlob.size &&
               !(s_outBlob.uplink && services::agent_coordination::isSessionActive())) {
      // (An uplink pauses while a voice turn runs; the relay audio goes first.)
      // BLOB_OUT only after every queued JSON message, so the photo.get
      // response precedes its first chunk.
      blob = true;
      chunk = s_outBlob.size - s_outBlob.sent;
      if (chunk > frame::blobChunk(s_mtu)) chunk = frame::blobChunk(s_mtu);
      more = s_outBlob.sent + chunk < s_outBlob.size;
      frame::writeHeader(tx, s_outBlob.uplink ? frame::Uplink : frame::BlobOut, more ? frame::kMore : 0, s_txSeq);
      frame::writeU32(tx + frame::kHeaderBytes, uint32_t(s_outBlob.sent));
      memcpy(tx + frame::kHeaderBytes + frame::kOffsetBytes, s_outBlob.data + s_outBlob.sent, chunk);
      length = frame::kHeaderBytes + frame::kOffsetBytes + chunk;
    } else {
      return;
    }
    if (hal::ble::sendLink(tx, length) != hal::ble::LinkSend::Sent) {  // retry next pass
#ifdef KAMI_LINK_BENCH
      if (blob && s_outBlob.bench) ++s_bench.busy;
#endif
      return;
    }
    ++s_txSeq;
    if (blob) {
      s_outBlob.sent += chunk;
#ifdef KAMI_LINK_BENCH
      if (s_outBlob.bench) {
        const uint32_t nowUs = micros();
        if (!s_bench.frames) s_bench.startUs = nowUs;
        s_bench.endUs = nowUs;
        ++s_bench.frames;
        s_bench.sent = s_outBlob.sent;
        if (s_outBlob.sent >= s_outBlob.size) {
          releaseOutBlob();
          benchFinish(nullptr);
          continue;
        }
      }
#endif
      if (s_outBlob.sent >= s_outBlob.size && s_outBlob.uplink) {
        JsonDocument doc; doc["ev"] = "uplink.sent"; doc["id"] = s_outBlob.id; doc["size"] = uint32_t(s_outBlob.size);
        Serial.printf("[uplink] photo %lu streamed (%u bytes)\n", (unsigned long)s_outBlob.id, (unsigned)s_outBlob.size);
        releaseOutBlob();
        event(doc);
      } else if (s_outBlob.sent >= s_outBlob.size) {
        JsonDocument doc; doc["ev"] = "photo.done"; doc["id"] = s_outBlob.id;
        Serial.printf("[phone-link] photo %lu sent (%u bytes)\n", (unsigned long)s_outBlob.id, (unsigned)s_outBlob.size);
        releaseOutBlob();
        event(doc);
      }
    } else {
      s_outSent += chunk;
      if (!more) {
        const size_t consumed = 3 + s_outSent;
        memmove(s_buf->out, s_buf->out + consumed, s_outLen - consumed);
        s_outLen -= consumed;
        s_outSent = 0;
        if (s_outLen == 0) {
          if (s_wifiResult.inQueue) s_wifiResult = WifiResult{};
          if (s_accountResult.inQueue) s_accountResult = AccountResult{};
        }
      }
    }
  }
}

// ---- status helpers -----------------------------------------------------------
bool accountLinked() {
  // Association exists before registration completes. Tell phones not to
  // register this device under another account during a Wi-Fi-only visit.
  const auto request = core::secrets::backendRequest();
  return request.backend.apiKey[0] || request.token[0];
}
bool leapSeen = false;
Visit s_visit = Visit::None;
uint32_t s_visitLeapAt = 0;   // Connect visit: when the leaping eyes land
const char* visitName(Visit v) {
  return v == Visit::Apps ? "apps" : v == Visit::WiFi ? "wifi" : "connect";
}
bool s_visitFailed = false;
bool s_visitRecovered = false;
bool s_visitClearBonds = false;
bool s_preparingConnect = false;
uint32_t s_visitAt = 0;
uint32_t s_visitActivityAt = 0;
uint32_t s_visitRetryAt = 0;
struct VisitInstall { bool seen = false; } s_visitInstall;

void noteVisitActivity(uint32_t now) {
  if (s_visit != Visit::None) s_visitActivityAt = now ? now : 1u;
}

bool isInteractiveVisitOp(const char* op) {
  return !strcmp(op, "wifi.join") || !strcmp(op, "connect.prepare") ||
         !strcmp(op, "account.link") || !strcmp(op, "account.verify") ||
         !strcmp(op, "apps.list") || !strcmp(op, "app.install") ||
         !strcmp(op, "app.push") || !strcmp(op, "photo.get") ||
         !strcmp(op, "ap.start") || !strcmp(op, "uplink.pull") ||
         !strcmp(op, "leap.begin") || !strcmp(op, "setup.sync") ||
         !strcmp(op, "lesson.start") || !strcmp(op, "photo.start") ||
         !strcmp(op, "setup.finish") || !strcmp(op, "setup.reset");
}

const char* setupState() {
  if (s_hooks.setupDone && s_hooks.setupDone()) return "done";
  if (leapSeen || core::secrets::backendConfig().apiKey[0] || core::secrets::wifiNetworkCount() > 0)
    return "in_setup";
  return "unpaired";
}
const char* setupPhaseState() {
  if (s_hooks.setupPhase) {
    const char* p = s_hooks.setupPhase();
    if (p && p[0]) return p;
  }
  if (s_hooks.setupDone && s_hooks.setupDone()) return "done";
  return !strcmp(setupState(), "unpaired") ? "waiting_phone" : "leap_idle";
}
const char* coveredByState() {
  if (s_hooks.coveredBy) {
    const char* c = s_hooks.coveredBy();
    if (c && c[0]) return c;
  }
  return "none";
}
const char* lessonState() {
  if (s_hooks.lesson) {
    const char* l = s_hooks.lesson();
    if (l && l[0]) return l;
  }
  if (s_hooks.setupDone && s_hooks.setupDone()) return "done";
  return "none";
}
void fillWifi(JsonObject wifi) {
  const bool joined = hal::wifi::connected();
  wifi["joined"] = joined;
  if (joined) wifi["ssid"] = hal::wifi::getSTASSID(); else wifi["ssid"] = nullptr;
  // Saved networks by SSID only (never passwords), most preferred first.
  JsonArray saved = wifi["saved"].to<JsonArray>();
  for (int i = 0; i < core::secrets::wifiNetworkCount(); ++i) {
    const char* ssid = core::secrets::wifiNetworkSSID(i);
    if (ssid && ssid[0]) saved.add(ssid);
  }
}

// ---- wifi.join ------------------------------------------------------------------
enum class Join : uint8_t { Idle, Admitting, Scanning, Joining, Releasing };
Join s_join = Join::Idle;
core::wifi_qr::Credentials s_joinCredentials{};
char s_joinSsid[33] = "";
uint32_t s_joinStarted = 0, s_joinStep = 0;
const char* s_joinError = nullptr;  // outcome published after the session releases
bool s_joinJoined = false;

void wifiEvent(const char* phase, const char* error, const char* ssidOverride = nullptr) {
  const char* ssid = ssidOverride ? ssidOverride : s_joinSsid;
  const bool terminal = !strcmp(phase, "joined") || !strcmp(phase, "failed");
  if (terminal) {
    s_wifiResult.joined = !strcmp(phase, "joined");
    s_wifiResult.error = error;
    snprintf(s_wifiResult.ssid, sizeof(s_wifiResult.ssid), "%s", ssid);
  }
  if (terminal && !s_connected) {
    s_wifiResult.pending = true;
    s_wifiResult.inQueue = false;
    return;
  }
  JsonDocument doc;
  doc["ev"] = "wifi.status"; doc["phase"] = phase; doc["ssid"] = ssid;
  if (error) doc["error"] = error;
  if (enqueueDoc(frame::Event, doc)) {
    if (terminal) {
      s_wifiResult.pending = false;
      s_wifiResult.inQueue = true;
    }
  } else if (terminal) {
    s_wifiResult.pending = true;
    s_wifiResult.inQueue = false;
  }
}
const char* joinError(hal::wifi::QrError error) {
  using E = hal::wifi::QrError;
  switch (error) {
    case E::NetworkNotFound: return "not_found";
    case E::Authentication: return "auth";
    case E::NoIp: return "no_ip";
    case E::NetworksFull: return "storage_full";
    case E::SaveFailed: return "not_saved";
    case E::Timeout: return "timeout";
    default: return "radio";
  }
}
void finishJoin(bool joined, const char* error) {
  memset(&s_joinCredentials, 0, sizeof(s_joinCredentials));
  s_joinJoined = joined; s_joinError = error;
  s_join = Join::Releasing; s_joinStep = millis();
}
void serviceJoin(uint32_t now) {
  auto& session = services::wifi_qr::Session::instance();
  // D3: a phone-driven setup join needs Wi-Fi while it runs, even though the
  // phone carries Kami; afterwards Wi-Fi parks again.
  hal::wifi::setWifiNeeded(hal::wifi::WifiNeed::Setup, s_join != Join::Idle || s_scanNeedsWifi ||
                                                       int32_t(s_scanHoldUntil - now) > 0);
  switch (s_join) {
    case Join::Idle: return;
    case Join::Admitting: {
      const auto startup = session.pollBegin(true);
      if (startup == services::wifi_qr::Session::Startup::Ready) { s_join = Join::Scanning; s_joinStep = now; }
      else if (startup == services::wifi_qr::Session::Startup::Busy) {
        memset(&s_joinCredentials, 0, sizeof(s_joinCredentials));
        s_join = Join::Idle; wifiEvent("failed", "radio");
      } else if (now - s_joinStep > 10000) {
        session.cancelPendingBegin();
        memset(&s_joinCredentials, 0, sizeof(s_joinCredentials));
        s_join = Join::Idle; wifiEvent("failed", "radio");
      }
      return;
    }
    case Join::Scanning: {
      const auto status = hal::wifi::qrStatus();
      if (status.id != session.id()) return;
      if (status.phase == hal::wifi::QrPhase::Failed) { finishJoin(false, joinError(status.error)); return; }
      if (status.phase != hal::wifi::QrPhase::Scanning) {
        if (now - s_joinStep > 10000) finishJoin(false, "radio");
        return;
      }
      const auto join = session.join(s_joinCredentials, now);
      if (join == services::wifi_qr::Session::Join::Accepted) {
        memset(&s_joinCredentials, 0, sizeof(s_joinCredentials));
        s_join = Join::Joining; s_joinStep = now;
      } else if (join == services::wifi_qr::Session::Join::Rejected || now - s_joinStep > 10000) {
        finishJoin(false, "radio");
      }
      return;
    }
    case Join::Joining: {
      const auto status = hal::wifi::qrStatus();
      if (status.id != session.id()) return;
      if (status.phase == hal::wifi::QrPhase::Joined) finishJoin(true, nullptr);
      else if (status.phase == hal::wifi::QrPhase::Failed) finishJoin(false, joinError(status.error));
      else if (now - s_joinStep > 60000) finishJoin(false, "timeout");  // backstop; HAL owns join timing
      return;
    }
    case Join::Releasing:
      // Radio-only session: no camera/decoder, so this completes promptly.
      if (!session.releaseStopped()) return;
      s_join = Join::Idle;
      Serial.printf("[phone-link] wifi.join %s%s\n", s_joinJoined ? "joined" : "failed ",
                    s_joinError ? s_joinError : "");
      wifiEvent(s_joinJoined ? "joined" : "failed", s_joinError);
      return;
  }
}

// ---- account.link & account.verify -----------------------------------------------
enum class Account : uint8_t { Idle, WaitWifi, Registering };
Account s_account = Account::Idle;
uint32_t s_accountDeadline = 0;

enum class Verify : uint8_t { Idle, Flushing, Waiting };
struct VerifyState {
  Verify state = Verify::Idle;
  bool paused = false;
  uint32_t step = 0;
  uint32_t flushedAt = 0;
  uint32_t started = 0;
  uint32_t revision = 0;
} s_verify;

void accountEvent(const char* phase, const char* error) {
  JsonDocument doc; doc["ev"] = "account.status"; doc["phase"] = phase;
  if (error) doc["error"] = error;
  event(doc);
}
void verifyEvent(const char* phase, const char* error) {
  snprintf(s_accountResult.phase, sizeof(s_accountResult.phase), "%s", phase ? phase : "failed");
  s_accountResult.error = error;
  if (!s_connected) {
    s_accountResult.pending = true;
    s_accountResult.inQueue = false;
    return;
  }
  JsonDocument doc;
  doc["ev"] = "account.status";
  doc["phase"] = s_accountResult.phase;
  if (error) doc["error"] = error;
  if (enqueueDoc(frame::Event, doc)) {
    s_accountResult.pending = false;
    s_accountResult.inQueue = true;
  } else {
    s_accountResult.pending = true;
    s_accountResult.inQueue = false;
  }
}
void serviceAccount(uint32_t now) {
  if (s_account == Account::Idle) return;
  if (core::secrets::hasDeviceToken()) {
    s_account = Account::Idle; accountEvent("linked", nullptr);
    Serial.println("[phone-link] account linked");
    return;
  }
  if (s_account == Account::WaitWifi) {
    if (!hal::wifi::connected()) return;
    // The registration burst expires; arm it once Wi-Fi can carry it.
    Serial.printf("[phone-link] registration requested internal free=%u largest=%u\n",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    services::net_poll::requestOnboardingRegistration();
    s_account = Account::Registering; s_accountDeadline = now + 60000;
    return;
  }
  if (int32_t(now - s_accountDeadline) >= 0) {
    s_account = Account::Idle; accountEvent("failed", "timeout");
  }
}

// ---- app install -----------------------------------------------------------------
// The phone sends the store's install code; Kami downloads and installs it over
// Wi-Fi through the same owner as the QR scanner (widgets::storage Download).
// BLE and an app download (worker stack + TLS) do not fit in internal RAM
// together, so the download runs with the phone link paused:
//   Pausing  — response/events flushed, then BLE stops and the job is queued
//   Running  — download/install; progress events are dropped while away
//   Resuming — waits for the on-demand worker to exit, then BLE returns
// The terminal install event is retained and sent after the phone reconnects.
enum class Install : uint8_t { Idle, Receiving, Pausing, Yielding, Running, Resuming };
struct InstallState {
  Install state = Install::Idle;
  char id[32] = "";
  char code[8] = "";          // app.install: Kami downloads over Wi-Fi
  char url[192] = "";         // app.push: the phone sends the package over BLE
  char sha256[65] = "";
  uint8_t* data = nullptr;    // PSRAM, owned until handed to widgets::storage
  size_t size = 0, received = 0;
  unsigned sinceAck = 0;
  bool paused = false;        // BLE stepped aside for the install worker
  bool borrowed = false;      // net_poll yielded its stack to the install worker
  uint32_t ticket = 0, started = 0, step = 0, lastFrame = 0, lastTry = 0;
  int lastPercent = -3;
} s_install;
void releaseInbound() { heap_caps_free(s_install.data); s_install.data = nullptr; }
struct InstallResult { bool pending = false; bool installed = false; char id[32] = ""; const char* error = nullptr; } s_installResult;

void installEvent(const char* phase, const char* error = nullptr, int percent = -1) {
  JsonDocument doc;
  doc["ev"] = "install"; doc["id"] = s_install.id; doc["phase"] = phase;
  if (percent >= 0) doc["percent"] = percent;
  if (error) doc["error"] = error;
  event(doc);
}
void finishInstall(const char* phase, const char* error = nullptr) {
  if (error) Serial.printf("[phone-link] install %s failed: %s\n", s_install.id, error);
  else Serial.printf("[phone-link] installed %s\n", s_install.id);
  if (s_connected) {
    installEvent(phase, error);
  } else {
    s_installResult.pending = true;
    s_installResult.installed = !strcmp(phase, "installed");
    s_installResult.error = error;
    snprintf(s_installResult.id, sizeof(s_installResult.id), "%s", s_install.id);
  }
  const bool paused = s_install.paused, borrowed = s_install.borrowed;
  releaseInbound();
  s_install = InstallState{};
  if (paused || borrowed) {
    s_install.state = Install::Resuming; s_install.step = millis();
    s_install.paused = paused; s_install.borrowed = borrowed;
  }
}
void serviceInstall(uint32_t now) {
  if (s_install.state == Install::Receiving) {
    if (!s_connected || now - s_install.lastFrame > kReceiveIdleMs) finishInstall("failed", "transfer");
    return;
  }
  if (s_install.state == Install::Pausing) {
    // Let the last ack and "installing"/"downloading" event reach the phone first.
    if (s_outLen && now - s_install.step < 1500) return;
    // Throttle retries if widgets::storage is momentarily busy (e.g. an
    // overlapping apps.list catalog scan right after a previous install).
    if (s_install.lastTry && now - s_install.lastTry < 200) return;
    s_install.lastTry = now ? now : 1;
    const bool pushed = s_install.data != nullptr;
    // Pushed apps run directly on net_task's permanent static stack (no new stack
    // allocation needed); Wi-Fi downloads still pause BLE for TLS DMA headroom.
    if (!pushed && !s_install.paused) { hal::wifi::pausePhoneBle(true); s_install.paused = true; }
    const uint32_t ticket = pushed
        ? jobs::requestReceived(s_install.data, s_install.size, s_install.url, s_install.sha256)
        : jobs::requestDownload(s_install.code);
    if (!ticket) {
      if (now - s_install.step < 20000) return;  // wait for in-flight catalog/storage job
      releaseInbound();
      finishInstall("failed", "busy");
      return;
    }
    releaseInbound();  // storage owns its copy
    s_install.ticket = ticket;
    s_install.started = now;
    s_install.state = Install::Running;
    Serial.printf("[phone-link] installing %s (%s, ble %s) internal largest=%u\n", s_install.id,
                  pushed ? "pushed" : "download", s_install.paused ? "paused" : "kept",
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return;
  }
  if (s_install.state == Install::Resuming) {
    if (s_install.paused && !s_photoPaused && !s_verify.paused) hal::wifi::pausePhoneBle(false);
    s_install = InstallState{};
    return;
  }
  if (s_install.state != Install::Running) return;
  const auto progress = jobs::downloadProgress(s_install.ticket);
  using P = jobs::DownloadProgress::Phase;
  const int marker = progress.phase == P::Installing ? 101 : progress.percent;
  if (marker != s_install.lastPercent) {
    s_install.lastPercent = marker;
    if (progress.phase == P::Installing) installEvent("installing");
    else if (progress.phase == P::Downloading) installEvent("downloading", nullptr, progress.percent);
  }
  apps::Result result;
  if (jobs::take(s_install.ticket, result)) {
    if (result == apps::Result::Ok) finishInstall("installed");
    else finishInstall("failed", apps::resultName(result));
    return;
  }
  if (now - s_install.started > 120000) {
    jobs::abandon(s_install.ticket);
    finishInstall("failed", "timeout");
  }
}

void serviceVerify(uint32_t now) {
  if (s_verify.state == Verify::Idle) return;
  if (s_verify.state == Verify::Flushing) {
    if (s_outLen) {
      s_verify.flushedAt = 0;
      if (uint32_t(now - s_verify.step) < 1500u) return;
    } else if (s_connected) {
      if (!s_verify.flushedAt) {
        s_verify.flushedAt = now ? now : 1u;
        return;
      }
      if (uint32_t(now - s_verify.flushedAt) < 80u) return;
    }
    s_verify.paused = true;
    hal::wifi::pausePhoneBle(true);
    s_verify.revision = services::net_poll::requestOnboardingVerification();
    s_verify.state = Verify::Waiting;
    s_verify.started = now;
    Serial.println("[phone-link] account.verify BLE paused; running Core-0 check");
    return;
  }
  const auto st = services::net_poll::onboardingVerificationStatus();
  const bool finished = (st.revision == s_verify.revision) &&
                        (st.outcome != services::net_poll::VerifyOutcome::Idle) &&
                        (st.outcome != services::net_poll::VerifyOutcome::Pending);
  const bool timedOut = uint32_t(now - s_verify.started) >= 32000u;
  if (!finished && !timedOut) return;

  const char* phase = "failed";
  const char* err = "timeout";
  if (finished) {
    using O = services::net_poll::VerifyOutcome;
    if (st.outcome == O::Verified) {
      phase = "verified";
      err = nullptr;
    } else if (st.outcome == O::Unverified) {
      err = (st.httpStatus == 401) ? "auth" : "unverified";
    } else if (st.outcome == O::ClockTimeout) {
      err = "clock";
    } else {
      err = "network";
    }
  }
  services::net_poll::clearOnboardingVerification();
  s_verify.paused = false;
  if (!s_photoPaused && !s_install.paused) hal::wifi::pausePhoneBle(false);
  verifyEvent(phase, err);
  Serial.printf("[phone-link] account.verify done phase=%s err=%s http=%d; BLE resuming\n",
                phase, err ? err : "none", finished ? st.httpStatus : 0);
  s_verify = VerifyState{};
}

// ---- asynchronous requests (answered in order) -----------------------------------
enum class Wait : uint8_t { None, AppsList, PhotoLoad };
Wait s_wait = Wait::None;
uint32_t s_waitId = 0, s_waitStarted = 0, s_catalogTicket = 0;
apps::Catalog* s_catalog = nullptr;
struct PhotoLoad {
  hal::sd::StreamReader reader;
  uint8_t* data = nullptr; size_t size = 0, read = 0; uint32_t id = 0;
  bool uplink = false; size_t offset = 0;   // uplink.pull: resume point
  char path[96] = "";
  char mime[24] = "image/jpeg";
  mbedtls_sha256_context sha;
} s_photoLoad;

void freeCatalog() {
  if (s_catalog) { s_catalog->~Catalog(); heap_caps_free(s_catalog); s_catalog = nullptr; }
}
void abandonWait() {
  if (s_wait == Wait::AppsList && s_catalogTicket) jobs::abandon(s_catalogTicket);
  if (s_wait == Wait::PhotoLoad) {
    hal::sd::closeStream(&s_photoLoad.reader);
    mbedtls_sha256_free(&s_photoLoad.sha);
    heap_caps_free(s_photoLoad.data); s_photoLoad.data = nullptr;
  }
  s_catalogTicket = 0; freeCatalog();
  s_wait = Wait::None;
}
void serviceWait(uint32_t now) {
  if (s_wait == Wait::AppsList) {
    apps::Result result;
    if (!jobs::take(s_catalogTicket, result, nullptr, s_catalog)) {
      if (now - s_waitStarted > 20000) { abandonWait(); fail(s_waitId, "failed", "catalog timeout"); }
      return;
    }
    s_catalogTicket = 0;
    if (result != apps::Result::Ok) { fail(s_waitId, "failed", apps::resultName(result)); }
    else {
      JsonDocument doc;
      JsonArray list = doc["apps"].to<JsonArray>();
      for (size_t i = 0; i < s_catalog->count; ++i) {
        JsonObject entry = list.add<JsonObject>();
        entry["id"] = s_catalog->entries[i].identity.id;
        entry["name"] = s_catalog->entries[i].name;
      }
      respond(s_waitId, doc);
    }
    freeCatalog();
    s_wait = Wait::None;
    return;
  }
  if (s_wait == Wait::PhotoLoad) {
    size_t n = s_photoLoad.size - s_photoLoad.read;
    if (n > kSdBytesPerPass) n = kSdBytesPerPass;
    const size_t got = n ? hal::sd::readStream(&s_photoLoad.reader, s_photoLoad.data + s_photoLoad.read, n) : 0;
    if (n && got != n) {
      const uint32_t id = s_waitId;
      abandonWait();
      fail(id, "failed", "read error");
      return;
    }
    mbedtls_sha256_update(&s_photoLoad.sha, s_photoLoad.data + s_photoLoad.read, got);
    s_photoLoad.read += got;
    if (s_photoLoad.read < s_photoLoad.size) return;
    hal::sd::closeStream(&s_photoLoad.reader);
    uint8_t digest[32]; char hex[65];
    mbedtls_sha256_finish(&s_photoLoad.sha, digest);
    mbedtls_sha256_free(&s_photoLoad.sha);
    frame::digestHex(digest, hex);
    JsonDocument doc; doc["size"] = s_photoLoad.size; doc["sha256"] = hex;
    if (s_photoLoad.uplink) {
      const char* name = strrchr(s_photoLoad.path, '/');
      doc["name"] = name ? name + 1 : s_photoLoad.path;
      doc["mime"] = s_photoLoad.mime;
      doc["offset"] = uint32_t(s_photoLoad.offset);
      char clientMediaId[48] = "";
      if (services::outbox::getClientMediaIdByPath(s_photoLoad.path, clientMediaId, sizeof(clientMediaId)) &&
          clientMediaId[0]) doc["client_media_id"] = clientMediaId;
    }
    respond(s_waitId, doc);
    s_outBlob.data = s_photoLoad.data; s_outBlob.size = s_photoLoad.size;
    s_outBlob.sent = s_photoLoad.uplink ? s_photoLoad.offset : 0; s_outBlob.id = s_photoLoad.id;
    s_outBlob.uplink = s_photoLoad.uplink;
    s_photoLoad.data = nullptr;
    s_wait = Wait::None;
  }
}

// ---- photo.taken retention ----------------------------------------------------------
struct PhotoTaken { bool pending = false; uint32_t id = 0, size = 0; uint16_t w = 0, h = 0; } s_photoTaken;

// ---- request dispatch ----------------------------------------------------------------
bool validSsid(const char* s) { return s && s[0] && strlen(s) < sizeof(core::wifi_qr::Credentials::ssid); }

// ---- agent relay tunnel ---------------------------------------------------------------
// The phone holds the agent WebSocket and carries its messages as AGENT_IN /
// AGENT_OUT frames. Two single-writer/single-reader FreeRTOS message buffers in
// PSRAM (allocated on first use, retained) cross between the UI task (all link
// I/O) and the agent socket worker. Outbound records are [flags][payload];
// inbound records are whole text JSON messages.
constexpr size_t kRelayOutBytes = 96 * 1024;      // ~3 s of PCM-equivalent audio if the link stalls
constexpr size_t kRelayInBytes = 64 * 1024;
constexpr size_t kRelayInMessageMax = 32 * 1024;  // document frames are <= 30000
constexpr unsigned kRelayFramesPerPass = 16;      // separate from kNotifiesPerPass
struct Relay {
  StaticMessageBuffer_t outControl, inControl;
  MessageBufferHandle_t out = nullptr, in = nullptr;
  uint8_t* outStorage = nullptr;
  uint8_t* inStorage = nullptr;
  uint8_t* txMessage = nullptr;  // outbound record being fragmented (UI task)
  size_t txLength = 0, txSent = 0;
  char* rxMessage = nullptr;     // inbound reassembly (UI task)
  size_t rxLength = 0;
  bool rxOverflow = false;
};
Relay s_relay;
std::atomic<bool> s_relayOpen{false};
std::atomic<uint32_t> s_relayEpoch{1};
// Pending relay control events: bit0 connect, bit1 disconnect. A reconnect
// (disconnect then connect in one worker step) sends both, in that order, so
// the phone replaces its upstream socket instead of ignoring a connect for a
// socket it still has open.
std::atomic<int> s_relayRequest{0};
portMUX_TYPE s_relayInitMux = portMUX_INITIALIZER_UNLOCKED;
std::atomic<bool> s_relayReady{false};
std::atomic<bool> s_relayAllocating{false};
// Routing (5c): a linked phone that says it can relay carries the agent by
// default; "no upstream" (relay.status {upstream:false}) sends Kami to Wi-Fi.
std::atomic<bool> s_phoneRelay{false}, s_noUpstream{false};

// Any task (UI or agent worker); the first caller allocates.
bool ensureRelay() {
  if (s_relayReady.load()) return true;
  bool expected = false;
  if (!s_relayAllocating.compare_exchange_strong(expected, true)) return s_relayReady.load();
  uint8_t* outStorage = static_cast<uint8_t*>(psram(kRelayOutBytes + 1));
  uint8_t* inStorage = static_cast<uint8_t*>(psram(kRelayInBytes + 1));
  uint8_t* txMessage = static_cast<uint8_t*>(psram(kAgentRelayMessageMax + 1));
  char* rxMessage = static_cast<char*>(psram(kRelayInMessageMax + 1));
  if (!outStorage || !inStorage || !txMessage || !rxMessage) {
    heap_caps_free(outStorage); heap_caps_free(inStorage); heap_caps_free(txMessage); heap_caps_free(rxMessage);
    Serial.println("[agent-relay] buffer allocation failed");
    s_relayAllocating.store(false);
    return false;
  }
  portENTER_CRITICAL(&s_relayInitMux);
  s_relay.outStorage = outStorage; s_relay.inStorage = inStorage;
  s_relay.txMessage = txMessage; s_relay.rxMessage = rxMessage;
  s_relay.out = xMessageBufferCreateStatic(kRelayOutBytes, s_relay.outStorage, &s_relay.outControl);
  s_relay.in = xMessageBufferCreateStatic(kRelayInBytes, s_relay.inStorage, &s_relay.inControl);
  portEXIT_CRITICAL(&s_relayInitMux);
  s_relayReady.store(s_relay.out && s_relay.in);
  return s_relayReady.load();
}

// UI task. Every open/close is a new upstream session: the epoch changes and the
// worker runs its normal socket-drop recovery. Queued outbound data is dropped
// here; the worker drains inbound when it observes the epoch change.
// UI task: the phone opened a relay in this link session. D3 parks Wi-Fi only
// after that: an offer alone (hello relay:true) proves nothing.
bool s_relayProven = false;
uint32_t s_relayOpenReqId = 0;
void setRelayOpen(bool open, const char* why) {
  if (!open && !s_relayOpen.load()) return;
  if (open) s_relayProven = true;
  else s_relayOpenReqId = 0;
  s_relayOpen.store(open);
  s_relayEpoch.fetch_add(1);
  if (s_relayReady.load()) {
    s_relay.txLength = s_relay.txSent = 0;
    s_relay.rxLength = 0; s_relay.rxOverflow = false;
    while (xMessageBufferReceive(s_relay.out, s_relay.txMessage, kAgentRelayMessageMax + 1, 0)) {}
  }
  Serial.printf("[agent-relay] %s (%s)\n", open ? "open" : "closed", why);
}

// UI task: one AGENT_IN fragment.
void receiveRelay(uint8_t flags, const uint8_t* payload, size_t bytes) {
  if (!s_relayOpen.load() || !ensureRelay()) return;
  if (flags & frame::kBinary) return;  // the backend sends JSON only to Kami
  if (!s_relay.rxOverflow) {
    if (s_relay.rxLength + bytes > kRelayInMessageMax) s_relay.rxOverflow = true;
    else { memcpy(s_relay.rxMessage + s_relay.rxLength, payload, bytes); s_relay.rxLength += bytes; }
  }
  if (flags & frame::kMore) return;
  if (s_relay.rxOverflow) Serial.println("[agent-relay] inbound message too long; dropped");
  else if (s_relay.rxLength &&
           xMessageBufferSend(s_relay.in, s_relay.rxMessage, s_relay.rxLength, 0) != s_relay.rxLength)
    Serial.printf("[agent-relay] inbound buffer full; dropped %u bytes\n", (unsigned)s_relay.rxLength);
  s_relay.rxLength = 0; s_relay.rxOverflow = false;
}

// UI task: control events, then queued socket messages as AGENT_OUT frames.
// Queued JSON responses/events and an outbound blob go first.
// D3: Wi-Fi off while the phone carries Kami. The phone carries Kami when the
// link is up and encrypted, it offered the relay, it has actually opened one in
// this link session (an offer alone never parks Wi-Fi) and it has upstream. Wi-Fi
// parks after 10 s of that; it comes back at once when the phone reports no
// upstream (or Kami is owned elsewhere), and otherwise after 10 s: without the
// link, or with a link that came back but hasn't reopened the relay.
// The decision is applied by hal::wifi on its reconcile (UI task here).
// A relay that can't carry Kami is held unusable for 60 s, so the agent uses
// Wi-Fi and D3 brings Wi-Fi back instead of re-asking every few seconds:
//  - the phone keeps closing it within 10 s of opening (its upstream cannot
//    reach the backend, without saying "no upstream"): 3 such closes in 60 s;
//  - the phone never opens a relay Kami asked for (agent.connect) within 10 s.
// The hold is written on the UI task and read from any task (routing).
constexpr uint32_t kFlapWindowMs = 60000, kFlapShortMs = 10000, kFlapHoldMs = 60000, kRelayAnswerMs = 10000;
uint32_t s_relayOpenedAt = 0, s_flapWindowStart = 0;
std::atomic<uint32_t> s_flapHoldUntil{0};
uint8_t s_flapCount = 0;
void holdRelay(uint32_t now, const char* why) {
  const uint32_t until = now + kFlapHoldMs;
  s_flapHoldUntil.store(until ? until : 1u);
  Serial.print("[agent-relay] ");
  Serial.print(why);
  Serial.println(": unusable for 60 s (Wi-Fi carries Kami)");
}
void noteRelayFlap(bool open, uint32_t now) {
  if (open) { s_relayOpenedAt = now ? now : 1u; return; }
  if (!s_relayOpenedAt || now - s_relayOpenedAt >= kFlapShortMs) { s_relayOpenedAt = 0; return; }
  s_relayOpenedAt = 0;
  if (!s_flapWindowStart || now - s_flapWindowStart >= kFlapWindowMs) { s_flapWindowStart = now ? now : 1u; s_flapCount = 0; }
  if (++s_flapCount >= 3) {
    s_flapCount = 0; s_flapWindowStart = 0;
    holdRelay(now, "phone keeps closing the relay");
  }
}
bool relayFlapping(uint32_t now) {
  const uint32_t until = s_flapHoldUntil.load();
  return until && int32_t(now - until) < 0;
}
// UI task: when Kami last asked the phone to open the relay (0 = not waiting).
uint32_t s_relayAskedAt = 0;
void serviceRelayAnswer(uint32_t now) {
  if (!s_connected || s_relayOpen.load()) { s_relayAskedAt = 0; return; }
  if (s_relayAskedAt && now - s_relayAskedAt >= kRelayAnswerMs) {
    s_relayAskedAt = 0;
    holdRelay(now, "phone never opened the requested relay");
  }
}

constexpr uint32_t kCarryStableMs = 10000, kPhoneGoneMs = 10000;
void serviceRadioPolicy(uint32_t now, bool encrypted) {
  serviceRelayAnswer(now);
  static uint32_t healthySince = 0, lostSince = 0;
  static bool carries = false;
  const bool healthy = s_connected && encrypted && s_relayProven && s_phoneRelay.load() && !s_noUpstream.load() && !relayFlapping(now) &&
                       !services::net_poll::ownedByAnotherAccount();
  if (healthy) {
    lostSince = 0;
    if (!healthySince) healthySince = now ? now : 1u;
    if (!carries && now - healthySince >= kCarryStableMs) carries = true;
  } else {
    healthySince = 0;
    // The phone says it can't carry Kami: at once. Anything else (link lost, or
    // a link that came back and hasn't reopened the relay yet): after 10 s, so
    // a brief Bluetooth drop doesn't rejoin Wi-Fi only to park it again.
    const bool cannotCarry = s_connected && (s_noUpstream.load() || relayFlapping(now) ||
                                             services::net_poll::ownedByAnotherAccount());
    if (!lostSince) lostSince = now ? now : 1u;
    if (carries && (cannotCarry || now - lostSince >= kPhoneGoneMs)) carries = false;
  }
  hal::wifi::setPhoneCarries(carries);
}

void sendRelay() {
  const int request = s_relayRequest.exchange(0);
  if (request & 2) { sendEvent("{\"ev\":\"agent.disconnect\"}"); s_relayAskedAt = 0; }
  if (request & 1) {
    sendEvent("{\"ev\":\"agent.connect\"}");
    if (!s_relayOpen.load() && !s_relayAskedAt) { const uint32_t now = millis(); s_relayAskedAt = now ? now : 1u; }
  }
  if (s_outLen || !s_relayOpen.load() || !s_relayReady.load()) return;
  uint8_t* tx = s_buf->txFrame;
  for (unsigned n = 0; n < kRelayFramesPerPass; ++n) {
    if (s_relay.txSent >= s_relay.txLength) {
      const size_t got = xMessageBufferReceive(s_relay.out, s_relay.txMessage, kAgentRelayMessageMax + 1, 0);
      if (!got) return;
      s_relay.txLength = got; s_relay.txSent = 1;  // byte 0 is the record's flags
    }
    const uint8_t kind = s_relay.txMessage[0] & frame::kBinary;
    size_t chunk = s_relay.txLength - s_relay.txSent;
    if (chunk > frame::jsonChunk(s_mtu)) chunk = frame::jsonChunk(s_mtu);
    const bool more = s_relay.txSent + chunk < s_relay.txLength;
    frame::writeHeader(tx, frame::AgentOut, uint8_t(kind | (more ? frame::kMore : 0)), s_txSeq);
    memcpy(tx + frame::kHeaderBytes, s_relay.txMessage + s_relay.txSent, chunk);
    if (hal::ble::sendLink(tx, frame::kHeaderBytes + chunk) != hal::ble::LinkSend::Sent) return;
    ++s_txSeq;
    s_relay.txSent += chunk;
  }
}

// ---- uplink receipts (photos carried to the cloud by the phone) ----------------------
// RAM only: the server's receipt for each photo the phone delivered this boot.
// A durable "uploaded" mark belongs to the upload queue owner (not wired yet).
struct UplinkReceipt { uint32_t photo = 0; char mediaId[40] = ""; bool duplicate = false; };
UplinkReceipt s_uplinkReceipts[8];
size_t s_uplinkReceiptNext = 0;

// Upload-queue items carried by the phone (route Phone): one at a time. The
// queue item stays "uploading" until the receipt (completed like a Wi-Fi
// upload) or a failure/timeout/link loss (back to pending).
struct QueueUplink {
  bool active = false;
  uint32_t handle = 0, offeredAt = 0;
  uint32_t bytes = 0, modified = 0;   // the file as classified (receipt "sent" line)
  char path[96] = "", mime[24] = "", name[32] = "", kind[8] = "";
} s_qup;
// While a development test backend (RAM override) is active, the phone would
// upload to that test account: only explicit test fixtures may go.
bool testBackendActive() {
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
  return core::secrets::devBackendOverrideActive();
#else
  return false;
#endif
}
constexpr uint32_t kQueueUplinkTimeoutMs = 120000;
// The phone uploads with ITS account key, so Kami hands it only items owned by
// that same account (F-A): the phone proves it with the owner hash from hello
// (equal to Kami's verified owner hash), and each item is classified like a
// Wi-Fi upload. Returns true when the item may go; otherwise it is released.
// sentHere: already delivered to this account (retire without sending).
std::atomic<bool> s_phoneSameAccount{false};   // hello: phone's owner hash == Kami's
char s_phoneOwner[65] = {};                    // UI task: account tag from this session's hello
bool s_linkedHere = false;                     // UI task: this link session's phone gave Kami its key
// UI task, after account.link saved the key this phone handed over: the
// phone's account tag (hello) is that key's owner, so uploads need not wait
// for Kami's own /api/profile over Wi-Fi (parked while the phone carries it).
void adoptLinkingPhoneOwner() {
  if (!s_linkedHere || !s_phoneOwner[0]) return;
  // An owner already verified for this key (this boot or the SD record) stays.
  if (services::video_upload_accounts::identityKnown()) {
    char key[65], owner[65];
    services::video_upload_accounts::phoneIdentity(key, owner);
    s_phoneSameAccount.store(owner[0] && !strcmp(owner, s_phoneOwner));
    return;
  }
  const bool ok = services::video_upload_accounts::adoptLinkedOwner(core::secrets::backendRequest(), s_phoneOwner);
  char key[65], owner[65];
  services::video_upload_accounts::phoneIdentity(key, owner);
  s_phoneSameAccount.store(owner[0] && !strcmp(owner, s_phoneOwner));
  Serial.printf("[phone-link] account owner from the linking phone: %s\n", ok ? "recorded" : "not recorded");
}
enum class PhoneCarry : uint8_t { Send, AlreadySent, Hold };
PhoneCarry phoneMayCarry(const char* path, uint32_t& bytes, uint32_t& modified) {
  using Ownership = services::gallery_receipt::Ownership;
  size_t size = 0;
  bytes = modified = 0;
  if (!services::gallery_receipt::tracked(path)) return PhoneCarry::Send;   // not gallery media (no owner record)
  if (!hal::sd::fileInfo(path, size, modified) || !size) return PhoneCarry::Hold;
  bytes = uint32_t(size);
  const Ownership owner = services::gallery_receipt::classify(path, true);
  if (owner == Ownership::SentHere) return PhoneCarry::AlreadySent;
  if (owner == Ownership::Mine) return PhoneCarry::Send;
  if (owner == Ownership::Unowned) return services::gallery_receipt::claimUnowned(path) ? PhoneCarry::Send : PhoneCarry::Hold;
  return PhoneCarry::Hold;   // Foreign / Declined / Unavailable: Wi-Fi's adoption flow decides
}
// F-B: a phone receipt is a delivery to this account, recorded like a Wi-Fi
// one ("sent <tag>" in the receipt + pending index retired), so a reboot never
// uploads the file again.
bool recordPhoneDelivery(const char* path, uint32_t bytes, uint32_t modified) {
  if (!services::gallery_receipt::tracked(path)) return services::media_upload_index::forget(path);
  return services::gallery_receipt::remember(path, bytes, modified) && services::media_upload_index::forget(path);
}

void endQueueUplink(bool delivered, const char* why) {
  if (!s_qup.active) return;
  if (delivered && !recordPhoneDelivery(s_qup.path, s_qup.bytes, s_qup.modified))
    Serial.printf("[uplink] queue item %s: receipt not recorded (kept for retry)\n", s_qup.name);
  if (UploadQueue* queue = services::uploads::readyQueue()) queue->phoneTransferDone(s_qup.path, delivered);
  Serial.printf("[uplink] queue item %s %s (%s)\n", s_qup.name, delivered ? "delivered" : "released", why);
  s_qup = QueueUplink{};
}

void dispatch(const char* json, uint32_t now) {
  JsonDocument request;
  if (deserializeJson(request, json) != DeserializationError::Ok || !request["op"].is<const char*>()) {
    fail(request["id"] | 0u, "invalid", "malformed request");
    return;
  }
  const uint32_t id = request["id"] | 0u;
  const char* op = request["op"];
  JsonVariantConst args = request["args"];
  const auto link = hal::ble::linkStatus();
  Serial.printf("[phone-link] request %lu %s\n", (unsigned long)id, op);
  if (isInteractiveVisitOp(op)) noteVisitActivity(now);

  if (!strcmp(op, "hello")) {
    if (args["relay"].is<bool>()) s_phoneRelay.store(args["relay"].as<bool>());
    {
      // F-A: the phone states its verified account owner hash (same formula
      // as account.owner below); uplinks need it to equal Kami's.
      char key[65], owner[65];
      services::video_upload_accounts::phoneIdentity(key, owner);
      const char* phoneOwner = args["account"]["owner"] | "";
      snprintf(s_phoneOwner, sizeof(s_phoneOwner), "%s", strlen(phoneOwner) == 64 ? phoneOwner : "");
      s_phoneSameAccount.store(owner[0] && phoneOwner[0] && !strcmp(owner, phoneOwner));
      Serial.printf("[phone-link] hello account: phone_owner=%s kami_owner=%s same=%d linked_here=%d\n",
                    s_phoneOwner[0] ? "sent" : "none", owner[0] ? "known" : "unknown",
                    s_phoneSameAccount.load() ? 1 : 0, s_linkedHere ? 1 : 0);
      // The app proves its account after account.link with a repeated hello.
      adoptLinkingPhoneOwner();
    }
    // A fresh app launch starts with no open relay (relay_open: false), or for
    // older iOS builds that omit relay_open, restarts its monotonic request ID
    // counter back to 1 (id <= s_relayOpenReqId). Close any orphaned relay in
    // those cases, while preserving an active relay across in-session hello polls
    // (onboarding 1.5 s reconciliation, account-proof repeats).
    const bool hasRelayOpenArg = args["relay_open"].is<bool>();
    const bool phoneKeepsRelay = hasRelayOpenArg ? args["relay_open"].as<bool>()
                                                 : (s_relayOpenReqId != 0 && id > s_relayOpenReqId);
    if (!phoneKeepsRelay) {
      setRelayOpen(false, "phone app restarted");
    }
    // Flow 7b: hello may carry the phone's timezone too (time.set also does);
    // only an encrypted link may change it.
    if (link.encrypted && args["tz_posix"].is<const char*>())
      (void)core::time::setTimezoneFromPhone(args["tz_posix"].as<const char*>());
    JsonDocument doc;
    doc["v"] = 1; doc["fw"] = core::device::firmwareVersion(); doc["device_id"] = core::device::id();
    doc["name"] = hal::ble::advertisedName(); doc["setup"] = setupState();
    if (link.encrypted) doc["backend"] = core::secrets::backendConfig().url;
    doc["setup_phase"] = setupPhaseState();
    doc["covered_by"] = coveredByState();
    doc["lesson"] = lessonState();
    if (s_visit != Visit::None) doc["visit"] = visitName(s_visit);
    fillWifi(doc["wifi"].to<JsonObject>());
    doc["account"]["linked"] = accountLinked();
    doc["account"]["verified"] = services::video_upload_accounts::identityKnown();
    doc["time_synced"] = core::time::isSynced();
#ifdef ORIGAMI_NATIVE_APPS
    doc["catalog_services"] = true;
#endif
    doc["agent_relay"] = 1;  // AGENT_IN / AGENT_OUT tunnel for the agent socket
    if (services::net_poll::ownedByAnotherAccount()) doc["account"]["owned_elsewhere"] = true;
    doc["uplink"] = 1;       // UPLINK photo transfer with offset resume + receipt
    // Lets the phone check "same account?" before it links (hashes only).
    if (link.encrypted) {
      char key[65], owner[65];
      services::video_upload_accounts::phoneIdentity(key, owner);
      if (key[0]) doc["account"]["key"] = key;
      // An empty owner means "not verified yet": the app answers any owner
      // field with its own account tag (a repeated hello), which Kami adopts
      // when this phone links the key (adoptLinkingPhoneOwner).
      doc["account"]["owner"] = owner;
    }
    respond(id, doc);
  } else if (!strcmp(op, "device.state")) {
    const auto power = hal::power::read();
    JsonDocument doc;
    if (power.battery_percent <= 100) doc["battery"] = power.battery_percent; else doc["battery"] = nullptr;
    doc["charging"] = hal::power::charging(power);
    fillWifi(doc["wifi"].to<JsonObject>());
    doc["fw"] = core::device::firmwareVersion();
    doc["setup"] = setupState();
    doc["setup_phase"] = setupPhaseState();
    doc["covered_by"] = coveredByState();
    doc["lesson"] = lessonState();
    doc["account"]["linked"] = accountLinked();
    doc["account"]["verified"] = services::video_upload_accounts::identityKnown();
    doc["time_synced"] = core::time::isSynced();
    respond(id, doc);
  } else if (!strcmp(op, "wifi.join")) {
    const char* ssid = args["ssid"] | "";
    const char* pass = args["pass"] | "";
    if (!link.encrypted) { fail(id, "unavailable", "link not encrypted"); return; }
    if (!validSsid(ssid) || strlen(pass) >= sizeof(core::wifi_qr::Credentials::pass)) {
      fail(id, "invalid", "ssid/pass length"); return;
    }
    if (s_join != Join::Idle || services::wifi_qr::Session::instance().id()) {
      fail(id, "busy", "wifi setup in progress"); return;
    }
    s_scanPending = false;
    s_scanNeedsWifi = s_scanQueued = false;
    s_wifiResult = WifiResult{};
    memset(&s_joinCredentials, 0, sizeof(s_joinCredentials));
    strcpy(s_joinCredentials.ssid, ssid); strcpy(s_joinCredentials.pass, pass);
    strcpy(s_joinSsid, ssid);
    s_joinStarted = s_joinStep = millis();
    s_join = Join::Admitting;
    respondEmpty(id);
    wifiEvent("connecting", nullptr);
  } else if (!strcmp(op, "connect.prepare")) {
    // An existing encrypted Bluetooth link alone doesn't mean there's a
    // screen waiting for the eyes. Never interrupt another foreground app.
    bool opened = (s_visit == Visit::Connect);
    if (!opened && link.encrypted && s_hooks.setupDone && s_hooks.setupDone() &&
        s_visit == Visit::None && s_hooks.openConnect) {
      s_preparingConnect = true;
      opened = s_hooks.openConnect();
      s_preparingConnect = false;
    }
    if (!link.encrypted || !s_hooks.setupDone || !s_hooks.setupDone() ||
        !opened || s_visit != Visit::Connect) {
      fail(id, "unavailable", "Open Settings > Connect to app"); return;
    }
    respondEmpty(id);
  } else if (!strcmp(op, "account.link")) {
    if (args["backend"].is<const char*>() &&
        strcmp(args["backend"].as<const char*>(), core::secrets::backendConfig().url)) {
      fail(id, "wrong_backend", "Check the server on Kami"); return;
    }
    const char* key = args["api_key"] | "";
    if (!link.encrypted) { fail(id, "unavailable", "link not encrypted"); return; }
    const size_t length = strlen(key);
    if (!length || length >= sizeof(core::secrets::BackendConfig::apiKey)) { fail(id, "invalid", "api_key length"); return; }
    for (size_t i = 0; i < length; ++i) {
      if (key[i] <= ' ' || key[i] > '~') { fail(id, "invalid", "api_key characters"); return; }
    }
    // The phone may register Kami itself (POST /api/device/register with this
    // key and Kami's device_id) and pass the token, so Kami needs no TLS of its
    // own during setup. Without a token, Kami registers over Wi-Fi as before.
    const char* token = args["device_token"] | "";
    const size_t tokenLength = strlen(token);
    if (tokenLength >= sizeof(core::secrets::BackendRequest::token)) { fail(id, "invalid", "device_token length"); return; }
    for (size_t i = 0; i < tokenLength; ++i) {
      if (token[i] <= ' ' || token[i] > '~') { fail(id, "invalid", "device_token characters"); return; }
    }
    bool accepted = false;
    if (!core::secrets::linkAccountIfUnlinked(key, token, &accepted)) { fail(id, "failed", "account not saved"); return; }
    if (!accepted) { fail(id, "already_linked", "Sign out on Kami before linking another account"); return; }
    s_linkedHere = true;
    adoptLinkingPhoneOwner();
    if (tokenLength) {
      respondEmpty(id);
      s_account = Account::Idle;
      accountEvent("linked", nullptr);
      Serial.println("[phone-link] account linked with phone-registered token");
      return;
    }
    respondEmpty(id);
    accountEvent("registering", nullptr);
    s_account = Account::WaitWifi;
    serviceAccount(millis());
  } else if (!strcmp(op, "account.verify")) {
    if (!core::secrets::backendRequest().backend.apiKey[0]) {
      fail(id, "unavailable", "account not linked");
      return;
    }
    if (s_verify.state != Verify::Idle) {
      fail(id, "busy", "verification in progress");
      return;
    }
    s_accountResult = AccountResult{};
    if (services::video_upload_accounts::identityKnown() && core::time::isSynced()) {
      JsonDocument result;
      result["verified"] = true;
      result["time_synced"] = true;
      respond(id, result);
      verifyEvent("verified", nullptr);
      Serial.println("[phone-link] account.verify already verified");
      return;
    }
    JsonDocument result;
    result["verified"] = false;
    result["time_synced"] = core::time::isSynced();
    respond(id, result);
    s_verify = VerifyState{};
    s_verify.state = Verify::Flushing;
    s_verify.step = millis();
    Serial.println("[phone-link] account.verify flushing response before BLE pause");
  } else if (!strcmp(op, "apps.list")) {
    void* memory = psram(sizeof(apps::Catalog));
    if (!memory) { fail(id, "failed", "no memory"); return; }
    s_catalog = new (memory) apps::Catalog{};
    s_catalogTicket = jobs::request(jobs::Operation::Catalog);
    if (!s_catalogTicket) { freeCatalog(); fail(id, "busy", "app storage busy"); return; }
    s_wait = Wait::AppsList; s_waitId = id; s_waitStarted = millis();
  } else if (!strcmp(op, "app.install")) {
    const char* code = args["code"] | "";
    const char* appId = args["id"] | "";
    if (s_install.state != Install::Idle) { fail(id, "busy", "install in progress"); return; }
    core::app_store::Download parsed;
    if (strlen(code) != 6 || !core::app_store::parse(code, parsed)) { fail(id, "invalid", "code"); return; }
    if (!hal::wifi::connected()) { fail(id, "unavailable", "wifi"); return; }
    s_install = InstallState{};
    snprintf(s_install.id, sizeof(s_install.id), "%s", apps::validId(appId) ? appId : code);
    snprintf(s_install.code, sizeof(s_install.code), "%s", code);
    s_install.state = Install::Pausing;
    s_install.started = s_install.step = millis();
    respondEmpty(id);
    installEvent("downloading", nullptr, 0);
  } else if (!strcmp(op, "app.push")) {
    const char* appId = args["id"] | "";
    const char* url = args["url"] | "";
    const char* sha = args["sha256"] | "";
    const uint32_t size = args["size"] | 0u;
    if (s_install.state != Install::Idle) { fail(id, "busy", "install in progress"); return; }
    if (!size || size > apps::kPackageBytes) { fail(id, "invalid", "size"); return; }
    char qr[280];
    core::app_store::Download parsed;
    if (snprintf(qr, sizeof(qr), "origami-app:%s#sha256=%s", url, sha) >= int(sizeof(qr)) ||
        !core::app_store::parse(qr, parsed) || parsed.code[0]) { fail(id, "invalid", "url"); return; }
    uint8_t* data = static_cast<uint8_t*>(psram(size));
    if (!data) { fail(id, "failed", "memory"); return; }
    s_install = InstallState{};
    snprintf(s_install.id, sizeof(s_install.id), "%s", apps::validId(appId) ? appId : "app");
    snprintf(s_install.url, sizeof(s_install.url), "%s", parsed.url);
    snprintf(s_install.sha256, sizeof(s_install.sha256), "%s", parsed.sha256);
    s_install.data = data;
    s_install.size = size;
    s_install.state = Install::Receiving;
    s_install.started = s_install.step = s_install.lastFrame = millis();
    JsonDocument result;
    result["ack"] = kAckFrames;
    respond(id, result);
    Serial.printf("[phone-link] receiving %s (%lu bytes)\n", s_install.id, (unsigned long)size);
  } else if (!strcmp(op, "wifi.scan")) {
    s_scanHoldUntil = millis() + 60000u;
    if (s_join != Join::Idle) { fail(id, "unavailable", "radio"); return; }
    // D3: while the phone carries Kami the station is off and a scan would
    // fail. Unless Wi-Fi is already joined, raise the Setup need and start the
    // scan from the service loop once the station is up.
    // With no saved network there is nothing to join: scan on the idle driver.
    if (hal::wifi::connected() || core::secrets::wifiNetworkCount() == 0) {
      if (!hal::wifi::requestPhoneScan()) { fail(id, "unavailable", "radio"); return; }
    } else {
      s_scanNeedsWifi = true;
      s_scanQueued = false;
      s_scanAskedAt = millis();
    }
    s_scanPending = true;
    respondEmpty(id);
  } else if (!strcmp(op, "setup.reset")) {
    if (!link.encrypted) { fail(id, "unavailable", "encryption required"); return; }
    if (!s_hooks.devReset || !s_hooks.devReset()) { fail(id, "unavailable", "development builds only"); return; }
    respondEmpty(id);
    s_rebootAt = millis() + 800;
  } else if (!strcmp(op, "photo.get")) {
    if (!args["id"].is<uint32_t>()) { fail(id, "invalid", "id"); return; }
    if (s_outBlob.data) { fail(id, "busy", "transfer in progress"); return; }
    const uint32_t photo = args["id"];
    char path[48];
    snprintf(path, sizeof(path), "/photos/IMG_%05lu.jpg", (unsigned long)photo);
    s_photoLoad.reader = hal::sd::StreamReader{};
    if (!hal::sd::openStream(path, &s_photoLoad.reader)) { fail(id, "unavailable", "photo not found"); return; }
    const size_t size = s_photoLoad.reader.size;
    s_photoLoad.data = size && size <= kMaxPhotoBytes ? static_cast<uint8_t*>(psram(size)) : nullptr;
    if (!s_photoLoad.data) { hal::sd::closeStream(&s_photoLoad.reader); fail(id, "failed", "photo size"); return; }
    s_photoLoad.size = size; s_photoLoad.read = 0; s_photoLoad.id = photo;
    s_photoLoad.uplink = false; s_photoLoad.offset = 0; snprintf(s_photoLoad.path, sizeof(s_photoLoad.path), "%s", path);
    mbedtls_sha256_init(&s_photoLoad.sha);
    mbedtls_sha256_starts(&s_photoLoad.sha, 0);
    s_wait = Wait::PhotoLoad; s_waitId = id; s_waitStarted = millis();
  } else if (!strcmp(op, "ap.start")) {
    // Video hotspot (docs/architecture/phone-link-protocol.md, "Video hotspot").
    if (!link.encrypted) { fail(id, "unavailable", "encryption required"); return; }
    const char* ids[services::video_hotspot::kMaxItems];
    size_t count = 0;
    JsonArrayConst list = args["ids"].is<JsonArrayConst>() ? args["ids"].as<JsonArrayConst>()
                                                            : args["video_ids"].as<JsonArrayConst>();
    for (JsonVariantConst v : list) {
      if (count == services::video_hotspot::kMaxItems || !v.is<const char*>()) { fail(id, "invalid", "ids"); return; }
      ids[count++] = v.as<const char*>();
    }
    const bool blocked = hal::wifi::suspended() || services::agent_coordination::isSessionActive() ||
                         s_install.state != Install::Idle || s_outBlob.data;
    const char* reason = "";
    const auto result = services::video_hotspot::start(ids, count, blocked, &reason, testBackendActive());
    if (result != services::video_hotspot::StartResult::Accepted) {
      fail(id, result == services::video_hotspot::StartResult::Busy ? "busy" :
               result == services::video_hotspot::StartResult::Invalid ? "invalid" : "unavailable",
           reason && reason[0] ? reason : services::video_hotspot::startResultName(result));
      return;
    }
    respondEmpty(id);   // ev:ap.ready follows once the AP and HTTP server are up
  } else if (!strcmp(op, "ap.cancel")) {
    services::video_hotspot::cancel("phone");
    respondEmpty(id);
  } else if (!strcmp(op, "ap.receipt")) {
    // The server's receipt for a video the phone fetched over the hotspot
    // (flow 6): record it like a Wi-Fi delivery, with the same owner rule as
    // the uplink (only this account's videos; test fixtures under the test
    // backend), so the video is never uploaded again.
    if (!args["id"].is<const char*>() || !args["media_id"].is<const char*>()) { fail(id, "invalid", "id/media_id"); return; }
    const char* name = args["id"].as<const char*>();
    if (!name[0] || strchr(name, '/') || strstr(name, "..")) { fail(id, "invalid", "id"); return; }
    char path[96];
    snprintf(path, sizeof(path), "/videos/%s", name);
    const bool sameAccount = services::uploads::accountLinked() &&
        (testBackendActive() ? !strncmp(name, "test-", 5)
                             : (services::video_upload_accounts::identityKnown() && s_phoneSameAccount.load()));
    uint32_t bytes = 0, modified = 0;
    const PhoneCarry carry = sameAccount ? phoneMayCarry(path, bytes, modified) : PhoneCarry::Hold;
    bool recorded = false;
    if (carry != PhoneCarry::Hold && !testBackendActive()) recorded = recordPhoneDelivery(path, bytes, modified);
    else if (carry != PhoneCarry::Hold) recorded = services::media_upload_index::forget(path);   // test owner never recorded
    if (recorded)
      if (UploadQueue* queue = services::uploads::readyQueue()) (void)queue->markDeliveredByPhone(path);
    Serial.printf("[hotspot] receipt %s media=%s duplicate=%u recorded=%u%s\n", name, args["media_id"].as<const char*>(),
                  (args["duplicate"] | false) ? 1u : 0u, recorded ? 1u : 0u, sameAccount ? "" : " (not this account)");
    JsonDocument result; result["stored"] = true; result["recorded"] = recorded;
    respond(id, result);
  } else if (!strcmp(op, "location.result")) {
    // The phone's answer to ev:location.get (flow 7b). Coordinates are never logged.
    if (!link.encrypted) { fail(id, "unavailable", "encryption required"); return; }
    services::kami_location::Fix fix;
    fix.known = args["known"] | false;
    if (fix.known) {
      if (!args["lat"].is<double>() || !args["lon"].is<double>()) { fail(id, "invalid", "lat/lon"); return; }
      fix.lat = args["lat"].as<double>(); fix.lon = args["lon"].as<double>();
      fix.accuracy = args["accuracy"] | 0.0f;
      fix.precise = args["precise"] | false;
      fix.exact = !strcmp(args["precision"] | "area", "exact");
      fix.atMs = args["at"] | (uint64_t)0;
    } else {
      snprintf(fix.reason, sizeof(fix.reason), "%s", args["reason"] | "unavailable");
    }
    const uint32_t qid = args["id"] | 0u;
    if (!services::kami_location::onPhoneResult(qid, fix)) { fail(id, "invalid", "unknown or late id"); return; }
    Serial.printf("[location] phone answered id=%lu known=%u accuracy_m=%.0f%s%s\n", (unsigned long)qid,
                  fix.known ? 1u : 0u, fix.known ? fix.accuracy : 0.0f, fix.known ? "" : " reason=", fix.known ? "" : fix.reason);
    respondEmpty(id);
  } else if (!strcmp(op, "relay.status")) {
    // The phone reports whether it can reach the backend right now.
    if (!args["upstream"].is<bool>()) { fail(id, "invalid", "upstream"); return; }
    const bool upstream = args["upstream"].as<bool>();
    s_noUpstream.store(!upstream);
    if (upstream) s_phoneRelay.store(true);
    else setRelayOpen(false, "phone has no upstream");
    Serial.printf("[agent-relay] phone upstream=%u\n", upstream ? 1u : 0u);
    respondEmpty(id);
  } else if (!strcmp(op, "agent.relay")) {
    // The phone opened (or lost) its upstream agent socket. No secrets cross:
    // the phone authenticates upstream with its own account key.
    if (!args["open"].is<bool>()) { fail(id, "invalid", "open"); return; }
    if (args["open"].as<bool>() && services::net_poll::ownedByAnotherAccount()) {
      fail(id, "unavailable", "owned_by_another_account"); return;
    }
    if (args["open"].as<bool>() && !ensureRelay()) { fail(id, "failed", "memory"); return; }
    if (args["open"].as<bool>()) { s_phoneRelay.store(true); s_noUpstream.store(false); s_relayOpenReqId = id; }
    noteRelayFlap(args["open"].as<bool>(), millis());
    setRelayOpen(args["open"].as<bool>(), "phone");
    respondEmpty(id);
  } else if (!strcmp(op, "uplink.pull")) {
    // Like photo.get, from `offset` (resume), in UPLINK frames; ev:uplink.sent.
    if (!args["id"].is<uint32_t>()) { fail(id, "invalid", "id"); return; }
    if (s_outBlob.data || s_wait != Wait::None) { fail(id, "busy", "transfer in progress"); return; }
    const uint32_t photo = args["id"];
    const uint32_t offset = args["offset"] | 0u;
    if (s_qup.active && photo == s_qup.handle) {   // an upload-queue item (photo or voice note)
      snprintf(s_photoLoad.path, sizeof(s_photoLoad.path), "%s", s_qup.path);
      snprintf(s_photoLoad.mime, sizeof(s_photoLoad.mime), "%s", s_qup.mime);
    } else {
      snprintf(s_photoLoad.path, sizeof(s_photoLoad.path), "/photos/IMG_%05lu.jpg", (unsigned long)photo);
      snprintf(s_photoLoad.mime, sizeof(s_photoLoad.mime), "image/jpeg");
    }
    s_photoLoad.reader = hal::sd::StreamReader{};
    if (!hal::sd::openStream(s_photoLoad.path, &s_photoLoad.reader)) { fail(id, "unavailable", "photo not found"); return; }
    const size_t size = s_photoLoad.reader.size;
    if (offset > size) { hal::sd::closeStream(&s_photoLoad.reader); fail(id, "invalid", "offset"); return; }
    s_photoLoad.data = size && size <= kMaxPhotoBytes ? static_cast<uint8_t*>(psram(size)) : nullptr;
    if (!s_photoLoad.data) { hal::sd::closeStream(&s_photoLoad.reader); fail(id, "failed", "photo size"); return; }
    s_photoLoad.size = size; s_photoLoad.read = 0; s_photoLoad.id = photo;
    s_photoLoad.uplink = true; s_photoLoad.offset = offset;
    mbedtls_sha256_init(&s_photoLoad.sha);
    mbedtls_sha256_starts(&s_photoLoad.sha, 0);
    s_wait = Wait::PhotoLoad; s_waitId = id; s_waitStarted = millis();
    Serial.printf("[uplink] pull photo=%lu offset=%lu size=%u\n", (unsigned long)photo, (unsigned long)offset,
                  (unsigned)size);
  } else if (!strcmp(op, "uplink.error")) {
    // The phone could not deliver an offered item (no upstream, server error).
    if (s_qup.active && (args["id"] | 0u) == s_qup.handle) endQueueUplink(false, args["error"] | "phone");
    respondEmpty(id);
  } else if (!strcmp(op, "uplink.receipt")) {
    if (!args["id"].is<uint32_t>() || !args["media_id"].is<const char*>()) { fail(id, "invalid", "id/media_id"); return; }
    UplinkReceipt& r = s_uplinkReceipts[s_uplinkReceiptNext++ % 8];
    r.photo = args["id"]; r.duplicate = args["duplicate"] | false;
    snprintf(r.mediaId, sizeof(r.mediaId), "%s", args["media_id"].as<const char*>());
    Serial.printf("[uplink] receipt photo=%lu media=%s duplicate=%u\n", (unsigned long)r.photo, r.mediaId,
                  r.duplicate ? 1u : 0u);
    if (s_qup.active && r.photo == s_qup.handle) endQueueUplink(true, "receipt");
    JsonDocument result; result["stored"] = true;
    respond(id, result);
#ifdef KAMI_LINK_BENCH
  } else if (!strcmp(op, "bench.tx")) {
    const uint32_t bytes = args["bytes"] | 0u;
    const char* mode = args["mode"] | "ui";
    const BenchMode m = !strcmp(mode, "burst") ? BenchMode::Burst : !strcmp(mode, "spin") ? BenchMode::Spin : BenchMode::Ui;
    if (strcmp(mode, "ui") && strcmp(mode, "burst") && strcmp(mode, "spin")) { fail(id, "invalid", "mode"); return; }
    const uint32_t budget = args["budget_ms"] | 40u;
    if (budget > 200) { fail(id, "invalid", "budget_ms"); return; }
    const uint32_t limit = m == BenchMode::Ui ? kMaxPhotoBytes : 16u * 1024u * 1024u;
    if (!bytes || bytes > limit) { fail(id, "invalid", "bytes"); return; }
    if (s_outBlob.data || s_bench.active || s_bench.pending) {
      fail(id, "busy", "transfer in progress");
      return;
    }
    s_bench.mode = m; s_bench.bytes = bytes; s_bench.budgetMs = budget; s_bench.pending = true;
    JsonDocument result;
    result["bytes"] = bytes; result["mode"] = benchModeName(m); result["chunk"] = uint32_t(frame::blobChunk(s_mtu));
    fillLink(result["link"].to<JsonObject>());
    respond(id, result);
  } else if (!strcmp(op, "bench.rx")) {
    const uint32_t bytes = args["bytes"] | 0u;
    if (!bytes || bytes > 64u * 1024u * 1024u) { fail(id, "invalid", "bytes"); return; }
    if (s_bench.rxActive || s_install.state == Install::Receiving) { fail(id, "busy", "transfer in progress"); return; }
    s_bench.rxActive = true; s_bench.rxBytes = bytes;
    s_bench.rxExpected = s_bench.rxReceived = 0;
    s_bench.rxFrames = s_bench.rxGaps = s_bench.rxPasses = 0;
    s_bench.rxFirstUs = s_bench.rxLastUs = 0; s_bench.rxLastMs = millis();
    s_bench.rxDropBase = hal::ble::linkDroppedFrames();
    JsonDocument result;
    result["bytes"] = bytes; result["chunk"] = uint32_t(frame::blobChunk(s_mtu));
    fillLink(result["link"].to<JsonObject>());
    respond(id, result);
  } else if (!strcmp(op, "bench.tune")) {
    if (args["on"].is<bool>()) hal::ble::setLinkTuning(args["on"].as<bool>());
    JsonDocument result;
    fillLink(result["link"].to<JsonObject>());
    respond(id, result);
#endif
  } else if (!strcmp(op, "time.set")) {
    // BLE-only sessions have no SNTP; TLS needs a plausible clock.
    if (!link.encrypted) { fail(id, "unavailable", "encryption required"); return; }
    if (!args["epoch_ms"].is<int64_t>() && !args["epoch_ms"].is<double>()) { fail(id, "invalid", "epoch_ms"); return; }
    const int64_t epochMs = args["epoch_ms"].as<int64_t>();
    const bool applied = core::time::setFromPhone(epochMs);
    // Flow 7b: the phone's timezone (POSIX TZ); Kami's clock follows it.
    const bool tzApplied = args["tz_posix"].is<const char*>() &&
                           core::time::setTimezoneFromPhone(args["tz_posix"].as<const char*>());
    JsonDocument result;
    result["applied"] = applied;
    result["tz"] = core::time::timezonePosix();
    if (args["tz_posix"].is<const char*>()) result["tz_applied"] = tzApplied;
    result["source"] = core::time::sourceName(core::time::source());
    result["synced"] = core::time::isSynced();
    respond(id, result);
  } else if (!strcmp(op, "leap.begin")) {
    if (!args["land_in_ms"].is<uint32_t>()) { fail(id, "invalid", "land_in_ms"); return; }
    const uint32_t landIn = args["land_in_ms"];
    if (landIn < 150 || landIn > 2000) { fail(id, "invalid", "land_in_ms 150-2000"); return; }
    if (s_visit == Visit::Connect) {   // Connect to app: the visit screen plays the landing
      s_visitLeapAt = millis() + landIn;
      respondEmpty(id);
      return;
    }
    if (!s_hooks.leap || !s_hooks.leap(landIn)) { fail(id, "unavailable", "setup not active"); return; }
    leapSeen = true;
    respondEmpty(id);
  } else if (!strcmp(op, "setup.sync")) {
    const char* phase = args["phase"] | "";
    const bool completed = args["completed"] | false;
    const char* reqLesson = args["lesson"] | "";
    const bool wantDone = completed || !strcmp(phase, "done");
    const bool validPhase = wantDone || !strcmp(phase, "leap_idle") ||
                            !strcmp(phase, "controls") || !strcmp(phase, "photo");
    if (!validPhase) { fail(id, "invalid", "phase"); return; }
    if (!wantDone && !strcmp(phase, "photo") &&
        (!services::video_upload_accounts::identityKnown() || !core::time::isSynced())) {
      fail(id, "unavailable", "account verification or clock sync required");
      return;
    }
    if (wantDone && s_hooks.setupDone && s_hooks.setupDone()) {
      clearLesson();
      JsonDocument result;
      result["setup"] = "done";
      result["setup_phase"] = "done";
      result["covered_by"] = "none";
      result["lesson"] = "done";
      respond(id, result);
      return;
    }
    if (!s_hooks.sync) { fail(id, "unavailable", "setup not active"); return; }
    const auto outcome = s_hooks.sync(wantDone ? "done" : phase, wantDone, reqLesson[0] ? reqLesson : nullptr);
    if (outcome.status != SyncStatus::Ok) {
      fail(id, outcome.status == SyncStatus::Unavailable ? "unavailable" : "failed",
           outcome.error ? outcome.error : "setup not active");
      return;
    }
    if (!wantDone) leapSeen = true;
    if (wantDone || !strcmp(phase, "leap_idle") || !strcmp(phase, "photo")) clearLesson();
    JsonDocument result;
    result["setup"] = wantDone ? "done" : setupState();
    result["setup_phase"] = wantDone ? "done" : setupPhaseState();
    result["covered_by"] = wantDone ? "none" : coveredByState();
    result["lesson"] = wantDone ? "done" : lessonState();
    respond(id, result);
  } else if (!strcmp(op, "lesson.start") || !strcmp(op, "photo.start") || !strcmp(op, "setup.finish")) {
    if (!strcmp(op, "setup.finish") && s_hooks.setupDone && s_hooks.setupDone()) {
      respondEmpty(id);
      return;
    }
    bool (*hook)() = !strcmp(op, "lesson.start") ? s_hooks.lessons :
                     !strcmp(op, "photo.start") ? s_hooks.photo : s_hooks.finish;
    if (!hook || !hook()) { fail(id, "unavailable", "setup not active"); return; }
    if (strcmp(op, "lesson.start") != 0) clearLesson();
    respondEmpty(id);
  } else {
    fail(id, "unknown_op", op);
  }
}

// ---- inbound frames -------------------------------------------------------------------
void resetSession() {
  s_rx.reset();
  s_phoneOwner[0] = '\0';
  s_linkedHere = false;
  s_relayProven = false;
  s_reqHead = s_reqCount = 0;
  s_outLen = s_outSent = 0;
  s_txSeq = 0;
  s_scanPending = false;
  s_scanNeedsWifi = s_scanQueued = false;
  if (s_wifiResult.inQueue) {
    s_wifiResult.inQueue = false;
    s_wifiResult.pending = true;
  }
  if (s_accountResult.inQueue) {
    s_accountResult.inQueue = false;
    s_accountResult.pending = true;
  }
  abandonWait();
  releaseOutBlob();
  setRelayOpen(false, "link session ended");
  endQueueUplink(false, "link closed");
  s_phoneRelay.store(false);
  s_noUpstream.store(false);
#ifdef KAMI_LINK_BENCH
  benchReset();
#endif
}

// BLOB_IN for app.push: in order, no gaps. Acks pace the phone (the BLE ring
// drops frames when full); any gap or overrun fails the install.
void receiveBlob(const uint8_t* payload, size_t bytes) {
  if (s_install.state != Install::Receiving || bytes < frame::kOffsetBytes) return;
  const uint32_t offset = frame::readU32(payload);
  payload += frame::kOffsetBytes;
  bytes -= frame::kOffsetBytes;
  if (offset != s_install.received || bytes > s_install.size - s_install.received) {
    Serial.printf("[phone-link] app.push gap at %lu (expected %lu)\n", (unsigned long)offset,
                  (unsigned long)s_install.received);
    finishInstall("failed", "transfer");
    return;
  }
  memcpy(s_install.data + s_install.received, payload, bytes);
  s_install.received += bytes;
  s_install.lastFrame = millis();
  const bool done = s_install.received == s_install.size;
  if (++s_install.sinceAck >= kAckFrames || done) {
    s_install.sinceAck = 0;
    JsonDocument doc;
    doc["ev"] = "app.recv"; doc["id"] = s_install.id; doc["received"] = (uint32_t)s_install.received;
    event(doc);
  }
  if (done) {
    s_install.state = Install::Pausing;
    s_install.step = millis();
    installEvent("installing");
  }
}

void drainFrames(uint32_t epoch) {
  for (unsigned i = 0; i < kFramesPerPass; ++i) {
    uint32_t frameEpoch = 0;
    const size_t length = hal::ble::takeLinkFrame(s_buf->rxFrame, sizeof(s_buf->rxFrame), &frameEpoch);
    if (!length) return;
    if (frameEpoch != epoch) continue;
    frame::Header header;
    if (!frame::parseHeader(s_buf->rxFrame, length, header)) continue;
    const uint8_t* payload = s_buf->rxFrame + frame::kHeaderBytes;
    const size_t bytes = length - frame::kHeaderBytes;
#ifdef KAMI_LINK_BENCH
    if (header.type == frame::BlobIn && s_bench.rxActive) { benchReceive(payload, bytes); continue; }
#endif
    if (header.type == frame::BlobIn) { receiveBlob(payload, bytes); continue; }
    if (header.type == frame::AgentIn) { receiveRelay(header.flags, payload, bytes); continue; }
    if (header.type != frame::Request) continue;
    const auto result = s_rx.feed(header.type, header.flags & frame::kMore, payload, bytes);
    if (result == frame::Reassembler::Result::Overflow) { fail(0, "invalid", "message too long"); continue; }
    if (result != frame::Reassembler::Result::Complete) continue;
    if (s_reqCount == kRequestSlots) { fail(0, "busy", "request queue full"); continue; }
    char* slot = s_buf->requests[(s_reqHead + s_reqCount) % kRequestSlots];
    memcpy(slot, s_rx.message(), s_rx.length() + 1);
    ++s_reqCount;
  }
}

// ---- visits ----
// UI task. With the permanent BT controller held from boot (Step 4.2), BLE
// resumes advertising immediately in-place beside Wi-Fi with zero radio swaps
// and zero esp_restart() reboots.

void serviceVisit(uint32_t now) {
  if (s_visit == Visit::None || hal::ble::started() || s_visitFailed) return;
  if (!hal::wifi::taskBooted() || hal::ble::suspended()) return;
  if (s_visitRetryAt && int32_t(now - s_visitRetryAt) < 0) return;

  if (hal::ble::init(BLE_DEVICE_NAME)) {
    if (s_visitClearBonds) {
      (void)hal::ble::clearBonds();
      s_visitClearBonds = false;
    }
    hal::wifi::applyModemSleepPolicy();
    s_visitRetryAt = 0;
    Serial.printf("[phone-link] visit: BLE ready in-place (%lu ms)\n",
                  (unsigned long)(now - s_visitAt));
    return;
  }

  // If the permanent BT controller is not active (e.g. lost after a fragmented
  // light-sleep wake), briefly pause background network + Wi-Fi once to free
  // contiguous internal DRAM (~45 KiB), re-establish the permanent BT controller,
  // and immediately restore Wi-Fi alongside BLE.
  if (!hal::ble::controllerActive() && !s_visitRecovered) {
    s_visitRecovered = true;
    services::background_network::RadioPause pause;
    if (pause.acquire(2500) == services::background_network::RadioPause::Result::Acquired) {
      const bool wifiWasUp = !hal::wifi::suspended();
      if (wifiWasUp) {
        hal::wifi::stop();
        vTaskDelay(pdMS_TO_TICKS(60));
      }
      const bool recovered = hal::ble::init(BLE_DEVICE_NAME);
      if (wifiWasUp) hal::wifi::restore();
      if (recovered) {
        if (s_visitClearBonds) {
          (void)hal::ble::clearBonds();
          s_visitClearBonds = false;
        }
        hal::wifi::applyModemSleepPolicy();
        s_visitRetryAt = 0;
        Serial.printf("[phone-link] visit: BLE recovered via radio-pause (%lu ms)\n",
                      (unsigned long)(now - s_visitAt));
        return;
      }
    }
  }

  // Retry transiently for up to 5 s (e.g. while sign-out / TLS teardown finishes)
  // before declaring BLE unavailable.
  if (uint32_t(now - s_visitAt) < 5000u) {
    s_visitRetryAt = now + 250u;
    return;
  }

  s_visitFailed = true;
  Serial.println("[phone-link] visit: BLE unavailable");
  heap_caps_print_heap_info(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

// BLE is the default link and must not stay off. When init() keeps being
// refused for lack of a contiguous internal block (e.g. after wake, once Wi-Fi
// pools fragmented RAM), use the boot order once: take the peripheral
// reservation, stop Wi-Fi (frees its pools), start BLE, then restore Wi-Fi.
// At most kBleRecoveryAttempts per deferral episode, kBleRecoveryGapMs apart,
// so a heap that stays too small cannot make Wi-Fi flap. UI task.
constexpr uint32_t kBleRecoveryDeferMs = 3000, kBleRecoveryGapMs = 60000;
constexpr uint8_t kBleRecoveryAttempts = 2;
uint32_t s_bleRecoveryEpisode = 0, s_bleRecoveryAt = 0;
uint8_t s_bleRecoveryTries = 0;
// After both swaps failed, try again every kBleRecoveryRetryMs (a fresh
// episode) instead of rebooting: phone_link never restarts Kami
// (check_architecture_cleanliness: no-ble-restart).
constexpr uint32_t kBleRecoveryRetryMs = 600000;
void serviceBleRecovery(uint32_t now) {
  const uint32_t since = hal::ble::memoryDeferredSince();
  if (!since || hal::ble::started() || hal::ble::suspended()) return;
  if (since != s_bleRecoveryEpisode) { s_bleRecoveryEpisode = since; s_bleRecoveryTries = 0; }
  if (now - since < kBleRecoveryDeferMs) return;
  if (s_bleRecoveryTries >= kBleRecoveryAttempts) {
    // Both swaps failed this episode: wait, then start a fresh one.
    if (now - s_bleRecoveryAt < kBleRecoveryRetryMs) return;
    Serial.printf("[phone-link] BLE still down %lu ms after %u swaps; trying the boot order again\n",
                  (unsigned long)(now - since), (unsigned)s_bleRecoveryTries);
    s_bleRecoveryTries = 0;
  }
  if (s_bleRecoveryAt && now - s_bleRecoveryAt < kBleRecoveryGapMs) return;
  if (!hal::wifi::taskBooted() || hal::wifi::suspended() || services::video_hotspot::active()) {
    static uint32_t s_blockedLogAt = 0;
    if (now - s_blockedLogAt > 10000u) {
      s_blockedLogAt = now;
      Serial.printf("[phone-link] BLE recovery waiting: wifi_task=%u wifi_suspended=%u hotspot=%u\n",
                    hal::wifi::taskBooted() ? 1u : 0u, hal::wifi::suspended() ? 1u : 0u,
                    services::video_hotspot::active() ? 1u : 0u);
    }
    return;
  }
  s_bleRecoveryAt = now ? now : 1u;
  ++s_bleRecoveryTries;
  services::background_network::PeripheralReservation reservation;
  if (reservation.acquire(false, 1500) != services::background_network::PeripheralReservation::Result::Acquired) {
    Serial.printf("[phone-link] BLE recovery %u/%u: peripheral busy; later\n", s_bleRecoveryTries, kBleRecoveryAttempts);
    return;
  }
  const size_t before = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  hal::wifi::stop();
  const size_t freed = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const bool up = hal::ble::init(BLE_DEVICE_NAME);
  hal::wifi::scheduleRestore();
  reservation.release();
  Serial.printf("[phone-link] BLE recovery %u/%u after %lu ms deferred: largest_internal %u -> %u (Wi-Fi stopped), "
                "BLE %s, Wi-Fi restore scheduled\n", s_bleRecoveryTries, kBleRecoveryAttempts,
                (unsigned long)(now - since), (unsigned)before, (unsigned)freed, up ? "up" : "still deferred");
  if (up) hal::wifi::applyModemSleepPolicy();
  else heap_caps_print_heap_info(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);   // what still splits the block
}

// Phone setup: resume advertising in-place whenever setup is visible and no
// voice turn / setup upload / download is intentionally holding BLE suspended.
uint32_t s_setupBleRetryAt = 0;
void serviceSetupBle(uint32_t now, bool setup) {
  const bool visible = s_hooks.setupVisible && s_hooks.setupVisible();
  const bool wanted = setup && visible && s_visit == Visit::None && !hal::ble::started() && !hal::ble::suspended() &&
                      !s_photoPaused && !s_install.paused && !s_verify.paused;
  if (!wanted) {
    s_setupBleRetryAt = 0;
    return;
  }
  if (!hal::wifi::taskBooted()) return;
  if (s_setupBleRetryAt && int32_t(now - s_setupBleRetryAt) < 0) return;
  if (hal::ble::init(BLE_DEVICE_NAME)) {
    hal::wifi::applyModemSleepPolicy();
    s_setupBleRetryAt = 0;
    Serial.println("[phone-link] setup: BLE resumed in-place");
  } else {
    s_setupBleRetryAt = now + 2000;
    Serial.println("[phone-link] setup: BLE resume deferred; retrying");
  }
}

}  // namespace

void openVisit(Visit purpose) {
  if (purpose == Visit::None) { closeVisit(); return; }
  if (s_visit == purpose) return;
  s_visit = purpose; s_visitFailed = false; s_visitRecovered = false;
  s_visitClearBonds = (purpose == Visit::Connect && !s_preparingConnect);
  s_visitAt = millis(); s_visitActivityAt = s_visitAt ? s_visitAt : 1u; s_visitRetryAt = 0;
  s_visitInstall = {};
  s_visitLeapAt = 0;
  if (s_visitClearBonds && hal::ble::controllerActive()) {
    (void)hal::ble::clearBonds();
    s_visitClearBonds = false;
  }
  Serial.printf("[phone-link] visit open: %s\n", visitName(purpose));
}

void closeVisit() {
  if (s_visit == Visit::None) return;
  s_visit = Visit::None; s_visitFailed = false; s_visitRecovered = false;
  s_visitClearBonds = false;
  s_visitRetryAt = 0; s_visitLeapAt = 0; s_visitActivityAt = 0;
  Serial.println("[phone-link] visit closed");
}

uint32_t visitLeapAt() { return s_visit == Visit::Connect ? s_visitLeapAt : 0; }

VisitState visitState() {
  if (s_visit == Visit::None) return VisitState::Closed;
  if (hal::ble::started()) return VisitState::Ready;
  return s_visitFailed ? VisitState::Unavailable : VisitState::Starting;
}

InstallView installView() {
  InstallView v;
  if (s_install.state != Install::Idle && s_install.id[0]) {
    v.active = true;
    v.percent = s_install.state == Install::Receiving && s_install.size
        ? int(s_install.received * 100 / s_install.size) : -1;
    s_visitInstall.seen = true;
  } else if (s_visitInstall.seen && s_installResult.id[0]) {
    v.done = s_installResult.installed; v.failed = !s_installResult.installed;
  }
  return v;
}

void configure(const Hooks& hooks) { s_hooks = hooks; }

bool connected() { return s_connected; }

void noteUserInput(uint32_t now) { noteVisitActivity(now); }

bool shouldKeepAwake(uint32_t now) {
  if (services::video_hotspot::active()) return true;
  if (s_install.state != Install::Idle) return true;
  if (s_join != Join::Idle) return true;
  if (s_account != Account::Idle) return true;
  if (s_verify.state != Verify::Idle) return true;
  if (s_wait != Wait::None) return true;
  if (s_outBlob.data != nullptr) return true;
  if (s_visitLeapAt != 0) return true;
  if (s_visit != Visit::None && s_connected && s_visitActivityAt != 0 &&
      uint32_t(now - s_visitActivityAt) < kVisitKeepAwakeMs) {
    return true;
  }
  return false;
}

namespace { int s_bondCount = 0; uint32_t s_bondSampledAt = 0; bool s_bondSampled = false; }
static void sampleBonds(uint32_t now) {
  if (s_bondSampled && uint32_t(now - s_bondSampledAt) < 2000u) return;
  const int bonds = hal::ble::bondCount();
  if (bonds < 0) return;  // Unknown: keep the last observation.
  s_bondCount = bonds;
  s_bondSampled = true;
  s_bondSampledAt = now;
}
Presence presence() {
  return s_connected ? Presence::Linked : s_bondCount > 0 ? Presence::Paired : Presence::None;
}

// Last lesson event, resent to a phone that reconnects (publishLesson).
// Uses the same 800 ms post-reconnect settle window as other retained events
// so notifications are never dropped while iOS finishes subscribing.
struct LastLesson { char page[16]; char text[400]; uint32_t at; bool pending; };
LastLesson s_lesson = {};
bool sendLesson() {
  if (!s_connected || !s_lesson.page[0]) return false;
  JsonDocument doc; doc["ev"] = "lesson"; doc["page"] = s_lesson.page;
  if (s_lesson.text[0]) doc["text"] = s_lesson.text;
  return enqueueDoc(frame::Event, doc);
}
void service(uint32_t now) {
  const auto link = hal::ble::linkStatus();
  const bool setup = s_hooks.setupActive && s_hooks.setupActive();
  const bool onboarded = s_hooks.setupDone && s_hooks.setupDone();
  // After onboarding only an open visit keeps BLE beside Wi-Fi. Keep phoneSession
  // active across BLE-paused operations and their pending reconnect delivery.
  hal::wifi::setPhoneSession(setup || s_visit != Visit::None || s_verify.paused || s_photoPaused ||
                             s_photoPausePending || s_install.paused || s_relayOpen.load() || services::video_hotspot::active() ||
                             ((link.connected || s_accountResult.pending || s_installResult.pending) && !onboarded));
  services::video_hotspot::serviceUi(now);
  sampleBonds(now);
  serviceVisit(now);
  serviceSetupBle(now, setup);
  if (s_photoPausePending) {
    const bool readyToPause = !s_connected ||
                              (s_outLen == 0 && !s_photoTaken.pending && s_photoFlushedAt != 0 &&
                               now - s_photoFlushedAt >= kPhotoPauseGraceMs) ||
                              now - s_photoPauseRequestedAt >= kPhotoPauseFlushTimeoutMs;
    if (s_connected && s_outLen == 0 && !s_photoTaken.pending && s_photoFlushedAt == 0) {
      s_photoFlushedAt = now ? now : 1;
    }
    if (readyToPause) {
      s_photoPausePending = false;
      s_photoFlushedAt = 0;
      if (!s_photoPaused) {
        s_photoPaused = true;
        s_photoPausedAt = now;
        hal::wifi::pausePhoneBle(true);
        Serial.println("[phone-link] setup photo.taken flushed; phone link paused for upload");
      }
    }
  }
  serviceBleRecovery(now);
  if (s_photoPaused) {
    // The camera hands the radio back while BLE still holds its memory, so the
    // first Wi-Fi restart can fail; BLE is paused now, so retry until joined.
    static uint32_t s_photoRestoreAt = 0;
    if (!hal::wifi::connected() && now - s_photoRestoreAt > 5000) {
      s_photoRestoreAt = now;
      hal::wifi::scheduleRestore();
      Serial.println("[phone-link] setup photo waiting for Wi-Fi; restarting it");
    }
    UploadQueue* queue = services::uploads::readyQueue();
    const auto counts = queue ? queue->counts() : UploadQueue::Counts{};
    const bool drained = queue && counts.pending == 0 && counts.active == 0;
    if (drained || now - s_photoPausedAt > kPhotoPauseMaxMs) {
      s_photoPaused = false;
      if ((s_install.state == Install::Idle || !s_install.paused) && !s_verify.paused)
        hal::wifi::pausePhoneBle(false);
      Serial.printf("[phone-link] setup photo %s; phone link resumed\n", drained ? "uploaded" : "upload still pending");
    }
  }

  if (link.epoch != s_epoch || link.connected != s_connected) {
    const bool wasConnected = s_connected;
    if (s_buf) resetSession();
    s_epoch = link.epoch;
    s_connected = link.connected && ensureBuffers();
    s_connectedAt = now;
    if (s_connected != wasConnected)
      Serial.printf("[phone-link] %s mtu=%u encrypted=%u\n", s_connected ? "connected" : "disconnected",
                    (unsigned)link.mtu, link.encrypted ? 1u : 0u);
    if (s_connected && !wasConnected) noteVisitActivity(now);
    // A phone that reconnects mid-lesson (Bluetooth is down for voice turns)
    // gets the current lesson state again after the 800 ms settle window.
    if (s_connected && !wasConnected && s_lesson.page[0] && now - s_lesson.at < 600000) {
      s_lesson.pending = true;
    }
  }
  s_mtu = link.mtu;
  // Location (flow 7b): only an encrypted, linked phone can answer.
  services::kami_location::setPhoneConnected(s_connected && link.encrypted);
  serviceRadioPolicy(now, link.encrypted);

  if (s_rebootAt && int32_t(now - s_rebootAt) >= 0) {
    (void)hal::ble::clearBonds();
    Serial.println("[phone-link] setup reset: restarting into phone setup");
    Serial.flush();
    ESP.restart();
  }
  // These continue without a phone; their events are dropped while disconnected.
  serviceJoin(now);
  serviceAccount(now);
  serviceVerify(now);
  serviceInstall(now);
  if (!s_connected) return;

  drainFrames(link.epoch);
  serviceWait(now);
  while (s_wait == Wait::None && s_reqCount) {
    char* request = s_buf->requests[s_reqHead];
    s_reqHead = (s_reqHead + 1) % kRequestSlots;
    --s_reqCount;
    dispatch(request, now);
  }
  if (s_scanPending && s_scanNeedsWifi && !s_scanQueued && hal::wifi::connected() &&
      hal::wifi::requestPhoneScan()) {
    s_scanQueued = true;
    Serial.println("[phone-link] wifi.scan: Wi-Fi back for the phone's scan");
  }
  if (s_scanPending) {
    hal::wifi::PhoneNetwork networks[hal::wifi::kPhoneNetworksMax];
    const bool waitingForRadio = s_scanNeedsWifi && !s_scanQueued;
    int count = waitingForRadio ? -1 : hal::wifi::takePhoneScan(networks, hal::wifi::kPhoneNetworksMax);
    if (waitingForRadio && now - s_scanAskedAt > 20000u) count = -2;
    if (count != -1) {
      s_scanPending = false;
      s_scanNeedsWifi = s_scanQueued = false;
      JsonDocument doc;
      doc["ev"] = "wifi.networks";
      if (count < 0) doc["error"] = "scan";
      JsonArray list = doc["networks"].to<JsonArray>();
      for (int i = 0; i < count; ++i) {
        // Stay inside the 2048-byte message limit (long SSIDs, many networks).
        if (measureJson(doc) > 1900) break;
        JsonObject n = list.add<JsonObject>();
        n["ssid"] = networks[i].ssid; n["rssi"] = networks[i].rssi; n["secure"] = networks[i].secure;
      }
      event(doc);
    }
  }
  if (s_installResult.pending && now - s_connectedAt > 800) {
    s_installResult.pending = false;
    JsonDocument doc;
    doc["ev"] = "install"; doc["id"] = s_installResult.id;
    doc["phase"] = s_installResult.installed ? "installed" : "failed";
    if (s_installResult.error) doc["error"] = s_installResult.error;
    event(doc);
  }
  if (s_wifiResult.pending && now - s_connectedAt > 800) {
    s_wifiResult.pending = false;
    wifiEvent(s_wifiResult.joined ? "joined" : "failed", s_wifiResult.error, s_wifiResult.ssid);
  }
  if (s_accountResult.pending && now - s_connectedAt > 800) {
    s_accountResult.pending = false;
    verifyEvent(s_accountResult.phase, s_accountResult.error);
  }
  if (s_lesson.pending && s_lesson.page[0] && now - s_connectedAt > 800) {
    if (now - s_lesson.at >= 600000 || sendLesson()) s_lesson.pending = false;
  }
  if (s_photoTaken.pending && now - s_connectedAt > 800) {
    JsonDocument doc;
    doc["ev"] = "photo.taken"; doc["id"] = s_photoTaken.id; doc["size"] = s_photoTaken.size;
    doc["w"] = s_photoTaken.w; doc["h"] = s_photoTaken.h;
    if (enqueueDoc(frame::Event, doc)) s_photoTaken.pending = false;
  }
  // Upload queue -> phone (route Phone): offer one item at a time.
  if (s_qup.active) {
    if (now - s_qup.offeredAt > kQueueUplinkTimeoutMs) endQueueUplink(false, "timeout");
  } else if (agentRelayCapable() && !services::agent_coordination::isSessionActive() && !s_outBlob.data &&
             s_wait == Wait::None && s_outLen == 0) {
    UploadQueue* queue = services::uploads::readyQueue();
    QueueItem item;
    // Same signed-in / identity gates as Wi-Fi, plus the same-account proof.
    // Under a development test backend only test-* fixtures are claimable
    // (claimForPhone) and no owner is ever recorded, so the proof is skipped.
    const bool mayOffer = services::uploads::accountLinked() &&
        (testBackendActive() || (services::video_upload_accounts::identityKnown() && s_phoneSameAccount.load()));
    uint32_t bytes = 0, modified = 0;
    PhoneCarry carry = PhoneCarry::Hold;
    if (mayOffer && queue && queue->phoneRoute() && queue->claimForPhone(item, !testBackendActive()) &&
        (carry = phoneMayCarry(item.filePath, bytes, modified)) != PhoneCarry::Send) {
      // Not for the phone: already delivered here, or another account's / unknown.
      if (carry == PhoneCarry::AlreadySent && recordPhoneDelivery(item.filePath, bytes, modified))
        queue->phoneTransferDone(item.filePath, true);
      else
        queue->phoneTransferDone(item.filePath, false, 600000u);
      Serial.printf("[uplink] queue item %s not offered to the phone (%s)\n", item.fileName,
                    carry == PhoneCarry::AlreadySent ? "already delivered" : "owner check");
    } else if (mayOffer && carry == PhoneCarry::Send) {
      if (!bytes) {
        size_t sz = 0;
        if (hal::sd::fileInfo(item.filePath, sz, modified)) bytes = uint32_t(sz);
      }
      s_qup.active = true;
      s_qup.bytes = bytes; s_qup.modified = modified;
      s_qup.handle = queueUplinkHandle(item.filePath, bytes, modified, item.capturedAtUnix, s_phoneOwner);
      s_qup.offeredAt = now;
      snprintf(s_qup.path, sizeof(s_qup.path), "%s", item.filePath);
      snprintf(s_qup.mime, sizeof(s_qup.mime), "%s", item.mimeType);
      snprintf(s_qup.name, sizeof(s_qup.name), "%s", item.fileName);
      snprintf(s_qup.kind, sizeof(s_qup.kind), "%s", item.type);
      JsonDocument doc;
      doc["ev"] = "uplink.offer"; doc["id"] = s_qup.handle; doc["kind"] = s_qup.kind;
      doc["name"] = s_qup.name; doc["mime"] = s_qup.mime; doc["queue"] = true;
      event(doc);
      Serial.printf("[uplink] offer queue item %s as %lu\n", s_qup.name, (unsigned long)s_qup.handle);
    }
  }
  // Hotspot events wait in their own ring until a phone is linked to read them.
  {
    char json[1100];
    while (s_outLen + 3 + 1100 <= kOutBytes && services::video_hotspot::takeEvent(json, sizeof(json))) {
      if (!sendEvent(json)) Serial.println("[hotspot] event dropped");
    }
  }
  {
    char json[220];
    if (services::kami_location::nextOutgoing(json, sizeof(json)) && !sendEvent(json))
      Serial.println("[location] ev:location.get dropped");
  }
  // Agent relay first (live audio), then queued JSON and any blob transfer.
  sendRelay();
  sendPending();
#ifdef KAMI_LINK_BENCH
  if (s_bench.pending && !s_outLen) benchStart();
  benchService();
  benchRxService(now);
#endif
}

bool sendEvent(const char* json) { return json && enqueue(frame::Event, json, strlen(json)); }

void publishLesson(const char* page, const char* text) {
  if (!page) return;
  snprintf(s_lesson.page, sizeof(s_lesson.page), "%s", page);
  snprintf(s_lesson.text, sizeof(s_lesson.text), "%s", text ? text : "");
  const uint32_t now = millis();
  s_lesson.at = now;
  if (s_connected && now - s_connectedAt > 800 && sendLesson()) {
    s_lesson.pending = false;
  } else {
    s_lesson.pending = true;
  }
}
void clearLesson() { s_lesson = {}; }
void publishInput(char button, bool down) {
  if (!s_connected) return;
  const char name[2] = {button, 0};
  JsonDocument doc; doc["ev"] = "input"; doc["btn"] = name; doc["phase"] = down ? "down" : "up"; event(doc);
}
void publishWheel(int delta) {
  if (!s_connected || !delta) return;
  const int steps = delta < 0 ? (-delta > 4 ? 4 : -delta) : (delta > 4 ? 4 : delta);
  for (int i = 0; i < steps; ++i) sendEvent(delta > 0 ? "{\"ev\":\"input\",\"btn\":\"wheel\",\"delta\":1}"
                                                     : "{\"ev\":\"input\",\"btn\":\"wheel\",\"delta\":-1}");
}
void leapLanded() { sendEvent("{\"ev\":\"leap.landed\"}"); }

void notePhotoFailed(const char* reason) {
  Serial.printf("[phone-link] setup photo failed: %s\n", reason ? reason : "?");
  if (!s_connected) return;
  JsonDocument doc; doc["ev"] = "photo.failed"; doc["error"] = reason ? reason : "cancelled"; event(doc);
}
void notePhotoTaken(uint32_t id, const char* path) {
  PhotoTaken taken; taken.pending = true; taken.id = id;
  hal::sd::StreamReader reader;
  if (path && hal::sd::openStream(path, &reader)) {
    taken.size = uint32_t(reader.size);
    // Exif is inserted ahead of SOF; a bounded prefix covers the device's own
    // APP1 segment. Unknown dimensions are reported as zero.
    const size_t prefix = reader.size < 8192 ? reader.size : 8192;
    uint8_t* head = static_cast<uint8_t*>(psram(prefix ? prefix : 1));
    if (head && hal::sd::readStream(&reader, head, prefix) == prefix)
      (void)core::phone_link::jpegSize(head, prefix, taken.w, taken.h);
    heap_caps_free(head);
    hal::sd::closeStream(&reader);
  }
  s_photoTaken = taken;
  // Notify the connected phone immediately so it can display an uploading state
  // before BLE yields internal memory to the Wi-Fi TLS upload.
  if (s_connected) {
    JsonDocument doc;
    doc["ev"] = "photo.taken"; doc["id"] = taken.id; doc["size"] = taken.size;
    doc["w"] = taken.w; doc["h"] = taken.h;
    if (enqueueDoc(frame::Event, doc)) {
      s_photoTaken.pending = false;
      sendPending();
    }
  }
  // During setup, free BLE's internal memory so the upload's TLS can run,
  // deferring pause briefly while connected so `photo.taken` reaches the phone.
  if (!s_photoPaused && !s_photoPausePending && s_hooks.setupActive && s_hooks.setupActive()) {
    if (s_connected) {
      s_photoPausePending = true;
      s_photoPauseRequestedAt = millis();
      s_photoFlushedAt = s_outLen == 0 && !s_photoTaken.pending ? (s_photoPauseRequestedAt ? s_photoPauseRequestedAt : 1) : 0;
      Serial.println("[phone-link] setup photo queued; flushing photo.taken before BLE pause");
    } else {
      s_photoPaused = true;
      s_photoPausedAt = millis();
      hal::wifi::pausePhoneBle(true);
      Serial.println("[phone-link] setup photo queued; phone link paused for upload");
    }
  }
  Serial.printf("[phone-link] photo.taken pending=%u id=%lu size=%lu %ux%u\n",
                s_photoTaken.pending ? 1u : 0u, (unsigned long)id,
                (unsigned long)taken.size, (unsigned)taken.w, (unsigned)taken.h);
}

void prepareForSleep() {
  const bool hotspot = services::video_hotspot::active();
  const bool stopped = services::video_hotspot::stopNow("sleep", 1500);
  const bool relay = s_relayOpen.load();
  setRelayOpen(false, "sleep");
  const bool blob = s_outBlob.data != nullptr;
  const size_t blobSent = s_outBlob.sent;
  if (blob) releaseOutBlob();
  endQueueUplink(false, "sleep");
  Serial.printf("[phone-link] sleep checkpoint hotspot=%u(stopped=%u) relay=%u blob=%u@%u\n", hotspot ? 1u : 0u,
                stopped ? 1u : 0u, relay ? 1u : 0u, blob ? 1u : 0u, (unsigned)blobSent);
}

bool offerUplink(uint32_t photo) {
  if (!s_connected) return false;
  char json[96];
  snprintf(json, sizeof(json), "{\"ev\":\"uplink.offer\",\"id\":%lu,\"kind\":\"image\"}", (unsigned long)photo);
  return sendEvent(json);
}

uint32_t queueUplinkHandle(const char* path, uint32_t bytes, uint32_t modified,
                           uint32_t capturedAt, const char* owner) {
  uint32_t h = 2166136261u;
  auto mix = [&](const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
  };
  if (path) mix(path, strlen(path));
  mix(&bytes, sizeof(bytes));
  mix(&modified, sizeof(modified));
  mix(&capturedAt, sizeof(capturedAt));
  if (owner && owner[0]) mix(owner, strlen(owner));
  return 1000u + ((h & 0x7FFFFFFFu) % (0x7FFFFFFFu - 1000u));
}

bool agentRelayOpen() { return s_relayOpen.load(); }
bool agentRelayCapable() {
  return s_connected && s_phoneRelay.load() && !s_noUpstream.load() && !relayFlapping(millis()) &&
         !services::net_poll::ownedByAnotherAccount();
}
bool phoneNoUpstream() { return s_connected && s_noUpstream.load(); }
bool agentRelayHeld() { return relayFlapping(millis()); }
uint32_t agentRelayEpoch() { return s_relayEpoch.load(); }
size_t agentRelayWritable() {
  if (!s_relayOpen.load() || !s_relayReady.load()) return 0;
  const size_t space = xMessageBufferSpacesAvailable(s_relay.out);
  return space > sizeof(size_t) + 1 ? space - sizeof(size_t) - 1 : 0;
}
bool agentRelaySend(bool binary, const uint8_t* data, size_t length) {
  if (!data || !length || length > kAgentRelayMessageMax || agentRelayWritable() < length + 1) return false;
  // Worker-owned staging record [flags][payload], retained in PSRAM.
  static uint8_t* record = nullptr;
  if (!record) record = static_cast<uint8_t*>(psram(kAgentRelayMessageMax + 1));
  if (!record) return false;
  record[0] = binary ? frame::kBinary : 0;
  memcpy(record + 1, data, length);
  return xMessageBufferSend(s_relay.out, record, length + 1, 0) == length + 1;
}
size_t agentRelayTake(char* out, size_t capacity) {
  if (!out || capacity < 2 || !s_relayReady.load()) return 0;
  if (capacity > kRelayInMessageMax) {
    const size_t got = xMessageBufferReceive(s_relay.in, out, capacity - 1, 0);
    out[got] = 0;
    return got;
  }
  static char* scratch = nullptr;  // worker-owned
  if (!scratch) scratch = static_cast<char*>(psram(kRelayInMessageMax + 1));
  if (!scratch) return 0;
  const size_t got = xMessageBufferReceive(s_relay.in, scratch, kRelayInMessageMax + 1, 0);
  if (!got || got > capacity - 1) return 0;
  memcpy(out, scratch, got);
  out[got] = 0;
  return got;
}
void agentRelayRequest(bool connect) {
  (void)ensureRelay();
  if (connect) s_relayRequest.fetch_or(1);
  else { s_relayRequest.fetch_and(~1); s_relayRequest.fetch_or(2); }
}

}}  // namespace services::phone_link
