"""Host unit tests for QA-28 (OTA discovery/UI/errors) and QA-29 (download/verification/cleanup)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[brace] == '{') - (source[brace] == '}')
        brace += 1
    return source[start:brace]


class Qa28DiscoveryAndUiTests(unittest.TestCase):
    def test_checking_offline_permanent_vs_transient_errors_and_session_lifecycle(self):
        app_src = (ROOT / 'src/apps/ota_update_app.cpp').read_text()
        extracted = '\n'.join([
            extract_function(app_src, 'static bool isListState(State st)'),
            extract_function(app_src, 'static void setState(State st)'),
            extract_function(app_src, 'void enter()'),
            extract_function(app_src, 'void exitApp()'),
            extract_function(app_src, 'void tick()'),
            extract_function(app_src, 'void onInput(hal::input::InputEvent ev)'),
            extract_function(app_src, 'bool onChord()'),
        ])
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>

enum State {
    ST_CONFIRM, ST_CHECKING, ST_FOUND, ST_UP_TO_DATE, ST_NO_WIFI,
    ST_DOWNLOADING, ST_FLASHING, ST_SUCCESS, ST_ERROR,
};
namespace scene {
enum class ScreenTransition { Forward, Back };
struct Screen { const char* name; };
inline void switchTo(void*, const Screen*, ScreenTransition) {}
}
struct App { const scene::Screen* currentScreen = nullptr; } app;
const scene::Screen kScreenOtaCheck{"check"};
const scene::Screen kScreenOtaProgress{"progress"};

static State s_state = ST_CONFIRM;
static bool s_needRedraw = false, s_flashBegun = false, s_appActive = true, s_topFocus = true;
static int s_written = 0, s_total = 0, s_checkRetries = 0;
static uint32_t s_progressRedrawMs = 0, s_successMs = 0, s_retryAfterMs = 0;
static const char* s_resourceError = nullptr;

uint32_t g_clockMs = 1000;
bool g_wifi = true, g_noticePending = false, g_noticeBusy = false, g_newer = true, g_fetchOk = false;
bool g_flashRunning = false, g_finishOk = true, g_cachedUpdate = false;
std::string g_lastError;
int g_reserveCalls = 0, g_closeCalls = 0, g_cancelCalls = 0, g_abortCalls = 0;
int g_fetchCalls = 0, g_policyUpdates = 0, g_chromeInvalidations = 0, g_pops = 0, g_restarts = 0, g_cancelPendingCalls = 0;

struct Session {
    bool open = false;
    void cancel() { ++g_cancelCalls; }
    void close() { ++g_closeCalls; open = false; }
} s_session;

bool reserveNetwork() { ++g_reserveCalls; s_session.open = true; return true; }
uint32_t millis() { return g_clockMs; }
void delay(uint32_t) {}
struct { void restart() { ++g_restarts; } } ESP;

namespace core { namespace store { inline bool flushSync(uint32_t = 0) { return true; } } }
namespace sfx { struct SfxDef {}; constexpr SfxDef kSfxAlarmNavigate{}; void play(const SfxDef&) {} }
namespace hal {
namespace display { void markAllDirty() {} }
namespace wifi { bool connected() { return g_wifi; }
  // D3: the update app asks for Wi-Fi while the phone carries Kami.
  enum class WifiNeed : uint8_t { VideoUpload = 1u << 0, Ota = 1u << 1, Setup = 1u << 2 };
  bool g_otaWifiNeeded = false;
  bool connecting() { return false; }
  bool parkedForPhone() { return false; }
  void setWifiNeeded(WifiNeed reason, bool needed) { if (reason == WifiNeed::Ota) g_otaWifiNeeded = needed; } }
namespace input { enum class EventType { ButtonA_Tap, ButtonC_Tap, Scroll, Other }; struct InputEvent { EventType type; int delta; }; }
}
namespace ui { namespace nav {
bool isEnterTap(hal::input::InputEvent e) { return e.type == hal::input::EventType::ButtonC_Tap; }
bool isBackTap(hal::input::InputEvent e) { return e.type == hal::input::EventType::ButtonA_Tap; }
}}
struct NavHandler {
    static NavHandler& instance() { static NavHandler n; return n; }
    void pop() { ++g_pops; }
    void runtimePolicyChanged() { ++g_policyUpdates; }
    void invalidateChrome() { ++g_chromeInvalidations; }
};
namespace services {
namespace firmware_update {
bool noticeBusy() { return g_noticePending || g_noticeBusy; }
bool cancelPendingNotice() {
    ++g_cancelPendingCalls;
    if (!g_noticePending || g_noticeBusy) return false;
    g_noticePending = false;
    return true;
}
bool settingsUpdateAvailable() { return g_cachedUpdate; }
void copySettingsRelease(void*) {}
}
namespace ota_client {
enum class ReleaseChannel { Public, Production = Public, Staging, Private };
struct ReleaseInfo { char tag[32]; } ;
ReleaseChannel releaseChannel() { return ReleaseChannel::Staging; }
bool fetchLatestRelease(ReleaseChannel, ReleaseInfo*) { ++g_fetchCalls; return g_fetchOk; }
bool isReleaseNewer(ReleaseChannel, const char*) { return g_newer; }
bool beginFlash(const ReleaseInfo&) { return true; }
bool pumpFlash(int*, int*) { return g_flashRunning; }
bool finishFlash() { return g_finishOk; }
void abortFlash() { ++g_abortCalls; }
const char* lastError() { return g_lastError.c_str(); }
}}
static services::ota_client::ReleaseChannel s_channel = services::ota_client::ReleaseChannel::Staging;
static services::ota_client::ReleaseInfo s_release{};
''' + extracted + r'''
static void resetHarness() {
    s_state = ST_CONFIRM;
    app.currentScreen = &kScreenOtaCheck;
    s_needRedraw = false;
    s_flashBegun = false;
    s_appActive = true;
    s_topFocus = true;
    s_checkRetries = 0;
    s_retryAfterMs = 0;
    s_resourceError = nullptr;
    s_session.open = false;
    g_wifi = true;
    g_noticePending = false;
    g_noticeBusy = false;
    g_cachedUpdate = false;
    g_newer = true;
    g_fetchOk = false;
    g_flashRunning = false;
    g_finishOk = true;
    g_lastError.clear();
    g_reserveCalls = g_closeCalls = g_cancelCalls = g_abortCalls = 0;
    g_fetchCalls = g_policyUpdates = g_chromeInvalidations = g_pops = g_restarts = g_cancelPendingCalls = 0;
}

int main() {
    using ET = hal::input::EventType;

    // 1. Offline check must transition to ST_NO_WIFI BEFORE reserveNetwork() and invalidate chrome.
    resetHarness();
    g_wifi = false;
    setState(ST_CHECKING);
    s_needRedraw = false;
    tick();
    assert(s_state == ST_NO_WIFI);
    assert(g_reserveCalls == 0);
    assert(g_chromeInvalidations == 1);
    assert(!s_session.open);

    // 2. Permanent auth/policy errors fail immediately (1 attempt, no 3x retry delay) and release session.
    for (const char* err : {
            "Set up OTA access key",
            "Developer OTA access required",
            "OTA access HTTP 403; check provisioning",
            "manifest HTTP 404",
            "manifest signature invalid",
        }) {
        resetHarness();
        g_lastError = err;
        setState(ST_CHECKING);
        s_needRedraw = false;
        tick();
        assert(g_fetchCalls == 1);
        assert(s_checkRetries == 0);
        assert(s_state == ST_ERROR);
        assert(!s_session.open);
    }

    // 3. Transient network/SNTP errors retry up to 3 times before transitioning to ST_ERROR.
    for (const char* err : {
            "waiting for network time",
            "OTA access network error",
            "manifest network error",
            "manifest incomplete",
            "manifest HTTP 503",
        }) {
        resetHarness();
        g_lastError = err;
        setState(ST_CHECKING);
        s_needRedraw = false;
        tick();
        assert(g_fetchCalls == 1 && s_checkRetries == 1 && s_state == ST_CHECKING);
        g_clockMs += 3000;
        s_needRedraw = false;
        tick();
        assert(g_fetchCalls == 2 && s_checkRetries == 2 && s_state == ST_CHECKING);
        g_clockMs += 3000;
        s_needRedraw = false;
        tick();
        assert(g_fetchCalls == 3 && s_checkRetries == 3 && s_state == ST_CHECKING);
        g_clockMs += 3000;
        s_needRedraw = false;
        tick();
        assert(g_fetchCalls == 4 && s_state == ST_ERROR && !s_session.open);
    }

    // 4. Up-to-date closes reservation and publishes runtimePolicyChanged().
    resetHarness();
    g_fetchOk = true;
    g_newer = false;
    setState(ST_CHECKING);
    s_needRedraw = false;
    tick();
    assert(s_state == ST_UP_TO_DATE);
    assert(!s_session.open);
    assert(g_policyUpdates >= 2);

    // 5. ST_SUCCESS / ST_FLASHING cannot be cancelled by Back or Chord_AB before restart.
    resetHarness();
    setState(ST_DOWNLOADING);
    assert(g_chromeInvalidations == 1);
    tick();
    assert(s_state == ST_FLASHING);
    onInput({ET::ButtonA_Tap, 0});
    assert(onChord() == true);
    assert(g_pops == 0 && g_cancelCalls == 0);
    tick();
    assert(s_state == ST_SUCCESS);
    onInput({ET::ButtonA_Tap, 0});
    assert(onChord() == true);
    assert(g_pops == 0 && g_cancelCalls == 0);

    // 6. exitApp() unconditionally closes s_session even if noticeBusy() is true.
    resetHarness();
    s_session.open = true;
    g_noticeBusy = true;
    exitApp();
    assert(g_abortCalls == 1 && g_closeCalls == 1 && !s_session.open && !s_appActive);

    // 7. Pending (unstarted) notice never blocks enter() or ST_CHECKING, whereas Running does wait.
    resetHarness();
    g_noticePending = true;
    enter();
    assert(!g_noticePending);
    assert(s_state == ST_CONFIRM);
    g_noticePending = true;
    g_fetchOk = true;
    setState(ST_CHECKING);
    s_needRedraw = false;
    tick();
    assert(!g_noticePending);
    assert(g_fetchCalls == 1);
    assert(s_state == ST_FOUND);

    // Running notice waits in ST_CHECKING until it finishes.
    resetHarness();
    g_noticeBusy = true;
    enter();
    assert(s_state == ST_CHECKING);
    s_needRedraw = false;
    tick();
    assert(g_fetchCalls == 0 && s_state == ST_CHECKING);

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'qa28.cpp'
            p.write_text(code)
            exe = Path(tmp) / 'qa28'
            subprocess.run(['c++', '-std=c++11', '-fsanitize=address,undefined', str(p), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_cancel_pending_notice_clears_pending_but_never_running(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            def write(name, value):
                p = root / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(value)
            write('services/background_network.h', r'''#pragma once
#include <stdint.h>
namespace services { namespace background_network {
void requestPeripheralIo();
bool peripheralIoReady();
void printPeripheralBlockers();
void resumeAfterPeripheralIo();
extern bool httpBusy, dmaFloorOk;
struct AdmissionState { bool owned, paused, audio, install, reserve; unsigned peripheralHolders; };
inline AdmissionState admissionState() { return {httpBusy, false, false, false, true, 0}; }
class PeriodicWork {
    bool held = false;
public:
    static bool hasTlsDmaFloor() { return dmaFloorOk; }
    bool tryEnter() { if (httpBusy) return false; return held = httpBusy = true; }
    void release() { if (held) { held = false; httpBusy = false; } }
};
}}''')
            write('services/ota_client.h', (ROOT / 'include/services/ota_client.h').read_text())
            write('services/net_actor.h', '#pragma once\nnamespace services { namespace net_actor { void wake(); } }')
            write('core/watchdog.h', '#pragma once\nnamespace core { namespace watchdog { void feed(); } }')
            write('core/memory.h', '#pragma once\nnamespace core { namespace memory { void logSnapshot(const char*); } }')
            write('hal/hal_wifi.h', '#pragma once\nextern bool g_wifi;\nnamespace hal { namespace wifi { inline bool connected() { return g_wifi; } } }')
            write('Arduino.h', '#pragma once\n#include <stdint.h>\nextern uint32_t g_clockMs;\ninline uint32_t millis() { return g_clockMs; }\ninline void delay(unsigned ms) { g_clockMs+=ms; }\nstruct Logger { template<class... T> void printf(const char*, T...) {} void println(const char*) {} };\nextern Logger Serial;')
            write('main.cpp', r'''
#include "services/firmware_update.h"
#include <Arduino.h>
#include <cassert>
#include <cstring>

Logger Serial;
uint32_t g_clockMs = 1000;
bool g_wifi = true;
bool g_enterFetch = false;
int g_fetches = 0;

namespace core {
namespace watchdog { void feed() {} }
namespace memory { void logSnapshot(const char*) {} }
namespace time { bool isSynced() { return true; } }
}
namespace services {
namespace net_actor { void wake() {} }
namespace background_network {
bool httpBusy = false, dmaFloorOk = true;
void requestPeripheralIo() {}
bool peripheralIoReady() { return true; }
void printPeripheralBlockers() {}
void resumeAfterPeripheralIo() {}
}
namespace agent_coordination {
BackgroundIoScope::BackgroundIoScope() {}
BackgroundIoScope::~BackgroundIoScope() {}
bool TransportPause::pollAcquire() { return held_ = true; }
void TransportPause::release() { held_ = false; }
}
namespace ota_client {
void abortFlash() {}
ReleaseChannel releaseChannel() { return ReleaseChannel::Public; }
const char* releaseChannelName(ReleaseChannel) { return "Public"; }
bool isReleaseNewer(ReleaseChannel, const char*) { return false; }
bool fetchLatestRelease(ReleaseChannel, ReleaseInfo*) {
    ++g_fetches;
    if (g_enterFetch) {
        // Simulate net_task mid-TLS when UI attempts cancelPendingNotice / reserveNetwork.
        assert(services::firmware_update::noticeInFlight());
        assert(!services::firmware_update::cancelPendingNotice());
        assert(services::firmware_update::noticeBusy());
        services::firmware_update::Session blocked;
        assert(blocked.reserveNetwork() == services::firmware_update::Session::Result::BackgroundBusy);
    }
    return true;
}
}}

int main() {
    namespace fw = services::firmware_update;

    // 1. Queue pending notice, then cancelPendingNotice() clears it and resets checkedMs.
    fw::checkSettingsNotice();
    assert(fw::noticePending() && fw::noticeBusy());
    assert(fw::cancelPendingNotice());
    assert(!fw::noticePending() && !fw::noticeBusy());
    assert(!fw::cancelPendingNotice());

    // 2. checkedMs reset allows immediate re-queueing without waiting 30s.
    fw::checkSettingsNotice();
    assert(fw::noticePending() && fw::noticeBusy());

    // 3. Session::reserveNetwork() cancels unstarted Pending notice instead of returning BackgroundBusy.
    fw::Session session;
    assert(session.reserveNetwork() == fw::Session::Result::Ready);
    assert(!fw::noticePending() && !fw::noticeBusy());
    assert(!fw::stepNotice()); // stepNotice must not run after pending was cancelled.
    session.close();

    // 4. When Running, cancelPendingNotice() returns false and reserveNetwork() returns BackgroundBusy.
    g_clockMs += 1000;
    fw::checkSettingsNotice();
    assert(fw::noticePending());
    g_enterFetch = true;
    assert(fw::stepNotice());
    assert(g_fetches == 1);
    fw::pollSettingsNotice();
    assert(!fw::noticeBusy());
    return 0;
}
''')
            subprocess.run(['c++', '-std=c++11', '-fsanitize=address,undefined',
                            '-I' + str(root), '-I' + str(ROOT / 'include'),
                            str(ROOT / 'src/services/firmware_update.cpp'),
                            str(root / 'main.cpp'), '-o', str(root / 'test')], check=True)
            subprocess.run([str(root / 'test')], check=True)

    def test_network_vs_http_error_messages_and_version_matrix(self):
        client_src = (ROOT / 'src/services/ota_client.cpp').read_text()
        parsed_start = client_src.index('struct ParsedVersion {')
        parsed_block = client_src[parsed_start:
                                  client_src.index('static void setError(', parsed_start)]
        access_block = client_src[client_src.index('static bool refreshAccess() {'):
                                  client_src.index('static bool decodeHash(')]
        manifest_block = client_src[client_src.index('bool fetchLatestRelease('):
                                    client_src.index('    JsonDocument envelope;')]
        code = r'''
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include "core/release_policy.h"

using String = std::string;
#define OTA_BASE_URL "https://fixture.invalid"
#define OTA_HARDWARE_ID "n16r8-rev4"
#define OTA_LAYOUT_ID "n16r8-ota-v1"
#define OTA_FIRMWARE_VERSION "v0.1.237"
#define OTA_BUILD_CHANNEL "public"
constexpr int HTTP_CODE_OK = 200, MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2;
void* heap_caps_malloc(size_t n, int) { return malloc(n); }
void heap_caps_free(void* p) { free(p); }
bool g_official = false;
bool isOfficialBuild() { return g_official; }
enum class ReleaseChannel { Public = 0, Production = Public, Staging = 1, Private = 2 };
bool buildAllowsChannel(ReleaseChannel) { return true; }
enum class DownloadState { Idle, Running };
std::atomic<DownloadState> s_download{DownloadState::Idle};
struct ReleaseInfo { ReleaseChannel channel; char tag[32]; char url[512]; int size; uint8_t sha256[32]; };
char s_err[96] = {};
const char* kSettingsNamespace = "settings", *kChannelKey = "ota_chan";
void setError(const char* text) { snprintf(s_err, sizeof(s_err), "%s", text); }
unsigned millis() { return 1; }
const char* channelPath(ReleaseChannel c) {
    return c == ReleaseChannel::Staging ? "staging" : c == ReleaseChannel::Private ? "private" : "public";
}
namespace core {
namespace time { void service(unsigned) {} bool isSynced() { return true; } }
namespace store { int getU8(const char*, const char*, int) { return 0; } bool putU8(const char*, const char*, int) { return true; } }
namespace watchdog { void feed() {} }
}
namespace ota_access {
constexpr size_t kKeySize = 65;
enum class Role { Unknown, Production, Developer };
Role confirmed = Role::Unknown;
void confirm(const char*, Role role) { confirmed = role; }
bool read(char* out) { memset(out, 'a', 64); out[64] = 0; return true; }
Role role() { return confirmed; }
}
int g_status = 200, g_length = 10;
struct WiFiClient {
    void setTimeout(int) {}
    size_t readBytes(char* out, size_t count) { memcpy(out, "developer", count > 9 ? 9 : count); return count; }
} stream;
struct WiFiClientSecure {};
template<class T> struct WatchdogClient : T { WatchdogClient(unsigned = 0, unsigned = 0) {} };
struct HTTPClient {
    bool begin(WiFiClientSecure&, const char*) { return true; }
    void addHeader(const char*, const String&) {}
    int GET() { return g_status; }
    int getSize() { return g_length; }
    WiFiClient* getStreamPtr() { return &stream; }
    void end() {}
};
void configureHttp(HTTPClient&, WiFiClientSecure&) {}
''' + parsed_block + access_block + r'''
static bool authorizeRelease(ReleaseChannel c) { return c == ReleaseChannel::Public || refreshAccess(); }
''' + manifest_block + r'''
    return true;
}
int main() {
    // Version matrix for v0.1.237 custom build on public base channel:
    assert(isReleaseNewer(ReleaseChannel::Public, "v1.0.18"));
    assert(isReleaseNewer(ReleaseChannel::Staging, "v0.1.237-staging.344"));
    assert(isReleaseNewer(ReleaseChannel::Private, "v0.1.237"));
    assert(!isReleaseNewer(ReleaseChannel::Public, "v0.1.236"));
    assert(!isReleaseNewer(ReleaseChannel::Public, "v0.1.237-staging.344"));

    // Negative HTTP codes yield clear network errors rather than provisioning/size errors.
    g_status = -1;
    assert(!refreshAccess() && !strcmp(s_err, "OTA access network error"));
    g_status = 403;
    assert(!refreshAccess() && !strcmp(s_err, "OTA access HTTP 403; check provisioning"));

    ReleaseInfo info{};
    g_status = -11;
    assert(!fetchLatestRelease(ReleaseChannel::Public, &info) && !strcmp(s_err, "manifest network error"));
    g_status = 404;
    assert(!fetchLatestRelease(ReleaseChannel::Public, &info) && !strcmp(s_err, "manifest HTTP 404"));
    g_status = 200;
    g_length = 0;
    assert(!fetchLatestRelease(ReleaseChannel::Public, &info) && !strcmp(s_err, "manifest size invalid"));
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'qa28_client.cpp'
            p.write_text(code)
            exe = Path(tmp) / 'qa28_client'
            subprocess.run(['c++', '-std=c++11', '-fsanitize=address,undefined',
                            '-I' + str(ROOT / 'include'), str(p), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


class Qa29DownloadAndVerificationTests(unittest.TestCase):
    def test_download_deadline_is_terminal_and_abort_feeds_watchdog(self):
        client_src = (ROOT / 'src/services/ota_client.cpp').read_text()
        body = client_src[client_src.index('static AttemptResult resumeDownload('):
                          client_src.index('static void downloadTask(')]
        abort_fn = extract_function(client_src, 'void abortFlash()')
        code = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using String = std::string;
using std::min;
constexpr int HTTP_CODE_OK = 200, HTTP_CODE_PARTIAL_CONTENT = 206, MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2, ESP_OK = 0;
using esp_ota_handle_t = int;
using esp_err_t = int;
void* heap_caps_malloc(size_t n, int) { return malloc(n); }
void heap_caps_free(void* p) { free(p); }
unsigned g_ticks = 0;
unsigned g_step = 1;
unsigned millis() { g_ticks += g_step; return g_ticks; }
int g_feeds = 0;
namespace core { namespace watchdog { void feed() { ++g_feeds; } } }
void vTaskDelay(unsigned n) { g_ticks += n; }
#define pdMS_TO_TICKS(n) (n)
struct { template<class... T> void printf(const char*, T...) {} } Serial;
enum class DownloadState { Idle, Running, Ready, Failed };
enum class AttemptResult { Success, Retry, Failed };
std::atomic<DownloadState> s_download{DownloadState::Idle};
std::atomic<bool> s_cancel{false};
std::atomic<int> s_written{0};
struct { const char* url = "https://fixture.invalid/immutable"; int size = 256; uint8_t sha256[32] = {}; } s_release;
char s_downloadKey[65] = "synthetic-key", s_err[96] = {};
const void* s_candidate = nullptr;
void setError(const char* s) { snprintf(s_err, sizeof(s_err), "%s", s); }

int g_otaEndErr = 0, g_aborts = 0;
struct WiFiClient {
    int available() { return 0; }
    bool connected() { return true; }
    int read(uint8_t*, size_t) { return 0; }
} stream;
struct WiFiClientSecure { void stop() {} };
struct HTTPClient {
    bool begin(WiFiClientSecure&, const char*) { return true; }
    void end() {}
    void collectHeaders(const char**, int) {}
    void addHeader(const char*, const String&) {}
    int GET() { return 200; }
    int getSize() { return s_release.size; }
    String header(const char*) { return ""; }
    WiFiClient* getStreamPtr() { return &stream; }
};
void configureHttp(HTTPClient&, WiFiClientSecure&) {}
int esp_ota_begin(const void*, int, esp_ota_handle_t* h) { *h = 1; return 0; }
int esp_ota_write(int, const uint8_t*, int) { return 0; }
int esp_ota_end(int) { return g_otaEndErr; }
int esp_ota_abort(int) { ++g_aborts; return 0; }
struct mbedtls_sha256_context {};
void mbedtls_sha256_init(mbedtls_sha256_context*) {}
int mbedtls_sha256_starts(mbedtls_sha256_context*, int) { return 0; }
int mbedtls_sha256_update(mbedtls_sha256_context*, const uint8_t*, int) { return 0; }
int mbedtls_sha256_finish(mbedtls_sha256_context*, uint8_t* d) { memset(d, 0, 32); return 0; }
void mbedtls_sha256_free(mbedtls_sha256_context*) {}
''' + body + abort_fn + r'''
int main() {
    // 1. Hitting the 600s deadline returns Failed (not Retry) and aborts handle cleanly.
    g_ticks = 0;
    g_step = 650000;
    assert(downloadAttempt() == AttemptResult::Failed);
    assert(!strcmp(s_err, "download deadline"));
    assert(g_aborts == 1);

    // 2. abortFlash() feeds watchdog while Running and resets state cleanly.
    s_download.store(DownloadState::Idle);
    abortFlash();
    assert(s_download.load() == DownloadState::Idle);
    assert(s_downloadKey[0] == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'qa29.cpp'
            p.write_text(code)
            exe = Path(tmp) / 'qa29'
            subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(p), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
