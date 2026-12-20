#!/usr/bin/env python3
"""Host regression tests for Step 5A swappable EyeRenderer & ReplyRenderer.

Compiles and executes the ACTUAL production implementations:
  - src/ui/eye_renderer.cpp (+ src/ui/eye_rig.cpp, src/ui/eye_expression.cpp, src/ui/chibi_eyes.cpp)
  - src/ui/reply_renderer.cpp

Verifies:
  1. Static include boundaries (frozen headers remain self-contained; zero
     forbidden dependencies across eye_renderer and reply_renderer).
  2. All 7 ui::EyeMode dispatch paths (Boot, Sleep, Leap, Home, Agent, Avatar,
     Alarms) across both Framebuffer and DirectBand paths.
  3. Runtime ui::setEyeRenderer(&custom) swap and ui::setEyeRenderer(nullptr)
     restore to canonical default KamiEyeRenderer, plus routing of chibi_eyes::draw.
  4. All 4 ui::ReplyKind dispatch paths (Answer, Streaming with minimal dirty
     repaint, Document with scroll clamping, InlineLuaArtifactCard with narrow
     hook & clean fallback).
  5. Runtime ui::setReplyRenderer(&custom) swap and ui::setReplyRenderer(nullptr)
     restore to canonical default KamiReplyRenderer.
"""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import check_architecture_dependencies as dep_check  # noqa: E402


def check_dependencies() -> None:
    graph = dep_check.include_graph(ROOT)

    # Frozen Step 2B headers must remain completely self-contained.
    for frozen in (Path("include/ui/eye_renderer.h"), Path("include/ui/reply_renderer.h")):
        edges = graph.get(frozen, [])
        if edges:
            raise AssertionError(
                f"Frozen header {frozen} must have zero project includes, found: "
                + ", ".join(str(e.target) for e in edges)
            )

    # Companion headers must only import their corresponding frozen contract header.
    expected_companion = {
        Path("include/ui/kami_eye_renderer.h"): {Path("include/ui/eye_renderer.h")},
        Path("include/ui/kami_reply_renderer.h"): {Path("include/ui/reply_renderer.h")},
    }
    for rel, allowed in expected_companion.items():
        targets = {e.target for e in graph.get(rel, [])}
        if targets != allowed:
            raise AssertionError(
                f"{rel} unexpected includes: {sorted(map(str, targets))} != {sorted(map(str, allowed))}"
            )

    # Renderer implementations must never import apps/, widgets/, or services/.
    forbidden_areas = {"apps", "widgets", "services"}
    for impl in (Path("src/ui/eye_renderer.cpp"), Path("src/ui/reply_renderer.cpp")):
        for edge in graph.get(impl, []):
            area = dep_check.area(edge.target)
            if area in forbidden_areas:
                raise AssertionError(
                    f"Forbidden dependency in {impl}:{edge.line} -> {edge.target} (area={area})"
                )

    failures = dep_check.violations(graph)
    if failures:
        raise AssertionError(f"Architecture dependency violations: {len(failures)}")


STUB_ARDUINO_H = r'''#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#define PROGMEM
#define pgm_read_byte(address) (*(const uint8_t*)(address))
using std::min;
using std::max;
'''

STUB_HAL_DISPLAY_H = r'''#pragma once
#include "Arduino.h"
#include <cstdint>
#include <vector>
#include <algorithm>

class TFT_eSPI {
    bool swap_ = false;
public:
    std::vector<uint16_t> pixels = std::vector<uint16_t>(280 * 240, 0xFFFF);
    bool outside = false;

    int width() const { return 280; }
    int height() const { return 240; }
    bool getSwapBytes() const { return swap_; }
    void setSwapBytes(bool v) { swap_ = v; }

    void clear(uint16_t bg = 0xFFFF) {
        std::fill(pixels.begin(), pixels.end(), bg);
        outside = false;
    }

    uint16_t readPixel(int x, int y) const {
        if (x < 0 || x >= 280 || y < 0 || y >= 240) return 0xFFFF;
        return pixels[static_cast<size_t>(y) * 280u + static_cast<size_t>(x)];
    }

    void drawPixel(int x, int y, uint16_t color) {
        if (x < 0 || x >= 280 || y < 0 || y >= 240) { outside = true; return; }
        pixels[static_cast<size_t>(y) * 280u + static_cast<size_t>(x)] = color;
    }

    void drawFastHLine(int x, int y, int w, uint16_t color) {
        fillRect(x, y, w, 1, color);
    }

    void fillRect(int x, int y, int w, int h, uint16_t color) {
        for (int dy = 0; dy < h; ++dy) {
            for (int dx = 0; dx < w; ++dx) {
                drawPixel(x + dx, y + dy, color);
            }
        }
    }

    void drawRect(int x, int y, int w, int h, uint16_t color) {
        if (w <= 0 || h <= 0) return;
        fillRect(x, y, w, 1, color);
        fillRect(x, y + h - 1, w, 1, color);
        fillRect(x, y, 1, h, color);
        fillRect(x + w - 1, y, 1, h, color);
    }

    void fillCircle(int cx, int cy, int r, uint16_t color) {
        for (int dy = -r; dy <= r; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                if (dx * dx + dy * dy <= r * r) drawPixel(cx + dx, cy + dy, color);
            }
        }
    }

    void pushImage(int x, int y, int w, int h, const uint16_t* data) {
        for (int dy = 0; dy < h; ++dy) {
            for (int dx = 0; dx < w; ++dx) {
                if (x + dx >= 0 && x + dx < 280 && y + dy >= 0 && y + dy < 240) {
                    const uint16_t c = data[static_cast<size_t>(dy) * static_cast<size_t>(w) + static_cast<size_t>(dx)];
                    pixels[static_cast<size_t>(y + dy) * 280u + static_cast<size_t>(x + dx)] =
                        swap_ ? c : static_cast<uint16_t>((c >> 8) | (c << 8));
                }
            }
        }
    }

    void pushImage(int x, int y, int w, int h, uint16_t* data) {
        pushImage(x, y, w, h, static_cast<const uint16_t*>(data));
    }

    int countInk(int x0, int y0, int x1, int y1, uint16_t bg = 0xFFFF) const {
        int n = 0;
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                if (readPixel(x, y) != bg) ++n;
            }
        }
        return n;
    }
};

class TFT_eSprite : public TFT_eSPI {};

namespace hal {
namespace display {
inline TFT_eSPI& tft() {
    static TFT_eSPI s_tft;
    return s_tft;
}
inline TFT_eSprite& canvas() {
    static TFT_eSprite s_canvas;
    return s_canvas;
}
struct DirtyLog {
    int calls = 0;
    int lastY = 0;
    int lastH = 0;
};
inline DirtyLog& dirtyLog() {
    static DirtyLog s_log;
    return s_log;
}
inline void markDirty(int y, int h) {
    dirtyLog().calls++;
    dirtyLog().lastY = y;
    dirtyLog().lastH = h;
}
}  // namespace display
}  // namespace hal
'''

STUB_TB_TFT_H = r'''#pragma once
#include "hal/hal_display.h"
'''

TEST_HARNESS_CPP = r'''
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "hal/hal_display.h"
#include "ui/chibi_eyes.h"
#include "ui/eye_renderer.h"
#include "ui/eye_rig.h"
#include "ui/home_eyes.h"
#include "ui/kami_eye_renderer.h"
#include "ui/kami_reply_renderer.h"
#include "ui/reply_renderer.h"

// ── Instrumented home_eyes::detail stubs verifying exact KamiEyeRenderer dispatch ──
namespace ui {
namespace home_eyes {

struct CallLog {
    int setOffsetCalls     = 0;
    int setMotionCalls     = 0;
    int setFrozenCalls     = 0;
    int setFloorCalls      = 0;
    int paintFrameCalls    = 0;
    int serviceShellCalls  = 0;
    int conversationCalls  = 0;
    int thinkingCalls      = 0;
    int travelCalls        = 0;
    int frameToPanelCalls  = 0;
    int miniToPanelCalls   = 0;
    int outroWaveCalls     = 0;
    int sleepPoseCalls     = 0;
    int sleepFrameCalls    = 0;

    float lastOffsetX      = 0.0f;
    float lastOffsetY      = 0.0f;
    float lastSqueeze      = 0.0f;
    bool  lastContact      = false;
    int   lastFloorY       = 0;
    bool  lastOnlyChanged  = false;
    bool  travelCacheReady = true;
    int   lastFrameIdx     = -1;
};

static CallLog g_homeLog;

void setEyeOffset(float x, float y) {
    g_homeLog.setOffsetCalls++;
    g_homeLog.lastOffsetX = x;
    g_homeLog.lastOffsetY = y;
}
void setHomeMotion(float squeeze, bool contact) {
    g_homeLog.setMotionCalls++;
    g_homeLog.lastSqueeze = squeeze;
    g_homeLog.lastContact = contact;
}
void setShellBlinkFrozen(bool) { g_homeLog.setFrozenCalls++; }
void setPaintFloor(int y) {
    g_homeLog.setFloorCalls++;
    g_homeLog.lastFloorY = y;
}

namespace detail {
bool paintFrame(TFT_eSPI& tft, float blink, int yOffset, uint32_t) {
    g_homeLog.paintFrameCalls++;
    eye_rig::draw(tft, 14, 42 + yOffset, 252, 170, eye_rig::kPresets[0].pose, blink, 0xFFFF, 88.0f);
    return true;
}
bool serviceEyesShellDirect(TFT_eSPI& tft, int yOffset) {
    g_homeLog.serviceShellCalls++;
    eye_rig::draw(tft, 14, 42 + yOffset, 252, 170, eye_rig::kPresets[0].pose, 1.0f, 0xFFFF, 88.0f);
    return true;
}
bool drawConversationEyesDirect(TFT_eSPI& tft, float x, float y, uint32_t, bool onlyChanged, int) {
    g_homeLog.conversationCalls++;
    g_homeLog.lastOnlyChanged = onlyChanged;
    eye_rig::draw(tft, 14, 42, 252, 170, eye_rig::kPresets[0].pose, 1.0f, 0xFFFF, 88.0f, x, y);
    return true;
}
bool drawThinkingEyesDirect(TFT_eSPI& tft, float lidMix, uint32_t, bool onlyChanged) {
    g_homeLog.thinkingCalls++;
    g_homeLog.lastSqueeze = lidMix;
    g_homeLog.lastOnlyChanged = onlyChanged;
    eye_rig::draw(tft, 14, 42, 252, 170, eye_rig::thinkingPose(lidMix), 1.0f, 0xFFFF, 88.0f);
    return true;
}
bool drawTravelEyesDirect(TFT_eSPI& tft, float avatar, float ox, float oy) {
    g_homeLog.travelCalls++;
    g_homeLog.lastSqueeze = avatar;
    if (!g_homeLog.travelCacheReady) return false;
    eye_rig::draw(tft, 40, 42, 200, 130, eye_rig::kPresets[0].pose, 1.0f, 0xFFFF,
                  88.0f * (1.0f - 0.5f * avatar), ox, oy);
    return true;
}
bool drawFrameToPanelDirect(TFT_eSPI& tft, int frame, int x, int y, int w, int h, uint16_t bg) {
    g_homeLog.frameToPanelCalls++;
    g_homeLog.lastFrameIdx = frame;
    eye_rig::draw(tft, x, y, w, h, eye_rig::kPresets[0].pose, frame == 0 ? 1.0f : 0.5f, bg);
    return true;
}
bool drawMiniFrameToPanelDirect(TFT_eSPI& tft, int frame, int x, int y, int w, int h, uint16_t bg) {
    g_homeLog.miniToPanelCalls++;
    g_homeLog.lastFrameIdx = frame;
    eye_rig::draw(tft, x, y, w, h, eye_rig::kPresets[0].pose, frame == 0 ? 1.0f : 0.5f, bg);
    return true;
}
void drawOutroWaveDirect(TFT_eSPI& tft, uint32_t) {
    g_homeLog.outroWaveCalls++;
    eye_rig::drawWakeFace(tft, 42, 42, 196, 144, 0.75f);
}
void drawSleepingPoseDirect(TFT_eSPI& tft) {
    g_homeLog.sleepPoseCalls++;
    eye_rig::draw(tft, 14, 42, 252, 170, eye_rig::kPresets[0].pose, 0.1f, 0xFFFF, 88.0f);
}
bool paintSleepFrameDirect(TFT_eSPI& tft, uint32_t, int yOffset) {
    g_homeLog.sleepFrameCalls++;
    eye_rig::draw(tft, 14, 42 + yOffset, 252, 170, eye_rig::kPresets[0].pose, 0.2f, 0xFFFF, 88.0f);
    return true;
}
}  // namespace detail
}  // namespace home_eyes
}  // namespace ui

namespace {

class CustomEyeRenderer final : public ui::IEyeRenderer {
public:
    void enterMode(ui::EyeMode mode) override {
        lastMode = mode;
        enterCount++;
    }
    void update(const ui::EyeRenderState& state, uint32_t dtMs) override {
        lastMode = state.mode;
        totalDt += dtMs;
    }
    bool render(const ui::EyeRenderState& state) override {
        lastMode = state.mode;
        lastPath = state.renderPath;
        renderCount++;
        return true;
    }
    const char* name() const override { return "custom_theme_eye_renderer"; }

    ui::EyeMode       lastMode    = ui::EyeMode::Boot;
    ui::EyeRenderPath lastPath    = ui::EyeRenderPath::DirectBand;
    uint32_t          enterCount  = 0;
    uint32_t          renderCount = 0;
    uint32_t          totalDt     = 0;
};

class CustomReplyRenderer final : public ui::IReplyRenderer {
public:
    int16_t measureHeight(const ui::ReplyModel&, int16_t maxWidth) const override {
        return maxWidth > 0 ? 77 : 0;
    }
    bool render(const ui::ReplyModel& model,
                int16_t, int16_t, int16_t w, int16_t h) override {
        lastKind = model.kind;
        renderCount++;
        return w > 0 && h > 0;
    }
    bool handleScroll(int16_t delta) override {
        scrollDeltaSum += delta;
        return delta != 0;
    }
    const char* name() const override { return "custom_reply_renderer"; }

    ui::ReplyKind lastKind       = ui::ReplyKind::Answer;
    uint32_t      renderCount    = 0;
    int32_t       scrollDeltaSum = 0;
};

void testEyeRendererAll7ModesAndSwap() {
    using namespace ui;
    auto& log = home_eyes::g_homeLog;
    TFT_eSPI surface;

    // Default renderer must be active and non-null.
    assert(eyeRenderer() == &defaultEyeRenderer());
    assert(std::strcmp(eyeRenderer()->name(), "kami_eye_renderer") == 0);

    // 1. EyeMode::Boot — composite eyes (Boot Signal path) + Wake/Outro path.
    {
        surface.clear(0xFFDE);
        EyeRenderState st{};
        st.mode           = EyeMode::Boot;
        st.renderPath     = EyeRenderPath::Framebuffer;
        st.flags          = kEyeFlagComposite;
        st.bgColor        = 0xFFDE;
        st.blinkProgress  = 0.0f;
        st.listeningLevel = 1.0f;
        st.regionX        = 90;
        st.regionY        = 80;
        st.regionW        = 100;
        st.regionH        = 70;
        st.surface        = &surface;
        eyeRenderer()->enterMode(EyeMode::Boot);
        eyeRenderer()->update(st, 16u);
        assert(eyeRenderer()->render(st));
        assert(surface.countInk(90, 80, 190, 150, 0xFFDE) > 200);

        // Wake face static morph.
        surface.clear(0xFFFF);
        st.flags   = kEyeFlagWakeOutro | kEyeFlagStaticFrame;
        st.squeeze = 0.8f;
        st.bgColor = 0xFFFF;
        st.regionX = 42; st.regionY = 42; st.regionW = 196; st.regionH = 144;
        assert(eyeRenderer()->render(st));
        assert(surface.countInk(42, 42, 238, 186, 0xFFFF) > 200);

        // Outro wave dispatch.
        st.flags     = kEyeFlagWakeOutro;
        st.elapsedMs = 900u;
        assert(eyeRenderer()->render(st));
        assert(log.outroWaveCalls == 1);
    }

    // 2. EyeMode::Sleep — animated sleep frame + static deep-sleep wake pose.
    {
        surface.clear(0xFFFF);
        EyeRenderState st{};
        st.mode       = EyeMode::Sleep;
        st.renderPath = EyeRenderPath::DirectBand;
        st.elapsedMs  = 500u;
        st.surface    = &surface;
        eyeRenderer()->enterMode(EyeMode::Sleep);
        assert(eyeRenderer()->render(st));
        assert(log.sleepFrameCalls == 1);

        st.flags = kEyeFlagStaticFrame;
        assert(eyeRenderer()->render(st));
        assert(log.sleepPoseCalls == 1);
    }

    // 3. EyeMode::Leap — travel cache hit + cache-miss fallback.
    {
        surface.clear(0xFFFF);
        log.travelCacheReady = true;
        EyeRenderState st{};
        st.mode       = EyeMode::Leap;
        st.renderPath = EyeRenderPath::DirectBand;
        st.flags      = kEyeFlagTravel;
        st.squeeze    = 0.5f;
        st.surface    = &surface;
        eyeRenderer()->enterMode(EyeMode::Leap);
        assert(eyeRenderer()->render(st));
        assert(log.travelCalls == 1);

        // Cache unavailable + kEyeFlagTravel -> returns false for caller fallback.
        log.travelCacheReady = false;
        assert(!eyeRenderer()->render(st));
        assert(log.travelCalls == 2);

        // Cache unavailable without kEyeFlagTravel -> canonical coverage fallback draws ink.
        surface.clear(0xFFFF);
        st.flags = 0;
        assert(eyeRenderer()->render(st));
        assert(surface.countInk(0, 0, 280, 240, 0xFFFF) > 200);
        log.travelCacheReady = true;
    }

    // 4. EyeMode::Home — update() sync + live shell + static full + static sub-rect.
    {
        surface.clear(0xFFFF);
        EyeRenderState st{};
        st.mode        = EyeMode::Home;
        st.renderPath  = EyeRenderPath::DirectBand;
        st.flags       = kEyeFlagContact | kEyeFlagFreezeBlink;
        st.gazeX       = 4.5f;
        st.gazeY       = -2.5f;
        st.squeeze     = 0.35f;
        st.paintFloorY = 140;
        st.surface     = &surface;
        eyeRenderer()->enterMode(EyeMode::Home);
        eyeRenderer()->update(st, 16u);
        assert(log.setOffsetCalls == 1 && std::fabs(log.lastOffsetX - 4.5f) < 0.01f);
        assert(log.setMotionCalls == 1 && log.lastContact);
        assert(log.setFrozenCalls == 1);
        assert(log.setFloorCalls >= 1 && log.lastFloorY == 140);

        st.flags = 0;
        assert(eyeRenderer()->render(st));
        assert(log.serviceShellCalls == 1);

        st.flags = kEyeFlagStaticFrame;
        st.blinkProgress = 0.0f;
        assert(eyeRenderer()->render(st));
        assert(log.paintFrameCalls == 1);

        // Sub-rect drawFrameToPanel path.
        st.regionX = 40; st.regionY = 50; st.regionW = 120; st.regionH = 80;
        st.blinkProgress = 0.5f;
        assert(eyeRenderer()->render(st));
        assert(log.frameToPanelCalls == 1 && log.lastFrameIdx == 1);
    }

    // 5. EyeMode::Agent — conversation + thinking + static resting small eyes.
    {
        surface.clear(0xFFFF);
        EyeRenderState st{};
        st.mode       = EyeMode::Agent;
        st.renderPath = EyeRenderPath::DirectBand;
        st.flags      = kEyeFlagOnlyChanged;
        st.gazeX      = 1.0f;
        st.gazeY      = -3.0f;
        st.elapsedMs  = 1200u;
        st.surface    = &surface;
        eyeRenderer()->enterMode(EyeMode::Agent);
        assert(eyeRenderer()->render(st));
        assert(log.conversationCalls == 1 && log.lastOnlyChanged);

        st.flags   = kEyeFlagThinking | kEyeFlagOnlyChanged;
        st.squeeze = 0.75f;
        assert(eyeRenderer()->render(st));
        assert(log.thinkingCalls == 1 && std::fabs(log.lastSqueeze - 0.75f) < 0.01f);

        surface.clear(0xFFFF);
        st.flags = kEyeFlagStaticFrame;
        st.regionX = 0; st.regionY = 20; st.regionW = 280; st.regionH = 52;
        assert(eyeRenderer()->render(st));
        assert(surface.countInk(0, 20, 280, 72, 0xFFFF) > 100);
    }

    // 6. EyeMode::Avatar — mini frame + composite dialogue avatar.
    {
        surface.clear(0xFFFF);
        EyeRenderState st{};
        st.mode       = EyeMode::Avatar;
        st.renderPath = EyeRenderPath::Framebuffer;
        st.regionX    = 30; st.regionY = 47; st.regionW = 16; st.regionH = 10;
        st.bgColor    = 0xF945;
        st.surface    = &surface;
        eyeRenderer()->enterMode(EyeMode::Avatar);
        assert(eyeRenderer()->render(st));
        assert(log.miniToPanelCalls == 1 && log.lastFrameIdx == 0);

        surface.clear(0xF945);
        st.flags = kEyeFlagComposite;
        st.blinkProgress = 0.0f;
        assert(eyeRenderer()->render(st));
        assert(surface.countInk(30, 47, 46, 57, 0xF945) > 10);
    }

    // 7. EyeMode::Alarms — iconic ringing eyes + chibi expression eyes.
    {
        surface.clear(0xFFE0);
        EyeRenderState st{};
        st.mode       = EyeMode::Alarms;
        st.renderPath = EyeRenderPath::Framebuffer;
        st.elapsedMs  = 350u;
        st.bgColor    = 0xFFE0;
        st.regionX    = 24; st.regionY = 90; st.regionW = 232; st.regionH = 100;
        st.surface    = &surface;
        eyeRenderer()->enterMode(EyeMode::Alarms);
        assert(eyeRenderer()->render(st));
        assert(surface.countInk(24, 90, 256, 190, 0xFFE0) > 200);

        // Chibi eyes routed through chibi_eyes::draw -> ui::eyeRenderer() (EyeMode::Alarms).
        surface.clear(0xFFFF);
        chibi_eyes::draw(surface, chibi_eyes::Expression::Happy, 80, 60, 0x0000, 0xFFFF);
        assert(surface.countInk(80, 60, 200, 162, 0xFFFF) > 200);
    }

    // Runtime swap & restore verification.
    {
        CustomEyeRenderer custom;
        setEyeRenderer(&custom);
        assert(eyeRenderer() == &custom);
        assert(std::strcmp(eyeRenderer()->name(), "custom_theme_eye_renderer") == 0);

        // Existing entry points (e.g., chibi_eyes::draw) must route to custom renderer!
        chibi_eyes::draw(surface, chibi_eyes::Expression::Wake, 10, 10, 0x0000, 0xFFFF);
        assert(custom.renderCount == 1);
        assert(custom.lastMode == EyeMode::Alarms);

        const int shellBefore = log.serviceShellCalls;
        EyeRenderState homeSt{};
        homeSt.mode = EyeMode::Home;
        homeSt.surface = &surface;
        eyeRenderer()->enterMode(EyeMode::Home);
        eyeRenderer()->update(homeSt, 20u);
        assert(eyeRenderer()->render(homeSt));
        assert(custom.enterCount == 1 && custom.renderCount == 2 && custom.totalDt == 20u);
        assert(log.serviceShellCalls == shellBefore);  // default renderer bypassed!

        // Restore default by passing nullptr.
        setEyeRenderer(nullptr);
        assert(eyeRenderer() == &defaultEyeRenderer());
        assert(std::strcmp(eyeRenderer()->name(), "kami_eye_renderer") == 0);
        assert(eyeRenderer()->render(homeSt));
        assert(log.serviceShellCalls == shellBefore + 1);
    }
}

struct TestArtifactHookState {
    int measureCalls = 0;
    int renderCalls  = 0;
    int scrollCalls  = 0;
    int16_t lastInnerW = 0;
    int16_t lastInnerH = 0;
    uint32_t lastArtifactId = 0;
    int32_t scrollPos = 0;
};

int16_t mockArtifactMeasure(const ui::ReplyModel& model, int16_t maxWidth, void* ctx) {
    auto* st = static_cast<TestArtifactHookState*>(ctx);
    st->measureCalls++;
    st->lastArtifactId = model.artifactId;
    return maxWidth > 0 ? 112 : 0;
}

bool mockArtifactRender(const ui::ReplyModel& model,
                        int16_t x, int16_t y, int16_t w, int16_t h,
                        void* ctx) {
    auto* st = static_cast<TestArtifactHookState*>(ctx);
    st->renderCalls++;
    st->lastInnerW = w;
    st->lastInnerH = h;
    st->lastArtifactId = model.artifactId;
    if (model.surface) {
        static_cast<TFT_eSPI*>(model.surface)->fillRect(x, y, w, h, 0x07E0);
    }
    return true;
}

bool mockArtifactScroll(int16_t delta, void* ctx) {
    auto* st = static_cast<TestArtifactHookState*>(ctx);
    st->scrollCalls++;
    const int32_t next = st->scrollPos + delta;
    if (next < 0 || next > 40) return false;
    st->scrollPos = next;
    return true;
}

void testReplyRendererAll4KindsAndSwap() {
    using namespace ui;
    TFT_eSPI surface;

    assert(replyRenderer() == &defaultReplyRenderer());
    assert(std::strcmp(replyRenderer()->name(), "kami_reply_renderer") == 0);
    resetReplyRenderState();

    // 1. ReplyKind::Answer — big 1-line answer + multi-line paragraph with scroll clamping.
    {
        surface.clear(0xFFFF);
        ReplyModel m{};
        m.kind      = ReplyKind::Answer;
        m.bodyText  = "It's 72 and sunny.";
        m.pageIndex = 0;
        m.pageCount = 2;
        m.surface   = &surface;
        assert(replyRenderer()->measureHeight(m, 232) == 32);
        assert(replyRenderer()->render(m, 24, 192, 232, 32));
        assert(!surface.outside);
        assert(surface.countInk(24, 190, 256, 224) > 100);  // big answer ink
        assert(surface.countInk(200, 4, 258, 28) > 10);     // "1 of 2" page marker

        // Multi-line paragraph overflowing 5 rows -> scrollbar + scroll clamping.
        surface.clear(0xFFFF);
        m.bodyText  = "Line one\nLine two\nLine three\nLine four\nLine five\nLine six\nLine seven";
        m.pageCount = 1;
        m.scrollY   = 0;
        const int16_t fullH = replyRenderer()->measureHeight(m, 232);
        assert(fullH == 7 * 24);
        assert(replyRenderer()->render(m, 24, 84, 232, 120));
        assert(surface.countInk(266, 80, 269, 204) > 20);  // scrollbar drawn
        auto met = replyRenderMetrics();
        assert(met.scrollPos == 0 && met.maxScrollPos == 2);

        // handleScroll clamps cleanly within [0, maxScrollPos].
        assert(!replyRenderer()->handleScroll(-1));
        assert(replyRenderer()->handleScroll(1));
        assert(replyRenderMetrics().scrollPos == 1);
        assert(replyRenderer()->handleScroll(10));
        assert(replyRenderMetrics().scrollPos == 2);
        assert(!replyRenderer()->handleScroll(1));
        assert(replyRenderer()->handleScroll(-10));
        assert(replyRenderMetrics().scrollPos == 0);
    }

    // 2. ReplyKind::Streaming — full first frame, no-op identical frame, minimal dirty repaint on append!
    {
        surface.clear(0xFFFF);
        resetReplyRenderState();
        ReplyModel m{};
        m.kind            = ReplyKind::Streaming;
        m.streamingActive = true;
        m.dirty           = true;
        m.bodyText        = "Line zero\nLine one\nLine two";
        m.revision        = 1;
        m.surface         = &surface;

        // First full paint.
        assert(replyRenderer()->render(m, 24, 84, 232, 120));
        auto met1 = replyRenderMetrics();
        assert(!met1.lastIncremental && met1.lastDirtyY == 84 && met1.lastDirtyH == 120);

        // Snapshot rows 0..1 (y=84..132) to verify incremental append does not disturb them.
        const int row01InkBefore = surface.countInk(24, 84, 256, 132);
        assert(row01InkBefore > 50);

        // Identical frame with dirty=false -> zero repaint!
        m.dirty = false;
        const int dirtyCallsBefore = hal::display::dirtyLog().calls;
        assert(!replyRenderer()->render(m, 24, 84, 232, 120));
        assert(hal::display::dirtyLog().calls == dirtyCallsBefore);
        assert(replyRenderMetrics().lastIncremental && replyRenderMetrics().lastDirtyH == 0);

        // Pure token append onto line 2 -> line 3: minimal dirty band starts at row 2 (y=84+48=132)!
        m.bodyText = "Line zero\nLine one\nLine two\nLine three";
        m.revision = 2;
        assert(replyRenderer()->render(m, 24, 84, 232, 120));
        auto met2 = replyRenderMetrics();
        assert(met2.lastIncremental);
        assert(met2.lastDirtyY == 84 + 2 * 24);
        assert(met2.lastDirtyH == 2 * 24);
        assert(met2.lastDirtyH < 120);
        assert(surface.countInk(24, 84, 256, 132) == row01InkBefore);
        assert(surface.countInk(24, 84 + 3 * 24, 256, 84 + 4 * 24) > 30);

        // Replaced prefix with dirty=false -> automatically falls back to full repaint!
        m.bodyText = "Replaced completely";
        m.revision = 3;
        assert(replyRenderer()->render(m, 24, 84, 232, 120));
        auto met3 = replyRenderMetrics();
        assert(!met3.lastIncremental && met3.lastDirtyY == 84 && met3.lastDirtyH == 120);
    }

    // 3. ReplyKind::Document — scrollable long-form response with clamping.
    {
        surface.clear(0xFFFF);
        ReplyModel m{};
        m.kind            = ReplyKind::Document;
        m.title           = "Trip Plan";
        m.bodyText        = "Day 1\nDay 2\nDay 3\nDay 4\nDay 5\nDay 6";
        m.footerText      = "Kami: Ask to edit";
        m.truncated       = true;
        m.streamingActive = false;
        m.scrollY         = 1;
        m.surface         = &surface;

        assert(replyRenderer()->measureHeight(m, 232) > 150);
        assert(replyRenderer()->render(m, 0, 80, 280, 160));
        assert(!surface.outside);
        assert(surface.countInk(8, 82, 272, 240) > 200);
        auto met = replyRenderMetrics();
        // 6 lines - 2 visible rows (with footer) = maxScroll 4.
        assert(met.scrollPos == 1 && met.maxScrollPos == 4);
        assert(replyRenderer()->handleScroll(10));
        assert(replyRenderMetrics().scrollPos == 4);
        assert(!replyRenderer()->handleScroll(1));
    }

    // 4. ReplyKind::InlineLuaArtifactCard — fallback container + narrow hook.
    {
        surface.clear(0xFFFF);
        setReplyArtifactHook(nullptr);
        ReplyModel m{};
        m.kind            = ReplyKind::InlineLuaArtifactCard;
        m.title           = "Weather Widget";
        m.bodyText        = "72F Clear";
        m.footerText      = "Tap C to open";
        m.artifactId      = 42;
        m.luaPayload      = "return { temp = 72 }";
        m.luaPayloadBytes = 20;
        m.surface         = &surface;

        // Without hook: clean fallback card renders without Lua VM coupling.
        assert(replyRenderer()->measureHeight(m, 232) >= 88);
        assert(replyRenderer()->render(m, 24, 84, 232, 110));
        assert(!surface.outside);
        assert(!replyRenderMetrics().lastHookInvoked);
        assert(surface.countInk(24, 84, 256, 194) > 200);

        // Attach narrow hook (no Lua VM headers anywhere in Agent or ReplyRenderer!).
        TestArtifactHookState hookState{};
        ReplyArtifactHook hook{
            mockArtifactMeasure,
            mockArtifactRender,
            mockArtifactScroll,
            &hookState,
        };
        setReplyArtifactHook(&hook);
        assert(replyRenderer()->measureHeight(m, 232) == 112);
        assert(hookState.measureCalls == 1 && hookState.lastArtifactId == 42u);

        surface.clear(0xFFFF);
        assert(replyRenderer()->render(m, 24, 84, 232, 110));
        assert(replyRenderMetrics().lastHookInvoked);
        assert(hookState.renderCalls == 1 && hookState.lastInnerW == 216 && hookState.lastInnerH == 78);
        assert(surface.readPixel(40, 120) == 0x07E0);  // hook drew into interior rect

        assert(replyRenderer()->handleScroll(10));
        assert(hookState.scrollCalls == 1 && hookState.scrollPos == 10);
        assert(!replyRenderer()->handleScroll(-20));  // rejected by hook bounds

        // Clear hook -> returns cleanly to fallback behavior.
        setReplyArtifactHook(nullptr);
        assert(replyRenderer()->measureHeight(m, 232) >= 88);
        assert(replyRenderer()->render(m, 24, 84, 232, 110));
        assert(!replyRenderMetrics().lastHookInvoked);
    }

    // Runtime swap & restore verification.
    {
        CustomReplyRenderer custom;
        setReplyRenderer(&custom);
        assert(replyRenderer() == &custom);
        assert(std::strcmp(replyRenderer()->name(), "custom_reply_renderer") == 0);

        ReplyModel m{};
        m.kind     = ReplyKind::InlineLuaArtifactCard;
        m.bodyText = "Custom card";
        assert(replyRenderer()->measureHeight(m, 232) == 77);
        assert(replyRenderer()->render(m, 24, 84, 232, 120));
        assert(replyRenderer()->handleScroll(5));
        assert(custom.renderCount == 1 && custom.lastKind == ReplyKind::InlineLuaArtifactCard &&
               custom.scrollDeltaSum == 5);

        setReplyRenderer(nullptr);
        assert(replyRenderer() == &defaultReplyRenderer());
        assert(std::strcmp(replyRenderer()->name(), "kami_reply_renderer") == 0);
    }
}

}  // namespace

int main() {
    testEyeRendererAll7ModesAndSwap();
    testReplyRendererAll4KindsAndSwap();
    std::puts(
        "PASS Step 5A UX renderers: all 7 EyeModes (Boot/Sleep/Leap/Home/Agent/Avatar/Alarms), "
        "EyeRenderer swap/restore, all 4 ReplyKinds (Answer/Streaming minimal-dirty/Document/InlineLuaArtifactCard hook+fallback), "
        "ReplyRenderer swap/restore, zero forbidden dependencies"
    );
    return 0;
}
'''


def run_host_tests() -> None:
    cxx = shutil.which("c++") or "c++"
    with tempfile.TemporaryDirectory() as directory:
        temp = Path(directory)
        stubs = temp / "stubs"
        (stubs / "hal").mkdir(parents=True, exist_ok=True)
        (stubs / "Arduino.h").write_text(STUB_ARDUINO_H, encoding="utf-8")
        (stubs / "pgmspace.h").write_text('#pragma once\n#include "Arduino.h"\n', encoding="utf-8")
        (stubs / "TB_TFT_eSPI.h").write_text(STUB_TB_TFT_H, encoding="utf-8")
        (stubs / "hal" / "hal_display.h").write_text(STUB_HAL_DISPLAY_H, encoding="utf-8")

        harness = temp / "test_ux_renderers.cpp"
        binary = temp / "test_ux_renderers"
        harness.write_text(TEST_HARNESS_CPP, encoding="utf-8")

        sources = [
            str(harness),
            str(ROOT / "src/ui/eye_renderer.cpp"),
            str(ROOT / "src/ui/eye_rig.cpp"),
            str(ROOT / "src/ui/eye_expression.cpp"),
            str(ROOT / "src/ui/chibi_eyes.cpp"),
            str(ROOT / "src/ui/alpha_bitmap.cpp"),
            str(ROOT / "src/ui/reply_renderer.cpp"),
        ]
        subprocess.run(
            [
                cxx,
                "-std=c++17",
                "-O1",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-unused-parameter",
                "-fsanitize=address,undefined",
                f"-I{stubs}",
                f"-I{ROOT / 'include'}",
                *sources,
                "-o",
                str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


def main() -> int:
    check_dependencies()
    run_host_tests()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
