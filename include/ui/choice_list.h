#pragma once

#include <stdint.h>
#include <stdio.h>

#include "config/ui_theme.h"
#include "ui/menu_list.h"
#include "ui/proportional_text.h"
#include "ui/rounded_fill.h"
#include "ui/scene.h"

// Full-panel four-row choice list: read-only "label ... value" rows above
// centered choice pills, on the shared menu_list rails. Used by confirmation
// views such as Sign out and Update Firmware. Painting is synchronous on the
// UI task; rows and their strings are borrowed only for the call.
namespace ui { namespace choice_list {

constexpr uint16_t kValueInk = 0x94B2;  // #949494, menu value grey
constexpr int kValueRight = 248;
constexpr int kValueMinX = 120;
constexpr int kRows = 4;

struct Row {
    enum class Kind : uint8_t { Empty, Info, Choice, Notice, Helper, Toggle, Caption };
    Kind kind = Kind::Empty;
    const char* label = nullptr;
    const char* value = nullptr;   // Info rows only.
    bool selected = false;         // Choice and Toggle rows: black pill.
    bool on = false;               // Toggle rows only: shows the menu dot.
    uint16_t valueInk = kValueInk; // Info rows only: value colour.

    static Row info(const char* l, const char* v, uint16_t ink = kValueInk) {
        Row r; r.kind = Kind::Info; r.label = l; r.value = v; r.valueInk = ink; return r;
    }
    static Row choice(const char* l, bool sel) { Row r; r.kind = Kind::Choice; r.label = l; r.selected = sel; return r; }
    /** Centered message on the error pill, replacing an info row. */
    static Row notice(const char* l) { Row r; r.kind = Kind::Notice; r.label = l; return r; }
    /** Read-only muted caption (no pill), centered: explains rather than offers. */
    static Row helper(const char* l) { Row r; r.kind = Kind::Helper; r.label = l; return r; }
    /** A setting row like the menus: left-aligned label, dot at x 252 when on. */
    static Row toggle(const char* l, bool isOn, bool sel) { Row r; r.kind = Kind::Toggle; r.label = l; r.on = isOn; r.selected = sel; return r; }
    /** Read-only muted caption, left-aligned under the setting it explains. */
    static Row caption(const char* l) { Row r; r.kind = Kind::Caption; r.label = l; return r; }
};

inline uint16_t pillFill(const Row& r) {
    return r.kind == Row::Kind::Notice ? kUiErrorBg : (r.selected ? kUiSelBg : kUiBg);
}
inline uint16_t pillInk(const Row& r) {
    return (r.kind == Row::Kind::Choice || r.kind == Row::Kind::Toggle) && r.selected ? kUiSelFg : kUiFg;
}

/** Shortens text with "..." in place so it fits maxW at the menu font size. */
inline void fitValue(char* text, size_t size, int maxW = kValueRight - kValueMinX) {
    constexpr int px = menu_list::fontSize;
    if (proportional::width(text, px) <= maxW) return;
    for (size_t n = strlen(text); n > 0; --n) {
        text[n - 1] = '\0';
        char trial[100];
        snprintf(trial, sizeof(trial), "%s...", text);
        if (proportional::width(trial, px) <= maxW) { strlcpy(text, trial, size); return; }
    }
}

/** Paints the whole 280x240 panel. */
template<class C> void draw(C& c, const Row (&rows)[kRows]) {
    namespace pt = proportional;
    const menu_list::Layout L;
    constexpr int px = menu_list::fontSize;
    c.fillRect(0, 0, 280, 240, kUiBg);
    for (int i = 0; i < kRows; ++i) {
        const Row& r = rows[i];
        const int baseline = pt::rowBaseline(L.top + i * L.pitch, L.height, px);
        const char* label = r.label ? r.label : "";
        if (r.kind == Row::Kind::Info) {
            const char* value = r.value ? r.value : "";
            pt::atBaseline(c, label, 32, baseline, px, kUiFg, kUiBg);
            pt::atBaseline(c, value, kValueRight - pt::width(value, px), baseline, px, r.valueInk, kUiBg);
        } else if (r.kind == Row::Kind::Helper) {
            pt::atBaseline(c, label, 140 - pt::width(label, px) / 2, baseline, px, kValueInk, kUiBg);
        } else if (r.kind == Row::Kind::Caption) {
            pt::atBaseline(c, label, 32, baseline, px, kValueInk, kUiBg);
        } else if (r.kind == Row::Kind::Toggle) {
            const float y = L.top + i * L.pitch;
            const uint16_t fill = pillFill(r), ink = pillInk(r);
            if (fill != kUiBg) rounded_fill::draw(c, {12.f, y, 256.f, float(L.height), L.height / 2.f}, fill, kUiBg, {0, 0, 280, 240});
            pt::atBaseline(c, label, 32, baseline, px, ink, fill);
            const int cy = int(y) + L.height / 2;
            if (r.on) for (int dy = -3; dy <= 3; ++dy) for (int dx = -3; dx <= 3; ++dx)
                if (dx * dx + dy * dy <= 9) c.fillRect(252 + dx, cy + dy, 1, 1, ink);
        } else if (r.kind != Row::Kind::Empty) {
            const float y = L.top + i * L.pitch;
            const uint16_t fill = pillFill(r);
            if (fill != kUiBg) rounded_fill::draw(c, {12.f, y, 256.f, float(L.height), L.height / 2.f}, fill, kUiBg, {0, 0, 280, 240});
            pt::atBaseline(c, label, 140 - pt::width(label, px) / 2, baseline, px, pillInk(r), fill);
        }
    }
}

/** Scene mirror of draw() for preview tooling; side-effect free. */
inline void buildScene(scene::Scene& scene, const char* idPrefix, int16_t width, int16_t height,
                       const Row (&rows)[kRows]) {
    const menu_list::Layout L;
    char id[48];
    snprintf(id, sizeof(id), "%s.bg", idPrefix);
    scene.addRect(id, {0, 0, width, height}, kUiBg, 0, 0);
    for (int i = 0; i < kRows; ++i) {
        const Row& r = rows[i];
        const char* label = r.label ? r.label : "";
        const int16_t y = L.top + i * L.pitch;
        if (r.kind == Row::Kind::Info) {
            const char* value = r.value ? r.value : "";
            snprintf(id, sizeof(id), "%s.%d.label", idPrefix, i);
            scene.addLabel(id, {32, int16_t(y + 15), 120, 20}, label, kUiFg, kUiBg, 2, scene::TextAlign::TopLeft, 2);
            const int16_t w = proportional::width(value, menu_list::fontSize);
            snprintf(id, sizeof(id), "%s.%d.value", idPrefix, i);
            scene.addLabel(id, {int16_t(kValueRight - w), int16_t(y + 15), w, 20}, value, r.valueInk, kUiBg, 2, scene::TextAlign::TopLeft, 2);
        } else if (r.kind == Row::Kind::Helper) {
            snprintf(id, sizeof(id), "%s.%d", idPrefix, i);
            scene.addLabel(id, {12, y, 256, int16_t(L.height)}, label, kValueInk, kUiBg, 2, scene::TextAlign::MiddleCenter, 2);
        } else if (r.kind == Row::Kind::Caption || r.kind == Row::Kind::Toggle) {
            const uint16_t fill = pillFill(r);
            if (r.kind == Row::Kind::Toggle) {
                snprintf(id, sizeof(id), "%s.%d.bg", idPrefix, i);
                scene.addRect(id, {12, y, 256, int16_t(L.height)}, fill, L.height / 2, 1);
            }
            snprintf(id, sizeof(id), "%s.%d", idPrefix, i);
            scene.addLabel(id, {32, int16_t(y + 15), 200, 20}, label, r.kind == Row::Kind::Caption ? kValueInk : pillInk(r), fill, 2, scene::TextAlign::TopLeft, 2);
        } else if (r.kind != Row::Kind::Empty) {
            const uint16_t fill = pillFill(r);
            snprintf(id, sizeof(id), "%s.%d.bg", idPrefix, i);
            scene.addRect(id, {12, y, 256, int16_t(L.height)}, fill, L.height / 2, 1);
            snprintf(id, sizeof(id), "%s.%d", idPrefix, i);
            scene.addLabel(id, {12, y, 256, int16_t(L.height)}, label, pillInk(r), fill, 2, scene::TextAlign::MiddleCenter, 2);
        }
    }
}

}}  // namespace ui::choice_list
