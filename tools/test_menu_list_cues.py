#!/usr/bin/env python3
"""Shared menu row cues (include/ui/menu_list.h) on the real painter.

Checks the caret/dot/value rails against the approved preview geometry, that no
label ink reaches a cue, that unfocused long labels end in "..." and that a
focused row's turning icon repaints its row once per 75 ms frame and stops when
the focus moves. Needs a C++17 compiler; links src/ui/icon_motion.cpp."""
import subprocess, tempfile
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
CODE = r'''
#include "ui/menu_list.h"
#include "assets/menu_icons.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace ui;
struct Canvas {
  std::vector<uint16_t> px = std::vector<uint16_t>(280 * 240, 0xffff);
  void fillRect(int x, int y, int w, int h, uint16_t c) {
    for (int j = std::max(0, y); j < std::min(240, y + h); ++j)
      for (int i = std::max(0, x); i < std::min(280, x + w); ++i) px[j * 280 + i] = c;
  }
};
struct List { int selected = 0, scrollFirst = 0, totalItems = 0, visibleRows = 4; void clampScroll() {} };
static ListItem row(const char* label, bool caret, bool dot, const char* value, bool valueCaret = false) {
  ListItem item; item.label = label; item.fg = 0; item.opensScreen = caret; item.checked = dot;
  item.value = value; item.valueCaret = valueCaret; item.icon = assets::menu_icons::kWifi;
  return item;
}
int main() {
  using menu_list::cues;
  const char* longName = "SFO Free Wi-Fi Passpoint Extended Network";
  // The rails from the approved preview.
  auto c = cues(row(longName, true, false, nullptr));      assert(c.caret && !c.dotX && c.labelRight == 241);
  c = cues(row(longName, true, true, nullptr));             assert(c.caret && c.dotX == 238 && c.labelRight == 227);
  c = cues(row(longName, false, true, nullptr));            assert(!c.caret && c.dotX == 252 && c.labelRight == 241);
  c = cues(row("Alarm", true, false, "07:00", true));       assert(c.caret && c.valueRight == 238);
  assert(c.labelRight == 238 - proportional::width("07:00", 20) - 8);
  c = cues(row("Alarm", true, false, "No Wi-Fi"));          assert(!c.caret && c.valueRight == 248);
  c = cues(row("Firmware", false, false, "1.8.2"));        assert(!c.caret && c.valueRight == 248);
  c = cues(row("Low power", false, true, "On"));            assert(c.valueRight == 241);
  c = cues(row("Plain", false, false, nullptr));            assert(c.labelRight == 246);
  // Alarms list: Morning Alarm's time, the green "on" dot and the caret all show.
  c = cues(row("Morning Alarm", true, true, "07:00", true)); assert(c.caret && c.dotX == 238 && c.valueRight == 227);
  assert(c.labelRight == 227 - proportional::width("07:00", 20) - 8);
  {
    ListItem on = row("Morning Alarm", true, true, "07:00", true);
    on.indicatorFg = icon_motion::color::kGreen;
    const ListItem items[2] = {on, on};  // Row 0 focused (pill), row 1 not.
    Canvas canvas;
    menu_list::paint(canvas, menu_list::Pose{16, 66, 0}, 2, 0, [&](int i) { return items[i]; });
    for (int mid : {41, 97}) {  // The dot keeps its green on white and in the black pill.
      int green = 0;
      for (int y = mid - 4; y <= mid + 4; ++y) for (int x = 234; x <= 242; ++x) green += canvas.px[y * 280 + x] == icon_motion::color::kGreen;
      assert(green >= 20);
    }
  }
  // Unfocused long labels end in "..." inside their rail.
  char buf[96];
  const char* fitted = menu_list::fitted(longName, 241 - 68, buf);
  assert(fitted == buf && strstr(buf, "...") && proportional::width(buf, 20) <= 241 - 68);
  const char* home = "Home";
  assert(menu_list::fitted(home, 100, buf) == home);
  // Painted ink of an unfocused long label stops before every cue position.
  for (auto item : {row(longName, true, false, nullptr), row(longName, true, true, nullptr), row(longName, false, true, nullptr)}) {
    Canvas canvas;
    const ListItem items[2] = {row("Top", false, false, nullptr), item};
    menu_list::paint(canvas, menu_list::Pose{16, 66, 0}, 2, 0, [&](int i) { return items[i]; });
    const auto cue = cues(item);
    int labelRight = 0;  // Label pixels: left of the cue area.
    for (int y = 72; y < 122; ++y) for (int x = 68; x < (cue.dotX ? cue.dotX - 4 : 249); ++x)
      if (canvas.px[y * 280 + x] != 0xffff) labelRight = std::max(labelRight, x);
    assert(labelRight < cue.labelRight);
  }
  // Timer rows: 32 px layout, whole labels, values that scroll, centred Start.
  {
    const menu_list::Layout rows{128, 36, 32, 232};
    auto setting = [](const char* label, const char* value) {
      ListItem item; item.label = label; item.value = value; item.fg = 0; item.opensScreen = false;
      item.icon = assets::menu_icons::kWifi; item.valueScrolls = true; return item;
    };
    ListItem start; start.label = "Start"; start.fg = 0; start.opensScreen = false; start.centered = true;
    start.icon = assets::menu_icons::kTimer;
    const ListItem longValue = setting("Haptics", "Patient nudge"), shortValue = setting("Sound", "Classic");
    const int labelEnd = 68 + proportional::width("Haptics", 20);
    assert(menu_list::labelRight(longValue) == labelEnd && menu_list::valueLeft(longValue) == labelEnd + 8);
    assert(menu_list::valueOverflow(longValue) > 0 && menu_list::valueX(longValue) == labelEnd + 8);
    assert(menu_list::valueOverflow(shortValue) == 0 && menu_list::valueX(shortValue) == 248 - proportional::width("Classic", 20));
    assert(menu_list::textOffset(longValue, 0) == 0);
    unsigned moving = 0; for (unsigned t = 0; t < 20000 && !moving; t += 50) moving = menu_list::textOffset(longValue, t) > 0 ? t : 0;
    assert(moving);                                         // The value scrolls; the label never does.
    const ListItem items[3] = {shortValue, longValue, start};
    // Focus on each row (unfocused and focused-while-scrolling), and none (-1).
    for (int selected : {-1, 0, 1, 2}) for (unsigned at : {0u, moving + 400}) {
      Canvas canvas;
      const float top = float(rows.top + (selected < 0 ? 0 : selected) * rows.pitch);
      menu_list::paint(canvas, menu_list::Pose{top, top + rows.height, 0}, 3, selected, [&](int i) { return items[i]; }, at, rows,
                       menu_list::Band{rows.top, rows.bottom});
      const int y = 128 + 36 + 16;                          // Haptics row, middle line.
      const uint16_t paper = selected == 1 ? 0x0000 : 0xffff;
      for (int x = labelEnd + 2; x < labelEnd + 7; ++x)    // Nothing in the label/value gap.
        for (int yy = y - 8; yy < y + 8; ++yy) assert(canvas.px[yy * 280 + x] == paper);
      int dark = 0;                                          // A pill only when a row is focused.
      for (int yy = 128; yy < 232; ++yy) dark += canvas.px[yy * 280 + 24] == 0x0000;
      assert(selected < 0 ? dark == 0 : dark > 20);
      if (selected == -1) {                                  // Start: icon and word centred together.
        int left = 280, right = 0;
        for (int yy = 200; yy < 232; ++yy) for (int x = 0; x < 280; ++x)
          if (canvas.px[yy * 280 + x] != 0xffff) { left = std::min(left, x); right = std::max(right, x); }
        assert(std::abs((left + right) / 2 - 140) <= 2);
      }
    }
  }
  // Turning icon: one repaint per frame while focused, none after it settles.
  Canvas canvas; List list; list.totalItems = 2;
  ListItem spinning = row("Wi-Fi", true, false, nullptr); spinning.spinColor = icon_motion::color::kBlue;
  ListItem still = row("Other", true, false, nullptr);
  auto items = [&](int i) { return i == 0 ? spinning : still; };
  menu_list::State state;
  assert(state.draw(canvas, list, items, 1000, true));              // First paint.
  assert(!state.draw(canvas, list, items, 1010, false));            // Same frame.
  const auto band = state.draw(canvas, list, items, 1000 + 75, false);
  assert(band && band.y0 <= 16 && band.y1 >= 66 && band.y1 <= 72);  // Focused row only.
  int frames = 0;
  for (unsigned t = 1076; t < 1000 + 75 * 48; t += 5) frames += bool(state.draw(canvas, list, items, t, false));
  assert(frames == 46);
  spinning.spinColor = 0;                                            // No colour: still icon, no repaints.
  menu_list::State quiet; quiet.draw(canvas, list, items, 0, true);
  for (unsigned t = 1; t < 2000; t += 5) assert(!quiet.draw(canvas, list, items, t, false));
  // The focused frame is drawn in its colour, 28 px, centred on the icon slot.
  spinning.spinColor = icon_motion::color::kBlue;
  Canvas pixels; menu_list::State fresh; fresh.draw(pixels, list, items, 5000 + 75 * 6, true);
  int colored = 0;
  for (int y = 16; y < 66; ++y) for (int x = 30; x < 59; ++x) colored += pixels.px[y * 280 + x] == icon_motion::color::kBlue;
  assert(colored > 10);
  puts("PASS menu row cues: caret/dot/value rails, ellipsis and per-frame icon repaint");
}
'''
def main():
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 't.cpp'; src.write_text(CODE)
        exe = Path(tmp) / 't'
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror', '-Wno-unused-variable', '-Wno-unused-function', '-fsanitize=address,undefined',
                        '-I', str(ROOT / 'include'), str(src), str(ROOT / 'src/ui/icon_motion.cpp'), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

if __name__ == '__main__':
    main()
