#pragma once

#include "ui/scene.h"
#include "ui/safe_area_layout.h"
#include "config/ui_theme.h"
#include <stdio.h>

namespace ui {
// Shared alarm-style focus: solid selection while browsing, blinking surface
// and blue ink while editing. Use the same renderer for all time editors.
// `radius` rounds the focus box (3 px by default; the Timer uses 10).
inline void editField(scene::Scene& scene, bool physicalSurface, const char* id, Rect box,
                      const char* value, bool focused, bool editing,
                      bool blinkOn, uint8_t size = 2, uint8_t radius = 3) {
    // Fit the containing field once so centered text follows its background.
    // Local surfaces retain their coordinates; scene rendering still owns rasterization.
    if (physicalSurface) {
        const auto fitted = safe_area::fitBox({box.x, box.y, box.w, box.h});
        box = {int16_t(fitted.x), int16_t(fitted.y), int16_t(fitted.w), int16_t(fitted.h)};
    }
    const bool selected = focused && (!editing || blinkOn);
    const uint16_t bg = selected ? kUiSelBg : kUiBg;
    const uint16_t fg = focused && editing ? kUiEdit : selected ? kUiSelFg : kUiFg;
    char bgId[48];
    snprintf(bgId, sizeof(bgId), "%s.bg", id);
    scene::Node* rect = scene.addRect(bgId, box, bg, radius, 1);
    scene::Node* label = scene.addLabel(id, box, value, fg, bg, size, scene::TextAlign::MiddleCenter, 2);
    // A label clears its whole box, which squares off the rect's corners. The
    // default 3 px callers keep that look; a larger radius shows its corners,
    // anti-aliased against the white screen like the menu pills.
    if (radius > 3) {
        if (label) label->clearTextBg = false;
        if (rect) { rect->smoothFill = true; rect->bgColor = kUiBg; }
    }
}
}
