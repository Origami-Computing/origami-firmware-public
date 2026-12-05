#include "services/photo_upload_backlog.h"
#include "apps/media_adoption_app.h"
#include "services/vibration.h"
#include "apps/custom_apps_settings_app.h"
#include "services/screen_brightness.h"
#include "config/screen_chrome_layout.h"
#include "core/release_policy.h"
/**
 * @file settings_menu_app.cpp
 * @brief Hierarchical settings menu and editors.
 *
 * Navigation
 * ----------
 * LB and LB+RB return one level. At SUB_MAIN they yield to NavHandler so
 * Settings pops back to Menu. Encoder press enters categories or commits.
 * WiFi Setup and Hardware Test are pushed as separate apps via NavHandler::push() —
 * they return to Settings automatically when their NavHandler entry pops.
 *
 * Dynamic labels
 * --------------
 * Server, sleep, and Tap Hearts labels point to static buffers that are
 * refreshed whenever their setting changes.
 *
 * Upload controls use mutex-protected snapshots and stable item IDs. The page
 * refreshes at the field-blink cadence; upload scheduling stays on the service task.
 */

#include "apps/settings_menu_app.h"
#include "apps/app_store_app.h"

#include <Arduino.h>
#include "app.h"
#include <WiFi.h>
#include <cstring>

#include "services/agent_transport.h"
#include "services/account_info.h"
#include "services/audio_output.h"
#include "apps/hardware_test_app.h"
#include "apps/imu_calibration_app.h"
#include "apps/ota_update_app.h"
#include "services/firmware_update.h"
#include "apps/tutorial_app.h"
#include "assets/settings_icons.h"
#include "ui/alpha_bitmap.h"
#include "services/uploads.h"
#include "services/device_fs.h"
#include "hal/hal_sd.h"
#include "apps/connect_phone_app.h"
#include "apps/wifi_phone_app.h"
#include "apps/wifi_setup_app.h"
#include "nav_handler.h"
#include "services.h"
#include "config/app_config.h"
#include "config/settings_layout.h"
#include "config/ui_layout.h"
#include "config/ui_theme.h"
#include "core/secrets.h"
#include "core/menu_config.h"
#include "services/ota_client.h"
#include "core/store.h"
#include "services/automation.h"
#include "core/sleep_timer.h"
#include "services/wifi_provision.h"
#include "hal/hal_audio.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "hal/hal_wifi.h"
#include "scene/screen.h"
#include "sfx/sfx.h"
#include "sfx/sfx_lib.h"
#include "ui/home_eyes.h"
#include "ui/list_view.h"
#include "ui/menu_list.h"
#include "ui/choice_list.h"
#include "ui/nav_controls.h"
#include "ui/scene.h"
#include "ui/edit_field.h"
#include "ui/morning_style.h"
#include "ui/source_layout.h"

namespace apps {
namespace settings_menu {

static bool s_needRedraw = false;
static bool s_valueEditing=false, s_valueBlink=true;
static int s_valueDraft=0;
static ui::ListView s_aboutList;
static uint32_t s_aboutRefresh=0;
static uint32_t s_valueBlinkMs=0;

enum Sub {
  SUB_MAIN,
  SUB_WIFI_MENU,
  SUB_UPLOADS,
  SUB_FILE_SYNC,
  SUB_SOUND_MENU,
  SUB_MUSIC_OUTPUT,
  SUB_SFX_VOLUME,
  SUB_BRIGHTNESS,
  SUB_WIFI_NETS,
  SUB_WIFI_NET_ACTION,
  SUB_SLEEP_MENU,
  SUB_SLEEP_TIMER,
  SUB_SENSORS_MENU,
  SUB_ABOUT,
  SUB_SIGN_OUT,
};
static Sub s_sub    = SUB_MAIN;
static int s_sel    = 0;
static bool s_updateNotice = false;
static bool s_preserveMainSelection = false;
static Sub s_resumeSub = SUB_MAIN;

extern const ::scene::Screen kScreenSettingsMain;
extern const ::scene::Screen kScreenSettingsWifiMenu;
extern const ::scene::Screen kScreenSettingsUploads;
extern const ::scene::Screen kScreenSettingsFileSync;
extern const ::scene::Screen kScreenSettingsSoundMenu;
extern const ::scene::Screen kScreenSettingsMusic;
extern const ::scene::Screen kScreenSettingsSfxVolume;
extern const ::scene::Screen kScreenSettingsBrightness;
extern const ::scene::Screen kScreenSettingsWifi;
extern const ::scene::Screen kScreenSettingsNetworkAction;
extern const ::scene::Screen kScreenSettingsSleepMenu;
extern const ::scene::Screen kScreenSettingsSleepTimer;
extern const ::scene::Screen kScreenSettingsSensorsMenu;
extern const ::scene::Screen kScreenSettingsAbout;
extern const ::scene::Screen kScreenSettingsSignOut;
static bool s_signOutYes = false;
static const char* s_signOutError = nullptr;

// Sign-out confirmation: a full-panel four-row choice list (design-library/
// sign-out, concept 01). Read-only Account and Device rows, then the encoder
// picks between Stay signed in (default) and Sign out.
static constexpr const char* kSignOutDeviceName = "Kami";
// Account name, shortened with "..." so it never runs into its label.
static void signOutAccountValue(char* out, size_t size) {
  const auto account = services::account_info::snapshot();
  strlcpy(out, account.name[0] ? account.name : "Signed in", size);
  ui::choice_list::fitValue(out, size);
}

// Account and device above the Stay signed in / Sign out pills. `account`
// must outlive the returned rows' use.
static void signOutRows(const char* account, ui::choice_list::Row (&rows)[ui::choice_list::kRows]) {
  using Row = ui::choice_list::Row;
  rows[0] = Row::info("Account", account);
  rows[1] = s_signOutError ? Row::notice(s_signOutError) : Row::info("Device", kSignOutDeviceName);
  rows[2] = Row::choice("Stay signed in", !s_signOutYes);
  rows[3] = Row::choice("Sign out", s_signOutYes);
}

template<class C> static void drawSignOut(C& c) {
  char account[96];
  signOutAccountValue(account, sizeof(account));
  ui::choice_list::Row rows[ui::choice_list::kRows];
  signOutRows(account, rows);
  ui::choice_list::draw(c, rows);
}

static void showMain();
static void showWifiMenu();
static void showUploads();
static void showSoundMenu();
static void showMusicOutput();
static void showSfxVolume();
static void showBrightness();
static bool s_brightnessSaveFailed = false;
static void showWifiNetworks(bool resetSelection);
static void showNetworkAction();
static void showSleepMenu();
static void showSleepTimer();
static void showSensorsMenu();
static void showAbout();

// Row indices for sub-action dispatch in onInput(). Keep these in sync with
// kLabels[] below — they're the single source of truth for the row order so
// the dynamic labels (server/heart) update the right slots too.
enum MainRow {
  ROW_WIFI = 0,
  ROW_CONNECT_APP,
  ROW_SOUND,
  ROW_HAPTICS,
  ROW_BRIGHTNESS,
  ROW_RECIPE_ALERTS,
  ROW_REPLAY_TUTORIAL,
  ROW_SERVER,
  ROW_SLEEP,
  ROW_SENSORS,
  ROW_OTA_CHANNEL,
  ROW_UPDATE_FW,
  ROW_REBOOT,
  ROW_ABOUT,
  ROW_UPLOADS,
  ROW_MANAGE_APPS,
  ROW_APP_DOWNLOADER,
  ROW_SIGN_OUT,
  kRows,
};

static const char* kLabels[kRows] = {
    "WiFi",
    "Connect to app",
    "Sound",
    "Haptics on",
    "Screen brightness",
    "Recipe alerts off",
    "Redo Tutorial",
    "Server: Dev",
    "Sleep",
    "Sensors",
    "Updates: Public",
    "Update Firmware!",
    "Reboot Device!",
    "About",
    "Upload Queue",
    "Manage apps",
    "App Downloader",
    "Sign out",
};

static char s_serverLabel[24] = "Server: Dev";
static char s_recipeLabel[32] = "Recipe alerts off";
static char s_hapticsLabel[32] = "Haptics on";
static void updateHapticsLabel() {
  snprintf(s_hapticsLabel,sizeof(s_hapticsLabel),"Haptics %s",services::vibration::hapticsEnabled()?"on":"off");
  kLabels[ROW_HAPTICS]=s_hapticsLabel;
}
static void updateRecipeLabel() {
  snprintf(s_recipeLabel,sizeof(s_recipeLabel),"Recipe alerts %s",services::automation::recipeAlertsEnabled()?"on":"off");
  kLabels[ROW_RECIPE_ALERTS]=s_recipeLabel;
}
static char s_sleepLabel[20]  = "Sleep: on";
static char s_sleepTimerLabel[24] = "Timer: 60s";
static uint32_t s_sleepTimerDraft = core::sleep_timer::kDefaultSeconds;
static bool s_sleepSaveFailed = false;
static bool s_sleepEditing = false;
static int s_sleepField = 0;
static bool s_sleepBlink = true;
static uint32_t s_sleepBlinkMs = 0;
static char s_otaChannelLabel[128] = "Updates: Public";

static void updateSleepLabel() {
  snprintf(s_sleepLabel, sizeof(s_sleepLabel), "Sleep: %s",
           core::sleep_timer::enabled() ? "on" : "off");
  snprintf(s_sleepTimerLabel, sizeof(s_sleepTimerLabel), "Timer: %lus",
           (unsigned long)core::sleep_timer::seconds());
}

static void updateOtaChannelLabel() {
  snprintf(s_otaChannelLabel, sizeof(s_otaChannelLabel), "Updates: %s",
           services::ota_client::releaseChannelName(services::ota_client::releaseChannel()));
  kLabels[ROW_OTA_CHANNEL] = s_otaChannelLabel;
}

enum WifiRow { WIFI_QR, WIFI_AUDIO, WIFI_HELP, WIFI_NETWORKS, kWifiRows };
static const char* kWifiLabels[kWifiRows] = {
    "Join with phone", "Join Wi-Fi Audio", "How to Join WiFi", "Saved Networks"};

enum SoundRow { SOUND_MUSIC_OUTPUT, SOUND_SFX_VOLUME, kSoundRows };
static const char* kSoundLabels[kSoundRows] = {
    "Music Output", "SFX Volume"};

enum SleepRow { SLEEP_TOGGLE, SLEEP_TIMER, SLEEP_DEFAULT, SLEEP_NOW, kSleepRows };
static const char* kSleepLabels[kSleepRows] = {
    s_sleepLabel, s_sleepTimerLabel, "Default: 60s", "Sleep Now"};

enum SensorRow { SENSOR_HARDWARE_TEST, SENSOR_IMU_CALIBRATION, kSensorRows };
static const char* kSensorLabels[kSensorRows] = {"Hardware Test", "IMU Calibration"};

static int s_wifiNetSel    = 0;
static int s_netActionSel  = 0;
static ui::ListView s_wifiList;
static ui::ListView s_netActionList;
static constexpr int kNetActionRows = 2;
static const char*   kNetActionLabels[kNetActionRows] = {"Connect", "Delete"};
static ui::ListView s_mainList;
static ui::ListView s_wifiMenuList;
static ui::ListView s_soundMenuList;
static ui::ListView s_sleepMenuList;
static ui::ListView s_sensorsMenuList;
static ui::ListView s_musicList;
static int s_wifiMenuSel = 0;
static int s_soundMenuSel = 0;
static int s_sleepMenuSel = 0;
static int s_sensorsMenuSel = 0;

static constexpr int kMusicOutRows = 4;
static const char* kMusicOutLabels[kMusicOutRows] = {"Speaker", "Aux", "Both", "Auto"};
static int s_musicOutSel = 0;

static int musicOutRowFromRoute(hal::audio::OutputRoute r) {
  switch (r) {
    case hal::audio::OutputRoute::SpeakerOnly:    return 0;
    case hal::audio::OutputRoute::HeadphonesOnly: return 1;
    case hal::audio::OutputRoute::Auto:           return 3;
    default:                                       return 2;
  }
}

static hal::audio::OutputRoute musicOutRouteFromRow(int row) {
  switch (row) {
    case 0: return hal::audio::OutputRoute::SpeakerOnly;
    case 1: return hal::audio::OutputRoute::HeadphonesOnly;
    case 3: return hal::audio::OutputRoute::Auto;
    default: return hal::audio::OutputRoute::Both;
  }
}

static UploadQueue::View s_uploadView;
static char s_uploadId[sizeof(QueueItem::id)] = {}, s_uploadNotice[64] = {};
static int s_uploadField = 0;
static bool s_uploadEditing = false, s_uploadBlink = true;
static uint32_t s_uploadTickMs = 0, s_uploadNoticeMs = 0;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
static UploadQueue* s_uploadPreview = nullptr;
void setUploadPreviewForDevelopment(UploadQueue* queue) {
  s_uploadPreview=queue; s_uploadId[0]=0; s_uploadView.index=0;
  s_uploadNotice[0]=0; s_uploadEditing=false; s_needRedraw=true;
}
#endif
static UploadQueue& settingsUploadQueue() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if(s_uploadPreview) return *s_uploadPreview;
#endif
  return services::uploads::queue();
}

static void refreshUploadView() {
  s_uploadView=settingsUploadQueue().view(s_uploadId,s_uploadView.index);
  strlcpy(s_uploadId,s_uploadView.index>=0?s_uploadView.item.id:"",sizeof(s_uploadId));
  if(!s_uploadView.count) s_uploadEditing=false;
}

static const char* s_fileSyncError = nullptr;
static uint32_t s_fileSyncTickMs = 0;
static void requestFileSync() {
  s_fileSyncError = nullptr;
  if (!hal::sd::mounted()) s_fileSyncError = "No SD card";
  else if (!core::secrets::backendConfig().apiKey[0]) s_fileSyncError = "Pair device in WiFi Setup";
  else if (!hal::wifi::connected() && !core::secrets::wifiNetworkCount())
    s_fileSyncError = "Set up WiFi first";
  else {
    if (!hal::wifi::connected()) services::wifi_provision::connectSaved(core::secrets::wifiNetworkSSID(0));
    services::device_fs::requestSync(services::device_fs::SyncRequest::Interactive);
  }
  s_needRedraw = true;
}

static void uploadNotice(const char* text) {
  strlcpy(s_uploadNotice,text,sizeof(s_uploadNotice));
  s_uploadNoticeMs=millis(); s_needRedraw=true;
}

static void updateServerLabel() {
  snprintf(s_serverLabel, sizeof(s_serverLabel), "Server: %s",
           core::secrets::serverModeName(core::secrets::serverMode()));
  kLabels[ROW_SERVER] = s_serverLabel;
}

static void prepareWorkflow() {
  // Main entry retries initialization after a prior SD/queue failure. Returning
  // from an overlay on another Settings view must not introduce a new attempt.
  if (app.currentScreen == &kScreenSettingsMain) {
    // App uncover resets currentScreen to the initial view before this callback.
    // Retain the mounted brightness workflow; an ordinary screen switch back
    // to Main does not run this callback, and final app exit clears s_sub.
    if (s_sub == SUB_BRIGHTNESS) {
      s_resumeSub = SUB_BRIGHTNESS;
      s_preserveMainSelection = true;
    }
    services::uploads::ensureInit();
  }
}

// "Sign out" is the last row and only listed while an account is linked: signed
// out it led to a screen that said "Not linked" (smoke v0.1.235, 2026-12-03).
static int mainRowCount() {
  return core::secrets::backendConfig().apiKey[0] ? kRows : kRows - 1;
}

static void enterMainView() {
  s_valueEditing = false;
  s_sub        = SUB_MAIN;
  s_updateNotice = services::firmware_update::settingsUpdateAvailable();
  if (!s_preserveMainSelection) s_sel = s_updateNotice ? -1 : 0;
  if (!s_updateNotice && s_sel < 0) s_sel = 0;
  if (s_sel >= mainRowCount()) s_sel = mainRowCount() - 1;  // e.g. just signed out from that row
  s_preserveMainSelection = false;
  s_needRedraw = true;
  updateServerLabel();
  updateRecipeLabel();
  updateHapticsLabel();
  updateSleepLabel();
  ui::home_eyes::setTapHeartsEnabled(false);
  updateOtaChannelLabel();
  hal::display::markAllDirty();

  const Sub resume = s_resumeSub;
  s_resumeSub = SUB_MAIN;
  if (resume == SUB_BRIGHTNESS) ::scene::switchTo(&app, &kScreenSettingsBrightness);
  else if (resume == SUB_WIFI_MENU) showWifiMenu();
  else if (resume == SUB_SOUND_MENU) showSoundMenu();
  else if (resume == SUB_SLEEP_MENU) showSleepMenu();
  else if (resume == SUB_SENSORS_MENU) showSensorsMenu();
}

void exitApp() {
  if (s_sub == SUB_BRIGHTNESS) services::screen_brightness::discard();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  s_uploadPreview=nullptr;
#endif
  s_sub = SUB_MAIN;
  s_resumeSub = SUB_MAIN;
}

void tick() {
  if(s_sub==SUB_ABOUT && millis()-s_aboutRefresh>=500u){s_aboutRefresh=millis();s_needRedraw=true;}
  if (s_sub == SUB_MAIN && !s_valueEditing) {
    services::firmware_update::checkSettingsNotice();
    const bool available = services::firmware_update::settingsUpdateAvailable();
    if (available != s_updateNotice) {
      s_updateNotice = available;
      if (!available && s_sel < 0) s_sel = 0;
      s_needRedraw = true; hal::display::markAllDirty();
      Serial.printf("[ota-notice] settings row=%d\n", available);
    }
  }
  if(s_valueEditing && millis()-s_valueBlinkMs>=450u) {
    s_valueBlinkMs=millis(); s_valueBlink=!s_valueBlink; s_needRedraw=true;
  }
  if(s_sub==SUB_SLEEP_TIMER && s_sleepEditing && millis()-s_sleepBlinkMs>=450u) {
    s_sleepBlinkMs=millis(); s_sleepBlink=!s_sleepBlink; s_needRedraw=true; hal::display::markAllDirty();
  }
  if (s_sub == SUB_FILE_SYNC && millis() - s_fileSyncTickMs >= 300u) {
    s_fileSyncTickMs = millis(); s_needRedraw = true;
  }
  if (s_sub == SUB_UPLOADS) {
    // The service task schedules uploads. This page only snapshots their state.
    if(millis()-s_uploadTickMs>=450u) {
      s_uploadTickMs=millis(); s_uploadBlink=!s_uploadBlink;
      refreshUploadView(); s_needRedraw=true;
    }
  }
}

namespace settings_icons = assets::settings_icons;
static uint8_t s_motionFrame = 0;
static uint32_t s_motionStart = 0;
static bool s_iconDirty = false;

static void setSettingsIcon(ui::ListItem& item, const settings_icons::Icon& icon, bool selected) {
  item.icon = icon.still;
  item.iconSlotSize = settings_icons::kSize;
  if (selected && !s_valueEditing) {
    item.icon = icon.motion + s_motionFrame * settings_icons::kFrameBytes;
    item.iconSize = settings_icons::kSize;
    item.iconColor = icon.color;
  }
}

static ui::ListItem settingsMainItemFn(int idx, void*) {
    ui::ListItem item;
    idx -= s_updateNotice ? 1 : 0;
    if (idx == -1) { item.label="Update available"; item.opensScreen=true; item.fg=kUiFg; setSettingsIcon(item,settings_icons::kDownload,s_sel==-1); return item; }
    item.label = (idx >= 0 && idx < kRows) ? kLabels[idx] : "";
    item.opensScreen = idx == ROW_WIFI || idx == ROW_UPLOADS || idx == ROW_SOUND ||
                       idx == ROW_SLEEP || idx == ROW_SENSORS || idx == ROW_ABOUT || idx == ROW_REPLAY_TUTORIAL || idx == ROW_MANAGE_APPS || idx == ROW_APP_DOWNLOADER || idx == ROW_CONNECT_APP || idx == ROW_SIGN_OUT;
    item.fg = kUiFg;
    if(s_valueEditing && idx==s_sel) {
      static char draft[40];
      if(idx==ROW_SERVER) snprintf(draft,sizeof(draft),"Server: %s",core::secrets::serverModeName(static_cast<core::secrets::ServerMode>(s_valueDraft)));
      else if(idx==ROW_RECIPE_ALERTS) snprintf(draft,sizeof(draft),"Recipe alerts %s",s_valueDraft?"on":"off");
      else if(idx==ROW_HAPTICS) snprintf(draft,sizeof(draft),"Haptics %s",s_valueDraft?"on":"off");
      else if(idx==ROW_OTA_CHANNEL) snprintf(draft,sizeof(draft),"Updates: %s",services::ota_client::releaseChannelName(static_cast<services::ota_client::ReleaseChannel>(s_valueDraft)));
      item.label=draft; item.editing=true; item.blinkOn=s_valueBlink;
    }
    static const settings_icons::Icon* const icons[] = {&settings_icons::kWifi,&settings_icons::kConnect,&settings_icons::kVolume,&settings_icons::kToggle,&settings_icons::kBrightness,&settings_icons::kBell,&settings_icons::kTutorial,&settings_icons::kServer,&settings_icons::kMoon,&settings_icons::kSensors,&settings_icons::kChannel,&settings_icons::kDownload,&settings_icons::kPower,&settings_icons::kInfo,&settings_icons::kUpload,&settings_icons::kDelete,&settings_icons::kDownload,&settings_icons::kPower};
    static_assert(sizeof(icons)/sizeof(icons[0]) == kRows, "Settings icon row mapping");
    if (idx >= 0 && idx < kRows) setSettingsIcon(item,*icons[idx],idx==s_sel);
    return item;
}

static ui::ListItem settingsWifiMenuItemFn(int idx, void*) {
    ui::ListItem item;
    item.label = (idx >= 0 && idx < kWifiRows) ? kWifiLabels[idx] : "";
    item.fg = kUiFg;
    static const settings_icons::Icon* const icons[] = {&settings_icons::kQR,&settings_icons::kSpeaker,&settings_icons::kHelp,&settings_icons::kNetworks};
    static_assert(sizeof(icons)/sizeof(icons[0]) == kWifiRows, "Settings icon row mapping");
    if (idx >= 0 && idx < kWifiRows) setSettingsIcon(item,*icons[idx],idx==s_wifiMenuSel);
    return item;
}

static ui::ListItem settingsSoundMenuItemFn(int idx, void*) {
    ui::ListItem item;
    item.label = (idx >= 0 && idx < kSoundRows) ? kSoundLabels[idx] : "";
    item.fg = kUiFg;
    static const settings_icons::Icon* const icons[] = {&settings_icons::kMusic,&settings_icons::kVolume};
    static_assert(sizeof(icons)/sizeof(icons[0]) == kSoundRows, "Settings icon row mapping");
    if (idx >= 0 && idx < kSoundRows) setSettingsIcon(item,*icons[idx],idx==s_soundMenuSel);
    return item;
}

static ui::ListItem settingsSleepMenuItemFn(int idx, void*) {
    ui::ListItem item;
    item.label = (idx >= 0 && idx < kSleepRows) ? kSleepLabels[idx] : "";
    item.opensScreen = idx == SLEEP_TIMER;
    if(s_valueEditing && idx==SLEEP_TOGGLE) {
      item.label=s_valueDraft?"Sleep: on":"Sleep: off";
      item.editing=true; item.blinkOn=s_valueBlink;
    }
    item.fg = kUiFg;
    static const settings_icons::Icon* const icons[] = {&settings_icons::kToggle,&settings_icons::kTimer,&settings_icons::kReset,&settings_icons::kMoon};
    static_assert(sizeof(icons)/sizeof(icons[0]) == kSleepRows, "Settings icon row mapping");
    if (idx >= 0 && idx < kSleepRows) setSettingsIcon(item,*icons[idx],idx==s_sleepMenuSel);
    return item;
}

static ui::ListItem settingsSensorsMenuItemFn(int idx, void*) {
    ui::ListItem item;
    item.label = (idx >= 0 && idx < kSensorRows) ? kSensorLabels[idx] : "";
    item.fg = kUiFg;
    static const settings_icons::Icon* const icons[] = {&settings_icons::kCheck,&settings_icons::kCalibration};
    static_assert(sizeof(icons)/sizeof(icons[0]) == kSensorRows, "Settings icon row mapping");
    if (idx >= 0 && idx < kSensorRows) setSettingsIcon(item,*icons[idx],idx==s_sensorsMenuSel);
    return item;
}

static ui::ListItem settingsMusicItemFn(int idx, void* ctx) {
    const int chosen = ctx ? *static_cast<const int*>(ctx) : -1;
    ui::ListItem item;
    item.label   = (idx >= 0 && idx < kMusicOutRows) ? kMusicOutLabels[idx] : "";
    item.fg      = kUiFg;
    item.choice  = true;
    item.checked = idx == musicOutRowFromRoute(hal::audio::getOutputRoute());
    static const settings_icons::Icon* const icons[] = {&settings_icons::kSpeaker,&settings_icons::kAux,&settings_icons::kBoth,&settings_icons::kAuto};
    static_assert(sizeof(icons)/sizeof(icons[0]) == kMusicOutRows, "Settings icon row mapping");
    if (idx >= 0 && idx < kMusicOutRows) setSettingsIcon(item,*icons[idx],idx==s_musicOutSel);
    return item;
}



static ui::ListItem settingsWifiItemFn(int idx, void*) {
    const char* ssid = core::secrets::wifiNetworkSSID(idx);
    const bool live = hal::wifi::connected() && hal::wifi::getSTASSID() && ssid && ssid[0] &&
                      strcmp(hal::wifi::getSTASSID(), ssid) == 0;
    ui::ListItem item;
    item.label = (ssid && ssid[0]) ? ssid : "(empty)";
    item.fg    = live ? kUiAccent : kUiFg;
    setSettingsIcon(item,settings_icons::kWifi,idx==s_wifiNetSel);
    return item;
}

static ui::ListItem settingsNetActionItemFn(int idx, void*) {
    ui::ListItem item;
    item.label = (idx >= 0 && idx < kNetActionRows) ? kNetActionLabels[idx] : "";
    item.opensScreen = false;
    if (idx == 0) {
        const char* ssid = core::secrets::wifiNetworkSSID(s_wifiNetSel);
        const bool live  = hal::wifi::connected() && hal::wifi::getSTASSID() && ssid && ssid[0] &&
                           strcmp(hal::wifi::getSTASSID(), ssid) == 0;
        item.label = live ? "Connected" : "Connect";
        item.fg    = live ? kUiAccent : kUiFg;
    } else {
        item.fg = kUiFg;
    }
    static const settings_icons::Icon* const icons[] = {&settings_icons::kConnect,&settings_icons::kDelete};
    static_assert(sizeof(icons)/sizeof(icons[0]) == kNetActionRows, "Settings icon row mapping");
    if (idx >= 0 && idx < kNetActionRows) setSettingsIcon(item,*icons[idx],idx==s_netActionSel);
    return item;
}

// Native list row index, including the optional update notice.
static int selectedIconRow() {
  switch (s_sub) {
    case SUB_MAIN: return s_sel + (s_updateNotice ? 1 : 0);
    case SUB_WIFI_MENU: return s_wifiMenuSel;
    case SUB_SOUND_MENU: return s_soundMenuSel;
    case SUB_SLEEP_MENU: return s_sleepMenuSel;
    case SUB_SENSORS_MENU: return s_sensorsMenuSel;
    case SUB_MUSIC_OUTPUT: return s_musicOutSel;
    case SUB_WIFI_NETS: return core::secrets::wifiNetworkCount() ? s_wifiNetSel : -1;
    case SUB_WIFI_NET_ACTION: return s_netActionSel;
    default: return -1;
  }
}

static ui::ListItem selectedIconItem(int index) {
  switch (s_sub) {
    case SUB_MAIN: return settingsMainItemFn(index,nullptr);
    case SUB_WIFI_MENU: return settingsWifiMenuItemFn(index,nullptr);
    case SUB_SOUND_MENU: return settingsSoundMenuItemFn(index,nullptr);
    case SUB_SLEEP_MENU: return settingsSleepMenuItemFn(index,nullptr);
    case SUB_SENSORS_MENU: return settingsSensorsMenuItemFn(index,nullptr);
    case SUB_MUSIC_OUTPUT: return settingsMusicItemFn(index,nullptr);
    case SUB_WIFI_NETS: return settingsWifiItemFn(index,nullptr);
    case SUB_WIFI_NET_ACTION: return settingsNetActionItemFn(index,nullptr);
    default: return {};
  }
}

static void applySettingsMainListLayout() {
  s_mainList.rowH = settings_layout::kSettingsListRowH;
  s_mainList.rowPitch = settings_layout::kSettingsListRowPitch;
  s_mainList.topPad = settings_layout::kSettingsListTopPad;
  s_mainList.leftX = settings_layout::kSettingsListLeftX;
  s_mainList.scrollbarW = settings_layout::kSettingsListScrollbarW;
  s_mainList.scrollbarPad = settings_layout::kSettingsListScrollbarPad;
  s_mainList.scrollbarRight = settings_layout::kSettingsListScrollbarRight;
}

static void applySettingsSubListLayout(ui::ListView& list) {
  list.rowH = settings_layout::kSettingsSubListRowH;
  list.rowPitch = settings_layout::kSettingsSubListRowPitch;
  list.topPad = settings_layout::kSettingsSubListTopPad;
  list.leftX = settings_layout::kSettingsSubListLeftX;
  list.scrollbarW = settings_layout::kSettingsSubListScrollbarW;
  list.scrollbarPad = settings_layout::kSettingsSubListScrollbarPad;
  list.scrollbarRight = settings_layout::kSettingsSubListScrollbarRight;
}

static bool cleanMenuScreen();
static bool scrollSettingsList(ui::ListView& list, int& selected, int count, int steps) {
  list.totalItems = count;
  list.selected = selected;
  list.scroll(steps);
  if (list.selected == selected) return false;
  selected = list.selected;
  // Four-row menus repaint only the rows the focus change touches.
  if (!cleanMenuScreen()) { s_needRedraw = true; hal::display::markAllDirty(); }
  return true;
}

static void finishValueEdit() {
  if(!s_valueEditing) return;
  if(s_sub==SUB_SLEEP_MENU) {
    core::sleep_timer::setEnabled(s_valueDraft); updateSleepLabel();
  } else if(s_sel==ROW_RECIPE_ALERTS) {
    if(!services::automation::setRecipeAlertsEnabled(s_valueDraft)) {
      snprintf(s_recipeLabel,sizeof(s_recipeLabel),"Recipe alerts save failed");
    } else updateRecipeLabel();
  } else if(s_sel==ROW_HAPTICS) {
    if(!services::vibration::setHapticsEnabled(s_valueDraft)) {
      snprintf(s_hapticsLabel,sizeof(s_hapticsLabel),"Haptics save failed");
    } else updateHapticsLabel();
  } else if(s_sel==ROW_SERVER) {
    const bool ok = services::agent_transport::selectServerMode(static_cast<core::secrets::ServerMode>(s_valueDraft));
    updateServerLabel();
    if (!ok) snprintf(s_serverLabel,sizeof(s_serverLabel),"Server save failed");
  } else if(s_sel==ROW_OTA_CHANNEL) {
    const bool ok = services::ota_client::setReleaseChannel(static_cast<services::ota_client::ReleaseChannel>(s_valueDraft));
    updateOtaChannelLabel();
    if (!ok) snprintf(s_otaChannelLabel, sizeof(s_otaChannelLabel), "Updates: %s", services::ota_client::lastError());
  }
  s_valueEditing=false; s_needRedraw=true;
}
static void beginValueEdit() {
  if (core::release_policy::productionOnly && s_sub != SUB_SLEEP_MENU &&
      s_sel == ROW_SERVER) {
    // These are informational rows on production images, not selectable modes.
    s_needRedraw = true;
    return;
  }
  s_valueDraft=s_sub==SUB_SLEEP_MENU?core::sleep_timer::enabled():
      s_sel==ROW_RECIPE_ALERTS?services::automation::recipeAlertsEnabled():
      s_sel==ROW_HAPTICS?services::vibration::hapticsEnabled():
      s_sel==ROW_SERVER?static_cast<int>(core::secrets::serverMode()):
      static_cast<int>(services::ota_client::releaseChannel());
  s_valueEditing=true; s_valueBlink=true; s_valueBlinkMs=millis(); s_needRedraw=true;
  sfx::play(sfx::kSfxAlarmOpen);
}

static void finishBrightness(bool cancelFailed = false) {
  if (cancelFailed && s_brightnessSaveFailed) {
    services::screen_brightness::discard();
    showMain();
    return;
  }
  if (services::screen_brightness::save()) {
    showMain();
  } else {
    s_brightnessSaveFailed = true;
    s_needRedraw = true;
    hal::display::markAllDirty();
  }
}

void onInput(hal::input::InputEvent ev) {
  using ET = hal::input::EventType;
  if (s_sub == SUB_FILE_SYNC && ui::nav::isEnterTap(ev)) { requestFileSync(); return; }
  if(s_sub==SUB_UPLOADS) {
    if(ev.type==ET::Scroll && ev.delta) {
      refreshUploadView();
      if(s_uploadEditing && s_uploadView.count) {
        const int count=s_uploadView.count;
        const int index=(s_uploadView.index+ev.delta%count+count)%count;
        s_uploadView=settingsUploadQueue().view(nullptr,index);
        strlcpy(s_uploadId,s_uploadView.item.id,sizeof(s_uploadId));
      } else s_uploadField=(s_uploadField+ev.delta%5+5)%5;
      s_uploadNotice[0]=0; s_needRedraw=true;
      sfx::play(sfx::kSfxAlarmNavigate); return;
    }
    if(ui::nav::isBackTap(ev) && s_uploadEditing) {
      s_uploadEditing=false; s_needRedraw=true; sfx::play(sfx::kSfxAlarmNavigate); return;
    }
    if(ui::nav::isEnterTap(ev)) {
      // Use the displayed stable ID; never substitute another item for a stale selection.
      if(s_uploadField==0) {
        refreshUploadView();
        if(s_uploadView.count) { s_uploadEditing=!s_uploadEditing; s_uploadBlink=true; }
        else uploadNotice("No queued items");
      } else if(s_uploadField==1) {
        const auto result=settingsUploadQueue().forceSend(s_uploadId);
        uploadNotice(result==UploadQueue::ForceResult::Scheduled?"Attempt requested":
                     result==UploadQueue::ForceResult::Busy?"Another send is pending":
                     result==UploadQueue::ForceResult::AccountRequired?"Connect account first":
                     result==UploadQueue::ForceResult::StorageUnavailable?"Cannot save request":
                     result==UploadQueue::ForceResult::AlreadyUploading?"Already uploading":"Item no longer queued");
      } else if (s_uploadField == 2) {
        const bool reset=settingsUploadQueue().resetRetryHistory();
        uploadNotice(reset?"Retry history reset. Files kept.":"No queued items");
      } else if (s_uploadField == 3) {
        requestFileSync();
        ::scene::switchTo(&app, &kScreenSettingsFileSync);
      } else if (!apps::media_adoption::offerFromSettings()) {
        uploadNotice(services::photo_upload_backlog::adoptionPending()?"Applying your last answer":"No unsynced photos found");
      }
      sfx::play(s_uploadField==0?sfx::kSfxAlarmOpen:sfx::kSfxAlarmSave);
      s_needRedraw=true; return;
    }
  }
  if(s_valueEditing) {
    if(ev.type==ET::Scroll && ev.delta) {
      if (s_sub != SUB_SLEEP_MENU && s_sel == ROW_OTA_CHANNEL)
        s_valueDraft = (s_valueDraft + ev.delta % 3 + 3) % 3;
      else if (s_sub != SUB_SLEEP_MENU && s_sel == ROW_SERVER) {
        if (core::release_policy::stagingBuild) s_valueDraft = (s_valueDraft + ev.delta % 3 + 3) % 3;
        else if (abs(ev.delta)%2) s_valueDraft = s_valueDraft == 0 ? 2 : 0;
      } else if(abs(ev.delta)%2) s_valueDraft=!s_valueDraft;
      sfx::play(sfx::kSfxAlarmNavigate); s_needRedraw=true;
    } else if(ui::nav::isEnterTap(ev) || ui::nav::isBackTap(ev)) finishValueEdit();
    return;
  }

  if (ev.type == ET::Scroll && ev.delta != 0) {
    const int steps = ev.delta;
    if(s_sub==SUB_SIGN_OUT) {
      // Down moves to Sign out, up back to Stay signed in; no wrap-around.
      const bool yes = steps > 0;
      if (yes != s_signOutYes) { s_signOutYes = yes; s_needRedraw = true; sfx::play(sfx::kSfxAlarmNavigate); }
    } else if(s_sub==SUB_ABOUT) {
      s_aboutList.scroll(steps); s_needRedraw=true; sfx::play(sfx::kSfxAlarmNavigate);
    } else if (s_sub == SUB_MAIN) {
      s_mainList.totalItems = mainRowCount() + (s_updateNotice ? 1 : 0);
      s_mainList.selected = s_sel + (s_updateNotice ? 1 : 0);
      s_mainList.scroll(steps);
      s_sel = s_mainList.selected - (s_updateNotice ? 1 : 0);
      // SUB_MAIN is a four-row menu: its view repaints the touched rows.
    } else if (s_sub == SUB_WIFI_MENU) {
      scrollSettingsList(s_wifiMenuList, s_wifiMenuSel, kWifiRows, steps);
    } else if (s_sub == SUB_SOUND_MENU) {
      scrollSettingsList(s_soundMenuList, s_soundMenuSel, kSoundRows, steps);

    } else if (s_sub == SUB_SLEEP_MENU) {
      scrollSettingsList(s_sleepMenuList, s_sleepMenuSel, kSleepRows, steps);
    } else if (s_sub == SUB_SLEEP_TIMER) {
      sfx::play(sfx::kSfxAlarmNavigate);
      if(!s_sleepEditing) { s_sleepField=(s_sleepField+steps%3+3)%3; s_needRedraw=true; hal::display::markAllDirty(); return; }
      s_sleepTimerDraft = static_cast<uint32_t>(constrain(
          static_cast<int>(s_sleepTimerDraft) + steps * (s_sleepField==0?60:1),
          static_cast<int>(core::sleep_timer::kMinSeconds),
          static_cast<int>(core::sleep_timer::kMaxSeconds)));
      s_sleepSaveFailed = false;
      s_needRedraw = true;
      hal::display::markAllDirty();
    } else if (s_sub == SUB_SENSORS_MENU) {
      scrollSettingsList(s_sensorsMenuList, s_sensorsMenuSel, kSensorRows, steps);
    } else if (s_sub == SUB_BRIGHTNESS) {
      const int previous = services::screen_brightness::percent();
      services::screen_brightness::set(previous - steps * 5);
      if (previous != services::screen_brightness::percent()) {
        s_brightnessSaveFailed = false;
        services::vibration::navigationFeedback(services::vibration::Cue::Scroll);
        sfx::play(sfx::kSfxMenuTick);
        s_needRedraw = true;
      }
    } else if (s_sub == SUB_SFX_VOLUME) {
      const int next = constrain(sfx::volume() - steps * 5, 0, 100);
      if (next != sfx::volume()) {
        sfx::setVolume(next);
        services::vibration::navigationFeedback(services::vibration::Cue::Scroll);
        sfx::play(sfx::kSfxMenuTick);
        s_needRedraw = true;
        hal::display::markAllDirty();
      }
    } else if (s_sub == SUB_MUSIC_OUTPUT) {
      s_musicList.totalItems = kMusicOutRows;
      s_musicList.selected   = s_musicOutSel;
      s_musicList.scroll(steps);
      if (s_musicList.selected != s_musicOutSel) {
        s_musicOutSel = s_musicList.selected;
        // Browsing does not change the active route; C applies the highlighted row.
        s_needRedraw = true;
        hal::display::markAllDirty();
      }
    } else if (s_sub == SUB_WIFI_NETS) {
      const int n = core::secrets::wifiNetworkCount();
      if (n > 0) {
        s_wifiList.totalItems = n;
        s_wifiList.selected   = s_wifiNetSel;
        s_wifiList.scroll(steps);
        s_wifiNetSel = s_wifiList.selected;
        s_needRedraw = true;
        hal::display::markAllDirty();
      }
    } else if (s_sub == SUB_WIFI_NET_ACTION) {
      s_netActionList.totalItems = kNetActionRows;
      s_netActionList.selected   = s_netActionSel;
      s_netActionList.scroll(steps);
      s_netActionSel = s_netActionList.selected;
      s_needRedraw = true;
      hal::display::markAllDirty();
    }
    return;
  }

  if (s_sub == SUB_SLEEP_TIMER && ev.type == ET::ButtonB_Tap) {
    s_sleepTimerDraft = core::sleep_timer::kDefaultSeconds;
    s_sleepSaveFailed = false;
    s_needRedraw = true;
    hal::display::markAllDirty();
    return;
  }

  if (ui::nav::isEnterTap(ev)) {
    if (s_sub == SUB_SLEEP_TIMER) {
      if(s_sleepField<2) { sfx::play(sfx::kSfxAlarmNavigate); s_sleepEditing=!s_sleepEditing; s_sleepBlink=true; s_sleepBlinkMs=millis(); s_needRedraw=true; hal::display::markAllDirty(); return; }
      if (core::sleep_timer::save(s_sleepTimerDraft)) {
        showSleepMenu();
      } else {
        s_sleepSaveFailed = true;
        s_needRedraw = true;
        hal::display::markAllDirty();
      }
      return;
    }
    if (s_sub == SUB_WIFI_MENU) {
      if (s_wifiMenuSel == WIFI_QR || s_wifiMenuSel == WIFI_AUDIO || s_wifiMenuSel == WIFI_HELP) {
        s_resumeSub = SUB_WIFI_MENU;
        s_preserveMainSelection = true;
        if(s_wifiMenuSel == WIFI_QR) NavHandler::instance().push(&apps::wifi_phone::app);  // QR stays on C there
        else if(s_wifiMenuSel == WIFI_AUDIO) apps::wifi_setup::beginAudio();
        else apps::tutorial::beginWifiSetup();
      } else {
        showWifiNetworks(true);
      }
      return;
    }
    if (s_sub == SUB_SOUND_MENU) {
      if (s_soundMenuSel == SOUND_MUSIC_OUTPUT) {
        showMusicOutput();
      } else if (s_soundMenuSel == SOUND_SFX_VOLUME) {
        showSfxVolume();
      }
      return;
    }
    if (s_sub == SUB_SLEEP_MENU) {
      if (s_sleepMenuSel == SLEEP_TOGGLE) {
        beginValueEdit();
      } else if (s_sleepMenuSel == SLEEP_TIMER) {
        showSleepTimer();
      } else if (s_sleepMenuSel == SLEEP_DEFAULT) {
        s_sleepSaveFailed = !core::sleep_timer::save(core::sleep_timer::kDefaultSeconds);
        updateSleepLabel();
        s_needRedraw = true;
        hal::display::markAllDirty();
      } else {
        services::doBatterySleep();
      }
      return;
    }
    if (s_sub == SUB_SENSORS_MENU) {
      s_resumeSub = SUB_SENSORS_MENU;
      s_preserveMainSelection = true;
      if (s_sensorsMenuSel == SENSOR_IMU_CALIBRATION) {
        NavHandler::instance().push(&apps::imu_calibration_app::app);
      } else {
        NavHandler::instance().push(&apps::hardware_test::app);
      }
      return;
    }
    if (s_sub == SUB_MUSIC_OUTPUT) {
      services::audio_output::selectAndSave(musicOutRouteFromRow(s_musicOutSel));
      s_needRedraw=true; sfx::play(sfx::kSfxAlarmSave);
      return;
    }
    if (s_sub == SUB_BRIGHTNESS) { finishBrightness(); return; }
    if (s_sub == SUB_SFX_VOLUME) {
      sfx::saveVolume();
      showSoundMenu();
      return;
    }
    if (s_sub == SUB_WIFI_NETS) {
      const int n = core::secrets::wifiNetworkCount();
      if (n <= 0 || s_wifiNetSel < 0 || s_wifiNetSel >= n) return;
      showNetworkAction();
      return;
    }
    if (s_sub == SUB_WIFI_NET_ACTION) {
      const int n = core::secrets::wifiNetworkCount();
      if (s_wifiNetSel < 0 || s_wifiNetSel >= n) {
        showWifiNetworks(false);
        return;
      }
      if (s_netActionSel == 0) {
        // Connect — shared deferred (Core 0) bring-up + join path. Calling
        // hal::wifi::connect() inline here (UI core) fails to re-init the radio
        // off Core 0; connectSaved() routes it through the wifi_mgr task.
        const char* ssid = core::secrets::wifiNetworkSSID(s_wifiNetSel);
        services::wifi_provision::connectSaved(ssid);
      } else {
        // Delete
        (void)services::wifi_provision::forgetSaved(s_wifiNetSel);
        if (s_wifiNetSel >= core::secrets::wifiNetworkCount()) {
          s_wifiNetSel = core::secrets::wifiNetworkCount() - 1;
          if (s_wifiNetSel < 0) s_wifiNetSel = 0;
        }
        s_wifiList.selected = s_wifiNetSel;
      }
      showWifiNetworks(false);
      return;
    }
    if(s_sub == SUB_SIGN_OUT) {
      if (!s_signOutYes) { showMain(); return; }
      const auto result = services::account_info::signOut();
      if (result == services::account_info::SignOutResult::SignedOut) { showMain(); return; }
      s_signOutError = result == services::account_info::SignOutResult::Busy
          ? "Device busy. Try again." : "Save failed. Try again.";
      s_needRedraw = true;
      return;
    }
    if(s_sub == SUB_ABOUT) return;
    switch (s_sel) {
      case ROW_WIFI:
        showWifiMenu();
        return;
      case ROW_CONNECT_APP:
        s_resumeSub=SUB_MAIN;s_preserveMainSelection=true;
        NavHandler::instance().push(&apps::connect_phone::app);return;
      case ROW_APP_DOWNLOADER:
        s_resumeSub=SUB_MAIN;s_preserveMainSelection=true;
        NavHandler::instance().push(&apps::app_store::app);return;
      case ROW_MANAGE_APPS:
        s_resumeSub=SUB_MAIN;s_preserveMainSelection=true;
        NavHandler::instance().push(&apps::custom_apps_settings::app);return;
      case ROW_UPLOADS:
        showUploads();
        return;
      case ROW_SOUND:
        showSoundMenu();
        return;
      case ROW_BRIGHTNESS:
        showBrightness();
        return;
      case ROW_RECIPE_ALERTS: beginValueEdit(); return;
      case ROW_HAPTICS: beginValueEdit(); return;
      case ROW_REPLAY_TUTORIAL:
        apps::tutorial::replay();
        return;
      case ROW_SERVER: beginValueEdit(); return;
      case ROW_SLEEP:
        showSleepMenu();
        return;
      case ROW_SENSORS:
        showSensorsMenu();
        return;
      case ROW_OTA_CHANNEL:
        if (!services::ota_client::publicChannelOnly()) beginValueEdit();
        return;
      case -1: // Conditional update notice uses the existing signed installer.
      case ROW_UPDATE_FW:
        s_resumeSub = SUB_MAIN;
        s_preserveMainSelection = true;
        NavHandler::instance().push(&apps::ota_update::app);
        return;
      case ROW_REBOOT:
        ESP.restart();
        return;
      case ROW_ABOUT:
        showAbout();
        return;
      case ROW_SIGN_OUT:
        if (s_sel >= mainRowCount()) return;  // not listed while signed out
        ::scene::switchTo(&app, &kScreenSettingsSignOut);
        return;
      default:
        return;
    }
  }

  if (ui::nav::isBackTap(ev)) {
    if (s_sub == SUB_FILE_SYNC) { showUploads(); return; }
    if (s_sub == SUB_SLEEP_TIMER) {
      if(s_sleepEditing) { s_sleepEditing=false; s_needRedraw=true; hal::display::markAllDirty(); return; }
      showSleepMenu();
      return;
    }
    if (s_sub == SUB_WIFI_NET_ACTION) {
      showWifiNetworks(false);
      return;
    }
    if (s_sub == SUB_WIFI_NETS) {
      showWifiMenu();
      return;
    }
    if (s_sub == SUB_MUSIC_OUTPUT) { showSoundMenu(); return; }
    if (s_sub == SUB_BRIGHTNESS) { finishBrightness(true); return; }
    if (s_sub == SUB_SFX_VOLUME) {
      sfx::saveVolume();
      showSoundMenu();
      return;
    }
    if (s_sub != SUB_MAIN) {
      showMain();
      return;
    }
    NavHandler::instance().pop();
  }
}

static void buildSettingsScene(ui::scene::Scene& scene, int16_t width, int16_t height, Sub sub) {
  const bool physicalSurface = width==ui::safe_area::kWidth && height==ui::safe_area::kHeight;
  scene.clear();
  ui::scene::Builder b(scene, width, height);
  if (sub != SUB_MAIN) b.clearContent(kUiBg);

  switch (sub) {
    case SUB_MAIN: {
      scene.addRect("content.bg",
                    {settings_layout::kSettingsContentBgX,
                     settings_layout::kSettingsContentBgY,
                     settings_layout::kSettingsContentBgW,
                     settings_layout::kSettingsContentBgH},
                    kUiBg, settings_layout::kSettingsContentBgRadius,
                    settings_layout::kSettingsContentBgZ);
      applySettingsMainListLayout();
      s_mainList.totalItems = mainRowCount() + (s_updateNotice ? 1 : 0);
      s_mainList.selected = s_sel + (s_updateNotice ? 1 : 0);
      s_mainList.buildScene(scene,
                            settings_layout::kSettingsListAreaX,
                            settings_layout::kSettingsListAreaY,
                            settings_layout::kSettingsListAreaW,
                            settings_layout::kSettingsListAreaH,
                            settingsMainItemFn, nullptr,
                            kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);
      break;
    }
    case SUB_WIFI_MENU: {

      applySettingsSubListLayout(s_wifiMenuList);
      s_wifiMenuList.totalItems = kWifiRows;
      s_wifiMenuList.selected = s_wifiMenuSel;
      s_wifiMenuList.buildScene(scene,
                                settings_layout::kSettingsSubListAreaX,
                                settings_layout::kSettingsSubListAreaY,
                                settings_layout::kSettingsSubListAreaW,
                                settings_layout::kSettingsSubListAreaH,
                                settingsWifiMenuItemFn, nullptr,
                                kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);
      break;
    }
    case SUB_SOUND_MENU: {

      applySettingsSubListLayout(s_soundMenuList);
      s_soundMenuList.totalItems = kSoundRows;
      s_soundMenuList.selected = s_soundMenuSel;
      s_soundMenuList.buildScene(scene,
                                 settings_layout::kSettingsSubListAreaX,
                                 settings_layout::kSettingsSubListAreaY,
                                 settings_layout::kSettingsSubListAreaW,
                                 settings_layout::kSettingsSubListAreaH,
                                 settingsSoundMenuItemFn, nullptr,
                                 kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);
      break;
    }
    case SUB_MUSIC_OUTPUT: {

      applySettingsSubListLayout(s_musicList);
      s_musicList.totalItems = kMusicOutRows;
      s_musicList.selected   = s_musicOutSel;
      s_musicList.buildScene(scene,
                             settings_layout::kSettingsSubListAreaX,
                             settings_layout::kSettingsSubListAreaY,
                             settings_layout::kSettingsSubListAreaW,
                             settings_layout::kSettingsSubListAreaH,
                             settingsMusicItemFn, &s_musicOutSel,
                             kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);

      break;
    }
    case SUB_BRIGHTNESS: {
      char value[8];
      snprintf(value, sizeof(value), "%d%%", services::screen_brightness::percent());
      scene.addLabel("brightness.title",{14,52,(int16_t)(width-28),24},"Screen brightness",kUiFg,kUiBg,2,ui::scene::TextAlign::MiddleCenter,2);
      scene.addLabel("brightness.value",{14,92,(int16_t)(width-28),40},value,kUiFg,kUiBg,3,ui::scene::TextAlign::MiddleCenter,2);
      scene.addProgressBar("brightness.level",{24,154,(int16_t)(width-48),12},services::screen_brightness::percent(),100,kUiPanel,kUiAccent,3,2);
      if (s_brightnessSaveFailed) scene.addLabel("brightness.error",{12,196,(int16_t)(width-24),16},
          "Save failed. C: retry / A: cancel",
          kUiFg,kUiBg,1,ui::scene::TextAlign::MiddleCenter,2);
      break;
    }
    case SUB_SFX_VOLUME: {
      char value[20];
      snprintf(value, sizeof(value), "Volume: %d%%", sfx::volume());

      scene.addLabel("sfx.title",{14,52,(int16_t)(width-28),24},"Sound effects",kUiFg,kUiBg,2,ui::scene::TextAlign::MiddleCenter,2);
      scene.addLabel("sfx.value",{14,92,(int16_t)(width-28),40},value,kUiFg,kUiBg,3,ui::scene::TextAlign::MiddleCenter,2);
      scene.addProgressBar("sfx.volume",{24,154,(int16_t)(width-48),12},sfx::volume(),100,kUiPanel,kUiAccent,3,2);

      break;
    }
    case SUB_WIFI_NETS: {
      const int n = core::secrets::wifiNetworkCount();

      if (n == 0) {
        b.statusLine("wifi.empty.0", "No saved networks.", kUiMuted);
        b.statusLine("wifi.empty.1", "Use 'WiFi Setup' to add one.", kUiMuted);
      } else {
        applySettingsSubListLayout(s_wifiList);
        s_wifiList.totalItems = n;
        s_wifiList.selected = s_wifiNetSel;
        s_wifiList.buildScene(scene,
                              settings_layout::kSettingsSubListAreaX,
                              settings_layout::kSettingsSubListAreaY,
                              settings_layout::kSettingsSubListAreaW,
                              settings_layout::kSettingsSubListAreaH,
                              settingsWifiItemFn, nullptr,
                              kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);
      }
      break;
    }
    case SUB_WIFI_NET_ACTION: {
      const char* ssid = core::secrets::wifiNetworkSSID(s_wifiNetSel);
      b.panelHeader("network.title", ssid && ssid[0] ? ssid : "Network");
      applySettingsSubListLayout(s_netActionList);
      s_netActionList.totalItems = kNetActionRows;
      s_netActionList.selected   = s_netActionSel;
      s_netActionList.buildScene(scene,
                                 settings_layout::kSettingsSubListAreaX,
                                 settings_layout::kSettingsSubListAreaY + settings_layout::kSettingsNetworkActionHeaderH,
                                 settings_layout::kSettingsSubListAreaW,
                                 settings_layout::kSettingsSubListAreaH - settings_layout::kSettingsNetworkActionHeaderH,
                                 settingsNetActionItemFn, nullptr,
                                 kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);
      break;
    }
    case SUB_SLEEP_MENU: {

      applySettingsSubListLayout(s_sleepMenuList);
      s_sleepMenuList.totalItems = kSleepRows;
      s_sleepMenuList.selected = s_sleepMenuSel;
      s_sleepMenuList.buildScene(scene,
                                 settings_layout::kSettingsSubListAreaX,
                                 settings_layout::kSettingsSubListAreaY,
                                 settings_layout::kSettingsSubListAreaW,
                                 settings_layout::kSettingsSubListAreaH,
                                 settingsSleepMenuItemFn, nullptr,
                                 kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);

      break;
    }
    case SUB_SLEEP_TIMER: {
      char minutes[8],seconds[8];
      snprintf(minutes,sizeof(minutes),"%02lu",(unsigned long)(s_sleepTimerDraft/60));
      snprintf(seconds,sizeof(seconds),"%02lu",(unsigned long)(s_sleepTimerDraft%60));
      scene.addLabel("sleep.caption",{14,48,(int16_t)(width-28),24},"Minutes : Seconds",kUiFg,kUiBg,2,ui::scene::TextAlign::MiddleCenter,2);
      ui::editField(scene,physicalSurface,"sleep.minutes",{(int16_t)(width/2-72),90,60,44},minutes,s_sleepField==0,s_sleepEditing,s_sleepBlink,4);
      scene.addLabel("sleep.colon",{(int16_t)(width/2-12),90,24,44},":",kUiFg,kUiBg,4,ui::scene::TextAlign::MiddleCenter,2);
      ui::editField(scene,physicalSurface,"sleep.seconds",{(int16_t)(width/2+12),90,60,44},seconds,s_sleepField==1,s_sleepEditing,s_sleepBlink,4);
      ui::editField(scene,physicalSurface,"sleep.save",{14,166,(int16_t)(width-28),32},"Save",s_sleepField==2,false,true);
      if(s_sleepSaveFailed) scene.addLabel("sleep.error",{14,206,(int16_t)(width-28),20},"Save failed. Retry.",kUiFg,kUiBg,2,ui::scene::TextAlign::MiddleCenter,2);
      break;
    }
    case SUB_SENSORS_MENU: {

      applySettingsSubListLayout(s_sensorsMenuList);
      s_sensorsMenuList.totalItems = kSensorRows;
      s_sensorsMenuList.selected = s_sensorsMenuSel;
      s_sensorsMenuList.buildScene(scene,
                                   settings_layout::kSettingsSubListAreaX,
                                   settings_layout::kSettingsSubListAreaY,
                                   settings_layout::kSettingsSubListAreaW,
                                   settings_layout::kSettingsSubListAreaH,
                                   settingsSensorsMenuItemFn, nullptr,
                                   kUiSelBg, kUiSelFg, kUiBg, kUiPanel, kUiFg);
      break;
    }
    case SUB_SIGN_OUT: {
      // Scene mirror of drawSignOut() for preview tooling; the device paints
      // the full-panel choice list directly.
      char account[96]; signOutAccountValue(account,sizeof(account));
      ui::choice_list::Row rows[ui::choice_list::kRows];
      signOutRows(account,rows);
      ui::choice_list::buildScene(scene,"signout",width,height,rows);
      break;
    }
    case SUB_ABOUT: {
      const auto account=services::account_info::snapshot();
      char rows[7][128];
      snprintf(rows[0],sizeof(rows[0]),"Firmware: %s",OTA_FIRMWARE_VERSION);
      snprintf(rows[1],sizeof(rows[1]),"Account: %s",account.name);
      snprintf(rows[2],sizeof(rows[2]),"Build: %s",services::ota_client::buildKindName());
      snprintf(rows[3],sizeof(rows[3]),"Board: %s",OTA_HARDWARE_ID);
      snprintf(rows[4],sizeof(rows[4]),"Updates: Ask first");
      snprintf(rows[5],sizeof(rows[5]),"API key: %s",core::secrets::backendConfig().apiKey[0]?"Configured":"Not set");
      if (core::release_policy::stagingBuild) snprintf(rows[6],sizeof(rows[6]),"Firmware: Staging");
      applySettingsSubListLayout(s_aboutList);s_aboutList.totalItems=core::release_policy::stagingBuild?7:6;
      s_aboutList.buildScene(scene,settings_layout::kSettingsSubListAreaX,
          settings_layout::kSettingsSubListAreaY,settings_layout::kSettingsSubListAreaW,
          settings_layout::kSettingsSubListAreaH,
          [](int index,void* data)->ui::ListItem {ui::ListItem item;item.label=static_cast<char(*)[128]>(data)[index];item.fg=kUiFg;item.opensScreen=false;return item;},rows,
          kUiSelBg,kUiSelFg,kUiBg,kUiPanel,kUiFg);
      break;
    }
    case SUB_FILE_SYNC: {
      services::device_fs::SyncStatus status;
      services::device_fs::getSyncStatus(status);
      b.panelHeader("Sync to web");
      if (s_fileSyncError) b.statusLine("sync.error", s_fileSyncError, kUiMuted);
      else if (!hal::wifi::connected()) b.statusLine("sync.wifi", "Waiting for WiFi", kUiMuted);
      else if (!core::secrets::hasDeviceToken()) b.statusLine("sync.auth", "Registering device...", kUiMuted);
      else {
        b.statusLine("sync.phase", status.phase, kUiFg);
        b.statusLine("sync.detail", status.detail, kUiMuted);
        b.progressBar("sync.progress", status.value, status.max);
      }
      b.footer("sync.footer", "C: Sync   LB: Back");
      break;
    }
    case SUB_UPLOADS: {
      refreshUploadView();
      const auto& v=s_uploadView;
      const auto counts=v.counts;
      const bool failed=v.index>=0 && v.item.status==QSTATUS_FAILED;
      const bool hasError=v.index>=0 && v.item.lastError[0] && v.item.status!=QSTATUS_UPLOADING;
      const uint16_t cardBg=hasError?kUiErrorBg:kUiBg;
      const auto server=core::secrets::serverMode();
      char title[32],metric[12],name[40],state[80],position[24];
      snprintf(title,sizeof(title),"UPLOADS  /  %s",core::secrets::serverModeName(server));
      scene.addLabel("uploads.title",{16,38,(int16_t)(width-32),20},title,kUiFg,kUiBg,2,ui::scene::TextAlign::TopLeft,2);
      scene.addRect("uploads.rule",{16,63,(int16_t)(width-32),1},kUiPanel,0,2);
      const int16_t metricX[3]={24,112,200};
      const int metricCount[3]={counts.pending,counts.active,counts.failed};
      const char* const metricName[3]={"WAITING","SENDING","FAILED"};
      for(int i=0;i<3;++i) {
        char id[32];
        snprintf(metric,sizeof(metric),"%d",metricCount[i]);
        snprintf(id,sizeof(id),"uploads.metric.%d",i);
        scene.addLabel(id,{metricX[i],72,64,25},metric,kUiFg,kUiBg,2,ui::scene::TextAlign::TopLeft,2);
        snprintf(id,sizeof(id),"uploads.caption.%d",i);
        scene.addLabel(id,{metricX[i],100,70,12},metricName[i],kUiMuted,kUiBg,1,ui::scene::TextAlign::TopLeft,2);
      }
      // The upload service has no byte count. Show a truthful activity state
      // instead of a progress bar that would imply measured completion.
      const bool online=hal::wifi::connected();
      const bool configured=core::secrets::backendConfig().apiKey[0];
      if(v.index<0) strlcpy(name,"Nothing to send",sizeof(name));
      else if(strlen(v.item.fileName)>17) snprintf(name,sizeof(name),"%.14s...",v.item.fileName);
      else strlcpy(name,v.item.fileName,sizeof(name));
      if(!v.count) strlcpy(state,"Photos and recordings appear here",sizeof(state));
      else if(failed) snprintf(state,sizeof(state),"Stopped: %.32s",v.item.lastError);
      else if(v.item.status==QSTATUS_UPLOADING) strlcpy(state,"Sending to your account",sizeof(state));
      else if(!online) strlcpy(state,"Waiting for WiFi",sizeof(state));
      else if(!configured) strlcpy(state,"Pair device in WiFi Setup",sizeof(state));
      else if(!strcmp(v.item.lastError,"HTTP 401") || !strcmp(v.item.lastError,"HTTP 403"))
        strlcpy(state,"Account rejected - pair in WiFi Setup",sizeof(state));
      else if(v.paused) strlcpy(state,"Paused while Kami is busy",sizeof(state));
      else if(v.forced) strlcpy(state,"Send requested",sizeof(state));
      else if(v.waitMs) snprintf(state,sizeof(state),"%.28s | Retry %lus",
          v.item.lastError[0]?v.item.lastError:"Waiting",(unsigned long)(v.waitMs/1000u));
      else if(hasError) snprintf(state,sizeof(state),"%.28s | Retry pending",v.item.lastError);
      else strlcpy(state,"Ready to send",sizeof(state));
      auto* card=scene.addRect("uploads.card",{12,120,(int16_t)(width-24),60},cardBg,8,1);
      if(card) {card->strokeColor=kUiPanel;card->strokeWidth=1;}
      scene.addLabel("uploads.file",{24,128,(int16_t)(width-48),24},name,kUiFg,cardBg,2,ui::scene::TextAlign::TopLeft,2);
      scene.addLabel("uploads.state",{24,157,(int16_t)(width-48),18},state,hasError?kUiFg:kUiMuted,cardBg,1,ui::scene::TextAlign::TopLeft,2);
      if(v.count) {
        snprintf(position,sizeof(position),"%d / %d",v.index+1,v.count);
        scene.addLabel("uploads.position",{static_cast<int16_t>(width-65),110,50,12},position,kUiMuted,kUiBg,1,ui::scene::TextAlign::TopLeft,2);
      }
      // 5th action: files captured by another account, including ones this account
      // declined (spec: media-sync-ownership, "Finding declined photos again").
      const char* const actions[]={"Browse files","Send file now","Reset retries","Sync web files",
                                   "Search for unsynced photos"};
      const char* action=s_uploadEditing?"Turn file  C done":actions[s_uploadField];
      auto* actionCard=scene.addRect("uploads.action",{12,188,(int16_t)(width-24),32},kUiBg,6,1);
      if(actionCard) {actionCard->strokeColor=kUiFg;actionCard->strokeWidth=1;}
      // "Search for unsynced photos" is 279 px at size 2 (row: 212 px); the user chose
      // to keep the wording at size 1 (156 px x 8 px), centred in the 25 px row.
      const bool smallAction=!s_uploadEditing&&s_uploadField==4;
      scene.addLabel("uploads.action.label",{24,(int16_t)(smallAction?200:192),(int16_t)(width-68),(int16_t)(smallAction?10:25)},
                     action,kUiFg,kUiBg,smallAction?1:2,ui::scene::TextAlign::TopLeft,2);
      if(!s_uploadEditing) {
        snprintf(position,sizeof(position),"%d/5",s_uploadField+1);
        scene.addLabel("uploads.action.index",{static_cast<int16_t>(width-45),195,32,17},position,kUiMuted,kUiBg,1,ui::scene::TextAlign::TopLeft,2);
      }
      const bool notice=s_uploadNotice[0] && millis()-s_uploadNoticeMs<3500u;
      scene.addLabel("uploads.hint",{16,224,(int16_t)(width-32),13},
          notice?s_uploadNotice:failed?"Fix error, then use Send file now.":"Turn: action   C: select   LB: back",kUiMuted,kUiBg,1,ui::scene::TextAlign::TopLeft,2);
      break;
    }
  }

}

static void buildMainScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_MAIN);
}

static void buildWifiMenuScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_WIFI_MENU);
}

static void buildUploadsScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_UPLOADS);
}

static void buildSoundMenuScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_SOUND_MENU);
}



static void buildMusicScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_MUSIC_OUTPUT);
}

static void buildSfxVolumeScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_SFX_VOLUME);
}

static void buildBrightnessScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_BRIGHTNESS);
}

static void buildWifiScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_WIFI_NETS);
}

static void buildNetworkActionScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_WIFI_NET_ACTION);
}

static void buildSleepMenuScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_SLEEP_MENU);
}

static void buildSleepTimerScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_SLEEP_TIMER);
}

static void buildSensorsMenuScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_SENSORS_MENU);
}

static void buildAboutScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  buildSettingsScene(scene, width, height, SUB_ABOUT);
}

// Only the reviewed menu pages use full-panel chrome. Editors, saved-network
// details and upload workflows retain their existing presentation.
static ui::ListView* cleanMenuList(){
 switch(s_sub){
 case SUB_MAIN:s_mainList.totalItems=mainRowCount()+(s_updateNotice?1:0);s_mainList.selected=s_sel+(s_updateNotice?1:0);return &s_mainList;
 case SUB_WIFI_MENU:s_wifiMenuList.totalItems=kWifiRows;s_wifiMenuList.selected=s_wifiMenuSel;return &s_wifiMenuList;
 case SUB_SOUND_MENU:s_soundMenuList.totalItems=kSoundRows;s_soundMenuList.selected=s_soundMenuSel;return &s_soundMenuList;
 case SUB_SLEEP_MENU:s_sleepMenuList.totalItems=kSleepRows;s_sleepMenuList.selected=s_sleepMenuSel;return &s_sleepMenuList;
 case SUB_SENSORS_MENU:s_sensorsMenuList.totalItems=kSensorRows;s_sensorsMenuList.selected=s_sensorsMenuSel;return &s_sensorsMenuList;
 case SUB_MUSIC_OUTPUT:s_musicList.totalItems=kMusicOutRows;s_musicList.selected=s_musicOutSel;return &s_musicList;
 default:return nullptr;
 }
}
static bool cleanMenuScreen(){return s_sub==SUB_MAIN||s_sub==SUB_WIFI_MENU||s_sub==SUB_SOUND_MENU||s_sub==SUB_SLEEP_MENU||s_sub==SUB_SENSORS_MENU||s_sub==SUB_MUSIC_OUTPUT;}
static AppPresentation presentation(){return cleanMenuScreen()||s_sub==SUB_SIGN_OUT?AppPresentation{true,true,AppPresentation::StatusBar::Hidden}:AppPresentation{};}
static ui::menu_list::State s_cleanViews[6];
static int cleanMenuIndex(){switch(s_sub){case SUB_WIFI_MENU:return 1;case SUB_SOUND_MENU:return 2;case SUB_SLEEP_MENU:return 3;case SUB_SENSORS_MENU:return 4;case SUB_MUSIC_OUTPUT:return 5;default:return 0;}}
void onDraw(TFT_eSprite& canvas) {
  if(auto* list=cleanMenuList()) {
    if(const auto band=s_cleanViews[cleanMenuIndex()].draw(canvas,*list,[](int i){return selectedIconItem(i);},millis(),s_needRedraw,s_iconDirty))hal::display::markDirtyRect(0,band.y0,280,band.y1-band.y0);
    s_needRedraw=s_iconDirty=false;return;
  }
  if (s_sub == SUB_SIGN_OUT) {
    if (s_needRedraw) { drawSignOut(canvas); hal::display::markAllDirty(); }
    s_needRedraw = s_iconDirty = false;
    return;
  }
  if (!s_needRedraw) {
    if (s_iconDirty && !s_valueEditing) {
      const int selected = selectedIconRow();
      char id[32]; snprintf(id,sizeof(id),"list.row.%d.icon",selected);
      auto* node = ui::scene::scratchScene().find(id);
      const auto item = selectedIconItem(selected);
      if (selected >= 0 && node && item.icon && node->rect.w == settings_icons::kSize) {
        node->bitmap = item.icon;
        const auto r = node->rect;
        ui::drawAlphaBitmap(canvas,r.x,r.y,r.w,r.h,item.icon,
                            settings_icons::kSize,settings_icons::kSize,item.iconColor,node->bgColor);
        hal::display::markDirty(r.y,r.h);
      }
    }
    s_iconDirty = false;
    return;
  }
  s_needRedraw = false;
  s_iconDirty = false;
  ui::scene::Scene& scene = ui::scene::scratchScene();
  buildSettingsScene(scene, canvas.width(), canvas.height(), s_sub);
  scene.render(canvas);
  hal::display::markAllDirty();
}

bool onChord() {
  if (s_sub == SUB_FILE_SYNC) { showUploads(); return true; }
  if(s_sub==SUB_UPLOADS && s_uploadEditing) { s_uploadEditing=false; s_needRedraw=true; return true; }
  if(s_valueEditing) { finishValueEdit(); return true; }
  if (s_sub == SUB_SLEEP_TIMER) {
    showSleepMenu();
    return true;
  }
  if (s_sub == SUB_WIFI_NET_ACTION) {
    showWifiNetworks(false);
    return true;
  }
  if (s_sub == SUB_WIFI_NETS) {
    showWifiMenu();
    return true;
  }
  if (s_sub == SUB_MUSIC_OUTPUT) {
    showSoundMenu();
    return true;
  }
  if (s_sub == SUB_BRIGHTNESS) { finishBrightness(true); return true; }
  if (s_sub == SUB_SFX_VOLUME) {
    sfx::saveVolume();
    showSoundMenu();
    return true;
  }
  if (s_sub != SUB_MAIN) {
    showMain();
    return true;
  }
  return false;
}

static void enterWifiMenu() {
  s_sub = SUB_WIFI_MENU;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterUploads() {
  s_sub = SUB_UPLOADS;
  s_uploadField=0; s_uploadEditing=false; s_uploadId[0]=0; s_uploadNotice[0]=0;
  s_uploadView.index=0; s_uploadTickMs=millis(); refreshUploadView();
  // This screen observes connectivity. wifi_mgr owns joins, retry backoff,
  // and deferred restores after camera/photos; opening it must not restart STA.
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterSoundMenu() {
  s_sub = SUB_SOUND_MENU;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterMusicOutput() {
  s_sub = SUB_MUSIC_OUTPUT;
  s_needRedraw = true;
  hal::display::markAllDirty();
}



static void enterSfxVolume() {
  s_sub = SUB_SFX_VOLUME;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterBrightness() {
  s_sub = SUB_BRIGHTNESS;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterWifiNetworks() {
  s_sub = SUB_WIFI_NETS;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterNetworkAction() {
  s_sub = SUB_WIFI_NET_ACTION;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterSleepMenu() {
  s_sub = SUB_SLEEP_MENU;
  s_sleepSaveFailed = false;
  updateSleepLabel();
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterSleepTimer() {
  s_sub = SUB_SLEEP_TIMER;
  s_sleepTimerDraft = core::sleep_timer::seconds();
  s_sleepEditing=false; s_sleepField=0; s_sleepBlink=true;
  s_sleepSaveFailed = false;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterSensorsMenu() {
  s_sub = SUB_SENSORS_MENU;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void enterAbout() {
  s_sub = SUB_ABOUT; s_aboutList.selected=0;s_aboutList.scrollFirst=0;s_aboutList.totalItems=6;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static void screenTick(uint32_t now) {
  tick();
  static int previousRow = -1;
  static Sub previousSub = SUB_MAIN;
  const int row = selectedIconRow();
  if (previousRow != row || previousSub != s_sub) {
    if (previousSub != s_sub || !cleanMenuScreen()) s_needRedraw = true;
    previousRow = row; previousSub = s_sub;
    s_motionStart = now; s_motionFrame = 0;
  }
  if (row < 0 || s_valueEditing) return;
  const uint8_t frame = ((now-s_motionStart)/settings_icons::kFrameMs)%settings_icons::kFrames;
  if (frame != s_motionFrame) { s_motionFrame = frame; s_iconDirty = true; }
}

const ::scene::Screen kScreenSettingsMain = {
    "Main", enterMainView, nullptr, screenTick, onInput, onChord, onDraw,
    "main", buildMainScene,
    &screen_chrome_layout::kSettingsMainTopBarColor,
};

const ::scene::Screen kScreenSettingsWifiMenu = {
    "WiFi", enterWifiMenu, nullptr, screenTick, onInput, onChord, onDraw,
    "wifi-menu", buildWifiMenuScene,
};

const ::scene::Screen kScreenSettingsUploads = {
    "Uploads", enterUploads, nullptr, screenTick, onInput, onChord, onDraw,
    "uploads", buildUploadsScene,
    &screen_chrome_layout::kSettingsUploadsTopBarColor,
};

static void enterFileSync() { s_sub = SUB_FILE_SYNC; s_needRedraw = true; }
static void buildFileSyncScene(ui::scene::Scene& graph, int16_t width, int16_t height) {
  buildSettingsScene(graph, width, height, SUB_FILE_SYNC);
}
const ::scene::Screen kScreenSettingsFileSync = {
    "Sync to web", enterFileSync, nullptr, screenTick, onInput, onChord, onDraw,
    "sync", buildFileSyncScene,
    &screen_chrome_layout::kSettingsUploadsTopBarColor,
};

const ::scene::Screen kScreenSettingsSoundMenu = {
    "Sound", enterSoundMenu, nullptr, screenTick, onInput, onChord, onDraw,
    "sound-menu", buildSoundMenuScene,
};


const ::scene::Screen kScreenSettingsMusic = {
    "Music Output", enterMusicOutput, nullptr, screenTick, onInput, onChord, onDraw,
    "music", buildMusicScene,
    &screen_chrome_layout::kSettingsMusicTopBarColor,
};

const ::scene::Screen kScreenSettingsSfxVolume = {
    "SFX Volume", enterSfxVolume, nullptr, nullptr, onInput, onChord, onDraw,
    "sfx-volume", buildSfxVolumeScene,
};

const ::scene::Screen kScreenSettingsBrightness = {
    "Screen brightness", enterBrightness, nullptr, nullptr, onInput, onChord, onDraw,
    "brightness", buildBrightnessScene,
};

const ::scene::Screen kScreenSettingsWifi = {
    "Saved Networks", enterWifiNetworks, nullptr, screenTick, onInput, onChord, onDraw,
    "wifi", buildWifiScene,
    &screen_chrome_layout::kSettingsWifiTopBarColor,
};

const ::scene::Screen kScreenSettingsNetworkAction = {
    "Network Action", enterNetworkAction, nullptr, screenTick, onInput, onChord, onDraw,
    "network-action", buildNetworkActionScene,
    &screen_chrome_layout::kSettingsNetworkActionTopBarColor,
};

const ::scene::Screen kScreenSettingsSleepMenu = {
    "Sleep", enterSleepMenu, nullptr, screenTick, onInput, onChord, onDraw,
    "sleep-menu", buildSleepMenuScene,
};

const ::scene::Screen kScreenSettingsSleepTimer = {
    "Sleep Timer", enterSleepTimer, nullptr, [](uint32_t) { tick(); }, onInput, onChord, onDraw,
    "sleep-timer", buildSleepTimerScene,
};

static void showSleepTimer() {
  ::scene::switchTo(&app, &kScreenSettingsSleepTimer);
}

const ::scene::Screen kScreenSettingsSensorsMenu = {
    "Sensors", enterSensorsMenu, nullptr, screenTick, onInput, onChord, onDraw,
    "sensors-menu", buildSensorsMenuScene,
};

const ::scene::Screen kScreenSettingsAbout = {
      "About", enterAbout, nullptr, screenTick, onInput, onChord, onDraw,
    "about", buildAboutScene,
    &screen_chrome_layout::kSettingsAboutTopBarColor,
};

static void showMain() {
  services::uploads::ensureInit();
  s_preserveMainSelection = true;
  ::scene::switchTo(&app, &kScreenSettingsMain, ::scene::ScreenTransition::Back);
}

static void enterSignOut() {
  s_sub = SUB_SIGN_OUT;
  s_signOutYes = false;
  s_signOutError = nullptr;
  s_needRedraw = true;
  hal::display::markAllDirty();
}
static void buildSignOutScene(ui::scene::Scene& graph, int16_t width, int16_t height) {
  buildSettingsScene(graph, width, height, SUB_SIGN_OUT);
}
const ::scene::Screen kScreenSettingsSignOut = {
  "Sign out", enterSignOut, nullptr, screenTick, onInput, onChord, onDraw,
  "sign-out", buildSignOutScene,
};

static void showWifiMenu() {
  ::scene::switchTo(&app, &kScreenSettingsWifiMenu, s_sub != SUB_MAIN ? ::scene::ScreenTransition::Back : ::scene::ScreenTransition::Forward);
}

static void showUploads() {
  ::scene::switchTo(&app, &kScreenSettingsUploads, s_sub == SUB_FILE_SYNC ? ::scene::ScreenTransition::Back : ::scene::ScreenTransition::Forward);
}

static void showSoundMenu() {
  ::scene::switchTo(&app, &kScreenSettingsSoundMenu, s_sub != SUB_MAIN ? ::scene::ScreenTransition::Back : ::scene::ScreenTransition::Forward);
}



void openWifiMenu() {
  if(NavHandler::instance().top()!=&app) NavHandler::instance().push(&app);
  showWifiMenu();
}



static void showMusicOutput() {
  s_musicOutSel = musicOutRowFromRoute(hal::audio::getOutputRoute());
  ::scene::switchTo(&app, &kScreenSettingsMusic);
}

static void showSfxVolume() {
  sfx::loadVolume();
  ::scene::switchTo(&app, &kScreenSettingsSfxVolume);
}

static void showBrightness() {
  s_brightnessSaveFailed = false;
  ::scene::switchTo(&app, &kScreenSettingsBrightness);
}

static void showWifiNetworks(bool resetSelection) {
  if (resetSelection) s_wifiNetSel = 0;
  ::scene::switchTo(&app, &kScreenSettingsWifi, s_sub == SUB_WIFI_NET_ACTION ? ::scene::ScreenTransition::Back : ::scene::ScreenTransition::Forward);
}

static void showNetworkAction() {
  s_netActionSel = 0;
  ::scene::switchTo(&app, &kScreenSettingsNetworkAction);
}

static void showSleepMenu() {
  ::scene::switchTo(&app, &kScreenSettingsSleepMenu, s_sub == SUB_SLEEP_TIMER ? ::scene::ScreenTransition::Back : ::scene::ScreenTransition::Forward);
}

static void showSensorsMenu() {
  ::scene::switchTo(&app, &kScreenSettingsSensorsMenu);
}

static void showAbout() {
  ::scene::switchTo(&app, &kScreenSettingsAbout);
}

static const ::scene::Screen* const kScreens[] = {
    &kScreenSettingsMain,
    &kScreenSettingsWifiMenu,
    &kScreenSettingsSoundMenu,
    &kScreenSettingsMusic,
    &kScreenSettingsSfxVolume,
    &kScreenSettingsBrightness,
    &kScreenSettingsWifi,
    &kScreenSettingsNetworkAction,
    &kScreenSettingsSleepMenu,
    &kScreenSettingsSleepTimer,
    &kScreenSettingsSensorsMenu,
    &kScreenSettingsUploads,
    &kScreenSettingsFileSync,
    &kScreenSettingsAbout,
    &kScreenSettingsSignOut,
};

App app = SCENE_APP_CATALOG_LIFECYCLE_HOOKS("Settings", "settings", &kScreenSettingsMain,
                            prepareWorkflow, prepareWorkflow, exitApp,
                            "src/apps/settings_menu_app.cpp", kScreens, presentation, nullptr);

}  // namespace settings_menu
}  // namespace apps
