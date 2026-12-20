#include "control/native_apps.h"
#ifdef ORIGAMI_NATIVE_APPS
#include "app.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "services/kapp_abi.h"
#include "services/native_apps.h"
#ifdef ARDUINO
#include "services/vibration.h"
#endif
#include "ui/nav_controls.h"
#include <string.h>

namespace control {
namespace native_apps {
namespace {

void (*originalExit)() = nullptr;
const KamiCAppDescriptor* s_capp = nullptr;
int s_callbackDepth = 0;
bool s_popRequested = false;
void (*s_deferredPop)() = nullptr;
bool s_exiting = false;
bool s_enteredOnce = false;

struct CallbackScope {
  CallbackScope() { ++s_callbackDepth; }
  ~CallbackScope() { --s_callbackDepth; }
};

void flushDeferredPop() {
  if (s_callbackDepth != 0 || s_exiting || !s_popRequested) return;
  s_popRequested = false;
  void (*popFn)() = s_deferredPop;
  s_deferredPop = nullptr;
  if (popFn) popFn();
}

int32_t translateInput(hal::input::EventType t) {
  using ET = hal::input::EventType;
  switch (t) {
    case ET::Scroll:          return KAMI_INPUT_SCROLL;
    case ET::ButtonA_Tap:     return KAMI_INPUT_BTN_A_TAP;
    case ET::ButtonB_Tap:     return KAMI_INPUT_BTN_B_TAP;
    case ET::ButtonC_Tap:     return KAMI_INPUT_BTN_C_TAP;
    case ET::ButtonA_Press:   return KAMI_INPUT_BTN_A_PRESS;
    case ET::ButtonA_Release: return KAMI_INPUT_BTN_A_RELEASE;
    case ET::ButtonB_Press:   return KAMI_INPUT_BTN_B_PRESS;
    case ET::ButtonB_Release: return KAMI_INPUT_BTN_B_RELEASE;
    case ET::ButtonC_Press:   return KAMI_INPUT_BTN_C_PRESS;
    case ET::ButtonC_Release: return KAMI_INPUT_BTN_C_RELEASE;
    case ET::Chord_AB:        return KAMI_INPUT_CHORD_AB;
    default:                  return KAMI_INPUT_NONE;
  }
}

void cappEnter() {
  const KamiCAppDescriptor* app = s_capp;
  if (!s_enteredOnce && app && app->on_enter) {
    s_enteredOnce = true;
    CallbackScope scope;
    app->on_enter(kami_kapp_abi_v1());
  }
}

void cappScreenEnter() {
  const KamiCAppDescriptor* app = s_capp;
  if (!s_enteredOnce && app && app->on_enter) {
    s_enteredOnce = true;
    CallbackScope scope;
    app->on_enter(kami_kapp_abi_v1());
  }
  hal::display::markAllDirty();
}

void cappScreenExit() {}

void cappScreenTick(uint32_t nowMs) {
  flushDeferredPop();
  const KamiCAppDescriptor* app = s_capp;
  if (app && app->on_tick) {
    CallbackScope scope;
    app->on_tick(nowMs);
  }
  flushDeferredPop();
}

void cappScreenInput(hal::input::InputEvent ev) {
  const int32_t code = translateInput(ev.type);
  const KamiCAppDescriptor* app = s_capp;
  if (app && app->on_input && code != KAMI_INPUT_NONE) {
    CallbackScope scope;
    app->on_input(code, ev.delta);
  }
  flushDeferredPop();
}

bool cappScreenChord() {
  bool handled = false;
  const KamiCAppDescriptor* app = s_capp;
  if (app && app->on_chord) {
    CallbackScope scope;
    handled = app->on_chord();
  }
  if (s_callbackDepth == 0 && s_popRequested) {
    flushDeferredPop();
    return true;  // Self-popped cleanly; prevent NavHandler::handleChord() double-pop.
  }
  return handled;  // Yield to NavHandler to pop back safely when false.
}

void cappScreenDraw(TFT_eSprite& canvas) {
  const KamiCAppDescriptor* app = s_capp;
  if (!app || !app->on_draw) return;
  auto* px = static_cast<uint16_t*>(canvas.getPointer());
  CallbackScope scope;
  app->on_draw(px, canvas.width(), canvas.height());
}

const ::scene::Screen kCAppScreen = {
    "Native Game",
    cappScreenEnter,
    cappScreenExit,
    cappScreenTick,
    cappScreenInput,
    cappScreenChord,
    cappScreenDraw,
    "kapp",
    nullptr,
};

const ::scene::Screen* const kCAppScreens[] = {&kCAppScreen};

void cappCover() {
#if defined(ARDUINO) || defined(KAPP_ABI_HOST_TEST)
  CallbackScope scope;
  services::kapp_abi::onCover();
#endif
#ifdef ARDUINO
  services::vibration::release(services::vibration::Owner::Widget);
#endif
}

void cappResume() {
#if defined(ARDUINO) || defined(KAPP_ABI_HOST_TEST)
  CallbackScope scope;
  services::kapp_abi::onResume();
#endif
}

extern App s_cappHost;

void cappExit() {
  if (s_exiting) return;
  s_exiting = true;
  s_enteredOnce = false;
  s_popRequested = false;
  s_deferredPop = nullptr;
  const KamiCAppDescriptor* exiting = s_capp;
  s_capp = nullptr;
  if (exiting && exiting->on_exit) exiting->on_exit();
#if defined(ARDUINO) || defined(KAPP_ABI_HOST_TEST)
  services::kapp_abi::endSession();
#endif
  s_cappHost.name = "Native App";
  s_cappHost.id = "kapp";
  services::native_apps::retire();
  s_exiting = false;
}

App s_cappHost = {
    "Native App",
    &kCAppScreen,
    nullptr,
    nullptr,
    cappExit,
    "kapp",
    "src/control/native_apps.cpp",
    kCAppScreens,
    1,
    nullptr,
    nullptr,
    cappEnter,
    cappResume,
    nullptr,
    cappCover,
};

void legacyExit() {
  if (originalExit) originalExit();
  originalExit = nullptr;
  services::native_apps::retire();
  // Never free here: the app may have called NavHandler::pop from its own
  // input callback. Both that code and exitApp's descriptor remain borrowed.
}

}  // namespace

bool inCallback() { return s_callbackDepth > 0 || s_exiting; }

void requestPop(void (*popFn)()) {
  if (s_exiting) return;
  s_popRequested = true;
  if (popFn) s_deferredPop = popFn;
}

bool openPrepared() {
  void* descriptor = nullptr;
  if (!services::native_apps::activate(descriptor)) return false;

  // Check for stable C ABI vtable descriptor first (magic == KAMI_CAPP_MAGIC).
  const auto* maybeCApp = static_cast<const KamiCAppDescriptor*>(descriptor);
  if (maybeCApp->magic == KAMI_CAPP_MAGIC) {
    if (maybeCApp->abi_version != KAMI_KAPP_ABI_VERSION || !maybeCApp->name || !maybeCApp->on_draw) {
      services::native_apps::retire();
      return false;
    }
    s_enteredOnce = false;
    s_popRequested = false;
    s_deferredPop = nullptr;
    s_exiting = false;
    s_capp = maybeCApp;
    s_cappHost.name = maybeCApp->name;
    s_cappHost.id = maybeCApp->id ? maybeCApp->id : "kapp";
#if defined(ARDUINO) || defined(KAPP_ABI_HOST_TEST)
    services::kapp_abi::beginSession(maybeCApp->id);
#endif
    if (!NavHandler::instance().open(&s_cappHost)) {
#if defined(ARDUINO) || defined(KAPP_ABI_HOST_TEST)
      services::kapp_abi::endSession();
#endif
      s_enteredOnce = false;
      s_capp = nullptr;
      s_cappHost.name = "Native App";
      s_cappHost.id = "kapp";
      s_popRequested = false;
      s_deferredPop = nullptr;
      services::native_apps::retire();
      return false;
    }
    return true;
  }

  // Legacy C++ App* native module path.
  auto* app = static_cast<App*>(descriptor);
  if (!app->name || !app->initialScreen) {
    services::native_apps::retire();
    return false;
  }
  originalExit = app->onExit;
  app->onExit = legacyExit;
  if (!NavHandler::instance().open(app)) {
    app->onExit = originalExit;
    originalExit = nullptr;
    services::native_apps::retire();
    return false;
  }
  return true;
}

void collect() { services::native_apps::collect(); }

}  // namespace native_apps
}  // namespace control
#else
namespace control {
namespace native_apps {
bool openPrepared() { return false; }
void collect() {}
}  // namespace native_apps
}  // namespace control
#endif
