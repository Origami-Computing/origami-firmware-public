#pragma once
/**
 * @file home_readout.h
 * @brief Home timekeeping readout: the band under Kami's eyes that shows a
 *        running stopwatch, a countdown, or both.
 *
 * Approved layouts (artifacts/stopwatch/home-pill-options-v4.html):
 *   Stopwatch (C1)  one row: coral flag + lap number, lap time (Instrument 3,
 *                   ink), total (Instrument 2, grey). Before the first lap: a
 *                   coral play glyph and the total. Two rows when the row does
 *                   not fit the rounded opening: lap time, then flag/lap/total.
 *   Countdown (T1)  violet dial that empties + time (Instrument 3); coral in
 *                   the last 10 s; paused: grey pause glyph and grey digits.
 *   Both (B1)       countdown headline, stopwatch caption (Instrument 2); the
 *                   caption drops the total when it does not fit.
 * Fit decisions measure the actual text against display_safe_area's rounded
 * opening, so no layout clips at the corners.
 *
 * Pure presentation: callers pass values (no service access here). paint()
 * draws synchronously on the UI task into the caller's canvas, clearing and
 * owning the rows from kBandTop down; it retains nothing. The caller marks
 * the band dirty and keeps the eyes above kBandTop (home_eyes paint floor).
 */
#ifdef ORIGAMI_INSTRUMENT_FONT
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "assets/stopwatch_glyphs.h"
#include "config/display_safe_area.h"
#include "ui/instrument_text.h"
#include "ui/raster.h"
#include "ui/timer_controls.h"

namespace ui {
namespace home_readout {

constexpr int kBandTop = 190;  // eyes' lowest edge is 183 while a readout shows
constexpr uint16_t kInk = 0x0000, kPaper = 0xFFFF, kMuted = 0x94B2, kTrack = 0xE73C;
constexpr uint16_t kCoral = timer_controls::kActive, kViolet = timer_controls::kCountdownInk;
constexpr int kEdge = 4;  // clearance from the safe opening

struct Countdown {
  enum class State : uint8_t { None, Running, Paused } state = State::None;
  uint32_t remainingSec = 0, cycleSec = 0;
};
struct Stopwatch {
  bool running = false;  // shown only while running
  uint8_t lapCount = 0;
  uint32_t totalMs = 0, lapMs = 0;
};
struct Readout {
  Countdown countdown;
  Stopwatch stopwatch;
  bool active() const { return countdown.state != Countdown::State::None || stopwatch.running; }
};

enum class Layout : uint8_t { None, Stopwatch, StopwatchTwoRows, Countdown, Both, BothNoTotal };
inline const char* name(Layout l) {
  static const char* const kNames[] = {"none", "stopwatch", "stopwatch-two-rows", "countdown", "both",
                                       "both-no-total"};
  return kNames[(int)l];
}

// What a repaint depends on: compare to skip identical frames.
struct Key {
  uint8_t countdownState, lapCount, dialStep, stopwatchRunning;
  uint32_t countdownSec, totalSec, lapSec;
  bool operator==(const Key& o) const {
    return countdownState == o.countdownState && lapCount == o.lapCount && dialStep == o.dialStep &&
           stopwatchRunning == o.stopwatchRunning && countdownSec == o.countdownSec && totalSec == o.totalSec &&
           lapSec == o.lapSec;
  }
  bool operator!=(const Key& o) const { return !(*this == o); }
};

namespace detail {
namespace g = assets::stopwatch_glyphs;
inline const instrument::Font& font(uint8_t size) { return instrument::fonts[size - 1]; }

// "MM:SS", or "H:MM:SS" from one hour (whole seconds: Home ticks at 1 Hz).
inline void clock(uint32_t ms, char* out, size_t size) {
  const uint32_t s = ms / 1000u;
  if (s >= 3600u) snprintf(out, size, "%lu:%02lu:%02lu", (unsigned long)(s / 3600u), (unsigned long)(s / 60u % 60u),
                           (unsigned long)(s % 60u));
  else snprintf(out, size, "%02lu:%02lu", (unsigned long)(s / 60u), (unsigned long)(s % 60u));
}

inline float dialFraction(const Countdown& c) {
  return c.cycleSec ? fminf(1.f, (float)c.remainingSec / (float)c.cycleSec) : 0.f;
}

// One horizontal run of glyphs, laid out left to right on a shared baseline.
struct Item {
  enum Kind : uint8_t { Gap, Text, Mask, Dial } kind;
  int16_t gap;
  uint8_t size;  // Text: Instrument raster; Mask/Dial: 1 = aligned to size-3 digits
  uint16_t color;
  const char* text;
  const uint8_t* mask;
  float fraction;
};
inline Item gap(int px) { return {Item::Gap, (int16_t)px, 0, 0, nullptr, nullptr, 0}; }
inline Item text(const char* t, uint8_t size, uint16_t color) { return {Item::Text, 0, size, color, t, nullptr, 0}; }
inline Item mask(const uint8_t* m, bool big, uint16_t color) { return {Item::Mask, 0, (uint8_t)big, color, nullptr, m, 0}; }
inline Item dial(float f, uint16_t color) { return {Item::Dial, 0, 1, color, nullptr, nullptr, f}; }

inline int itemWidth(const Item& it) {
  switch (it.kind) {
    case Item::Gap: return it.gap;
    case Item::Text: return instrument_text::width(it.text, font(it.size));
    case Item::Mask: return 16;
    case Item::Dial: return 18;
  }
  return 0;
}
inline int runWidth(const Item* items, int n) {
  int w = 0;
  for (int i = 0; i < n; ++i) w += itemWidth(items[i]);
  return w;
}

// Usable width of the rows top..bottom inside the rounded opening.
inline int usableWidth(int top, int bottom) {
  const auto safe = safe_area::inset(safe_area::opening(display_safe_area::kProfile), display_safe_area::kProfile.padding);
  int lo = 0, hi = safe_area::kWidth;
  for (int y = top; y <= bottom; ++y) {
    int a = 0, b = safe_area::kWidth - 1;
    while (a < safe_area::kWidth && !safe_area::contains(safe, a, y)) ++a;
    while (b > 0 && !safe_area::contains(safe, b, y)) --b;
    if (a > lo) lo = a;
    if (b + 1 < hi) hi = b + 1;
  }
  return hi - lo - 2 * kEdge;
}

// Anti-aliased 18 px dial: track ring, remaining arc clockwise from 12 o'clock.
template <class C> void paintDial(C& c, int cx, int cy, float fraction, uint16_t color) {
  constexpr float kRadius = 9.f, kHalf = 1.5f;
  const float sweep = fraction * 6.2831853f;
  for (int y = cy - 10; y <= cy + 10; ++y)
    for (int x = cx - 10; x <= cx + 10; ++x) {
      const float dx = x + .5f - cx, dy = y + .5f - cy;
      const float d = fabsf(sqrtf(dx * dx + dy * dy) - (kRadius - kHalf)) - kHalf;
      const float cover = .5f - d;
      if (cover <= 0) continue;
      float angle = atan2f(dx, -dy);
      if (angle < 0) angle += 6.2831853f;
      const int a = (int)lroundf((cover > 1 ? 1 : cover) * 15);
      c.fillRect(x, y, 1, 1, raster::blend(angle <= sweep ? color : kTrack, kPaper, a));
    }
}

template <class C> void paintRun(C& c, const Item* items, int n, int baseline) {
  int x = 140 - runWidth(items, n) / 2;
  for (int i = 0; i < n; ++i) {
    const Item& it = items[i];
    switch (it.kind) {
      case Item::Gap: break;
      case Item::Text:
        instrument_text::text(c, it.text, x, baseline - font(it.size).ascent, font(it.size), it.color);
        break;
      case Item::Mask: raster::mask(c, it.mask, x, baseline - (it.size ? 18 : 15), 16, 16, it.color, kPaper); break;
      case Item::Dial: paintDial(c, x + 9, baseline - 10, it.fraction, it.color); break;
    }
    x += itemWidth(it);
  }
}

// The band is cleared to paper first and no two glyphs overlap, so coverage
// blends against white: no pixel read-back from the target.
template <class C> struct OnPaper {
  C& c;
  void fillRect(int x, int y, int w, int h, uint16_t color) { c.fillRect(x, y, w, h, color); }
};

// Rows used by the fit checks (digit tops to baselines, as previewed).
constexpr int kOneRowBase = 222, kHeadBase = 212, kCaptionBase = 233;
constexpr int kOneRowTop = 202, kCaptionTop = 219;

struct Strings { char lapNo[4], lap[12], total[12], countdown[12]; };
inline Strings strings(const Readout& r) {
  Strings s{};
  snprintf(s.lapNo, sizeof s.lapNo, "%u", (unsigned)r.stopwatch.lapCount + 1u);
  clock(r.stopwatch.lapMs, s.lap, sizeof s.lap);
  clock(r.stopwatch.totalMs, s.total, sizeof s.total);
  const uint32_t left = r.countdown.remainingSec > 5999u ? 5999u : r.countdown.remainingSec;  // 99:59
  snprintf(s.countdown, sizeof s.countdown, "%02lu:%02lu", (unsigned long)(left / 60u), (unsigned long)(left % 60u));
  return s;
}

// C1 one-row run. Returns item count.
inline int stopwatchRow(const Readout& r, const Strings& s, Item* out) {
  if (!r.stopwatch.lapCount) {
    out[0] = mask(g::kPlay[0].data, true, kCoral); out[1] = gap(8); out[2] = text(s.total, 3, kInk);
    return 3;
  }
  out[0] = mask(g::kFlag[0].data, true, kCoral); out[1] = gap(3); out[2] = text(s.lapNo, 2, kCoral);
  out[3] = gap(10); out[4] = text(s.lap, 3, kInk); out[5] = gap(10); out[6] = text(s.total, 2, kMuted);
  return 7;
}
// Caption form shared by the two-row C1 fallback (lap time above) and B1.
inline int stopwatchCaption(const Readout& r, const Strings& s, bool withLap, bool withTotal, Item* out) {
  if (!r.stopwatch.lapCount) {
    out[0] = mask(g::kPlay[0].data, false, kCoral); out[1] = gap(6); out[2] = text(s.total, 2, kInk);
    return 3;
  }
  int n = 0;
  out[n++] = mask(g::kFlag[0].data, false, kCoral); out[n++] = gap(3); out[n++] = text(s.lapNo, 2, kCoral);
  if (withLap) { out[n++] = gap(8); out[n++] = text(s.lap, 2, kInk); }
  if (withTotal) { out[n++] = gap(withLap ? 10 : 12); out[n++] = text(s.total, 2, kMuted); }
  return n;
}
inline int countdownRow(const Readout& r, const Strings& s, Item* out) {
  const auto& c = r.countdown;
  const bool paused = c.state == Countdown::State::Paused;
  out[0] = paused ? mask(g::kPause[0].data, true, kMuted) : dial(dialFraction(c), kViolet);
  out[1] = gap(8);
  out[2] = text(s.countdown, 3, paused ? kMuted : c.remainingSec <= 10 ? kCoral : kInk);
  return 3;
}
}  // namespace detail

// The layout paint() will use for these values (fit rule included).
inline Layout layout(const Readout& r) {
  using namespace detail;
  const bool sw = r.stopwatch.running, cd = r.countdown.state != Countdown::State::None;
  if (!sw && !cd) return Layout::None;
  if (!sw) return Layout::Countdown;
  const Strings s = strings(r);
  Item items[8];
  if (!cd) return runWidth(items, stopwatchRow(r, s, items)) <= usableWidth(kOneRowTop, kOneRowBase)
                      ? Layout::Stopwatch : Layout::StopwatchTwoRows;
  return runWidth(items, stopwatchCaption(r, s, true, true, items)) <= usableWidth(kCaptionTop, kCaptionBase)
             ? Layout::Both : Layout::BothNoTotal;
}

inline Key key(const Readout& r) {
  const bool cd = r.countdown.state != Countdown::State::None;
  return {(uint8_t)r.countdown.state, r.stopwatch.running ? r.stopwatch.lapCount : (uint8_t)0,
          (uint8_t)(cd ? lroundf(detail::dialFraction(r.countdown) * 120.f) : 0), (uint8_t)r.stopwatch.running,
          cd ? r.countdown.remainingSec : 0u, r.stopwatch.running ? r.stopwatch.totalMs / 1000u : 0u,
          r.stopwatch.running ? r.stopwatch.lapMs / 1000u : 0u};
}

// Clears the band and draws the readout. Returns the layout used.
template <class Target> Layout paint(Target& target, const Readout& r) {
  using namespace detail;
  target.fillRect(0, kBandTop, safe_area::kWidth, safe_area::kHeight - kBandTop, kPaper);
  OnPaper<Target> c{target};
  const Layout l = layout(r);
  if (l == Layout::None) return l;
  const Strings s = strings(r);
  Item items[8];
  int n;
  switch (l) {
    case Layout::Stopwatch:
      n = stopwatchRow(r, s, items);
      paintRun(c, items, n, kOneRowBase);
      break;
    case Layout::StopwatchTwoRows:
      items[0] = text(s.lap, 3, kInk);
      paintRun(c, items, 1, kHeadBase);
      n = stopwatchCaption(r, s, false, true, items);
      paintRun(c, items, n, kCaptionBase);
      break;
    case Layout::Countdown:
      n = countdownRow(r, s, items);
      paintRun(c, items, n, kOneRowBase);
      break;
    case Layout::Both:
    case Layout::BothNoTotal:
      n = countdownRow(r, s, items);
      paintRun(c, items, n, kHeadBase);
      n = stopwatchCaption(r, s, true, l == Layout::Both, items);
      paintRun(c, items, n, kCaptionBase);
      break;
    case Layout::None: break;
  }
  return l;
}

}  // namespace home_readout
}  // namespace ui
#endif
