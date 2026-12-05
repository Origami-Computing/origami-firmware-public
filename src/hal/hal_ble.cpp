#include "hal/hal_ble.h"
#include "core/menu_config.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <atomic>
#ifdef ORIGAMI_DEV_SERIAL_INPUT
#include <mbedtls/base64.h>
#endif


#define BLE_SVC_NOTIFY_UUID     "e6a10001-7f8d-4e3b-9c21-5a2b8d1f0e3c"
#define BLE_CHR_NOTIFY_WRITE    "e6a10002-7f8d-4e3b-9c21-5a2b8d1f0e3c"

#define BLE_SVC_FILE_UUID       "e6a10010-7f8d-4e3b-9c21-5a2b8d1f0e3c"
#define BLE_CHR_FILE_BEGIN      "e6a10011-7f8d-4e3b-9c21-5a2b8d1f0e3c"
#define BLE_CHR_FILE_DATA       "e6a10012-7f8d-4e3b-9c21-5a2b8d1f0e3c"
#define BLE_CHR_FILE_END        "e6a10013-7f8d-4e3b-9c21-5a2b8d1f0e3c"

// Kami Link (docs/architecture/phone-link-protocol.md).
#define BLE_SVC_LINK_UUID       "4B410001-0B1E-4C1A-9A4D-6B616D690001"
#define BLE_CHR_LINK_RX         "4B410002-0B1E-4C1A-9A4D-6B616D690001"
#define BLE_CHR_LINK_TX         "4B410003-0B1E-4C1A-9A4D-6B616D690001"

namespace hal {
namespace ble {

namespace {

NimBLEServer* s_server = nullptr;
volatile uint32_t s_connCount = 0;
bool s_started = false;

// ---- notification buffer (BLE task → main loop) ----
SemaphoreHandle_t s_notifMtx = nullptr;
bool  s_notifPending = false;
char  s_notifJson[512];

const FileReceiver* s_fileReceiver = nullptr;

// ---- BLE callbacks ----

// Kami Link callbacks (defined below) run on the NimBLE host task.
void linkConnectionClosed(uint16_t conn);
void linkMtuChanged(uint16_t conn, uint16_t mtu);
void linkAuthenticated(uint16_t conn, bool encrypted);

class ServerCB : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo&) override {
    s_connCount++;
    Serial.printf("[ble] client connected (%u)\n", (unsigned)s_connCount);
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo& info, int) override {
    if (s_connCount > 0) s_connCount--;
    linkConnectionClosed(info.getConnHandle());
    Serial.printf("[ble] client disconnected (%u)\n", (unsigned)s_connCount);
    NimBLEDevice::getAdvertising()->start();
  }
  void onMTUChange(uint16_t mtu, NimBLEConnInfo& info) override {
    linkMtuChanged(info.getConnHandle(), mtu);
  }
  void onAuthenticationComplete(NimBLEConnInfo& info) override {
    linkAuthenticated(info.getConnHandle(), info.isEncrypted());
  }
};

class NotifyWriteCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo&) override {
    NimBLEAttValue val = chr->getValue();
    if (val.length() == 0) return;
    if (xSemaphoreTake(s_notifMtx, pdMS_TO_TICKS(30)) != pdTRUE) return;
    if (!s_notifPending) {
      size_t len = val.length();
      if (len >= sizeof(s_notifJson)) len = sizeof(s_notifJson) - 1;
      memcpy(s_notifJson, val.data(), len);
      s_notifJson[len] = '\0';
      s_notifPending = true;
    }
    xSemaphoreGive(s_notifMtx);
  }
};

class FileWriteCB : public NimBLECharacteristicCallbacks {
 public:
  explicit FileWriteCB(FileWrite kind) : kind_(kind) {}
 private:
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo&) override {
    if (kind_ == FileWrite::End) {
      s_fileReceiver->receive(kind_, nullptr, 0);
      return;
    }
    NimBLEAttValue val = chr->getValue();
    s_fileReceiver->receive(kind_, val.data(), val.length());
  }
  FileWrite kind_;
};

// NimBLE characteristics borrow their callbacks; they do not delete them on
// deinit(true). These stateless handlers outlive every radio session, avoiding
// four leaked allocations on every camera/offline-BLE round trip.
static ServerCB s_serverCallbacks;
static NotifyWriteCB s_notifyCallbacks;
static FileWriteCB s_beginCallbacks(FileWrite::Begin);
static FileWriteCB s_dataCallbacks(FileWrite::Data);
static FileWriteCB s_endCallbacks(FileWrite::End);

// ---- main-loop processing ----

void processNotification(NotificationHandler onNotification) {
  if (!onNotification) return;
  if (xSemaphoreTake(s_notifMtx, pdMS_TO_TICKS(5)) != pdTRUE) return;
  if (!s_notifPending) { xSemaphoreGive(s_notifMtx); return; }
  char json[512];
  memcpy(json, s_notifJson, sizeof(json));
  s_notifPending = false;
  xSemaphoreGive(s_notifMtx);

  onNotification(json);
}

// Caller must have stopped BLE callbacks, or not started NimBLE yet.
void releaseSessionResources() {
  s_fileReceiver->stop();
  if (s_notifMtx) {
    vSemaphoreDelete(s_notifMtx);
    s_notifMtx = nullptr;
  }
}


// ---- Kami Link transport ----
// BLE-task callbacks only copy bounded frames into a PSRAM ring; the UI task
// drains it (takeLinkFrame) and notifies (sendLink). The ring, its mutex and
// the send mutex are created once and live for the device lifetime, so a radio
// stop on wifi_mgr never frees memory a UI-task borrower is using.
constexpr uint16_t kLinkMtu = 517;
constexpr size_t kLinkSlots = 24;
struct LinkSlot { uint16_t length; uint32_t epoch; uint8_t bytes[kLinkFrameMax]; };
LinkSlot* s_linkRing = nullptr;
size_t s_linkHead = 0, s_linkCount = 0;
SemaphoreHandle_t s_linkMtx = nullptr;   // ring
SemaphoreHandle_t s_sendMtx = nullptr;   // tx characteristic vs. deinit
NimBLECharacteristic* s_linkTx = nullptr;
constexpr uint16_t kNoConn = 0xFFFF;
std::atomic<uint16_t> s_linkConn{kNoConn};
std::atomic<uint16_t> s_linkMtuValue{23};
std::atomic<bool> s_linkEncrypted{false};
std::atomic<uint32_t> s_linkEpoch{1};
std::atomic<uint32_t> s_linkDropped{0};
std::atomic<bool> s_suspended{false};
char s_name[24] = "";

void linkFlushLocked() { s_linkHead = s_linkCount = 0; }
void linkReset(const char* reason) {
  s_linkConn.store(kNoConn);
  s_linkEncrypted.store(false);
  s_linkMtuValue.store(23);
  s_linkEpoch.fetch_add(1);
  if (s_linkMtx && xSemaphoreTake(s_linkMtx, pdMS_TO_TICKS(50)) == pdTRUE) {
    linkFlushLocked();
    xSemaphoreGive(s_linkMtx);
  }
  Serial.printf("[ble-link] session closed (%s)\n", reason);
}
void linkConnectionClosed(uint16_t conn) {
  if (conn == s_linkConn.load()) linkReset("disconnect");
}
void linkMtuChanged(uint16_t conn, uint16_t mtu) {
  if (conn == s_linkConn.load()) s_linkMtuValue.store(mtu);
}
void linkAuthenticated(uint16_t conn, bool encrypted) {
  if (conn == s_linkConn.load()) s_linkEncrypted.store(encrypted);
  Serial.printf("[ble-link] authentication conn=%u encrypted=%u\n", (unsigned)conn, encrypted ? 1u : 0u);
}

class LinkTxCB : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo& info, uint16_t value) override {
    const uint16_t conn = info.getConnHandle();
    if ((value & 1) && conn == s_linkConn.load()) {
      // Re-subscription (e.g. bonded CCCD restore) keeps the session.
      s_linkMtuValue.store(info.getMTU());
      s_linkEncrypted.store(info.isEncrypted());
    } else if (value & 1) {
      // The newest subscriber owns the single phone session.
      s_linkConn.store(conn);
      s_linkMtuValue.store(info.getMTU());
      s_linkEncrypted.store(info.isEncrypted());
      s_linkEpoch.fetch_add(1);
      if (s_linkMtx && xSemaphoreTake(s_linkMtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        linkFlushLocked();
        xSemaphoreGive(s_linkMtx);
      }
      Serial.printf("[ble-link] subscribed conn=%u mtu=%u encrypted=%u\n", (unsigned)conn,
                    (unsigned)info.getMTU(), info.isEncrypted() ? 1u : 0u);
      // Just Works LE Secure Connections; iOS shows its own pairing prompt.
      if (!info.isEncrypted()) NimBLEDevice::startSecurity(conn);
    } else if (conn == s_linkConn.load()) {
      linkReset("unsubscribed");
    }
  }
};

class LinkRxCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo& info) override {
    if (info.getConnHandle() != s_linkConn.load() || !s_linkRing || !s_linkMtx) return;
    NimBLEAttValue value = chr->getValue();
    const size_t length = value.length();
    if (!length || length > kLinkFrameMax) return;
    // Bounded wait for UI-task drain: delaying the host task applies ATT/link
    // layer backpressure to the phone instead of silently losing blob bytes.
    for (int attempt = 0; attempt < 50; ++attempt) {
      if (xSemaphoreTake(s_linkMtx, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (s_linkCount < kLinkSlots) {
          LinkSlot& slot = s_linkRing[(s_linkHead + s_linkCount) % kLinkSlots];
          slot.length = uint16_t(length);
          slot.epoch = s_linkEpoch.load();
          memcpy(slot.bytes, value.data(), length);
          ++s_linkCount;
          xSemaphoreGive(s_linkMtx);
          return;
        }
        xSemaphoreGive(s_linkMtx);
      }
      vTaskDelay(pdMS_TO_TICKS(4));
    }
    s_linkDropped.fetch_add(1);
  }
};
static LinkTxCB s_linkTxCallbacks;
static LinkRxCB s_linkRxCallbacks;

const char* linkName(const char* prefix) {
  uint8_t mac[6] = {};
  esp_read_mac(mac, ESP_MAC_BT);
  snprintf(s_name, sizeof(s_name), "%s-%02X%02X", prefix && prefix[0] ? prefix : "Kami", mac[4], mac[5]);
  return s_name;
}

// Allocated once (PSRAM ring, two small mutexes); never freed.
bool ensureLinkStorage() {
  if (!s_linkMtx) s_linkMtx = xSemaphoreCreateMutex();
  if (!s_sendMtx) s_sendMtx = xSemaphoreCreateMutex();
  if (!s_linkRing) {
    s_linkRing = static_cast<LinkSlot*>(heap_caps_malloc(sizeof(LinkSlot) * kLinkSlots,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  return s_linkMtx && s_sendMtx && s_linkRing;
}

void configureSecurity() {
  NimBLEDevice::setSecurityAuth(true, false, true);  // bond, no MITM, LE Secure Connections
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
}

void createLinkService(NimBLEServer* server) {
  NimBLEService* svc = server->createService(BLE_SVC_LINK_UUID);
  NimBLECharacteristic* rx = svc->createCharacteristic(
      BLE_CHR_LINK_RX, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  rx->setCallbacks(&s_linkRxCallbacks);
  NimBLECharacteristic* tx = svc->createCharacteristic(BLE_CHR_LINK_TX, NIMBLE_PROPERTY::NOTIFY);
  tx->setCallbacks(&s_linkTxCallbacks);
  if (xSemaphoreTake(s_sendMtx, portMAX_DELAY) == pdTRUE) {
    s_linkTx = tx;
    xSemaphoreGive(s_sendMtx);
  }
}

// Legacy advertising is 31 bytes per packet. Lay both packets out explicitly
// so nothing is dropped: the advertisement carries flags + the Kami Link UUID
// (3 + 18 bytes), which is what the phone's AccessorySetupKit picker matches;
// the scan response carries the name and the legacy notification UUID
// (2 + up to 10, + 18 bytes). Letting NimBLE place them silently lost a UUID.
void advertise(NimBLEService* legacy) {
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData primary;
  primary.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  primary.addServiceUUID(NimBLEUUID(BLE_SVC_LINK_UUID));
  NimBLEAdvertisementData response;
  response.setName(s_name);
  response.addServiceUUID(legacy->getUUID());
  adv->enableScanResponse(true);
  adv->setAdvertisementData(primary);
  adv->setScanResponseData(response);
  adv->start();
}

// Before NimBLE deinit: no UI-task notify may borrow the characteristic.
void closeLink() {
  if (s_sendMtx && xSemaphoreTake(s_sendMtx, portMAX_DELAY) == pdTRUE) {
    s_linkTx = nullptr;
    xSemaphoreGive(s_sendMtx);
  }
  if (s_linkConn.load() != kNoConn) linkReset("radio stop");
}

}  // namespace

void configureFileReceiver(const FileReceiver& receiver) {
  // Boot composition only: the receiver outlives every radio session.
  s_fileReceiver = &receiver;
}

// init/deinit are called from the UI task (camera, voice), the wifi_mgr task
// (radio reconcile) and boot. NimBLE's host init/deinit is not re-entrant, so
// one recursive lock serializes the whole lifecycle; service() skips a pass
// rather than block the UI while a transition is in progress.
static SemaphoreHandle_t lifecycleLock() {
  static StaticSemaphore_t storage;
  static SemaphoreHandle_t handle = xSemaphoreCreateRecursiveMutexStatic(&storage);
  return handle;
}
struct LifecycleGuard {
  bool held;
  explicit LifecycleGuard(TickType_t wait) : held(xSemaphoreTakeRecursive(lifecycleLock(), wait) == pdTRUE) {}
  ~LifecycleGuard() { if (held) xSemaphoreGiveRecursive(lifecycleLock()); }
};

// The pinned S3 controller allocates one 30 KB internal block at init and
// asserts (emi.c, interrupt-WDT panic) instead of failing when it cannot.
// Reservation is larger than the controller's 0x7800 request so the block
// handed back still clears it after heap bookkeeping.
static constexpr size_t kControllerBlock = 0x7800 + 256;
static constexpr size_t kControllerHold = 0x7800 + 4096;
static std::atomic<bool> s_reserveWhileStopped{false};
static void* s_controllerHold = nullptr;   // lifecycle-lock owned
static void releaseControllerHold() {
  if (!s_controllerHold) return;
  heap_caps_free(s_controllerHold);
  s_controllerHold = nullptr;
}

bool init(const char* device_name) {
  LifecycleGuard guard(portMAX_DELAY);
  if (s_started) return true;
  if (s_suspended.load()) return false;

  // Refuse cleanly (see kControllerBlock) so callers retry once Wi-Fi or the
  // camera release memory.
  releaseControllerHold();   // hand the reserved block back to the controller
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (largest < kControllerBlock) {
    Serial.printf("[ble] init deferred: largest internal block %u < %u\n",
                  (unsigned)largest, (unsigned)kControllerBlock);
    return false;
  }

  if (!s_fileReceiver) {
    Serial.println("[ble] file receiver not configured");
    return false;
  }
  if (!ensureLinkStorage()) {
    Serial.println("[ble] link storage alloc failed");
    return false;
  }
  s_notifMtx = xSemaphoreCreateMutex();
  const bool fileReady = s_fileReceiver->start();
  if (!s_notifMtx || !fileReady) {
    Serial.println("[ble] sync primitives alloc failed");
    releaseSessionResources();
    return false;
  }

  NimBLEDevice::init(linkName(device_name));
  NimBLEDevice::setMTU(kLinkMtu);
  configureSecurity();

  s_server = NimBLEDevice::createServer();
  s_server->setCallbacks(&s_serverCallbacks, false);

  // notification service
  NimBLEService* notifSvc = s_server->createService(BLE_SVC_NOTIFY_UUID);
  NimBLECharacteristic* notifWr = notifSvc->createCharacteristic(
      BLE_CHR_NOTIFY_WRITE, NIMBLE_PROPERTY::WRITE);
  notifWr->setCallbacks(&s_notifyCallbacks);

  // file transfer service
  NimBLEService* fileSvc = s_server->createService(BLE_SVC_FILE_UUID);

  NimBLECharacteristic* fBegin = fileSvc->createCharacteristic(
      BLE_CHR_FILE_BEGIN, NIMBLE_PROPERTY::WRITE);
  fBegin->setCallbacks(&s_beginCallbacks);

  NimBLECharacteristic* fData = fileSvc->createCharacteristic(
      BLE_CHR_FILE_DATA, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  fData->setCallbacks(&s_dataCallbacks);

  NimBLECharacteristic* fEnd = fileSvc->createCharacteristic(
      BLE_CHR_FILE_END, NIMBLE_PROPERTY::WRITE);
  fEnd->setCallbacks(&s_endCallbacks);

  createLinkService(s_server);

  s_server->start();
  advertise(notifSvc);

  s_started = true;
  Serial.printf("[ble] server started: \"%s\" free_internal=%u largest_internal=%u\n", s_name,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  return true;
}

void deinit() {
  LifecycleGuard guard(portMAX_DELAY);
  if (!s_started) return;
  closeLink();
  NimBLEDevice::deinit(true);

  releaseSessionResources();
  // Phone setup must be able to restart BLE after the camera or a radio
  // handoff. Keep the controller's contiguous block from being fragmented.
  if (s_reserveWhileStopped.load() && !s_controllerHold) {
    // The freed region can be a little under the full hold once small
    // allocations sit beside it; the controller block itself is enough.
    s_controllerHold = heap_caps_malloc(kControllerHold, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_controllerHold) s_controllerHold = heap_caps_malloc(kControllerBlock, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    Serial.printf("[ble] controller block %s while stopped\n", s_controllerHold ? "reserved" : "NOT reserved");
  }

  s_server = nullptr;
  s_notifPending = false;
  s_started = false;
  s_connCount = 0;
  Serial.println("[ble] server stopped");
}

void reserveControllerBlock() {
  LifecycleGuard guard(portMAX_DELAY);
  if (s_started || s_controllerHold) return;
  s_controllerHold = heap_caps_malloc(kControllerHold, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  Serial.printf("[ble] controller block %s at boot\n", s_controllerHold ? "reserved" : "NOT reserved");
}

bool controllerReserved() {
  LifecycleGuard guard(portMAX_DELAY);
  return s_controllerHold != nullptr;
}

void setReserveWhileStopped(bool reserve) {
  s_reserveWhileStopped.store(reserve);
  if (reserve) return;
  LifecycleGuard guard(portMAX_DELAY);
  releaseControllerHold();
}

bool started()         { return s_started; }
bool clientConnected() { return s_connCount > 0; }

void service(uint32_t millis_now, NotificationHandler onNotification) {
  LifecycleGuard guard(0);
  if (!guard.held || !s_started) return;
  processNotification(onNotification);
  s_fileReceiver->poll(millis_now);
}

void prepareForSleep() {
  if (!s_started) return;
  NimBLEDevice::getAdvertising()->stop();
}

void restoreAfterSleep() {
  if (!s_started) return;
  NimBLEDevice::getAdvertising()->start();
}

// ---- Kami Link public API ----
const char* advertisedName() {
  if (!s_name[0]) linkName(BLE_DEVICE_NAME);
  return s_name;
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
static bool s_serialLink = false;
#endif

LinkStatus linkStatus() {
  LinkStatus status;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if (s_serialLink) {
    // Only while the BLE stack is up: QA then sees the same outages
    // (voice turns, photo upload, fragmented RAM) a phone would.
    status.connected = status.encrypted = s_started && s_linkRing;
    status.mtu = kSerialLinkMtu;
    status.epoch = s_linkEpoch.load();
    return status;
  }
#endif
  status.connected = s_started && s_linkConn.load() != kNoConn;
  status.encrypted = status.connected && s_linkEncrypted.load();
  status.mtu = s_linkMtuValue.load();
  status.epoch = s_linkEpoch.load();
  return status;
}

size_t takeLinkFrame(uint8_t* out, size_t capacity, uint32_t* epoch) {
  if (!out || !s_linkMtx || !s_linkRing) return 0;
  if (xSemaphoreTake(s_linkMtx, 0) != pdTRUE) return 0;
  size_t length = 0;
  if (s_linkCount) {
    const LinkSlot& slot = s_linkRing[s_linkHead];
    length = slot.length <= capacity ? slot.length : 0;
    if (length) memcpy(out, slot.bytes, length);
    if (epoch) *epoch = slot.epoch;
    s_linkHead = (s_linkHead + 1) % kLinkSlots;
    --s_linkCount;
  }
  xSemaphoreGive(s_linkMtx);
  return length;
}

LinkSend sendLink(const uint8_t* frame, size_t length) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if (s_serialLink) {
    if (!frame || !length || length > size_t(kSerialLinkMtu - 3)) return LinkSend::Closed;
    static char line[8 + 4 * ((kSerialLinkMtu + 2) / 3) + 2];
    memcpy(line, "PLINK ", 6);
    size_t written = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(line + 6), sizeof(line) - 8, &written,
                              frame, length) != 0) return LinkSend::Closed;
    line[6 + written] = '\n';
    Serial.write(reinterpret_cast<const uint8_t*>(line), 7 + written);
    return LinkSend::Sent;
  }
#endif
  const uint16_t conn = s_linkConn.load();
  if (!s_started || conn == kNoConn || !s_sendMtx) return LinkSend::Closed;
  if (!frame || !length || length > kLinkFrameMax) return LinkSend::Closed;
  if (xSemaphoreTake(s_sendMtx, 0) != pdTRUE) return LinkSend::Busy;
  LinkSend result = LinkSend::Closed;
  if (s_linkTx) result = s_linkTx->notify(frame, length, conn) ? LinkSend::Sent : LinkSend::Busy;
  xSemaphoreGive(s_sendMtx);
  return result;
}

uint32_t linkDroppedFrames() { return s_linkDropped.load(); }

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void serialLinkOpen() {
  if (s_serialLink) return;
  s_linkEpoch.fetch_add(1);  // a new session: phone_link drops stale frames
  s_serialLink = true;
}
void serialLinkClose() {
  if (!s_serialLink) return;
  s_serialLink = false;
  s_linkEpoch.fetch_add(1);
}
bool serialLinkActive() { return s_serialLink; }
bool serialLinkPush(const uint8_t* frame, size_t length) {
  if (!s_serialLink || !frame || !length || length > size_t(kSerialLinkMtu - 3)) return false;
  if (!s_linkRing || !s_linkMtx || xSemaphoreTake(s_linkMtx, 0) != pdTRUE) return false;
  bool queued = false;
  if (s_linkCount < kLinkSlots) {
    LinkSlot& slot = s_linkRing[(s_linkHead + s_linkCount) % kLinkSlots];
    slot.length = uint16_t(length);
    slot.epoch = s_linkEpoch.load();
    memcpy(slot.bytes, frame, length);
    ++s_linkCount;
    queued = true;
  }
  xSemaphoreGive(s_linkMtx);
  return queued;
}
#endif

void setSuspended(bool suspended) { s_suspended.store(suspended); }
bool suspended() { return s_suspended.load(); }

}  // namespace ble
}  // namespace hal
