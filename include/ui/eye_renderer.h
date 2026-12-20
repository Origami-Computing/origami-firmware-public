#pragma once

/**
 * @file eye_renderer.h
 * @brief Frozen IEyeRenderer contract covering all 7 KamiOS eye modes.
 *
 * Presentation-layer interface decoupling eye animation/rasterization from
 * app workflows and screen controllers. Compatible with both framebuffer and
 * direct-band transfer paths without importing display driver headers.
 *
 * UI task only. Registry/setter functions are declared here for Step 5A.
 */

#include <cstdint>
#include <type_traits>

namespace ui {

/** All 7 canonical KamiOS eye presentation modes. */
enum class EyeMode : uint8_t {
    Boot = 0,
    Sleep,
    Leap,
    Home,
    Agent,
    Avatar,
    Alarms
};

static constexpr uint8_t kEyeModeCount = 7;

constexpr const char* eyeModeName(EyeMode mode) {
    return mode == EyeMode::Boot   ? "Boot"
         : mode == EyeMode::Sleep  ? "Sleep"
         : mode == EyeMode::Leap   ? "Leap"
         : mode == EyeMode::Home   ? "Home"
         : mode == EyeMode::Agent  ? "Agent"
         : mode == EyeMode::Avatar ? "Avatar"
         : mode == EyeMode::Alarms ? "Alarms"
                                   : "Unknown";
}

/** Rendering pipeline target selected by the active screen. */
enum class EyeRenderPath : uint8_t {
    Framebuffer = 0,
    DirectBand  = 1
};

/**
 * Per-frame input state supplied by the active view to IEyeRenderer.
 * Trivially copyable and free of hardware/driver header dependencies.
 */
struct EyeRenderState {
    EyeMode       mode           = EyeMode::Home;
    uint8_t       expression     = 0;      // Expression / mood preset index
    EyeRenderPath renderPath     = EyeRenderPath::DirectBand;
    uint8_t       flags          = 0;      // bit0=onlyChanged, bit1=contact, bit2=freezeBlink
    float         gazeX          = 0.0f;   // Subpixel / normalized horizontal gaze offset
    float         gazeY          = 0.0f;   // Subpixel / normalized vertical gaze offset
    float         blinkProgress  = 0.0f;   // 0.0 = open .. 1.0 = closed
    float         squeeze        = 0.0f;   // Physics squash/squeeze amount
    float         listeningLevel = 0.0f;   // 0.0..1.0 microphone voice activity level
    float         speakingLevel  = 0.0f;   // 0.0..1.0 TTS / speech output level
    uint32_t      elapsedMs      = 0;      // Monotonic animation clock (ms)
    uint16_t      accentColor    = 0xF945; // RGB565 Kami accent color
    uint16_t      bgColor        = 0xFFFF; // RGB565 backing fill color
    int16_t       screenW        = 280;
    int16_t       screenH        = 240;
    int16_t       regionX        = 0;      // Target draw region X (canvas coordinates)
    int16_t       regionY        = 0;      // Target draw region Y (canvas coordinates)
    int16_t       regionW        = 280;    // Target draw region width
    int16_t       regionH        = 240;    // Target draw region height
    int16_t       paintFloorY    = 0;      // 0 = full height; >0: rows from here down belong to a sheet or text (Home, Agent)
    void*         surface        = nullptr; // Borrowed TFT_eSPI* / TFT_eSprite* / BandSurface*
};

static_assert(std::is_trivially_copyable<EyeRenderState>::value,
              "ui::EyeRenderState must be trivially copyable");

/**
 * Abstract eye renderer contract implemented in Step 5A.
 * All methods run synchronously on the UI task and must not navigate or
 * acquire hardware/network sessions.
 */
class IEyeRenderer {
public:
    virtual ~IEyeRenderer() = default;

    /** Prepare mode-specific geometry/animation state before rendering. */
    virtual void enterMode(EyeMode mode) = 0;

    /** Advance animation/spring/blink state by `dtMs` milliseconds. */
    virtual void update(const EyeRenderState& state, uint32_t dtMs) = 0;

    /**
     * Rasterize and present eyes for `state` on either framebuffer or
     * direct-band paths. Returns true if pixels were rendered.
     */
    virtual bool render(const EyeRenderState& state) = 0;

    /** Stable renderer implementation name for diagnostics. */
    virtual const char* name() const = 0;
};

/**
 * UI-task renderer registry declared cleanly for Step 5A composition.
 * Passing nullptr restores the default renderer or clears registration.
 */
void setEyeRenderer(IEyeRenderer* renderer);
IEyeRenderer* eyeRenderer();

}  // namespace ui
