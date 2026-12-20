#include "ui/kami_eye_renderer.h"

#include <cmath>
#include <cstdint>

#include "hal/hal_display.h"
#include "ui/chibi_eyes.h"
#include "ui/eye_rig.h"
#include "ui/home_eyes.h"

namespace ui {
namespace {

const eye_rig::Pose& presetFor(uint8_t expression) {
    const uint8_t idx = expression < eye_rig::kPresetCount ? expression : 0u;
    return eye_rig::kPresets[idx].pose;
}

int blinkToLegacyFrame(float blinkProgress) {
    if (blinkProgress < 0.25f) return 0;
    if (blinkProgress < 0.75f) return 1;
    return 2;
}

class KamiEyeRenderer final : public IEyeRenderer {
public:
    void enterMode(EyeMode mode) override {
        activeMode_ = mode;
        modeEnteredCount_++;
    }

    void update(const EyeRenderState& state, uint32_t dtMs) override {
        activeMode_ = state.mode;
        elapsedMs_  = state.elapsedMs ? state.elapsedMs : (elapsedMs_ + dtMs);
        lastState_  = state;

        if (state.mode == EyeMode::Home) {
            home_eyes::setEyeOffset(state.gazeX, state.gazeY);
            home_eyes::setHomeMotion(state.squeeze, (state.flags & kEyeFlagContact) != 0);
            if (state.flags & kEyeFlagFreezeBlink) {
                home_eyes::setShellBlinkFrozen(true);
            }
            if (state.paintFloorY > 0) {
                home_eyes::setPaintFloor(state.paintFloorY);
            }
        }
    }

    bool render(const EyeRenderState& state) override {
        if (state.screenW <= 0 || state.screenH <= 0) return false;

        TFT_eSPI* target = state.surface ? static_cast<TFT_eSPI*>(state.surface)
                                         : &hal::display::tft();
        if (!target) return false;

        activeMode_ = state.mode;
        lastState_  = state;

        switch (state.mode) {
            case EyeMode::Boot:
                return renderBoot(*target, state);
            case EyeMode::Sleep:
                return renderSleep(*target, state);
            case EyeMode::Leap:
                return renderLeap(*target, state);
            case EyeMode::Home:
                return renderHome(*target, state);
            case EyeMode::Agent:
                return renderAgent(*target, state);
            case EyeMode::Avatar:
                return renderAvatar(*target, state);
            case EyeMode::Alarms:
                return renderAlarms(*target, state);
        }
        return false;
    }

    const char* name() const override { return "kami_eye_renderer"; }

private:
    bool renderBoot(TFT_eSPI& target, const EyeRenderState& state) {
        const int rx = state.regionX;
        const int ry = state.regionY;
        const int rw = state.regionW > 0 ? state.regionW : state.screenW;
        const int rh = state.regionH > 0 ? state.regionH : state.screenH;
        if (rw <= 0 || rh <= 0) return false;

        if (state.flags & kEyeFlagWakeOutro) {
            if (state.flags & kEyeFlagStaticFrame) {
                eye_rig::drawWakeFace(target, rx, ry, rw, rh,
                                      eye_rig::clamp(state.squeeze, 0.0f, 1.0f));
                hal::display::markDirty(ry, rh);
            } else {
                home_eyes::detail::drawOutroWaveDirect(target, state.elapsedMs);
            }
            return true;
        }

        const float closure = eye_rig::clamp(1.0f - state.blinkProgress, 0.0f, 1.0f);
        const bool composite = (state.flags & kEyeFlagComposite) != 0;
        const uint8_t opacity = state.listeningLevel > 0.0f
            ? static_cast<uint8_t>(lroundf(eye_rig::clamp(state.listeningLevel, 0.0f, 1.0f) * 255.0f))
            : 255u;
        eye_rig::draw(target, rx, ry, rw, rh, presetFor(state.expression), closure,
                      state.bgColor, 0.0f, state.gazeX, state.gazeY, composite, opacity);
        return true;
    }

    bool renderSleep(TFT_eSPI& target, const EyeRenderState& state) {
        if (state.flags & kEyeFlagStaticFrame) {
            home_eyes::detail::drawSleepingPoseDirect(target);
            return true;
        }
        return home_eyes::detail::paintSleepFrameDirect(target, state.elapsedMs, state.regionY);
    }

    bool renderLeap(TFT_eSPI& target, const EyeRenderState& state) {
        const float progress = eye_rig::clamp(state.squeeze, 0.0f, 1.0f);
        if (home_eyes::detail::drawTravelEyesDirect(target, progress, state.gazeX, state.gazeY)) {
            return true;
        }
        if (state.flags & kEyeFlagTravel) {
            return false;
        }
        // Coverage-rasterized fallback when the RLE travel cache is skipped or unavailable.
        const float nominal = 88.0f + (16.0f / 2.2f - 88.0f) * progress;
        const float spacing = eye_rig::kHomeSpacing + (1.0f - eye_rig::kHomeSpacing) * progress;
        const int rx = static_cast<int>(lroundf(14.0f + (30.0f - 14.0f) * progress));
        const int ry = static_cast<int>(lroundf(42.0f + (47.0f - 42.0f) * progress));
        const int rw = static_cast<int>(lroundf(252.0f + (16.0f - 252.0f) * progress));
        const int rh = static_cast<int>(lroundf(170.0f + (10.0f - 170.0f) * progress));
        const float closure = eye_rig::clamp(1.0f - state.blinkProgress, 0.05f, 1.0f);
        eye_rig::draw(target, rx, ry, rw, rh, presetFor(state.expression), closure,
                      state.bgColor, nominal, state.gazeX, state.gazeY, false, 255, 0, -1, spacing);
        hal::display::markDirty(ry, rh);
        return true;
    }

    bool renderHome(TFT_eSPI& target, const EyeRenderState& state) {
        if (state.paintFloorY > 0) {
            home_eyes::setPaintFloor(state.paintFloorY);
        }
        if (state.flags & kEyeFlagStaticFrame) {
            const bool subRect = state.regionW > 0 && state.regionH > 0 &&
                                 (state.regionX != 0 ||
                                  state.regionW < state.screenW ||
                                  state.regionH < state.screenH);
            if (subRect) {
                return home_eyes::detail::drawFrameToPanelDirect(
                    target, blinkToLegacyFrame(state.blinkProgress),
                    state.regionX, state.regionY, state.regionW, state.regionH, state.bgColor);
            }
            const float blink = eye_rig::clamp(1.0f - state.blinkProgress, 0.05f, 1.0f);
            return home_eyes::detail::paintFrame(target, blink, state.regionY, state.elapsedMs);
        }
        return home_eyes::detail::serviceEyesShellDirect(target, state.regionY);
    }

    bool renderAgent(TFT_eSPI& target, const EyeRenderState& state) {
        const bool onlyChanged = (state.flags & kEyeFlagOnlyChanged) != 0;
        if (state.flags & kEyeFlagThinking) {
            return home_eyes::detail::drawThinkingEyesDirect(
                target, state.squeeze, state.elapsedMs, onlyChanged);
        }
        if (state.flags & kEyeFlagStaticFrame) {
            const int rx = state.regionX;
            const int ry = state.regionY;
            const int rw = state.regionW > 0 ? state.regionW : state.screenW;
            const int rh = state.regionH > 0 ? state.regionH : 44;
            if (rw <= 0 || rh <= 0) return false;
            const float closure = eye_rig::clamp(1.0f - state.blinkProgress, 0.05f, 1.0f);
            eye_rig::draw(target, rx, ry, rw, rh, presetFor(state.expression), closure,
                          state.bgColor, 0.0f, state.gazeX, state.gazeY, false, 255, 0, -1,
                          eye_rig::kHomeSpacing);
            hal::display::markDirty(ry, rh);
            return true;
        }
        return home_eyes::detail::drawConversationEyesDirect(
            target, state.gazeX, state.gazeY, state.elapsedMs, onlyChanged, state.paintFloorY);
    }

    bool renderAvatar(TFT_eSPI& target, const EyeRenderState& state) {
        const int rx = state.regionX;
        const int ry = state.regionY;
        const int rw = state.regionW > 0 ? state.regionW : 16;
        const int rh = state.regionH > 0 ? state.regionH : 10;
        if (rw <= 0 || rh <= 0) return false;

        if (state.flags & kEyeFlagComposite) {
            kami_expression::Frame frame{};
            if (state.blinkProgress >= 0.5f) frame.shape = kami_expression::Shape::Squeeze;
            eye_rig::drawExpression(target, rx, ry, rw, rh, presetFor(state.expression),
                                    frame, state.bgColor, 0.0f, eye_rig::kDefaultSpacing);
            eye_rig::drawExpressionMarks(target, rx - 4, ry - 7, rw + 8, rh + 16,
                                         rx + rw * 0.5f, ry + rh * 0.5f, 6.8f, frame,
                                         state.bgColor);
            return true;
        }
        return home_eyes::detail::drawMiniFrameToPanelDirect(
            target, blinkToLegacyFrame(state.blinkProgress), rx, ry, rw, rh, state.bgColor);
    }

    bool renderAlarms(TFT_eSPI& target, const EyeRenderState& state) {
        if (state.flags & kEyeFlagStaticFrame) {
            const uint8_t maxExpr = static_cast<uint8_t>(chibi_eyes::Expression::Curious);
            const uint8_t idx = state.expression <= maxExpr ? state.expression : 0u;
            chibi_eyes::detail::drawDirect(target, static_cast<chibi_eyes::Expression>(idx),
                                           state.regionX, state.regionY,
                                           state.accentColor, state.bgColor);
            return true;
        }
        eye_rig::drawRingingEyes(target, state.elapsedMs, state.bgColor);
        return true;
    }

    EyeMode        activeMode_       = EyeMode::Home;
    uint32_t       elapsedMs_        = 0;
    uint32_t       modeEnteredCount_ = 0;
    EyeRenderState lastState_{};
};

KamiEyeRenderer s_defaultEyeRenderer;
IEyeRenderer*   s_activeEyeRenderer = &s_defaultEyeRenderer;

}  // namespace

IEyeRenderer& defaultEyeRenderer() {
    return s_defaultEyeRenderer;
}

void setEyeRenderer(IEyeRenderer* renderer) {
    s_activeEyeRenderer = renderer ? renderer : &s_defaultEyeRenderer;
}

IEyeRenderer* eyeRenderer() {
    return s_activeEyeRenderer ? s_activeEyeRenderer : &s_defaultEyeRenderer;
}

}  // namespace ui
