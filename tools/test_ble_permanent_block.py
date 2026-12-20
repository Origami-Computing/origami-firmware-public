#!/usr/bin/env python3
"""Step 4.2 regression test: Permanent BT/NimBLE Controller Block (0 BLE Reboots).

Verifies both static architecture invariants and compiled C++17 (ASan+UBSan)
state-machine behavior against production src/hal/hal_ble.cpp:
  1. Zero esp_restart() / RTC_NOINIT_ATTR in phone_link.cpp (BLE recovery retries, never reboots).
  2. Zero destructive hal::ble::deinit() calls in hal_wifi.cpp, and Wi-Fi modem
     sleep honors hal::ble::controllerActive().
  3. sdkconfig.defaults keeps CONFIG_BT_CTRL_BLE_MASTER=y (connectable ADV) and
     CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y.
  4. initPermanent() initializes the BT controller ONCE; 20 consecutive
     init()/suspend() cycles succeed even under simulated heap fragmentation
     (largestBlock=4096) with nimbleInits==1, nimbleDeinits==0, and zero leaks.
  5. ServerCB::onDisconnect never restarts advertising while suspended.
  6. shutdownForSleep(true) -> restoreAfterSleep() reserves and hands back the
     contiguous controller block across light sleep; shutdownForSleep(false)
     tears down cleanly for deep sleep / shipping.
"""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature + " {")
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def strip_comments(text: str) -> str:
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.DOTALL)


def check_static_invariants() -> None:
    phone_link = strip_comments((ROOT / "src/services/phone_link.cpp").read_text(encoding="utf-8"))
    # BLE recovery never restarts Kami (no-ble-restart): after both swaps of an
    # episode fail, it starts a fresh episode every kBleRecoveryRetryMs.
    recovery = phone_link[phone_link.index("void serviceBleRecovery("):]
    recovery = recovery[:recovery.index("\n}\n") + 3]
    assert "esp_restart" not in phone_link, "phone_link must never esp_restart()"
    assert "kBleRecoveryAttempts" in recovery and "kBleRecoveryRetryMs" in recovery and "s_bleRecoveryTries = 0" in recovery, \
        "exhausted recovery retries a fresh episode later"
    assert "RTC_NOINIT_ATTR" not in phone_link, "no RTC reboot counters"
    assert "ESP.restart()" in phone_link, "Intentional setup.reset ESP.restart() must remain"

    hal_wifi = strip_comments((ROOT / "src/hal/hal_wifi.cpp").read_text(encoding="utf-8"))
    assert "hal::ble::deinit(" not in hal_wifi, "hal_wifi.cpp must use non-destructive hal::ble::suspend()"
    assert "hal::ble::controllerActive()" in hal_wifi, "applyModemSleepPolicy() must guard on hal::ble::controllerActive()"

    main_menu = strip_comments((ROOT / "src/main_menu.cpp").read_text(encoding="utf-8"))
    idx_ble = main_menu.index("hal::ble::initPermanent(")
    idx_bg = main_menu.index("services::startBackgroundTasks()")
    assert idx_ble < idx_bg, "hal::ble::initPermanent() must run at boot before startBackgroundTasks()"

    sdkconfig = (ROOT / "sdkconfig.defaults").read_text(encoding="utf-8")
    assert re.search(r"^CONFIG_BT_CTRL_BLE_MASTER=y$", sdkconfig, re.MULTILINE), (
        "CONFIG_BT_CTRL_BLE_MASTER=y is required on ESP-IDF 5.4 for connectable BLE advertising"
    )
    assert re.search(r"^CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y$", sdkconfig, re.MULTILINE), (
        "CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y must remain enabled"
    )

    # Sleep radio ordering invariant (US-18 Defect 1): Wi-Fi must stop BEFORE
    # BLE tears down and reserves s_controllerHold; on wake, BLE must restore
    # BEFORE Wi-Fi allocates runtime DRAM pools.
    services_src = strip_comments((ROOT / "src/services.cpp").read_text(encoding="utf-8"))
    darken_fn = extract_function(services_src, "static void darkenForSleep()")
    assert "hal::ble::shutdownForSleep" not in darken_fn, (
        "darkenForSleep() must not shut down BLE before hal::wifi::stop()"
    )
    battery_sleep_fn = extract_function(services_src, "bool doBatterySleep()")
    assert battery_sleep_fn.index("hal::wifi::stop();") < battery_sleep_fn.index("hal::ble::shutdownForSleep(true);"), (
        "doBatterySleep() must call hal::wifi::stop() before hal::ble::shutdownForSleep(true)"
    )
    finish_wake_fn = extract_function(services_src, "static void finishWake(services::background_network::RadioPause* network, bool watchdogParked)")
    assert finish_wake_fn.index("hal::ble::restoreAfterSleep();") < finish_wake_fn.index("hal::wifi::restore();"), (
        "finishWake() must call hal::ble::restoreAfterSleep() before hal::wifi::restore()"
    )
    deep_sleep_fn = extract_function(services_src, "[[noreturn]] static void enterDeepSleep(int64_t wakeEpoch)")
    assert deep_sleep_fn.index("hal::wifi::powerDown();") < deep_sleep_fn.index("hal::ble::shutdownForSleep(false);"), (
        "enterDeepSleep() must call hal::wifi::powerDown() before hal::ble::shutdownForSleep(false)"
    )

    dev_serial = strip_comments((ROOT / "src/tooling/dev_serial_input.cpp").read_text(encoding="utf-8"))
    ls_start = dev_serial.index('strncmp(line, "time lightsleep-test ", 21)')
    ls_end = dev_serial.index('strncmp(line, "time sleep-ppm ", 15)', ls_start)
    ls_block = dev_serial[ls_start:ls_end]
    assert "services::background_network::RadioPause" in ls_block, (
        "time lightsleep-test must acquire RadioPause before stopping Wi-Fi"
    )
    assert "services::sys_hw::pauseForSleep();" in ls_block, (
        "time lightsleep-test must pause sys_hw_task before esp_light_sleep_start()"
    )
    assert ls_block.index("hal::wifi::stop();") < ls_block.index("hal::ble::shutdownForSleep(true);"), (
        "time lightsleep-test must call hal::wifi::stop() before hal::ble::shutdownForSleep(true)"
    )
    assert ls_block.index("hal::ble::restoreAfterSleep();") < ls_block.index("hal::wifi::restore();"), (
        "time lightsleep-test must call hal::ble::restoreAfterSleep() before hal::wifi::restore()"
    )


def run_state_machine_test() -> None:
    source = (ROOT / "src/hal/hal_ble.cpp").read_text(encoding="utf-8")
    transfer = (ROOT / "src/services/ble_files.cpp").read_text(encoding="utf-8")

    defines = source[source.index("#define BLE_SVC_NOTIFY_UUID") : source.index("namespace hal")]
    state = source[source.index("NimBLEServer* s_server") : source.index("// ---- BLE callbacks")]
    state += transfer[transfer.index("enum class FileState") : transfer.index("bool start()")]
    server_cb = source[source.index("class ServerCB") : source.index("class NotifyWriteCB")]
    callbacks = source[source.index("static ServerCB s_serverCallbacks;") : source.index("// ---- main-loop processing")]
    helpers = (
        extract_function(transfer, "bool start()")
        + extract_function(transfer, "void stop()")
        + extract_function(source, "void releaseSessionResources()")
    )
    reserve = source[
        source.index("static constexpr size_t kControllerBlock") : source.index("bool initPermanent(const char* device_name) {")
    ]
    lifecycle = "".join(
        extract_function(source, sig)
        for sig in (
            "void configureFileReceiver(const FileReceiver& receiver)",
            "bool initPermanent(const char* device_name)",
            "bool init(const char* device_name)",
            "void suspend()",
            "void deinit()",
            "void shutdownForSleep(bool reserveBlock)",
            "bool controllerActive()",
            "void restoreAfterSleep()",
        )
    )
    receiver_table = transfer[transfer.index("const hal::ble::FileReceiver receiver") : transfer.index("} }  // namespace")]

    prelude = r'''
#include <cstdint>
static uint32_t g_fakeMillis=0; static inline uint32_t millis(){return g_fakeMillis;}

#include "hal/hal_ble.h"
using hal::ble::FileWrite; using hal::ble::FileReceiver;
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#define BLE_DEVICE_NAME "Kami"
using SemaphoreHandle_t = int*;
using QueueHandle_t = int*;
using TickType_t = unsigned;
constexpr TickType_t portMAX_DELAY = ~0u;
constexpr int MALLOC_CAP_INTERNAL = 1, MALLOC_CAP_8BIT = 2;

int nextHandle = 0;
std::set<int> live;
int* allocObj() { int* h = new int(++nextHandle); live.insert(*h); return h; }
int* xSemaphoreCreateMutex() { return allocObj(); }
int* xQueueCreate(unsigned, unsigned) { return allocObj(); }
void vQueueDelete(int* p) { assert(p && live.erase(*p) == 1); delete p; }
void vSemaphoreDelete(int* p) { assert(p && live.erase(*p) == 1); delete p; }
inline void vTaskDelay(unsigned) {}
inline unsigned pdMS_TO_TICKS(unsigned ms) { return ms; }

struct File { bool open = false; explicit operator bool() const { return open; } void close() { open = false; } };
namespace hal { namespace bus { void lockSpi() {} void unlockSpi() {} } }
struct Logger { void println(const char*) {} template<class... T> void printf(const char*, T...) {} } Serial;

struct NimBLEConnInfo { uint16_t getConnHandle() const { return 1; } uint16_t getMTU() const { return 517; } bool isEncrypted() const { return true; } };
struct NimBLEServer;
struct NimBLEServerCallbacks {
  virtual ~NimBLEServerCallbacks() = default;
  virtual void onConnect(NimBLEServer*, NimBLEConnInfo&) {}
  virtual void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int) {}
  virtual void onMTUChange(uint16_t, NimBLEConnInfo&) {}
  virtual void onAuthenticationComplete(NimBLEConnInfo&) {}
  virtual void onConnParamsUpdate(NimBLEConnInfo&) {}
  virtual void onPhyUpdate(NimBLEConnInfo&, uint8_t, uint8_t) {}
};
struct NotifyWriteCB {};
struct FileWriteCB { explicit FileWriteCB(FileWrite) {} };
struct NimBLECharacteristic { template<class T> void setCallbacks(T*) {} };
struct NimBLEService { NimBLECharacteristic* createCharacteristic(const char*, int) { static NimBLECharacteristic c; return &c; } };
int serverDisconnects = 0;
std::vector<uint16_t> activePeers;
struct NimBLEServer {
  void setCallbacks(NimBLEServerCallbacks*, bool) {}
  NimBLEService* createService(const char*) { static NimBLEService s; return &s; }
  void start() {}
  std::vector<uint16_t> getPeerDevices() const { return activePeers; }
  void disconnect(uint16_t) const { ++serverDisconnects; activePeers.clear(); }
  uint8_t getConnectedCount() const { return (uint8_t)activePeers.size(); }
};
int advStarts = 0, advStops = 0, nimbleInits = 0, nimbleDeinits = 0;
struct NimBLEAdvertising {
  void start() { ++advStarts; }
  void stop() { ++advStops; }
};
unsigned largestBlock = 0x10000;
unsigned deinitFreedLargestBlock = 0x10000;
int failedAllocs = 0;
size_t lastHoldSize = 0;
struct NimBLEDevice {
  static bool init(const char*) { ++nimbleInits; return true; }
  static void setMTU(int) {}
  static NimBLEServer* createServer() { static NimBLEServer s; return &s; }
  static NimBLEAdvertising* getAdvertising() { static NimBLEAdvertising a; return &a; }
  static void deinit(bool release) { assert(release); ++nimbleDeinits; largestBlock = deinitFreedLargestBlock; }
};
namespace NIMBLE_PROPERTY { constexpr int WRITE = 1, WRITE_NR = 2; }
struct LifecycleGuard { bool held = true; explicit LifecycleGuard(TickType_t) {} };

int holds = 0;
std::set<void*> holdPtrs;
void* heap_caps_malloc(size_t n, int) {
  if (n > largestBlock) { ++failedAllocs; return nullptr; }
  char* p = new char[n];
  if (n >= 0x7800) { ++holds; holdPtrs.insert(p); lastHoldSize = n; }
  return p;
}
void heap_caps_free(void* p) {
  if (!p) return;
  if (holdPtrs.erase(p)) { --holds; largestBlock = 0x10000; }
  delete[] static_cast<char*>(p);
}
unsigned heap_caps_get_free_size(int) { return largestBlock; }
unsigned heap_caps_get_largest_free_block(int) { return largestBlock; }

std::atomic<bool> s_suspended{false};
char s_name[24] = "Kami-TEST";
constexpr int kLinkMtu = 517;
NimBLECharacteristic* s_linkTxChar = nullptr;
bool ensureLinkStorage() { return true; }
const char* linkName(const char*) { return s_name; }
void configureSecurity() {}
void observeLinkParameters() {}
void startAdvertising(const char*) { ++advStarts; }
void createLinkService(NimBLEServer*) {}
void enableLink() {}
void advertise(NimBLEService*) { ++advStarts; }
void closeLink() {}
void linkConnectionClosed(uint16_t) {}
void linkMtuChanged(uint16_t, uint16_t) {}
void linkAuthenticated(uint16_t, bool) {}
void linkConnected(const NimBLEConnInfo&) {}
void linkConnParamsChanged(const NimBLEConnInfo&) {}
void linkPhyChanged(uint8_t, uint8_t) {}
'''

    checks = r'''
void receive(FileWrite, const uint8_t*, size_t) {}
void processFileTransfer(uint32_t) {}
''' + receiver_table + r'''
int main() {
  ::configureFileReceiver(receiver);

  // 1. Boot-time permanent BT controller init: controller ready, advertising OFF.
  assert(initPermanent("Kami"));
  assert(controllerActive() && !s_started);
  assert(nimbleInits == 1 && nimbleDeinits == 0 && advStarts == 0);

  // 2. Simulate heavy post-boot heap fragmentation (largest internal block = 4 KiB).
  //    20 consecutive BLE visit start/stop cycles must succeed with ZERO controller
  //    teardown/re-init and ZERO leaked sync primitives!
  largestBlock = 4096;
  for (int cycle = 0; cycle < 20; ++cycle) {
    assert(init("Kami"));
    assert(s_started && controllerActive());
    assert(live.size() == 3);
    // Active peer is cleanly disconnected during suspend().
    activePeers = {1};
    suspend();
    assert(!s_started && controllerActive());
    assert(live.empty());
  }
  assert(nimbleInits == 1 && nimbleDeinits == 0);
  assert(advStarts == 20 && advStops == 20 && serverDisconnects == 20);

  // 3. ServerCB::onDisconnect must NOT restart advertising while suspended.
  NimBLEConnInfo info;
  const int advBefore = advStarts;
  static_cast<NimBLEServerCallbacks&>(s_serverCallbacks).onDisconnect(s_server, info, 0);
  assert(advStarts == advBefore);

  //    While active, onDisconnect DOES restart advertising.
  assert(init("Kami"));
  const int advWhileActive = advStarts;
  static_cast<NimBLEServerCallbacks&>(s_serverCallbacks).onDisconnect(s_server, info, 0);
  assert(advStarts == advWhileActive + 1);

  // 4. Light sleep: shutdownForSleep(true) tears down controller and reserves
  //    the contiguous hold block; restoreAfterSleep() hands it back and resumes
  //    advertising because BLE was active before sleep.
  // 3b. Default (invariant 8): light sleep keeps the NimBLE host and the BT
  //     controller (and their RAM); a fragmented heap at wake does not matter.
  {
    const size_t before = largestBlock;
    shutdownForSleep(true);
    assert(controllerActive() && !s_started && nimbleDeinits == 0 && holds == 0);
    largestBlock = 4096;
    restoreAfterSleep();
    assert(controllerActive() && s_started && nimbleInits == 1 && holds == 0);
    largestBlock = before;
  }
  // Legacy path (keep off), still used by 'power ble-keep off':
  s_keepAcrossSleep.store(false);
  deinitFreedLargestBlock = 0x10000;
  failedAllocs = 0;
  shutdownForSleep(true);
  assert(!controllerActive() && !s_started && nimbleDeinits == 1 && holds == 1 && live.empty());
  assert(lastHoldSize == kControllerHold && failedAllocs == 0);
  largestBlock = 4096;  // heap fragmented while asleep; hold release restores 0x10000
  restoreAfterSleep();
  assert(controllerActive() && s_started && nimbleInits == 2 && holds == 0 && live.size() == 3);

  // 4b. Early-boot light sleep where largest internal block after controller
  //     teardown is between kControllerBlock (30,976 B) and kControllerHold
  //     (34,816 B): must allocate kControllerBlock cleanly with ZERO failed
  //     malloc probes (no spurious [heap-fail] noise).
  deinitFreedLargestBlock = 32768;
  failedAllocs = 0;
  lastHoldSize = 0;
  shutdownForSleep(true);
  assert(!controllerActive() && !s_started && nimbleDeinits == 2 && holds == 1 && live.empty());
  assert(lastHoldSize == kControllerBlock && failedAllocs == 0);
  restoreAfterSleep();
  assert(controllerActive() && s_started && nimbleInits == 3 && holds == 0 && live.size() == 3);

  // 4c. Extreme fragmentation (< kControllerBlock): must skip both probes with
  //     zero failed mallocs and leave holds == 0.
  deinitFreedLargestBlock = 16384;
  failedAllocs = 0;
  shutdownForSleep(true);
  assert(!controllerActive() && !s_started && nimbleDeinits == 3 && holds == 0 && live.empty());
  assert(failedAllocs == 0);
  largestBlock = 0x10000;
  restoreAfterSleep();
  assert(controllerActive() && s_started && nimbleInits == 4 && holds == 0 && live.size() == 3);

  // 5. Deep sleep / shipping: shutdownForSleep(false) tears down without holding.
  shutdownForSleep(false);
  assert(!controllerActive() && !s_started && nimbleDeinits == 4 && holds == 0 && live.empty());

  puts("PASS permanent BT/NimBLE controller block: 0 BLE reboots, 20 fragmented cycles, sleep handoff");
  return 0;
}
'''

    with tempfile.TemporaryDirectory(prefix="kami-ble-perm-") as directory:
        path = Path(directory)
        cpp = path / "check.cpp"
        binary = path / "check"
        cpp.write_text(prelude + defines + state + server_cb + callbacks + helpers + reserve + lifecycle + checks, encoding="utf-8")
        subprocess.run(
            [
                "c++",
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                f"-I{ROOT / 'include'}",
                str(cpp),
                "-o",
                str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


def main() -> int:
    check_static_invariants()
    run_state_machine_test()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
