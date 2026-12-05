#include "widgets/sync.h"
#include "services/phone_link.h"
#include "services/video_upload_accounts.h"
#include "services/peripheral_reservation.h"
#include "services/background_network.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <mbedtls/sha256.h>
#include <new>
#include <string.h>

#include "core/device_id.h"
#include "core/menu_config.h"
#include "core/phone_link_frame.h"
#include "core/secrets.h"
#include "core/wifi_qr_parser.h"
#include "hal/app_storage.h"
#include "hal/hal_ble.h"
#include "hal/hal_power.h"
#include "hal/hal_sd.h"
#include "core/app_store_qr.h"
#include "hal/hal_tasks.h"
#include "hal/hal_wifi.h"
#include "services/net_poll.h"
#include "services/uploads.h"
#include "services/wifi_qr_session.h"
#include "widgets/storage.h"

namespace services { namespace phone_link {
namespace {
namespace frame = core::phone_link;
namespace apps = services::custom_apps;
namespace jobs = widgets::storage;

constexpr size_t kOutBytes = 8192;           // queued responses/events
constexpr size_t kRequestSlots = 4;          // reassembled requests awaiting dispatch
constexpr unsigned kFramesPerPass = 16;      // rx frames drained per service()
constexpr unsigned kNotifiesPerPass = 4;     // notifications per service()
constexpr size_t kSdBytesPerPass = 16 * 1024;
constexpr size_t kHashBytesPerPass = 32 * 1024;
constexpr size_t kMaxPhotoBytes = 4u * 1024u * 1024u;
constexpr uint32_t kProgressEvery = 64 * 1024;
constexpr unsigned kAckFrames = 8;            // app.recv after this many BLOB_IN frames
constexpr uint32_t kReceiveIdleMs = 15000;    // abandon an inbound app that stops arriving
// widget_poll needs one contiguous internal block for its stack; below this,
// BLE steps aside while the worker installs.
constexpr size_t kInstallWorkerRoom = 14 * 1024;
uint32_t s_rebootAt = 0;
bool s_scanPending = false;   // wifi.scan accepted; wifi.networks follows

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
// holds during a phone session, so the link pauses until the queue drains.
bool s_photoPaused = false;
uint32_t s_photoPausedAt = 0;
constexpr uint32_t kPhotoPauseMaxMs = 180000;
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
struct OutBlob { uint8_t* data = nullptr; size_t size = 0, sent = 0; uint32_t id = 0; } s_outBlob;
void releaseOutBlob() { heap_caps_free(s_outBlob.data); s_outBlob = OutBlob{}; }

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
    } else if (s_outBlob.data && s_outBlob.sent < s_outBlob.size) {
      // BLOB_OUT only after every queued JSON message, so the photo.get
      // response precedes its first chunk.
      blob = true;
      chunk = s_outBlob.size - s_outBlob.sent;
      if (chunk > frame::blobChunk(s_mtu)) chunk = frame::blobChunk(s_mtu);
      more = s_outBlob.sent + chunk < s_outBlob.size;
      frame::writeHeader(tx, frame::BlobOut, more ? frame::kMore : 0, s_txSeq);
      frame::writeU32(tx + frame::kHeaderBytes, uint32_t(s_outBlob.sent));
      memcpy(tx + frame::kHeaderBytes + frame::kOffsetBytes, s_outBlob.data + s_outBlob.sent, chunk);
      length = frame::kHeaderBytes + frame::kOffsetBytes + chunk;
    } else {
      return;
    }
    if (hal::ble::sendLink(tx, length) != hal::ble::LinkSend::Sent) return;  // retry next pass
    ++s_txSeq;
    if (blob) {
      s_outBlob.sent += chunk;
      if (s_outBlob.sent >= s_outBlob.size) {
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
enum class Swap : uint8_t { Wait, Acquire, Done };
Visit s_visit = Visit::None;
uint32_t s_visitLeapAt = 0;   // Connect visit: when the leaping eyes land
// Survives esp_restart (not a power cycle): a visit to reopen with BLE first.
constexpr uint32_t kBootVisitMagic = 0x4B560000u;
RTC_NOINIT_ATTR uint32_t s_bootVisitWord;
bool s_bootVisitUsed = false;  // this boot came from a visit restart; cleared when it closes
constexpr uint32_t kBootSetupMagic = 0x4B530001u;
RTC_NOINIT_ATTR uint32_t s_bootSetupWord;
bool s_bootSetupUsed = false;  // this boot already came from a setup restart
const char* visitName(Visit v) {
  return v == Visit::Apps ? "apps" : v == Visit::WiFi ? "wifi" : "connect";
}
Swap s_swapStage = Swap::Done;
bool s_visitFailed = false;
uint32_t s_visitAt = 0;
background_network::PeripheralReservation s_swap;
struct VisitInstall { bool seen = false; } s_visitInstall;

const char* setupState() {
  if (s_hooks.setupDone && s_hooks.setupDone()) return "done";
  if (leapSeen || core::secrets::backendConfig().apiKey[0] || core::secrets::wifiNetworkCount() > 0)
    return "in_setup";
  return "unpaired";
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

// A join that needed BLE paused finishes while the phone is away; its
// terminal status is kept and re-sent after the phone resubscribes.
struct WifiResult { bool pending = false; bool joined = false; const char* error = nullptr; } s_wifiResult;
void wifiEvent(const char* phase, const char* error) {
  const bool terminal = !strcmp(phase, "joined") || !strcmp(phase, "failed");
  if (terminal && !s_connected) {
    s_wifiResult.pending = true; s_wifiResult.joined = !strcmp(phase, "joined"); s_wifiResult.error = error;
    return;
  }
  JsonDocument doc;
  doc["ev"] = "wifi.status"; doc["phase"] = phase; doc["ssid"] = s_joinSsid;
  if (error) doc["error"] = error;
  event(doc);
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
      const auto join = session.join(s_joinCredentials, s_joinStarted);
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

// ---- account.link -----------------------------------------------------------------
enum class Account : uint8_t { Idle, WaitWifi, Registering };
Account s_account = Account::Idle;
uint32_t s_accountDeadline = 0;
void accountEvent(const char* phase, const char* error) {
  JsonDocument doc; doc["ev"] = "account.status"; doc["phase"] = phase;
  if (error) doc["error"] = error;
  event(doc);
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
  uint32_t ticket = 0, started = 0, step = 0, lastFrame = 0;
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
    const bool pushed = s_install.data != nullptr;
    const bool roomless = !widgets::sync::pollTaskRunning() &&
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < kInstallWorkerRoom;
    if (pushed && roomless) {
      // Keep BLE: stopping NimBLE beside Wi-Fi leaves its controller region
      // split, so it could not restart. Borrow net_poll's static stack instead.
      services::net_poll::requestStop();
      hal::tasks::allowWidgetPollOnNetworkStack(true);
      s_install.borrowed = true;
      s_install.state = Install::Yielding;
      s_install.step = now;
      return;
    }
    // A Wi-Fi download needs TLS headroom, which only BLE's memory provides.
    if (!pushed) { hal::wifi::pausePhoneBle(true); s_install.paused = true; }
    const uint32_t ticket = pushed
        ? jobs::requestReceived(s_install.data, s_install.size, s_install.url, s_install.sha256)
        : jobs::requestDownload(s_install.code);
    releaseInbound();  // storage owns its copy
    if (!ticket) { finishInstall("failed", "busy"); return; }
    s_install.ticket = ticket;
    s_install.started = now;
    s_install.state = Install::Running;
    Serial.printf("[phone-link] installing %s (%s, ble %s) internal largest=%u\n", s_install.id,
                  pushed ? "pushed" : "download", s_install.paused ? "paused" : "kept",
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return;
  }
  if (s_install.state == Install::Yielding) {
    // net_poll retires, then the idle hook frees its stack; spawn retries until then.
    const uint32_t ticket = services::net_poll::running() ? 0
        : jobs::requestReceived(s_install.data, s_install.size, s_install.url, s_install.sha256);
    if (!ticket) {
      if (now - s_install.step > 8000) finishInstall("failed", "busy");
      return;
    }
    releaseInbound();
    s_install.ticket = ticket;
    s_install.started = now;
    s_install.state = Install::Running;
    Serial.printf("[phone-link] installing %s (pushed, ble kept, borrowed stack)\n", s_install.id);
    return;
  }
  if (s_install.state == Install::Resuming) {
    if (widgets::sync::pollTaskRunning() && now - s_install.step < 5000) return;
    if (s_install.paused && !s_photoPaused) hal::wifi::pausePhoneBle(false);
    if (s_install.borrowed) {
      hal::tasks::allowWidgetPollOnNetworkStack(false);
      services::net_poll::requestStart();
    }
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

// ---- asynchronous requests (answered in order) -----------------------------------
enum class Wait : uint8_t { None, AppsList, PhotoLoad };
Wait s_wait = Wait::None;
uint32_t s_waitId = 0, s_waitStarted = 0, s_catalogTicket = 0;
apps::Catalog* s_catalog = nullptr;
struct PhotoLoad {
  hal::sd::StreamReader reader;
  uint8_t* data = nullptr; size_t size = 0, read = 0; uint32_t id = 0;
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
    respond(s_waitId, doc);
    s_outBlob.data = s_photoLoad.data; s_outBlob.size = s_photoLoad.size;
    s_outBlob.sent = 0; s_outBlob.id = s_photoLoad.id;
    s_photoLoad.data = nullptr;
    s_wait = Wait::None;
  }
}

// ---- photo.taken retention ----------------------------------------------------------
struct PhotoTaken { bool pending = false; uint32_t id = 0, size = 0; uint16_t w = 0, h = 0; } s_photoTaken;

// ---- request dispatch ----------------------------------------------------------------
bool validSsid(const char* s) { return s && s[0] && strlen(s) < sizeof(core::wifi_qr::Credentials::ssid); }

void dispatch(const char* json) {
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

  if (!strcmp(op, "hello")) {
    JsonDocument doc;
    doc["v"] = 1; doc["fw"] = core::device::firmwareVersion(); doc["device_id"] = core::device::id();
    doc["name"] = hal::ble::advertisedName(); doc["setup"] = setupState();
    if (s_visit != Visit::None) doc["visit"] = visitName(s_visit);
    fillWifi(doc["wifi"].to<JsonObject>());
    doc["account"]["linked"] = accountLinked();
    // Lets the phone check "same account?" before it links (hashes only).
    if (link.encrypted) {
      char key[65], owner[65];
      services::video_upload_accounts::phoneIdentity(key, owner);
      if (key[0]) doc["account"]["key"] = key;
      if (owner[0]) doc["account"]["owner"] = owner;
    }
    respond(id, doc);
  } else if (!strcmp(op, "device.state")) {
    const auto power = hal::power::read();
    JsonDocument doc;
    if (power.battery_percent <= 100) doc["battery"] = power.battery_percent; else doc["battery"] = nullptr;
    doc["charging"] = hal::power::charging(power);
    fillWifi(doc["wifi"].to<JsonObject>());
    doc["fw"] = core::device::firmwareVersion();
    doc["account"]["linked"] = accountLinked();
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
    memset(&s_joinCredentials, 0, sizeof(s_joinCredentials));
    strcpy(s_joinCredentials.ssid, ssid); strcpy(s_joinCredentials.pass, pass);
    strcpy(s_joinSsid, ssid);
    s_joinStarted = s_joinStep = millis();
    s_join = Join::Admitting;
    respondEmpty(id);
    wifiEvent("connecting", nullptr);
  } else if (!strcmp(op, "account.link")) {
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
    if (!hal::wifi::requestPhoneScan()) { fail(id, "unavailable", "radio"); return; }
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
    mbedtls_sha256_init(&s_photoLoad.sha);
    mbedtls_sha256_starts(&s_photoLoad.sha, 0);
    s_wait = Wait::PhotoLoad; s_waitId = id; s_waitStarted = millis();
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
  } else if (!strcmp(op, "lesson.start") || !strcmp(op, "photo.start") || !strcmp(op, "setup.finish")) {
    bool (*hook)() = !strcmp(op, "lesson.start") ? s_hooks.lessons :
                     !strcmp(op, "photo.start") ? s_hooks.photo : s_hooks.finish;
    if (!hook || !hook()) { fail(id, "unavailable", "setup not active"); return; }
    respondEmpty(id);
  } else {
    fail(id, "unknown_op", op);
  }
}

// ---- inbound frames -------------------------------------------------------------------
void resetSession() {
  s_rx.reset();
  s_reqHead = s_reqCount = 0;
  s_outLen = s_outSent = 0;
  s_txSeq = 0;
  abandonWait();
  releaseOutBlob();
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
    if (header.type == frame::BlobIn) { receiveBlob(payload, bytes); continue; }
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
// UI task. Starting -> Ready once BLE runs; the radio swap runs at most once.

void serviceVisit(uint32_t now) {
  if (s_visit == Visit::None) { s_swap.release(); return; }
  if (hal::ble::started()) { s_swap.release(); s_swapStage = Swap::Done; return; }
  if (s_visitFailed || s_swapStage == Swap::Done) return;
  // Before wifi_mgr's boot pass, stop() would only abort the Wi-Fi start and
  // BLE would take the internal RAM the driver needs (restored Wi-Fi then
  // fails to init). wifi_mgr starts BLE itself when boot reserved its block.
  if (!hal::wifi::taskBooted()) return;
  if (s_swapStage == Swap::Wait) {
    // wifi_mgr starts BLE for the phone session when the block is free.
    if (now - s_visitAt < 2500) return;
    s_swapStage = Swap::Acquire;
  }
  const auto r = s_swap.pollAcquire();
  if (r == background_network::PeripheralReservation::Result::Pending) {
    if (now - s_visitAt > 12000) { background_network::printPeripheralBlockers(); s_swap.release(); s_visitFailed = true; Serial.println("[phone-link] visit: background I/O busy"); }
    return;
  }
  if (r != background_network::PeripheralReservation::Result::Acquired) {
    s_visitFailed = true; Serial.println("[phone-link] visit: radio busy"); return;
  }
  hal::wifi::stop();   // frees the driver pools; restore() follows BLE, as at boot
  const bool up = hal::ble::init(BLE_DEVICE_NAME);
  hal::wifi::scheduleRestore();
  s_swap.release();
  s_swapStage = Swap::Done;
  s_visitFailed = !up;
  Serial.printf("[phone-link] visit: BLE %s after radio swap\n", up ? "up" : "unavailable");
  if (!up) heap_caps_print_heap_info(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!up && !s_bootVisitUsed) {
    // Fragmented RAM: restart with BLE's block reserved first; the same
    // screen reopens and the phone, still looking, connects.
    s_bootVisitWord = kBootVisitMagic | uint32_t(s_visit);
    Serial.println("[phone-link] visit: restarting so BLE starts first");
    Serial.flush();
    esp_restart();
  }
}

// Phone setup: a voice turn's TLS can leave no contiguous block for BLE, so
// wifi_mgr defers BLE indefinitely and the phone never reconnects. When setup
// needs BLE and it stays down, use the visit radio swap (Wi-Fi off, BLE first,
// Wi-Fi restored). No restart fallback: the phone-led pages aren't persisted.
// Never while BLE is held down on purpose (voice turn, setup photo, install).
uint32_t s_setupBleDownAt = 0, s_setupSwapRetryAt = 0;
bool s_setupSwapping = false;
void serviceSetupBle(uint32_t now, bool setup) {
  const bool visible = s_hooks.setupVisible && s_hooks.setupVisible();
  const bool wanted = setup && visible && s_visit == Visit::None && !hal::ble::started() && !hal::ble::suspended() &&
                      !s_photoPaused && !s_install.paused;
  if (!wanted) {
    s_setupBleDownAt = 0;
    if (s_setupSwapping) { s_swap.release(); s_setupSwapping = false; }
    return;
  }
  if (!s_setupBleDownAt) { s_setupBleDownAt = now; return; }
  if (now - s_setupBleDownAt < 2500 || int32_t(now - s_setupSwapRetryAt) < 0) return;
  s_setupSwapping = true;
  const auto r = s_swap.pollAcquire();
  if (r == background_network::PeripheralReservation::Result::Pending) {
    if (now - s_setupBleDownAt > 15000) {
      s_swap.release(); s_setupSwapping = false; s_setupSwapRetryAt = now + 30000;
      Serial.println("[phone-link] setup: BLE swap waiting on background I/O; retrying");
    }
    return;
  }
  s_setupSwapping = false;
  if (r != background_network::PeripheralReservation::Result::Acquired) { s_setupSwapRetryAt = now + 30000; return; }
  hal::wifi::stop();   // frees the driver pools; restore() follows BLE, as at boot
  const bool up = hal::ble::init(BLE_DEVICE_NAME);
  hal::wifi::scheduleRestore();
  s_swap.release();
  if (!up) s_setupSwapRetryAt = now + 30000;
  Serial.printf("[phone-link] setup: BLE %s after radio swap\n", up ? "up" : "unavailable");
  if (!up && !s_bootSetupUsed) {
    // Fragmented RAM (as visits): restart with BLE's block reserved first.
    // Setup is between steps here; it resumes on the phone after the restart.
    s_bootSetupWord = kBootSetupMagic;
    Serial.println("[phone-link] setup: restarting so BLE starts first");
    Serial.flush();
    esp_restart();
  }
}

}  // namespace

void openVisit(Visit purpose) {
  if (purpose == Visit::None) { closeVisit(); return; }
  if (s_visit == purpose) return;
  s_visit = purpose; s_visitFailed = false; s_visitAt = millis(); s_swapStage = Swap::Wait;
  s_visitInstall = {};
  s_visitLeapAt = 0;
  Serial.printf("[phone-link] visit open: %s\n", visitName(purpose));
}

void closeVisit() {
  if (s_visit == Visit::None) return;
  s_visit = Visit::None; s_swap.release(); s_swapStage = Swap::Done; s_visitLeapAt = 0;
  Serial.println("[phone-link] visit closed");
  if (s_bootVisitUsed) {
    // The restarted visit is over: a later visit may restart again, and the
    // widget poller held back for it (see bootedForVisit) can start now.
    s_bootVisitUsed = false;
    if (core::secrets::wifiNetworkCount() > 0 && !widgets::sync::pollTaskRunning())
      widgets::sync::startPolling();
  }
}

Visit pendingBootVisit() {
  if ((s_bootVisitWord & 0xFFFF0000u) != kBootVisitMagic) return Visit::None;
  const uint32_t v = s_bootVisitWord & 0xFFu;
  return v >= uint32_t(Visit::Apps) && v <= uint32_t(Visit::Connect) ? Visit(v) : Visit::None;
}
bool takeSetupRestart() {
  const bool restarted = s_bootSetupWord == kBootSetupMagic;
  s_bootSetupWord = 0;
  if (restarted) s_bootSetupUsed = true;
  return restarted;
}

bool bootedForVisit() { return s_bootVisitUsed || pendingBootVisit() != Visit::None; }

Visit takeBootVisit() {
  const Visit v = pendingBootVisit();
  s_bootVisitWord = 0;
  if (v != Visit::None) s_bootVisitUsed = true;
  return v;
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

// Last lesson event, resent to a phone that reconnects (publishLesson).
struct LastLesson { char page[16]; char text[400]; uint32_t at; };
LastLesson s_lesson = {};
void sendLesson() {
  if (!s_connected || !s_lesson.page[0]) return;
  JsonDocument doc; doc["ev"] = "lesson"; doc["page"] = s_lesson.page;
  if (s_lesson.text[0]) doc["text"] = s_lesson.text;
  event(doc);
}
void service(uint32_t now) {
  const auto link = hal::ble::linkStatus();
  const bool setup = s_hooks.setupActive && s_hooks.setupActive();
  const bool onboarded = s_hooks.setupDone && s_hooks.setupDone();
  // After onboarding only an open visit keeps BLE beside Wi-Fi.
  hal::wifi::setPhoneSession(setup || s_visit != Visit::None || (link.connected && !onboarded));
  serviceVisit(now);
  serviceSetupBle(now, setup);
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
      if (s_install.state == Install::Idle || !s_install.paused) hal::wifi::pausePhoneBle(false);
      Serial.printf("[phone-link] setup photo %s; phone link resumed\n", drained ? "uploaded" : "upload still pending");
      // As on the web, the uploaded photo is the end of setup on Kami: finish
      // here rather than wait for setup.finish over BLE, which may not come
      // back after TLS fragmented the controller's memory block.
      if (drained && s_hooks.finish && s_hooks.finish())
        Serial.println("[phone-link] setup finished on Kami after the photo uploaded");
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
    // A phone that reconnects mid-lesson (Bluetooth is down for voice turns)
    // gets the current lesson state again, for up to 10 minutes.
    if (s_connected && !wasConnected && s_lesson.page[0] && now - s_lesson.at < 600000) sendLesson();
  }
  s_mtu = link.mtu;

  if (s_rebootAt && int32_t(now - s_rebootAt) >= 0) {
    Serial.println("[phone-link] setup reset: restarting into phone setup");
    Serial.flush();
    ESP.restart();
  }
  // These continue without a phone; their events are dropped while disconnected.
  serviceJoin(now);
  serviceAccount(now);
  serviceInstall(now);
  if (!s_connected) return;

  drainFrames(link.epoch);
  serviceWait(now);
  while (s_wait == Wait::None && s_reqCount) {
    char* request = s_buf->requests[s_reqHead];
    s_reqHead = (s_reqHead + 1) % kRequestSlots;
    --s_reqCount;
    dispatch(request);
  }
  if (s_scanPending) {
    hal::wifi::PhoneNetwork networks[hal::wifi::kPhoneNetworksMax];
    const int count = hal::wifi::takePhoneScan(networks, hal::wifi::kPhoneNetworksMax);
    if (count != -1) {
      s_scanPending = false;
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
    wifiEvent(s_wifiResult.joined ? "joined" : "failed", s_wifiResult.error);
  }
  if (s_photoTaken.pending && now - s_connectedAt > 800) {
    JsonDocument doc;
    doc["ev"] = "photo.taken"; doc["id"] = s_photoTaken.id; doc["size"] = s_photoTaken.size;
    doc["w"] = s_photoTaken.w; doc["h"] = s_photoTaken.h;
    if (enqueueDoc(frame::Event, doc)) s_photoTaken.pending = false;
  }
  sendPending();
}

bool sendEvent(const char* json) { return json && enqueue(frame::Event, json, strlen(json)); }

void publishLesson(const char* page, const char* text) {
  if (!page) return;
  snprintf(s_lesson.page, sizeof(s_lesson.page), "%s", page);
  snprintf(s_lesson.text, sizeof(s_lesson.text), "%s", text ? text : "");
  s_lesson.at = millis();
  sendLesson();
}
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
  // During setup, free BLE's internal memory so the upload's TLS can run.
  if (!s_photoPaused && s_hooks.setupActive && s_hooks.setupActive()) {
    s_photoPaused = true;
    s_photoPausedAt = millis();
    hal::wifi::pausePhoneBle(true);
    Serial.println("[phone-link] setup photo queued; phone link paused for upload");
  }
  Serial.printf("[phone-link] photo.taken pending id=%lu size=%lu %ux%u\n", (unsigned long)id,
                (unsigned long)taken.size, (unsigned)taken.w, (unsigned)taken.h);
}

}}  // namespace services::phone_link
