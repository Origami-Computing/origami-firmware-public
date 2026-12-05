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

// device_name is the advertised prefix; the HAL appends "-XXXX" (last two BT
// MAC bytes, upper-case hex), e.g. "Kami-1A2B". Also exposes the Kami Link
// service (phone setup) with LE Secure Connections "Just Works" bonding.
bool init(const char* device_name);
void deinit();

// A holder that stopped BLE for its own internal-RAM budget (Kami voice TLS)
// blocks every init() until it clears this. Any task; does not stop BLE itself.
void setSuspended(bool suspended);
// True while an owner (e.g. a voice session) holds BLE down on purpose.
bool suspended();

// While true (phone setup), deinit() keeps the controller's contiguous 30 KB
// internal block allocated so a later init() cannot be starved by
// fragmentation; init() hands it back. false frees it. Any task.
void setReserveWhileStopped(bool reserve);
// Claims the controller block now (boot, before other internal allocations);
// the next init() uses it. No-op while started. Any task.
void reserveControllerBlock();
// True while that reservation is held (BLE stopped, block claimed). Any task.
bool controllerReserved();

bool started();
bool clientConnected();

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
