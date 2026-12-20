"""Verify native IDF 5.4 TLS configuration/error handling in agent_transport.cpp and zero --wrap hacks."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def slice_between(text, start_marker, end_marker):
    start = text.index(start_marker)
    end = text.index(end_marker, start)
    return text[start:end]


def main():
    # Step 4.1 retired the --wrap=mbedtls_ssl_read/write shim in favor of native IDF 5.4 TLS.
    assert not (ROOT / 'src/services/agent_tls_io.cpp').exists(), (
        'retired agent_tls_io.cpp --wrap shim should not exist'
    )
    pio_ini = (ROOT / 'platformio.ini').read_text()
    wraps = re.findall(r'-Wl,--wrap=[^\s]+|--wrap=[^\s]+', pio_ini)
    assert len(wraps) == 0, f'expected WRAP_COUNT==0 in platformio.ini, found {wraps}'

    transport = (ROOT / 'src/services/agent_transport.cpp').read_text()
    rewind_and_drop = slice_between(
        transport,
        'bool rewindRingForResendLocked() {',
        'void finishSession(',
    )
    socket_and_config = slice_between(
        transport,
        'void socketEvent(WStype_t type, uint8_t* payload, size_t length) {',
        'void pumpAudio() {',
    )

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / 'main.cpp').write_text(r'''
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct LogEntry { std::string level, tag, msg; };
std::vector<LogEntry> logs;
void pushLog(const char* lvl, const char* tag, const char* msg) {
    logs.push_back({lvl, tag, msg ? msg : ""});
}
template<class First, class... Rest> void pushLog(const char* lvl, const char* tag, const char* fmt, First first, Rest... rest) {
    char buf[256];
    snprintf(buf, sizeof(buf), fmt, first, rest...);
    logs.push_back({lvl, tag, buf});
}
#define LOGW(tag, ...) pushLog("W", tag, __VA_ARGS__)
#define LOGD(tag, ...) pushLog("D", tag, __VA_ARGS__)
struct SerialStub { template<class... A> void printf(const char*, A...) {} } Serial;

using portMUX_TYPE = int;
static portMUX_TYPE s_audioMux = 0;
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
size_t heap_caps_get_free_size(int cap) { return cap == MALLOC_CAP_INTERNAL ? 90000 : 7000000; }
size_t heap_caps_get_largest_free_block(int) { return 48000; }
uint32_t g_now = 1234;
uint32_t millis() { return g_now; }

enum WStype_t { WStype_CONNECTED, WStype_DISCONNECTED, WStype_TEXT, WStype_ERROR };

namespace services {
namespace agent_coordination {
bool g_sessionActive = false;
bool isSessionActive() { return g_sessionActive; }
}
namespace agent_delivery {
int disconnects = 0;
void disconnected() { ++disconnects; }
}
namespace tls {
const uint8_t kBundle[3] = {1, 2, 3};
const uint8_t* rootBundle() { return kBundle; }
size_t rootBundleSize() { return sizeof(kBundle); }
}
}
namespace core {
namespace device_agent_text {
int disconnects = 0;
void disconnected() { ++disconnects; }
}
namespace secrets {
struct BackendConfig { const char* url; };
BackendConfig g_cfg{"wss://agent.example.com/ws"};
BackendConfig backendConfig() { return g_cfg; }
}
namespace device {
const char* id() { return "dev-test"; }
}
}
namespace hal { namespace wifi {
bool g_connected = true;
int g_rssi = -55;
bool connected() { return g_connected; }
int rssi() { return g_rssi; }
void logCoexHeap(const char*) {}
}}

using EventFn = void (*)(WStype_t, uint8_t*, size_t);
struct WebSocketsClientStub {
    EventFn cb = nullptr;
    std::string headers;
    int reconnectMs = 0;
    int hbPing = 0, hbPong = 0, hbMiss = 0;
    bool usedSsl = false;
    bool usedPlain = false;
    std::string host, path;
    uint16_t port = 0;
    const uint8_t* bundle = nullptr;
    size_t bundleSize = 0;
    void onEvent(EventFn fn) { cb = fn; }
    void setExtraHeaders(const char* h) { headers = h ? h : ""; }
    void setReconnectInterval(int ms) { reconnectMs = ms; }
    void enableHeartbeat(int p, int o, int m) { hbPing = p; hbPong = o; hbMiss = m; }
    void beginSslWithBundle(const char* h, uint16_t pt, const char* pa, const uint8_t* b, size_t bs) {
        usedSsl = true; usedPlain = false; host = h; port = pt; path = pa; bundle = b; bundleSize = bs;
    }
    void begin(const char* h, uint16_t pt, const char* pa) {
        usedPlain = true; usedSsl = false; host = h; port = pt; path = pa; bundle = nullptr; bundleSize = 0;
    }
} s_socket;

// Relay / durable-turn fakes (agent_transport relay port): Wi-Fi socket only.
static char s_turnId[37]={};
static bool s_turnDurable=false,s_resumePending=false,s_serverTurnResume=false,s_socketRelay=false;
static uint32_t s_lastTurnEventId=0; static uint16_t s_relayAudioSeq=0;
struct RelayEncoderFake{}; static RelayEncoderFake s_relayEncoder;
static void newTurnId(char out[37]){ snprintf(out,37,"test-turn"); }
static bool relayPreferred(){ return false; }
struct RelaySocketFake{ void begin(){} }; static RelaySocketFake s_relaySocket;
#define sockSendTXT(t) s_socket.sendTXT(t)
#define sockSendBIN(p,n) s_socket.sendBIN(p,n,true)
#define sockDisconnect() s_socket.disconnect()
#define sockLoop() s_socket.loop()
template<class D> bool turnMatches(const D& doc,uint32_t epoch){ return doc["turnId"].template is<uint32_t>() && doc["turnId"].template as<uint32_t>()==epoch; }

bool s_socketConnected = false, s_serverReady = false, s_listening = false;
bool s_startSent = false, s_commitSent = false, s_replyReceived = false;
bool s_transportLost = false, s_helloPending = false, s_streamOverflow = false;
bool s_audioAttached = true, s_wsSecure = true;
std::atomic<bool> s_continuous{false};
uint32_t s_wsConnectedSinceMs = 0, s_upgradeWindowUntilMs = 0;
// Wi-Fi reachability (tested in test_agent_wifi_reachability): record each Wi-Fi drop.
static int wifiAttempts=0, wifiOpened=0;
static void noteWifiAttempt(bool opened){ ++wifiAttempts; if(opened) ++wifiOpened; }
uint32_t s_ringRead = 0, s_ringWrite = 0, s_ringUsed = 0, s_sentSamples = 0;
uint32_t g_cap = 16000;
uint32_t capacity() { return g_cap; }
char s_wsHost[160] = "agent.example.com", s_wsPath[224] = "/ws", s_wsHeaders[256] = "X-Api-Key: k";
uint16_t s_wsPort = 443;
bool g_parseOk = true;
bool parseBackendUrl(const core::secrets::BackendConfig& c) {
    if (!g_parseOk) return false;
    s_wsSecure = strncmp(c.url, "wss://", 6) == 0;
    s_wsPort = s_wsSecure ? 443 : 80;
    return true;
}
namespace agent_delivery = services::agent_delivery;
int textFrames = 0;
void handleSocketText(uint8_t*, size_t) { ++textFrames; }

''' + rewind_and_drop + '\n' + socket_and_config + r'''

int main() {
    // 1. WSS uses native IDF 5.4 root bundle (no --wrap mbedtls hacks).
    configureSocket(false);
    assert(s_socket.usedSsl && !s_socket.usedPlain);
    assert(s_socket.bundle == services::tls::rootBundle() && s_socket.bundleSize == services::tls::rootBundleSize());
    assert(s_socket.hbPing == 8000 && s_socket.hbPong == 3000 && s_socket.hbMiss == 2);
    assert(s_socket.reconnectMs == 1200);
    assert(s_socket.cb == socketEvent);

    // WS plain path uses begin() without SSL bundle.
    core::secrets::g_cfg.url = "ws://local.test/ws";
    configureSocket(false);
    assert(s_socket.usedPlain && !s_socket.usedSsl && s_socket.bundle == nullptr);

    // 2. WStype_ERROR logs protocol diagnostic without flagging active session lost.
    logs.clear();
    services::agent_coordination::g_sessionActive = true;
    s_socketConnected = true;
    s_transportLost = false;
    socketEvent(WStype_ERROR, nullptr, 0);
    assert(!s_transportLost);
    assert(logs.size() == 1 && logs[0].level == "D" && logs[0].tag == "agent" && logs[0].msg == "WS protocol error");

    // 3. Pre-commit TLS disconnect with un-overflowed ring rewinds cleanly for resend.
    logs.clear();
    s_sentSamples = 3200; s_ringRead = 3200; s_ringUsed = 800;
    s_streamOverflow = false; s_commitSent = false; s_replyReceived = false; s_continuous.store(false);
    s_helloPending = true; s_upgradeWindowUntilMs = 9999;
    const char* longReason = "tls_handshake_timeout_reason_exceeding_forty_bytes_payload";
    socketEvent(WStype_DISCONNECTED, (uint8_t*)longReason, strlen(longReason));
    assert(!s_socketConnected && !s_helloPending && s_upgradeWindowUntilMs == 0);
    assert(!s_transportLost);
    assert(s_ringRead == 0 && s_sentSamples == 0 && s_ringUsed == 4000);
    assert(services::agent_delivery::disconnects == 1);
    assert(core::device_agent_text::disconnects >= 1);
    assert(logs.size() == 2 && logs[0].level == "W" && logs[0].tag == "agent");
    // Reason is bounded to 40 chars so telemetry records never truncate PSRAM/WiFi fields.
    assert(logs[0].msg.find("wifi=1 rssi=-55") != std::string::npos);
    assert(logs[0].msg.find("bytes_payload") == std::string::npos);

    // 4. Post-commit TLS disconnect marks session fatally lost.
    s_commitSent = true; s_transportLost = false;
    { const int before=wifiAttempts; socketEvent(WStype_DISCONNECTED, (uint8_t*)"tls_eof", 7); assert(wifiAttempts==before+1); }
    assert(s_transportLost && !s_commitSent);

    // 5. Overflowed ring disconnect marks session fatally lost.
    s_commitSent = false; s_streamOverflow = true; s_transportLost = false;
    socketEvent(WStype_DISCONNECTED, (uint8_t*)"tls_reset", 9);
    assert(s_transportLost);

    // 6. Continuous mode disconnect marks session fatally lost.
    s_streamOverflow = false; s_continuous.store(true); s_transportLost = false;
    socketEvent(WStype_DISCONNECTED, (uint8_t*)"tls_close", 9);
    assert(s_transportLost);

    puts("PASS native IDF 5.4 TLS bundle setup, WStype_ERROR logging, drop rewind/fatal recovery and WRAP_COUNT==0");
}
''')
        subprocess.run(['c++', '-std=c++11', '-fsanitize=address,undefined',
                        str(root / 'main.cpp'), '-o', str(root / 'test')], check=True)
        subprocess.run([str(root / 'test')], check=True)


if __name__ == '__main__':
    main()
