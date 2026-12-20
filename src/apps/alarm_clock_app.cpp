#include "sfx/alarm_catalog.h"
#include "services/vibration.h"
#include "config/screen_chrome_layout.h"
/**
 * @file alarm_clock_app.cpp
 * @brief Multi-alarm clock with list-first navigation and local persistence.
 */

#include "apps/alarm_clock_app.h"

#include <Arduino.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "app.h"
#include "config/ui_layout.h"
#include "config/ui_theme.h"
#include "services/automation.h"
#include "core/alert_vibration.h"
#include "core/board_time.h"
#include "services/alarms.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "scene/screen.h"
#include "sfx/sfx_lib.h"
#include "ui/list_view.h"
#include "ui/menu_list.h"
#include "assets/menu_extra_icons.h"
#include "ui/nav_controls.h"
#include "ui/scene.h"
#include "ui/source_layout.h"

namespace apps {
namespace alarm_clock {

extern const ::scene::Screen kScreenAlarmList;
extern const ::scene::Screen kScreenAlarmEdit;

namespace {

using services::alarms::Alarm;
using services::alarms::kMaxAlarms;

enum class ScreenMode : uint8_t { List, Edit };
enum class EditField : uint8_t { Hours, Minutes, Sound, Vibration, Enabled };

static bool s_active = false;
static bool s_needRedraw = false;
static ScreenMode s_mode = ScreenMode::List;
static EditField s_editField = EditField::Hours;
static bool s_adjustingField = false;
static bool s_editHighlight = true;
static uint32_t s_editBlinkMs = 0;
static constexpr uint32_t kEditBlinkIntervalMs = 500;

static const auto& s_catalog = services::alarms::snapshot();
static ui::ListView s_alarmList;
static ui::ListView s_editList;
static ui::menu_list::State s_listView;
static ui::menu_list::State s_editView;
static bool s_hasDrawn = false;
static ScreenMode s_drawnMode = ScreenMode::List;

// Time, Sound, Vibration, Enabled. There is no Save row: each change is
// written when it is finished (autosave), so leaving the editor loses nothing.
static constexpr int kEditRowCount = 4;

static Alarm s_editAlarm;
static bool s_editingMorning = false;
static const char* s_saveError = nullptr;  // Shown on the row that failed.
static int s_saveErrorRow = -1;
static bool s_lastMorningScheduled = false;
static uint8_t s_editIndex = 0;

static int alarmListRowCount() {
  return (int)s_catalog.count + 2;  // Morning Alarm, existing alarms, Add Alarm
}

static void seedNewAlarmFromClock() {
  s_editAlarm = Alarm{};
  if (!services::automation::wallClockSynced()) return;

  const time_t now = time(nullptr);
  struct tm localTime;
  localtime_r(&now, &localTime);
  s_editAlarm.hour = (uint8_t)localTime.tm_hour;
  s_editAlarm.minute = (uint8_t)localTime.tm_min;
}

static void wrapHour(int delta) {
  int hour = (int)s_editAlarm.hour + delta;
  while (hour < 0) hour += 24;
  while (hour > 23) hour -= 24;
  s_editAlarm.hour = (uint8_t)hour;
}

static void wrapMinute(int delta) {
  int minute = (int)s_editAlarm.minute + delta;
  while (minute < 0) minute += 60;
  while (minute > 59) minute -= 60;
  s_editAlarm.minute = (uint8_t)minute;
}

static void changeSound(int delta) {
  int value = (int)s_editAlarm.sound + delta;
  constexpr int kSoundCount = 4;
  while (value < 0) value += kSoundCount;
  while (value >= kSoundCount) value -= kSoundCount;
  s_editAlarm.sound = (services::automation::AlertSound)value;
}

static void markRedraw() {
  s_needRedraw = true;
  hal::display::markAllDirty();
}

static int editRowForField(EditField field) {
  switch (field) {
    case EditField::Hours:
    case EditField::Minutes:
      return 0;
    case EditField::Sound:
      return 1;
    case EditField::Vibration:
      return 2;
    case EditField::Enabled:
    default:
      return 3;
  }
}

static EditField fieldForEditRow(int row) {
  switch (row) {
    case 0: return EditField::Hours;
    case 1: return EditField::Sound;
    case 2: return EditField::Vibration;
    case 3:
    default: return EditField::Enabled;
  }
}

static void resetEditSelection() {
  s_editField = EditField::Hours;
  s_editList.totalItems = kEditRowCount;
  s_editList.selected = 0;
  s_editList.scrollFirst = 0;
  s_editList.visibleRows = 4;
}

static void openAlarm(uint8_t index) {
  if (index >= s_catalog.count) return;
  s_editingMorning = false;
  s_saveError = nullptr;
  s_saveErrorRow = -1;
  s_editIndex = index;
  s_editAlarm = s_catalog.alarms[index];
  resetEditSelection();
  sfx::play(sfx::kSfxAlarmOpen);
  ::scene::switchTo(&app, &kScreenAlarmEdit);
}

static void beginNewAlarm() {
  if (s_catalog.count >= kMaxAlarms) {
    sfx::play(sfx::kSfxAlarmError);
    return;
  }
  // Nothing is stored until the first change or confirmed field.
  s_editIndex = s_catalog.count;
  s_editingMorning = false;
  s_saveError = nullptr;
  s_saveErrorRow = -1;
  seedNewAlarmFromClock();
  resetEditSelection();
  sfx::play(sfx::kSfxAlarmAdd);
  ::scene::switchTo(&app, &kScreenAlarmEdit);
}

// Autosave: writes the draft when a field is finished and stays in the editor.
// A new alarm is appended by its first save and updated in place afterwards.
// On failure the edited row says "Not saved"; the next finished field retries.
static bool saveEditedAlarm(int row) {
  const bool saved = s_editingMorning ? services::alarms::saveMorning(s_editAlarm)
                                      : services::alarms::save(s_editIndex, s_editAlarm);
  if (!saved) {
    s_saveError = "Not saved";
    s_saveErrorRow = row;
    sfx::play(sfx::kSfxAlarmError);
    markRedraw();
    return false;
  }
  s_saveError = nullptr;
  s_saveErrorRow = -1;
  if (!s_editingMorning) {
    s_alarmList.totalItems = alarmListRowCount();
    s_alarmList.selected = s_editIndex + 1;
    s_alarmList.clampScroll();
  }
  return true;
}

// Back from the editor: every finished change is already saved.
static void cancelEdit() {
  s_alarmList.totalItems = alarmListRowCount();
  s_alarmList.clampScroll();
  ::scene::switchTo(&app, &kScreenAlarmList, ::scene::ScreenTransition::Back);
}

// Every row opens the editor, so every row has a caret. A green dot beside the
// caret marks an alarm that is on; an alarm that is off shows no cue. Morning
// Alarm also shows its time, since its label has none.
static ui::ListItem alarmItemFn(int index, void*) {
  static char label[16], morning[16];
  ui::ListItem item;
  if (index < 0 || index >= alarmListRowCount()) return item;
  item.opensScreen = true;
  item.valueCaret = true;
  item.fg = kUiFg;
  item.indicatorFg = ui::icon_motion::color::kGreen;  // stays green in the pill
  if (index == 0) {
    item.label = "Morning Alarm";
    item.checked = s_catalog.morning.enabled;
    snprintf(morning, sizeof(morning), "%02u:%02u", (unsigned)s_catalog.morning.hour, (unsigned)s_catalog.morning.minute);
    item.value = morning;
    if (s_catalog.morning.enabled && !s_catalog.morningScheduled) {
      // Too wide beside a caret: this status replaces it, as before.
      item.value = (!services::automation::wallClockSynced() || !core::time::timezoneConfigured())
                       ? "No Wi-Fi"
                       : "Pending";
      item.valueCaret = false;
    }
    return item;
  }
  index--;
  if (index == s_catalog.count) {
    item.label = "Add Alarm";
    item.indicatorFg = 0;
    item.icon = assets::menu_extra_icons::kPlus;
    item.spinColor = ui::icon_motion::color::kGreen;
    return item;
  }

  const Alarm& alarm = s_catalog.alarms[index];
  snprintf(label, sizeof(label), "%02u:%02u",
           (unsigned)alarm.hour, (unsigned)alarm.minute);
  item.label = label;
  item.checked = alarm.enabled;
  return item;
}

static ui::ListItem editItemFn(int index, void*) {
  static char timeValue[8];
  ui::ListItem item;
  item.fg = kUiFg;
  item.opensScreen = false;
  switch (index) {
    case 0:
      item.label = (s_adjustingField && s_editField == EditField::Hours)   ? "Time (Hr)"
                 : (s_adjustingField && s_editField == EditField::Minutes) ? "Time (Min)"
                                                                           : "Time";
      snprintf(timeValue, sizeof(timeValue), "%02u:%02u",
               (unsigned)s_editAlarm.hour, (unsigned)s_editAlarm.minute);
      item.value = timeValue;
      item.editing = s_adjustingField &&
                     (s_editField == EditField::Hours || s_editField == EditField::Minutes);
      item.blinkOn = s_editHighlight;
      break;
    case 1:
      item.label = "Sound";
      item.value = sfx::alarms::preset((uint8_t)s_editAlarm.sound).name;
      item.editing = s_adjustingField && s_editField == EditField::Sound;
      item.blinkOn = s_editHighlight;
      break;
    case 2:
      item.label = "Vibration";
      item.value = core::alert_vibration::name(s_editAlarm.vibration);
      item.editing = s_adjustingField && s_editField == EditField::Vibration;
      item.blinkOn = s_editHighlight;
      break;
    case 3:
      item.label = "Enabled";  // One press flips it.
      item.value = s_editAlarm.enabled ? "On" : "Off";
      break;
    default:
      return item;
  }
  if (s_saveError && index == s_saveErrorRow) item.value = s_saveError;
  return item;
}

static void buildAlarmListScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  scene.clear();
  ui::scene::Builder builder(scene, width, height);
  builder.clearContent(kUiBg);

  s_alarmList.totalItems = alarmListRowCount();
  s_alarmList.buildScene(scene, 0, 0, width, height,
                         alarmItemFn, nullptr,
                         kUiSelBg, kUiSelFg, kUiBg, kUiMuted, kUiFg);
  ui::scene::applySourceLayout(scene, "alarms", "list");
}

static void buildAlarmEditScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
  scene.clear();
  ui::scene::Builder builder(scene, width, height);
  builder.clearContent(kUiBg);

  s_editList.totalItems = kEditRowCount;
  s_editList.selected = editRowForField(s_editField);
  s_editList.buildScene(scene, 0, 0, width, height,
                        editItemFn, nullptr,
                        kUiSelBg, kUiSelFg, kUiBg, kUiMuted, kUiFg);
  ui::scene::applySourceLayout(scene, "alarms", "edit");
}

}  // namespace

void enter() {
  // List initialization stops previews before storage; editor re-entry keeps its draft.
  if (s_active || app.currentScreen == &kScreenAlarmEdit) return;
  services::vibration::stopPreview();
  s_adjustingField = false;
  s_active = true;
  s_mode = ScreenMode::List;
  s_needRedraw = true;
  s_alarmList.selected = 0;
  s_alarmList.scrollFirst = 0;
  services::alarms::reload();
  s_alarmList.totalItems = alarmListRowCount();
}

void exitApp() {
  services::vibration::stopPreview();
  s_active = false;
}

void tick() {
  if (s_lastMorningScheduled != s_catalog.morningScheduled) {
    s_lastMorningScheduled = s_catalog.morningScheduled;
    if (s_active) markRedraw();
  }
  if (!s_active || s_mode != ScreenMode::Edit || !s_adjustingField) return;
  const uint32_t now = millis();
  const uint32_t intervals = (uint32_t)(now - s_editBlinkMs) / kEditBlinkIntervalMs;
  if (!intervals) return;
  s_editBlinkMs += intervals * kEditBlinkIntervalMs;
  if (intervals & 1u) {
    s_editHighlight = !s_editHighlight;
    markRedraw();
  }
}

void onInput(hal::input::InputEvent event) {
  using EventType = hal::input::EventType;
  if (!s_active) return;

  if (s_mode == ScreenMode::List) {
    if (event.type == EventType::Scroll && event.delta != 0) {
      const int previous = s_alarmList.selected;
      s_alarmList.visibleRows = 4;
      s_alarmList.totalItems = alarmListRowCount();
      s_alarmList.scroll(event.delta);
      if (s_alarmList.selected != previous) {
        sfx::play(sfx::kSfxAlarmNavigate);
      }
      return;
    }
    if (ui::nav::isEnterTap(event)) {
      if (s_alarmList.selected == 0) {
        s_editingMorning = true;
        s_saveError = nullptr;
        s_saveErrorRow = -1;
        s_editAlarm = s_catalog.morning;
        resetEditSelection();
        sfx::play(sfx::kSfxAlarmOpen);
        ::scene::switchTo(&app, &kScreenAlarmEdit);
      } else if (s_alarmList.selected <= s_catalog.count) {
        openAlarm((uint8_t)(s_alarmList.selected - 1));
      } else {
        beginNewAlarm();
      }
      return;
    }
    return;
  }

  if(event.type==EventType::ButtonB_Tap && s_editField==EditField::Vibration) {
    if(services::vibration::previewing())services::vibration::stopPreview();
    else services::vibration::preview(s_editAlarm.vibration);
    return;
  }
  if (s_editingMorning && event.type == EventType::ButtonB_Tap) {
    services::automation::previewMorningAlarm(s_editAlarm.sound,s_editAlarm.vibration);
    return;
  }

  if (event.type == EventType::Scroll && event.delta != 0) {
    if (!s_adjustingField) {
      const int previous = s_editList.selected;
      s_editList.visibleRows = 4;
      s_editList.totalItems = kEditRowCount;
      s_editList.scroll(event.delta);
      if (s_editList.selected != previous) {
        s_editField = fieldForEditRow(s_editList.selected);
        sfx::play(sfx::kSfxAlarmNavigate);
      }
      return;
    }
    if (s_editField == EditField::Hours) wrapHour(event.delta);
    else if (s_editField == EditField::Minutes) wrapMinute(event.delta);
    else if (s_editField == EditField::Sound) {
      changeSound(event.delta);
      sfx::alarms::preview((uint8_t)s_editAlarm.sound);
    } else if (s_editField == EditField::Vibration) {
      s_editAlarm.vibration=(s_editAlarm.vibration+event.delta%core::alert_vibration::kCount+core::alert_vibration::kCount)%core::alert_vibration::kCount;
      services::vibration::preview(s_editAlarm.vibration);
    } else {
      return;
    }
    if (s_editField != EditField::Sound) sfx::play(sfx::kSfxAlarmNavigate);
    markRedraw();
    return;
  }

  if (ui::nav::isEnterTap(event)) {
    if (s_editField == EditField::Enabled) {
      s_editAlarm.enabled = !s_editAlarm.enabled;
      sfx::play(s_editAlarm.enabled ? sfx::kSfxAlarmOn : sfx::kSfxAlarmOff);
      saveEditedAlarm(editRowForField(s_editField));
      markRedraw();
      return;
    }
    if (s_adjustingField && s_editField == EditField::Hours) {
      s_editField = EditField::Minutes;
      s_editHighlight = true;
      s_editBlinkMs = millis();
      sfx::play(sfx::kSfxAlarmNavigate);
      markRedraw();
      return;
    }
    if (s_adjustingField && s_editField == EditField::Minutes) {
      s_adjustingField = false;
      s_editField = EditField::Hours;
      s_editHighlight = true;
      sfx::play(sfx::kSfxAlarmNavigate);
      saveEditedAlarm(0);
      markRedraw();
      return;
    }
    if (s_adjustingField) {  // Finishing Sound or Vibration saves it.
      s_adjustingField = false;
      s_editHighlight = true;
      sfx::play(sfx::kSfxAlarmNavigate);
      saveEditedAlarm(editRowForField(s_editField));
      markRedraw();
      return;
    }
    s_adjustingField = true;
    s_editHighlight = true;
    s_editBlinkMs = millis();
    if (s_adjustingField && s_editField == EditField::Sound) sfx::alarms::preview((uint8_t)s_editAlarm.sound);
    else if(s_adjustingField && s_editField==EditField::Vibration)services::vibration::preview(s_editAlarm.vibration);
    else sfx::play(sfx::kSfxAlarmNavigate);
    markRedraw();
    return;
  }

  if (ui::nav::isBackTap(event)) {
    if(s_adjustingField) {  // Back also finishes the field, and keeps it.
      s_adjustingField = false;
      if (s_editField == EditField::Minutes) s_editField = EditField::Hours;
      s_editHighlight = true;
      saveEditedAlarm(editRowForField(s_editField));
      markRedraw();
      return;
    }
    cancelEdit();
  }
}

void onDraw(TFT_eSprite& canvas) {
  if (!s_active) return;
  if (!s_hasDrawn || s_drawnMode != s_mode) {
    s_hasDrawn = true;
    s_drawnMode = s_mode;
    if (s_mode == ScreenMode::List) {
      s_listView = ui::menu_list::State{};
    } else {
      s_editView = ui::menu_list::State{};
    }
    s_needRedraw = true;
  }
  if (s_mode == ScreenMode::List) {
    s_alarmList.totalItems = alarmListRowCount();
    if (const auto band = s_listView.draw(canvas, s_alarmList,
                                          [](int i) { return alarmItemFn(i, nullptr); },
                                          millis(), s_needRedraw)) {
      hal::display::markDirtyRect(0, band.y0, 280, band.y1 - band.y0);
    }
  } else {
    s_editList.totalItems = kEditRowCount;
    s_editList.selected = editRowForField(s_editField);
    if (const auto band = s_editView.draw(canvas, s_editList,
                                          [](int i) { return editItemFn(i, nullptr); },
                                          millis(), s_needRedraw)) {
      hal::display::markDirtyRect(0, band.y0, 280, band.y1 - band.y0);
    }
  }
  s_needRedraw = false;
}

static void screenTick(uint32_t) {
  tick();
}

static void enterAlarmList() {
  services::vibration::stopPreview();
  s_adjustingField = false;
  s_mode = ScreenMode::List;
  markRedraw();
}

static void enterAlarmEdit() {
  s_mode = ScreenMode::Edit;
  s_adjustingField = false;
  s_editHighlight = true;
  markRedraw();
}

const ::scene::Screen kScreenAlarmList = {
    "Alarm List",
    enterAlarmList,
    nullptr,
    screenTick,
    onInput,
    nullptr,
    onDraw,
    "list",
    buildAlarmListScene,
    &screen_chrome_layout::kAlarmsListTopBarColor,
};

const ::scene::Screen kScreenAlarmEdit = {
    "Alarm",
    enterAlarmEdit,
    nullptr,
    screenTick,
    onInput,
    nullptr,
    onDraw,
    "edit",
    buildAlarmEditScene,
};

static const ::scene::Screen* const kScreens[] = {
    &kScreenAlarmList,
    &kScreenAlarmEdit,
};

static AppPresentation presentation() {
  return AppPresentation{true, true, AppPresentation::StatusBar::Hidden};
}

App app = SCENE_APP_CATALOG_LIFECYCLE_HOOKS("Alarms", "alarms", &kScreenAlarmList, enter, enter, exitApp,
                            "src/apps/alarm_clock_app.cpp", kScreens, presentation, nullptr);

}  // namespace alarm_clock
}  // namespace apps
