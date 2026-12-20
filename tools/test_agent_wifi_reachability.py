"""Joined Wi-Fi that reaches nothing counts as no Wi-Fi for routing (actual agent_transport code).

Two Wi-Fi agent sockets in a row that never open mark Wi-Fi as having no
internet for 60 s (or until it rejoins); a linked phone then carries the agent,
and an opened socket clears the mark.
"""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
s = (ROOT / 'src/services/agent_transport.cpp').read_text()
block = s[s.index('constexpr uint8_t kWifiDeadAttempts'):s.index('static bool sockSendTXT')]
# The mark is fed by every Wi-Fi socket drop and decides the bearer.
assert 'if (!s_socketRelay) noteWifiAttempt(s_wsConnectedSinceMs != 0);' in s
assert '(!wifiUsable() && hal::ble::linkStatus().connected)' in block
assert 'noInternet ? "No internet" : "Agent connection timed out"' in s
code = r'''#include <cassert>
#include <cstdint>
#include <cstdio>
static uint32_t now_ms=1000; static uint32_t millis(){return now_ms;}
struct{void printf(const char*,...){} void println(const char*){}}Serial;
namespace hal{namespace wifi{bool up=true; bool connected(){return up;}}
 namespace ble{struct L{bool connected;}; bool linked=false; L linkStatus(){return {linked};}}}
namespace services{namespace phone_link{bool noUp=false,open=false,capable=false,held=false;
 bool phoneNoUpstream(){return noUp;} bool agentRelayHeld(){return held;} bool agentRelayOpen(){return open;} bool agentRelayCapable(){return capable;}}}
''' + block + r'''
int main(){
 // Healthy Wi-Fi, no phone: Wi-Fi.
 assert(wifiUsable()&&!relayPreferred());
 // One failed open is not enough (a single TLS hiccup).
 noteWifiAttempt(false); assert(wifiUsable());
 // Two in a row: no internet; a linked phone now carries the agent.
 noteWifiAttempt(false); assert(!wifiUsable()&&wifiNoInternet());
 assert(!relayPreferred());
 hal::ble::linked=true; assert(relayPreferred());
 // The phone saying it has no upstream still wins.
 services::phone_link::noUp=true; assert(!relayPreferred()); services::phone_link::noUp=false;
 // A held relay (never opened when asked, or flapping) is not used even with dead Wi-Fi.
 services::phone_link::held=true; assert(!relayPreferred()); services::phone_link::held=false;
 // An opened Wi-Fi socket clears the mark.
 noteWifiAttempt(true); assert(wifiUsable()&&!relayPreferred());
 // The mark expires after 60 s ...
 noteWifiAttempt(false); noteWifiAttempt(false); assert(!wifiUsable());
 now_ms+=60001; assert(wifiUsable());
 // ... and clears when Wi-Fi drops (a rejoin starts fresh).
 noteWifiAttempt(false); noteWifiAttempt(false); assert(!wifiUsable());
 hal::wifi::up=false; assert(!wifiNoInternet()); hal::wifi::up=true;
 noteWifiAttempt(false); assert(wifiUsable());
 // Failures while Wi-Fi is down never set the mark.
 hal::wifi::up=false; noteWifiAttempt(false); noteWifiAttempt(false); hal::wifi::up=true; assert(!s_wifiNoInternetUntil);
 puts("PASS agent Wi-Fi reachability: dead Wi-Fi hands the agent to a linked phone, clears on open/expiry/rejoin");
}
'''
with tempfile.TemporaryDirectory() as d:
    src = Path(d) / 't.cpp'; src.write_text(code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(src), '-o', str(Path(d) / 't')], check=True)
    print(subprocess.run([str(Path(d) / 't')], check=True, capture_output=True, text=True).stdout.strip())
