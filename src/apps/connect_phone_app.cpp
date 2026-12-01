// Connect to app. While this view is shown Kami Link advertises (phone_link
// Connect visit). The phone app pairs, then sends leap.begin; the eyes jump
// over and land here with the same scene, sounds and haptic as setup, and
// Kami goes home. The account is already on Kami; nothing else changes.
#include "apps/connect_phone_app.h"
#include "hal/hal_display.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "services/phone_link.h"
#include "services/vibration.h"
#include "sfx/sfx.h"
#include "sfx/sfx_lib.h"
#include "ui/nav_controls.h"
#include "ui/onboarding_phone_view.h"
#include "ui/scene.h"
#include <Arduino.h>

namespace apps { namespace connect_phone {
namespace {
using services::phone_link::VisitState;
constexpr uint16_t kPaper = 0xFFFF, kInk = 0x1926;
bool s_landedFx = false, s_happyFx = false;
VisitState s_shown = VisitState::Closed;

void open() {
  services::phone_link::openVisit(services::phone_link::Visit::Connect);
  s_landedFx = s_happyFx = false;
  s_shown = VisitState::Closed;
}
void close() { services::phone_link::closeVisit(); }

const char* line() {
  switch (services::phone_link::visitState()) {
  case VisitState::Ready: return "Open Kami on your phone";
  case VisitState::Unavailable: return "Bluetooth unavailable";
  default: return "Turning on Bluetooth...";
  }
}

void tick(uint32_t now) {
  const uint32_t at = services::phone_link::visitLeapAt();
  if (!at) {
    const auto state = services::phone_link::visitState();
    if (state != s_shown) { s_shown = state; hal::display::markAllDirty(); }
    return;
  }
  const int32_t t = int32_t(now - at);
  if (t >= 0 && !s_landedFx) {
    s_landedFx = true;
    sfx::play(sfx::kSfxBootEyeLand);
    services::vibration::navigationFeedback(services::vibration::Cue::Select);
    services::phone_link::leapLanded();
  }
  if (t >= ui::onboarding_phone::kHappyAt && !s_happyFx) { s_happyFx = true; sfx::play(sfx::kSfxBootPresents); }
  if (t >= ui::onboarding_phone::kCaptionAt + 1800) { NavHandler::instance().popToRoot(); return; }
  hal::display::markAllDirty();   // animating
}

void input(hal::input::InputEvent ev) {
  if (ui::nav::isBackTap(ev)) NavHandler::instance().pop();
}

// Tooling preview (side-effect free): the waiting page as a scene.
void build(ui::scene::Scene& s, int16_t, int16_t) {
  s.clear();
  s.addRect("connect.bg", {0, 0, 280, 202}, kPaper);
  if (auto* n = s.addLabel("connect.title", {16, 150, 248, 20}, line(), kInk, kPaper, 1, ui::scene::TextAlign::TopCenter)) n->font = 2;
}

void draw(TFT_eSprite& c) {
  const uint32_t at = services::phone_link::visitLeapAt();
  if (at) {
    ui::onboarding_phone::leap(c, int(int32_t(millis() - at)));
  } else {
    // Empty home sockets wait for the eyes, as before the setup leap.
    c.fillRect(0, 0, 280, 240, kUiBg);
    ui::onboarding_phone::sockets(c, 0, 0, 280, 240, ui::onboarding_phone::kHomeNominal,
                                  ui::onboarding_phone::kHomeCenterY - 120);
    ui::design::center(c, line(), 212, 18, kUiMuted);
  }
  hal::display::markAllDirty();
}

const ::scene::Screen screen = {"Connect to app", nullptr, nullptr, tick, input, nullptr, draw, "phone", build, &kPaper};
const ::scene::Screen* const screens[] = {&screen};
core::health::RuntimePolicy policy() { auto p = core::health::whileBusy(false); p.allowAutomaticUpdate = false; return p; }
}  // namespace

App app = [] {
  App d = SCENE_APP_CATALOG_LIFECYCLE_POLICIES("Connect to app", "connect-phone", &screen, open, close,
                                               "src/apps/connect_phone_app.cpp", screens, nullptr, policy);
  d.onCover = close;
  d.onResume = open;
  return d;
}();
} }
