#include "services/vibration.h"
#if !defined(KAMI_KAPP_GAMES_ONLY)
#if defined(KAMI_GAMES) && KAMI_GAMES
#include "apps/tennis_app.h"
#include "apps/bowling_app.h"
#include "apps/golf_app.h"
#endif
#include "apps/doodle_jump_app.h"
#include "apps/dumb_flappy_bird_app.h"
#include "apps/pong_app.h"
#include "apps/tetris_app.h"
#include "apps/trex_app.h"
#else
#include "apps/app_store_app.h"
#include "apps/game_launcher_app.h"
#include "services/custom_apps.h"
#include "widgets/storage.h"
#include <algorithm>
#include <esp_heap_caps.h>
#include <new>
#endif
#include "ui/default_font_metrics.h"
#include "config/screen_chrome_layout.h"
/**
 * @file menu_app.cpp
 * @brief Hierarchical application launcher.
 */

#include "apps/menu_app.h"
#include "widgets/app.h"
#include "apps/tutorial_app.h"
#include "ui/onboarding_menu_scene.h"

#include <Arduino.h>

#include "app.h"
#include "apps/alarm_clock_app.h"
#include "apps/audio_recordings_app.h"
#include "apps/cine_camera_app.h"
#include "apps/mp3_menu_app.h"
#include "apps/ota_update_app.h"
#include "apps/photos_app.h"
#include "apps/pomodoro_app.h"
#include "apps/stopwatch_app.h"
#include "apps/settings_menu_app.h"
#include "apps/timer_app.h"
#include "apps/voice_recorder_app.h"
#include "apps/wifi_setup_app.h"
#include "apps/wifi_phone_app.h"
#include "config/menu_layout.h"
#include "config/ui_theme.h"
#include "assets/menu_icons.h"
#include "assets/menu_motion.h"
#include "ui/alpha_bitmap.h"
#include "hal/hal_display.h"
#include "hal/hal_wifi.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "services/firmware_update.h"
#include "ui/list_view.h"
#include "ui/menu_list.h"
#include "ui/menu_icon_colors.h"
#include "ui/nav_controls.h"
#include "ui/scene.h"

namespace apps {
namespace menu {
namespace icons = assets::menu_icons;

enum Page {
  PAGE_MAIN,
  PAGE_AUDIO,
  PAGE_TIME,
  PAGE_GAMES,
  PAGE_COUNT,
};

struct MenuEntry {
  const char* label;
  App* app;
  Page child;
  const uint8_t* icon;
  const char* kappId = nullptr;
};

struct PageDef {
  const char* title;
  const MenuEntry* entries;
  int count;
  Page parent;
};

static const MenuEntry kMainEntries[] = {
    {"Camera", &apps::cine_camera::app, PAGE_COUNT, icons::kCamera},
    {"Photos", &apps::photos::app, PAGE_COUNT, icons::kPhotos},
    {"Audio", nullptr, PAGE_AUDIO, icons::kAudio},
    {"Music", &apps::mp3_menu::app, PAGE_COUNT, icons::kMusic},
    {"Clock", nullptr, PAGE_TIME, icons::kClock},
    {"Settings", &apps::settings_menu::app, PAGE_COUNT, icons::kSettings},
    {"Games", nullptr, PAGE_GAMES, icons::kGames},
    {"Custom Apps", &widgets::app, PAGE_COUNT, icons::kTools},
};

static const MenuEntry kAudioEntries[] = {
    {"Audio Recorder", &apps::voice_recorder::app, PAGE_COUNT, icons::kAudio},
    {"Audio Recordings", &apps::audio_recordings::app, PAGE_COUNT, icons::kRecordings},
};

static const MenuEntry kTimeEntries[] = {
    {"Alarms", &apps::alarm_clock::app, PAGE_COUNT, icons::kAlarm},
    {"Timer", &apps::timer::app, PAGE_COUNT, icons::kTimer},
    {"Pomodoro", &apps::pomodoro::app, PAGE_COUNT, icons::kFocus},
    {"Stopwatch", &apps::stopwatch::app, PAGE_COUNT, icons::kStopwatch},
};

static const MenuEntry kGameEntries[] = {
#if defined(KAMI_KAPP_GAMES_ONLY)
    {"Tennis", nullptr, PAGE_COUNT, icons::kTennis, "tennis"},
    {"Bowling", nullptr, PAGE_COUNT, icons::kBowling, "bowling"},
    {"Golf", nullptr, PAGE_COUNT, icons::kGolf, "golf"},
    {"Dumb Flappy Bird", nullptr, PAGE_COUNT, icons::kBird, "dumb_flappy_bird"},
    {"Doodle Jump", nullptr, PAGE_COUNT, icons::kJump, "doodle_jump"},
    {"Pong", nullptr, PAGE_COUNT, icons::kPong, "pong"},
    {"Tetris", nullptr, PAGE_COUNT, icons::kBlocks, "tetris"},
    {"T-Rex Game", nullptr, PAGE_COUNT, icons::kDinosaur, "trex"},
#else
#if defined(KAMI_GAMES) && KAMI_GAMES
    {"Tennis", &apps::tennis::app, PAGE_COUNT, icons::kTennis},
    {"Bowling", &apps::bowling::app, PAGE_COUNT, icons::kBowling},
    {"Golf", &apps::golf::app, PAGE_COUNT, icons::kGolf},
#endif
    {"Dumb Flappy Bird", &apps::dumb_flappy_bird::app, PAGE_COUNT, icons::kBird},
    {"Doodle Jump", &apps::doodle_jump::app, PAGE_COUNT, icons::kJump},
    {"Pong", &apps::pong::app, PAGE_COUNT, icons::kPong},
    {"Tetris", &apps::tetris::app, PAGE_COUNT, icons::kBlocks},
    {"T-Rex Game", &apps::trex::app, PAGE_COUNT, icons::kDinosaur},
#endif
};

static const PageDef kPages[PAGE_COUNT] = {
    {nullptr, kMainEntries, (int)(sizeof(kMainEntries) / sizeof(kMainEntries[0])), PAGE_COUNT},
    {"Audio", kAudioEntries, 2, PAGE_MAIN},
    {"Clock", kTimeEntries, (int)(sizeof(kTimeEntries) / sizeof(kTimeEntries[0])), PAGE_MAIN},
    {"Games", kGameEntries, (int)(sizeof(kGameEntries) / sizeof(kGameEntries[0])), PAGE_MAIN},
};

static Page s_page = PAGE_MAIN;
static int s_selection[PAGE_COUNT] = {};
static bool s_needRedraw = false;
static ui::ListView s_lists[PAGE_COUNT];
static ui::menu_list::State s_views[PAGE_COUNT];
static ui::ListView& currentList(){return s_lists[static_cast<int>(s_page)];}
static const MenuEntry* s_priorityEntry = nullptr;
static uint32_t s_motionStart = 0;
static uint8_t s_motionFrame = 0;
static bool s_iconDirty = false;

static bool animatedMainMenu() {
  return s_page == PAGE_MAIN && !apps::tutorial::navigationLessonActive();
}

static const MenuEntry kJoinWifi = {"Join Wi-Fi", &apps::wifi_phone::app, PAGE_COUNT, icons::kWifi};
static const MenuEntry kUpdateFirmware = {"Update Firmware", &apps::ota_update::app, PAGE_COUNT, nullptr};

#if defined(KAMI_KAPP_GAMES_ONLY)
static const MenuEntry kAppDownloaderEntry = {"App Downloader", &apps::app_store::app, PAGE_COUNT, icons::kTools};
static const MenuEntry kLoadingGamesEntry = {"Loading games...", nullptr, PAGE_COUNT, icons::kGames};
struct CachedGame {
  char name[49];
  char id[32];
};
static constexpr int kMaxCachedGames = 16;
static CachedGame s_cachedGames[kMaxCachedGames] = {};
static int s_cachedGamesCount = 0;
static bool s_gamesCacheValid = false;
static uint32_t s_gamesCacheRev = 0;
static uint32_t s_gamesScanRev = 0;
static services::custom_apps::Catalog* s_gamesCatalog = nullptr;
static uint32_t s_gamesJob = 0;
static bool s_gamesWanted = false;
static bool s_gamesLoaded = false;
static int s_gamesCount = 0;
static MenuEntry s_dynamicGameEntry = {};

static bool gameIdMatches(const char* a, const char* b) {
  if (!a || !b) return false;
  if (!strcmp(a, b)) return true;
  if ((!strcmp(a, "dumb_flappy_bird") && !strcmp(b, "dumb-flappy-bird")) ||
      (!strcmp(a, "dumb-flappy-bird") && !strcmp(b, "dumb_flappy_bird"))) return true;
  if ((!strcmp(a, "doodle_jump") && !strcmp(b, "doodle-jump")) ||
      (!strcmp(a, "doodle-jump") && !strcmp(b, "doodle_jump"))) return true;
  if ((!strcmp(a, "trex") && !strcmp(b, "t-rex")) ||
      (!strcmp(a, "t-rex") && !strcmp(b, "trex"))) return true;
  return false;
}

static int gameOrderForId(const char* id) {
  const int n = (int)(sizeof(kGameEntries) / sizeof(kGameEntries[0]));
  for (int i = 0; i < n; ++i) {
    if (gameIdMatches(kGameEntries[i].kappId, id)) return i;
  }
  return n;
}

static const uint8_t* gameIconForId(const char* id) {
  const int n = (int)(sizeof(kGameEntries) / sizeof(kGameEntries[0]));
  for (int i = 0; i < n; ++i) {
    if (gameIdMatches(kGameEntries[i].kappId, id)) return kGameEntries[i].icon;
  }
  return icons::kGames;
}

static void cancelGamesCatalogJob() {
  if (s_gamesJob) {
    widgets::storage::abandon(s_gamesJob);
    s_gamesJob = 0;
  }
  s_gamesWanted = false;
}

static void freeGamesCatalogScratch() {
  if (s_gamesCatalog) {
    s_gamesCatalog->~Catalog();
    heap_caps_free(s_gamesCatalog);
    s_gamesCatalog = nullptr;
  }
}

static void releaseGamesCatalog() {
  cancelGamesCatalogJob();
  freeGamesCatalogScratch();
}

static void clampGamesSelection() {
  const int total = s_gamesCount + 1;
  if (s_selection[PAGE_GAMES] >= total) s_selection[PAGE_GAMES] = total > 0 ? total - 1 : 0;
  if (s_selection[PAGE_GAMES] < 0) s_selection[PAGE_GAMES] = 0;
  s_lists[PAGE_GAMES].selected = s_selection[PAGE_GAMES];
  s_lists[PAGE_GAMES].totalItems = total;
  s_lists[PAGE_GAMES].clampScroll();
}

static void requestGamesCatalog() {
  const uint32_t currentRev = services::custom_apps::catalogRevision();
  if (s_gamesCacheValid && s_gamesCacheRev == currentRev) {
    cancelGamesCatalogJob();
    freeGamesCatalogScratch();
    s_gamesCount = s_cachedGamesCount;
    s_gamesLoaded = true;
    clampGamesSelection();
    return;
  }
  if (!s_gamesCatalog) {
    void* mem = heap_caps_malloc(sizeof(services::custom_apps::Catalog), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mem) {
      s_gamesLoaded = true;
      s_gamesCount = s_gamesCacheValid ? s_cachedGamesCount : 0;
      clampGamesSelection();
      return;
    }
    s_gamesCatalog = new (mem) services::custom_apps::Catalog{};
  }
  s_gamesLoaded = false;
  s_gamesCount = 0;
  s_gamesWanted = true;
  if (!s_gamesJob) {
    s_gamesScanRev = services::custom_apps::catalogRevision();
    s_gamesJob = widgets::storage::request(widgets::storage::Operation::FlashCatalog);
    if (s_gamesJob) s_gamesWanted = false;
  }
}

static int gamesVisibleCount() {
  if (!s_gamesLoaded && (s_gamesJob || s_gamesWanted)) return 1;
  return s_gamesCount + 1;
}

static const MenuEntry& gamesVisibleEntry(int index) {
  if (!s_gamesLoaded && (s_gamesJob || s_gamesWanted)) return kLoadingGamesEntry;
  if (index >= 0 && index < s_gamesCount && index < s_cachedGamesCount) {
    const auto& entry = s_cachedGames[index];
    s_dynamicGameEntry = {entry.name, nullptr, PAGE_COUNT, gameIconForId(entry.id), entry.id};
    return s_dynamicGameEntry;
  }
  return kAppDownloaderEntry;
}

static bool pollGamesCatalog() {
  if (s_page != PAGE_GAMES) return false;
  if (s_gamesWanted && !s_gamesJob) {
    s_gamesScanRev = services::custom_apps::catalogRevision();
    s_gamesJob = widgets::storage::request(widgets::storage::Operation::FlashCatalog);
    if (s_gamesJob) s_gamesWanted = false;
  }
  if (!s_gamesJob || !s_gamesCatalog) return false;
  services::custom_apps::Result result = services::custom_apps::Result::Ok;
  if (!widgets::storage::take(s_gamesJob, result, nullptr, s_gamesCatalog)) return false;
  s_gamesJob = 0;
  size_t kept = 0;
  if (result == services::custom_apps::Result::Ok) {
    for (size_t i = 0; i < s_gamesCatalog->count; ++i) {
      const auto& e = s_gamesCatalog->entries[i];
      if (!e.isGame) continue;
      size_t dup = kept;
      for (size_t j = 0; j < kept; ++j) {
        if (!strcmp(s_gamesCatalog->entries[j].identity.id, e.identity.id)) {
          dup = j;
          break;
        }
      }
      if (dup < kept) {
        if (e.identity.medium == services::custom_apps::Medium::Flash &&
            s_gamesCatalog->entries[dup].identity.medium != services::custom_apps::Medium::Flash) {
          s_gamesCatalog->entries[dup] = e;
        }
      } else {
        s_gamesCatalog->entries[kept++] = e;
      }
    }
    std::sort(s_gamesCatalog->entries, s_gamesCatalog->entries + kept,
              [](const services::custom_apps::Entry& a, const services::custom_apps::Entry& b) {
                const int oa = gameOrderForId(a.identity.id);
                const int ob = gameOrderForId(b.identity.id);
                if (oa != ob) return oa < ob;
                return strcasecmp(a.name, b.name) < 0;
              });
    const int capped = int(kept) > kMaxCachedGames ? kMaxCachedGames : int(kept);
    for (int i = 0; i < capped; ++i) {
      snprintf(s_cachedGames[i].name, sizeof(s_cachedGames[i].name), "%s", s_gamesCatalog->entries[i].name);
      snprintf(s_cachedGames[i].id, sizeof(s_cachedGames[i].id), "%s", s_gamesCatalog->entries[i].identity.id);
    }
    s_cachedGamesCount = capped;
    s_gamesCount = capped;
    s_gamesCacheRev = s_gamesScanRev;
    s_gamesCacheValid = true;
  } else {
    s_gamesCount = s_gamesCacheValid ? s_cachedGamesCount : 0;
  }
  freeGamesCatalogScratch();
  s_gamesLoaded = true;
  clampGamesSelection();
  return true;
}
#endif

static const PageDef& currentPage() {
  return kPages[static_cast<int>(s_page)];
}

static int visibleCount() {
#if defined(KAMI_KAPP_GAMES_ONLY)
  if (s_page == PAGE_GAMES) return gamesVisibleCount();
#endif
  return currentPage().count + ((s_page == PAGE_MAIN && s_priorityEntry) ? 1 : 0);
}

static const MenuEntry& visibleEntry(int index) {
#if defined(KAMI_KAPP_GAMES_ONLY)
  if (s_page == PAGE_GAMES) return gamesVisibleEntry(index);
#endif
  if (s_page == PAGE_MAIN && s_priorityEntry) {
    if (index == 0) return *s_priorityEntry;
    --index;
  }
  return currentPage().entries[index];
}

static bool refreshPriorityRow() {
  const MenuEntry* entry = apps::tutorial::navigationLessonActive() ? nullptr : !hal::wifi::connected() ? &kJoinWifi :
      (services::firmware_update::settingsUpdateAvailable() ? &kUpdateFirmware : nullptr);
  if (entry == s_priorityEntry) return false;
  // Preserve the selected app as the row appears/disappears. Replacing Wi-Fi
  // with Update keeps the same row count and selection.
  int& selected = s_selection[PAGE_MAIN];
  if (!s_priorityEntry && entry) ++selected;
  else if (s_priorityEntry && !entry) selected = max(0, selected - 1);
  s_priorityEntry = entry;
  return true;
}

static int mainIconIndex(int index) {
  const auto mask = visibleEntry(index).icon;
  for (int i=0; i<8; ++i) if (kMainEntries[i].icon == mask) return i;
  return -1; // Priority rows do not use the animated app icons.
}

static ui::ListItem menuItemFn(int idx, void*) {
  ui::ListItem item;
  item.label = (idx >= 0 && idx < visibleCount()) ? visibleEntry(idx).label : "";
  item.icon = (idx >= 0 && idx < visibleCount()) ? visibleEntry(idx).icon : nullptr;
  item.fg = kUiFg;
  // Every row with an icon turns when focused; the Main Menu's own apps use
  // their baked frames below, other rows (Join Wi-Fi, submenus) turn at run time.
  item.spinColor = ui::menu_icon_colors::spinColor(item.icon);
  if (animatedMainMenu()) {
    item.iconSlotSize = 28;
    const int icon = mainIconIndex(idx);
    if (idx == s_selection[PAGE_MAIN] && icon >= 0) {
      using namespace assets::menu_motion;
      item.icon = kMasks[icon] + s_motionFrame*kFrameBytes;
      item.iconSize = 28;
      item.iconColor = kColors[icon];
      item.spinColor = 0;  // Already a turning frame.
    }
  }
  return item;
}

static void applyMenuListLayout(bool nested) {
  if (apps::tutorial::navigationLessonActive()) {
    currentList().rowH=36; currentList().rowPitch=40; currentList().topPad=0; currentList().leftX=24;
    currentList().scrollbarW=3; currentList().scrollbarPad=5; currentList().scrollbarRight=7;
    return;
  }
  currentList().rowH = menu_layout::kMenuListRowH;
  currentList().rowPitch = menu_layout::kMenuListRowPitch;
  currentList().topPad = nested ? menu_layout::kMenuSubListTopPad : menu_layout::kMenuListTopPad;
  currentList().leftX = menu_layout::kMenuListLeftX;
  currentList().scrollbarW = menu_layout::kMenuListScrollbarW;
  currentList().scrollbarPad = menu_layout::kMenuListScrollbarPad;
  currentList().scrollbarRight = menu_layout::kMenuListScrollbarRight;
}

static void redraw() {
  s_motionStart = millis();
  s_motionFrame = 0;
  s_iconDirty = false;
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static bool goBackOneLevel() {
  const Page parent = currentPage().parent;
  if (parent == PAGE_COUNT) return false;
#if defined(KAMI_KAPP_GAMES_ONLY)
  if (s_page == PAGE_GAMES) cancelGamesCatalogJob();
#endif
  services::vibration::navigationFeedback(services::vibration::Cue::Back);
  s_page = parent;
  redraw();
  return true;
}

void enter() {
  if(apps::tutorial::navigationLessonActive()&&!apps::tutorial::navigationPracticed()){s_page=PAGE_MAIN;s_selection[PAGE_MAIN]=0;}
  refreshPriorityRow();
  if (s_views[PAGE_MAIN].selected<0 && s_page == PAGE_MAIN && s_priorityEntry) s_selection[PAGE_MAIN] = 0;
#if defined(KAMI_KAPP_GAMES_ONLY)
  if (s_page == PAGE_GAMES) requestGamesCatalog();
#endif
  redraw();
}

static void menuTick(uint32_t now) {
  services::firmware_update::checkSettingsNotice();
  if (refreshPriorityRow()) redraw();
#if defined(KAMI_KAPP_GAMES_ONLY)
  if (pollGamesCatalog()) redraw();
#endif
  if (!animatedMainMenu()) return;
  const uint8_t frame = ((now - s_motionStart) / assets::menu_motion::kFrameMs) % assets::menu_motion::kFrames;
  if (frame != s_motionFrame) {
    s_motionFrame = frame;
    s_iconDirty = true;
  }
}

void exitApp() {
#if defined(KAMI_KAPP_GAMES_ONLY)
  cancelGamesCatalogJob();
#endif
} // Covering a child app retains its parent page and viewport.
static void finishWorkflow(){
#if defined(KAMI_KAPP_GAMES_ONLY)
  releaseGamesCatalog();
#endif
  s_page=PAGE_MAIN;
}

bool onChord() {
  if(goBackOneLevel()){apps::tutorial::noteNavigationBack();return true;}
  return apps::tutorial::returnFromNavigation();
}

void onInput(hal::input::InputEvent ev) {
  using ET = hal::input::EventType;
  int& selected = s_selection[static_cast<int>(s_page)];

  if (ev.type == ET::Scroll && ev.delta != 0) {
    currentList().totalItems = visibleCount();
    currentList().selected = selected;
    currentList().scroll(ev.delta);
    if (currentList().selected != selected) {
      selected = currentList().selected;
      // The four-row view repaints only the rows the focus change touches.
      if (apps::tutorial::navigationLessonActive()) redraw();
      else { s_motionStart = millis(); s_motionFrame = 0; s_iconDirty = false; }
    }
    return;
  }

  if (ui::nav::isEnterTap(ev)) {
    if (selected < 0 || selected >= visibleCount()) return;
    const MenuEntry& entry = visibleEntry(selected);
    apps::tutorial::noteNavigation();
    if (entry.app) {
      NavHandler::instance().push(entry.app);
#if defined(KAMI_KAPP_GAMES_ONLY)
    } else if (entry.kappId) {
      apps::game_launcher::launch(entry.kappId, entry.label);
#endif
    } else if (entry.child != PAGE_COUNT) {
      s_page = entry.child;
#if defined(KAMI_KAPP_GAMES_ONLY)
      if (s_page == PAGE_GAMES) {
        s_selection[PAGE_GAMES] = 0;
        requestGamesCatalog();
      }
#endif
      redraw();
    }
    return;
  }

  if (ui::nav::isBackTap(ev) && !goBackOneLevel()) {
    NavHandler::instance().pop();
  }
}

static void buildMenuScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  scene.clear();
  const bool nested = s_page != PAGE_MAIN;
  ui::scene::Builder b(scene, width, height);

  if (nested) {
    b.clearContent(kUiBg);

  } else {
    scene.addRect("content.bg",
                  {menu_layout::kMenuContentBgX,
                   menu_layout::kMenuContentBgY,
                   menu_layout::kMenuContentBgW,
                   menu_layout::kMenuContentBgH},
                  kUiBg, menu_layout::kMenuContentBgRadius,
                  menu_layout::kMenuContentBgZ);
  }

  applyMenuListLayout(nested);
  currentList().totalItems = visibleCount();
  currentList().selected = s_selection[static_cast<int>(s_page)];
  currentList().buildScene(scene,
                    menu_layout::kMenuListAreaX,
                    nested ? menu_layout::kMenuSubListAreaY : menu_layout::kMenuListAreaY,
                    menu_layout::kMenuListAreaW,
                    (apps::tutorial::navigationLessonActive() ? (apps::tutorial::navigationPracticed()?132:158) : (nested ? menu_layout::kMenuSubListAreaH : menu_layout::kMenuListAreaH)),
                    menuItemFn, nullptr,
                    kUiSelBg, kUiSelFg, kUiBg, kUiMuted, kUiFg);
}

void drawOnboardingPreview(TFT_eSprite& canvas){
 canvas.fillSprite(kUiBg);ui::ListView list;list.totalItems=sizeof(kMainEntries)/sizeof(kMainEntries[0]);list.selected=0;
 list.rowH=36;list.rowPitch=40;list.topPad=0;list.leftX=24;list.scrollbarW=3;list.scrollbarPad=5;list.scrollbarRight=7;
 const auto item=[](int index,void*){ui::ListItem value;value.label=kMainEntries[index].label;value.icon=kMainEntries[index].icon;value.fg=kUiFg;return value;};
 auto& sc=ui::scene::scratchScene();sc.clear();list.buildScene(sc,0,menu_layout::kMenuListAreaY,280,158,item,nullptr,kUiSelBg,kUiSelFg,kUiBg,kUiScrollTrack,kUiScrollThumb);ui::onboarding_menu::render(canvas,sc);sc.clear();
}
int mainEntryCount() {
  return (int)(sizeof(kMainEntries) / sizeof(kMainEntries[0]));
}
uint8_t mainMotionFrame(uint32_t focusedMs) {
  return (uint8_t)((focusedMs / assets::menu_motion::kFrameMs) % assets::menu_motion::kFrames);
}
ui::ListItem mainListItem(int index, bool focused, uint32_t focusedMs) {
  ui::ListItem item;
  const int count = mainEntryCount();
  if (index < 0 || index >= count) return item;
  const auto& e = kMainEntries[index];
  item.label = e.label;
  item.icon = e.icon;
  item.iconSlotSize = 28;
  item.opensScreen = true;
  item.fg = kUiFg;
  if (focused && index < 8) {
    using namespace assets::menu_motion;
    item.icon = kMasks[index] + mainMotionFrame(focusedMs) * kFrameBytes;
    item.iconSize = kSize;
    item.iconColor = kColors[index];
  }
  return item;
}
void onDraw(TFT_eSprite& canvas) {
  if(!apps::tutorial::navigationLessonActive()) {
    currentList().totalItems=visibleCount();currentList().selected=s_selection[static_cast<int>(s_page)];
    if(const auto band=s_views[static_cast<int>(s_page)].draw(canvas,currentList(),[](int i){return menuItemFn(i,nullptr);},millis(),s_needRedraw,s_iconDirty))hal::display::markDirtyRect(0,band.y0,280,band.y1-band.y0);
    s_needRedraw=s_iconDirty=false;return;
  }
  if (!s_needRedraw) {
    if (s_iconDirty && animatedMainMenu()) {
      const int selected=s_selection[PAGE_MAIN];
      const int iconIndex=mainIconIndex(selected);
      char id[32]; snprintf(id,sizeof(id),"list.row.%d.icon",selected);
      auto* icon=ui::scene::scratchScene().find(id);
      if (iconIndex>=0 && icon) {
        using namespace assets::menu_motion;
        const auto r=icon->rect;
        ui::drawAlphaBitmap(canvas,r.x,r.y,r.w,r.h,kMasks[iconIndex]+s_motionFrame*kFrameBytes,
                            28,28,kColors[iconIndex],kUiSelBg);
        hal::display::markDirty(r.y,r.h);
      }
    }
    s_iconDirty=false;
    return;
  }
  s_needRedraw = false;
  s_iconDirty = false;
  ui::scene::Scene& scene = ui::scene::scratchScene();
  ui::scene::setCurrentScene(&scene);
  buildMenuScene(scene, canvas.width(), canvas.height());
  if(apps::tutorial::navigationLessonActive())ui::onboarding_menu::render(canvas,scene);else scene.render(canvas);
  hal::display::markAllDirty();
}

const ::scene::Screen kScreenMenu = {
    "Menu", enter, exitApp, menuTick, onInput, onChord, onDraw,
    "home", buildMenuScene,
    &screen_chrome_layout::kMenuHomeTopBarColor,
};

static const ::scene::Screen* const kScreens[] = {&kScreenMenu};
static AppPresentation presentation(){
 return apps::tutorial::navigationLessonActive()?AppPresentation{}:AppPresentation{true,true,AppPresentation::StatusBar::Hidden};
}
App app = SCENE_APP_CATALOG_PRESENTATION("Menu", "menu", &kScreenMenu, finishWorkflow,
                            "src/apps/menu_app.cpp", kScreens, presentation);

}  // namespace menu
}  // namespace apps
