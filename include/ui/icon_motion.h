#pragma once
#include <stdint.h>

// The turning icon used by every menu row with a left icon (see menu_list).
// Renders the same motion as tools/generate_menu_motion.py bake() from a
// native 20x20 4-bit mask at run time, so new rows need no baked frames:
// 48 frames of 28x28 coverage, one turn per 3.6 s.
namespace ui { namespace icon_motion {
constexpr int kSize = 28, kFrames = 48, kFrameMs = 75, kFrameBytes = kSize * kSize / 2;
constexpr int kScratchBytes = kSize * 4 * kSize * 4;
inline int frameAt(uint32_t focusedMs) { return int((focusedMs / kFrameMs) % kFrames); }
// The Main Menu's flat palette (assets::menu_motion::kColors), for spinColor.
namespace color {
constexpr uint16_t kRed = 0xf2a9, kGreen = 0x6def, kYellow = 0xee6a, kPurple = 0xb45c,
                   kAmber = 0xecc9, kWhite = 0xffff, kBlue = 0x64fd, kBrown = 0xb42c;
}

// UI task only. Frame `index` of `mask20` turning about its vertical axis.
// Frames are rendered on first use (a few milliseconds) and kept for the mask
// that was asked for last (its address and contents): one focused row at a
// time. The result stays valid until a call with a different mask. Uses one retained ~31 KB PSRAM block;
// returns null when it cannot be allocated, and the caller draws the still mask.
const uint8_t* frame(const uint8_t* mask20, int index);

// Pure renderer behind frame(), for host checks: writes kFrameBytes to `out`;
// `scratch` holds kScratchBytes.
void render(const uint8_t* mask20, int index, uint8_t* out, uint8_t* scratch);
}}
