#!/usr/bin/env python3
"""Host ASan+UBSan C++17 regression suite for Step 5B UI Library Upgrades.

Exercises production src/ui/scene.cpp, include/ui/scene.h, include/ui/scene_layout.h,
include/ui/proportional_text.h, assets/ui_text.h, and real vendored Lua +
src/widgets/api_draw.cpp + src/widgets/vm.cpp.

Verifies:
  1. Scene::kMaxNodes == 160, 160 adds succeed, 161st sets overflowed(),
     sizeof(Scene) < 512 (stack-safe), copy/move/clear/dtor zero-leak.
  2. Polyline vertex storage, tight bbox, thick stroke, and Cohen-Sutherland
     clipping (both C++ Scene and Lua kami.draw.polyline).
  3. RGB565 / RGB565BE / JPEG Image tile validation, tile sub-rect blitting,
     clipping, and Lua kami.draw.image GC pinning.
  4. Auto-wrapped TextBlock line breaking (including >159-char arena text) +
     VStack / Scroll 4-px layout math, culling, clipping, and scrollbar geometry.
  5. Smooth proportional font measurement & clipped pixel rendering dispatch
     (C++ and Lua kami.draw.text / textBlock / measureText / label).
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

TEST_CPP = r'''
#include <Arduino.h>
#include <TB_TFT_eSPI.h>
#include "ui/scene.h"
#include "ui/scene_layout.h"
#include "ui/proportional_text.h"
#include "ui/safe_area_draw.h"
#include "widgets/vm.h"
#include "widgets/api.h"
#include "widgets/api_registry.h"
#include "control/device_api.h"
#include "services/muni_transit.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ── Minimal host stubs for non-scene UI collaborators referenced by scene.cpp ──
void setSceneChromeBackground(uint16_t, bool) {}
namespace ui {
void renderQrCode(TFT_eSPI&, const uint8_t*, int, int, int, uint16_t, uint16_t) {}
void drawAlphaBitmap(TFT_eSPI&, int16_t, int16_t, int16_t, int16_t, const uint8_t*, uint16_t, uint16_t, uint16_t, uint16_t, bool) {}
namespace focused_label {
void contentPainted(TFT_eSPI&) {}
void observe(TFT_eSPI&, const char*, int, int, int, int, uint16_t, uint16_t, uint8_t, uint8_t) {}
}
namespace safe_area {
bool applies(TFT_eSPI&) { return false; }
int16_t drawLabel(TFT_eSPI& s, const char* text, Box box, uint8_t, uint8_t, Region) {
    s.defaultLabelDraws.push_back({text ? text : "", box.x, box.y, box.w, box.h});
    return 0;
}
}
}  // namespace ui

// Minimal stubs for Lua API namespaces not exercised directly here
namespace services { namespace muni {
Snapshot state;
uint32_t watch(const char*) { return 1; }
void stop(uint32_t) {}
Snapshot snapshot() { return state; }
}}
namespace control {
const char* errorName(Error) { return "none"; }
Result execute(const Request&) { return Result{}; }
}
namespace widgets {
namespace sync { void requestPoll() {} }
const api::Namespace& sysNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"sys", fns, nullptr, nullptr, nullptr};
    return ns;
}
const api::Namespace& soundNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"sound", fns, nullptr, nullptr, nullptr};
    return ns;
}
const api::Namespace& hapticsNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"haptics", fns, nullptr, nullptr, nullptr};
    return ns;
}
const api::Namespace& httpNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"http", fns, nullptr, nullptr, nullptr};
    return ns;
}
}  // namespace widgets

extern "C" {
bool qrcodegen_encodeText(const char*, uint8_t*, uint8_t*, int, int, int, int, bool) { return false; }
}

using namespace ui::scene;

static void testCapacityAndStackSafety() {
    static_assert(Scene::kMaxNodes == 160, "Scene::kMaxNodes must be 160");
    static_assert(sizeof(Scene) < 512, "Scene must be stack-safe (< 512 B)");
    printf("[1/5] sizeof(Scene) = %zu bytes, kMaxNodes = %u\n",
           sizeof(Scene), (unsigned)Scene::kMaxNodes);

    Scene s;
    assert(s.count() == 0 && !s.overflowed());
    for (int i = 0; i < 160; ++i) {
        char id[24];
        snprintf(id, sizeof(id), "n%d", i);
        Node* n = s.addRect(id, {(int16_t)(i % 200), (int16_t)(i % 180), 4, 4}, (uint16_t)(i + 1));
        assert(n != nullptr);
    }
    assert(s.count() == 160 && !s.overflowed());
    assert(s.addRect("overflow", {0, 0, 4, 4}, 0xFFFF) == nullptr);
    assert(s.overflowed() && s.count() == 160);

    // Copy & move semantics preserve data and rebase owned polyline/text pointers.
    Scene src;
    const Point pts[3] = {{10, 20}, {30, 40}, {50, 10}};
    Node* p = src.addPolyline("p", pts, 3, 0xF800, 2);
    assert(p != nullptr && p->kind == Node::Type::Polyline);
    std::string longStr(240, 'A');
    Node* tb = src.addTextBlock("tb", {0, 0, 120, 80}, longStr.c_str(), 0xFFFF, 0x0000, TextFont::Smooth, 16);
    assert(tb != nullptr && tb->longText != nullptr && strlen(tb->longText) == 240);

    Scene copy(src);
    assert(copy.count() == 2);
    assert(copy.nodes()[0].polyPoints != src.nodes()[0].polyPoints);
    assert(copy.nodes()[0].polyPoints[2].x == 50 && copy.nodes()[0].polyPoints[2].y == 10);
    assert(copy.nodes()[1].longText != src.nodes()[1].longText);
    assert(strcmp(copy.nodes()[1].longText, longStr.c_str()) == 0);

    Scene moved(std::move(copy));
    assert(moved.count() == 2 && copy.count() == 0 && copy.nodes() == nullptr);
    assert(moved.nodes()[0].polyPoints[1].x == 30);
    assert(strcmp(moved.nodes()[1].longText, longStr.c_str()) == 0);

    s.clear();
    assert(s.count() == 0 && !s.overflowed());
}

static void testPolylineStorageAndClipping() {
    Scene s;
    assert(s.addPolyline("bad0", nullptr, 3, 0xFFFF) == nullptr && !s.overflowed());
    const Point one[1] = {{5, 5}};
    assert(s.addPolyline("bad1", one, 1, 0xFFFF) == nullptr && !s.overflowed());

    // Segment crossing outside both left/top and right/bottom bounds + thick stroke.
    const Point pts[4] = {{-50, 10}, {140, 120}, {330, 120}, {330, 300}};
    Node* n = s.addPolyline("wave", pts, 4, 0x07E0, 3);
    assert(n != nullptr);
    assert(n->kind == Node::Type::Polyline);
    assert(n->polyCount == 4 && n->strokeWidth == 3 && n->strokeColor == 0x07E0);
    assert(n->rect.x == -50 && n->rect.y == 10 && n->rect.w == 381 && n->rect.h == 291);
    assert(s.polylinePointCount() == 4);

    // Attach tight viewport clip [20, 20, 160, 120] -> [20..180) x [20..140).
    n->hasClip = true;
    n->clipRect = {20, 20, 160, 120};

    TFT_eSPI surface(280, 240);
    s.render(surface);
    assert(!surface.lines.empty());
    for (const auto& seg : surface.lines) {
        assert(seg.x0 >= 20 && seg.x0 < 180);
        assert(seg.x1 >= 20 && seg.x1 < 180);
        assert(seg.y0 >= 20 && seg.y0 < 140);
        assert(seg.y1 >= 20 && seg.y1 < 140);
        assert(seg.color == 0x07E0);
    }
    printf("[2/5] Polyline: %zu clipped segments verified inside [20..180) x [20..140)\n",
           surface.lines.size());
}

static void testImageRgb565AndJpegValidation() {
    Scene s;
    // 4x4 RGB565 LE tile where each pixel encodes unique color 0x1000 + y*16 + x.
    uint8_t tile[4 * 4 * 2];
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const uint16_t c = (uint16_t)(0x1000 + y * 16 + x);
            const size_t idx = (size_t)(y * 4 + x) * 2;
            tile[idx]     = (uint8_t)(c & 0xFF);
            tile[idx + 1] = (uint8_t)(c >> 8);
        }
    }

    // Validation rejections do not set overflowed().
    assert(s.addImage("bad.null", {0, 0, 4, 4}, nullptr, sizeof(tile), 4, 4) == nullptr);
    assert(s.addImage("bad.short", {0, 0, 4, 4}, tile, sizeof(tile) - 1, 4, 4) == nullptr);
    assert(s.addImage("bad.tile", {0, 0, 4, 4}, tile, sizeof(tile), 4, 4, ImageFormat::Rgb565, {3, 0, 2, 2}) == nullptr);
    const uint8_t badJpeg[4] = {0x00, 0x00, 0xFF, 0xD9};
    assert(s.addImage("bad.jpg", {0, 0, 8, 8}, badJpeg, sizeof(badJpeg), 0, 0, ImageFormat::Jpeg) == nullptr);
    assert(!s.overflowed() && s.count() == 0);

    // Valid JPEG SOI accepted.
    const uint8_t validJpeg[4] = {0xFF, 0xD8, 0xFF, 0xD9};
    Node* jn = s.addImage("ok.jpg", {10, 10, 16, 16}, validJpeg, sizeof(validJpeg), 0, 0, ImageFormat::Jpeg);
    assert(jn != nullptr && jn->kind == Node::Type::Image && jn->imageFormat == ImageFormat::Jpeg);

    // Valid RGB565 sub-tile {1, 2, 2, 2} drawn partially off left/top edge to test clipping.
    s.clear();
    Node* img = s.addImage("tile", {-1, 0, 2, 2}, tile, sizeof(tile), 4, 4,
                           ImageFormat::Rgb565, {1, 2, 2, 2});
    assert(img != nullptr);

    TFT_eSPI surface(280, 240);
    s.render(surface);
    // Destination x=-1 is clipped; only x=0 (which maps to source col 1+1=2) is drawn at rows y=0,1 (src rows 2,3).
    assert(surface.at(0, 0) == (uint16_t)(0x1000 + 2 * 16 + 2));
    assert(surface.at(0, 1) == (uint16_t)(0x1000 + 3 * 16 + 2));
    assert(surface.at(1, 0) == 0);  // Untouched
    assert(surface.getSwapBytes() == false);  // Swap state restored!
    printf("[3/5] Image: RGB565 sub-tile clipping + JPEG SOI validation verified\n");
}

static void testTextBlockVStackAndScroll() {
    const char* para = "KamiOS renders crisp wrapped typography across cards and scrollable panels.";

    // MeasureTextBlock with smooth proportional font (16 px) inside 120 px width.
    const TextMetrics mSmooth = measureTextBlock(para, 120, TextFont::Smooth, 16);
    assert(mSmooth.lineCount >= 3);
    assert(mSmooth.width > 0 && mSmooth.width <= 120);
    assert(mSmooth.linePitch == 20);  // 16 + 4 px scale
    assert(mSmooth.height == (int16_t)((mSmooth.lineCount - 1) * 20 + ui::proportional::height("Ag", 16)));

    // Explicit newlines create distinct lines.
    const TextMetrics mLines = measureTextBlock("One\nTwo\nThree", 200, TextFont::Smooth, 14);
    assert(mLines.lineCount == 3);

    // Default font wrapping also works cleanly (even on ultra-narrow width without infinite loop).
    const TextMetrics mDef = measureTextBlock("Hello world", 40, TextFont::Default, 1);
    assert(mDef.lineCount >= 2 && mDef.height > 0);
    const TextMetrics mNarrow = measureTextBlock("ABC", 4, TextFont::Default, 1);
    assert(mNarrow.lineCount == 3);

    // VStack adheres to 4 px spacing scale.
    Scene s;
    VStack stack(s, {8, 40, 264, 180}, ui::layout::space(2), Insets::spaceAll(1), true);
    assert(stack.innerX() == 12 && stack.innerW() == 256);
    Node* r0 = stack.addRect("card.0", 24, 0x1234, 4);
    Node* t0 = stack.addTextBlock("card.text", para, 0xFFFF, 0x0000, TextFont::Smooth, 16);
    Node* p0 = stack.addProgressBar("card.prog", 8, 50, 100, 0x2104, 0x07E0);
    assert(r0 && t0 && p0);
    assert(r0->rect.x == 12 && r0->rect.y == 44 && r0->rect.w == 256 && r0->rect.h == 24);
    assert(t0->rect.y == 44 + 24 + 8);  // 4 px * 2 gap
    assert(p0->rect.y == t0->rect.y + t0->rect.h + 8);
    assert(r0->hasClip && t0->hasClip && p0->hasClip);

    // Scroll container: 10 items of height 28 px + 4 px gap in a 100 px viewport.
    s.clear();
    const ui::Rect vp = {10, 40, 240, 100};
    Scroll sc(s, vp, /*scrollY=*/64, ui::layout::space(1), Insets::spaceAll(1), /*reserveScrollbar=*/true);
    assert(sc.innerW() == 240 - 8 - Scroll::kScrollbarW - Scroll::kScrollbarGap);
    for (int i = 0; i < 10; ++i) {
        char id[24];
        snprintf(id, sizeof(id), "row.%d", i);
        sc.addRect(id, 28, (uint16_t)(0x1000 + i));
    }
    // Full content height = 4(top) + 10*28 + 9*4 + 4(bottom) = 324 px.
    assert(sc.contentHeight() == 324);
    assert(sc.maxScroll() == 224);
    assert(Scroll::clampOffset(-10, 324, 100) == 0);
    assert(Scroll::clampOffset(999, 324, 100) == 224);
    assert(sc.canScroll());
    assert(sc.visibleItemCount() < 10 && sc.visibleItemCount() >= 3);
    // Culled items did not consume Scene nodes.
    assert(s.count() == sc.visibleItemCount());
    sc.addScrollbar("sb", 0x2104, 0xFFFF);
    assert(s.find("sb.track") != nullptr && s.find("sb.thumb") != nullptr);

    // Render scrolled scene and verify every painted pixel stays inside viewport!
    TFT_eSPI surface(280, 240);
    s.render(surface);
    for (int y = 0; y < 240; ++y) {
        for (int x = 0; x < 280; ++x) {
            if (surface.at(x, y) != 0) {
                assert(x >= vp.x && x < vp.x + vp.w);
                assert(y >= vp.y && y < vp.y + vp.h);
            }
        }
    }
    printf("[4/5] TextBlock (%u lines) + VStack + Scroll (culled %u/10, all pixels inside viewport)\n",
           (unsigned)mSmooth.lineCount, (unsigned)(10 - sc.visibleItemCount()));
}

static void testSmoothFontAndLuaBindings() {
    // 1. Direct C++ smooth label + TextBlock clipped rendering.
    Scene s;
    Node* lbl = s.addSmoothLabel("smooth.title", {20, 20, 120, 24}, "KamiOS", 0xFFFF, 0x0000, 18, TextAlign::TopLeft);
    assert(lbl && lbl->textFont == TextFont::Smooth && lbl->smoothPx == 18);
    lbl->clearTextBg = false;
    lbl->hasClip = true;
    lbl->clipRect = {20, 20, 50, 24};

    Node* blk = s.addTextBlock("smooth.blk", {20, 60, 100, 48},
                               "Smooth proportional font wraps inside clip",
                               0x07E0, 0x0000, TextFont::Smooth, 14, TextAlign::TopCenter);
    assert(blk && blk->textFont == TextFont::Smooth);
    blk->clearTextBg = false;
    blk->hasClip = true;
    blk->clipRect = {20, 60, 100, 30};

    TFT_eSPI surface(280, 240);
    s.render(surface);

    int titleInk = 0, blockInk = 0;
    for (int y = 0; y < 240; ++y) {
        for (int x = 0; x < 280; ++x) {
            if (surface.at(x, y) != 0) {
                const bool inTitle = (x >= 20 && x < 70 && y >= 20 && y < 44);
                const bool inBlock = (x >= 20 && x < 120 && y >= 60 && y < 90);
                assert(inTitle || inBlock);
                if (inTitle) ++titleInk;
                if (inBlock) ++blockInk;
            }
        }
    }
    assert(titleInk > 30 && blockInk > 30);

    // 2. Full Lua VM integration for all 4 upgrades!
    widgets::LuaVm vm;
    assert(vm.open(128 * 1024));
    const char* script = R"(
        -- measureText works outside widget.draw()
        local w18, h18, n18 = kami.draw.measureText("Hello Kami", 18, "smooth")
        assert(w18 > 40 and h18 >= 12 and n18 == 1)
        local w12, h12 = kami.draw.measureText("Hello Kami", 12, "smooth")
        assert(w12 < w18 and h12 < h18)
        local bw, bh, bn = kami.draw.measureText("One two three four five six seven", 16, "smooth", 80)
        assert(bw <= 80 and bn >= 3 and bh >= bn * 14)
        local tw, th, tn = kami.draw.measureText("Opt table test", { size = 14, font = "smooth", maxWidth = 60 })
        assert(tw <= 60 and tn >= 2 and th > 0)

        -- Pre-build a 2x2 RGB565 LE image string (4 pixels = 8 bytes)
        local imgData = string.char(0x00, 0xF8, 0xE0, 0x07, 0x1F, 0x00, 0xFF, 0xFF)
        local jpgStub = string.char(0xFF, 0xD8, 0xFF, 0xD9)

        function widget.draw(now)
            -- Upgrade 1: polyline (both pair tables and flat coords, optional id)
            kami.draw.polyline({{10, 10}, {40, 30}, {70, 10}}, kami.draw.rgb(255, 0, 0), 2)
            kami.draw.polyline("flat.line", {5, 50, 25, 60, 45, 50}, 0x07E0, 1)
            assert(not pcall(kami.draw.polyline, {{0, 0}}, 0xFFFF))
            assert(not pcall(kami.draw.polyline, {{0, 0}, {10, 10}}, 0xFFFF, 9))

            -- Upgrade 2: image (RGB565 + GC pin test + JPEG validation)
            kami.draw.image(100, 20, 2, 2, imgData, "rgb565")
            kami.draw.image("jpg.tile", 120, 20, 8, 8, jpgStub, "jpeg")
            imgData = nil
            collectgarbage("collect")
            assert(not pcall(kami.draw.image, 0, 0, 2, 2, "short", "rgb565"))
            assert(not pcall(kami.draw.image, 0, 0, 4, 4, "bad!", "jpeg"))
            assert(not pcall(kami.draw.image, 0, 0, 4, 4, "12345678", "png"))

            -- Upgrade 3 & 4: text, textBlock, smooth label
            kami.draw.text(10, 80, "Smooth Lua", 0xFFFF, 18)
            local h, lines = kami.draw.textBlock(10, 110, 110, 0, "Auto wrapped Lua paragraph in smooth font", 0xFFFF, 0x0000, 14, "left", "smooth")
            assert(h > 20 and lines >= 2)
            kami.draw.label("lbl.smooth", 10, 170, 120, 20, "Compat smooth", 0xFFFF, 0x0000, 16, 1, "smooth")
        end
    )";
    assert(vm.loadScript(script, strlen(script), "=upgrades"));
    s.clear();
    assert(vm.buildScene(s, 0, 280, 210));
    assert(!s.overflowed() && s.count() == 7);

    assert(s.nodes()[0].kind == Node::Type::Polyline && s.nodes()[0].polyCount == 3 && s.nodes()[0].strokeWidth == 2);
    assert(s.nodes()[1].kind == Node::Type::Polyline && strcmp(s.nodes()[1].id, "flat.line") == 0);
    assert(s.nodes()[2].kind == Node::Type::Image && s.nodes()[2].imageFormat == ImageFormat::Rgb565);
    assert(s.nodes()[3].kind == Node::Type::Image && s.nodes()[3].imageFormat == ImageFormat::Jpeg);
    assert(s.nodes()[4].kind == Node::Type::Label && s.nodes()[4].textFont == TextFont::Smooth && s.nodes()[4].smoothPx == 18);
    assert(s.nodes()[5].kind == Node::Type::TextBlock && s.nodes()[5].textFont == TextFont::Smooth && s.nodes()[5].smoothPx == 14);
    assert(s.nodes()[6].kind == Node::Type::Label && s.nodes()[6].textFont == TextFont::Smooth && s.nodes()[6].smoothPx == 16);

    // Render Lua-built scene and verify pinned RGB565 pixels survived GC!
    TFT_eSPI luaSurface(280, 240);
    s.render(luaSurface);
    assert(luaSurface.at(100, 20) == 0xF800);
    assert(luaSurface.at(101, 20) == 0x07E0);
    assert(luaSurface.at(100, 21) == 0x001F);
    assert(luaSurface.at(101, 21) == 0xFFFF);
    assert(!luaSurface.lines.empty());

    vm.close();
    assert(vm.liveBytes() == 0);
    printf("[5/5] Smooth font (%d+%d ink px) + Lua polyline/image/text/textBlock/measureText verified\n",
           titleInk, blockInk);
}

int main() {
    testCapacityAndStackSafety();
    testPolylineStorageAndClipping();
    testImageRgb565AndJpegValidation();
    testTextBlockVStackAndScroll();
    testSmoothFontAndLuaBindings();
    puts("PASS all 4 targeted UI library upgrades (ASan+UBSan)");
    return 0;
}
'''

TFT_STUB = r'''#pragma once
#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

#define TL_DATUM 0
#define TC_DATUM 1
#define MC_DATUM 4

struct LineRec { int x0, y0, x1, y1; uint16_t color; };
struct LabelRec { std::string text; int x, y, w, h; };

class TFT_eSPI {
public:
    explicit TFT_eSPI(int w = 280, int h = 240)
        : w_(w), h_(h), pixels_((size_t)w * (size_t)h, 0) {}

    int width() const { return w_; }
    int height() const { return h_; }
    bool getSwapBytes() const { return swapBytes_; }
    void setSwapBytes(bool v) { swapBytes_ = v; }

    uint16_t at(int x, int y) const {
        assert(x >= 0 && x < w_ && y >= 0 && y < h_);
        return pixels_[(size_t)y * (size_t)w_ + (size_t)x];
    }

    void fillRect(int x, int y, int w, int h, uint16_t color) {
        assert(w >= 0 && h >= 0);
        for (int yy = y; yy < y + h; ++yy) {
            for (int xx = x; xx < x + w; ++xx) {
                assert(xx >= 0 && xx < w_ && yy >= 0 && yy < h_);
                pixels_[(size_t)yy * (size_t)w_ + (size_t)xx] = color;
            }
        }
    }
    void drawRect(int, int, int, int, uint16_t) {}
    void fillRoundRect(int x, int y, int w, int h, int, uint16_t color) { fillRect(x, y, w, h, color); }
    void drawRoundRect(int, int, int, int, int, uint16_t) {}
    void fillCircle(int, int, int, uint16_t) {}
    void drawCircle(int, int, int, uint16_t) {}
    void drawFastHLine(int x, int y, int w, uint16_t color) { fillRect(x, y, w, 1, color); }
    void drawLine(int x0, int y0, int x1, int y1, uint16_t color) {
        assert(x0 >= 0 && x0 < w_ && y0 >= 0 && y0 < h_);
        assert(x1 >= 0 && x1 < w_ && y1 >= 0 && y1 < h_);
        lines.push_back({x0, y0, x1, y1, color});
    }
    void drawBitmap(int, int, const uint8_t*, int, int, uint16_t, uint16_t) {}
    void pushImage(int x, int y, int w, int h, const uint16_t* data) {
        assert(data != nullptr && w >= 0 && h >= 0);
        for (int yy = 0; yy < h; ++yy) {
            for (int xx = 0; xx < w; ++xx) {
                assert(x + xx >= 0 && x + xx < w_ && y + yy >= 0 && y + yy < h_);
                pixels_[(size_t)(y + yy) * (size_t)w_ + (size_t)(x + xx)] = data[(size_t)yy * (size_t)w + (size_t)xx];
            }
        }
    }
    void setTextFont(uint8_t) {}
    void setTextSize(uint8_t) {}
    void setTextColor(uint16_t, uint16_t) {}
    void setTextDatum(uint8_t) {}

    std::vector<LineRec> lines;
    std::vector<LabelRec> defaultLabelDraws;

private:
    int w_, h_;
    bool swapBytes_ = false;
    std::vector<uint16_t> pixels_;
};
class TFT_eSprite : public TFT_eSPI {};
'''

ARDUINO_STUB = r'''#pragma once
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#define PROGMEM
inline uint8_t pgm_read_byte(const uint8_t* p) { return *p; }
using std::min;
using std::max;
inline uint32_t& hostClock() { static uint32_t t = 0; return t; }
inline uint32_t millis() { return hostClock(); }

class Print {
public:
    std::string text;
    void printf(const char* fmt, ...) {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        text += buf;
    }
    void print(const char* s) { text += s ? s : ""; }
    void println() { text += '\n'; }
};

struct HostLog {
    template <class... T> void printf(const char*, T...) {}
    void println(const char*) {}
};
static HostLog Serial;
'''

QRCODEGEN_STUB = r'''#pragma once
#include <stdbool.h>
#include <stdint.h>
#define qrcodegen_BUFFER_LEN_FOR_VERSION(n) 128
#define qrcodegen_Ecc_LOW 0
#define qrcodegen_Mask_AUTO -1
extern "C" bool qrcodegen_encodeText(const char*, uint8_t*, uint8_t*, int, int, int, int, bool);
'''

def main() -> int:
    with tempfile.TemporaryDirectory(prefix="kami-ui-upgrades-") as tmp:
        r = Path(tmp)
        (r / "ui").mkdir()
        (r / "services").mkdir()
        (r / "TB_TFT_eSPI.h").write_text(TFT_STUB)
        (r / "Arduino.h").write_text(ARDUINO_STUB)
        (r / "qrcodegen.h").write_text(QRCODEGEN_STUB)
        (r / "esp_heap_caps.h").write_text(
            "#pragma once\n#include <cstdlib>\n#define MALLOC_CAP_SPIRAM 0\n"
            "inline void heap_caps_free(void* p){free(p);}\n"
            "inline void* heap_caps_realloc(void* p,size_t n,int){return realloc(p,n);}\n"
        )
        (r / "services/automation.h").write_text(
            "#pragma once\n#include <stdint.h>\n"
            "namespace services { namespace automation { enum class AlertSound : uint8_t { Classic }; } }\n"
        )
        (r / "ui/draw.h").write_text(
            "#pragma once\n#include <stdint.h>\nnamespace ui { struct Rect { int16_t x, y, w, h; }; }\n"
        )
        arduino_json_dir = ROOT / ".pio/libdeps/esp32-s3-menu-n16r8/ArduinoJson/src"
        if not arduino_json_dir.is_dir():
            (r / "ArduinoJson.h").write_text(
                "#pragma once\n#include <cstddef>\n"
                "struct JsonKey { const char* c_str() const { return \"\"; } };\n"
                "struct JsonVariantConst;\n"
                "struct JsonPairConst { JsonKey key() const; JsonVariantConst value() const; };\n"
                "struct JsonObjectConst { const JsonPairConst* begin() const { return nullptr; } const JsonPairConst* end() const { return nullptr; } };\n"
                "struct JsonArrayConst { const JsonVariantConst* begin() const { return nullptr; } const JsonVariantConst* end() const { return nullptr; } };\n"
                "struct JsonVariantConst {\n"
                "  template<class T> bool is() const { return false; }\n"
                "  template<class T> T as() const { return T{}; }\n"
                "};\n"
                "inline JsonKey JsonPairConst::key() const { return {}; }\n"
                "inline JsonVariantConst JsonPairConst::value() const { return {}; }\n"
                "struct JsonDocument {\n"
                "  template<class T> bool is() const { return false; }\n"
                "  template<class T> T as() const { return T{}; }\n"
                "};\n"
                "inline bool deserializeJson(JsonDocument&, const char*, size_t) { return true; }\n"
            )
        (r / "test.cpp").write_text(TEST_CPP)

        flags = [
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            "-g",
            "-Wall",
            "-Wextra",
            "-Wno-unused-parameter",
            "-I" + str(r),
            "-I" + str(ROOT / "src/widgets"),
            "-I" + str(ROOT / "include"),
            "-I" + str(ROOT / "lib/lua/src"),
            *(["-I" + str(arduino_json_dir)] if arduino_json_dir.is_dir() else []),
        ]
        objects = []
        for c_file in sorted((ROOT / "lib/lua/src").glob("*.c")):
            obj = r / (c_file.stem + ".o")
            subprocess.run(["cc", "-std=c99", "-fsanitize=address,undefined", "-g",
                            "-I" + str(ROOT / "lib/lua/src"), "-c", str(c_file), "-o", str(obj)],
                           check=True)
            objects.append(str(obj))

        sources = [
            str(r / "test.cpp"),
            str(ROOT / "src/ui/scene.cpp"),
            str(ROOT / "src/widgets/vm.cpp"),
            str(ROOT / "src/widgets/api_draw.cpp"),
            str(ROOT / "src/widgets/api_device.cpp"),
            str(ROOT / "src/widgets/api_timer.cpp"),
            str(ROOT / "src/widgets/api.cpp"),
            str(ROOT / "src/widgets/api_capabilities.cpp"),
            str(ROOT / "src/widgets/api_transit.cpp"),
            str(ROOT / "src/control/device_catalog.cpp"),
        ]
        exe = r / "test_ui_scene_upgrades"
        subprocess.run(["c++", "-std=c++17", *flags, *sources, *objects, "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True, timeout=20)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
