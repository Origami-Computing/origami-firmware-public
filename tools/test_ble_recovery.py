"""Exercise phone_link's BLE-first recovery (actual code): BLE must come back
after a memory deferral, using the boot order once, without ever looping.
"""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
s = (ROOT / 'src/services/phone_link.cpp').read_text()
code = s[s.index('constexpr uint32_t kBleRecoveryDeferMs'):s.index('// Phone setup: resume advertising in-place')]
prelude = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#define BLE_DEVICE_NAME "Kami"
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
std::vector<std::string> ops;
uint32_t deferredSince = 0; bool bleStarted = false, bleSuspended = false, initWorks = false;
bool wifiSuspended = false, hotspot = false, reservationBusy = false;
size_t heap_caps_get_largest_free_block(int) { return 27648; }
void heap_caps_print_heap_info(int) {}
struct { template<class... T> void printf(const char*, T...) {} void flush() {} } Serial;
#define RTC_NOINIT_ATTR
int restarts = 0; bool screenOn = true, agentActive = false;
void esp_restart() { ++restarts; ops.push_back("restart"); }
namespace hal { namespace io { bool backlightReadback() { return screenOn; } } }
namespace services { namespace agent_coordination { bool isSessionActive() { return agentActive; } } }
namespace hal { namespace ble {
uint32_t memoryDeferredSince() { return deferredSince; }
bool started() { return bleStarted; }
bool suspended() { return bleSuspended; }
bool init(const char*) { ops.push_back("ble.init"); if (initWorks) { bleStarted = true; deferredSince = 0; } return bleStarted; }
}}
namespace hal { namespace wifi {
bool taskBooted() { return true; }
bool suspended() { return wifiSuspended; }
void stop() { ops.push_back("wifi.stop"); }
void scheduleRestore() { ops.push_back("wifi.restore"); }
void applyModemSleepPolicy() {}
}}
namespace services { namespace video_hotspot { bool active() { return hotspot; } } }
namespace services { namespace background_network {
struct PeripheralReservation {
  enum class Result { Acquired, PeripheralBusy, AgentBusy, Pending };
  Result acquire(bool, uint32_t) { ops.push_back("reserve"); return reservationBusy ? Result::PeripheralBusy : Result::Acquired; }
  void release() { ops.push_back("release"); }
};
}}
'''
checks = r'''
int count(const char* op) { int n = 0; for (auto& o : ops) n += o == op; return n; }
int main() {
  // Not deferred long enough: nothing.
  deferredSince = 1000; serviceBleRecovery(3999); assert(ops.empty());
  // Hotspot owns the radios: never swap under it.
  hotspot = true; serviceBleRecovery(5000); assert(ops.empty()); hotspot = false;
  // 3 s deferred: boot order once (reserve, Wi-Fi stop, BLE, Wi-Fi restore, release).
  initWorks = true; serviceBleRecovery(4001);
  assert((ops == std::vector<std::string>{"reserve", "wifi.stop", "ble.init", "wifi.restore", "release"}));
  assert(bleStarted);
  ops.clear(); serviceBleRecovery(200000); assert(ops.empty());   // BLE up: done
  // A heap that stays too small: at most 2 swaps per episode, 60 s apart, then never again.
  bleStarted = false; initWorks = false; deferredSince = 300000;
  for (uint32_t t = 300000; t < 300000 + 3600000; t += 500) serviceBleRecovery(t);
  assert(count("wifi.stop") == 2 && count("wifi.restore") == 2 && count("ble.init") == 2);
  // A new episode (BLE deferred again later) gets its own two tries.
  ops.clear(); deferredSince = 5000000;
  for (uint32_t t = 5000000; t < 5000000 + 600000; t += 500) serviceBleRecovery(t);
  assert(count("wifi.stop") == 2);
  // After both swaps: no restart while the screen is on or a turn runs...
  assert(count("restart") == 0);
  ops.clear(); restarts = 0; screenOn = true; deferredSince = 7000000; bleStarted = false; initWorks = false;
  for (uint32_t t = 7000000; t < 7000000 + 600000; t += 500) serviceBleRecovery(t);
  assert(count("wifi.stop") == 2 && restarts == 0);
  screenOn = false; agentActive = true;
  for (uint32_t t = 7600000; t < 7700000; t += 500) serviceBleRecovery(t);
  assert(restarts == 0);
  // ...then exactly one guarded restart once idle with the screen off.
  agentActive = false; serviceBleRecovery(7700000); serviceBleRecovery(7706000);
  assert(restarts == 1);
  screenOn = true; restarts = 0;
  // Busy peripherals: no radio change; that try still counts (no tight retry).
  ops.clear(); deferredSince = 9000000; reservationBusy = true;
  for (uint32_t t = 9000000; t < 9000000 + 600000; t += 500) serviceBleRecovery(t);
  assert(count("wifi.stop") == 0 && count("reserve") == 2);
  puts("PASS BLE recovery: 3 s deferral -> boot order once; capped at 2 swaps per episode 60 s apart; skips hotspot; busy peripherals never swap; last-resort restart only when idle with the screen off");
}
'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / 'test.cpp').write_text(prelude + 'namespace {\n' + code + '\n}\n' + checks)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(p / 'test.cpp'), '-o', str(p / 'check')], check=True)
    subprocess.run([str(p / 'check')], check=True)
