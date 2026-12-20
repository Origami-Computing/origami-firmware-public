#pragma once

#include "ui/choice_list.h"

// Shared four-row confirmation sheet: read-only info/helper rows on top and
// centered full-capsule choice pills below, pixel-identical to Sign out
// (settings_menu_app.cpp drawSignOut). Used by Sign out, Saved Network Action,
// Delete App Confirm and Music Settings. Thin facade over ui::choice_list so
// every confirm view shares one painter; strings are borrowed for the call.
namespace ui { namespace menu_confirm {

using Row = choice_list::Row;
constexpr int kRows = choice_list::kRows;  // 4
using Rows = Row[kRows];

/** Shortens text with "..." in place so it fits beside an info label. */
inline void fitValue(char* text, size_t size) { choice_list::fitValue(text, size); }

/** Two info rows, then two choice pills; `selected` (0/1) picks the black pill. */
inline void twoChoice(Rows& rows, const Row& top0, const Row& top1,
                      const char* choice0, const char* choice1, int selected) {
    rows[0] = top0;
    rows[1] = top1;
    rows[2] = Row::choice(choice0, selected == 0);
    rows[3] = Row::choice(choice1, selected == 1);
}

/** Paints the whole 280x240 panel (StatusBar::Hidden screens). */
template<class C> void draw(C& c, const Rows& rows) { choice_list::draw(c, rows); }

/** Scene mirror of draw() for preview tooling. */
inline void buildScene(scene::Scene& scene, const char* idPrefix, int16_t width, int16_t height,
                       const Rows& rows) {
    choice_list::buildScene(scene, idPrefix, width, height, rows);
}

}}  // namespace ui::menu_confirm
