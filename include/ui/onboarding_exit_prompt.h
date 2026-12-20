#pragma once
#include "ui/proposals/design_system.h"

namespace ui { namespace onboarding_flow {
template<class Canvas>
void exitPrompt(Canvas& canvas, bool exitSelected) {
    pixel_dialogue::draw(canvas, {12, 86, 256, 132}, 0, 0xffff);
    design::center(canvas, "Do you want to exit", 105);
    design::center(canvas, "this tutorial?", 129);
    design::choice(canvas, "Yes, Exit", 24, 163, 110, 36, exitSelected);
    design::choice(canvas, "No, Resume", 146, 163, 110, 36, !exitSelected);
}

template<class Canvas>
void phoneRecoveryPrompt(Canvas& canvas, bool linked, bool actionSelected) {
    pixel_dialogue::draw(canvas, {12, 56, 256, 162}, 0, 0xffff);
    design::center(canvas, linked ? "Finish setup" : "Continue without", 70);
    design::center(canvas, linked ? "on Kami?" : "your phone?", 92);
    design::choice(canvas, linked ? "Finish on Kami" : "Set up on Kami", 24, 122, 232, 36, actionSelected);
    design::choice(canvas, "Keep Waiting", 24, 166, 232, 36, !actionSelected);
}
}}
