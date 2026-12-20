#pragma once

/**
 * @file scene_layout.h
 * @brief Composable VStack and Scroll layout containers over ui::scene::Scene.
 *
 * Adheres to the shared 4 px spacing scale (ui::layout::space) and the
 * existing Scene clipping/invalidation contracts. Zero heap allocations;
 * containers are lightweight value helpers on the UI stack.
 */

#include <stdint.h>
#include <stdio.h>

#include "ui/layout_metrics.h"
#include "ui/scene.h"

namespace ui {
namespace scene {

struct Insets {
    int16_t left;
    int16_t top;
    int16_t right;
    int16_t bottom;

    static constexpr Insets none() { return {0, 0, 0, 0}; }
    static constexpr Insets all(int16_t px) { return {px, px, px, px}; }
    static constexpr Insets symmetric(int16_t h, int16_t v) { return {h, v, h, v}; }
    static constexpr Insets spaceAll(int units) {
        return {(int16_t)layout::space(units), (int16_t)layout::space(units),
                (int16_t)layout::space(units), (int16_t)layout::space(units)};
    }
    static constexpr Insets spaceSymmetric(int hUnits, int vUnits) {
        return {(int16_t)layout::space(hUnits), (int16_t)layout::space(vUnits),
                (int16_t)layout::space(hUnits), (int16_t)layout::space(vUnits)};
    }
};

inline bool isEmptyRect(Rect r) {
    return r.w <= 0 || r.h <= 0;
}

inline Rect intersectRect(Rect a, Rect b) {
    const int x0 = a.x > b.x ? a.x : b.x;
    const int y0 = a.y > b.y ? a.y : b.y;
    const int ax1 = (int)a.x + (int)a.w;
    const int ay1 = (int)a.y + (int)a.h;
    const int bx1 = (int)b.x + (int)b.w;
    const int by1 = (int)b.y + (int)b.h;
    const int x1 = ax1 < bx1 ? ax1 : bx1;
    const int y1 = ay1 < by1 ? ay1 : by1;
    if (x1 <= x0 || y1 <= y0) return {0, 0, 0, 0};
    return {(int16_t)x0, (int16_t)y0, (int16_t)(x1 - x0), (int16_t)(y1 - y0)};
}

/**
 * Vertical stack layout container.
 *
 * Positions children top-to-bottom within `bounds` inset by `padding`,
 * separated by `gap` (defaults to 4 px = layout::space(1)). When
 * `clipToBounds` is enabled, nodes emitted through VStack receive the
 * container's clip rectangle and off-bounds children are culled.
 */
class VStack {
public:
    VStack(Scene& scene, Rect bounds,
           int16_t gap = (int16_t)layout::space(1),
           Insets padding = {},
           bool clipToBounds = false)
        : scene_(scene),
          bounds_(bounds),
          padding_(padding),
          gap_(gap < 0 ? 0 : gap),
          clipToBounds_(clipToBounds) {
        innerX_ = (int16_t)(bounds_.x + padding_.left);
        const int w = (int)bounds_.w - (int)padding_.left - (int)padding_.right;
        innerW_ = w > 0 ? (int16_t)w : 0;
        startY_ = (int16_t)(bounds_.y + padding_.top);
        curY_ = startY_;
        clipRect_ = bounds_;
    }

    /** Override clip rectangle (e.g. when nesting a VStack inside a Scroll). */
    void setClipRect(Rect clip) {
        clipRect_ = clip;
        clipToBounds_ = true;
    }

    /** Allocate the next vertical slot of `height` px and advance cursor. */
    Rect nextRect(int16_t height) {
        if (height < 0) height = 0;
        if (itemCount_ > 0) curY_ = (int16_t)(curY_ + gap_);
        const Rect slot = {innerX_, curY_, innerW_, height};
        curY_ = (int16_t)(curY_ + height);
        ++itemCount_;
        return slot;
    }

    /** Advance cursor by `pixels` without emitting a node (default: 4 px). */
    void spacer(int16_t pixels = (int16_t)layout::space(1)) {
        if (pixels > 0) curY_ = (int16_t)(curY_ + pixels);
    }

    /** Attach container clip to an emitted node (no-op if clipping disabled). */
    void applyClip(Node* node) const {
        if (!node || !clipToBounds_) return;
        node->clipRect = clipRect_;
        node->hasClip = true;
    }

    bool slotVisible(Rect slot) const {
        if (!clipToBounds_) return true;
        return !isEmptyRect(intersectRect(slot, clipRect_));
    }

    Node* addRect(const char* id, int16_t height, uint16_t fillColor,
                  uint8_t radius = 0, uint8_t z = 0) {
        const Rect slot = nextRect(height);
        if (!slotVisible(slot)) return nullptr;
        Node* n = scene_.addRect(id, slot, fillColor, radius, z);
        applyClip(n);
        return n;
    }

    Node* addLabel(const char* id, int16_t height, const char* text,
                   uint16_t fgColor, uint16_t bgColor,
                   uint8_t textSize = 1, TextAlign align = TextAlign::TopLeft,
                   uint8_t z = 0) {
        const Rect slot = nextRect(height);
        if (!slotVisible(slot)) return nullptr;
        Node* n = scene_.addLabel(id, slot, text, fgColor, bgColor, textSize, align, z);
        applyClip(n);
        return n;
    }

    Node* addSmoothLabel(const char* id, const char* text,
                         uint16_t fgColor, uint16_t bgColor,
                         uint8_t smoothPx = 18, TextAlign align = TextAlign::TopLeft,
                         uint8_t z = 0) {
        const TextMetrics m = measureText(text, TextFont::Smooth, smoothPx);
        const int16_t h = m.height > 0 ? m.height : (int16_t)normalizeSmoothSize(smoothPx);
        const Rect slot = nextRect(h);
        if (!slotVisible(slot)) return nullptr;
        Node* n = scene_.addSmoothLabel(id, slot, text, fgColor, bgColor, smoothPx, align, z);
        applyClip(n);
        return n;
    }

    Node* addTextBlock(const char* id, const char* text,
                       uint16_t fgColor, uint16_t bgColor,
                       TextFont font = TextFont::Smooth, uint8_t sizeOrPx = 16,
                       TextAlign align = TextAlign::TopLeft,
                       uint8_t linePitch = 0, uint8_t z = 0) {
        const TextMetrics m = measureTextBlock(text, innerW_, font, sizeOrPx, linePitch);
        const Rect slot = nextRect(m.height);
        if (!slotVisible(slot)) return nullptr;
        Node* n = scene_.addTextBlock(id, slot, text, fgColor, bgColor,
                                      font, sizeOrPx, align, m.linePitch, z);
        applyClip(n);
        return n;
    }

    Node* addProgressBar(const char* id, int16_t height, uint32_t value, uint32_t max,
                         uint16_t trackColor, uint16_t fillColor,
                         uint8_t radius = 3, uint8_t z = 0) {
        const Rect slot = nextRect(height);
        if (!slotVisible(slot)) return nullptr;
        Node* n = scene_.addProgressBar(id, slot, value, max, trackColor, fillColor, radius, z);
        applyClip(n);
        return n;
    }

    Node* addImage(const char* id, int16_t height, const uint8_t* data, size_t byteLen,
                   uint16_t srcW, uint16_t srcH,
                   ImageFormat format = ImageFormat::Rgb565,
                   Rect srcTile = {0, 0, 0, 0}, uint8_t z = 0) {
        const Rect slot = nextRect(height);
        if (!slotVisible(slot)) return nullptr;
        Node* n = scene_.addImage(id, slot, data, byteLen, srcW, srcH, format, srcTile, z);
        applyClip(n);
        return n;
    }

    Rect bounds() const { return bounds_; }
    Rect clipRect() const { return clipRect_; }
    int16_t innerX() const { return innerX_; }
    int16_t innerW() const { return innerW_; }
    int16_t curY() const { return curY_; }
    int16_t contentHeight() const {
        const int consumed = (int)curY_ - (int)bounds_.y + (int)padding_.bottom;
        return consumed > 0 ? (int16_t)consumed : 0;
    }
    int16_t remainingHeight() const {
        const int rem = (int)bounds_.y + (int)bounds_.h - (int)padding_.bottom - (int)curY_;
        return rem > 0 ? (int16_t)rem : 0;
    }
    uint16_t itemCount() const { return itemCount_; }
    bool overflowsBounds() const { return contentHeight() > bounds_.h; }

private:
    Scene& scene_;
    Rect bounds_;
    Rect clipRect_;
    Insets padding_;
    int16_t gap_;
    int16_t innerX_;
    int16_t innerW_;
    int16_t startY_;
    int16_t curY_;
    uint16_t itemCount_ = 0;
    bool clipToBounds_;
};

/**
 * Scrollable vertical viewport container.
 *
 * Shifts every child by `-scrollY`, culls children entirely outside `viewport`
 * (without consuming Scene node slots), and attaches `viewport` as `clipRect`
 * to partially visible children. Always tracks full unclipped `contentHeight()`
 * so callers can clamp scroll offset accurately and emit a scrollbar.
 */
class Scroll {
public:
    // Scrollbar rail occupies 4 px gap + 4 px thumb width (4 px spacing scale).
    static constexpr int16_t kScrollbarW   = (int16_t)layout::space(1);
    static constexpr int16_t kScrollbarGap = (int16_t)layout::space(1);

    Scroll(Scene& scene, Rect viewport, int16_t scrollY = 0,
           int16_t gap = (int16_t)layout::space(1),
           Insets padding = {},
           bool reserveScrollbar = false)
        : scene_(scene),
          viewport_(viewport),
          padding_(padding),
          scrollY_(scrollY < 0 ? 0 : scrollY),
          gap_(gap < 0 ? 0 : gap),
          reserveScrollbar_(reserveScrollbar) {
        innerX_ = (int16_t)(viewport_.x + padding_.left);
        int w = (int)viewport_.w - (int)padding_.left - (int)padding_.right;
        if (reserveScrollbar_) w -= (int)(kScrollbarW + kScrollbarGap);
        innerW_ = w > 0 ? (int16_t)w : 0;
        contentY_ = padding_.top;
    }

    static int16_t maxOffset(int16_t contentHeight, int16_t viewportHeight) {
        const int m = (int)contentHeight - (int)viewportHeight;
        return m > 0 ? (int16_t)m : 0;
    }

    static int16_t clampOffset(int16_t scrollY, int16_t contentHeight, int16_t viewportHeight) {
        if (scrollY < 0) return 0;
        const int16_t limit = maxOffset(contentHeight, viewportHeight);
        return scrollY > limit ? limit : scrollY;
    }

    /** Allocate next child slot in viewport coordinates (shifted by -scrollY). */
    Rect nextRect(int16_t height, bool* visibleOut = nullptr) {
        if (height < 0) height = 0;
        if (itemCount_ > 0) contentY_ = (int16_t)(contentY_ + gap_);
        const int16_t screenY = (int16_t)(viewport_.y + contentY_ - scrollY_);
        const Rect slot = {innerX_, screenY, innerW_, height};
        contentY_ = (int16_t)(contentY_ + height);
        ++itemCount_;
        const bool vis = !isEmptyRect(intersectRect(slot, viewport_));
        if (vis) ++visibleCount_;
        if (visibleOut) *visibleOut = vis;
        return slot;
    }

    void spacer(int16_t pixels = (int16_t)layout::space(1)) {
        if (pixels > 0) contentY_ = (int16_t)(contentY_ + pixels);
    }

    Node* addRect(const char* id, int16_t height, uint16_t fillColor,
                  uint8_t radius = 0, uint8_t z = 0) {
        bool vis = false;
        const Rect slot = nextRect(height, &vis);
        if (!vis) return nullptr;
        Node* n = scene_.addRect(id, slot, fillColor, radius, z);
        applyClip(n);
        return n;
    }

    Node* addLabel(const char* id, int16_t height, const char* text,
                   uint16_t fgColor, uint16_t bgColor,
                   uint8_t textSize = 1, TextAlign align = TextAlign::TopLeft,
                   uint8_t z = 0) {
        bool vis = false;
        const Rect slot = nextRect(height, &vis);
        if (!vis) return nullptr;
        Node* n = scene_.addLabel(id, slot, text, fgColor, bgColor, textSize, align, z);
        applyClip(n);
        return n;
    }

    Node* addSmoothLabel(const char* id, const char* text,
                         uint16_t fgColor, uint16_t bgColor,
                         uint8_t smoothPx = 18, TextAlign align = TextAlign::TopLeft,
                         uint8_t z = 0) {
        const TextMetrics m = measureText(text, TextFont::Smooth, smoothPx);
        const int16_t h = m.height > 0 ? m.height : (int16_t)normalizeSmoothSize(smoothPx);
        bool vis = false;
        const Rect slot = nextRect(h, &vis);
        if (!vis) return nullptr;
        Node* n = scene_.addSmoothLabel(id, slot, text, fgColor, bgColor, smoothPx, align, z);
        applyClip(n);
        return n;
    }

    Node* addTextBlock(const char* id, const char* text,
                       uint16_t fgColor, uint16_t bgColor,
                       TextFont font = TextFont::Smooth, uint8_t sizeOrPx = 16,
                       TextAlign align = TextAlign::TopLeft,
                       uint8_t linePitch = 0, uint8_t z = 0) {
        const TextMetrics m = measureTextBlock(text, innerW_, font, sizeOrPx, linePitch);
        bool vis = false;
        const Rect slot = nextRect(m.height, &vis);
        if (!vis) return nullptr;
        Node* n = scene_.addTextBlock(id, slot, text, fgColor, bgColor,
                                      font, sizeOrPx, align, m.linePitch, z);
        applyClip(n);
        return n;
    }

    Node* addProgressBar(const char* id, int16_t height, uint32_t value, uint32_t max,
                         uint16_t trackColor, uint16_t fillColor,
                         uint8_t radius = 3, uint8_t z = 0) {
        bool vis = false;
        const Rect slot = nextRect(height, &vis);
        if (!vis) return nullptr;
        Node* n = scene_.addProgressBar(id, slot, value, max, trackColor, fillColor, radius, z);
        applyClip(n);
        return n;
    }

    /** Emit track + thumb rects along the viewport right edge when scrollable. */
    void addScrollbar(const char* idPrefix, uint16_t trackColor, uint16_t thumbColor,
                      uint8_t z = 10) {
        const int16_t totalH = contentHeight();
        if (totalH <= viewport_.h || viewport_.h <= layout::space(2)) return;
        const int16_t trackX = (int16_t)(viewport_.x + viewport_.w - kScrollbarW);
        const int16_t trackY = (int16_t)(viewport_.y + layout::space(1));
        const int16_t trackH = (int16_t)(viewport_.h - layout::space(2));
        int thumbH = (int)trackH * (int)viewport_.h / (int)totalH;
        const int minThumb = layout::space(3);
        if (thumbH < minThumb) thumbH = minThumb;
        if (thumbH > trackH) thumbH = trackH;
        const int maxScr = (int)(totalH - viewport_.h);
        const int clamped = scrollY_ > maxScr ? maxScr : scrollY_;
        const int thumbY = trackY + (maxScr > 0 ? (trackH - thumbH) * clamped / maxScr : 0);

        char idBuf[32];
        const char* pfx = (idPrefix && idPrefix[0]) ? idPrefix : "scroll";
        snprintf(idBuf, sizeof(idBuf), "%s.track", pfx);
        scene_.addRect(idBuf, {trackX, trackY, kScrollbarW, trackH}, trackColor, 1, z);
        snprintf(idBuf, sizeof(idBuf), "%s.thumb", pfx);
        scene_.addRect(idBuf, {trackX, (int16_t)thumbY, kScrollbarW, (int16_t)thumbH},
                       thumbColor, 1, (uint8_t)(z + 1));
    }

    Rect viewport() const { return viewport_; }
    int16_t scrollY() const { return scrollY_; }
    int16_t innerX() const { return innerX_; }
    int16_t innerW() const { return innerW_; }
    int16_t contentHeight() const {
        const int total = (int)contentY_ + (int)padding_.bottom;
        return total > 0 ? (int16_t)total : 0;
    }
    int16_t maxScroll() const { return maxOffset(contentHeight(), viewport_.h); }
    bool canScroll() const { return contentHeight() > viewport_.h; }
    uint16_t itemCount() const { return itemCount_; }
    uint16_t visibleItemCount() const { return visibleCount_; }

private:
    void applyClip(Node* node) const {
        if (!node) return;
        node->clipRect = viewport_;
        node->hasClip = true;
    }

    Scene& scene_;
    Rect viewport_;
    Insets padding_;
    int16_t scrollY_;
    int16_t gap_;
    int16_t innerX_;
    int16_t innerW_;
    int16_t contentY_;
    uint16_t itemCount_ = 0;
    uint16_t visibleCount_ = 0;
    bool reserveScrollbar_;
};

}  // namespace scene
}  // namespace ui
