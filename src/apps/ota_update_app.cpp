#include "config/screen_chrome_layout.h"
#include "apps/ota_update_app.h"

#include <Arduino.h>
#include <cstring>
#include <atomic>

#include "app.h"
#include "services/firmware_update.h"
#include "core/menu_config.h"
#include "core/store.h"
#include "services/ota_client.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "hal/hal_wifi.h"
#include "nav_handler.h"
#include "config/ui_layout.h"
#include "config/ui_theme.h"
#include "config/ota_update_layout.h"
#include "scene/screen.h"
#include "ui/nav_controls.h"
#include "ui/scene.h"
#include "ui/morning_style.h"
#include "ui/choice_list.h"
#include "ui/battery_indicator.h"
#include "sfx/sfx.h"
#include "sfx/sfx_lib.h"

namespace apps {
namespace ota_update {

enum State {
    ST_CONFIRM,
    ST_CHECKING,     // fetching signed channel manifest
    ST_FOUND,        // newer version available — waiting for user confirm
    ST_UP_TO_DATE,   // already on latest
    ST_NO_WIFI,      // no WiFi connection
    ST_DOWNLOADING,  // streaming binary to OTA partition
    ST_FLASHING,     // finalising OTA write
    ST_SUCCESS,      // OTA committed, rebooting
    ST_ERROR,        // something went wrong
};

static State    s_state        = ST_CHECKING;
static bool     s_needRedraw   = false;
static bool     s_flashBegun   = false;
static int      s_written      = 0;
static int      s_total        = 0;
static uint32_t s_progressRedrawMs = 0;
static uint32_t s_successMs    = 0;
static int      s_checkRetries = 0;   // attempts made so far in CHECKING
static uint32_t s_retryAfterMs = 0;   // millis() timestamp; retry when elapsed
static bool     s_appActive    = false;
static bool     s_topFocus     = true;    // list screens: top action vs Exit
static services::firmware_update::Session s_session;
static const char* s_resourceError = nullptr;

static services::ota_client::ReleaseChannel s_channel =
    services::ota_client::ReleaseChannel::Production;

static services::ota_client::ReleaseInfo s_release;

extern const ::scene::Screen kScreenOtaCheck;
extern const ::scene::Screen kScreenOtaProgress;

bool isActive() {
    return s_appActive && (s_state == ST_CHECKING || s_state == ST_DOWNLOADING || s_state == ST_FLASHING);
}

// Check for update, Checking..., Up to date and Install now share one
// full-panel choice list (Version, Channel/Status/New, action, Exit).
static bool isListState(State st) {
    return st == ST_CONFIRM || st == ST_CHECKING || st == ST_UP_TO_DATE || st == ST_FOUND;
}

static void setState(State st) {
    const bool wasList = isListState(s_state);
    if (st != s_state || !isListState(st)) s_topFocus = true;
    s_state      = st;
    s_needRedraw = true;
    hal::display::markAllDirty();
    if (st != ST_CHECKING && st != ST_DOWNLOADING && st != ST_FLASHING && st != ST_SUCCESS) {
        s_session.close();
    }
    if (!s_appActive) return;
    NavHandler::instance().runtimePolicyChanged();
    if (wasList != isListState(st)) {
        NavHandler::instance().invalidateChrome();
    }
    const bool progress =
        st == ST_DOWNLOADING || st == ST_FLASHING || st == ST_SUCCESS;
    const ::scene::Screen* target = progress ? &kScreenOtaProgress : &kScreenOtaCheck;
    if (app.currentScreen != target) ::scene::switchTo(&app, target, progress ? ::scene::ScreenTransition::Forward : ::scene::ScreenTransition::Back);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void enter() {
    s_appActive    = true;
    // D3: updates download over Wi-Fi, which is off while the phone carries Kami.
    hal::wifi::setWifiNeeded(hal::wifi::WifiNeed::Ota, true);
    s_resourceError = nullptr;
    s_flashBegun   = false;
    s_written      = 0;
    s_total        = 0;
    s_checkRetries = 0;
    s_retryAfterMs = 0;
    s_release      = {};
    s_channel      = services::ota_client::releaseChannel();
    (void)services::firmware_update::cancelPendingNotice();
    if (services::firmware_update::noticeBusy()) {
        setState(ST_CHECKING);
        return;
    }
    services::ota_client::abortFlash();
    if (hal::wifi::connected() && services::firmware_update::settingsUpdateAvailable()) {
        services::firmware_update::copySettingsRelease(&s_release);
        setState(ST_FOUND);
    } else if (!hal::wifi::connected()) {
        setState(ST_NO_WIFI);
    } else {
        setState(ST_CONFIRM);
    }
}

void exitApp() {
    hal::wifi::setWifiNeeded(hal::wifi::WifiNeed::Ota, false);
    services::ota_client::abortFlash();
    s_session.close();
    s_flashBegun = false;
    s_appActive = false;
}

// ---------------------------------------------------------------------------
// Tick — state machine pump
// ---------------------------------------------------------------------------

static bool reserveNetwork() {
    using Result = services::firmware_update::Session::Result;
    switch (s_session.pollNetwork()) {
    case Result::Waiting: return false;
    case Result::Ready: return true;
    case Result::BackgroundBusy: s_resourceError = "background network busy"; break;
    case Result::AgentBusy: s_resourceError = "voice network busy"; break;
    }
    setState(ST_ERROR);
    return false;
}

void tick() {
    switch (s_state) {

        case ST_CHECKING: {
            // The fetch blocks this task; paint "Checking..." before it starts.
            if (s_needRedraw) return;
            (void)services::firmware_update::cancelPendingNotice();
            if (services::firmware_update::noticeBusy()) return;
            if (!hal::wifi::connected()) { setState(ST_NO_WIFI); return; }
            if (!reserveNetwork()) return;
            // Wait out the retry delay before issuing the next attempt.
            if (s_retryAfterMs != 0) {
                if ((uint32_t)(millis() - s_retryAfterMs) < 3000u) return;
                s_retryAfterMs = 0;
            }
            if (!services::ota_client::fetchLatestRelease(s_channel, &s_release)) {
                auto isTransient = [](const char* err) {
                    if (!err || !err[0]) return true;
                    auto has = [err](const char* needle) {
                        for (const char* h = err; *h; ++h) {
                            const char* a = h;
                            const char* b = needle;
                            while (*a && *b && *a == *b) { ++a; ++b; }
                            if (!*b) return true;
                        }
                        return false;
                    };
                    return has("waiting for network time") || has("network error") ||
                           has("connect failed") || has("incomplete") ||
                           has("disconnected") || has("HTTP 5") || has("HTTP 429");
                };
                if (s_checkRetries < 3 && isTransient(services::ota_client::lastError())) {
                    s_checkRetries++;
                    s_retryAfterMs = millis();
                    s_needRedraw   = true;
                    return;
                }
                setState(ST_ERROR);
                return;
            }
            // Only offer a candidate that is actually newer. This avoids
            // repeatedly prompting for an older release after a local build.
            if (services::ota_client::isReleaseNewer(s_channel, s_release.tag)) {
                setState(ST_FOUND);
            } else {
                setState(ST_UP_TO_DATE);
            }
            break;
        }

        case ST_CONFIRM:
        case ST_FOUND:
        case ST_UP_TO_DATE:
            break;  // idle — waiting for user input
        case ST_NO_WIFI:
            // Wi-Fi was parked for the phone (D3) or still joining: continue
            // once it is up, as if the user had entered with Wi-Fi.
            if (hal::wifi::connected()) { setState(ST_CONFIRM); break; }
            {
                // Repaint when "Connecting..." turns into "No WiFi" (or back).
                static int lastComing = -1;
                const int coming = (hal::wifi::connecting() || hal::wifi::parkedForPhone()) ? 1 : 0;
                if (coming != lastComing) { lastComing = coming; s_needRedraw = true; }
            }
            break;
        case ST_ERROR:
            break;  // idle — waiting for user input

        case ST_DOWNLOADING: {
            if (!s_flashBegun) {
                if (!reserveNetwork()) return;
                if (!services::ota_client::beginFlash(s_release)) {
                    setState(ST_ERROR);
                    return;
                }
                s_flashBegun = true;
            }
            const bool still_going = services::ota_client::pumpFlash(&s_written, &s_total);
            if (!still_going || (uint32_t)(millis() - s_progressRedrawMs) >= 250u) {
                s_progressRedrawMs = millis();
                s_needRedraw = true;
                hal::display::markAllDirty();
            }
            if (!still_going) {
                if (services::ota_client::lastError()[0] != '\0') {
                    setState(ST_ERROR);
                } else {
                    setState(ST_FLASHING);
                }
            }
            break;
        }

        case ST_FLASHING: {
            if (!services::ota_client::finishFlash()) {
                setState(ST_ERROR);
            } else {
                s_successMs = millis();
                setState(ST_SUCCESS);
            }
            break;
        }

        case ST_SUCCESS: {
            if ((uint32_t)(millis() - s_successMs) >= 2000u) {
                (void)core::store::flushSync(3000u);
                delay(100);
                ESP.restart();
            }
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

void onInput(hal::input::InputEvent ev) {
    using ET = hal::input::EventType;
    if (isListState(s_state) && ev.type == ET::Scroll && ev.delta != 0) {
        // Down moves to Exit, up back to the top action; no wrap-around.
        const bool top = ev.delta < 0;
        if (top != s_topFocus) {
            s_topFocus = top;
            s_needRedraw = true;
            sfx::play(sfx::kSfxAlarmNavigate);
        }
        return;
    }
    if (ev.type != ET::ButtonA_Tap && ev.type != ET::ButtonC_Tap) return;
    if (s_state == ST_FLASHING || s_state == ST_SUCCESS) return;

    // Exit and LB both leave the app from any idle screen.
    const bool exitChoice = ui::nav::isEnterTap(ev) && isListState(s_state) && !s_topFocus;
    if (ui::nav::isBackTap(ev) || exitChoice) {
        s_session.cancel();
        NavHandler::instance().pop();
        return;
    }
    if (!ui::nav::isEnterTap(ev)) return;

    switch (s_state) {
        case ST_CONFIRM:
        case ST_UP_TO_DATE:
        case ST_ERROR:
            s_resourceError = nullptr;
            s_checkRetries = 0;
            s_retryAfterMs = 0;
            setState(ST_CHECKING);
            break;
        case ST_FOUND:
            s_flashBegun = false;
            setState(ST_DOWNLOADING);
            break;
        default:
            break;  // Checking...: wait for the result.
    }
}

bool onChord() {
    if (s_state == ST_FLASHING || s_state == ST_SUCCESS) return true;
    s_session.cancel();
    return false;  // let NavHandler pop
}

// ---------------------------------------------------------------------------
// Draw
// ---------------------------------------------------------------------------

static void setVisible(ui::scene::Node* node, bool visible) {
    if (node) node->visible = visible;
}

static void addContent(ui::scene::Scene& scene) {
    using namespace ota_update_layout;
    setVisible(scene.addRect("content.bg", {kContentBgX, kContentBgY, kContentBgW, kContentBgH},
                             kContentBgFillColor, kContentBgRadius, kContentBgZ),
               kContentBgVisible);
}

static void addHeader(ui::scene::Scene& scene, const char* title) {
    using namespace ota_update_layout;
    setVisible(scene.addLabel("update.title",
                               {kHeaderTitleX, kHeaderTitleY, kHeaderTitleW, kHeaderTitleH},
                               title, kHeaderTitleFgColor, kHeaderTitleBgColor,
                               kHeaderTitleTextSize, ui::scene::TextAlign::TopLeft, kHeaderTitleZ),
               kHeaderTitleVisible);
}

static void addStatus(ui::scene::Scene& scene, const char* id, const char* text,
                      uint16_t color, uint8_t slot) {
    using namespace ota_update_layout;
    const int16_t x = slot == 0 ? kStatus0X : (slot == 1 ? kStatus1X : kStatusAfterProgressX);
    const int16_t y = slot == 0 ? kStatus0Y : (slot == 1 ? kStatus1Y : kStatusAfterProgressY);
    const int16_t w = slot == 0 ? kStatus0W : (slot == 1 ? kStatus1W : kStatusAfterProgressW);
    const int16_t h = slot == 0 ? kStatus0H : (slot == 1 ? kStatus1H : kStatusAfterProgressH);
    const uint8_t textSize = slot == 0 ? kStatus0TextSize : (slot == 1 ? kStatus1TextSize : kStatusAfterProgressTextSize);
    const uint8_t z = slot == 0 ? kStatus0Z : (slot == 1 ? kStatus1Z : kStatusAfterProgressZ);
    const bool visible = slot == 0 ? kStatus0Visible : (slot == 1 ? kStatus1Visible : kStatusAfterProgressVisible);
    const uint16_t bg = slot == 0 ? kStatus0BgColor : (slot == 1 ? kStatus1BgColor : kStatusAfterProgressBgColor);
    setVisible(scene.addLabel(id, {x, y, w, h}, text, color, bg, textSize,
                              ui::scene::TextAlign::TopLeft, z),
               visible);
}

static void addDownloadProgress(ui::scene::Scene& scene, uint32_t value, uint32_t max) {
    using namespace ota_update_layout;
    setVisible(scene.addProgressBar("progress.download",
                                    {kProgressDownloadX, kProgressDownloadY,
                                     kProgressDownloadW, kProgressDownloadH},
                                    value, max, kProgressDownloadTrackColor,
                                    kProgressDownloadFillColor,
                                    kProgressDownloadRadius, kProgressDownloadZ),
               kProgressDownloadVisible);
}

static void addFooter(ui::scene::Scene& scene, const char* text) {
    // Back is consistent across idle screens; no instruction strip.
}

// Release tag without its channel suffix, e.g. "v0.1.240-staging.180" -> "v0.1.240".
static void releaseVersion(char* out, size_t size) {
    const char* suffix = strchr(s_release.tag, '-');
    const int n = suffix ? int(suffix - s_release.tag) : int(strlen(s_release.tag));
    snprintf(out, size, "%.*s", n, s_release.tag);
    ui::choice_list::fitValue(out, size);
}

static const char* listScenePrefix(State state) {
    switch (state) {
        case ST_CHECKING:   return "update.checking";
        case ST_UP_TO_DATE: return "update.up_to_date";
        case ST_FOUND:      return "update.available";
        default:            return "update.confirm";
    }
}

// Version, then Channel / Status / New, then the action and Exit. `release`
// holds the New value and must outlive the rows' use.
static void listRows(State state, char* currentVer, size_t currentVerSize,
                     char* release, size_t releaseSize,
                     ui::choice_list::Row (&rows)[ui::choice_list::kRows]) {
    using Row = ui::choice_list::Row;
    snprintf(currentVer, currentVerSize, "%s", OTA_FIRMWARE_VERSION);
    ui::choice_list::fitValue(currentVer, currentVerSize);
    rows[0] = Row::info("Version", currentVer);
    const char* action = "Check for update";
    if (state == ST_FOUND) {
        releaseVersion(release, releaseSize);
        rows[1] = Row::info("New", release, kUiWifiConnected);
        action = "Install now";
    } else if (state == ST_UP_TO_DATE) {
        rows[1] = Row::info("Status", "Up to date", ui::battery::kGreen);
    } else {
        rows[1] = Row::info("Channel", services::ota_client::releaseChannelName(s_channel));
        if (state == ST_CHECKING) action = "Checking...";
    }
    rows[2] = Row::choice(action, s_topFocus);
    rows[3] = Row::choice("Exit", !s_topFocus);
}

static void buildOtaScene(ui::scene::Scene& scene, State state) {
    scene.clear();
    addContent(scene);

    char channelTitle[32];
    snprintf(channelTitle, sizeof(channelTitle), "%s Update",
             services::ota_client::releaseChannelName(s_channel));

    switch (state) {
        case ST_CONFIRM:
        case ST_CHECKING:
        case ST_UP_TO_DATE:
        case ST_FOUND: {
            // Scene mirror for tooling; the device paints the list in onDraw.
            scene.clear();
            char currentVer[sizeof(s_release.tag)];
            char release[sizeof(s_release.tag)];
            ui::choice_list::Row rows[ui::choice_list::kRows];
            listRows(state, currentVer, sizeof(currentVer), release, sizeof(release), rows);
            ui::choice_list::buildScene(scene, listScenePrefix(state), 280, 240, rows);
            break;
        }

        case ST_NO_WIFI:
            addHeader(scene, channelTitle);
            // D3: Wi-Fi is coming back for the update (parked for the phone or
            // still joining); the tick continues once it is up.
            if (hal::wifi::connecting() || hal::wifi::parkedForPhone()) {
                addStatus(scene, "status.no_wifi.0", "Connecting to WiFi...", kUiMuted, 0);
            } else {
                addStatus(scene, "status.no_wifi.0", "No WiFi connection.", kUiMuted, 0);
                addStatus(scene, "status.no_wifi.1", "Connect to WiFi first.", kUiMuted, 1);
            }
            addFooter(scene, "LB: Back");
            break;

        case ST_DOWNLOADING:
        case ST_FLASHING:
        case ST_SUCCESS: {
            const bool done=state==ST_SUCCESS;
            const int percent=done ? 100 : (s_total>0 ? int(int64_t(s_written)*100/s_total) : 0);
            scene.addLabel("update.title",{20,63,244,24},done?"Update complete":state==ST_FLASHING?"Installing...":"Downloading...",kUiFg,kUiBg,2);
            scene.addRect("progress.outline",{20,104,238,20},kUiFg);
            scene.addRect("progress.inside",{22,106,234,16},kUiBg);
            if(percent>0) scene.addRect("progress.fill",{23,107,int16_t(232*percent/100),14},kUiFg);
            char pct[16];snprintf(pct,sizeof(pct),"%d%%",percent);
            scene.addLabel("status.download_pct",{100,143,80,24},pct,kUiFg,kUiBg,2);
            scene.addLabel("status.warning",{20,184,244,28},done?"Restarting Kami":"Keep Kami powered",kUiMuted,kUiBg,2);
            break;
        }

        case ST_ERROR: {
            addHeader(scene,"Update failed");
            const char* remaining=s_resourceError?s_resourceError:services::ota_client::lastError();
            if (!remaining || !remaining[0]) remaining = "Update check failed.";
            // Keep diagnostics legible at the standard size instead of shrinking
            // the entire speech bubble when the transport returns a long reason.
            for(int row=0;*remaining && row<5;++row) {
                const auto line=ui::default_font::line(remaining,244,2);
                if(!line.next)break;
                char text[128],id[32];memcpy(text,remaining,line.bytes);text[line.bytes]=0;
                snprintf(id,sizeof(id),"status.error.%d",row);
                scene.addLabel(id,{18,int16_t(76+row*22),244,22},text,kUiFg,kUiBg,2);
                remaining+=line.next;
            }
            ui::kami_message::footer(scene,280,240,"C: Retry","A: Back");
        }
            break;
    }
}

static void buildCheckScene(ui::scene::Scene& scene, int16_t, int16_t) {
    const State state = (s_state == ST_DOWNLOADING || s_state == ST_FLASHING || s_state == ST_SUCCESS)
                            ? ST_CHECKING
                            : s_state;
    buildOtaScene(scene, state);
}

static void buildProgressScene(ui::scene::Scene& scene, int16_t, int16_t) {
    const State state = (s_state == ST_DOWNLOADING || s_state == ST_FLASHING || s_state == ST_SUCCESS)
                            ? s_state
                            : ST_DOWNLOADING;
    buildOtaScene(scene, state);
}

void onDraw(TFT_eSprite& canvas) {
    if (!s_needRedraw) return;
    s_needRedraw = false;

    if (isListState(s_state)) {
        char currentVer[sizeof(s_release.tag)];
        char release[sizeof(s_release.tag)];
        ui::choice_list::Row rows[ui::choice_list::kRows];
        listRows(s_state, currentVer, sizeof(currentVer), release, sizeof(release), rows);
        ui::choice_list::draw(canvas, rows);
        hal::display::markAllDirty();
        return;
    }

    ui::scene::Scene& scene = ui::scene::scratchScene();
    buildOtaScene(scene, s_state);
    scene.render(canvas);
    hal::display::markAllDirty();
}

// ---------------------------------------------------------------------------
// App descriptor
// ---------------------------------------------------------------------------

static void screenTick(uint32_t) {
    tick();
}

static void enterView() {
    s_needRedraw = true;
    hal::display::markAllDirty();
}

const ::scene::Screen kScreenOtaCheck = {
    "Check Update",
    enterView,
    nullptr,
    screenTick,
    onInput,
    onChord,
    onDraw,
    "check",
    buildCheckScene,
    &screen_chrome_layout::kOtaCheckTopBarColor,
};

const ::scene::Screen kScreenOtaProgress = {
    "Progress",
    enterView,
    nullptr,
    screenTick,
    onInput,
    onChord,
    onDraw,
    "progress",
    buildProgressScene,
    &screen_chrome_layout::kOtaProgressTopBarColor,
};

static const ::scene::Screen* const kScreens[] = {
    &kScreenOtaCheck,
    &kScreenOtaProgress,
};
static core::health::RuntimePolicy runtimePolicy() {
    const bool busy = isActive();
    auto policy = core::health::whileBusy(busy);
    policy.allowPowerSleep = !busy;
    return policy;
}
// The list screens use the whole panel, like Settings' Sign out.
static AppPresentation presentation() {
    return s_appActive && isListState(s_state)
        ? AppPresentation{true, true, AppPresentation::StatusBar::Hidden}
        : AppPresentation{};
}
App app = SCENE_APP_CATALOG_LIFECYCLE_POLICIES("Update Firmware", "ota", &kScreenOtaCheck, enter, exitApp,
                            "src/apps/ota_update_app.cpp", kScreens, presentation, runtimePolicy);

}  // namespace ota_update
}  // namespace apps
