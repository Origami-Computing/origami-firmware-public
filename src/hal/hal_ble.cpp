#include "hal/hal_ble.h"
#include "core/menu_config.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_bt.h>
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
NimBLEService* s_notifSvc = nullptr;
volatile uint32_t s_connCount = 0;
bool s_started = false;
bool s_stackReady = false;
bool s_wasStartedBeforeSleep = false;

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
void linkConnected(const NimBLEConnInfo& info);
void linkConnParamsChanged(const NimBLEConnInfo& info);
void linkPhyChanged(uint8_t txPhy, uint8_t rxPhy);
void startAdvertising(const char* why);   // advertising policy (defined below)

class ServerCB : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    s_connCount++;
    Serial.printf("[ble] client connected (%u)\n", (unsigned)s_connCount);
    linkConnected(info);
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo& info, int reason) override {
    if (s_connCount > 0) s_connCount--;
    linkConnectionClosed(info.getConnHandle());
    Serial.printf("[ble] client disconnected (%u) reason=0x%x\n", (unsigned)s_connCount, (unsigned)reason);
    if (s_started) startAdvertising("disconnect");
  }
  void onMTUChange(uint16_t mtu, NimBLEConnInfo& info) override {
    linkMtuChanged(info.getConnHandle(), mtu);
  }
  void onAuthenticationComplete(NimBLEConnInfo& info) override {
    linkAuthenticated(info.getConnHandle(), info.isEncrypted());
  }
  void onConnParamsUpdate(NimBLEConnInfo& info) override { linkConnParamsChanged(info); }
  void onPhyUpdate(NimBLEConnInfo&, uint8_t txPhy, uint8_t rxPhy) override { linkPhyChanged(txPhy, rxPhy); }
};

class NotifyWriteCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo&) override {
    if (!s_notifMtx) return;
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
    if (!s_started || !s_fileReceiver) return;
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
SemaphoreHandle_t s_sendMtx = nullptr;   // tx characteristic vs. suspend
NimBLECharacteristic* s_linkTxChar = nullptr;  // permanent while s_stackReady
NimBLECharacteristic* s_linkTx = nullptr;      // non-null only while s_started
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
  Serial.printf("[ble-link] mtu=%u conn=%u\n", (unsigned)mtu, (unsigned)conn);
}
void linkAuthenticated(uint16_t conn, bool encrypted) {
  if (conn == s_linkConn.load()) s_linkEncrypted.store(encrypted);
  Serial.printf("[ble-link] authentication conn=%u encrypted=%u\n", (unsigned)conn, encrypted ? 1u : 0u);
}

// ---- link radio tuning / negotiated parameters (NimBLE host task writes) ----
#ifndef KAMI_BLE_LINK_TUNING
#define KAMI_BLE_LINK_TUNING 1
#endif
constexpr uint16_t kTunedInterval = 12;    // 15 ms in 1.25 ms units
constexpr uint16_t kTunedTimeout = 400;    // 4 s in 10 ms units
constexpr uint16_t kTunedOctets = 251;     // LL data length maximum
std::atomic<bool> s_tuning{KAMI_BLE_LINK_TUNING != 0};
// Parameters of the most recent connection (one connection at a time:
// CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1), published for linkParams().
std::atomic<uint8_t> s_txPhy{0}, s_rxPhy{0};
std::atomic<uint16_t> s_itvl{0}, s_latency{0}, s_svTimeout{0}, s_txOctets{0}, s_rxOctets{0};

void noteConnParams(const NimBLEConnInfo& info) {
  s_itvl.store(info.getConnInterval());
  s_latency.store(info.getConnLatency());
  s_svTimeout.store(info.getConnTimeout());
}

// Called on connect (host task). Best-effort: a failed request leaves the
// central's choice in place; the controller reports the outcome by event.
void requestFastPhyAndDataLength(uint16_t conn) {
  const int phyRc = ble_gap_set_prefered_le_phy(conn, BLE_GAP_LE_PHY_2M_MASK, BLE_GAP_LE_PHY_2M_MASK,
                                                BLE_GAP_LE_PHY_CODED_ANY);
  // 2M PHY max PDU airtime for 251 octets is 1064 us; (251 + 14) * 8 = 2120 us
  // also covers 1M, so the central may pick either PHY.
  const int dleRc = ble_gap_set_data_len(conn, kTunedOctets, (kTunedOctets + 14) * 8);
  Serial.printf("[ble-link] tuning requested conn=%u phy2m_rc=%d dle251_rc=%d\n", (unsigned)conn, phyRc, dleRc);
}

// Called once the session subscribes (host task).
void requestFastInterval(uint16_t conn) {
  ble_gap_upd_params params = {};
  params.itvl_min = kTunedInterval;
  params.itvl_max = kTunedInterval;
  params.latency = 0;
  params.supervision_timeout = kTunedTimeout;
  params.min_ce_len = BLE_GAP_INITIAL_CONN_MIN_CE_LEN;
  params.max_ce_len = BLE_GAP_INITIAL_CONN_MAX_CE_LEN;
  const int rc = ble_gap_update_params(conn, &params);
  Serial.printf("[ble-link] interval 15 ms requested conn=%u rc=%d\n", (unsigned)conn, rc);
}

// NimBLE-Arduino does not surface LE Data Length Change; a raw GAP listener
// records it. ble_gap_init() clears the listener list, so registration
// follows every NimBLEDevice::init(). IDF 5.5 leaves data_len_chg.conn_handle
// unset; with one connection at a time the event belongs to that connection.
ble_gap_event_listener s_gapListener;
int onGapEvent(ble_gap_event* event, void*) {
  if (event->type == BLE_GAP_EVENT_DATA_LEN_CHG) {
    s_txOctets.store(event->data_len_chg.max_tx_octets);
    s_rxOctets.store(event->data_len_chg.max_rx_octets);
    Serial.printf("[ble-link] data length tx=%u/%uus rx=%u/%uus\n",
                  (unsigned)event->data_len_chg.max_tx_octets, (unsigned)event->data_len_chg.max_tx_time,
                  (unsigned)event->data_len_chg.max_rx_octets, (unsigned)event->data_len_chg.max_rx_time);
  }
  return 0;
}

// After every NimBLEDevice::init() (host-init clears GAP listeners).
void observeLinkParameters() { (void)ble_gap_event_listener_register(&s_gapListener, onGapEvent, nullptr); }

void linkConnected(const NimBLEConnInfo& info) {
  s_txPhy.store(1); s_rxPhy.store(1);          // every connection starts on LE 1M
  s_txOctets.store(27); s_rxOctets.store(27);  // and the 27-octet default
  noteConnParams(info);
  Serial.printf("[ble-link] connect interval=%u (x1.25ms) latency=%u timeout=%u (x10ms) tuning=%u\n",
                (unsigned)info.getConnInterval(), (unsigned)info.getConnLatency(),
                (unsigned)info.getConnTimeout(), s_tuning.load() ? 1u : 0u);
  if (s_tuning.load()) requestFastPhyAndDataLength(info.getConnHandle());
}
// Centrals may counter the 15 ms request (macOS sometimes answers 30 ms/720 ms).
// Re-ask a bounded number of times from service() (UI task), never by
// blocking the host task here.
constexpr uint8_t kIntervalRetries = 2;
constexpr uint32_t kIntervalRetryMs = 1500;
std::atomic<uint32_t> s_intervalRetryAt{0};   // millis() | 1, 0 = none
std::atomic<uint8_t> s_intervalRetries{0};
void linkConnParamsChanged(const NimBLEConnInfo& info) {
  noteConnParams(info);
  if (s_tuning.load() && info.getConnHandle() == s_linkConn.load() && info.getConnInterval() > kTunedInterval &&
      s_intervalRetries.load() < kIntervalRetries) {
    s_intervalRetryAt.store((millis() + kIntervalRetryMs) | 1u);
  }
  Serial.printf("[ble-link] conn params interval=%u (x1.25ms) latency=%u timeout=%u (x10ms)\n",
                (unsigned)info.getConnInterval(), (unsigned)info.getConnLatency(),
                (unsigned)info.getConnTimeout());
}
void linkPhyChanged(uint8_t txPhy, uint8_t rxPhy) {
  s_txPhy.store(txPhy); s_rxPhy.store(rxPhy);
  Serial.printf("[ble-link] phy tx=%u rx=%u (1=1M 2=2M 3=coded)\n", (unsigned)txPhy, (unsigned)rxPhy);
}

// UI task via service(): a countered 15 ms request is re-sent (bounded).
void serviceIntervalRetry(uint32_t now) {
  const uint32_t retryAt = s_intervalRetryAt.load();
  if (!retryAt || int32_t(now - retryAt) < 0) return;
  s_intervalRetryAt.store(0);
  const uint16_t conn = s_linkConn.load();
  if (conn == kNoConn || !s_tuning.load() || s_itvl.load() <= kTunedInterval) return;
  s_intervalRetries.fetch_add(1);
  Serial.printf("[ble-link] central kept %u x1.25 ms; retry %u\n", (unsigned)s_itvl.load(),
                (unsigned)s_intervalRetries.load());
  requestFastInterval(conn);
}

class LinkTxCB : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo& info, uint16_t value) override {
    const uint16_t conn = info.getConnHandle();
    if ((value & 1) && conn == s_linkConn.load()) {
      // Re-subscription (e.g. bonded CCCD restore) keeps the session.
      s_linkMtuValue.store(info.getMTU());
      s_linkEncrypted.store(info.isEncrypted());
      if (!info.isEncrypted()) NimBLEDevice::startSecurity(conn);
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
      noteConnParams(info);
      uint8_t txPhy = 0, rxPhy = 0;
      if (ble_gap_read_le_phy(conn, &txPhy, &rxPhy) == 0) { s_txPhy.store(txPhy); s_rxPhy.store(rxPhy); }
      logLinkParams("subscribe");
      s_intervalRetries.store(0);
      s_intervalRetryAt.store(0);
      if (s_tuning.load()) requestFastInterval(conn);
      // Just Works LE Secure Connections; iOS shows its own pairing prompt.
      if (!info.isEncrypted()) NimBLEDevice::startSecurity(conn);
    } else if (conn == s_linkConn.load()) {
      linkReset("unsubscribed");
    }
  }
};

class LinkRxCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo& info) override {
    if (!s_started || info.getConnHandle() != s_linkConn.load() || !s_linkRing || !s_linkMtx) return;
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
  s_linkTxChar = tx;
}

void enableLink() {
  if (s_sendMtx && xSemaphoreTake(s_sendMtx, portMAX_DELAY) == pdTRUE) {
    s_linkTx = s_linkTxChar;
    xSemaphoreGive(s_sendMtx);
  }
}

// Legacy advertising is 31 bytes per packet. Lay both packets out explicitly
// so nothing is dropped: the advertisement carries flags + the Kami Link UUID
// (3 + 18 bytes), which is what the phone's AccessorySetupKit picker matches;
// the scan response carries the name and the legacy notification UUID
// (2 + up to 10, + 18 bytes). Letting NimBLE place them silently lost a UUID.
// Advertising cadence (Apple Accessory Design Guidelines / QA1931): 20 ms for
// the first 30 s after a start, wake or disconnect, then 152.5 ms. When the
// policy is off NimBLE's default (30-60 ms, indefinitely) applies.
#ifndef KAMI_BLE_ADV_QA1931
#define KAMI_BLE_ADV_QA1931 1
#endif
constexpr uint16_t kAdvFast = 32;     // 20 ms in 0.625 ms units
constexpr uint16_t kAdvSlow = 244;    // 152.5 ms
constexpr uint32_t kAdvFastMs = 30000;
std::atomic<bool> s_advPolicy{KAMI_BLE_ADV_QA1931 != 0};
std::atomic<uint32_t> s_advFastUntil{0};   // millis() | 1 while fast; 0 otherwise

void setAdvInterval(NimBLEAdvertising* adv, uint16_t units) {
  adv->setMinInterval(units);
  adv->setMaxInterval(units);
}
void startAdvertising(const char* why) {
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  if (s_advPolicy.load()) {
    setAdvInterval(adv, kAdvFast);
    s_advFastUntil.store((millis() + kAdvFastMs) | 1u);
  } else {
    setAdvInterval(adv, 0);   // NimBLE default
    s_advFastUntil.store(0);
  }
  adv->start();
  Serial.printf("[ble] advertising (%s) interval=%s\n", why, s_advPolicy.load() ? "20 ms for 30 s" : "default");
}
// UI task via service(): fast phase over and still advertising -> slow.
void serviceAdvertising(uint32_t now) {
  const uint32_t until = s_advFastUntil.load();
  if (!until || int32_t(now - until) < 0) return;
  s_advFastUntil.store(0);
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  if (!adv->isAdvertising()) return;
  adv->stop();
  setAdvInterval(adv, kAdvSlow);
  adv->start();
  Serial.println("[ble] advertising interval=152.5 ms");
}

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
  startAdvertising("start");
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

// The ESP32-S3 BT controller allocates a contiguous internal DMA block at init
// and asserts (emi.c) if it cannot. Step 4.2 initializes the BT controller and
// NimBLE stack ONCE at boot (initPermanent) and retains it permanently across
// runtime BLE visits via non-destructive suspend()/init(). The hold block is
// only used across light sleep (shutdownForSleep(true) -> restoreAfterSleep()).
static constexpr size_t kControllerBlock = 0x7800 + 256;
// millis() when init() was first refused for lack of a contiguous internal
// block (0 = not deferred); cleared when BLE starts. Read by the recovery owner.
static std::atomic<uint32_t> s_memoryDeferredSince{0}, s_memoryDeferredLast{0};
// Invariant 8: radio stacks start once per boot and Bluetooth memory is never
// released. On (default) light sleep only stops advertising/links and keeps
// the NimBLE host and BT controller (with their internal RAM) initialised, so
// wake never needs a fresh contiguous block. Deep sleep still deinitialises.
#ifndef KAMI_BLE_KEEP_ACROSS_SLEEP
#define KAMI_BLE_KEEP_ACROSS_SLEEP 1
#endif
static std::atomic<bool> s_keepAcrossSleep{KAMI_BLE_KEEP_ACROSS_SLEEP != 0};
static constexpr size_t kControllerHold = 0x7800 + 4096;
static void* s_controllerHold = nullptr;   // lifecycle-lock owned
static void releaseControllerHold() {
  if (!s_controllerHold) return;
  heap_caps_free(s_controllerHold);
  s_controllerHold = nullptr;
}

// Caller holds lifecycleLock(). Initializes the BT controller, NimBLE host,
// and GATT services once, leaving advertising OFF.
static bool ensureStackInitialized(const char* device_name) {
  if (s_stackReady) return true;
  if (!ensureLinkStorage()) {
    Serial.println("[ble] link storage alloc failed");
    return false;
  }

  releaseControllerHold();   // hand any reserved block back to the controller
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (largest < kControllerBlock) {
    Serial.printf("[ble] stack init deferred: largest internal block %u < %u\n",
                  (unsigned)largest, (unsigned)kControllerBlock);
    return false;
  }

#if defined(ESP_PLATFORM) && !CONFIG_BT_CTRL_BLE_SCAN_DUPL
  // Workaround for NimBLE-Arduino 2.5.1 bug: NimBLEDevice::init() places
  // esp_bt_controller_init() inside #if NIMBLE_CPP_SCAN_DUPL_ENABLED while
  // calling esp_bt_controller_enable() unconditionally. Pre-initialize the
  // controller here so CONFIG_BT_CTRL_BLE_SCAN=n / SCAN_DUPL=n stay trimmed.
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    const esp_err_t ctrlErr = esp_bt_controller_init(&bt_cfg);
    if (ctrlErr != ESP_OK) {
      Serial.printf("[ble] esp_bt_controller_init failed: %d\n", (int)ctrlErr);
      return false;
    }
  }
#endif
  if (!NimBLEDevice::init(linkName(device_name))) {
    Serial.println("[ble] NimBLEDevice::init failed");
#ifdef ESP_PLATFORM
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
      (void)esp_bt_controller_deinit();
    }
#endif
    return false;
  }
  NimBLEDevice::setMTU(kLinkMtu);
  configureSecurity();
  observeLinkParameters();

  s_server = NimBLEDevice::createServer();
  s_server->setCallbacks(&s_serverCallbacks, false);

  // notification service
  s_notifSvc = s_server->createService(BLE_SVC_NOTIFY_UUID);
  NimBLECharacteristic* notifWr = s_notifSvc->createCharacteristic(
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
  s_stackReady = true;
  Serial.printf("[ble] permanent controller ready: \"%s\" free_internal=%u largest_internal=%u\n", s_name,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  return true;
}

bool initPermanent(const char* device_name) {
  LifecycleGuard guard(portMAX_DELAY);
  return ensureStackInitialized(device_name);
}

bool init(const char* device_name) {
  LifecycleGuard guard(portMAX_DELAY);
  if (s_started) return true;
  if (s_suspended.load()) return false;

  if (!s_fileReceiver) {
    Serial.println("[ble] file receiver not configured");
    return false;
  }
  if (!ensureLinkStorage()) {
    Serial.println("[ble] link storage alloc failed");
    return false;
  }
  // If the stack is not yet initialized and no controller block is reserved,
  // check contiguous room before creating session sync primitives so allocation
  // failure leaves zero side effects.
  if (!s_stackReady && !s_controllerHold) {
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (largest < kControllerBlock) {
      Serial.printf("[ble] init deferred: largest internal block %u < %u\n",
                    (unsigned)largest, (unsigned)kControllerBlock);
      const uint32_t now = millis() | 1u, last = s_memoryDeferredLast.load();
      if (!last || now - last > 15000u) s_memoryDeferredSince.store(now);   // new episode
      s_memoryDeferredLast.store(now);
      return false;
    }
  }

  s_notifMtx = xSemaphoreCreateMutex();
  const bool fileReady = s_fileReceiver->start();
  if (!s_notifMtx || !fileReady) {
    Serial.println("[ble] sync primitives alloc failed");
    releaseSessionResources();
    return false;
  }

  if (!ensureStackInitialized(device_name)) {
    releaseSessionResources();
    return false;
  }

  enableLink();
  s_started = true;
  s_memoryDeferredSince.store(0);
  advertise(s_notifSvc);

  Serial.printf("[ble] server started: \"%s\" free_internal=%u largest_internal=%u\n", s_name,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  return true;
}

void suspend() {
  LifecycleGuard guard(portMAX_DELAY);
  if (!s_started) return;
  // Clear s_started first so disconnect callbacks do not restart advertising
  // and write callbacks become no-ops before session resources are released.
  s_started = false;
  if (s_stackReady) {
    NimBLEDevice::getAdvertising()->stop();
  }
  closeLink();
  if (s_server) {
    const auto peers = s_server->getPeerDevices();
    for (uint16_t handle : peers) {
      s_server->disconnect(handle);
    }
    for (int i = 0; i < 20 && s_server->getConnectedCount() > 0; ++i) {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  releaseSessionResources();
  s_notifPending = false;
  s_connCount = 0;
  Serial.println("[ble] server suspended (controller retained)");
}

void deinit() {
  suspend();
}

void shutdownForSleep(bool reserveBlock) {
  LifecycleGuard guard(portMAX_DELAY);
  s_wasStartedBeforeSleep = reserveBlock && s_started;
  suspend();
  if (!s_stackReady) return;
  if (reserveBlock && s_keepAcrossSleep.load()) {
    Serial.printf("[ble] controller kept across light sleep (advertising stopped, largest_internal=%u)\n",
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return;
  }
  s_linkTxChar = nullptr;
  s_notifSvc = nullptr;
  s_server = nullptr;
  s_stackReady = false;
  NimBLEDevice::deinit(true);
#ifdef ESP_PLATFORM
  // Guarantee the BT controller is completely disabled & deinitialized before
  // entering light/deep sleep (prevents IDF 5.4 modem/coexistence panics).
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) {
    (void)esp_bt_controller_disable();
  }
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
    (void)esp_bt_controller_deinit();
  }
  // Allow Core 0 IDLE to reap nimble_host and BT controller task stacks so
  // internal DRAM coalesces before reserving s_controllerHold or sleeping.
  for (int attempt = 0; attempt < 10; ++attempt) {
    vTaskDelay(pdMS_TO_TICKS(10));
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= kControllerHold) {
      break;
    }
  }
#endif
  if (reserveBlock && !s_controllerHold) {
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (largest >= kControllerHold) {
      s_controllerHold = heap_caps_malloc(kControllerHold, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      if (!s_controllerHold) {
        largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      }
    }
    if (!s_controllerHold && largest >= kControllerBlock) {
      s_controllerHold = heap_caps_malloc(kControllerBlock, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    Serial.printf("[ble] controller shut down for sleep (block %s, largest_internal=%u)\n",
                  s_controllerHold ? "reserved" : "NOT reserved",
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  } else {
    Serial.println("[ble] controller shut down for sleep");
  }
}

bool controllerActive() { return s_stackReady; }

void reserveControllerBlock() {
  LifecycleGuard guard(portMAX_DELAY);
  if (s_stackReady || s_started || s_controllerHold) return;
  size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (largest >= kControllerHold) {
    s_controllerHold = heap_caps_malloc(kControllerHold, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_controllerHold) {
      largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
  }
  if (!s_controllerHold && largest >= kControllerBlock) {
    s_controllerHold = heap_caps_malloc(kControllerBlock, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  Serial.printf("[ble] controller block %s at boot\n", s_controllerHold ? "reserved" : "NOT reserved");
}

bool controllerReserved() {
  LifecycleGuard guard(portMAX_DELAY);
  return s_controllerHold != nullptr;
}

void setReserveWhileStopped(bool reserve) {
  if (reserve) return;
  LifecycleGuard guard(portMAX_DELAY);
  releaseControllerHold();
}

bool started()         { return s_started; }
bool clientConnected() { return s_connCount > 0; }

int bondCount() {
  LifecycleGuard guard(0);
  if (!guard.held || !s_stackReady) return -1;
  return NimBLEDevice::getNumBonds();
}

bool deleteAllBonds() {
  LifecycleGuard guard(portMAX_DELAY);
  if (!s_stackReady) return false;
  return NimBLEDevice::deleteAllBonds();
}

bool bondSetFingerprint(char (&out)[17]) {
  out[0] = 0;
  LifecycleGuard guard(0);
  if (!guard.held || !s_stackReady) return false;
  const int n = NimBLEDevice::getNumBonds();
  if (n < 0) return false;
  uint8_t keys[kMaxBondFingerprintPeers][7];
  int count = 0;
  for (int i = 0; i < n && count < kMaxBondFingerprintPeers; ++i) {
    const NimBLEAddress a = NimBLEDevice::getBondedAddress(i);
    keys[count][0] = a.getType();
    memcpy(&keys[count][1], a.getVal(), 6);
    ++count;
  }
  bondSetFingerprintOf(keys, count, out);
  return true;
}

void service(uint32_t millis_now, NotificationHandler onNotification) {
  LifecycleGuard guard(0);
  if (!guard.held || !s_started) return;
  processNotification(onNotification);
  s_fileReceiver->poll(millis_now);
  serviceAdvertising(millis_now);
  serviceIntervalRetry(millis_now);
}

void prepareForSleep() {
  if (!s_started) return;
  NimBLEDevice::getAdvertising()->stop();
}

void restoreAfterSleep() {
  LifecycleGuard guard(portMAX_DELAY);
  const bool resumeAdv = s_wasStartedBeforeSleep;
  s_wasStartedBeforeSleep = false;
  if (!s_stackReady) {
    (void)ensureStackInitialized(BLE_DEVICE_NAME);
  }
  if (resumeAdv) {
    (void)init(BLE_DEVICE_NAME);
  } else if (s_started) {
    startAdvertising("wake");
  }
}

// Order-independent: sort the 7-byte (type + address) keys, then FNV-1a 64.
void bondSetFingerprintOf(uint8_t (*keys)[7], int count, char (&out)[17]) {
  for (int i = 1; i < count; ++i)
    for (int j = i; j > 0 && memcmp(keys[j], keys[j - 1], 7) < 0; --j) {
      uint8_t t[7]; memcpy(t, keys[j], 7); memcpy(keys[j], keys[j - 1], 7); memcpy(keys[j - 1], t, 7);
    }
  uint64_t h = 1469598103934665603ULL;
  for (int i = 0; i < count; ++i)
    for (int b = 0; b < 7; ++b) { h ^= keys[i][b]; h *= 1099511628211ULL; }
  snprintf(out, sizeof(out), "%016llx", (unsigned long long)h);
}

uint32_t memoryDeferredSince() {
  // Only a live episode: some owner retried init() within the last 15 s
  // (owners retry every 2-5 s).
  const uint32_t last = s_memoryDeferredLast.load();
  if (!last || millis() - last > 15000u) return 0;
  return s_memoryDeferredSince.load();
}
size_t controllerBlockBytes() { return kControllerBlock; }
void setKeepAcrossSleep(bool keep) { s_keepAcrossSleep.store(keep); }
bool keepAcrossSleep() { return s_keepAcrossSleep.load(); }

bool advertising() {
  if (!s_stackReady) return false;
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  return adv && adv->isAdvertising();
}

bool clearBonds() {
  LifecycleGuard guard(portMAX_DELAY);
  if (!s_stackReady) return false;
  const bool wasStarted = s_started;
  if (wasStarted) {
    // Temporarily clear s_started so onDisconnect does not restart advertising
    // before NimBLE deletes the persisted bonds.
    s_started = false;
  }
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  if (adv) adv->stop();
  closeLink();
  if (s_server) {
    const auto peers = s_server->getPeerDevices();
    for (uint16_t handle : peers) {
      s_server->disconnect(handle);
    }
    for (int i = 0; i < 20 && s_server->getConnectedCount() > 0; ++i) {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  s_connCount = 0;
  const int before = NimBLEDevice::getNumBonds();
  const bool ok = NimBLEDevice::deleteAllBonds();
  const int after = NimBLEDevice::getNumBonds();
  Serial.printf("[ble] bonds cleared: ok=%u before=%d after=%d\n", ok ? 1u : 0u, before, after);
  if (wasStarted) {
    enableLink();
    s_started = true;
    if (s_notifSvc) advertise(s_notifSvc);
  }
  return ok && after == 0;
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

void setLinkTuning(bool enabled) {
  s_tuning.store(enabled);
  Serial.printf("[ble-link] tuning=%u (applies to the next connection)\n", enabled ? 1u : 0u);
}
bool linkTuning() { return s_tuning.load(); }
void setAdvertisingPolicy(bool qa1931) {
  s_advPolicy.store(qa1931);
  Serial.printf("[ble] advertising policy=%s (next start)\n", qa1931 ? "qa1931" : "default");
}
bool advertisingPolicy() { return s_advPolicy.load(); }

LinkParams linkParams() {
  LinkParams params;
  params.txPhy = s_txPhy.load();
  params.rxPhy = s_rxPhy.load();
  params.interval = s_itvl.load();
  params.latency = s_latency.load();
  params.timeout = s_svTimeout.load();
  params.txOctets = s_txOctets.load();
  params.rxOctets = s_rxOctets.load();
  params.mtu = s_linkMtuValue.load();
  return params;
}

void logLinkParams(const char* reason) {
  const LinkParams p = linkParams();
  Serial.printf("[ble-link] params (%s) tuning=%u phy tx=%u rx=%u interval=%u.%02u ms latency=%u "
                "timeout=%u ms dle tx=%u rx=%u mtu=%u\n",
                reason ? reason : "-", s_tuning.load() ? 1u : 0u, (unsigned)p.txPhy, (unsigned)p.rxPhy,
                (unsigned)(p.interval * 125u / 100u), (unsigned)(p.interval * 125u % 100u),
                (unsigned)p.latency, (unsigned)p.timeout * 10u, (unsigned)p.txOctets, (unsigned)p.rxOctets,
                (unsigned)p.mtu);
}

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
