#pragma once
// Shared painters for the phone-led onboarding home lessons (firmware + Screen Studio):
//   50 home       "This is my home screen." / any button continues
//   51 open_menu  "Rotate the scroll wheel" / "to enter menu"
//   52 menu_back  real main menu (3 rows), "Press A+B to go back"
//   25 (device) / 53 (Studio) talk  "Hold A+B" / "to talk to agent"
//
// Pure presentation header: owns no navigation, hardware or service sessions.
// Callers paint the live status bar on device (or Studio sample chrome) for
// home, open_menu and talk before calling drawHome / drawOpenMenu / drawTalk.
#include <algorithm>
#include <cmath>
#include <stdint.h>

#include "config/ui_theme.h"
#include "ui/eye_rig_raster.h"
#include "ui/menu_list.h"
#include "ui/onboarding_flow_view.h"
#include "ui/proposals/design_system.h"
#include "ui/rounded_fill.h"
#include "ui/shoulder_icons.h"

namespace ui { namespace home_lessons {

constexpr unsigned kHome = 50, kOpenMenu = 51, kMenuBack = 52, kStudioTalk = 53;
constexpr int kHomeLine1 = 180, kHomeLine2 = 202;  // raised: long second line clears case corners
constexpr int kLine1 = 184, kLine2 = 208;          // unboxed two-line instruction
constexpr int kMenuLine = 198;                     // one line, clear of 3rd row and corners
constexpr int kVisibleRows = 3;                    // fourth row gives way to the instruction
constexpr unsigned kBreathMs = 2600;

inline bool isHomePage(unsigned page) { return page >= kHome && page <= kMenuBack; }
inline bool handlesStudio(unsigned page) { return page >= kHome && page <= kStudioTalk; }

inline menu_list::Layout menuLayout() {
  menu_list::Layout layout;
  layout.bottom = layout.top + kVisibleRows * layout.pitch;
  return layout;
}

// Instructions breathe on a 2600 ms cosine from solid black to 45% and back,
// starting solid so they stay readable; eyes, icons, menu rows and status bar hold steady.
inline uint16_t breath(unsigned ms) {
  const float opacity = .725f + .275f * std::cos((ms % kBreathMs) * 6.2831853f / kBreathMs);
  return rounded_fill::blend(0, kUiBg, unsigned(opacity * 255 + .5f));
}

template <class C>
void homeEyes(C& c, unsigned ms) {
  eye_rig::RectSurface<C> eyes{c, kUiBg};
  const float closure = ms >= 1100u ? eye_rig::blink(uint32_t(ms - 1100u) % 4200u) : 1.f;
  eye_rig::drawRaster(eyes, 0, 40, 280, 138, eye_rig::kPresets[0].pose, closure, kUiBg,
                      88.4f, 0, 0, false, 255, 0, -1, eye_rig::kHomeSpacing, 1.f);
}

// Canonical onboarding shoulder icons flanking the first line.
template <class C>
void shoulders(C& c, int line = kLine1, int inset = 37) {
  shoulder_icons::draw(c, shoulder_icons::Side::A, inset, line - 2);
  shoulder_icons::draw(c, shoulder_icons::Side::B, 256 - inset, line - 2);
}

// Onboarding wheel, half off the right edge beside the physical control.
template <class C>
struct WheelEdge {
  C& c;
  void fillRect(int x, int y, int w, int h, uint16_t ink) {
    x += 42;
    y -= 26;
    const int right = std::min(280, x + w);
    const int bottom = std::min(176, y + h);
    const int top = std::max(36, y);
    if (x < right && top < bottom) c.fillRect(x, top, right - x, bottom - top, ink);
  }
};

template <class C>
void caption(C& c, unsigned ms, const char* one, const char* two, int line1 = kLine1, int line2 = kLine2) {
  const uint16_t ink = breath(ms);
  design::center(c, one, line1, design::standard, ink);
  design::center(c, two, line2, design::standard, ink);
}

template <class C>
void drawHomeContent(C& c, unsigned ms) {
  homeEyes(c, ms);
  caption(c, ms, "This is my home screen.", "Press any button to continue", kHomeLine1, kHomeLine2);
}

template <class C>
void drawOpenMenuContent(C& c, unsigned ms) {
  homeEyes(c, ms);
  WheelEdge<C> edge{c};
  onboarding_flow::wheel(edge, 12.f * std::round((90.f + 48.f * std::sin(ms * 6.2831853f / 2600)) / 12.f), false, kUiBg);
  caption(c, ms, "Rotate the scroll wheel", "to enter menu");
}

template <class C>
void drawTalkContent(C& c, unsigned ms) {
  homeEyes(c, ms);
  shoulders(c);
  caption(c, ms, "Hold A+B", "to talk to agent");
}

template <class C>
void drawMenuFooter(C& c, unsigned ms) {
  const int top = menuLayout().bottom;
  c.fillRect(0, top, 280, 240 - top, kUiBg);
  shoulders(c, kMenuLine, 14);
  design::center(c, "Press A+B to go back", kMenuLine, design::standard, breath(ms));
}

template <class C, class Items>
void drawMenuStatic(C& c, int count, int selected, Items itemAt, unsigned ms) {
  selected = count > 0 ? std::max(0, std::min(count - 1, selected)) : 0;
  const int first = std::max(0, selected - (kVisibleRows - 1));
  const auto layout = menuLayout();
  const menu_list::Pose pose{
      float(layout.top + selected * layout.pitch),
      float(layout.top + selected * layout.pitch + layout.height),
      float(first * layout.pitch),
  };
  menu_list::paint(c, pose, count, selected, itemAt, ms, layout);
  drawMenuFooter(c, ms);
}

}}  // namespace ui::home_lessons
