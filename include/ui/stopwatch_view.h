#pragma once
/**
 * @file stopwatch_view.h
 * @brief Stopwatch Glyph Dock painters (docs/handoff-ui-nitpicks, Option 1).
 *
 * Full-panel 280x240 white view, status bar hidden. Geometry comes from the
 * approved preview: back arrow + HH:MM clock + 16x16 state indicator at x241,
 * centred elapsed time (54 px raster, 45 px once laps exist), three 30 px lap
 * rows from y98 with scroll chevrons at x262, and a centred dock at y203:
 *   A  left shoulder + lap flag      (on while running)
 *   C  knob + reset                  (on when there is time to clear)
 *   B  right shoulder + play/pause   (always on)
 * Painters draw synchronously on the UI task into the caller's canvas and
 * retain nothing. Each one clears the band it owns, so callers can repaint
 * and transfer only that band.
 */
#ifdef ORIGAMI_INSTRUMENT_FONT
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "assets/stopwatch_glyphs.h"
#include "config/ui_theme.h"
#include "core/stopwatch.h"
#include "ui/instrument_text.h"
#include "ui/raster.h"
#include "ui/timer_controls.h"

namespace stopwatch_view {
namespace g = assets::stopwatch_glyphs;

constexpr uint16_t kInk = 0x0000, kPaper = 0xFFFF;
constexpr uint16_t kMuted = 0x94B2;       // #949494
constexpr uint16_t kOff = 0xCE79;         // #949494 at 45% over white
constexpr uint16_t kShoulder = 0xF945;    // #FF2828
constexpr uint16_t kCoral = ui::timer_controls::kActive;  // #FF5149

// Bands (y, height) each painter owns. The content band covers time and laps.
struct Band { int16_t y, h; };
constexpr Band kTopBand{8, 30}, kContentBand{38, 160}, kDockBand{196, 32};
constexpr int kIndicatorX = 241, kIndicatorY = 16;
constexpr int kListLeft = 28, kListRight = 252, kListTop = 98, kRowH = 30, kVisibleRows = 3;
constexpr int kChevronX = 262;

enum class Indicator : uint8_t { Stopped, Running, Paused };
enum Cluster : uint8_t { kLapCluster, kResetCluster, kRunCluster, kClusterCount };

// Elapsed time placement: idle 54 px (raster 6) / with laps 45 px (raster 5).
struct TimePose { int baseline; uint8_t size; };
constexpr TimePose kIdleTime{121, 6}, kLapTime{78, 5};

inline const instrument::Font& font(uint8_t size) { return instrument::fonts[size - 1]; }

// Largest raster that fits centred in the 276 px cased opening with 5 px
// margins. "00:00.00" at 54 px is 257 px wide (as in the preview); hours
// ("1:00:00.00", 305 px) drop to the 45 px raster.
constexpr int kMaxTimeWidth = 266;
inline uint8_t fittedSize(const char* text, uint8_t preferred) {
  uint8_t size = preferred;
  while (size > 2 && ui::instrument_text::width(text, font(size)) > kMaxTimeWidth) --size;
  return size;
}

template <class C> void clear(C& c, Band band) { c.fillRect(0, band.y, 280, band.h, kPaper); }

template <class C> void topBar(C& c) {
  clear(c, kTopBand);
  ui::timer_controls::back(c);
  ui::timer_controls::clock(c, kPaper);
}

// opacity15: 15 = solid; Running breathes between 15 and ~5 like the preview.
template <class C> void indicator(C& c, Indicator state, int opacity15 = 15) {
  c.fillRect(kIndicatorX, kIndicatorY, 16, 16, kPaper);
  const uint16_t ink = ui::raster::blend(kInk, kPaper, opacity15);
  if (state == Indicator::Stopped) {
    c.fillRect(kIndicatorX, kIndicatorY, 16, 16, kCoral);
  } else if (state == Indicator::Running) {
    for (int i = 0; i < 8; ++i) c.fillRect(kIndicatorX + 1 + i, kIndicatorY + i, 1, 16 - 2 * i, ink);
  } else {
    c.fillRect(kIndicatorX + 1, kIndicatorY, 5, 16, ink);
    c.fillRect(kIndicatorX + 10, kIndicatorY, 5, 16, ink);
  }
}

// Centred elapsed time with its baseline at `baseline`. Caller clears the band.
template <class C> void time(C& c, const char* text, int baseline, uint8_t size, int opacity15 = 15) {
  const auto& f = font(size);
  const int x = 140 - ui::instrument_text::width(text, f) / 2;
  ui::instrument_text::text(c, text, x, baseline - f.ascent, f, ui::raster::blend(kInk, kPaper, opacity15));
}

// Lap rows, newest first. scrollPx offsets the list; the newest row may slide
// in from enterOffset (negative) at enterOpacity. Clipped to the list window.
// Like the preview's transparent list, it paints over an already cleared band:
// the idle elapsed time extends below kListTop.
template <class C>
void laps(C& c, const core::stopwatch::Stopwatch& sw, int scrollPx, int enterOffset, int enterOpacity15) {
  const int n = sw.lapCount();
  if (!n) return;
  c.setViewport(kListLeft - 2, kListTop, kListRight - kListLeft + 4, kRowH * kVisibleRows, false);
  const auto& f = font(2);
  char label[12], value[12];
  for (int row = 0; row < n; ++row) {
    const int top = kListTop + row * kRowH - scrollPx + (row == 0 ? enterOffset : 0);
    if (top >= kListTop + kRowH * kVisibleRows || top + kRowH <= kListTop) continue;
    const int index = n - 1 - row;
    const int opacity = row == 0 ? enterOpacity15 : 15;
    snprintf(label, sizeof(label), "Lap %d", index + 1);
    core::stopwatch::format(sw.lapSplit((uint8_t)index), value, sizeof(value));
    const int y = top + 21 - f.ascent;
    ui::instrument_text::text(c, label, kListLeft + 2, y, f, ui::raster::blend(kMuted, kPaper, opacity));
    ui::instrument_text::text(c, value, kListRight - 2 - ui::instrument_text::width(value, f), y, f,
                              ui::raster::blend(kInk, kPaper, opacity));
  }
  c.resetViewport();
}

template <class C> void glyph(C& c, const g::Glyph& m, int x, int y, uint16_t ink) {
  ui::raster::mask(c, m.data, x, y, m.width, m.height, ink, kPaper);
}

template <class C> void chevrons(C& c, bool up, bool down) {
  c.fillRect(kChevronX, kListTop + 4, g::kChevronUp.width, g::kChevronUp.height, kPaper);
  c.fillRect(kChevronX, kListTop + kRowH * kVisibleRows - 10, g::kChevronDown.width, g::kChevronDown.height, kPaper);
  if (up) glyph(c, g::kChevronUp, kChevronX, kListTop + 4, kInk);
  if (down) glyph(c, g::kChevronDown, kChevronX, kListTop + kRowH * kVisibleRows - 10, kInk);
}

// Pop scale index (0..kPopScales-1) for the preview's 280 ms "pop" keyframes:
// scale 1 -> 1.28 at 40% -> 1, CSS ease on each segment.
inline int popScale(uint32_t ageMs) {
  if (ageMs >= 280) return 0;
  const float t = ageMs / 280.f;
  const float u = t < .4f ? t / .4f : 1.f - (t - .4f) / .6f;
  const float eased = u * u * (3.f - 2.f * u);
  return (int)lroundf(eased * (g::kPopScales - 1));
}

struct DockState { bool running, canLap, canReset; uint8_t popScale[kClusterCount]; };

// One cluster: shoulder/knob at (x, y0) and its action glyph 5 px to the right,
// both 16 px tall boxes from y203; scaled about the cluster centre when popping.
template <class C>
void cluster(C& c, int left, const g::Glyph* control, int controlW, int controlDy, const g::Glyph* action,
             uint16_t controlInk, uint16_t actionInk, int scale) {
  const int width = controlW + 5 + 16, top = 203;
  const float s = g::kPopPercent[scale] / 100.f;
  const float cx = left + width / 2.f, cy = top + 8.f;
  auto place = [&](const g::Glyph& m, float gx, float gy, uint16_t ink) {
    glyph(c, m, (int)lroundf(cx + (gx - cx) * s), (int)lroundf(cy + (gy - cy) * s), ink);
  };
  place(control[scale], left, top + controlDy, controlInk);
  place(action[scale], left + controlW + 5, top, actionInk);
}

template <class C> void dock(C& c, const DockState& d) {
  clear(c, kDockBand);
  // Centred dock: 37 + 30 + 35 + 30 + 37 = 169 px from x55.
  cluster(c, 55, g::kShoulderL, 16, 2, g::kFlag, d.canLap ? kShoulder : kOff, d.canLap ? kInk : kOff,
          d.popScale[kLapCluster]);
  cluster(c, 122, g::kKnob, 14, 1, g::kReset, d.canReset ? kInk : kOff, d.canReset ? kInk : kOff,
          d.popScale[kResetCluster]);
  cluster(c, 187, g::kShoulderR, 16, 2, d.running ? g::kPause : g::kPlay, kShoulder, kInk, d.popScale[kRunCluster]);
}

}  // namespace stopwatch_view
#endif
