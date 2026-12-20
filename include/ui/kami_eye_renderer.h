#pragma once

/**
 * @file kami_eye_renderer.h
 * @brief KamiEyeRenderer mode flags and default renderer accessor.
 *
 * Companion to the frozen ui/eye_renderer.h contract. Zero hardware, service,
 * or app imports. UI task only.
 */

#include "ui/eye_renderer.h"

namespace ui {

/** Bit flags carried in ui::EyeRenderState::flags. */
constexpr uint8_t kEyeFlagOnlyChanged = 1u << 0;  // Skip repaint when quantized state is unchanged
constexpr uint8_t kEyeFlagContact     = 1u << 1;  // Home motion wall contact
constexpr uint8_t kEyeFlagFreezeBlink = 1u << 2;  // Freeze natural blink schedule
constexpr uint8_t kEyeFlagComposite   = 1u << 3;  // Composite over existing pixels (alpha blend)
constexpr uint8_t kEyeFlagStaticFrame = 1u << 4;  // Explicit pose/frame rather than live shell tick
constexpr uint8_t kEyeFlagThinking    = 1u << 5;  // Agent thinking pose/glance
constexpr uint8_t kEyeFlagTravel      = 1u << 6;  // Cache-backed travel frame (false if cache absent)
constexpr uint8_t kEyeFlagWakeOutro   = 1u << 7;  // Boot wake / outro greeting pose

/** Canonical default KamiOS eye renderer (always valid; restored by setEyeRenderer(nullptr)). */
IEyeRenderer& defaultEyeRenderer();

}  // namespace ui
