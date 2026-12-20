#include "ui/rounded_fill.h"
#include "ui/clock_layout.h"
#include "ui/scene.h"
#include "ui/layout_metrics.h"
#include "ui/focused_label.h"

#include <Arduino.h>
#ifdef ESP32
#include <esp_heap_caps.h>
#include <esp_jpeg_dec.h>
#include <new>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/ui_layout.h"
#include "config/ui_theme.h"
#include "ui/default_font_metrics.h"
#include "ui/proportional_text.h"
#include "ui/qr_code.h"
#include "ui/alpha_bitmap.h"
#include "ui/screen_chrome.h"
#include "ui/safe_area_draw.h"
#include "ui/toggle_row_layout.h"
#include "ui/pixel_dialogue_frame.h"

#include <qrcodegen.h>

namespace ui {
namespace scene {

namespace {

static constexpr uint16_t kProgressFill  = 0x03A0;
static constexpr uint16_t kProgressTrack = kUiPanel;
static constexpr uint8_t kMaxOverrides = 32;

struct RuntimeOverride {
    bool active = false;
    char nodeId[32] = {};
    char property[20] = {};
    char value[160] = {};
};

// The editor table is not used by normal rendering. Keep its 6.8 KiB
// out of internal RAM reserved for the camera, Wi-Fi and TLS.
#ifdef ESP32
static RuntimeOverride* s_overrides=nullptr;
static bool overridesAllocated(){return s_overrides!=nullptr;}
static bool ensureOverrides() {
    if(s_overrides)return true;
    auto* mem=static_cast<RuntimeOverride*>(heap_caps_malloc_prefer(sizeof(RuntimeOverride)*kMaxOverrides,2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
    if(!mem)return false;
    for(unsigned i=0;i<kMaxOverrides;++i)new(mem+i) RuntimeOverride{};
    s_overrides=mem;return true;
}
#else
static RuntimeOverride s_overrides[kMaxOverrides];
static bool overridesAllocated(){return true;}
static bool ensureOverrides(){return true;}
#endif
static Scene* s_currentScene = nullptr;

static void copyText(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
}

static int textHeight(uint8_t textSize) {
    return 8 * (int)textSize;
}

static bool textEquals(const char* a, const char* b) {
    return a && b && strcmp(a, b) == 0;
}

static long parseLong(const char* text) {
    if (!text) return 0;
    return strtol(text, nullptr, 0);
}

static bool parseBool(const char* text) {
    if (!text) return false;
    return strcmp(text, "1") == 0 || strcasecmp(text, "true") == 0 ||
           strcasecmp(text, "on") == 0 || strcasecmp(text, "yes") == 0;
}

static uint8_t clampU8(long value, uint8_t lo, uint8_t hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return (uint8_t)value;
}

static uint16_t clampU16(long value) {
    if (value < 0) return 0;
    if (value > 0xFFFF) return 0xFFFF;
    return (uint16_t)value;
}

static uint32_t clampU32(long value, uint32_t minValue = 0) {
    if (value < (long)minValue) return minValue;
    return (uint32_t)value;
}

static const char* kindName(NodeKind kind) {
    switch (kind) {
        case NodeKind::Rect:        return "rect";
        case NodeKind::Label:       return "label";
        case NodeKind::ProgressBar: return "progress";
        case NodeKind::Circle:      return "circle";
        case NodeKind::Line:        return "line";
        case NodeKind::QrCode:      return "qr";
        case NodeKind::TileGrid:    return "tilegrid";
        case NodeKind::Bitmap:      return "bitmap";
        case NodeKind::Polyline:    return "polyline";
        case NodeKind::Image:       return "image";
        case NodeKind::TextBlock:   return "textblock";
    }
    return "unknown";
}

static void applyOverride(Node& node, const char* property, const char* value) {
    if (!property || !value) return;

    if (textEquals(property, "visible")) node.visible = parseBool(value);
    else if (textEquals(property, "x")) node.rect.x = (int16_t)parseLong(value);
    else if (textEquals(property, "y")) node.rect.y = (int16_t)parseLong(value);
    else if (textEquals(property, "w")) node.rect.w = (int16_t)parseLong(value);
    else if (textEquals(property, "h")) node.rect.h = (int16_t)parseLong(value);
    else if (textEquals(property, "z")) node.z = clampU8(parseLong(value), 0, 255);
    else if (textEquals(property, "text")) { copyText(node.text, sizeof(node.text), value); node.longText = nullptr; }
    else if (textEquals(property, "fillColor")) {
        if (node.kind == NodeKind::ProgressBar) node.fillValueColor = clampU16(parseLong(value));
        else node.fillColor = clampU16(parseLong(value));
    }
    else if (textEquals(property, "strokeColor")) node.strokeColor = clampU16(parseLong(value));
    else if (textEquals(property, "strokeWidth")) node.strokeWidth = clampU8(parseLong(value), 0, 8);
    else if (textEquals(property, "radius")) node.radius = clampU8(parseLong(value), 0, 32);
    else if (textEquals(property, "filled")) node.filled = parseBool(value);
    else if (textEquals(property, "fgColor")) node.fgColor = clampU16(parseLong(value));
    else if (textEquals(property, "bgColor")) node.bgColor = clampU16(parseLong(value));
    else if (textEquals(property, "textSize")) node.textSize = clampU8(parseLong(value), 1, 6);
    else if (textEquals(property, "smoothPx")) node.smoothPx = normalizeSmoothSize((int)parseLong(value));
    else if (textEquals(property, "value")) node.value = clampU32(parseLong(value));
    else if (textEquals(property, "max")) node.max = clampU32(parseLong(value), 1);
    else if (textEquals(property, "trackColor")) node.trackColor = clampU16(parseLong(value));
    else if (textEquals(property, "fillValueColor") || textEquals(property, "fillColorValue")) {
        node.fillValueColor = clampU16(parseLong(value));
    } else if (textEquals(property, "moduleSize")) {
        node.value = clampU8(parseLong(value), 1, 8);
    } else if (textEquals(property, "tileGap")) {
        node.tileGap = clampU8(parseLong(value), 0, 16);
    } else if (textEquals(property, "emptyColor")) {
        node.emptyColor = clampU16(parseLong(value));
    } else if (textEquals(property, "fillEmpty")) {
        node.filled = parseBool(value);
    }
}

static Node nodeWithOverrides(const Node& source) {
    Node node = source;
    if(!s_overrides)return node;
    for (uint8_t i = 0; i < kMaxOverrides; i++) {
        const RuntimeOverride& ov = s_overrides[i];
        if (!ov.active) continue;
        if (strcmp(ov.nodeId, node.id) != 0) continue;
        applyOverride(node, ov.property, ov.value);
    }
    return node;
}

struct ClipBox {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    bool empty() const { return x0 >= x1 || y0 >= y1; }
};

static ClipBox clipForSurface(TFT_eSPI& c, const Node& n) {
    int x0 = 0, y0 = 0, x1 = c.width(), y1 = c.height();
    if (n.hasClip) {
        if (n.clipRect.x > x0) x0 = n.clipRect.x;
        if (n.clipRect.y > y0) y0 = n.clipRect.y;
        const int cx1 = (int)n.clipRect.x + (int)n.clipRect.w;
        const int cy1 = (int)n.clipRect.y + (int)n.clipRect.h;
        if (cx1 < x1) x1 = cx1;
        if (cy1 < y1) y1 = cy1;
    }
    return {x0, y0, x1, y1};
}

static void drawSmoothLineClipped(TFT_eSPI& c, const char* s, int x, int baseline,
                                  uint8_t smoothPx, uint16_t fg, uint16_t bg,
                                  const ClipBox& clip) {
    if (!s || !*s || clip.empty()) return;
    const int px = normalizeSmoothSize(smoothPx);
    const auto& f = ui::proportional::font(px);
    unsigned advance = 0;
    for (; *s; ++s) {
        const auto& g = ui::proportional::glyph((unsigned char)*s, px);
        const int left = x + int((advance + 32) / 64) + g.x;
        const int topY = baseline + g.y;
        if (left + g.w > clip.x0 && left < clip.x1 &&
            topY + g.h > clip.y0 && topY < clip.y1) {
            const int rowStart = topY < clip.y0 ? clip.y0 - topY : 0;
            const int rowEnd = (topY + g.h > clip.y1) ? (clip.y1 - topY) : g.h;
            for (int row = rowStart; row < rowEnd; ++row) {
                const uint8_t* line = f.pixels + g.offset + row * g.w;
                int col = left < clip.x0 ? clip.x0 - left : 0;
                const int colEnd = (left + g.w > clip.x1) ? (clip.x1 - left) : g.w;
                while (col < colEnd) {
                    const unsigned coverage = line[col];
                    int end = col + 1;
                    while (end < colEnd && line[end] == coverage) ++end;
                    if (coverage) {
                        c.fillRect(left + col, topY + row, end - col, 1,
                                   ui::proportional::blend(fg, bg, coverage));
                    }
                    col = end;
                }
            }
        }
        advance += g.advance;
    }
}

static void renderRect(TFT_eSPI& c, const Node& n) {
    if (n.frameStyle != FrameStyle::Plain) {
        pixel_dialogue::draw(c,{n.rect.x,n.rect.y,n.rect.w,n.rect.h},n.strokeColor,n.fillColor);
        if (n.frameStyle == FrameStyle::Speech)
            pixel_dialogue::speechCorner(c,n.rect.x,n.rect.y,n.strokeColor,n.fillColor);
        return;
    }
    Rect r = n.rect;
    uint8_t radius = n.radius;
    if (n.hasClip) {
        const int x0 = r.x > n.clipRect.x ? r.x : n.clipRect.x;
        const int y0 = r.y > n.clipRect.y ? r.y : n.clipRect.y;
        const int ax1 = (int)r.x + (int)r.w;
        const int ay1 = (int)r.y + (int)r.h;
        const int bx1 = (int)n.clipRect.x + (int)n.clipRect.w;
        const int by1 = (int)n.clipRect.y + (int)n.clipRect.h;
        const int x1 = ax1 < bx1 ? ax1 : bx1;
        const int y1 = ay1 < by1 ? ay1 : by1;
        if (x0 >= x1 || y0 >= y1) return;
        const bool clippedEdge = (x0 != r.x || y0 != r.y || x1 != ax1 || y1 != ay1);
        r = {(int16_t)x0, (int16_t)y0, (int16_t)(x1 - x0), (int16_t)(y1 - y0)};
        if (clippedEdge) {
            const int maxR = (r.w < r.h ? r.w : r.h) / 2;
            if (radius > maxR) radius = (uint8_t)(maxR > 0 ? maxR : 0);
        }
    }
    if (radius > 0) {
        if (n.smoothFill) rounded_fill::draw(c,
            {float(r.x),float(r.y),float(r.w),float(r.h),float(radius)},
            n.fillColor,n.bgColor,{r.x,r.y,r.w,r.h});
        else c.fillRoundRect(r.x, r.y, r.w, r.h, radius, n.fillColor);
        if (n.strokeWidth > 0) c.drawRoundRect(r.x, r.y, r.w, r.h, radius, n.strokeColor);
    } else {
        c.fillRect(r.x, r.y, r.w, r.h, n.fillColor);
        if (n.strokeWidth > 0) c.drawRect(r.x, r.y, r.w, r.h, n.strokeColor);
    }
}

static void renderLabel(TFT_eSPI& c, const Node& n) {
    if (n.textFont == TextFont::Smooth) {
        const ClipBox clip = clipForSurface(c, n);
        if (clip.empty()) return;
        const int px = normalizeSmoothSize(n.smoothPx);
        if (n.clearTextBg && n.rect.w > 0 && n.rect.h > 0) {
            const int bx0 = n.rect.x > clip.x0 ? n.rect.x : clip.x0;
            const int by0 = n.rect.y > clip.y0 ? n.rect.y : clip.y0;
            const int bx1 = (n.rect.x + n.rect.w) < clip.x1 ? (n.rect.x + n.rect.w) : clip.x1;
            const int by1 = (n.rect.y + n.rect.h) < clip.y1 ? (n.rect.y + n.rect.h) : clip.y1;
            if (bx1 > bx0 && by1 > by0) c.fillRect(bx0, by0, bx1 - bx0, by1 - by0, n.bgColor);
        }
        const int textW = ui::proportional::width(n.text, px);
        int x = n.rect.x;
        if (n.align == TextAlign::TopCenter || n.align == TextAlign::MiddleCenter) {
            x = n.rect.x + (n.rect.w - textW) / 2;
        }
        const int baseline = (n.align == TextAlign::MiddleCenter && n.rect.h > 0)
            ? ui::proportional::rowBaseline(n.rect.y, n.rect.h, px)
            : (n.rect.y - ui::proportional::top("Ag", px));
        ClipBox textClip = clip;
        if (n.rect.w > 0) {
            const int rx0 = n.rect.x;
            const int rx1 = n.rect.x + n.rect.w;
            if (rx0 > textClip.x0) textClip.x0 = rx0;
            if (rx1 < textClip.x1) textClip.x1 = rx1;
        }
        if (n.rect.h > 0) {
            const int ry0 = n.rect.y;
            const int ry1 = n.rect.y + n.rect.h;
            if (ry0 > textClip.y0) textClip.y0 = ry0;
            if (ry1 < textClip.y1) textClip.y1 = ry1;
        }
        drawSmoothLineClipped(c, n.text, x, baseline, (uint8_t)px, n.fgColor, n.bgColor, textClip);
        return;
    }

    if (n.hasClip) {
        const ClipBox clip = clipForSurface(c, n);
        if (clip.empty()) return;
        const int lineH = ui::default_font::height(n.textSize);
        if (n.rect.y + (n.rect.h > 0 ? n.rect.h : lineH) <= clip.y0 || n.rect.y >= clip.y1) return;
        if (n.clearTextBg && n.rect.w > 0 && n.rect.h > 0) {
            const int bx0 = n.rect.x > clip.x0 ? n.rect.x : clip.x0;
            const int by0 = n.rect.y > clip.y0 ? n.rect.y : clip.y0;
            const int bx1 = (n.rect.x + n.rect.w) < clip.x1 ? (n.rect.x + n.rect.w) : clip.x1;
            const int by1 = (n.rect.y + n.rect.h) < clip.y1 ? (n.rect.y + n.rect.h) : clip.y1;
            if (bx1 > bx0 && by1 > by0) c.fillRect(bx0, by0, bx1 - bx0, by1 - by0, n.bgColor);
        }
        if (n.rect.y < clip.y0 || n.rect.y + lineH > clip.y1) return;
    } else if (n.clearTextBg) {
        c.fillRect(n.rect.x, n.rect.y, n.rect.w, n.rect.h, n.bgColor);
    }

    c.setTextFont(n.font);
    c.setTextSize(n.textSize);
    c.setTextColor(n.fgColor, n.bgColor);

    const uint8_t datum = n.align == TextAlign::TopCenter ? TC_DATUM :
                          n.align == TextAlign::MiddleCenter ? MC_DATUM : TL_DATUM;
    safe_area::drawLabel(c,n.text,{n.rect.x,n.rect.y,n.rect.w,n.rect.h},datum,n.font);
    if (n.scrollOnFocus) focused_label::observe(c,n.text,n.rect.x,n.rect.y,n.rect.w,n.rect.h,
                                               n.fgColor,n.bgColor,n.font,n.textSize);

    c.setTextDatum(TL_DATUM);
}

static void renderProgressBar(TFT_eSPI& c, const Node& n) {
    const uint32_t max = n.max == 0 ? 1 : n.max;
    int fillW = (int)((uint64_t)n.value * (uint32_t)n.rect.w / max);
    if (fillW < 0) fillW = 0;
    if (fillW > n.rect.w) fillW = n.rect.w;

    Rect r = n.rect;
    uint8_t radius = n.radius;
    if (n.hasClip) {
        const ClipBox clip = clipForSurface(c, n);
        const int x0 = r.x > clip.x0 ? r.x : clip.x0;
        const int y0 = r.y > clip.y0 ? r.y : clip.y0;
        const int x1 = (r.x + r.w) < clip.x1 ? (r.x + r.w) : clip.x1;
        const int y1 = (r.y + r.h) < clip.y1 ? (r.y + r.h) : clip.y1;
        if (x0 >= x1 || y0 >= y1) return;
        const int fillEnd = (r.x + fillW) < clip.x1 ? (r.x + fillW) : clip.x1;
        fillW = fillEnd > x0 ? (fillEnd - x0) : 0;
        r = {(int16_t)x0, (int16_t)y0, (int16_t)(x1 - x0), (int16_t)(y1 - y0)};
        const int maxR = (r.w < r.h ? r.w : r.h) / 2;
        if (radius > maxR) radius = (uint8_t)(maxR > 0 ? maxR : 0);
    }

    c.fillRoundRect(r.x, r.y, r.w, r.h, radius, n.trackColor);
    if (fillW > 0) {
        c.fillRoundRect(r.x, r.y, fillW, r.h, radius, n.fillValueColor);
    }
}

static void renderCircle(TFT_eSPI& c, const Node& n) {
    const int16_t cx = n.rect.x;
    const int16_t cy = n.rect.y;
    const int16_t r  = n.rect.w;
    if (n.filled) c.fillCircle(cx, cy, r, n.fillColor);
    if (n.strokeWidth > 0) {
        for (uint8_t i = 0; i < n.strokeWidth; i++) {
            c.drawCircle(cx, cy, r - i, n.strokeColor);
        }
    }
}

static void renderLine(TFT_eSPI& c, const Node& n) {
    c.drawLine(n.rect.x, n.rect.y, n.rect.w, n.rect.h, n.strokeColor);
}

static void renderQrCode(TFT_eSPI& c, const Node& n) {
    uint8_t temp[qrcodegen_BUFFER_LEN_FOR_VERSION(3)];
    uint8_t qrcode[qrcodegen_BUFFER_LEN_FOR_VERSION(3)];
    if (!qrcodegen_encodeText(n.text ? n.text : "", temp, qrcode,
                              qrcodegen_Ecc_LOW, 3, 3, qrcodegen_Mask_AUTO, true)) {
        return;
    }

    const uint8_t moduleSize = n.value > 0 ? (uint8_t)n.value : 1;
    ui::renderQrCode(c, qrcode, n.rect.x, n.rect.y, moduleSize, n.fgColor, n.bgColor);
}

static void renderTileGrid(TFT_eSPI& c, const Node& n) {
    if (!n.tileColors || n.tileCols == 0 || n.tileRows == 0) return;

    const int16_t cellW = n.tileCols > 0 ? n.rect.w / n.tileCols : 0;
    const int16_t cellH = n.tileRows > 0 ? n.rect.h / n.tileRows : 0;
    if (cellW <= 0 || cellH <= 0) return;

    if (n.filled) c.fillRect(n.rect.x, n.rect.y, n.rect.w, n.rect.h, n.emptyColor);

    const int16_t inset = n.tileGap;
    const uint16_t skipColor = n.trackColor;
    for (uint8_t row = 0; row < n.tileRows; row++) {
        for (uint8_t col = 0; col < n.tileCols; col++) {
            const uint16_t idx = (uint16_t)row * n.tileCols + col;
            if (idx >= n.tileCount) return;
            const uint16_t color = n.tileColors[idx];
            if (color == skipColor && !n.filled) continue;
            const uint16_t drawColor = (color == skipColor) ? n.emptyColor : color;
            const int16_t x = n.rect.x + col * cellW + inset;
            const int16_t y = n.rect.y + row * cellH + inset;
            const int16_t w = cellW - inset * 2;
            const int16_t h = cellH - inset * 2;
            if (w > 0 && h > 0) c.fillRect(x, y, w, h, drawColor);
        }
    }
}

static void renderBitmap(TFT_eSPI& c, const Node& n) {
    if (!n.bitmap || !n.bitmapWidth || !n.bitmapHeight || n.rect.w <= 0 || n.rect.h <= 0) return;
    if (n.bitmapBpp == 4) {
        drawAlphaBitmap(c, n.rect.x, n.rect.y, n.rect.w, n.rect.h, n.bitmap,
                        n.bitmapWidth, n.bitmapHeight, n.fgColor, n.bgColor, n.bitmapTransparent);
        return;
    }
    if (n.rect.w == n.bitmapWidth && n.rect.h == n.bitmapHeight) {
        c.drawBitmap(n.rect.x, n.rect.y, n.bitmap, n.bitmapWidth, n.bitmapHeight, n.fgColor, n.bgColor);
        return;
    }
    c.fillRect(n.rect.x, n.rect.y, n.rect.w, n.rect.h, n.bgColor);
    const uint32_t stride = (n.bitmapWidth + 7u) / 8u;
    // Nearest-neighbor scaling in foreground runs; no scratch allocation.
    for (int y = 0; y < n.rect.h; ++y) {
        const uint32_t sourceRow = uint32_t(y) * n.bitmapHeight / n.rect.h * stride;
        int start = -1;
        for (int x = 0; x <= n.rect.w; ++x) {
            const uint32_t sx = uint32_t(x) * n.bitmapWidth / n.rect.w;
            const bool ink = x < n.rect.w && (pgm_read_byte(n.bitmap + sourceRow + sx / 8) & (0x80 >> (sx % 8)));
            if (ink && start < 0) start = x;
            if (!ink && start >= 0) {
                c.drawFastHLine(n.rect.x + start, n.rect.y + y, x - start, n.fgColor);
                start = -1;
            }
        }
    }
}

static uint8_t clipOutCode(int64_t x, int64_t y, const ClipBox& clip) {
    uint8_t code = 0;
    if (x < clip.x0) code |= 1;
    else if (x >= clip.x1) code |= 2;
    if (y < clip.y0) code |= 4;
    else if (y >= clip.y1) code |= 8;
    return code;
}

static bool clipSegment(int& x0, int& y0, int& x1, int& y1, const ClipBox& clip) {
    if (clip.empty()) return false;
    int64_t ax = x0, ay = y0, bx = x1, by = y1;
    const int64_t minX = clip.x0, maxX = (int64_t)clip.x1 - 1;
    const int64_t minY = clip.y0, maxY = (int64_t)clip.y1 - 1;
    uint8_t c0 = clipOutCode(ax, ay, clip);
    uint8_t c1 = clipOutCode(bx, by, clip);
    for (int iter = 0; iter < 16; ++iter) {
        if ((c0 | c1) == 0) {
            x0 = (int)ax; y0 = (int)ay; x1 = (int)bx; y1 = (int)by;
            return true;
        }
        if ((c0 & c1) != 0) return false;
        const uint8_t out = c0 ? c0 : c1;
        int64_t nx = 0, ny = 0;
        if (out & 8) {
            if (by == ay) return false;
            nx = ax + (bx - ax) * (maxY - ay) / (by - ay);
            ny = maxY;
        } else if (out & 4) {
            if (by == ay) return false;
            nx = ax + (bx - ax) * (minY - ay) / (by - ay);
            ny = minY;
        } else if (out & 2) {
            if (bx == ax) return false;
            ny = ay + (by - ay) * (maxX - ax) / (bx - ax);
            nx = maxX;
        } else {
            if (bx == ax) return false;
            ny = ay + (by - ay) * (minX - ax) / (bx - ax);
            nx = minX;
        }
        if (out == c0) { ax = nx; ay = ny; c0 = clipOutCode(ax, ay, clip); }
        else           { bx = nx; by = ny; c1 = clipOutCode(bx, by, clip); }
    }
    return false;
}

static void renderPolyline(TFT_eSPI& c, const Node& n, int16_t dx, int16_t dy) {
    if (!n.polyPoints || n.polyCount < 2) return;
    const ClipBox clip = clipForSurface(c, n);
    if (clip.empty()) return;
    const uint8_t sw = n.strokeWidth == 0 ? 1 : (n.strokeWidth > 8 ? 8 : n.strokeWidth);
    const int half = (int)(sw - 1) / 2;
    for (uint16_t i = 0; i + 1 < n.polyCount; ++i) {
        const int sx0 = (int)n.polyPoints[i].x + dx;
        const int sy0 = (int)n.polyPoints[i].y + dy;
        const int sx1 = (int)n.polyPoints[i + 1].x + dx;
        const int sy1 = (int)n.polyPoints[i + 1].y + dy;
        if (sw == 1) {
            int cx0 = sx0, cy0 = sy0, cx1 = sx1, cy1 = sy1;
            if (clipSegment(cx0, cy0, cx1, cy1, clip)) {
                c.drawLine(cx0, cy0, cx1, cy1, n.strokeColor);
            }
        } else {
            const int adx = sx1 >= sx0 ? (sx1 - sx0) : (sx0 - sx1);
            const int ady = sy1 >= sy0 ? (sy1 - sy0) : (sy0 - sy1);
            const bool horizMajor = adx >= ady;
            for (int k = 0; k < (int)sw; ++k) {
                const int off = k - half;
                int cx0 = horizMajor ? sx0 : sx0 + off;
                int cy0 = horizMajor ? sy0 + off : sy0;
                int cx1 = horizMajor ? sx1 : sx1 + off;
                int cy1 = horizMajor ? sy1 + off : sy1;
                if (clipSegment(cx0, cy0, cx1, cy1, clip)) {
                    c.drawLine(cx0, cy0, cx1, cy1, n.strokeColor);
                }
            }
        }
    }
}

static void blitRgb565(TFT_eSPI& c, const uint8_t* src, uint16_t srcW, uint16_t srcH,
                       Rect srcTile, Rect dst, bool bigEndian, const ClipBox& clip) {
    if (!src || !srcW || !srcH || dst.w <= 0 || dst.h <= 0 || clip.empty()) return;
    if (srcTile.w <= 0 || srcTile.h <= 0) {
        srcTile = {0, 0, (int16_t)srcW, (int16_t)srcH};
    }
    // Clamp tile to source dimensions safely.
    if (srcTile.x < 0) { srcTile.w = (int16_t)(srcTile.w + srcTile.x); srcTile.x = 0; }
    if (srcTile.y < 0) { srcTile.h = (int16_t)(srcTile.h + srcTile.y); srcTile.y = 0; }
    if (srcTile.x >= (int16_t)srcW || srcTile.y >= (int16_t)srcH) return;
    if ((int)srcTile.x + (int)srcTile.w > (int)srcW) srcTile.w = (int16_t)(srcW - srcTile.x);
    if ((int)srcTile.y + (int)srcTile.h > (int)srcH) srcTile.h = (int16_t)(srcH - srcTile.y);
    if (srcTile.w <= 0 || srcTile.h <= 0) return;

    const int visX0 = dst.x > clip.x0 ? dst.x : clip.x0;
    const int visY0 = dst.y > clip.y0 ? dst.y : clip.y0;
    const int visX1 = ((int)dst.x + (int)dst.w) < clip.x1 ? ((int)dst.x + (int)dst.w) : clip.x1;
    const int visY1 = ((int)dst.y + (int)dst.h) < clip.y1 ? ((int)dst.y + (int)dst.h) : clip.y1;
    if (visX0 >= visX1 || visY0 >= visY1) return;

    constexpr int kLineChunk = 280;
    uint16_t lineBuf[kLineChunk];
    const bool prevSwap = c.getSwapBytes();
    c.setSwapBytes(true);

    for (int py = visY0; py < visY1; ++py) {
        const uint32_t relY = (uint32_t)(py - dst.y);
        uint32_t sy = (uint32_t)srcTile.y + (relY * (uint32_t)srcTile.h) / (uint32_t)dst.h;
        if (sy >= srcH) sy = srcH - 1u;
        const uint8_t* rowPtr = src + (size_t)sy * (size_t)srcW * 2u;

        for (int chunkX = visX0; chunkX < visX1; chunkX += kLineChunk) {
            const int chunkW = (visX1 - chunkX) < kLineChunk ? (visX1 - chunkX) : kLineChunk;
            for (int i = 0; i < chunkW; ++i) {
                const uint32_t relX = (uint32_t)((chunkX + i) - dst.x);
                uint32_t sx = (uint32_t)srcTile.x + (relX * (uint32_t)srcTile.w) / (uint32_t)dst.w;
                if (sx >= srcW) sx = srcW - 1u;
                const uint8_t* p = rowPtr + (size_t)sx * 2u;
                lineBuf[i] = bigEndian
                    ? (uint16_t)((uint16_t(p[0]) << 8) | p[1])
                    : (uint16_t)(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
            }
            c.pushImage(chunkX, py, chunkW, 1, lineBuf);
        }
    }

    c.setSwapBytes(prevSwap);
}

static void renderImage(TFT_eSPI& c, const Node& n) {
    if (!n.imageData || n.imageBytes == 0 || n.rect.w <= 0 || n.rect.h <= 0) return;
    const ClipBox clip = clipForSurface(c, n);
    if (clip.empty()) return;

    if (n.imageFormat == ImageFormat::Rgb565 || n.imageFormat == ImageFormat::Rgb565Be) {
        if (n.imageWidth == 0 || n.imageHeight == 0) return;
        const size_t need = (size_t)n.imageWidth * (size_t)n.imageHeight * 2u;
        if (n.imageBytes < need) return;
        blitRgb565(c, n.imageData, n.imageWidth, n.imageHeight, n.imageTile, n.rect,
                   n.imageFormat == ImageFormat::Rgb565Be, clip);
        return;
    }

#ifdef ESP32
    if (n.imageFormat == ImageFormat::Jpeg) {
        jpeg_dec_config_t cfg{};
        cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        cfg.rotate = JPEG_ROTATE_0D;
        cfg.block_enable = false;
        jpeg_dec_handle_t dec = nullptr;
        if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK || !dec) return;

        jpeg_dec_io_t io{};
        jpeg_dec_header_info_t hdr{};
        io.inbuf = const_cast<uint8_t*>(n.imageData);
        io.inbuf_len = (int)n.imageBytes;
        int outLen = 0;
        constexpr int kMaxDecodedBytes = 512 * 1024;
        if (jpeg_dec_parse_header(dec, &io, &hdr) != JPEG_ERR_OK ||
            hdr.width == 0 || hdr.height == 0 ||
            hdr.width > 1024 || hdr.height > 1024 ||
            jpeg_dec_get_outbuf_len(dec, &outLen) != JPEG_ERR_OK ||
            outLen <= 0 || outLen > kMaxDecodedBytes) {
            jpeg_dec_close(dec);
            return;
        }

        auto* scratch = static_cast<uint8_t*>(
            heap_caps_aligned_calloc(16, 1, (size_t)outLen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!scratch) {
            jpeg_dec_close(dec);
            return;
        }
        io.outbuf = scratch;
        const bool ok = jpeg_dec_process(dec, &io) == JPEG_ERR_OK && io.out_size == outLen;
        jpeg_dec_close(dec);
        if (ok) {
            blitRgb565(c, scratch, hdr.width, hdr.height, n.imageTile, n.rect, false, clip);
        }
        heap_caps_free(scratch);
    }
#endif
}

struct WrappedLine {
    size_t bytes = 0;
    size_t next  = 0;
};

static WrappedLine wrapNextLine(const char* s, int maxWidth, TextFont font, uint8_t sizeOrPx) {
    if (!s || !*s || maxWidth <= 0) return {0, 0};
    if (font == TextFont::Smooth) {
        const int px = normalizeSmoothSize(sizeOrPx);
        const auto l = ui::proportional::line(s, maxWidth, px);
        return {l.bytes, l.next};
    }
    const uint8_t sz = sizeOrPx == 0 ? 1 : sizeOrPx;
    const auto l = ui::default_font::line(s, maxWidth, sz);
    if (l.next == 0 && *s) {
        uint16_t ch = 0;
        const size_t step = ui::default_font::character(s, ch);
        return {step, step};
    }
    return {l.bytes, l.next};
}

static void renderTextBlock(TFT_eSPI& c, const Node& n) {
    if (n.rect.w <= 0) return;
    const ClipBox baseClip = clipForSurface(c, n);
    if (baseClip.empty()) return;

    ClipBox clip = baseClip;
    if (n.rect.x > clip.x0) clip.x0 = n.rect.x;
    if ((int)n.rect.x + (int)n.rect.w < clip.x1) clip.x1 = (int)n.rect.x + (int)n.rect.w;
    if (n.rect.h > 0) {
        if (n.rect.y > clip.y0) clip.y0 = n.rect.y;
        if ((int)n.rect.y + (int)n.rect.h < clip.y1) clip.y1 = (int)n.rect.y + (int)n.rect.h;
    }
    if (clip.empty()) return;

    if (n.clearTextBg && n.rect.h > 0) {
        c.fillRect(clip.x0, clip.y0, clip.x1 - clip.x0, clip.y1 - clip.y0, n.bgColor);
    }

    const char* p = (n.longText && n.longText[0]) ? n.longText : n.text;
    if (!p || !*p) return;

    const uint8_t sizeOrPx = (n.textFont == TextFont::Smooth)
        ? normalizeSmoothSize(n.smoothPx)
        : (n.textSize == 0 ? 1 : n.textSize);
    const int pitch = n.linePitch > 0 ? (int)n.linePitch : (int)defaultLinePitch(n.textFont, sizeOrPx);
    const int lineH = (n.textFont == TextFont::Smooth)
        ? ui::proportional::height("Ag", sizeOrPx)
        : ui::default_font::height(sizeOrPx);

    int startY = n.rect.y;
    if (n.align == TextAlign::MiddleCenter && n.rect.h > 0) {
        const TextMetrics m = measureTextBlock(p, n.rect.w, n.textFont, sizeOrPx, (uint8_t)pitch);
        if (m.height < n.rect.h) startY = n.rect.y + (n.rect.h - m.height) / 2;
    }

    int lineY = startY;
    char lineBuf[128];
    while (*p) {
        const WrappedLine wl = wrapNextLine(p, n.rect.w, n.textFont, sizeOrPx);
        if (wl.next == 0) break;
        const size_t copyLen = wl.bytes < (sizeof(lineBuf) - 1) ? wl.bytes : (sizeof(lineBuf) - 1);
        memcpy(lineBuf, p, copyLen);
        lineBuf[copyLen] = '\0';

        if (lineY >= clip.y1) break;
        if (lineY + lineH > clip.y0 && copyLen > 0) {
            if (n.textFont == TextFont::Smooth) {
                const int w = ui::proportional::width(lineBuf, sizeOrPx);
                int x = n.rect.x;
                if (n.align == TextAlign::TopCenter || n.align == TextAlign::MiddleCenter) {
                    x = n.rect.x + (n.rect.w - w) / 2;
                }
                const int baseline = lineY - ui::proportional::top("Ag", sizeOrPx);
                drawSmoothLineClipped(c, lineBuf, x, baseline, sizeOrPx, n.fgColor, n.bgColor, clip);
            } else if (lineY >= clip.y0 && lineY + lineH <= clip.y1) {
                c.setTextFont(n.font);
                c.setTextSize(sizeOrPx);
                c.setTextColor(n.fgColor, n.bgColor);
                const uint8_t datum = (n.align == TextAlign::TopCenter || n.align == TextAlign::MiddleCenter)
                    ? TC_DATUM : TL_DATUM;
                safe_area::drawLabel(c, lineBuf, {n.rect.x, (int16_t)lineY, n.rect.w, (int16_t)lineH}, datum, n.font);
                c.setTextDatum(TL_DATUM);
            }
        }
        p += wl.next;
        lineY += pitch;
    }
}

}  // namespace

void Scene::clear() {
    count_ = 0;
    polyPointCount_ = 0;
    textArenaUsed_ = 0;
    overflowed_ = false;
}

Scene::~Scene() {
    releaseStorage();
}

void Scene::releaseStorage() {
#ifdef ESP32
    if (nodes_)      { heap_caps_free(nodes_);      nodes_ = nullptr; }
    if (polyPoints_) { heap_caps_free(polyPoints_); polyPoints_ = nullptr; }
    if (textArena_)  { heap_caps_free(textArena_);  textArena_ = nullptr; }
#else
    if (nodes_)      { free(nodes_);      nodes_ = nullptr; }
    if (polyPoints_) { free(polyPoints_); polyPoints_ = nullptr; }
    if (textArena_)  { free(textArena_);  textArena_ = nullptr; }
#endif
    count_ = 0;
    polyPointCount_ = 0;
    textArenaUsed_ = 0;
    overflowed_ = false;
}

Scene::Scene(const Scene& other) {
    *this = other;
}

Scene& Scene::operator=(const Scene& other) {
    if (this == &other) return *this;
    clear();
    overflowed_ = other.overflowed_;
    if (other.count_ > 0 && other.nodes_) {
        if (!ensureNodes()) { overflowed_ = true; return *this; }
        memcpy(nodes_, other.nodes_, sizeof(Node) * other.count_);
        count_ = other.count_;
    }
    if (other.polyPointCount_ > 0 && other.polyPoints_) {
        if (ensurePolyPoints()) {
            memcpy(polyPoints_, other.polyPoints_, sizeof(Point) * other.polyPointCount_);
            polyPointCount_ = other.polyPointCount_;
            for (uint8_t i = 0; i < count_; ++i) {
                if (nodes_[i].polyPoints >= other.polyPoints_ &&
                    nodes_[i].polyPoints < other.polyPoints_ + other.polyPointCount_) {
                    nodes_[i].polyPoints = polyPoints_ + (nodes_[i].polyPoints - other.polyPoints_);
                }
            }
        }
    }
    if (other.textArenaUsed_ > 0 && other.textArena_) {
        if (ensureTextArena()) {
            memcpy(textArena_, other.textArena_, other.textArenaUsed_);
            textArenaUsed_ = other.textArenaUsed_;
            for (uint8_t i = 0; i < count_; ++i) {
                if (nodes_[i].longText >= other.textArena_ &&
                    nodes_[i].longText < other.textArena_ + other.textArenaUsed_) {
                    nodes_[i].longText = textArena_ + (nodes_[i].longText - other.textArena_);
                }
            }
        }
    }
    return *this;
}

Scene::Scene(Scene&& other) noexcept
    : nodes_(other.nodes_),
      polyPoints_(other.polyPoints_),
      textArena_(other.textArena_),
      polyPointCount_(other.polyPointCount_),
      textArenaUsed_(other.textArenaUsed_),
      count_(other.count_),
      overflowed_(other.overflowed_) {
    other.nodes_ = nullptr;
    other.polyPoints_ = nullptr;
    other.textArena_ = nullptr;
    other.polyPointCount_ = 0;
    other.textArenaUsed_ = 0;
    other.count_ = 0;
    other.overflowed_ = false;
}

Scene& Scene::operator=(Scene&& other) noexcept {
    if (this == &other) return *this;
    releaseStorage();
    nodes_ = other.nodes_;
    polyPoints_ = other.polyPoints_;
    textArena_ = other.textArena_;
    polyPointCount_ = other.polyPointCount_;
    textArenaUsed_ = other.textArenaUsed_;
    count_ = other.count_;
    overflowed_ = other.overflowed_;
    other.nodes_ = nullptr;
    other.polyPoints_ = nullptr;
    other.textArena_ = nullptr;
    other.polyPointCount_ = 0;
    other.textArenaUsed_ = 0;
    other.count_ = 0;
    other.overflowed_ = false;
    return *this;
}

bool Scene::ensureNodes() {
    if (nodes_) return true;
#ifdef ESP32
    void* mem = heap_caps_malloc_prefer(sizeof(Node) * kMaxNodes, 2,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!mem) return false;
    memset(mem, 0, sizeof(Node) * kMaxNodes);
    nodes_ = static_cast<Node*>(mem);
#else
    nodes_ = static_cast<Node*>(calloc(kMaxNodes, sizeof(Node)));
#endif
    return nodes_ != nullptr;
}

bool Scene::ensurePolyPoints() {
    if (polyPoints_) return true;
#ifdef ESP32
    void* mem = heap_caps_malloc_prefer(sizeof(Point) * kMaxPolylinePoints, 2,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!mem) return false;
    polyPoints_ = static_cast<Point*>(mem);
#else
    polyPoints_ = static_cast<Point*>(malloc(sizeof(Point) * kMaxPolylinePoints));
#endif
    return polyPoints_ != nullptr;
}

bool Scene::ensureTextArena() {
    if (textArena_) return true;
#ifdef ESP32
    void* mem = heap_caps_malloc_prefer(kMaxTextArenaBytes, 2,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!mem) return false;
    textArena_ = static_cast<char*>(mem);
#else
    textArena_ = static_cast<char*>(malloc(kMaxTextArenaBytes));
#endif
    return textArena_ != nullptr;
}

Node* Scene::addNode(const char* id, NodeKind kind, Rect rect, uint8_t z) {
    if (count_ >= kMaxNodes) { overflowed_ = true; return nullptr; }
    if (!ensureNodes()) { overflowed_ = true; return nullptr; }
    Node& node = nodes_[count_++];
    node = Node{};
    copyText(node.id, sizeof(node.id), id);
    node.kind = kind;
    node.rect = rect;
    node.z = z;
    return &node;
}

Node* Scene::addRect(const char* id, Rect rect, uint16_t fillColor, uint8_t radius, uint8_t z) {
    Node* node = addNode(id, NodeKind::Rect, rect, z);
    if (!node) return nullptr;
    node->fillColor = fillColor;
    node->radius = radius;
    return node;
}

Node* Scene::addLabel(const char* id, Rect rect, const char* text,
                      uint16_t fgColor, uint16_t bgColor,
                      uint8_t textSize, TextAlign align, uint8_t z) {
    Node* node = addNode(id, NodeKind::Label, rect, z);
    if (!node) return nullptr;
    node->fgColor = fgColor;
    node->bgColor = bgColor;
    node->textSize = textSize;
    node->align = align;
    node->clearTextBg = true;
    copyText(node->text, sizeof(node->text), text);
    return node;
}

Node* Scene::addSmoothLabel(const char* id, Rect rect, const char* text,
                            uint16_t fgColor, uint16_t bgColor,
                            uint8_t smoothPx, TextAlign align, uint8_t z) {
    Node* node = addLabel(id, rect, text, fgColor, bgColor, 1, align, z);
    if (!node) return nullptr;
    node->textFont = TextFont::Smooth;
    node->smoothPx = smoothPx ? smoothPx : 18;
    return node;
}

Node* Scene::addProgressBar(const char* id, Rect rect, uint32_t value, uint32_t max,
                            uint16_t trackColor, uint16_t fillColor,
                            uint8_t radius, uint8_t z) {
    Node* node = addNode(id, NodeKind::ProgressBar, rect, z);
    if (!node) return nullptr;
    node->value = value;
    node->max = max == 0 ? 1 : max;
    node->trackColor = trackColor;
    node->fillValueColor = fillColor;
    node->radius = radius;
    return node;
}

Node* Scene::addCircle(const char* id, int16_t cx, int16_t cy, int16_t radius,
                       uint16_t strokeColor, uint8_t strokeWidth,
                       uint16_t fillColor, bool filled, uint8_t z) {
    Node* node = addNode(id, NodeKind::Circle, {cx, cy, radius, radius}, z);
    if (!node) return nullptr;
    node->strokeColor = strokeColor;
    node->strokeWidth = strokeWidth;
    node->fillColor = fillColor;
    node->filled = filled;
    return node;
}

Node* Scene::addLine(const char* id, int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                     uint16_t color, uint8_t z) {
    Node* node = addNode(id, NodeKind::Line, {x0, y0, x1, y1}, z);
    if (!node) return nullptr;
    node->strokeColor = color;
    node->strokeWidth = 1;
    return node;
}

Node* Scene::addQrCode(const char* id, Rect rect, const char* payload,
                       uint8_t moduleSize, uint16_t fgColor, uint16_t bgColor,
                       uint8_t z) {
    Node* node = addNode(id, NodeKind::QrCode, rect, z);
    if (!node) return nullptr;
    copyText(node->text, sizeof(node->text), payload);
    node->value = moduleSize;
    node->fgColor = fgColor;
    node->bgColor = bgColor;
    return node;
}

Node* Scene::addTileGrid(const char* id, Rect rect, const uint16_t* tileColors,
                         uint8_t cols, uint8_t rows, uint8_t gap,
                         uint16_t emptyColor, bool fillEmpty, uint8_t z) {
    Node* node = addNode(id, NodeKind::TileGrid, rect, z);
    if (!node) return nullptr;
    node->tileColors = tileColors;
    node->tileCount = (uint16_t)cols * rows;
    node->tileCols = cols;
    node->tileRows = rows;
    node->tileGap = gap;
    node->emptyColor = emptyColor;
    node->trackColor = emptyColor;
    node->filled = fillEmpty;
    return node;
}

Node* Scene::addBitmap(const char* id, Rect rect, const uint8_t* pixels,
                       uint16_t sourceWidth, uint16_t sourceHeight,
                       uint16_t foreground, uint16_t background, uint8_t z, uint8_t bitsPerPixel) {
    if (!pixels || !sourceWidth || !sourceHeight || (bitsPerPixel != 1 && bitsPerPixel != 4)) return nullptr;
    Node* node = addNode(id, NodeKind::Bitmap, rect, z);
    if (!node) return nullptr;
    node->bitmap = pixels;
    node->bitmapWidth = sourceWidth;
    node->bitmapHeight = sourceHeight;
    node->bitmapBpp = bitsPerPixel;
    node->fgColor = foreground;
    node->bgColor = background;
    return node;
}

Node* Scene::addPolyline(const char* id, const Point* points, uint16_t pointCount,
                         uint16_t color, uint8_t strokeWidth, uint8_t z) {
    if (!points || pointCount < 2) return nullptr;
    if (count_ >= kMaxNodes || pointCount > (uint16_t)(kMaxPolylinePoints - polyPointCount_)) {
        overflowed_ = true;
        return nullptr;
    }
    if (!ensureNodes() || !ensurePolyPoints()) {
        overflowed_ = true;
        return nullptr;
    }
    int16_t minX = points[0].x, maxX = points[0].x;
    int16_t minY = points[0].y, maxY = points[0].y;
    for (uint16_t i = 1; i < pointCount; ++i) {
        if (points[i].x < minX) minX = points[i].x;
        if (points[i].x > maxX) maxX = points[i].x;
        if (points[i].y < minY) minY = points[i].y;
        if (points[i].y > maxY) maxY = points[i].y;
    }
    const Rect bbox = {minX, minY, (int16_t)(maxX - minX + 1), (int16_t)(maxY - minY + 1)};
    Node* node = addNode(id, NodeKind::Polyline, bbox, z);
    if (!node) return nullptr;
    Point* dst = polyPoints_ + polyPointCount_;
    memcpy(dst, points, sizeof(Point) * pointCount);
    polyPointCount_ = (uint16_t)(polyPointCount_ + pointCount);
    node->polyPoints = dst;
    node->polyCount = pointCount;
    node->strokeColor = color;
    node->strokeWidth = strokeWidth == 0 ? 1 : (strokeWidth > 8 ? 8 : strokeWidth);
    return node;
}

Node* Scene::addImage(const char* id, Rect rect, const uint8_t* data, size_t byteLen,
                      uint16_t sourceWidth, uint16_t sourceHeight,
                      ImageFormat format, Rect sourceTile, uint8_t z) {
    if (!data || byteLen == 0 || rect.w <= 0 || rect.h <= 0) return nullptr;
    if (format == ImageFormat::Rgb565 || format == ImageFormat::Rgb565Be) {
        if (sourceWidth == 0 || sourceHeight == 0 || sourceWidth > 512 || sourceHeight > 512) return nullptr;
        const size_t need = (size_t)sourceWidth * (size_t)sourceHeight * 2u;
        if (byteLen < need) return nullptr;
        if (sourceTile.w > 0 && sourceTile.h > 0) {
            if (sourceTile.x < 0 || sourceTile.y < 0 ||
                (int)sourceTile.x + (int)sourceTile.w > (int)sourceWidth ||
                (int)sourceTile.y + (int)sourceTile.h > (int)sourceHeight) {
                return nullptr;
            }
        } else {
            sourceTile = {0, 0, (int16_t)sourceWidth, (int16_t)sourceHeight};
        }
    } else if (format == ImageFormat::Jpeg) {
        if (byteLen < 4 || byteLen > 256u * 1024u) return nullptr;
        if (data[0] != 0xFF || data[1] != 0xD8) return nullptr;
    } else {
        return nullptr;
    }

    Node* node = addNode(id, NodeKind::Image, rect, z);
    if (!node) return nullptr;
    node->imageData = data;
    node->imageBytes = (uint32_t)byteLen;
    node->imageWidth = sourceWidth;
    node->imageHeight = sourceHeight;
    node->imageTile = sourceTile;
    node->imageFormat = format;
    return node;
}

Node* Scene::addTextBlock(const char* id, Rect rect, const char* text,
                          uint16_t fgColor, uint16_t bgColor,
                          TextFont font, uint8_t sizeOrPx,
                          TextAlign align, uint8_t linePitch, uint8_t z) {
    if (rect.w <= 0) return nullptr;
    const char* src = text ? text : "";
    const size_t len = strlen(src);
    const bool needsArena = len >= sizeof(Node::text);
    if (needsArena) {
        if (count_ >= kMaxNodes || len + 1u > (size_t)(kMaxTextArenaBytes - textArenaUsed_)) {
            overflowed_ = true;
            return nullptr;
        }
        if (!ensureNodes() || !ensureTextArena()) {
            overflowed_ = true;
            return nullptr;
        }
    }
    Node* node = addNode(id, NodeKind::TextBlock, rect, z);
    if (!node) return nullptr;
    node->fgColor = fgColor;
    node->bgColor = bgColor;
    node->textFont = font;
    node->align = align;
    node->clearTextBg = true;
    node->linePitch = linePitch;
    if (font == TextFont::Smooth) {
        node->smoothPx = sizeOrPx ? sizeOrPx : 18;
        node->textSize = 1;
    } else {
        node->textSize = sizeOrPx ? sizeOrPx : 1;
    }
    copyText(node->text, sizeof(node->text), src);
    if (needsArena) {
        char* dst = textArena_ + textArenaUsed_;
        memcpy(dst, src, len + 1u);
        textArenaUsed_ = (uint16_t)(textArenaUsed_ + len + 1u);
        node->longText = dst;
    }
    return node;
}

void Scene::render(TFT_eSPI& surface) const { render(surface, 0, 0); }

void Scene::render(TFT_eSPI& surface, int16_t dx, int16_t dy) const {
    focused_label::contentPainted(surface);
    if (!nodes_ || count_ == 0) return;
    bool rendered[kMaxNodes] = {};
    for (uint8_t drawn = 0; drawn < count_; drawn++) {
        int best = -1;
        uint8_t bestZ = 255;
        Node node = {};
        const bool hasOv = overridesAllocated();
        for (uint8_t i = 0; i < count_; i++) {
            if (rendered[i]) continue;
            if (!hasOv) {
                if (!nodes_[i].visible) continue;
                if (best < 0 || nodes_[i].z < bestZ) {
                    best = i;
                    bestZ = nodes_[i].z;
                }
            } else {
                const Node candidate = nodeWithOverrides(nodes_[i]);
                if (!candidate.visible) continue;
                if (best < 0 || candidate.z < bestZ) {
                    best = i;
                    bestZ = candidate.z;
                    node = candidate;
                }
            }
        }
        if (best < 0) return;
        rendered[best] = true;
        if (!hasOv) node = nodes_[best];
        if (!node.visible) continue;
        // Shift into the target sub-region. rect holds (x,y,w,h) for most kinds;
        // for a Line, (w,h) is the second endpoint (x1,y1), so it moves too.
        if (dx || dy) {
            node.rect.x += dx;
            node.rect.y += dy;
            if (node.kind == NodeKind::Line) {
                node.rect.w += dx;
                node.rect.h += dy;
            }
            if (node.hasClip) {
                node.clipRect.x += dx;
                node.clipRect.y += dy;
            }
        }
        // A painted rectangle covering the entire content is the scene's base,
        // including runtime editor overrides. Small panels cannot recolor chrome.
        if (node.kind == NodeKind::Rect && node.filled && node.radius == 0 && !node.hasClip &&
            node.rect.x <= 0 && node.rect.y <= kSystemStatusBarH &&
            node.rect.x + node.rect.w >= surface.width() &&
            node.rect.y + node.rect.h >= surface.height()) {
            setSceneChromeBackground(node.fillColor, node.rect.y < kSystemStatusBarH);
        }
        // Background fills may extend behind the case. Foreground geometry is
        // laid out inside the measured curve before rasterization, including
        // direct-panel scene renders and Lua scenes rendered with dx/dy.
        const bool background = node.kind == NodeKind::Rect && node.strokeWidth == 0 &&
            node.rect.x <= 0 && node.rect.w >= surface.width();
        if (safe_area::applies(surface) && !background && !node.hasClip &&
            node.kind != NodeKind::Label &&
            node.kind != NodeKind::QrCode &&
            node.kind != NodeKind::Polyline &&
            node.kind != NodeKind::Image &&
            node.kind != NodeKind::TextBlock) {
            safe_area::Box box{node.rect.x,node.rect.y,node.rect.w,node.rect.h};
            if (node.kind == NodeKind::Circle) {
                box = {node.rect.x-node.rect.w,node.rect.y-node.rect.w,2*node.rect.w+1,2*node.rect.w+1};
            } else if (node.kind == NodeKind::Line) {
                box = {min(node.rect.x,node.rect.w),min(node.rect.y,node.rect.h),
                       abs(node.rect.w-node.rect.x)+1,abs(node.rect.h-node.rect.y)+1};
            }
            const auto fitted = safe_area::fitBox(box);
            if (node.kind == NodeKind::Circle) {
                const int r = (min(fitted.w,fitted.h)-1)/2;
                node.rect = {(int16_t)(fitted.x+r),(int16_t)(fitted.y+r),(int16_t)r,(int16_t)r};
            } else if (node.kind == NodeKind::Line) {
                const bool right = node.rect.w >= node.rect.x, down = node.rect.h >= node.rect.y;
                node.rect = {(int16_t)(fitted.x+(right?0:fitted.w-1)),
                             (int16_t)(fitted.y+(down?0:fitted.h-1)),
                             (int16_t)(fitted.x+(right?fitted.w-1:0)),
                             (int16_t)(fitted.y+(down?fitted.h-1:0))};
            } else {
                node.rect = {(int16_t)fitted.x,(int16_t)fitted.y,(int16_t)fitted.w,(int16_t)fitted.h};
                node.radius = min(int(node.radius),min(fitted.w,fitted.h)/2);
            }
        }
        switch (node.kind) {
            case NodeKind::Rect:        renderRect(surface, node); break;
            case NodeKind::Label:       renderLabel(surface, node); break;
            case NodeKind::ProgressBar: renderProgressBar(surface, node); break;
            case NodeKind::Circle:      renderCircle(surface, node); break;
            case NodeKind::Line:        renderLine(surface, node); break;
            case NodeKind::QrCode:      renderQrCode(surface, node); break;
            case NodeKind::TileGrid:    renderTileGrid(surface, node); break;
            case NodeKind::Bitmap:      renderBitmap(surface, node); break;
            case NodeKind::Polyline:    renderPolyline(surface, node, dx, dy); break;
            case NodeKind::Image:       renderImage(surface, node); break;
            case NodeKind::TextBlock:   renderTextBlock(surface, node); break;
        }
    }
}

Node* Scene::find(const char* id) {
    if (!id || !nodes_) return nullptr;
    for (uint8_t i = 0; i < count_; i++) {
        if (strcmp(nodes_[i].id, id) == 0) return &nodes_[i];
    }
    return nullptr;
}

const Node* Scene::find(const char* id) const {
    if (!id || !nodes_) return nullptr;
    for (uint8_t i = 0; i < count_; i++) {
        if (strcmp(nodes_[i].id, id) == 0) return &nodes_[i];
    }
    return nullptr;
}

bool isSupportedSmoothSize(int px) {
    switch (px) {
        case 12: case 14: case 16: case 18: case 20:
        case 24: case 28: case 44: case 60:
            return true;
        default:
            return false;
    }
}

uint8_t normalizeSmoothSize(int px) {
    if (px <= 0) return 18;
    if (px <= 13) return 12;
    if (px <= 15) return 14;
    if (px <= 17) return 16;
    if (px <= 19) return 18;
    if (px <= 22) return 20;
    if (px <= 26) return 24;
    if (px <= 36) return 28;
    if (px <= 52) return 44;
    return 60;
}

uint8_t defaultLinePitch(TextFont font, uint8_t sizeOrPx) {
    if (font == TextFont::Smooth) {
        const int px = normalizeSmoothSize(sizeOrPx);
        return (uint8_t)(px + layout::space(1));
    }
    const uint8_t sz = sizeOrPx == 0 ? 1 : sizeOrPx;
    return (uint8_t)(ui::default_font::height(sz) + layout::space(1));
}

TextMetrics measureText(const char* text, TextFont font, uint8_t sizeOrPx) {
    const uint8_t pitch = defaultLinePitch(font, sizeOrPx);
    if (!text || !text[0]) return {0, 0, 0, pitch};
    if (font == TextFont::Smooth) {
        const int px = normalizeSmoothSize(sizeOrPx);
        const int w = ui::proportional::width(text, px);
        const int h = ui::proportional::height("Ag", px);
        return {(int16_t)w, (int16_t)(h > 0 ? h : px), 1, pitch};
    }
    const uint8_t sz = sizeOrPx == 0 ? 1 : sizeOrPx;
    return {(int16_t)ui::default_font::width(text, sz),
            (int16_t)ui::default_font::height(sz), 1, pitch};
}

TextMetrics measureTextBlock(const char* text, int16_t maxWidth,
                             TextFont font, uint8_t sizeOrPx,
                             uint8_t linePitch, uint16_t maxLines) {
    const uint8_t pitch = linePitch > 0 ? linePitch : defaultLinePitch(font, sizeOrPx);
    if (!text || !text[0] || maxWidth <= 0) return {0, 0, 0, pitch};

    const uint8_t sz = (font == TextFont::Smooth)
        ? normalizeSmoothSize(sizeOrPx)
        : (sizeOrPx == 0 ? 1 : sizeOrPx);
    const int lineH = (font == TextFont::Smooth)
        ? ui::proportional::height("Ag", sz)
        : ui::default_font::height(sz);

    const char* p = text;
    int maxLineW = 0;
    uint16_t lines = 0;
    char lineBuf[128];
    while (*p) {
        if (maxLines > 0 && lines >= maxLines) break;
        const WrappedLine wl = wrapNextLine(p, maxWidth, font, sz);
        if (wl.next == 0) break;
        const size_t copyLen = wl.bytes < (sizeof(lineBuf) - 1) ? wl.bytes : (sizeof(lineBuf) - 1);
        memcpy(lineBuf, p, copyLen);
        lineBuf[copyLen] = '\0';
        const int w = (font == TextFont::Smooth)
            ? ui::proportional::width(lineBuf, sz)
            : ui::default_font::width(lineBuf, sz);
        if (w > maxLineW) maxLineW = w;
        ++lines;
        p += wl.next;
    }
    if (lines == 0) return {0, 0, 0, pitch};
    const int totalH = (int)(lines - 1u) * (int)pitch + (lineH > 0 ? lineH : (int)pitch);
    return {(int16_t)maxLineW, (int16_t)totalH, lines, pitch};
}

uint8_t editableProperties(Node& node, EditableProperty* out, uint8_t maxProps) {
    if (!out || maxProps == 0) return 0;
    uint8_t n = 0;
    auto add = [&](const char* name, EditableType type, void* value, int32_t minValue, int32_t maxValue) {
        if (n >= maxProps) return;
        EditableProperty prop;
        prop.nodeId = node.id;
        prop.name = name;
        prop.type = type;
        prop.value = value;
        prop.minValue = minValue;
        prop.maxValue = maxValue;
        out[n++] = prop;
    };

    add("visible", EditableType::Bool, &node.visible, 0, 1);
    add("x", EditableType::Int, &node.rect.x, -320, 320);
    add("y", EditableType::Int, &node.rect.y, -320, 320);
    add("w", EditableType::Int, &node.rect.w, 0, 320);
    add("h", EditableType::Int, &node.rect.h, 0, 320);
    add("z", EditableType::UInt, &node.z, 0, 255);

    switch (node.kind) {
        case NodeKind::Rect:
            add("fillColor", EditableType::Color, &node.fillColor, 0, 0xFFFF);
            add("strokeColor", EditableType::Color, &node.strokeColor, 0, 0xFFFF);
            add("strokeWidth", EditableType::UInt, &node.strokeWidth, 0, 8);
            add("radius", EditableType::UInt, &node.radius, 0, 16);
            break;
        case NodeKind::Label:
            add("text", EditableType::Text, node.text, 0, (int32_t)sizeof(node.text) - 1);
            add("fgColor", EditableType::Color, &node.fgColor, 0, 0xFFFF);
            add("bgColor", EditableType::Color, &node.bgColor, 0, 0xFFFF);
            add("textSize", EditableType::UInt, &node.textSize, 1, 6);
            break;
        case NodeKind::ProgressBar:
            add("value", EditableType::UInt, &node.value, 0, (int32_t)node.max);
            add("max", EditableType::UInt, &node.max, 1, 1000000);
            add("trackColor", EditableType::Color, &node.trackColor, 0, 0xFFFF);
            add("fillColor", EditableType::Color, &node.fillValueColor, 0, 0xFFFF);
            add("radius", EditableType::UInt, &node.radius, 0, 16);
            break;
        case NodeKind::Circle:
            add("filled", EditableType::Bool, &node.filled, 0, 1);
            add("fillColor", EditableType::Color, &node.fillColor, 0, 0xFFFF);
            add("strokeColor", EditableType::Color, &node.strokeColor, 0, 0xFFFF);
            add("strokeWidth", EditableType::UInt, &node.strokeWidth, 0, 8);
            break;
        case NodeKind::Line:
            add("strokeColor", EditableType::Color, &node.strokeColor, 0, 0xFFFF);
            break;
        case NodeKind::QrCode:
            add("text", EditableType::Text, node.text, 0, (int32_t)sizeof(node.text) - 1);
            add("moduleSize", EditableType::UInt, &node.value, 1, 8);
            add("fgColor", EditableType::Color, &node.fgColor, 0, 0xFFFF);
            add("bgColor", EditableType::Color, &node.bgColor, 0, 0xFFFF);
            break;
        case NodeKind::TileGrid:
            add("tileGap", EditableType::UInt, &node.tileGap, 0, 16);
            add("emptyColor", EditableType::Color, &node.emptyColor, 0, 0xFFFF);
            add("fillEmpty", EditableType::Bool, &node.filled, 0, 1);
            break;
        case NodeKind::Bitmap:
            add("fgColor", EditableType::Color, &node.fgColor, 0, 0xFFFF);
            add("bgColor", EditableType::Color, &node.bgColor, 0, 0xFFFF);
            break;
        case NodeKind::Polyline:
            add("strokeColor", EditableType::Color, &node.strokeColor, 0, 0xFFFF);
            add("strokeWidth", EditableType::UInt, &node.strokeWidth, 1, 8);
            break;
        case NodeKind::Image:
            break;
        case NodeKind::TextBlock:
            add("text", EditableType::Text, node.text, 0, (int32_t)sizeof(node.text) - 1);
            add("fgColor", EditableType::Color, &node.fgColor, 0, 0xFFFF);
            add("bgColor", EditableType::Color, &node.bgColor, 0, 0xFFFF);
            add("textSize", EditableType::UInt, &node.textSize, 1, 6);
            break;
    }
    return n;
}

Scene& scratchScene() {
    static Scene scene;
    if (!s_currentScene) s_currentScene = &scene;
    return scene;
}

void setCurrentScene(Scene* scene) {
    s_currentScene = scene ? scene : &scratchScene();
}

Scene& currentScene() {
    return s_currentScene ? *s_currentScene : scratchScene();
}

void renderCurrentScene(TFT_eSPI& surface) {
    currentScene().render(surface);
}

void dumpCurrentScene(Print& out) {
    const Scene& scene = currentScene();
    out.printf("[scene] nodes=%u overrides=%u\n", scene.count(), overrideCount());
    if (scene.overflowed()) out.printf("[scene] overflow=1 capacity=%u\n", Scene::kMaxNodes);
    for (uint8_t i = 0; i < scene.count(); i++) {
        const Node node = nodeWithOverrides(scene.nodes()[i]);
        out.printf("[scene] %02u id=%s kind=%s rect=%d,%d,%d,%d z=%u vis=%u",
                   i, node.id, kindName(node.kind), node.rect.x, node.rect.y,
                   node.rect.w, node.rect.h, node.z, node.visible ? 1 : 0);
        switch (node.kind) {
            case NodeKind::Rect:
                out.printf(" fill=0x%04X stroke=0x%04X sw=%u r=%u\n",
                           node.fillColor, node.strokeColor, node.strokeWidth, node.radius);
                if(node.frameStyle!=FrameStyle::Plain) out.printf("[scene-frame] id=%s style=%s\n",node.id,node.frameStyle==FrameStyle::Speech?"speech":"dialogue");
                break;
            case NodeKind::Label:
                out.printf(" text=\"%s\" fg=0x%04X bg=0x%04X size=%u\n",
                           node.text, node.fgColor, node.bgColor, node.textSize);
                break;
            case NodeKind::ProgressBar:
                out.printf(" value=%lu max=%lu track=0x%04X fill=0x%04X r=%u\n",
                           (unsigned long)node.value, (unsigned long)node.max,
                           node.trackColor, node.fillValueColor, node.radius);
                break;
            case NodeKind::Circle:
                out.printf(" fill=0x%04X stroke=0x%04X sw=%u filled=%u\n",
                           node.fillColor, node.strokeColor, node.strokeWidth, node.filled ? 1 : 0);
                break;
            case NodeKind::Line:
                out.printf(" stroke=0x%04X\n", node.strokeColor);
                break;
            case NodeKind::QrCode:
                out.printf(" module=%lu fg=0x%04X bg=0x%04X text=\"%s\"\n",
                           (unsigned long)node.value, node.fgColor, node.bgColor, node.text);
                break;
            case NodeKind::TileGrid:
                out.printf(" cols=%u rows=%u gap=%u empty=0x%04X skip=0x%04X fillEmpty=%u tiles=%u\n",
                           node.tileCols, node.tileRows, node.tileGap, node.emptyColor,
                           node.trackColor, node.filled ? 1 : 0, node.tileCount);
                break;
            case NodeKind::Bitmap:
                out.printf(" source=%u,%u bpp=%u fg=0x%04X bg=0x%04X data=",
                           node.bitmapWidth, node.bitmapHeight, node.bitmapBpp, node.fgColor, node.bgColor);
                if (node.bitmap) {
                    const uint32_t bytes = ((node.bitmapWidth * node.bitmapBpp + 7u) / 8u) * node.bitmapHeight;
                    const char hex[] = "0123456789abcdef";
                    char chunk[65];
                    for (uint32_t offset = 0; offset < bytes; offset += 32) {
                        const uint32_t count = bytes - offset < 32 ? bytes - offset : 32;
                        for (uint32_t j = 0; j < count; ++j) {
                            const uint8_t value = pgm_read_byte(node.bitmap + offset + j);
                            chunk[j * 2] = hex[value >> 4];
                            chunk[j * 2 + 1] = hex[value & 15];
                        }
                        chunk[count * 2] = 0;
                        out.print(chunk);
                    }
                }
                out.println();
                break;
            case NodeKind::Polyline:
                out.printf(" stroke=0x%04X sw=%u points=%u\n",
                           node.strokeColor, node.strokeWidth, (unsigned)node.polyCount);
                break;
            case NodeKind::Image:
                out.printf(" fmt=%u source=%u,%u bytes=%lu tile=%d,%d,%d,%d\n",
                           (unsigned)node.imageFormat, node.imageWidth, node.imageHeight,
                           (unsigned long)node.imageBytes,
                           node.imageTile.x, node.imageTile.y, node.imageTile.w, node.imageTile.h);
                break;
            case NodeKind::TextBlock:
                out.printf(" font=%s size=%u pitch=%u fg=0x%04X bg=0x%04X text=\"%s\"\n",
                           node.textFont == TextFont::Smooth ? "smooth" : "default",
                           node.textFont == TextFont::Smooth ? node.smoothPx : node.textSize,
                           node.linePitch, node.fgColor, node.bgColor, node.text);
                break;
        }
    }
}

bool setOverrideFromText(const char* nodeId, const char* property, const char* value) {
    if (!nodeId || !nodeId[0] || !property || !property[0] || !value) return false;

    if(!ensureOverrides())return false;
    int freeIdx = -1;
    for (uint8_t i = 0; i < kMaxOverrides; i++) {
        RuntimeOverride& ov = s_overrides[i];
        if (ov.active && strcmp(ov.nodeId, nodeId) == 0 && strcmp(ov.property, property) == 0) {
            copyText(ov.value, sizeof(ov.value), value);
            return true;
        }
        if (!ov.active && freeIdx < 0) freeIdx = i;
    }
    if (freeIdx < 0) return false;

    RuntimeOverride& ov = s_overrides[freeIdx];
    ov.active = true;
    copyText(ov.nodeId, sizeof(ov.nodeId), nodeId);
    copyText(ov.property, sizeof(ov.property), property);
    copyText(ov.value, sizeof(ov.value), value);
    return true;
}

bool clearOverride(const char* nodeId, const char* property) {
    if (!s_overrides || !nodeId || !property) return false;
    for (uint8_t i = 0; i < kMaxOverrides; i++) {
        RuntimeOverride& ov = s_overrides[i];
        if (ov.active && strcmp(ov.nodeId, nodeId) == 0 && strcmp(ov.property, property) == 0) {
            ov.active = false;
            return true;
        }
    }
    return false;
}

void clearOverrides() {
    if(!s_overrides)return;
    for (uint8_t i = 0; i < kMaxOverrides; i++) s_overrides[i].active = false;
}

uint8_t overrideCount() {
    if(!s_overrides)return 0;
    uint8_t n = 0;
    for (uint8_t i = 0; i < kMaxOverrides; i++) {
        if (s_overrides[i].active) n++;
    }
    return n;
}

Builder::Builder(Scene& scene, int16_t width, int16_t height)
    : scene_(scene), width_(width), height_(height), curY_(kSystemStatusBarH) {}

void Builder::clearContent(uint16_t color) {
    scene_.addRect("content.bg", {0, kSystemStatusBarH, width_, (int16_t)(height_ - kSystemStatusBarH)}, color, 0, 0);
    curY_ = kSystemStatusBarH;
}

void Builder::panelHeader(const char* text) {
    panelHeader("header.title", text);
}

void Builder::panelHeader(const char* id, const char* text) {
    scene_.addLabel(id, {14, (int16_t)(curY_ + 6), (int16_t)(width_ - 28), 20},
                    text, kUiFg, kUiBg, 2, TextAlign::TopLeft, 2);
    curY_ += 30;
}

void Builder::statusLine(const char* id, const char* text, uint16_t color) {
    scene_.addLabel(id, {10, (int16_t)(curY_ + 3), (int16_t)(width_ - 20), layout::kStatusLineH},
                    text, color, kUiBg, 1, TextAlign::TopLeft, 1);
    curY_ += layout::kStatusLineH;
}

void Builder::bigNumber(const char* id, uint32_t value, const char* caption) {
    char valueText[16];
    snprintf(valueText, sizeof(valueText), "%lu", (unsigned long)value);
    bigNumber(id, valueText, caption);
}

void Builder::bigNumber(const char* id, const char* valueText, const char* caption) {
    const int16_t numY = curY_ + layout::kBigNumberH / 2 - ((caption && caption[0]) ? 10 : 0);

    char valueId[48];
    char captionId[48];
    snprintf(valueId, sizeof(valueId), "%s.value", id ? id : "big");
    snprintf(captionId, sizeof(captionId), "%s.caption", id ? id : "big");

    const uint8_t valueSize = valueText && strlen(valueText) > 3 ? 4 : 6;
    scene_.addLabel(valueId, {0, (int16_t)(numY - 24), width_, 48},
                    valueText ? valueText : "", kUiFg, kUiBg, valueSize,
                    TextAlign::MiddleCenter, 1);
    if (caption && caption[0]) {
        scene_.addLabel(captionId, {0, (int16_t)(numY + 32), width_, 12},
                        caption, kUiMuted, kUiBg, 1, TextAlign::TopCenter, 1);
    }
    curY_ += layout::kBigNumberH;
}

void Builder::clockDisplay(const char* id, int hour, int minute, bool highlightHour, bool highlightMinute) {
    const auto clock = layout::clockLayout(curY_ + 8,
        width_ == safe_area::kWidth && height_ == safe_area::kHeight);
    if (!clock.placed) { curY_ += layout::kClockH; return; }
    char hourText[8];
    char minuteText[8];
    char hourId[48];
    char colonId[48];
    char minuteId[48];

    snprintf(hourText, sizeof(hourText), "%02d", hour);
    snprintf(minuteText, sizeof(minuteText), "%02d", minute);
    snprintf(hourId, sizeof(hourId), "%s.hour", id ? id : "clock");
    snprintf(colonId, sizeof(colonId), "%s.colon", id ? id : "clock");
    snprintf(minuteId, sizeof(minuteId), "%s.minute", id ? id : "clock");

    const char* ids[] = {hourId, colonId, minuteId};
    const char* texts[] = {hourText, ":", minuteText};
    const uint16_t colors[] = {highlightHour ? kUiFg : kUiMuted, kUiMuted,
                               highlightMinute ? kUiFg : kUiMuted};
    for (unsigned i = 0; i < 3; ++i) {
        const auto& b = clock.parts[i];
        scene_.addLabel(ids[i], {(int16_t)b.x, (int16_t)b.y, (int16_t)b.w, (int16_t)b.h},
                        texts[i], colors[i], kUiBg, 4, TextAlign::TopLeft, 1);
    }
    curY_ += layout::kClockH;
}

void Builder::onOffRow(const char* id, const char* label, bool on, bool selected) {
    const auto row = layout::toggleRowLayout(width_, curY_,
        width_ == safe_area::kWidth && height_ == safe_area::kHeight);
    char text[40];
    snprintf(text, sizeof(text), "%s %s", label ? label : "", on ? "ON" : "off");
    const uint16_t bg = selected ? kUiSelBg : kUiBg;
    const uint16_t fg = selected ? kUiSelFg : (on ? kUiFg : kUiMuted);
    char bgId[48];
    char textId[48];
    snprintf(bgId, sizeof(bgId), "%s.bg", id ? id : "onoff");
    snprintf(textId, sizeof(textId), "%s.label", id ? id : "onoff");
    const auto& b = row.background;
    const auto& t = row.label;
    scene_.addRect(bgId, {(int16_t)b.x, (int16_t)b.y, (int16_t)b.w, (int16_t)b.h}, bg, 0, 1);
    scene_.addLabel(textId, {(int16_t)t.x, (int16_t)t.y, (int16_t)t.w, (int16_t)t.h},
                    text, fg, bg, 2, TextAlign::TopLeft, 2);
    curY_ += layout::kOnOffRowH;
}

void Builder::settingRow(const char* id, const char* label, const char* value, bool selected,
                         RowStyle style) {
    const bool compact = style == RowStyle::Compact;
    const bool stacked = style == RowStyle::Stacked;
    const uint16_t bg = selected ? kUiSelBg : kUiBg;
    const uint16_t fg = selected ? kUiSelFg : kUiFg;
    const int16_t textH = compact ? 14 : default_font::height(2);
    const int16_t textY = curY_ + (compact ? 8 : stacked ? 2 : (layout::kRowH-textH)/2);
    const int16_t rowH = stacked ? layout::space(12) : layout::kRowH;
    const uint8_t textSize = compact ? 1 : 2;
    char nodeId[48];
    const char* prefix = id ? id : "setting";
    snprintf(nodeId, sizeof(nodeId), "%s.bg", prefix);
    scene_.addRect(nodeId, {8, curY_, (int16_t)(width_ - 16), (int16_t)(rowH - (stacked ? 1 : 2))}, bg, 0, 1);
    snprintf(nodeId, sizeof(nodeId), "%s.label", prefix);
    scene_.addLabel(nodeId, {14, textY, (int16_t)(value && !stacked ? (compact ? 82 : 90) : width_ - 28), textH},
                    label, fg, bg, textSize, TextAlign::TopLeft, 2);
    if (value) {
        snprintf(nodeId, sizeof(nodeId), "%s.value", prefix);
        scene_.addLabel(nodeId, {(int16_t)(stacked ? 14 : compact ? 104 : 116),
                        (int16_t)(textY+(stacked ? layout::space(6) : 0)),
                        (int16_t)(width_ - (stacked ? 28 : compact ? 118 : 136)), textH},
                        value, fg, bg, textSize, TextAlign::TopLeft, 2);
    }
    curY_ += rowH;
}

void Builder::emptyState(const char* id, const char* first, const char* second) {
    char firstId[48];
    char secondId[48];
    snprintf(firstId, sizeof(firstId), "%s.0", id ? id : "empty");
    snprintf(secondId, sizeof(secondId), "%s.1", id ? id : "empty");
    scene_.addLabel(firstId, {14, (int16_t)(curY_ + 4), (int16_t)(width_ - 28), layout::kLabelH},
                    first, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 1);
    curY_ += layout::kLabelH;
    if (second && second[0]) {
        scene_.addLabel(secondId, {14, (int16_t)(curY_ + 4), (int16_t)(width_ - 28), layout::kLabelH},
                        second, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 1);
        curY_ += layout::kLabelH;
    }
}

void Builder::labelCenterMuted(const char* id, const char* text) {
    scene_.addLabel(id, {0, (int16_t)(curY_ + 3), width_, layout::kLabelH},
                    text, kUiMuted, kUiBg, 1, TextAlign::TopCenter, 1);
    curY_ += layout::kLabelH;
}

void Builder::progressBar(const char* id, uint32_t value, uint32_t max) {
    const int16_t barW = width_ - 48;
    scene_.addProgressBar(id, {24, curY_, barW, layout::kProgressH},
                          value, max, kProgressTrack, kProgressFill, 3, 1);
    curY_ += layout::kProgressPadH;
}

void Builder::footer(const char* id, const char* text) {
    const int16_t y = height_ - layout::kFooter1H;
    scene_.addRect("footer.bg", {0, y, width_, layout::kFooter1H}, kUiBg, 0, 1);
    scene_.addLabel(id, {8, (int16_t)(y + 5), (int16_t)(width_ - 16), layout::kFooter1H},
                    text, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 2);
}

void Builder::footerHints(const char* id, const char* first, const char* second) {
    const int16_t y = height_ - layout::kFooter2H;
    scene_.addRect("footer.bg", {0, y, width_, layout::kFooter2H}, kUiBg, 0, 1);
    char firstId[48];
    char secondId[48];
    snprintf(firstId, sizeof(firstId), "%s.0", id ? id : "footer");
    snprintf(secondId, sizeof(secondId), "%s.1", id ? id : "footer");
    scene_.addLabel(firstId, {12, (int16_t)(y + 2), (int16_t)(width_ - 24), 12},
                    first, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 2);
    scene_.addLabel(secondId, {12, (int16_t)(y + 14), (int16_t)(width_ - 24), 12},
                    second, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 2);
}

void Builder::footerHints3(const char* id, const char* first, const char* second, const char* third) {
    const int16_t y = height_ - layout::kFooter3H;
    scene_.addRect("footer.bg", {0, y, width_, layout::kFooter3H}, kUiBg, 0, 1);
    char firstId[48];
    char secondId[48];
    char thirdId[48];
    snprintf(firstId, sizeof(firstId), "%s.0", id ? id : "footer");
    snprintf(secondId, sizeof(secondId), "%s.1", id ? id : "footer");
    snprintf(thirdId, sizeof(thirdId), "%s.2", id ? id : "footer");
    scene_.addLabel(firstId, {12, (int16_t)(y + 2), (int16_t)(width_ - 24), 12},
                    first, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 2);
    scene_.addLabel(secondId, {12, (int16_t)(y + 14), (int16_t)(width_ - 24), 12},
                    second, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 2);
    scene_.addLabel(thirdId, {12, (int16_t)(y + 26), (int16_t)(width_ - 24), 12},
                    third, kUiMuted, kUiBg, 1, TextAlign::TopLeft, 2);
}

void Builder::spacer(int16_t pixels) {
    curY_ += pixels;
}

}  // namespace scene
}  // namespace ui
