#include <stddef.h>  // agent_app.h uses size_t
#include "apps/media_adoption_app.h"
#include "apps/agent_app.h"
#include "services/photo_upload_backlog.h"
#include "services/account_info.h"
#include "services/uploads.h"
#include "services/automation.h"
#include "services.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "ui/scene.h"
#include "ui/nav_controls.h"
#include "ui/proportional_text.h"
#include "ui/rounded_fill.h"
#include "hal/hal_display.h"
#include "ui/home_eyes.h"
#include "config/ui_theme.h"
#include "sfx/sfx.h"
#include "sfx/sfx_lib.h"
#include <Arduino.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if __has_include(<esp_heap_caps.h>)
#include <esp_heap_caps.h>
#define SHEET_ALLOC(bytes) heap_caps_malloc((bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define SHEET_ALLOC(bytes) malloc(bytes)
#endif

namespace apps { namespace media_adoption {
namespace {
// Geometry from design-library/sync-badge-fit/adoption_prompt_final.png.
constexpr int kTop = 140, kLinePitch = 19, kPx = 16, kAnswerPx = 16;
constexpr int kPillX = 24, kPillY = kTop + 66, kPillW = 108, kPillH = 30, kNoCenter = 202;
// A little darker than Home's white so the sheet reads as a layer (owner, 2026-12-02;
// was 0xEF5D). RGB 214,211,214.
constexpr uint16_t kSheet = 0xD69A;
// After an unanswered close (Back, or 60 s without input), the sheet waits for the
// device to go idle this long and then be used again (e.g. woken from sleep), or for
// Home to be left and re-entered. Never a timer: an offer counts as activity and
// would keep an unattended device awake.
constexpr uint32_t kIdleMs = 60u * 1000u;

uint32_t s_count = 0;
bool s_includeDeclined = false, s_yes = true, s_dirty = true, s_answered = false;
bool s_snoozed = false, s_leftHome = true, s_wentIdle = false;
// The automatic offer is drawn by Home itself (Home stays the top screen and keeps
// animating its eyes above the sheet); the Settings re-offer is a pushed screen.
bool s_overHome = false;
constexpr size_t kCacheBytes = size_t(280) * (240 - kTop) * sizeof(uint16_t);
uint16_t* s_cache = nullptr;  // the drawn sheet rows while it is over Home (PSRAM)
#ifdef ORIGAMI_DEV_SERIAL_INPUT
uint32_t s_overlayLastUs = 0, s_overlayMaxUs = 0, s_overlayDrawUs = 0, s_overlayFrames = 0, s_overlaySlowFrames = 0;
uint32_t s_restoredBands = 0;  // which dirty bands under the sheet were restored (ever)
int s_restoredWidest = 0;
#endif
uint32_t s_dismissedAt = 0, s_idleAt = 0;
char s_account[48] = "this account";

// Account name from the profile, shortened with "..." so the question fits.
void snapshotAccount() {
  const auto snapshot = services::account_info::snapshot();
  const char* name = snapshot.name[0] && strcmp(snapshot.name, "Not linked") && strcmp(snapshot.name, "Checking...") &&
                     strcmp(snapshot.name, "Offline") && strcmp(snapshot.name, "Unavailable") ? snapshot.name : "this account";
  char full[96], line[128];
  strlcpy(full, name, sizeof(full));
  const size_t length = strlen(full);
  for (size_t keep = length; keep > 0; --keep) {
    snprintf(s_account, sizeof(s_account), "%.*s%s", int(keep), full, keep < length ? "..." : "");
    snprintf(line, sizeof(line), "Sync these files to %s?", s_account);
    if (ui::proportional::width(line, kPx) <= 260) return;
  }
  strlcpy(s_account, "this account", sizeof(s_account));
}

void lines(char (&first)[48], char (&third)[96]) {
  snprintf(first, sizeof(first), s_count == 1 ? "1 file found captured" : "%lu files found captured",
           (unsigned long)s_count);
  snprintf(third, sizeof(third), s_count == 1 ? "Sync this file to %s?" : "Sync these files to %s?", s_account);
}

void enter() { s_answered = false; s_yes = true; s_dirty = true; snapshotAccount(); }
// Leaving without an answer is not a decision: offer again later.
void leave() {
  if (!s_answered) { s_snoozed = true; s_dismissedAt = millis(); s_leftHome = false; s_wentIdle = false; }
}
// Home's rows under the sheet go back to Home: its background, and the eyes repaint
// their whole rectangle on the next frame.
void closeOverHome() {
  if (!s_overHome) return;
  s_overHome = false;
  free(s_cache);
  s_cache = nullptr;
  leave();
  hal::display::canvas().fillRect(0, kTop, 280, 240 - kTop, kUiBg);
  hal::display::markDirtyRect(0, kTop, 280, 240 - kTop);
  ui::home_eyes::setPaintFloor(0);
  ui::home_eyes::invalidatePaint();
}
void close() {
  if (s_overHome) closeOverHome();
  else NavHandler::instance().pop();
}
void answer(bool yes) {
  s_answered = true;
  services::photo_upload_backlog::requestAdoption(yes, s_includeDeclined);
  sfx::play(sfx::kSfxAlarmSave);
  close();
}
void viewEnter() { s_dirty = true; }
bool back() { close(); return true; }
void input(hal::input::InputEvent ev) {
  if (ui::nav::isBackTap(ev)) { back(); return; }
  if (ev.type == hal::input::EventType::Scroll && ev.delta) {
    const bool yes = ev.delta < 0;  // down/right moves to "No"
    if (yes != s_yes) { s_yes = yes; s_dirty = true; sfx::play(sfx::kSfxAlarmNavigate); }
    return;
  }
  if (ui::nav::isEnterTap(ev)) answer(s_yes);
}
void tick(uint32_t) {
  if (!services::uploads::accountLinked()) { close(); return; }
  // Opened before the profile check finished (e.g. just signed in): show the
  // account name as soon as it arrives.
  char before[sizeof(s_account)];
  strlcpy(before, s_account, sizeof(before));
  snapshotAccount();
  if (strcmp(before, s_account)) s_dirty = true;
}
bool atIdleHome() {
  auto& nav = NavHandler::instance();
  return nav.depth() == 1 && !nav.systemScreenActive() && !services::automation::wantsInputCapture() &&
         apps::agent::isAtHomescreen();
}
template <class C> void paint(C& c) {
  namespace pt = ui::proportional;
  ui::rounded_fill::draw(c, {0.f, float(kTop), 280.f, float(240 - kTop + 12), 12.f}, kSheet, kUiBg,
                         {0, kTop, 280, 240 - kTop});
  char first[48], third[96];
  lines(first, third);
  const char* text[3] = {first, "by another account.", third};
  for (int i = 0; i < 3; ++i)
    pt::centered(c, text[i], kTop + 6 + i * kLinePitch + (kLinePitch - pt::height(text[i], kPx)) / 2, kPx, kUiFg, kSheet, 140);
  const int yesCenter = kPillX + kPillW / 2;
  const auto label = [&](const char* s, int center, bool selected) {
    const uint16_t paper = selected ? kUiSelBg : kSheet;
    if (selected)
      ui::rounded_fill::draw(c, {float(center - kPillW / 2), float(kPillY), float(kPillW), float(kPillH), kPillH / 2.f},
                             kUiSelBg, kSheet, {0, kTop, 280, 240 - kTop});
    pt::centered(c, s, kPillY + (kPillH - pt::height(s, kAnswerPx)) / 2, kAnswerPx, selected ? kUiSelFg : kUiFg, paper, center);
  };
  label("Yes, sync", yesCenter, s_yes);
  label("No", kNoCenter, !s_yes);
}
void draw(TFT_eSprite& canvas) {
  if (!s_dirty) return;
  s_dirty = false;
  paint(canvas);  // Home stays visible above the sheet.
  hal::display::markDirtyRect(0, kTop, 280, 240 - kTop);
}
// Side-effect-free scene mirror for preview tooling; the device paints paint().
void build(ui::scene::Scene& graph, int16_t width, int16_t height) {
  graph.clear();
  graph.addRect("adoption.sheet", {0, kTop, width, int16_t(height - kTop)}, kSheet, 12, 1);
  char first[48], third[96];
  lines(first, third);
  graph.addLabel("adoption.line1", {8, kTop + 6, int16_t(width - 16), kLinePitch}, first, kUiFg, kSheet, 2, ui::scene::TextAlign::MiddleCenter, 2);
  graph.addLabel("adoption.line2", {8, kTop + 6 + kLinePitch, int16_t(width - 16), kLinePitch}, "by another account.", kUiFg, kSheet, 2, ui::scene::TextAlign::MiddleCenter, 2);
  graph.addLabel("adoption.line3", {8, kTop + 6 + 2 * kLinePitch, int16_t(width - 16), kLinePitch}, third, kUiFg, kSheet, 2, ui::scene::TextAlign::MiddleCenter, 2);
  graph.addLabel("adoption.yes", {kPillX, kPillY, kPillW, kPillH}, "Yes, sync", s_yes ? kUiSelFg : kUiFg, s_yes ? kUiSelBg : kSheet, 2, ui::scene::TextAlign::MiddleCenter, 2);
  graph.addLabel("adoption.no", {kNoCenter - kPillW / 2, kPillY, kPillW, kPillH}, "No", s_yes ? kUiFg : kUiSelFg, s_yes ? kSheet : kUiSelBg, 2, ui::scene::TextAlign::MiddleCenter, 2);
}
const ::scene::Screen screen = {"Media adoption", viewEnter, nullptr, tick, input, back, draw, "media-adoption", build};
const ::scene::Screen* const screens[] = {&screen};
}  // namespace

App app = SCENE_APP_CATALOG_LIFECYCLE("Media adoption", "media-adoption", &screen, enter, leave,
                                      "src/apps/media_adoption_app.cpp", screens);

bool homeSheetOpen() { return s_overHome; }
void closeHomeSheet() { closeOverHome(); }
void drawOverHome(TFT_eSprite& canvas) {
  if (!s_overHome) return;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  const uint32_t start = micros();
#endif
  // Composed every frame before the flush: whatever Home repainted under the sheet
  // (eye blinks and expressions, the bottom hint) is covered again. Only a change of
  // the sheet itself marks its rows dirty. Drawing it (rounded fill + text) took
  // 6.8 ms on device, so it is drawn once per change and restored from a cache.
  auto* frame = static_cast<uint16_t*>(canvas.getPointer());
  const bool cacheable = frame && canvas.width() == 280 && canvas.height() == 240;
  const bool draw = s_dirty || !s_cache || !cacheable;
  if (draw) {
    paint(canvas);
    if (cacheable) {
      if (!s_cache) s_cache = static_cast<uint16_t*>(SHEET_ALLOC(kCacheBytes));
      if (s_cache) memcpy(s_cache, frame + 280 * kTop, kCacheBytes);
    }
  } else {
    // Restore only what the view beneath repainted this frame (dirty 8-row bands).
    // The open eyes stop at the sheet's edge, so most frames copy nothing.
    constexpr int B = hal::display::kDirtyBandHeight;
    for (int band = kTop / B; band * B < 240; ++band) {
      int left = 0, right = 0;
      if (!hal::display::dirtyBand(band, left, right) || right <= left) continue;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
      s_restoredBands |= uint32_t(1) << band;
      if (right - left > s_restoredWidest) s_restoredWidest = right - left;
#endif
      const int first = band * B < kTop ? kTop : band * B, last = (band + 1) * B < 240 ? (band + 1) * B : 240;
      for (int row = first; row < last; ++row)
        memcpy(frame + 280 * row + left, s_cache + 280 * (row - kTop) + left, size_t(right - left) * sizeof(uint16_t));
    }
  }
  if (s_dirty) { s_dirty = false; hal::display::markDirtyRect(0, kTop, 280, 240 - kTop); }
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  s_overlayLastUs = micros() - start;
  if (draw) s_overlayDrawUs = s_overlayLastUs;  // once per open or change
  else {
    ++s_overlayFrames;
    if (s_overlayLastUs > s_overlayMaxUs) s_overlayMaxUs = s_overlayLastUs;
    if (s_overlayLastUs > 2000) ++s_overlaySlowFrames;
  }
#endif
}
bool homeInput(hal::input::InputEvent ev) {
  if (!s_overHome) return false;
  input(ev);
  return true;  // Home's controls belong to the open sheet
}

void serviceOffer() {
  auto& nav = NavHandler::instance();
  const bool home = atIdleHome();
  if (s_overHome) {
    // Unanswered for 60 s (no input since it opened): close it; the device then
    // idles and sleeps as usual (owner decision B, 2026-12-02).
    if (!home || millis() - services::lastActivityMs() >= kIdleMs) { closeOverHome(); if (!home) s_leftHome = true; return; }
    tick(0);
    return;
  }
  if (!home) { s_leftHome = true; return; }
  if (!services::uploads::accountLinked()) return;
  const auto found = services::photo_upload_backlog::adoption();
  if (!found.scans || !found.foreign || services::photo_upload_backlog::adoptionPending()) return;
  if (s_snoozed && !s_leftHome) {
    const uint32_t now = millis(), last = services::lastActivityMs();
    if (!s_wentIdle) {
      if (now - last < kIdleMs) return;
      s_wentIdle = true; s_idleAt = now;  // unattended: let it idle and sleep
      return;
    }
    if (int32_t(last - s_idleAt) <= 0) return;  // not used since it went idle
  }
  s_snoozed = false;
  s_includeDeclined = false;
  s_count = found.foreign;
  services::notifyUserActivity();  // Give an automatic offer a full decision interval.
  (void)nav;
  s_overHome = true;
  ui::home_eyes::setPaintFloor(kTop);
  enter();
}

bool offerFromSettings() {
  const auto found = services::photo_upload_backlog::adoption();
  if (!services::uploads::accountLinked() || services::photo_upload_backlog::adoptionPending() ||
      !(found.foreign + found.declined)) return false;
  closeOverHome();
  s_includeDeclined = true;
  s_count = found.foreign + found.declined;
  NavHandler::instance().push(&app);
  return true;
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
void printOfferGatesForDevelopment() {
  auto& nav = NavHandler::instance();
  const auto found = services::photo_upload_backlog::adoption();
  Serial.printf("[media-adoption] gates depth=%d system=%u capture=%u home=%u linked=%u scans=%lu foreign=%lu "
                "pending=%u snoozed=%u leftHome=%u dismissedAgoMs=%lu\n",
                nav.depth(), nav.systemScreenActive() ? 1u : 0u, services::automation::wantsInputCapture() ? 1u : 0u,
                apps::agent::isAtHomescreen() ? 1u : 0u, services::uploads::accountLinked() ? 1u : 0u,
                (unsigned long)found.scans, (unsigned long)found.foreign,
                services::photo_upload_backlog::adoptionPending() ? 1u : 0u, s_snoozed ? 1u : 0u, s_leftHome ? 1u : 0u,
                (unsigned long)(millis() - s_dismissedAt));
  // Local bench serial only: the profile name the question uses.
  const auto account = services::account_info::snapshot();
  Serial.printf("[media-adoption] overHome=%u overlayUs=%lu overlayMaxUs=%lu drawUs=%lu frames=%lu slowFrames=%lu\n",
                s_overHome ? 1u : 0u, (unsigned long)s_overlayLastUs, (unsigned long)s_overlayMaxUs,
                (unsigned long)s_overlayDrawUs, (unsigned long)s_overlayFrames, (unsigned long)s_overlaySlowFrames);
  Serial.printf("[media-adoption] restoredBands=0x%08lx widest=%d\n", (unsigned long)s_restoredBands, s_restoredWidest);
  Serial.printf("[media-adoption] wentIdle=%u idleAgoMs=%lu account=\"%s\" shown=\"%s\"\n", s_wentIdle ? 1u : 0u,
                (unsigned long)(millis() - s_idleAt), account.name, s_account);
}
#endif
} }
