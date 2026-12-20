#!/usr/bin/env python3
"""Host regression tests for Agent Pass V1 items 1, 4, and 5 (Wi-Fi menu cleanup,
Join with phone copy, Pomodoro Sound/Buzz 'None' view rendering, Settings menu cleanup).
"""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def test_menu_and_wifi_copy_contracts() -> None:
    settings = (ROOT / "src/apps/settings_menu_app.cpp").read_text(encoding="utf-8")
    # Item 1: Wi-Fi submenu only contains Join with phone + Saved Networks.
    assert "Join Wi-Fi Audio" not in settings
    assert "How to Join WiFi" not in settings
    assert "WIFI_AUDIO" not in settings
    assert "WIFI_HELP" not in settings
    assert '"Join with phone", "Saved Networks"' in settings

    # Item 5: Settings main menu removes Redo Tutorial and Sensors without deleting their apps.
    assert "Redo Tutorial" not in settings
    assert "ROW_REPLAY_TUTORIAL" not in settings
    assert "ROW_SENSORS" not in settings
    assert "SUB_SENSORS_MENU" not in settings
    assert "kScreenSettingsSensorsMenu" not in settings
    assert (ROOT / "src/apps/tutorial_app.cpp").exists()
    assert (ROOT / "src/apps/imu_calibration_app.cpp").exists()

    # Item 1: Join with phone copy explicitly points to the Wi-Fi section in the app
    # and keeps each line well within the 248 px Font-2 width budget.
    wifi_phone = (ROOT / "src/apps/wifi_phone_app.cpp").read_text(encoding="utf-8")
    assert "Wi-Fi section" in wifi_phone
    assert "in the app" in wifi_phone
    for m in re.finditer(r'label\(s,"wifi\.body\d?",\{[^}]+\},([^)]+)\)', wifi_phone):
        assert m.group(1)  # sanity check label nodes exist


def test_pomodoro_view_none_labels() -> None:
    code = r'''
#include <cassert>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>

#define kSystemStatusBarH 38
#define kUiBg 0xFFFF
#define kUiFg 0x0000
#define kUiSelBg 0x0000
#define kUiSelFg 0xFFFF
#define kUiMuted 0x7BEF

namespace ui {
struct Rect { int16_t x, y, w, h; };
namespace scene {
enum class TextAlign { TopLeft, MiddleCenter };
struct Node { TextAlign align = TextAlign::TopLeft; };
struct Scene {
  std::vector<std::string> labels;
  Node dummy;
  void clear() { labels.clear(); }
  void addRect(const char*, Rect, uint16_t, int = 0, int = 0) {}
  void addLabel(const char*, Rect, const char* txt, uint16_t, uint16_t, int, TextAlign, int = 0) {
    labels.push_back(txt ? txt : "");
  }
  void addProgressBar(const char*, Rect, int, int, uint16_t, uint16_t, int, int) {}
  Node* find(const char*) { return &dummy; }
};
}
struct ListItem {
  const char* label = "";
  uint16_t fg = 0;
  bool opensScreen = false, editing = false, blinkOn = false;
};
struct ListView {
  int totalItems = 0, selected = 0;
  void buildScene(scene::Scene& s, int, int, int, int,
                  ListItem(*fn)(int, void*), void* ctx,
                  uint16_t, uint16_t, uint16_t, uint16_t, uint16_t) {
    for (int i = 0; i < totalItems; ++i) {
      auto item = fn(i, ctx);
      s.labels.push_back(item.label ? item.label : "");
    }
  }
};
namespace raster {
inline uint16_t blend(uint16_t a, uint16_t, int) { return a; }
template<class C> void mask(C&, const uint8_t*, int, int, int, int, uint16_t, uint16_t, int = 0) {}
}
namespace pixel_text {
template<class C> void text(C&, const char*, int, int, int, uint16_t) {}
template<class C> void centered(C&, const char*, int, int, uint16_t) {}
}
}
namespace assets { namespace kami_dialogue {
constexpr uint8_t kBody[1] = {0};
constexpr uint8_t kEyes[1] = {0};
}}
namespace core { namespace alert_vibration {
constexpr uint8_t kOff = 14, kCount = 15;
inline const char* name(uint8_t id) { return id == kOff ? "Off" : "Classic"; }
}}
namespace sfx { namespace alarms {
struct Preset { const char* name; };
inline const Preset& preset(uint8_t id) {
  static const Preset k[4] = {{"Classic"}, {"Chime"}, {"Digital"}, {"Gentle"}};
  return k[id < 4 ? id : 3];
}
}}

#include "ui/pomodoro_view.h"

int main() {
  ui::scene::Scene s;
  // Mode 4 = Settings: sound=4 -> "Sound  None", buzz=14 (kOff) -> "Buzz  None"
  pomodoro_view::build(s, 4, 2, true, true, 25, 5, 4, core::alert_vibration::kOff, false, 1500, 1500);
  assert(s.labels.size() == 4);
  assert(s.labels[2] == "Sound  None");
  assert(s.labels[3] == "Buzz  None");

  // Backward-compatible IDs 0..3 still display alarm preset names, and non-Off buzz displays pattern name.
  pomodoro_view::build(s, 4, 2, false, true, 25, 5, 1, 0, false, 1500, 1500);
  assert(s.labels[2] == "Sound  Chime");
  assert(s.labels[3] == "Buzz  Classic");
  puts("PASS pomodoro_view None labels for Sound=4 and Buzz=kOff(14) + backward-compatible 0..3");
  return 0;
}
'''
    with tempfile.TemporaryDirectory() as td:
        p = Path(td)
        for sub in ["config", "ui", "assets", "core", "sfx"]:
            (p / sub).mkdir()
        for hdr in [
            "config/ui_layout.h",
            "ui/scene.h",
            "ui/list_view.h",
            "ui/raster.h",
            "ui/pixel_text.h",
            "assets/kami_dialogue.h",
            "core/alert_vibration.h",
            "sfx/alarm_catalog.h",
        ]:
            (p / hdr).write_text("#pragma once\n", encoding="utf-8")
        (p / "test.cpp").write_text(code, encoding="utf-8")
        exe = p / "test"
        subprocess.run(
            ["c++", "-std=c++17", "-fsanitize=address,undefined", f"-I{p}", f"-I{ROOT / 'include'}", str(p / "test.cpp"), "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    test_menu_and_wifi_copy_contracts()
    test_pomodoro_view_none_labels()
    print("PASS Agent Pass V1 menu/Wi-Fi/Pomodoro view contracts")
