#pragma once
#include "assets/dialogue_controls.h"

// The approved A/B shoulder artwork at its native size. Onboarding lessons and the
// agent's button rows share this blit; white pixels are left untouched.
namespace ui { namespace shoulder_icons {
constexpr int kWidth = 24, kHeight = 19;
enum class Side { A, B };   // A: left shoulder, B: right shoulder

template<class C> void draw(C& c, Side side, int x, int y) {
    const uint16_t* art = side == Side::A ? assets::dialogue_controls::left : assets::dialogue_controls::right;
    for (int row = 0; row < kHeight; ++row) for (int col = 0; col < kWidth; ++col) {
        const uint16_t ink = art[row * kWidth + col];
        if (ink != 0xffff) c.fillRect(x + col, y + row, 1, 1, ink);
    }
}
}}
