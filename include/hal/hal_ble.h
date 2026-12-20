#pragma once

#include <stdint.h>
#include <stddef.h>

namespace hal {
namespace ble {

enum class FileWrite : uint8_t { Begin, Data, End };

// BLE task delivers borrowed bytes synchronously; poll runs on the UI task.
// start allocates receiver resources before NimBLE starts. stop runs after
// NimBLE stops, or to roll back a failed start (and must tolerate partial init).
// Existing caller serialization between radio lifecycle and UI polling applies.
struct FileReceiver {
  bool (*start)();
  void (*stop)();
  void (*receive)(FileWrite kind, const uint8_t* bytes, size_t length);
  void (*poll)(uint32_t now);
};
// Configure exactly once during single-threaded boot, before any radio use.
// The receiver and its callbacks must remain valid for the device lifetime.
void configureFileReceiver(const FileReceiver& receiver);

// Permanent BT/NimBLE controller hold (Step 4.2):
// Initializes the BT controller, NimBLE host, and GATT services ONCE during
// boot (while internal DRAM is contiguous and unfragmented) in a suspended
// state (advertising OFF). Never calls NimBLEDevice::deinit() during normal
// runtime, eliminating controller-block fragmentation and BLE-visit reboots.
bool initPermanent(const char* device_name);

// Starts BLE advertising and session resources (notification/file receiver).
// If initPermanent() has already initialized the stack, resumes in-place with
// zero BT controller teardown/re-init or heap churn.
// device_name is the advertised prefix; the HAL appends "-XXXX" (last two BT
// MAC bytes, upper-case hex), e.g. "Kami-1A2B". Also exposes the Kami Link
// service (phone setup) with LE Secure Connections "Just Works" bonding.
bool init(const char* device_name);

// Non-destructive runtime stop: disconnects active peers, stops advertising,
// closes the Kami Link session, and releases session-scoped file/notification
// sync primitives while retaining the BT controller and NimBLE stack intact.
void suspend();

// Backward-compatible alias for suspend() so runtime callers cannot tear down
// or fragment the permanent BT controller block.
void deinit();

// Explicit controller teardown for actual MCU sleep or shipping shutdown ONLY.
// reserveBlock=true (light sleep) immediately reserves the contiguous
// controller block while background tasks are paused so restoreAfterSleep()
// can re-initialize the permanent stack without fragmentation.
// reserveBlock=false (deep sleep / shipping) releases controller cleanly.
void shutdownForSleep(bool reserveBlock);

// True while the BT controller + NimBLE stack are initialized and enabled
// (including when advertising is suspended). Used by hal::wifi to keep modem
// sleep enabled as required by ESP-IDF Wi-Fi/BT coexistence.
bool controllerActive();

// A holder that stopped BLE for its own budget (Kami voice turn) blocks every
// init() until it clears this. Any task; does not stop BLE itself.
void setSuspended(bool suspended);
// True while an owner (e.g. a voice session) holds BLE down on purpose.
bool suspended();

// Legacy reservation helpers retained for light-sleep fallback / diagnostics.
void setReserveWhileStopped(bool reserve);
void reserveControllerBlock();
bool controllerReserved();

bool started();
// millis() when init() was first refused because no contiguous internal block
// of controllerBlockBytes() was free (0 = not deferred, or no init() retry in
// the last 15 s); cleared once BLE starts. services::phone_link uses it for the BLE-first recovery. Any task.
uint32_t memoryDeferredSince();
// Fingerprint (16 hex) of the SET of bonded peers (identity address + type,
// order-independent); false while the stack is down (unknown). Any change of
// peer, not only of count, changes it. Any task; non-blocking (false if busy).
constexpr int kMaxBondFingerprintPeers = 16;
bool bondSetFingerprint(char (&out)[17]);
// Factory reset only: forget every bonded phone (NimBLE bond store). Needs the
// stack up; false when it is down or NimBLE refused.
bool deleteAllBonds();
// The pure part, exposed for host tests: sorts `keys` in place.
void bondSetFingerprintOf(uint8_t (*keys)[7], int count, char (&out)[17]);
// Light sleep keeps the NimBLE host and BT controller initialised (only
// advertising and links stop), so their internal RAM is never released and
// wake needs no new block. Default KAMI_BLE_KEEP_ACROSS_SLEEP (1). Deep sleep
// always deinitialises. Any task; read at the next shutdownForSleep().
void setKeepAcrossSleep(bool keep);
bool keepAcrossSleep();
size_t controllerBlockBytes();
bool clientConnected();
// Phones bonded to Kami (LE SC bond store). -1 when unknown: the stack is not
// initialized (sleep/shutdown) or a radio lifecycle change holds the lock.
// Nonblocking; reads the host's in-RAM bond store. UI task.
int bondCount();
bool advertising();
// Disconnects any active BLE client, deletes all persisted NimBLE bonds so a
// previously paired phone cannot auto-reconnect and block a new phone's pairing
// slot (MAX_CONNECTIONS=1), and resumes advertising if BLE is started.
bool clearBonds();

// Called synchronously on the UI task after releasing the inbox mutex. The
// NUL-terminated payload is borrowed for the call only. A null handler leaves
// the pending message queued; file service still runs. Radio policy is unchanged.
using NotificationHandler = void (*)(const char* json);
void service(uint32_t millis_now, NotificationHandler onNotification);

// ---- Kami Link transport (docs/architecture/phone-link-protocol.md) --------
// One phone session: the connection most recently subscribed to the tx
// characteristic. rx writes from any other connection are ignored. BLE-task
// callbacks copy whole frames (<= kLinkFrameMax) into a bounded PSRAM ring and
// briefly block the host task when it is full (ATT backpressure); framing,
// JSON and policy belong to services::phone_link on the UI task.
constexpr size_t kLinkFrameMax = 514;  // ATT MTU 517 - 3
struct LinkStatus {
  bool connected = false;   // a client is subscribed to tx notifications
  bool encrypted = false;   // that connection is encrypted (bonded LE SC)
  uint16_t mtu = 23;        // negotiated ATT MTU for that connection
  uint32_t epoch = 0;       // changes on every subscribe/disconnect/radio stop
};
// Any task; fields are individually atomic, epoch detects session changes.
LinkStatus linkStatus();
// "Kami-XXXX". Any task; computed from eFuse MAC, stable for the device.
const char* advertisedName();
// UI task. Copies the oldest queued rx frame; returns its length (0 = none).
// *epoch receives the session epoch the frame arrived in; callers drop stale ones.
size_t takeLinkFrame(uint8_t* out, size_t capacity, uint32_t* epoch);
enum class LinkSend : uint8_t { Sent, Busy, Closed };
// UI task, nonblocking. Busy: NimBLE out of buffers or a radio stop is in
// progress — retry the same frame later. Closed: no subscribed phone.
LinkSend sendLink(const uint8_t* frame, size_t length);
// Diagnostics: rx frames dropped after the bounded backpressure wait.
uint32_t linkDroppedFrames();

// ---- Kami Link radio tuning ------------------------------------------------
// When enabled, each new connection asks the central for the 2M PHY (TX and
// RX) and a 251-octet LL data length, and once it subscribes to tx, a 15 ms
// connection interval (min = max = 12 x 1.25 ms, latency 0, 4 s supervision
// timeout). These are requests: the central decides, and may reject or
// re-negotiate them at any time. linkParams() reports what is in effect.
// The compile-time default is KAMI_BLE_LINK_TUNING (1 when undefined). A
// change applies to the next connection; the current one keeps its
// parameters. Any task.
void setLinkTuning(bool enabled);
bool linkTuning();
// Advertising cadence: true (default KAMI_BLE_ADV_QA1931=1) advertises at
// 20 ms for 30 s after each start/wake/disconnect, then 152.5 ms (stepped
// down by service() on the UI task); false keeps NimBLE's default interval.
// Applies at the next advertising start. Any task.
void setAdvertisingPolicy(bool qa1931);
bool advertisingPolicy();
// Last negotiated parameters of the Kami Link session connection (the
// connection most recently subscribed to tx), as reported by the controller.
// Zeroes mean "not reported yet". Any task; fields are read individually, so
// a concurrent update can yield a mix of old and new values.
struct LinkParams {
  uint8_t txPhy = 0, rxPhy = 0;    // 1 = LE 1M, 2 = LE 2M, 3 = LE Coded
  uint16_t interval = 0;           // connection interval, 1.25 ms units
  uint16_t latency = 0;            // peripheral latency, connection events
  uint16_t timeout = 0;            // supervision timeout, 10 ms units
  uint16_t txOctets = 0, rxOctets = 0;  // LL data length (27..251)
  uint16_t mtu = 0;                // ATT MTU
};
LinkParams linkParams();
// Prints linkParams() and the tuning switch as one "[ble-link] params" line.
void logLinkParams(const char* reason);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Development QA only: a Kami Link session carried over USB serial instead of
// the radio, so a desktop simulator can run phone setup against a real Kami.
// While open and the BLE stack is up, linkStatus() reports a connected,
// encrypted session (USB is a physical, trusted connection; BLE outages show
// as disconnects, as a phone sees them) with a 200-byte MTU so frames fit one serial
// command line; inbound frames share the BLE ring and sendLink() prints each
// frame as one "PLINK <base64>" line. UI task only. Never in release builds.
constexpr uint16_t kSerialLinkMtu = 200;
void serialLinkOpen();
void serialLinkClose();
bool serialLinkActive();
// Queues one decoded inbound frame (<= kSerialLinkMtu - 3 bytes).
bool serialLinkPush(const uint8_t* frame, size_t length);
#endif

void prepareForSleep();
void restoreAfterSleep();

}  // namespace ble
}  // namespace hal
