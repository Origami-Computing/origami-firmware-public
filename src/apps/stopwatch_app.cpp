/**
 * @file stopwatch_app.cpp
 * @brief Clock -> Stopwatch, Glyph Dock (Option 1). See apps/stopwatch_app.h.
 *
 * The app owns the workflow (button intent, scroll position, motion timing);
 * core::stopwatch owns the time arithmetic and stopwatch_view paints. The view
 * repaints only the bands that changed: the running time is a ~45 px band at
 * up to ~30 fps, not a full-panel flush.
 */
#ifdef MENU_APP
#include "apps/stopwatch_app.h"

#include <Arduino.h>
#include <time.h>

#include "app.h"
#include "core/health_policy.h"
#include "core/stopwatch.h"
#include "games/hold_help.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "services/stopwatch.h"
#include "sfx/sfx_lib.h"
#include "ui/scene.h"
#include "ui/stopwatch_view.h"
#include "ui/tween.h"

namespace apps {
namespace stopwatch {
namespace {
namespace view = stopwatch_view;
using hal::input::EventType;

// Preview motion timings (CSS transitions/keyframes of the approved preview).
constexpr uint32_t kTimeMoveMs = 380, kRowEnterMs = 340, kScrollMs = 260, kFlashMs = 350;
constexpr uint32_t kPopMs = 280, kBreathMs = 1600, kFrameMs = 33;

// The measurement is services::stopwatch (shared with Home, kept across exit and
// deep sleep). Model queries take the service clock, never raw millis().
namespace sw = services::stopwatch;
const core::stopwatch::Stopwatch& watch() { return sw::watch(); }

// View/workflow state, reset on each screen entry.
bool s_mounted = false, s_full = true;
int s_scroll = 0;                 // first visible row (0 = newest lap)
Tween s_scrollPx{0, 0, 0, 0}, s_timeBaseline{0, 0, 0, 0};
uint8_t s_timeSize = view::kIdleTime.size;
uint32_t s_rowEnterAt = 0, s_flashAt = 0, s_popAt[view::kClusterCount] = {};
bool s_rowEntering = false, s_flashing = false, s_contentAnimating = false;
games::HoldToOpen s_holdA;
uint32_t s_aPressAt = 0, s_bPressAt = 0;
bool s_aPressed = false, s_bPressed = false;
// Last painted values, so idle frames transfer nothing.
char s_paintedTime[12] = "";
int s_paintedMinute = -1, s_paintedIndicatorAlpha = -1;
view::Indicator s_paintedIndicator = view::Indicator::Stopped;
view::DockState s_paintedDock{};
uint32_t s_lastTimePaint = 0;

int maxScroll() { return watch().lapCount() > view::kVisibleRows ? watch().lapCount() - view::kVisibleRows : 0; }

view::Indicator indicatorState(uint32_t now) {
  return watch().running() ? view::Indicator::Running
                           : watch().hasTime(sw::clock(now)) ? view::Indicator::Paused : view::Indicator::Stopped;
}

view::TimePose restingPose() { return watch().lapCount() ? view::kLapTime : view::kIdleTime; }

void settlePose() {
  const auto pose = restingPose();
  s_timeSize = pose.size;
  s_timeBaseline = {pose.baseline, pose.baseline, 0, 0};
}

// Elapsed time moves between its idle and lap positions; the raster switches
// size at once (two native rasters) while the baseline eases like the preview.
void movePose(uint32_t now) {
  const int from = s_timeBaseline.value(now);
  const auto pose = restingPose();
  s_timeSize = pose.size;
  s_timeBaseline = {from, pose.baseline, now, kTimeMoveMs};
}

void scrollTo(int row, uint32_t now) {
  const int from = s_scrollPx.value(now);
  s_scroll = row;
  s_scrollPx = {from, row * view::kRowH, now, kScrollMs};
}

void pop(view::Cluster cluster, uint32_t now) { s_popAt[cluster] = now ? now : 1; }

void publishPolicy() { NavHandler::instance().runtimePolicyChanged(); }

// ---- Actions -----------------------------------------------------------------

void toggleRun(uint32_t at, uint32_t now) {
  const bool running = sw::toggle(at);
  sfx::play(running ? sfx::kSfxAlarmOn : sfx::kSfxAlarmOff);
  pop(view::kRunCluster, now);
  publishPolicy();
  Serial.printf("[stopwatch] %s elapsed=%lu\n", running ? "start" : "stop", (unsigned long)watch().elapsed(sw::clock(now)));
}

void lap(uint32_t at, uint32_t now) {
  pop(view::kLapCluster, now);
  const bool first = watch().lapCount() == 0;
  if (!sw::lap(at)) return;  // stopped, or at the 99-lap ceiling: preview no-op
  sfx::play(sfx::kSfxAlarmNavigate);
  s_scroll = 0;
  s_scrollPx = {0, 0, 0, 0};
  s_rowEnterAt = now;
  s_rowEntering = true;
  if (first) movePose(now);
  Serial.printf("[stopwatch] lap=%u split=%lu\n", watch().lapCount(),
                (unsigned long)watch().lapSplit(watch().lapCount() - 1));
}

void reset(uint32_t now) {
  const bool hadLaps = watch().lapCount() > 0;
  if (!sw::reset(now)) return;  // already zero: no feedback, like the preview
  sfx::play(sfx::kSfxBack);
  pop(view::kResetCluster, now);
  s_scroll = 0;
  s_scrollPx = {0, 0, 0, 0};
  s_rowEntering = false;
  s_flashAt = now;
  s_flashing = true;
  if (hadLaps) movePose(now);
  publishPolicy();
  Serial.println("[stopwatch] reset");
}

void scroll(int delta, uint32_t now) {
  const int target = constrain(s_scroll + delta, 0, maxScroll());
  if (target == s_scroll) return;
  sfx::play(sfx::kSfxMenuTick);
  scrollTo(target, now);
}

// ---- Screen callbacks --------------------------------------------------------

void enter() {
  s_full = true;
  s_holdA = games::HoldToOpen{};
  s_aPressed = s_bPressed = false;
  s_rowEntering = s_flashing = false;
  for (auto& at : s_popAt) at = 0;
  s_scroll = constrain(s_scroll, 0, maxScroll());
  s_scrollPx = {s_scroll * view::kRowH, s_scroll * view::kRowH, 0, 0};
  settlePose();
  hal::display::markAllDirty();
}

void onTick(uint32_t now) {
  if (s_holdA.held()) s_holdA.tick(now);  // the exit itself happens on release
}

void onInput(hal::input::InputEvent ev) {
  const uint32_t now = millis();
  switch (ev.type) {
    case EventType::ButtonA_Press:
      s_holdA.press(now);
      s_aPressAt = now;
      s_aPressed = true;
      return;
    case EventType::ButtonA_Release:
      if (s_holdA.release(now)) {
        // Long hold: exit. The tap that follows is swallowed (and blocked by
        // the navigator's post-pop input guard), so the menu never sees it.
        s_aPressed = false;
        Serial.println("[stopwatch] hold A exit");
        NavHandler::instance().pop();
      }
      return;
    case EventType::ButtonA_Tap: {
      if (s_holdA.swallowTap()) return;
      const uint32_t at = s_aPressed ? s_aPressAt : now;
      s_aPressed = false;
      lap(at, now);
      return;
    }
    case EventType::ButtonB_Press:
      s_bPressAt = now;
      s_bPressed = true;
      return;
    case EventType::ButtonB_Tap: {
      const uint32_t at = s_bPressed ? s_bPressAt : now;
      s_bPressed = false;
      toggleRun(at, now);
      return;
    }
    case EventType::ButtonC_Tap:
      reset(now);
      return;
    case EventType::Scroll:
      if (ev.delta) scroll(ev.delta, now);  // a fast spin can report several detents
      return;
    default:
      return;
  }
}

// Integer ease-in-out breathing, 15 -> ~5 -> 15 (preview: opacity 1 -> .35 -> 1).
int breathAlpha(uint32_t now) {
  const float phase = (now % kBreathMs) / (float)kBreathMs;
  const float dip = .5f - .5f * cosf(phase * 6.2831853f);
  return (int)lroundf(15.f - dip * 15.f * .65f);
}

int easeOut(uint32_t age, uint32_t duration, int from, int to) {
  return Tween{from, to, 0, duration}.value(age);
}

void paintContent(TFT_eSprite& c, uint32_t now, const char* time) {
  view::clear(c, view::kContentBand);
  const int flash = s_flashing ? easeOut(now - s_flashAt, kFlashMs, 4, 15) : 15;
  view::time(c, time, s_timeBaseline.value(now), view::fittedSize(time, s_timeSize), flash);
  const int enterAge = s_rowEntering ? (int)(now - s_rowEnterAt) : (int)kRowEnterMs;
  view::laps(c, watch(), s_scrollPx.value(now), easeOut(enterAge, kRowEnterMs, -14, 0),
             easeOut(enterAge, kRowEnterMs, 0, 15));
  view::chevrons(c, s_scroll > 0, s_scroll < maxScroll());
  hal::display::markDirty(view::kContentBand.y, view::kContentBand.h);
}

// Running time only: the band around the current time raster.
void paintTime(TFT_eSprite& c, uint32_t now, const char* time) {
  const int baseline = s_timeBaseline.value(now);
  const uint8_t size = view::fittedSize(time, s_timeSize);
  const int digit = view::font(size).glyphs['0' - 32].height;
  const int top = baseline - digit - 3, height = digit + 6;
  c.fillRect(0, top, 280, height, view::kPaper);
  view::time(c, time, baseline, size);
  hal::display::markDirty(top, height);
}

void onDraw(TFT_eSprite& c) {
  if (!s_mounted) return;
  const uint32_t now = millis();
  char time[12];
  core::stopwatch::format(watch().elapsed(sw::clock(now)), time, sizeof(time));

  // Motion bookkeeping.
  if (s_rowEntering && now - s_rowEnterAt >= kRowEnterMs) s_rowEntering = false;
  if (s_flashing && now - s_flashAt >= kFlashMs) s_flashing = false;
  const bool moving = !s_timeBaseline.done(now) || !s_scrollPx.done(now) || s_rowEntering || s_flashing;

  view::DockState dock{watch().running(), watch().running(), watch().hasTime(sw::clock(now)) || watch().lapCount(), {}};
  bool popping = false;
  for (int i = 0; i < view::kClusterCount; ++i) {
    if (s_popAt[i] && now - s_popAt[i] >= kPopMs) s_popAt[i] = 0;
    dock.popScale[i] = s_popAt[i] ? view::popScale(now - s_popAt[i]) : 0;
    popping |= s_popAt[i] != 0;
  }
  const auto state = indicatorState(now);
  const int alpha = state == view::Indicator::Running ? breathAlpha(now) : 15;
  struct tm local{};
  const time_t wall = ::time(nullptr);
  localtime_r(&wall, &local);
  const int minute = local.tm_hour * 60 + local.tm_min;

  if (s_full) {
    s_full = false;
    c.fillRect(0, 0, 280, 240, view::kPaper);
    view::topBar(c);
    view::indicator(c, state, alpha);
    paintContent(c, now, time);
    view::dock(c, dock);
    hal::display::markAllDirty();
  } else {
    if (minute != s_paintedMinute) {
      view::topBar(c);
      view::indicator(c, state, alpha);
      hal::display::markDirty(view::kTopBand.y, view::kTopBand.h);
    } else if (state != s_paintedIndicator || alpha != s_paintedIndicatorAlpha) {
      view::indicator(c, state, alpha);
      hal::display::markDirtyRect(view::kIndicatorX, view::kIndicatorY, 16, 16);
    }
    if (moving || s_contentAnimating) {
      paintContent(c, now, time);  // one extra frame after motion settles
    } else if (strcmp(time, s_paintedTime) && (!watch().running() || now - s_lastTimePaint >= kFrameMs)) {
      paintTime(c, now, time);
    } else {
      time[0] = 0;  // nothing painted this frame
    }
    if (popping || memcmp(&dock, &s_paintedDock, sizeof dock)) {
      view::dock(c, dock);
      hal::display::markDirty(view::kDockBand.y, view::kDockBand.h);
    }
  }
  s_contentAnimating = moving;
  if (time[0]) {
    strncpy(s_paintedTime, time, sizeof s_paintedTime);
    s_lastTimePaint = now;
  }
  s_paintedMinute = minute;
  s_paintedIndicator = state;
  s_paintedIndicatorAlpha = alpha;
  s_paintedDock = dock;
}

// Side-effect-free tooling scene: the same strings the view paints.
void buildScene(ui::scene::Scene& scene, int16_t, int16_t) {
  using ui::scene::TextAlign;
  scene.clear();
  scene.addRect("page", {0, 0, 280, 240}, view::kPaper);
  const uint32_t now = millis();
  char text[16];
  core::stopwatch::format(watch().elapsed(sw::clock(now)), text, sizeof text);
  const auto pose = restingPose();
  scene.addLabel("stopwatch.time", {12, (int16_t)(pose.baseline - 40), 256, 44}, text, view::kInk, view::kPaper,
                 pose.size, TextAlign::MiddleCenter);
  const auto state = indicatorState(now);
  scene.addLabel("stopwatch.state", {200, 16, 40, 16},
                 state == view::Indicator::Running ? "running" : state == view::Indicator::Paused ? "paused" : "stopped",
                 view::kInk, view::kPaper, 1, TextAlign::MiddleCenter);
  static const char* const kRowIds[view::kVisibleRows] = {"stopwatch.lap.0", "stopwatch.lap.1", "stopwatch.lap.2"};
  for (int row = 0; row < view::kVisibleRows; ++row) {
    const int index = watch().lapCount() - 1 - (s_scroll + row);
    if (index < 0) break;
    char split[12];
    core::stopwatch::format(watch().lapSplit((uint8_t)index), split, sizeof split);
    snprintf(text, sizeof text, "Lap %d %s", index + 1, split);
    scene.addLabel(kRowIds[row], {view::kListLeft, (int16_t)(view::kListTop + row * view::kRowH),
                   view::kListRight - view::kListLeft, view::kRowH}, text, view::kInk, view::kPaper, 2);
  }
}

}  // namespace

static const ::scene::Screen kScreenStopwatch = {
    "Stopwatch", enter, nullptr, onTick, onInput, nullptr, onDraw, "stopwatch", buildScene,
};
static const ::scene::Screen* const kScreens[] = {&kScreenStopwatch};

static void prepareWorkflow() { s_mounted = true; }
static void exitApp() {
  // The measurement (services::stopwatch) intentionally survives; only the view session ends.
  s_mounted = false;
  s_full = true;
}

static AppPresentation presentationPolicy() {
  return AppPresentation{true, true, AppPresentation::StatusBar::Hidden};
}
static core::health::RuntimePolicy runtimePolicy() {
  return core::health::whileBusy(s_mounted && watch().running());
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void printStatus() {
  const uint32_t now = millis();
  char text[12];
  core::stopwatch::format(watch().elapsed(sw::clock(now)), text, sizeof text);
  Serial.printf("[stopwatch] mounted=%u running=%u elapsed_ms=%lu time=%s laps=%u scroll=%d", s_mounted,
                watch().running(), (unsigned long)watch().elapsed(sw::clock(now)), text, watch().lapCount(), s_scroll);
  for (int i = 0; i < watch().lapCount(); ++i) Serial.printf(" lap%d=%lu", i + 1, (unsigned long)watch().lapSplit(i));
  Serial.println();
}
#endif

App app = SCENE_APP_CATALOG_LIFECYCLE_POLICIES("Stopwatch", "stopwatch", &kScreenStopwatch, prepareWorkflow, exitApp,
                                               "src/apps/stopwatch_app.cpp", kScreens, presentationPolicy,
                                               runtimePolicy);

}  // namespace stopwatch
}  // namespace apps
#endif
