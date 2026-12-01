#pragma once
#include <cmath>
#include <stdint.h>
#include <string.h>
#include "config/backend_host.h"
#include "config/ui_theme.h"
#include "qrcodegen.h"
#include "ui/eye_rig_raster.h"
#include "ui/onboarding_copy.h"
#include "ui/proposals/design_system.h"

// Phone-led setup views: the unpaired "open Kami on your phone" page and the
// eye arrival (leap). Eyes are always re-rasterized from the canonical rig at
// their final size (squash/stretch via width + closure), never bitmap-scaled.
// Painters are side-effect free; sound/haptics/events belong to the caller.
namespace ui { namespace onboarding_phone {

// Home-screen eye geometry (home_eyes: nominal 88, kHomeSpacing, centre y 127).
constexpr float kHomeNominal = 88.f, kHomeCenterY = 127.f;
// Unhurried on purpose: the leap is the moment people watch for.
constexpr int kFallMs = 700, kBlinkAt = 1300, kHappyAt = 1800, kCaptionAt = 2300;

// Surface adapter that keeps only covered rig pixels and paints them with a
// fixed ink, optionally dotted. Uncovered pixels leave the target untouched.
template<class C> struct Stencil {
  C& c; uint16_t ink; bool dotted; bool swap;
  Stencil(C& target, uint16_t color, bool dots) : c(target), ink(color), dotted(dots), swap(false) {}
  bool getSwapBytes() { return swap; } void setSwapBytes(bool v) { swap = v; }
  uint16_t readPixel(int, int) { return kUiBg; }
  void pushImage(int x, int y, int w, int, const uint16_t* data) {
    for (int col = 0; col < w; ++col) {
      const uint16_t raw = data[col], v = uint16_t((raw >> 8) | (raw << 8));
      if (((v >> 5) & 63) >= 35) continue;  // under half coverage (ink green=6, paper=63)
      const int px = x + col;
      if (dotted && (((px / 3) + (y / 3)) & 1)) continue;
      c.fillRect(px, y, 1, 1, ink);
    }
  }
};

// Dotted "empty socket" outlines: outer rig stencil dotted, inner rig erased.
template<class C> void sockets(C& c, int x, int y, int w, int h, float nominal, float offsetY = 0,
                               float ring = 6.f, uint16_t ink = kUiMuted) {
  const auto& pose = ui::eye_rig::kPresets[0].pose;
  Stencil<C> outer{c, ink, true}, inner{c, kUiBg, false};
  const float innerNominal = nominal - ring;
  // Same eye centres for both passes: separation scales with nominal*spacing.
  const float innerSpacing = ui::eye_rig::kHomeSpacing * nominal / innerNominal;
  ui::eye_rig::drawRaster(outer, x, y, w, h, pose, 1, kUiBg, nominal, 0, offsetY, false, 255, 0, -1,
                          ui::eye_rig::kHomeSpacing, 1);
  ui::eye_rig::drawRaster(inner, x, y, w, h, pose, 1, kUiBg, innerNominal, 0, offsetY, false, 255, 0, -1,
                          innerSpacing, 1);
}

template<class C> void setupQr(C& c, int x, int y, int box) {
  uint8_t temporary[qrcodegen_BUFFER_LEN_FOR_VERSION(5)], qr[qrcodegen_BUFFER_LEN_FOR_VERSION(5)];
  if (!qrcodegen_encodeText(KAMI_PHONE_SETUP_URL, temporary, qr, qrcodegen_Ecc_LOW, 1, 5,
                            qrcodegen_Mask_AUTO, true)) return;
  const int size = qrcodegen_getSize(qr), module = box / size;
  const int x0 = x + (box - size * module) / 2, y0 = y + (box - size * module) / 2;
  for (int row = 0; row < size; ++row)
    for (int col = 0; col < size; ++col)
      if (qrcodegen_getModule(qr, col, row)) c.fillRect(x0 + module * col, y0 + module * row, module, module, kUiFg);
}

// Unpaired first-boot page: the empty eye sockets and the setup QR, nothing else.
template<class C> void waiting(C& c) {
  c.fillRect(0, 0, 280, 240, kUiBg);
  sockets(c, 90, 4, 100, 66, 34.f, 0, 5.f);
  setupQr(c, 66, 80, 148);
}

struct Squash { float sx, sy, centerY; };
// Eye transform at t ms relative to touchdown (negative while falling).
inline Squash leapTransform(int t) {
  const float rest = 91.f / 67.f * kHomeNominal;           // neutral eye height
  const float ground = kHomeCenterY + rest * .5f;           // bottom edge at rest
  if (t < 0) {
    const float sy = 1.4f, sx = .8f;
    const float land = ground - rest * sy * .5f, start = -rest * sy * .5f - 8.f;
    const float p = float(t + kFallMs) / kFallMs;           // gravity: ease-in
    return {sx, sy, start + (land - start) * p * p};
  }
  // Land squash 1.18 x 0.72, then a damped spring back to 1 x 1.
  const float q = std::exp(-t / 220.f) * std::cos(t * 6.2831853f / 520.f);
  const float sx = 1 + .18f * q, sy = 1 - .28f * q;
  return {sx, sy, ground - rest * sy * .5f};
}

// Full-frame leap view. Before touchdown the dotted home sockets wait; the
// falling eyes composite over them. caption: show the follow-on-phone line.
template<class C> void leap(C& c, int t) {
  c.fillRect(0, 0, 280, 240, kUiBg);
  if (t < 0) sockets(c, 0, 0, 280, 240, kHomeNominal, kHomeCenterY - 120);
  if (t < -kFallMs) return;
  const Squash s = leapTransform(t);
  auto pose = ui::eye_rig::kPresets[0].pose;
  if (t >= kHappyAt) {
    const auto* happy = ui::eye_rig::preset("happy");
    if (happy) pose = ui::eye_rig::interpolate(pose, happy->pose, ui::eye_rig::clamp((t - kHappyAt) / 200.f, 0, 1));
  }
  float closure = s.sy / s.sx;
  if (t >= kBlinkAt) closure *= ui::eye_rig::blink(uint32_t(t - kBlinkAt) % 4200u);  // then idle blinks
  const float nominal = kHomeNominal * s.sx;
  const float height = 91.f / 67.f * nominal * pose.scale * closure;
  const int first = int(std::floor(s.centerY - height * .5f)) - 2, last = int(std::ceil(s.centerY + height * .5f)) + 2;
  if (last > 0 && first < 240)
    ui::eye_rig::drawRaster(c, 0, 0, 280, 240, pose, closure, kUiBg, nominal, 0, s.centerY - 120, true, 255,
                            first < 0 ? 0 : first, last > 240 ? 240 : last, ui::eye_rig::kHomeSpacing, 1);
  if (t >= kCaptionAt) ui::design::center(c, onboarding_copy::leap_caption, 212, 18, kUiMuted);
}

}}  // namespace ui::onboarding_phone
