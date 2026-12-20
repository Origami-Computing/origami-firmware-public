#include "core/telemetry.h"
#include "hal/hal_wifi.h"

#include <Arduino.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_coexist.h>

#include "core/menu_config.h"
#include "core/secrets.h"
#include "core/wifi_join_policy.h"
#include "core/store.h"
#include "hal/hal_ble.h"
#include "hal/hal_tasks.h"

// WiFi implementation with state tracking for stop/restore

namespace hal {
namespace wifi {

static bool s_initialized = false;
static wifi_mode_t s_mode = WIFI_MODE_NULL;
static wifi_mode_t s_savedMode = WIFI_MODE_AP;  // Remember mode for restore
static bool s_wasConnected = false;              // Remember if STA was connected

static volatile RadioState s_radioState = RadioState::StartingWifi;

static const char* radioStateName(RadioState state) {
  switch (state) {
    case RadioState::StartingWifi:  return "starting-wifi";
    case RadioState::WifiOwned:     return "wifi-owned";
    case RadioState::Suspended:     return "suspended";
    case RadioState::RestoringWifi: return "restoring-wifi";
    case RadioState::OfflineBle:    return "offline-ble";
  }
  return "unknown";
}

static void setRadioState(RadioState next, const char* reason) {
  const RadioState previous = s_radioState;
  if (previous == next) return;
  s_radioState = next;
  LOGD("wifi-state", "%s -> %s (%s)\n",
                radioStateName(previous), radioStateName(next),
                reason ? reason : "unspecified");
}

RadioState radioState() { return s_radioState; }
const char* radioStateName() { return radioStateName(s_radioState); }

// STA join watchdog: endless reconnect attempts can starve the rest of the system when AP is absent.
static uint32_t s_staJoinWatchMs   = 0;
static volatile bool s_staJoinBackedOff = false;
static uint32_t s_staNextProbeMs   = 0;

// Radio preference. The user-facing Settings toggle is disabled for now; keep
// this false so a stale NVS value cannot hold WiFi down at boot.
static volatile bool s_preferBle    = false;
// Tracks whether the BLE-mode WiFi teardown has been applied (edge-trigger so we
// only disconnect/restart the radio on the actual transition, not every tick).
static bool          s_bleModeApplied = false;
// D3 inputs (any task); s_preferBle follows them on the wifi_mgr reconcile.
static std::atomic<bool>    s_phoneCarries{false};
static std::atomic<uint8_t> s_wifiNeeds{0};
// True while WiFi is DELIBERATELY suspended by another subsystem (camera/photos
// call stop()/powerDown() to free PSRAM for capture). In that window the BLE/WiFi
// reconcile must stand down entirely — bringing BLE up here would grab the very
// internal RAM the camera needs and crash it. Cleared by restore().
static volatile bool s_wifiSuspended  = false;

/** First STA join attempt window before we disconnect and turn off autoReconnect (ms). */
#ifndef HAL_WIFI_STA_JOIN_GIVEUP_MS
#define HAL_WIFI_STA_JOIN_GIVEUP_MS 20000u
#endif
/** After backoff, optional slow probe with WiFi.begin() — keep large to avoid join spam. */
#ifndef HAL_WIFI_STA_PROBE_INTERVAL_MS
#define HAL_WIFI_STA_PROBE_INTERVAL_MS 90000u
#endif

// Pending-restore flag set by scheduleRestore(); consumed by servicePendingRestore() at top of loop().
static volatile bool s_restorePending = false;
// restore() could not bring Wi-Fi back (esp_wifi_init out of internal RAM, as
// when BLE holds its block beside a phone session). wifi_mgr retries once BLE
// is no longer wanted; stop()/powerDown() clear it (a new owner holds the radio).
// wifi_mgr task only, except stop()/powerDown() on the radio owner's task.
static volatile bool s_restoreFailed = false;
static uint32_t s_restoreRetryMs = 0;
static constexpr uint32_t kRestoreRetryMs = 5000;
/** When true, defer restore() so APSTA provisioning is not reset by the main loop. */
static bool s_deferWifiRestore = false;

// Pending-connect request set by requestConnect() (any core); consumed by
// servicePendingConnect() on the wifi_mgr task (Core 0). Provisioning callers on
// the UI core must NOT call WiFi.mode()/begin() directly — those fail off Core 0
// after the WiFi-off-UI-core refactor.
static volatile bool s_connectPending     = false;
static wifi_mode_t   s_pendingConnectMode = WIFI_MODE_STA;
static std::atomic<bool> s_credentialsChangedPending{false};
static std::atomic<bool> s_reconnectPending{false};
// Phone setup session (services::phone_link): BLE stays alongside Wi-Fi.
static std::atomic<bool> s_phoneSession{false};
#ifndef KAMI_COEX_BLE_WITH_WIFI
#define KAMI_COEX_BLE_WITH_WIFI 1
#endif
#ifndef KAMI_COEX_KEEP_BLE
#define KAMI_COEX_KEEP_BLE 1
#endif
static std::atomic<bool> s_bleWithWifi{KAMI_COEX_BLE_WITH_WIFI != 0};
static std::atomic<bool> s_keepBleForWork{KAMI_COEX_KEEP_BLE != 0};
// BLE kept beside connected Wi-Fi: a phone session, or the coexistence switch.
static bool bleBesideWifi() { return s_phoneSession.load() || s_bleWithWifi.load(); }
static uint32_t s_phoneBleRetryMs = 0;
static bool s_phoneHeapLogged = false;

enum class QrCommand : uint8_t { None, Scan, Join, Release };
static portMUX_TYPE s_qrMux = portMUX_INITIALIZER_UNLOCKED;
static QrStatus s_qrStatus;
static QrCommand s_qrCommand = QrCommand::None;
static core::wifi_qr::Credentials s_qrPendingCredentials{};
static uint32_t s_qrRequestedMs = 0;
static uint8_t s_qrDisconnectReason = 0;
static uint32_t s_qrDisconnectSeq = 0;
static uint32_t s_qrJoinDisconnectSeq = 0;
static uint8_t s_qrNoApRetries = 0;
static uint32_t s_qrRetryAfterMs = 0;
// Radio-only (phone) QR joins keep BLE up: there is no camera to make room for.
static bool s_qrPendingRetainBle = false;
static bool s_qrRetainBle = false;
// The manager owns these fields; connecting() also reads the active flag.
static volatile bool s_qrActive = false;
static uint32_t s_qrId = 0;
static uint32_t s_qrJoinMs = 0;
static bool s_qrJoining = false;
static core::wifi_qr::Credentials s_qrCredentials{};

QrStatus qrStatus() {
  portENTER_CRITICAL(&s_qrMux);
  const QrStatus result = s_qrStatus;
  portEXIT_CRITICAL(&s_qrMux);
  return result;
}

uint32_t requestQrScan(bool retainBle) {
  portENTER_CRITICAL(&s_qrMux);
  s_qrPendingRetainBle = retainBle;
  if (++s_qrStatus.id == 0) ++s_qrStatus.id;
  s_qrStatus.phase = QrPhase::Preparing;
  s_qrStatus.error = QrError::None;
  s_qrCommand = QrCommand::Scan;
  s_qrDisconnectReason = 0;
  memset(&s_qrPendingCredentials, 0, sizeof(s_qrPendingCredentials));
  const uint32_t id = s_qrStatus.id;
  portEXIT_CRITICAL(&s_qrMux);
  return id;
}

bool requestQrJoin(uint32_t id, const core::wifi_qr::Credentials& credentials,
                   uint32_t startedMs) {
  portENTER_CRITICAL(&s_qrMux);
  const bool accepted = id == s_qrStatus.id && s_qrStatus.phase == QrPhase::Scanning &&
                        s_qrCommand == QrCommand::None;
  if (accepted) {
    s_qrPendingCredentials = credentials;
    s_qrRequestedMs = startedMs;
    s_qrStatus.phase = QrPhase::Connecting;
    s_qrCommand = QrCommand::Join;
    s_qrDisconnectReason = 0;
  }
  portEXIT_CRITICAL(&s_qrMux);
  return accepted;
}

void releaseQrSession(uint32_t id) {
  portENTER_CRITICAL(&s_qrMux);
  if (id == s_qrStatus.id) s_qrCommand = QrCommand::Release;
  portEXIT_CRITICAL(&s_qrMux);
}

static bool qrCurrent() {
  portENTER_CRITICAL(&s_qrMux);
  const bool current = s_qrId == s_qrStatus.id && s_qrCommand == QrCommand::None;
  portEXIT_CRITICAL(&s_qrMux);
  return current;
}

static void publishQr(QrPhase phase, QrError error = QrError::None) {
  portENTER_CRITICAL(&s_qrMux);
  if (s_qrId == s_qrStatus.id && s_qrCommand == QrCommand::None) {
    s_qrStatus.phase = phase;
    s_qrStatus.error = error;
  }
  portEXIT_CRITICAL(&s_qrMux);
  LOGD("wifi-join", "id=%lu phase=%u error=%u elapsed=%lu\n",
                (unsigned long)s_qrId, (unsigned)phase, (unsigned)error,
                (unsigned long)(s_qrJoining ? millis() - s_qrJoinMs : 0));
}

// STA credentials live in core::secrets (NVS-backed). The HAL only mirrors
// them in RAM for the radio API. main_menu.cpp::setup() calls
// core::secrets::init() then pushes every saved network here via
// addSTACredential(); the web /connect handler calls
// core::secrets::addWifiNetwork() (persists) and then addSTACredential()
// (applies to the live radio).
//
// We do NOT use WiFiMulti at runtime: WiFiMulti::run() does a synchronous
// WiFi.scanNetworks() (~2 s) before every begin(), which made app→Kami exits
// noticeably laggy. Instead, `connect()` is non-blocking and just
// `WiFi.begin()`s the first credential; `tickJoinBackoff()` round-robins
// through the rest after each per-AP timeout. This matches phone behavior
// (try every saved AP, stick with whichever joins) without the scan stall.
static const char* DEFAULT_AP_PASS = "origami123";
static char s_apSSID[32] = {0};

static int  s_credCount = 0;
static char s_credSSIDs[kMaxStaCredentials][33] = {{0}};
static char s_credPasses[kMaxStaCredentials][65] = {{0}};


// Index of the credential we're currently trying (0..s_credCount-1). Used by
// tickJoinBackoff to advance round-robin on per-AP timeout.
static int  s_currentTryIdx = 0;

// Number of credentials we've already tried this round-robin cycle. Reset to 1
// (we count the initial connect() attempt as the first try) every time a fresh
// connect() kicks off. Once it reaches s_credCount, we've tried them all and
// drop into the slow-probe backoff phase.
static int  s_triedThisCycle = 0;
/** Bit i set iff slot i was already attempted in the current join cycle. */
static uint32_t s_triedCredMask = 0;

// Mirror of the *primary* (slot-0 / first added) credential, kept around so
// `getSTASSID()` and the legacy single-credential code paths still work even
// when the cred list is empty.
static char s_staSSID[33] = {0};
static char s_staPass[65] = {0};

// Screen-off upload drain: nothing plays audio, so modem sleep costs nothing.
static bool s_screenOffPowerSave = false;

void setScreenOffPowerSave(bool on) {
  s_screenOffPowerSave = on;
  applyModemSleepPolicy();
}

void applyModemSleepPolicy() {
  if (!s_initialized) return;
  // ESP-IDF + coexistence: whenever the BT controller is enabled (including
  // while BLE advertising is suspended under Step 4.2's permanent controller
  // hold), Wi-Fi modem sleep must stay enabled or Wi-Fi tasks abort in
  // `wifi_set_ps_process` / `pm_set_sleep_type`.
  if (hal::ble::controllerActive() || hal::ble::started() || s_screenOffPowerSave) {
    WiFi.setSleep(true);
  } else {
    WiFi.setSleep(false);
  }
}

void setPhoneSession(bool active) {
  const bool previous = s_phoneSession.exchange(active);
  if (previous != active) {
    s_phoneHeapLogged = false;
    Serial.printf("[wifi] phone session %s\n", active ? "on (BLE kept with Wi-Fi)" : "off");
  }
}
bool phoneSession() { return s_phoneSession.load(); }
void setBleWithWifi(bool enabled) {
  s_bleWithWifi.store(enabled);
  Serial.printf("[coex] ble_with_wifi=%u\n", enabled ? 1u : 0u);
}
bool bleWithWifi() { return s_bleWithWifi.load(); }
void setKeepBleForWork(bool enabled) {
  s_keepBleForWork.store(enabled);
  Serial.printf("[coex] keep_ble_for_work=%u\n", enabled ? 1u : 0u);
}
bool keepBleForWork() { return s_keepBleForWork.load(); }
void logCoexHeap(const char* where) {
  Serial.printf("[coex-heap] %s internal_free=%u internal_largest=%u dma_largest=%u ble=%u wifi=%u\n",
                where ? where : "-",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
                hal::ble::started() ? 1u : 0u, WiFi.isConnected() ? 1u : 0u);
}

// Internal DRAM is the coexistence risk (esp-aes/TLS, see reconcileBleWithWifi).
// mbedTLS buffers are redirected to PSRAM at boot, but hardware AES/DMA and
// the Wi-Fi/BT stacks still draw internal memory; log it whenever both run.
static void logInternalHeap(const char* where) {
  const unsigned freeBytes = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const unsigned largest = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  Serial.printf("[wifi] phone-session heap (%s): internal free=%u largest=%u%s\n", where, freeBytes,
                largest, largest < 16384 ? " WARNING: TLS/AES may fail" : "");
}

// BLE kept while a Wi-Fi join/STA ownership transition happens.
static bool bleRetained() {
  return bleBesideWifi() || (s_qrActive && s_qrRetainBle);
}

static bool s_phoneDriverOwned = false;   // idle STA driver held for phone setup
static uint32_t s_phoneDriverMs = 0;      // last time phone setup needed it

// Work that needs BLE's internal RAM (app downloads over TLS) pauses the phone
// link; reconcile restores it after resume. UI-task writes, wifi-task reads.
static std::atomic<bool> s_phoneBlePaused{false};

void pausePhoneBle(bool paused) {
  if (s_keepBleForWork.load()) {
    // Coexistence: the work proceeds beside BLE; its own memory gates decide.
    s_phoneBlePaused.store(false);
    logCoexHeap(paused ? "phone work start (BLE kept)" : "phone work end (BLE kept)");
    return;
  }
  if (s_phoneBlePaused.exchange(paused) == paused) return;
  if (paused) {
    logInternalHeap("before pause");
    // Non-destructive suspend: stops BLE advertising/link to reduce radio
    // contention during Wi-Fi transfers while retaining the BT controller block.
    hal::ble::suspend();
    Serial.println("[wifi] phone link suspended for Wi-Fi work");
    logInternalHeap("ble suspended");
  } else {
    logInternalHeap("before resume");
    s_phoneBleRetryMs = 0;
    Serial.println("[wifi] phone link resuming");
  }
}
bool phoneBleWanted() { return s_phoneSession.load() || s_phoneBlePaused.load(); }

// ---- phone setup network scan (UI requests, wifi_mgr runs) -----------------
enum class PhoneScan : uint8_t { Idle, Wanted, Running, Ready, Failed };
static std::atomic<PhoneScan> s_phoneScan{PhoneScan::Idle};
static PhoneNetwork s_phoneNetworks[kPhoneNetworksMax];
static int s_phoneNetworkCount = 0;
static uint32_t s_phoneScanStarted = 0;

bool requestPhoneScan() {
  if (s_wifiSuspended || s_qrActive) return false;
  // No saved network and the idle driver was released (or credentials were
  // forgotten without a reboot): wifi_mgr brings the driver back for the scan.
  if (!(WiFi.getMode() & WIFI_MODE_STA) && s_credCount != 0) return false;
  PhoneScan state = s_phoneScan.load();
  if (state == PhoneScan::Wanted || state == PhoneScan::Running) return true;
  s_phoneScan.store(PhoneScan::Wanted);
  return true;
}

int takePhoneScan(PhoneNetwork* out, int max) {
  const PhoneScan state = s_phoneScan.load(std::memory_order_acquire);
  if (state == PhoneScan::Failed) { s_phoneScan.store(PhoneScan::Idle); return -2; }
  if (state != PhoneScan::Ready) return -1;
  const int n = s_phoneNetworkCount < max ? s_phoneNetworkCount : max;
  memcpy(out, s_phoneNetworks, sizeof(PhoneNetwork) * n);
  s_phoneScan.store(PhoneScan::Idle, std::memory_order_release);
  return n;
}

// wifi_mgr task only.
static void servicePhoneScan() {
  const PhoneScan state = s_phoneScan.load();
  if (state == PhoneScan::Wanted) {
    if (!s_wifiSuspended && !s_qrActive && s_credCount == 0 && !(WiFi.getMode() & WIFI_MODE_STA)) {
      WiFi.setAutoReconnect(false);
      logInternalHeap("before idle driver");
      if (WiFi.mode(WIFI_STA)) {
        s_mode = WIFI_MODE_STA; s_phoneDriverOwned = true; s_phoneDriverMs = millis();
        applyModemSleepPolicy();
        Serial.println("[wifi] idle Wi-Fi driver up for a phone scan");
      }
    }
    if (s_wifiSuspended || s_qrActive || !(WiFi.getMode() & WIFI_MODE_STA)) {
      s_phoneScan.store(PhoneScan::Failed);
      return;
    }
    s_phoneDriverMs = millis();
    // Start through ESP-IDF so its error is visible; Arduino's event handler
    // still collects the records on SCAN_DONE (WiFi.scanComplete() >= 0).
    WiFi.scanDelete();
    wifi_scan_config_t config = {};
    config.show_hidden = false;
    config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    config.scan_time.active.min = 60;
    config.scan_time.active.max = 120;
    esp_err_t err = esp_wifi_scan_start(&config, false);
    if (err == ESP_ERR_WIFI_STATE && !connected()) {
      WiFi.disconnect(false);
      vTaskDelay(pdMS_TO_TICKS(40));
      err = esp_wifi_scan_start(&config, false);
    }
    Serial.printf("[wifi] phone scan start=%s internal free=%u largest=%u\n", esp_err_to_name(err),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (err != ESP_OK) { s_phoneScan.store(PhoneScan::Failed); return; }
    s_phoneScanStarted = millis();
    s_phoneScan.store(PhoneScan::Running);
    return;
  }
  if (state != PhoneScan::Running) return;
  if (s_wifiSuspended || s_qrActive || !(WiFi.getMode() & WIFI_MODE_STA)) {
    esp_wifi_scan_stop();
    WiFi.scanDelete();
    s_phoneScan.store(PhoneScan::Idle);
    return;
  }
  s_phoneDriverMs = millis();
  const int16_t found = WiFi.scanComplete();
  if (found < 0) {
    if ((uint32_t)(millis() - s_phoneScanStarted) < 8000u) return;   // 13 channels x 120 ms, plus slack
    Serial.println("[wifi] phone scan: no result");
    esp_wifi_scan_stop();
    s_phoneScan.store(PhoneScan::Failed);
    return;
  }
  Serial.printf("[wifi] phone scan done=%d after %lu ms\n", found, (unsigned long)(millis() - s_phoneScanStarted));
  int count = 0;
  for (int i = 0; i < found; ++i) {
    const String ssid = WiFi.SSID(i);
    if (!ssid.length() || ssid.length() > 32) continue;
    const int8_t rssi = WiFi.RSSI(i);
    int j = 0;
    while (j < count && strcmp(s_phoneNetworks[j].ssid, ssid.c_str())) ++j;
    if (j < count) { if (rssi > s_phoneNetworks[j].rssi) s_phoneNetworks[j].rssi = rssi; continue; }
    if (count == kPhoneNetworksMax) continue;
    PhoneNetwork& n = s_phoneNetworks[count++];
    snprintf(n.ssid, sizeof(n.ssid), "%s", ssid.c_str());
    n.rssi = rssi;
    n.secure = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
  }
  WiFi.scanDelete();
  for (int a = 1; a < count; ++a)   // strongest first
    for (int b = a; b > 0 && s_phoneNetworks[b].rssi > s_phoneNetworks[b - 1].rssi; --b) {
      PhoneNetwork t = s_phoneNetworks[b]; s_phoneNetworks[b] = s_phoneNetworks[b - 1]; s_phoneNetworks[b - 1] = t;
    }
  s_phoneNetworkCount = count;
  s_phoneScan.store(PhoneScan::Ready, std::memory_order_release);
  Serial.printf("[wifi] phone scan: %d network(s)\n", count);
}

static void ensurePhoneBle(const char* where) {
  s_phoneDriverMs = millis();
  if (s_phoneBlePaused.load() || hal::ble::started()) return;
  const uint32_t now = millis();
  if (s_phoneBleRetryMs && (uint32_t)(now - s_phoneBleRetryMs) < 2000u) return;
  s_phoneBleRetryMs = now;
  if (hal::ble::init(BLE_DEVICE_NAME)) {
    // stop()/powerDown() may have suspended the radio for the camera while
    // this init was waiting on the BLE lifecycle lock: camera ownership wins.
    if (s_wifiSuspended) { hal::ble::suspend(); return; }
    s_phoneBleRetryMs = 0;
    applyModemSleepPolicy();
    logInternalHeap(where);
  }
}

bool init() {
  if (s_initialized) return true;
  Serial.printf("[coex] sw_coexist=%d version=%s nimble_core=%d bt_ctrl_core=%d wifi_core=%d lwip_affinity=0x%x "
                "ble_with_wifi=%u keep_ble_for_work=%u\n",
#ifdef CONFIG_ESP_COEX_SW_COEXIST_ENABLE
                1,
#else
                0,
#endif
                esp_coex_version_get(), CONFIG_BT_NIMBLE_PINNED_TO_CORE, CONFIG_BT_CTRL_PINNED_TO_CORE,
#ifdef CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0
                0,
#else
                1,
#endif
                (unsigned)CONFIG_LWIP_TCPIP_TASK_AFFINITY, s_bleWithWifi.load() ? 1u : 0u,
                s_keepBleForWork.load() ? 1u : 0u);

  // Must run before WiFi.mode()/esp_wifi_init(). On the pinned S3 SDK, static
  // mode reserves eight RX and eight TX buffers even while idle. Arduino's
  // dynamic profile retains four RX buffers. Our esp_wifi_init boundary replaces
  // its on-demand TX allocation with four reserved DMA buffers, preserving
  // packet storage across audio/camera fragmentation of the internal heap.
  WiFi.useStaticBuffers(false);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    portENTER_CRITICAL(&s_qrMux);
    if (s_qrStatus.phase == QrPhase::Connecting && s_qrCommand == QrCommand::None &&
        info.wifi_sta_disconnected.reason != WIFI_REASON_ASSOC_LEAVE) {
      s_qrDisconnectReason = info.wifi_sta_disconnected.reason;
      ++s_qrDisconnectSeq;
    }
    portEXIT_CRITICAL(&s_qrMux);
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  Serial.println("[wifi] Initializing...");
  
  // Generate AP SSID from MAC
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
  snprintf(s_apSSID, sizeof(s_apSSID), "Origami_%02X%02X%02X", mac[3], mac[4], mac[5]);
  
  Serial.printf("[wifi] AP SSID: %s\n", s_apSSID);

  // Force WiFi preference. Clear old builds' persisted BLE-mode value so boot
  // cannot intentionally keep WiFi down.
  if (core::store::getBool("settings", "ble_mode", false)) {
    core::store::putBool("settings", "ble_mode", false);
    Serial.println("[wifi] cleared stale BLE radio preference");
  }
  s_preferBle = false;
  Serial.println("[wifi] radio preference: WiFi");

  s_initialized = true;
  return true;
}

bool setMode(wifi_mode_t mode) {
  if (!s_initialized) return false;

  if (mode != WIFI_OFF) {
    setRadioState(RadioState::RestoringWifi, "WiFi mode change");
    if (hal::ble::started() && !bleRetained()) {
      hal::ble::suspend();
    }
  }

  Serial.printf("[wifi] Setting mode %d...\n", mode);

  bool ok = WiFi.mode((wifi_mode_t)mode);
  Serial.printf("[wifi] Mode result: %s\n", ok ? "OK" : "FAIL");
  if (ok) {
    s_mode      = mode;
    s_savedMode = mode;
  }
  return ok;
}

wifi_mode_t getMode() {
  return s_mode;
}

bool addSTACredential(const char* ssid, const char* password) {
  if (!ssid || !ssid[0]) return false;
  // Update-in-place if we already know this SSID (lets `/connect` fix a typo'd
  // password without bloating the list).
  for (int i = 0; i < s_credCount; i++) {
    if (strcmp(s_credSSIDs[i], ssid) == 0) {
      strncpy(s_credPasses[i], password ? password : "", sizeof(s_credPasses[0]) - 1);
      s_credPasses[i][sizeof(s_credPasses[0]) - 1] = '\0';
      Serial.printf("[wifi] STA cred updated in-place: '%s' (slot %d)\n", ssid, i);
      // Slot 0 is the legacy "primary" — keep the mirror in sync.
      if (i == 0) {
        strncpy(s_staSSID, ssid, sizeof(s_staSSID) - 1); s_staSSID[sizeof(s_staSSID) - 1] = '\0';
        strncpy(s_staPass, password ? password : "", sizeof(s_staPass) - 1); s_staPass[sizeof(s_staPass) - 1] = '\0';
      }
      return true;
    }
  }
  if (s_credCount >= kMaxStaCredentials) {
    Serial.printf("[wifi] STA cred list full (%d/%d), rejecting '%s'\n",
                  s_credCount, kMaxStaCredentials, ssid);
    return false;
  }
  int slot = s_credCount;
  strncpy(s_credSSIDs[slot],  ssid, sizeof(s_credSSIDs[0])  - 1);
  s_credSSIDs[slot][sizeof(s_credSSIDs[0]) - 1] = '\0';
  strncpy(s_credPasses[slot], password ? password : "", sizeof(s_credPasses[0]) - 1);
  s_credPasses[slot][sizeof(s_credPasses[0]) - 1] = '\0';
  s_credCount++;
  if (slot == 0) {
    strncpy(s_staSSID, ssid, sizeof(s_staSSID) - 1); s_staSSID[sizeof(s_staSSID) - 1] = '\0';
    strncpy(s_staPass, password ? password : "", sizeof(s_staPass) - 1); s_staPass[sizeof(s_staPass) - 1] = '\0';
  }
  Serial.printf("[wifi] STA cred added: slot=%d ssid='%s' total=%d\n", slot, ssid, s_credCount);
  return true;
}

void clearSTACredentials() {
  s_credCount = 0;
  s_currentTryIdx = 0;
  s_triedCredMask = 0;
  for (int i = 0; i < kMaxStaCredentials; i++) {
    s_credSSIDs[i][0]  = '\0';
    s_credPasses[i][0] = '\0';
  }
  s_staSSID[0] = '\0';
  s_staPass[0] = '\0';
  Serial.println("[wifi] STA cred list cleared");
}

int staCredentialCount() { return s_credCount; }

void reloadCredentialsFromSecrets() {
  clearSTACredentials();
  const int n = core::secrets::wifiNetworkCount();
  for (int i = 0; i < n; i++) {
    addSTACredential(core::secrets::wifiNetworkSSID(i), core::secrets::wifiNetworkPassword(i));
  }
  Serial.printf("[wifi] reloadCredentialsFromSecrets: %d network(s)\n", s_credCount);
}

bool setSTACredentials(const char* ssid, const char* password) {
  // Backward-compat shim: callers expecting a single-credential setter still
  // work — we just blow away the list and install the one they asked for.
  clearSTACredentials();
  return addSTACredential(ssid, password);
}

bool setAPCredentials(const char* ssid, const char* password, uint8_t channel, uint8_t maxConnections) {
  // Not implemented - using defaults
  return true;
}

// Tracks WL_CONNECTED edge for persisting "last good" SSID into NVS.
static bool s_wasStaConnected = false;

// Pick which credential index to try first when (re)starting a join cycle.
// Order: last successful association (NVS) → live BSSID match if already up → slot 0.
static int pickStartIdx() {
  const char* pref = core::secrets::lastConnectedWifi();
  if (pref && pref[0]) {
    for (int i = 0; i < s_credCount; i++) {
      if (strcmp(s_credSSIDs[i], pref) == 0) return i;
    }
  }
  if (connected()) {
    String live = WiFi.SSID();
    for (int i = 0; i < s_credCount; i++) {
      if (live.equals(s_credSSIDs[i])) return i;
    }
  }
  return 0;
}

/** Next untried slot after `s_currentTryIdx` (circular). No RF scan. */
static int nextUntriedSlotCircular() {
  for (int k = 1; k < s_credCount; k++) {
    int i = (s_currentTryIdx + k) % s_credCount;
    if (!(s_triedCredMask & (1u << i))) return i;
  }
  return -1;
}

// Manager-owned operation. UI callers only publish reconnect intent below.
static bool connectNow() {
  if (!s_initialized) return false;
  if (s_credCount == 0) {
    Serial.println("[wifi] connect: no STA credentials registered");
    return false;
  }
  s_staJoinBackedOff = false;
  // Manual multi-network rotation fights Arduino auto-reconnect — disable when
  // we own the join sequence.
  WiFi.setAutoReconnect(s_credCount <= 1);

  if (!connected()) {
    WiFi.disconnect(false);
  }

  // Non-blocking slot selection: use NVS last-connected SSID preference.
  // (pickJoinSlotByScan was removed — WiFi.scanNetworks() blocks 2-5 s on the
  // main loop and freezes the UI. The WiFi driver will pick the best AP at
  // association time without a host-side scan.)
  const int first = pickStartIdx();
  s_currentTryIdx  = first;
  s_triedThisCycle   = 1;
  s_triedCredMask    = (1u << first);
  s_staJoinWatchMs   = millis();

  Serial.printf("[wifi] connect: slot %d/%d ssid='%s' wl=%d\n", s_currentTryIdx, s_credCount,
                s_credSSIDs[s_currentTryIdx], (int)WiFi.status());
  WiFi.begin(s_credSSIDs[s_currentTryIdx], s_credPasses[s_currentTryIdx]);
  return true;
}

bool connect() {
  if (!s_initialized || s_credCount == 0) return false;
  s_reconnectPending.store(true, std::memory_order_release);
  return true;
}

static void servicePendingReconnect() {
  if (!s_reconnectPending.exchange(false, std::memory_order_acq_rel)) return;
  // Home/voice entry must not interrupt an in-flight authentication, restart
  // an intentional camera/QR suspension, or supersede provisioning intent.
  if (s_wifiSuspended || s_deferWifiRestore || s_preferBle || s_qrActive ||
      s_connectPending || s_restorePending || connected() || connecting()) return;
  connectNow();
}

// BLE/WiFi RAM coexistence rule. BLE + WiFi up together is the device's biggest
// internal-DRAM drain — it starves hardware AES (esp-aes "Failed to allocate
// memory") and breaks all TLS (agent WS, OTA, telemetry). Rule: BLE is up ONLY
// while WiFi is DOWN (provisioning / offline). Reconciled on the wifi-task tick;
// guarded so it's idempotent and a no-op when already in the right state.
void reconcileBleWithWifi() {
  // Credential count says what we can join; it does not say whether the shared
  // radio is safe to reconfigure. BLE must stay down throughout camera ownership
  // and WiFi startup, even while WiFi.status() reports disconnected.
  const RadioState state = s_radioState;
  // D3: park the STA while the phone carries Kami and nothing needs Wi-Fi.
  // Not during a deliberate suspension (hotspot, camera, BLE recovery) or a
  // mode change: those own the radio and restore it themselves.
  // Outside those windows the park is off, so a restore can finish (the join
  // loop skips everything while parked, which left a camera restore stuck in
  // RestoringWifi); it re-applies once the STA is owned again.
  const bool settled = !s_wifiSuspended && state != RadioState::StartingWifi &&
                       state != RadioState::RestoringWifi && state != RadioState::Suspended;
  s_preferBle = settled && s_phoneCarries.load() && s_wifiNeeds.load() == 0 && s_credCount > 0 && !s_qrActive;
  // Leaving the park comes first: the phone-session branch below returns
  // early and would otherwise keep Wi-Fi down while a phone stays linked.
  if (!s_preferBle && s_bleModeApplied && !s_wifiSuspended &&
      state != RadioState::StartingWifi && state != RadioState::RestoringWifi && state != RadioState::Suspended) {
    s_bleModeApplied = false;
    setMode(WIFI_MODE_STA);
    s_staJoinBackedOff = false;
    connectNow();
    Serial.printf("[wifi] Wi-Fi back on (%s): rejoining\n", s_phoneCarries.load() ? "needed" : "phone gone");
    return;
  }
  // Phone session: once the manager has settled STA mode (not camera/QR
  // suspension or a mode change in progress), BLE runs alongside Wi-Fi.
  if (bleBesideWifi() && !s_preferBle && !s_wifiSuspended &&
      (state == RadioState::WifiOwned || state == RadioState::OfflineBle ||
       (state == RadioState::RestoringWifi && (WiFi.getMode() & WIFI_MODE_STA)))) {
    ensurePhoneBle("reconcile");
    if (hal::ble::started() && connected() && !s_phoneHeapLogged) {
      s_phoneHeapLogged = true;
      logInternalHeap("wifi joined");
    }
    return;
  }
  if (state == RadioState::StartingWifi ||
      state == RadioState::Suspended ||
      state == RadioState::RestoringWifi) {
    return;
  }

  // Phone carries Kami (D3) and nothing needs Wi-Fi: take WiFi down, keep BLE
  // up. The radio teardown is edge-triggered so we don't thrash it every tick.
  if (s_preferBle) {
    if (!s_bleModeApplied) {
      WiFi.setAutoReconnect(false);
      WiFi.disconnect(true);   // drop STA + power off radio → frees coexistence RAM
      s_bleModeApplied = true;
      Serial.println("[wifi] phone carries Kami: Wi-Fi off");
    }
    if (!hal::ble::started() && hal::ble::init(BLE_DEVICE_NAME)) {
      applyModemSleepPolicy();
      Serial.println("[wifi] radio=BLE: BLE up");
    }
    return;
  }

  // Leaving BLE mode → bring WiFi back online (reconnect); BLE is dropped below
  // once we associate.
  if (s_bleModeApplied) {
    s_bleModeApplied = false;
    setMode(WIFI_MODE_STA);
    s_staJoinBackedOff = false;
    connectNow();
    Serial.printf("[wifi] Wi-Fi back on (%s): rejoining\n",
                  s_phoneCarries.load() ? "needed" : "phone gone");
  }

  if (state == RadioState::OfflineBle) {
    // Release the idle setup driver once no phone setup has needed it for 20 s.
    if (s_phoneDriverOwned && s_credCount == 0 && !s_qrActive &&
        (uint32_t)(millis() - s_phoneDriverMs) > 20000u) {
      s_phoneDriverOwned = false;
      if (WiFi.getMode() != WIFI_OFF) {
        WiFi.mode(WIFI_OFF);
        s_mode = WIFI_OFF;
        Serial.println("[wifi] no phone setup: idle Wi-Fi driver off");
      }
    }
    if (!hal::ble::started() && hal::ble::init(BLE_DEVICE_NAME)) {
      applyModemSleepPolicy();
      Serial.println("[wifi] BLE up (radio confirmed offline)");
    }
    return;
  }

  // Normal WiFi-priority rule: BLE advertising is suspended whenever WiFi owns
  // the radio and no phone session is open (controller block stays retained).
  const bool wifiUp = connected();
  if (wifiUp && hal::ble::started()) {
    hal::ble::suspend();
    applyModemSleepPolicy();
    Serial.println("[wifi] BLE advertising suspended (WiFi up; controller retained)");
  }
}

void tickJoinBackoff() {
  if (!s_initialized) return;
  reconcileBleWithWifi();
  if (s_preferBle) return;   // user chose BLE — don't attempt WiFi joins
  const uint32_t now = millis();

  if (connected()) {
    setRadioState(RadioState::WifiOwned, "STA connected");
    if (!s_wasStaConnected) {
      s_wasStaConnected = true;
      String s = WiFi.SSID();
      if (s.length() > 0) {
        // Persist as last-connected AND promote it to slot 0 so the next boot
        // tries this SSID first regardless of scan results (and the "primary"
        // log line stops lying).
        core::secrets::setLastConnectedWifi(s.c_str());
        if (core::secrets::promoteWifiNetworkToFront(s.c_str())) {
          reloadCredentialsFromSecrets();
        }
        Serial.printf("[wifi] joined '%s' -> promoted to slot 0\n", s.c_str());
      }
    }
    s_staJoinBackedOff = false;
    return;
  }
  const bool justLost = s_wasStaConnected;
  s_wasStaConnected = false;
  if (s_credCount == 0) return;
  const wifi_mode_t m = WiFi.getMode();
  if (m == WIFI_OFF || !(m & WIFI_MODE_STA)) return;
  // A network we were on just dropped: give it (slot 0, promoted on join) a
  // full join window first. The watch timer still dated from the last join,
  // so the round-robin below used to skip it at once and walk the other saved
  // networks, leaving Kami offline for 60 s+ after a brief drop.
  if (justLost && !s_wifiSuspended && !s_staJoinBackedOff) {
    const int idx = pickStartIdx();
    s_currentTryIdx  = idx;
    s_triedThisCycle = 1;
    s_triedCredMask  = (1u << idx);
    s_staJoinWatchMs = now;
    Serial.printf("[wifi] STA lost: rejoin slot %d ssid='%s' first\n", idx, s_credSSIDs[idx]);
    WiFi.begin(s_credSSIDs[idx], s_credPasses[idx]);
    return;
  }
  // Do NOT bail out just because AP is also up (APSTA). That used to skip this
  // entire function whenever the soft-AP bit was set — so after `/connect` put
  // the radio in APSTA, join retries / post-backoff probes never ran and STA
  // could sit forever in IDLE/CONNECTING. `WiFi.disconnect()` here only affects
  // the STA interface; pure `WIFI_MODE_AP` still exits above (no STA bit).

  if (!s_staJoinBackedOff) {
    if ((int32_t)(now - s_staJoinWatchMs) < (int32_t)HAL_WIFI_STA_JOIN_GIVEUP_MS) return;

    // This per-AP attempt timed out. Round-robin to the next saved network
    // before falling back to the slow probe — that's what gives "phone-style"
    // try-them-all behavior without a single big upfront scan.
    if (s_credCount > 1 && s_triedThisCycle < s_credCount) {
      const int next = nextUntriedSlotCircular();
      if (next < 0) {
        Serial.println("[wifi] round-robin: internal mask error, forcing backoff");
      } else {
        s_currentTryIdx   = next;
        s_triedCredMask  |= (1u << next);
        s_triedThisCycle++;
        s_staJoinWatchMs = now;
        WiFi.disconnect(false);
        Serial.printf("[wifi] STA try (%d/%d): slot %d ssid='%s' wl=%d\n", s_triedThisCycle,
                      s_credCount, s_currentTryIdx, s_credSSIDs[s_currentTryIdx], (int)WiFi.status());
        WiFi.begin(s_credSSIDs[s_currentTryIdx], s_credPasses[s_currentTryIdx]);
        return;
      }
    }

    LOGD("wifi", "STA join failed all %d net(s), %u ms each, last wl=%d — backoff\n",
                  s_credCount, (unsigned)HAL_WIFI_STA_JOIN_GIVEUP_MS, (int)WiFi.status());
    WiFi.disconnect(false);
    WiFi.setAutoReconnect(false);
    s_staJoinBackedOff = true;
    s_staNextProbeMs   = now + HAL_WIFI_STA_PROBE_INTERVAL_MS;
    return;
  }

  if ((int32_t)(now - s_staNextProbeMs) >= 0) {
    WiFi.setAutoReconnect(s_credCount <= 1);
    WiFi.disconnect(false);
    const int idx = pickStartIdx();
    s_currentTryIdx    = idx;
    s_triedThisCycle     = 1;
    s_triedCredMask      = (1u << idx);
    s_staJoinBackedOff   = false;
    s_staJoinWatchMs     = millis();
    Serial.printf("[wifi] STA probe (post-backoff): slot %d ssid='%s' wl=%d\n", s_currentTryIdx,
                  s_credSSIDs[s_currentTryIdx], (int)WiFi.status());
    WiFi.begin(s_credSSIDs[s_currentTryIdx], s_credPasses[s_currentTryIdx]);
  }
}

void disconnect() {
  WiFi.disconnect();
}

void setPreferBle(bool on) {
  if (on) {
    Serial.println("[wifi] setPreferBle ignored: BLE radio preference disabled");
  }
  s_preferBle = false;
  core::store::putBool("settings", "ble_mode", false);
}

bool preferBle() { return s_preferBle; }

void setPhoneCarries(bool carries) {
  if (s_phoneCarries.exchange(carries) != carries)
    Serial.printf("[wifi] phone %s\n", carries ? "carries Kami (Wi-Fi may park)" : "no longer carries Kami");
}
void setWifiNeeded(WifiNeed reason, bool needed) {
  const uint8_t bit = uint8_t(reason);
  const uint8_t before = needed ? s_wifiNeeds.fetch_or(bit) : s_wifiNeeds.fetch_and(uint8_t(~bit));
  if (bool(before & bit) != needed)
    Serial.printf("[wifi] need %s=%u\n", reason == WifiNeed::VideoUpload ? "video" : reason == WifiNeed::Ota ? "ota" : "setup",
                  needed ? 1u : 0u);
}
bool parkedForPhone() { return s_preferBle && s_bleModeApplied; }

bool connected() {
  return WiFi.status() == WL_CONNECTED;
}

int8_t rssi() {
  return WiFi.RSSI();
}

int statusCode() {
  return (int)WiFi.status();
}

bool currentSsid(char* out, size_t outCap) {
  if (!out || outCap == 0) return false;
  out[0] = '\0';
  if (!connected()) return false;
  String s = WiFi.SSID();
  if (s.length() == 0) return false;
  strncpy(out, s.c_str(), outCap - 1);
  out[outCap - 1] = '\0';
  return true;
}

bool connecting() {
  if (connected()) return false;
  const auto qr = qrStatus();
  if (s_qrActive && qr.phase == QrPhase::Connecting) return true;
  if (s_wifiSuspended || s_preferBle) return false;
  return s_initialized && s_credCount > 0 && !s_staJoinBackedOff &&
         (WiFi.getMode() & WIFI_MODE_STA);
}

bool suspended() {
  return s_wifiSuspended;
}

esp_ip4_addr_t getSTAIP() {
  esp_ip4_addr_t ip = {0};
  if (connected()) ip.addr = (uint32_t)WiFi.localIP();
  return ip;
}

bool startAP() {
  if (!s_initialized) return false;
  
  Serial.printf("[wifi] Starting AP '%s'...\n", s_apSSID);
  
  bool ok = WiFi.softAP(s_apSSID, DEFAULT_AP_PASS, 1, 0, 4);
  
  if (ok) {
    applyModemSleepPolicy();
    s_wifiSuspended = false;
    setRadioState(RadioState::WifiOwned, "soft AP started");
    Serial.println(hal::ble::started() ? "[wifi] Modem sleep ON (BLE coexistence)"
                                     : "[wifi] Modem sleep OFF (no BLE)");
    
    Serial.printf("[wifi] AP IP: %s\n", WiFi.softAPIP().toString().c_str());
  } else {
    Serial.println("[wifi] AP FAILED");
  }
  return ok;
}

bool startHotspot(const char* ssid, const char* pass, bool allowWpa3) {
  if (!s_initialized || !s_wifiSuspended || !ssid || !pass) return false;
  if (!WiFi.mode(WIFI_MODE_AP)) return false;
  if (!WiFi.softAP(ssid, pass, 6, 0, 1)) {
    WiFi.mode(WIFI_OFF);
    return false;
  }
  wifi_config_t config = {};
  bool wpa3 = false;
  if (allowWpa3 && esp_wifi_get_config(WIFI_IF_AP, &config) == ESP_OK) {
    config.ap.authmode = WIFI_AUTH_WPA2_WPA3_PSK;
    config.ap.pmf_cfg.capable = true;
    config.ap.pmf_cfg.required = false;
    wpa3 = esp_wifi_set_config(WIFI_IF_AP, &config) == ESP_OK;
  }
  applyModemSleepPolicy();
  Serial.printf("[wifi] hotspot up ip=%s auth=%s\n", WiFi.softAPIP().toString().c_str(),
                wpa3 ? "wpa2/wpa3" : "wpa2");
  return true;
}

void stopHotspot() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  Serial.println("[wifi] hotspot down");
}

void stopAP() {
  WiFi.softAPdisconnect(true);
}

bool apStarted() {
  return WiFi.getMode() & WIFI_MODE_AP;
}

esp_ip4_addr_t getAPIP() {
  esp_ip4_addr_t ip = {0};
  ip.addr = (uint32_t)WiFi.softAPIP();
  return ip;
}

uint8_t getAPClientCount() {
  return WiFi.softAPgetStationNum();
}

bool scan(wifi_ap_record_t* results, uint16_t* count, uint16_t maxResults) {
  if (!results || !count) return false;
  
  int found = WiFi.scanNetworks(false, true);
  if (found < 0) { *count = 0; return false; }
  
  *count = min((uint16_t)found, maxResults);
  for (int i = 0; i < *count; i++) {
    memset(&results[i], 0, sizeof(wifi_ap_record_t));
    strncpy((char*)results[i].ssid, WiFi.SSID(i).c_str(), 32);
    results[i].rssi = WiFi.RSSI(i);
  }
  WiFi.scanDelete();
  return true;
}

void stop() {
  // Save current state before stopping
  s_wasConnected = connected();
  s_restorePending = false;
  s_restoreFailed = false;   // a new owner holds the radio; it schedules restore
  s_wifiSuspended = true;  // freeze the BLE/WiFi reconcile until restore()
  setRadioState(RadioState::Suspended, "temporary stop");
  // Offline provisioning BLE advertising suspends during camera ownership so
  // radio activity does not compete; the permanent BT controller stays retained.
  if (hal::ble::started() && !s_phoneSession.load()) hal::ble::suspend();

  Serial.println("[wifi] Stopping...");
  if (WiFi.getMode() & WIFI_MODE_AP) WiFi.softAPdisconnect(true);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  // No delay here: the old delay(100) blocked the UI thread. yield() lets TCP/IP flush w/o blocking.
  yield();
  if (s_phoneSession.load() && hal::ble::started()) logInternalHeap("radio stopped, BLE kept");
  Serial.println("[wifi] Stopped");
}

void powerDown() {
  // Step 1: clean STA / AP state and stop the driver (same as stop()).
  s_wasConnected   = connected();
  s_restorePending = false;
  s_restoreFailed  = false;   // see stop()
  s_wifiSuspended = true;  // freeze the BLE/WiFi reconcile until restore()
  setRadioState(RadioState::Suspended, "deep power-down");
  if (hal::ble::started() && !s_phoneSession.load()) hal::ble::suspend();   // see stop()
  Serial.println("[wifi] Powering down (deep deinit)...");
  if (WiFi.getMode() & WIFI_MODE_AP) WiFi.softAPdisconnect(true);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  yield();

  // Keep the explicit deinit attempt and settling delay used by high-res
  // capture. The pinned Arduino 2.0.17 espWiFiStop() already calls deinit via
  // WIFI_OFF, so this may simply report NOT_INIT. Do not infer extra PSRAM
  // recovery over stop() from this second call; measure it before simplifying.
  esp_err_t err = esp_wifi_deinit();
  if (err == ESP_OK) {
    Serial.println("[wifi] esp_wifi_deinit OK — driver pools freed");
  } else if (err == ESP_ERR_WIFI_NOT_INIT) {
    Serial.println("[wifi] esp_wifi_deinit: driver was not init — nothing to free");
  } else {
    Serial.printf("[wifi] esp_wifi_deinit failed: 0x%04x (continuing)\n", (unsigned)err);
  }
  // Give the WiFi task a chance to fully tear down before any caller measures heap.
  vTaskDelay(pdMS_TO_TICKS(80));
  Serial.println("[wifi] Powered down");
}

bool restore() {
  Serial.printf("[wifi %lu] restore(): begin savedMode=%d wasConnected=%d\n",
                (unsigned long)millis(), (int)s_savedMode, s_wasConnected ? 1 : 0);
  s_restorePending = false;

  // With no STA credentials and no AP to restore, WiFi is already completely
  // stopped by stop()/powerDown(). Do not restart STA only to let the next tick
  // race BLE against esp_wifi_init; hand the settled radio directly to BLE.
  if (s_credCount == 0 && s_savedMode == WIFI_MODE_STA) {
    s_wifiSuspended = false;
    setRadioState(RadioState::OfflineBle, "restore skipped: no credentials");
    Serial.println("[wifi] Restore skipped: no STA credentials; WiFi remains off");
    return true;
  }

  setRadioState(RadioState::RestoringWifi, "restore requested");
  s_bleModeApplied = false;   // a restore brings the STA back: a parked phone mode re-applies after

  if (!WiFi.mode(s_savedMode)) {
    Serial.println("[wifi] Mode restore failed");
    setRadioState(RadioState::Suspended, "mode restore failed");
    s_restoreFailed = true;
    s_restoreRetryMs = millis() + kRestoreRetryMs;
    return false;
  }
  yield();

  if (s_savedMode == WIFI_MODE_AP || s_savedMode == WIFI_MODE_APSTA) {
    if (!WiFi.softAP(s_apSSID, DEFAULT_AP_PASS, 1, 0, 4)) {
      Serial.println("[wifi] AP restore failed");
      setRadioState(RadioState::Suspended, "AP restore failed");
      s_restoreFailed = true;
      s_restoreRetryMs = millis() + kRestoreRetryMs;
      return false;
    }
    Serial.printf("[wifi] AP restored: %s\n", WiFi.softAPIP().toString().c_str());
  }

  // Always (re)issue an STA join when the saved mode includes STA and we have credentials. The
  // previous `s_wasConnected` gate meant that if the user entered camera while WiFi was still
  // mid-join, we would silently drop STA on exit and the chrome would say "wifi=not connected"
  // forever. Issuing the join unconditionally is the only way to guarantee an attempt is in
  // flight after restore. We funnel through connect() so the multi-credential path is honored.
  if ((s_savedMode == WIFI_MODE_STA || s_savedMode == WIFI_MODE_APSTA) && s_credCount > 0) {
    Serial.printf("[wifi] Reconnecting (%d nets, was_connected=%d)...\n", s_credCount,
                  s_wasConnected ? 1 : 0);
    connectNow();
  }

  applyModemSleepPolicy();
  s_wifiSuspended = false;
  s_restoreFailed = false;

  if (s_savedMode == WIFI_MODE_AP) {
    setRadioState(RadioState::WifiOwned, "AP restored");
  }

  yield();
  Serial.println("[wifi] Restored");
  return true;
}

void scheduleRestore() {
  Serial.printf("[wifi %lu] scheduleRestore() (pending restore on next servicePendingRestore)\n",
                (unsigned long)millis());
  s_restorePending = true;
}

void requestConnect(wifi_mode_t mode) {
  // Safe to call from any core: just records the request. The blocking radio
  // calls run in servicePendingConnect() on the wifi_mgr task (Core 0).
  s_pendingConnectMode = mode;
  s_connectPending     = true;
}

void servicePendingConnect() {
  if (!s_connectPending) return;
  if (!s_initialized) { s_connectPending = false; return; }
  s_connectPending = false;
  // A successful QR parse can enqueue connect before exitApp enqueues restore.
  // One manager-owned connect supersedes that stale restore request.
  s_restorePending = false;

  reloadCredentialsFromSecrets();
  if (s_credCount == 0) {
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    vTaskDelay(pdMS_TO_TICKS(80));
    s_wifiSuspended = false;
    setRadioState(RadioState::OfflineBle, "connect requested without credentials");
    return;
  }

  s_wifiSuspended = true;
  setRadioState(RadioState::RestoringWifi, "connect requested");
  if (hal::ble::started() && !bleRetained()) {
    hal::ble::suspend();
  }

  const wifi_mode_t mode = s_pendingConnectMode;
  if (mode == WIFI_MODE_STA) stopAP();
  if (!setMode(mode)) {
    Serial.println("[wifi] servicePendingConnect: setMode failed");
    setRadioState(RadioState::Suspended, "connect mode failed");
    return;
  }
  applyModemSleepPolicy();
  s_wifiSuspended = false;
  connectNow();
}

void requestCredentialsChanged() {
  s_credentialsChangedPending = true;
}

bool credentialsChangePending() { return s_credentialsChangedPending.load(); }

void servicePendingCredentialsChanged() {
  if (!s_credentialsChangedPending.load()) return;
  // Clear only after reconciliation, so a radio-pause owner releases after it.
  struct Completion {
    ~Completion() { s_credentialsChangedPending.store(false); }
  } completion;
  if (!s_initialized) return;

  // If camera/photos already own the radio, only refresh the manager's cache.
  // The later restore request will choose WiFi or BLE from the new count.
  if (s_wifiSuspended) {
    reloadCredentialsFromSecrets();
    Serial.println("[wifi] credentials refreshed while radio suspended");
    return;
  }

  s_wifiSuspended = true;
  setRadioState(RadioState::Suspended, "credentials changed");
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  vTaskDelay(pdMS_TO_TICKS(80));

  reloadCredentialsFromSecrets();
  if (s_credCount == 0) {
    s_wifiSuspended = false;
    setRadioState(RadioState::OfflineBle, "no credentials remain");
    return;
  }

  setRadioState(RadioState::RestoringWifi, "credentials remain");
  if (!setMode(WIFI_MODE_STA)) {
    setRadioState(RadioState::Suspended, "credential reconnect mode failed");
    return;
  }
  s_wifiSuspended = false;
  connectNow();
}

void setWifiRestoreDeferred(bool defer) { s_deferWifiRestore = defer; }

void servicePendingRestore() {
  if (!s_restorePending) return;
  if (s_deferWifiRestore) return;
  if (!s_initialized) {
    s_restorePending = false;
    return;
  }
  // Always run restore(). Previously this checked `WiFi.getMode() != WIFI_OFF` and bailed early,
  // but that left the device wedged after camera exit: driver was already in STA mode from before
  // stop() (mode setting is async / can race), so begin() never re-fired and the join machine
  // sat dormant. restore() is idempotent for mode and re-issues WiFi.begin().
  Serial.printf("[wifi %lu] servicePendingRestore: calling restore() (mode=%d status=%d)\n",
                (unsigned long)millis(), (int)WiFi.getMode(), (int)WiFi.status());
  s_restorePending = false;
  (void)restore();
}

// wifi_mgr task. A failed restore leaves Wi-Fi suspended with nothing pending.
// Retry once nothing needs BLE beside Wi-Fi (the phone session or QR hold has
// ended, BLE radio mode is off): release BLE first, since its internal RAM is
// what starved the driver, exactly as Wi-Fi ownership drops BLE elsewhere.
static void serviceFailedRestore() {
  if (!s_restoreFailed || s_restorePending || s_deferWifiRestore || s_preferBle || bleRetained()) return;
  if (int32_t(millis() - s_restoreRetryMs) < 0) return;
  s_restoreRetryMs = millis() + kRestoreRetryMs;
  if (hal::ble::started()) {
    hal::ble::suspend();
    Serial.println("[wifi] BLE suspended for Wi-Fi after a failed restore");
  }
  Serial.println("[wifi] retrying failed restore");
  s_restorePending = true;
}

void deinit() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  s_initialized = false;
}

const char* getSTASSID() {
  // Prefer the live SSID when connected — in a multi-network setup the slot-0
  // mirror may be stale (e.g. boot scanned and picked slot 2). Fall back to
  // the slot-0 mirror so callers always see something stable when we're not
  // joined yet.
  if (connected()) {
    static char s_liveSSID[33] = {0};
    String s = WiFi.SSID();
    strncpy(s_liveSSID, s.c_str(), sizeof(s_liveSSID) - 1);
    s_liveSSID[sizeof(s_liveSSID) - 1] = '\0';
    if (s_liveSSID[0]) return s_liveSSID;
  }
  return s_staSSID;
}
const char* getAPSSID() { return s_apSSID; }

// ---------------------------------------------------------------------------
// WiFi manager task (Option B)
//
// Runs on Core 0 so all blocking WiFi API calls (WiFi.mode, WiFi.begin,
// WiFi.disconnect) happen off the UI core. The main loop (Core 1) only reads
// status via connected() / apStarted() — both thread-safe in ESP-IDF.
//
// Boot sequence: replaces the first-iteration block that was in services::tick().
// Maintenance loop: tickJoinBackoff + servicePendingRestore every 500 ms.
//   tickJoinBackoff early-returns when mode == WIFI_OFF (camera / powerDown)
//   or when STA bit is not set (portal AP-only mode), so it never fights apps
//   that have taken direct control of the radio.
// ---------------------------------------------------------------------------

static volatile bool s_taskBooted = false;

static bool stopQrRadio() {
  s_wifiSuspended = true;
  setRadioState(RadioState::Suspended, "QR session");
  if (hal::ble::started() && !s_qrRetainBle) hal::ble::suspend();
  WiFi.setAutoReconnect(false);
  // Phone joins (BLE retained) keep the initialized driver: re-running
  // esp_wifi_init beside BLE can fail for lack of a contiguous block.
  const bool keepDriver = s_qrRetainBle && hal::ble::started() && WiFi.getMode() != WIFI_OFF;
  WiFi.disconnect(!keepDriver);
  const bool stopped = keepDriver || WiFi.mode(WIFI_OFF);
  vTaskDelay(pdMS_TO_TICKS(80));
  s_wasStaConnected = false;
  if (!stopped) Serial.println("[wifi-join] radio stop failed; scanner not admitted");
  return stopped;
}

static void failQr(QrError error) {
  // Keep the radio off until retry/exit: no background fallback or late success.
  stopQrRadio();
  publishQr(QrPhase::Failed, error);
  s_qrJoining = false;
  memset(&s_qrCredentials, 0, sizeof(s_qrCredentials));
}

static bool serviceQrSession() {
  core::wifi_qr::Credentials credentials{};
  portENTER_CRITICAL(&s_qrMux);
  const QrCommand command = s_qrCommand;
  const uint32_t id = s_qrStatus.id;
  const uint32_t requestedMs = s_qrRequestedMs;
  const bool retainBle = s_qrPendingRetainBle;
  if (command == QrCommand::Join) credentials = s_qrPendingCredentials;
  s_qrCommand = QrCommand::None;
  memset(&s_qrPendingCredentials, 0, sizeof(s_qrPendingCredentials));
  portEXIT_CRITICAL(&s_qrMux);

  if (command == QrCommand::Scan || command == QrCommand::Join) {
    const PhoneScan scanState = s_phoneScan.load();
    if (scanState != PhoneScan::Idle) {
      if (scanState == PhoneScan::Running) esp_wifi_scan_stop();
      WiFi.scanDelete();
      s_phoneScan.store(PhoneScan::Idle);
    }
  }

  if (command == QrCommand::Scan) {
    s_qrActive = true;
    s_qrRetainBle = retainBle;
    s_qrId = id;
    s_qrJoining = false;
    memset(&s_qrCredentials, 0, sizeof(s_qrCredentials));
    // Explicit setup supersedes pending background restoration/connection.
    s_restorePending = s_connectPending = false;
    const bool stopped = stopQrRadio();
    publishQr(stopped ? QrPhase::Scanning : QrPhase::Failed,
              stopped ? QrError::None : QrError::Radio);
  } else if (command == QrCommand::Release) {
    if (s_qrActive) {
      if (s_qrJoining || !connected()) stopQrRadio();
      s_qrJoining = s_qrActive = false;
      s_qrRetainBle = false;
      memset(&s_qrCredentials, 0, sizeof(s_qrCredentials));
      reloadCredentialsFromSecrets();
      // Connected sessions (including save failures) remain on the live target.
      // Failed/cancelled sessions restore only previously saved credentials.
      s_wifiSuspended = false;
      s_savedMode = WIFI_MODE_STA;
      if (connected()) {
        s_wasStaConnected = true;
        setRadioState(RadioState::WifiOwned, "QR finished");
      } else {
        scheduleRestore();
      }
    }
  } else if (command == QrCommand::Join && s_qrActive && id == s_qrId) {
    s_qrCredentials = credentials;
    s_qrJoinMs = requestedMs;
    s_qrJoining = true;
    s_qrNoApRetries = 0;
    s_qrRetryAfterMs = 0;
    bool existing = false;
    for (int i = 0; i < core::secrets::wifiNetworkCount(); ++i) {
      if (strcmp(credentials.ssid, core::secrets::wifiNetworkSSID(i)) == 0) existing = true;
    }
    if (!existing && core::secrets::wifiNetworkCount() >= core::secrets::kMaxWifiNetworks) {
      failQr(QrError::NetworksFull);
    } else if (!credentials.ssid[0] || !setMode(WIFI_MODE_STA)) {
      failQr(QrError::Radio);
    } else if (qrCurrent()) {
      portENTER_CRITICAL(&s_qrMux);
      s_qrDisconnectReason = 0;
      s_qrJoinDisconnectSeq = s_qrDisconnectSeq;
      if (s_qrId == s_qrStatus.id && s_qrCommand == QrCommand::None) {
        s_qrStatus.phase = QrPhase::Connecting;
        s_qrStatus.error = QrError::None;
      }
      portEXIT_CRITICAL(&s_qrMux);
      WiFi.setAutoReconnect(false);
      WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
      applyModemSleepPolicy();
      WiFi.begin(credentials.ssid, credentials.pass);
      LOGD("wifi-join", "id=%lu phase=%u error=%u elapsed=%lu\n",
           (unsigned long)s_qrId, (unsigned)QrPhase::Connecting, (unsigned)QrError::None,
           (unsigned long)(millis() - s_qrJoinMs));
    }
  }

  if (s_qrActive && s_qrJoining && qrCurrent()) {
    portENTER_CRITICAL(&s_qrMux);
    const uint8_t reason = s_qrDisconnectReason;
    const uint32_t disconnectSeq = s_qrDisconnectSeq;
    portEXIT_CRITICAL(&s_qrMux);
    const bool newDisconnect = disconnectSeq != s_qrJoinDisconnectSeq;
    wifi_ap_record_t ap{};
    const bool target = esp_wifi_sta_get_ap_info(&ap) == ESP_OK &&
                        strcmp((const char*)ap.ssid, s_qrCredentials.ssid) == 0;
    const uint32_t nowMs = millis();
    const auto outcome = core::wifi_join::assess(nowMs, s_qrJoinMs, s_qrCredentials.ssid,
                                                target ? (const char*)ap.ssid : nullptr,
                                                connected(), getSTAIP().addr);
    if (outcome == core::wifi_join::Result::TimedOut) {
      failQr(target ? QrError::NoIp :
             (newDisconnect && reason == WIFI_REASON_AUTH_FAIL ? QrError::Authentication : QrError::Timeout));
    } else if (outcome == core::wifi_join::Result::Joined) {
      // Never replace known-good credentials until this exact target has an IP.
      const bool saved = core::secrets::addWifiNetwork(s_qrCredentials.ssid, s_qrCredentials.pass);
      bool keySaved = true;
      if (saved && s_qrCredentials.hasApiKey && s_qrCredentials.apiKey[0]) keySaved = core::secrets::linkAccountIfUnlinked(s_qrCredentials.apiKey);
      if (saved) (void)core::secrets::setLastConnectedWifi(s_qrCredentials.ssid);
      reloadCredentialsFromSecrets();
      s_wasStaConnected = true;
      setRadioState(RadioState::WifiOwned, "QR target has IP");
      publishQr(saved && keySaved ? QrPhase::Joined : QrPhase::Failed,
                saved && keySaved ? QrError::None : QrError::SaveFailed);
      s_qrJoining = false;
      memset(&s_qrCredentials, 0, sizeof(s_qrCredentials));
    } else if (s_qrRetryAfterMs) {
      if ((int32_t)(nowMs - s_qrRetryAfterMs) >= 0) {
        s_qrRetryAfterMs = 0;
        portENTER_CRITICAL(&s_qrMux);
        s_qrDisconnectReason = 0;
        s_qrJoinDisconnectSeq = s_qrDisconnectSeq;
        portEXIT_CRITICAL(&s_qrMux);
        WiFi.begin(s_qrCredentials.ssid, s_qrCredentials.pass);
      }
    } else if (newDisconnect && reason == WIFI_REASON_NO_AP_FOUND) {
      if (s_qrNoApRetries < 2 && (uint32_t)(nowMs - s_qrJoinMs) + 3500u < core::wifi_join::kDeadlineMs) {
        ++s_qrNoApRetries;
        s_qrJoinDisconnectSeq = disconnectSeq;
        WiFi.disconnect(false);
        s_qrRetryAfterMs = nowMs + 400u;
        Serial.printf("[wifi-join] transient NO_AP_FOUND (%u/2); retrying '%s'\n",
                      (unsigned)s_qrNoApRetries, s_qrCredentials.ssid);
      } else {
        failQr(QrError::NetworkNotFound);
      }
    } else if (newDisconnect && reason == WIFI_REASON_AUTH_FAIL) {
      failQr(QrError::Authentication);
    }
  }
  return s_qrActive;
}

static void wifiManagerTask(void*) {
  Serial.println("[wifi-task] boot: init + STA connect");
  init();
  const int n = core::secrets::wifiNetworkCount();
  const char* lastOk = core::secrets::lastConnectedWifi();
  reloadCredentialsFromSecrets();
  if (s_credCount == 0) {
    // Idle STA driver for phone setup (no join until the phone shares a
    // network). Reconcile turns it off if no phone setup claims it.
    WiFi.setAutoReconnect(false);
    logInternalHeap("before idle driver");
    const bool idle = WiFi.mode(WIFI_STA);
    logInternalHeap(idle ? "idle driver up" : "idle driver failed");
    if (idle) { s_mode = WIFI_MODE_STA; s_phoneDriverOwned = true; s_phoneDriverMs = millis(); }
    s_wifiSuspended = false;
    setRadioState(RadioState::OfflineBle, "boot without credentials");
    Serial.printf("[wifi-task] no STA credentials; idle Wi-Fi driver %s for phone setup\n",
                  idle ? "held" : "unavailable");
  } else if (setMode(WIFI_MODE_STA)) {
    setRadioState(RadioState::RestoringWifi, "boot join");
    applyModemSleepPolicy();
    connectNow();
    if (lastOk && lastOk[0])
      Serial.printf("[wifi-task] STA: %d net(s), prefer \"%s\"\n", n, lastOk);
    else
      Serial.printf("[wifi-task] STA: %d net(s)\n", n);
  } else {
    Serial.println("[wifi-task] setMode(STA) failed");
    // Same recovery as a failed restore: join the saved networks (STA, not
    // the AP default) once BLE no longer needs the internal RAM.
    s_savedMode = WIFI_MODE_STA;
    s_wifiSuspended = true;
    setRadioState(RadioState::Suspended, "boot mode failed");
    s_restoreFailed = true;
    s_restoreRetryMs = millis() + kRestoreRetryMs;
  }

  // Give WiFi driver a moment before BLE init — same 80 ms that was in
  // services::tick(), but now it only blocks this Core-0 task, not the UI.
  vTaskDelay(pdMS_TO_TICKS(80));

  // BLE is brought up only while WiFi is down (see reconcileBleWithWifi). At
  // boot we're not yet associated, so this enables BLE for provisioning; it is
  // torn down automatically once WiFi connects to free internal RAM for TLS.
  reconcileBleWithWifi();

  s_taskBooted = true;
  Serial.println("[wifi-task] boot complete");

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(100));
    if (serviceQrSession()) continue;
    servicePhoneScan();
    servicePendingCredentialsChanged();
    servicePendingConnect();
    tickJoinBackoff();
    serviceFailedRestore();
    servicePendingRestore();
    servicePendingReconnect();
  }
}

void startTask() {
  // Permanent BT controller is initialized by boot composition (initPermanent)
  // before startBackgroundTasks() runs.
  hal::tasks::spawn(hal::tasks::Id::WifiMgr, wifiManagerTask);
}

bool taskBooted() {
  return s_taskBooted;
}

}  // namespace wifi
}  // namespace hal
