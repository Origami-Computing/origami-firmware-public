"""Exercise the production core::stopwatch model under ASan/UBSan.

Covers start/stop/resume accumulation, laps only while running, split
arithmetic, the 99-lap ceiling, reset semantics (no-op at zero), saturation at
99:59:59.99, millis() wrap, press-time stamps earlier than the start, and
display formatting. Pure model only: no rendering, input or device timing.

Also covers services::stopwatch's deep-sleep carry math and retained-record
check (core::stopwatch::resumeCarry / recordCheck), and the Home readout
painter (ui/home_readout.h): its layout/fit decisions for long values against
the measured rounded opening, and that every painted pixel stays inside the
safe area and below the band top.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''#include "core/stopwatch.h"
#include <cassert>
#include <cstdio>
#include <cstring>
using core::stopwatch::Stopwatch;
static void fmt(uint32_t ms, const char* want) {
  char out[12]; core::stopwatch::format(ms, out, sizeof out);
  if (strcmp(out, want)) { fprintf(stderr, "%u -> %s want %s\n", ms, out, want); assert(false); }
}
int main() {
  Stopwatch w;
  assert(!w.running() && !w.hasTime(0) && w.lapCount() == 0 && w.elapsed(5000) == 0);
  assert(!w.reset(0));                         // nothing to clear
  assert(!w.lap(10));                          // lap while stopped: ignored
  assert(w.toggle(1000) && w.running());       // start
  assert(w.elapsed(1000) == 0 && w.elapsed(2500) == 1500);
  assert(w.elapsed(900) == 0);                 // a stamp before start never goes negative
  assert(w.lap(2000) && w.lap(4500) && w.lapCount() == 2);
  assert(w.lapSplit(0) == 1000 && w.lapSplit(1) == 2500 && w.currentLap(5000) == 500);
  assert(!w.toggle(6000) && !w.running());     // stop
  assert(w.elapsed(60000) == 5000);            // frozen while stopped
  assert(!w.lap(7000) && w.lapCount() == 2);   // no laps while stopped
  assert(w.toggle(10000));                     // resume
  assert(w.elapsed(10250) == 5250);
  assert(w.reset(10300) && !w.running() && w.lapCount() == 0 && w.elapsed(20000) == 0);
  assert(!w.reset(20000));
  // Reset while running also stops and clears.
  w.toggle(0); assert(w.reset(10) && !w.running() && !w.hasTime(99));
  // millis() wrap.
  w.toggle(0xFFFFFF00u); assert(w.elapsed(0x100u) == 0x200u); w.reset(0x100u);
  // Lap ceiling.
  w.toggle(0);
  for (unsigned i = 1; i <= core::stopwatch::kMaxLaps; ++i) assert(w.lap(i * 10));
  assert(!w.lap(5000) && w.lapCount() == core::stopwatch::kMaxLaps);
  assert(w.lapSplit(98) == 10);
  w.reset(6000);
  // Saturation at the display ceiling, across stop/resume.
  w.toggle(0); w.toggle(core::stopwatch::kMaxElapsedMs + 5000);
  assert(w.elapsed(0) == core::stopwatch::kMaxElapsedMs);
  w.toggle(1); assert(w.elapsed(4000000000u) == core::stopwatch::kMaxElapsedMs);
  fmt(0, "00:00.00"); fmt(9, "00:00.00"); fmt(10, "00:00.01"); fmt(61234, "01:01.23");
  fmt(3599999, "59:59.99"); fmt(3600000, "1:00:00.00"); fmt(core::stopwatch::kMaxElapsedMs, "99:59:59.99");
  fmt(4000000000u, "99:59:59.99");
  puts("PASS start/stop/resume, laps, splits, 99-lap ceiling, reset, wrap, saturation, formatting");

  // Deep-sleep carry: stamped clock 5 s at RTC 1 s; woke 20 s later at millis 300.
  using core::stopwatch::resumeCarry;
  assert(300u + resumeCarry(5000, 1000000ull, 21000000ull, 300) == 25000u);
  assert(300u + resumeCarry(5000, 21000000ull, 1000000ull, 300) == 5000u);  // RTC behind: no time slept
  assert(10u + resumeCarry(0xFFFFFF00u, 0, 512000ull, 10) == 0x100u);      // service clock wraps like millis
  // A carried running watch keeps counting from where it was.
  Stopwatch r; r.toggle(1000); r.lap(3000);
  const uint32_t carry = resumeCarry(4000, 0, 60000000ull, 50);
  assert(r.elapsed(50 + carry) == 63000 && r.currentLap(50 + carry) == 61000);
  // Record check rejects any changed byte.
  unsigned char bytes[16] = {1, 2, 3};
  const uint32_t sealed = core::stopwatch::recordCheck(bytes, sizeof bytes);
  bytes[15] ^= 1; assert(core::stopwatch::recordCheck(bytes, sizeof bytes) != sealed);
  puts("PASS deep-sleep carry and retained-record check");
}
'''

READOUT = r'''#include "core/stopwatch.h"
#include "ui/home_readout.h"
#include "ui/safe_area_geometry.h"
#include <Fonts/Instrument/data.inc>
#include <cassert>
#include <cstdio>
#include <cstring>
namespace hr = ui::home_readout;
struct Canvas {
  uint16_t px[240][280];
  void clear() { for (auto& row : px) for (auto& p : row) p = 0x1234; }  // sentinel: not paper
  void fillRect(int x, int y, int w, int h, uint16_t c) {
    for (int yy = y; yy < y + h; ++yy) for (int xx = x; xx < x + w; ++xx)
      if (xx >= 0 && xx < 280 && yy >= 0 && yy < 240) px[yy][xx] = c;
  }
};
static Canvas canvas;
static hr::Readout sw(uint8_t laps, uint32_t lapMs, uint32_t totalMs) {
  hr::Readout r; r.stopwatch = {true, laps, totalMs, lapMs}; return r;
}
static hr::Readout cd(hr::Readout r, uint32_t left, uint32_t of, bool paused = false) {
  r.countdown.state = paused ? hr::Countdown::State::Paused : hr::Countdown::State::Running;
  r.countdown.remainingSec = left; r.countdown.cycleSec = of; return r;
}
static void expect(const hr::Readout& r, hr::Layout want, const char* what) {
  const auto got = hr::layout(r);
  if (got != want) { fprintf(stderr, "%s: %s want %s\n", what, hr::name(got), hr::name(want)); assert(false); }
  canvas.clear();
  assert(hr::paint(canvas, r) == want);
  const auto safe = ui::safe_area::inset(ui::safe_area::opening(display_safe_area::kProfile),
                                         display_safe_area::kProfile.padding);
  int ink = 0;
  for (int y = 0; y < 240; ++y) for (int x = 0; x < 280; ++x) {
    const uint16_t p = canvas.px[y][x];
    if (y < hr::kBandTop) { assert(p == 0x1234); continue; }  // the eyes' rows are untouched
    assert(p != 0x1234);                                      // the whole band is owned
    if (p == hr::kPaper) continue;
    ++ink;
    if (!ui::safe_area::contains(safe, x, y)) { fprintf(stderr, "%s: ink at %d,%d outside safe\n", what, x, y); assert(false); }
  }
  assert(want == hr::Layout::None ? ink == 0 : ink > 50);
}
int main() {
  const uint32_t S = 1000, M = 60 * S, H = 60 * M;
  expect(hr::Readout{}, hr::Layout::None, "idle");
  hr::Readout stopped = sw(3, 5 * S, 20 * S); stopped.stopwatch.running = false;
  expect(stopped, hr::Layout::None, "stopped stopwatch hides");
  expect(sw(0, 12 * S, 12 * S), hr::Layout::Stopwatch, "before first lap");
  expect(sw(4, 41 * S, 3 * M), hr::Layout::Stopwatch, "lap 5");
  expect(sw(0, 1 * H, 1 * H), hr::Layout::Stopwatch, "no laps, total over an hour");
  expect(sw(12, 4 * M, 1 * H + 2 * M), hr::Layout::Stopwatch, "lap 13, total over an hour");
  expect(sw(2, 1 * H + 5 * S, 1 * H + 30 * M), hr::Layout::StopwatchTwoRows, "lap over an hour");
  expect(sw(99, 30 * S, 1 * H), hr::Layout::StopwatchTwoRows, "lap 100");
  expect(sw(99, 1 * H, core::stopwatch::kMaxElapsedMs), hr::Layout::StopwatchTwoRows, "ceiling");
  expect(cd(hr::Readout{}, 272, 300), hr::Layout::Countdown, "countdown");
  expect(cd(hr::Readout{}, 5995, 5995), hr::Layout::Countdown, "countdown maximum");
  expect(cd(hr::Readout{}, 9, 300), hr::Layout::Countdown, "countdown last seconds");
  expect(cd(hr::Readout{}, 120, 300, true), hr::Layout::Countdown, "countdown paused");
  expect(cd(sw(2, 41 * S, 3 * M), 272, 300), hr::Layout::Both, "both");
  expect(cd(sw(0, 1 * H, 1 * H), 272, 300), hr::Layout::Both, "both, no laps");
  expect(cd(sw(99, 1 * H, core::stopwatch::kMaxElapsedMs), 5995, 5995), hr::Layout::BothNoTotal, "both at ceiling");
  // Repaint key: changes with the shown second, not with milliseconds.
  assert(hr::key(sw(1, 1000, 2000)) == hr::key(sw(1, 1999, 2999)));
  assert(hr::key(sw(1, 1000, 2000)) != hr::key(sw(1, 2000, 3000)));
  assert(hr::key(sw(1, 1000, 2000)) != hr::key(sw(2, 1000, 2000)));
  puts("PASS home readout layouts, fit rule and safe-area containment");
}
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    (path / 'test.cpp').write_text(SOURCE)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-I', str(ROOT / 'include'), str(path / 'test.cpp'),
                    '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
    (path / 'readout.cpp').write_text(READOUT)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-DORIGAMI_INSTRUMENT_FONT', '-I', str(ROOT / 'include'),
                    '-I', str(ROOT / 'lib/TB_TFT_eSPI'), str(path / 'readout.cpp'), '-o', str(path / 'readout')],
                   check=True)
    subprocess.run([str(path / 'readout')], check=True)
