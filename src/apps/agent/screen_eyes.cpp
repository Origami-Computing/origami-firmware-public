#include "services/agent_transport.h"
#include "apps/agent/agent_motion.h"
#include "config/screen_chrome_layout.h"
#include "apps/agent/agent_screens.h"

#include <Arduino.h>

#include "apps/agent/agent_config.h"
#include "apps/agent/agent_flow.h"
#include "apps/agent/agent_render.h"
#include "apps/agent_app.h"
#include "apps/cine_camera_app.h"
#include "apps/voice_recorder_app.h"
#include "apps/menu_app.h"
#include "apps/media_adoption_app.h"
#include "hal/hal_display.h"
#include "hal/hal_imu.h"
#include "hal/hal_input.h"
#include "hal/hal_wifi.h"
#include "nav_handler.h"
#include "services.h"
#include "ui/home_eyes.h"
#include "ui/kami_eye_renderer.h"
#include "ui/kami_motion.h"
#include "ui/home_motion.h"
#include "core/dizzy_feedback.h"
#include "services/vibration.h"

#include <esp_random.h>

namespace apps {
namespace agent {

namespace {

// Eyes screen: the agent home. Animated Kami eyes.
//
// Input contract:
//   Rotary       → push the app menu
//   Lone A tap   → push Audio Recorder
//   Lone B tap   → push Cine camera
//   C tap        → no action while awake (C wakes in the sleep service)
//   C hold       → battery sleep via the shared input/power handler
//   A+B hold     → push-to-talk after kTapHoldMs (release of *both* buttons
//                  sends; see screen_recording.cpp)
//   A+B tap      → agent mode: lock cue, then the mic stays open and Kami ends
//                  each turn itself (flow::serviceTurnGesture)

static ui::home_motion::Model character;
static core::haptic::DizzyFeedback dizzy;
static uint32_t motionAt=0;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
static uint32_t testShakeUntil=0;
#endif
static bool gravityReady=false;
static float gravity[3]={0,0,0};
static constexpr uint32_t kConnHintWarmupMs=8000;
static uint32_t sConnHintEnterMs=0,sConnReadyAtMs=0;
static bool sConnWasReady=false;
// 0..1: how far the eyes have moved up to make room for the timekeeping
// readout under them (eases over kReadoutStageSec).
static float readoutStage=0;
static constexpr float kReadoutStageSec=.35f;

// Rest point and vertical travel for a readout stage: at 1 the eyes rest 10 px
// higher and travel -30..-2, so their lowest edge stays above the band.
static void applyReadoutStage(float stage){
    const float s=ui::home_motion::ease(stage);
    character.restY=-10.f*s;
    character.minY=-23.25f-6.75f*s;
    character.maxY=23.25f-25.25f*s;
    ui::home_eyes::setVerticalTravel(character.minY,character.maxY);
}

void onTick(AgentState& s, uint32_t nowMs) {
    // A delegation result that arrived while the eyes were showing.
    if (flow::showInboxReply()) return;

    // A+B tap/hold decision: checked every frame while the buttons settle.
    if (flow::serviceTurnGesture(nowMs)) return;

    if ((nowMs - s.lastAnim) >= 16u) {
        s.animFrame++;
        s.lastAnim = nowMs;

        const float dt=(nowMs-motionAt)/1000.f;motionAt=nowMs;
        int32_t accel[3];
        float roll=character.roll,pitch=character.pitch,jolt=0;
        if(ui::kami_motion::acceleration(nowMs,accel)){
            float blend=1-expf(-dt/.08f);
            if(!gravityReady){for(int i=0;i<3;++i)gravity[i]=accel[i];gravityReady=true;}
            for(int i=0;i<3;++i){float d=accel[i]-gravity[i];jolt+=d*d;gravity[i]+=d*blend;}
            jolt=sqrtf(jolt)/1000.f;
            // Existing board mapping: screen-right +Y, screen-down -X, normal Z.
            float planar=hypotf(gravity[1],gravity[0]);
            if(planar>180)roll=atan2f(gravity[1],-gravity[0]);
            pitch=ui::home_motion::limit(atan2f(-gravity[2],fmaxf(1,planar)),-.96f,.96f);

        }
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        if(testShakeUntil && int32_t(testShakeUntil-nowMs)>0)jolt=4;
#endif
        const float stageTarget=render::homeReadoutActive()?1.f:0.f;
        readoutStage+=ui::home_motion::limit(stageTarget-readoutStage,-dt/kReadoutStageSec,dt/kReadoutStageSec);
        applyReadoutStage(readoutStage);
        character.step(dt,roll,pitch,jolt);
        s.eyeFloatX=character.x+character.gazeX;s.eyeFloatY=character.y+character.gazeY;
        ui::EyeRenderState eyeState{};
        eyeState.mode       = ui::EyeMode::Home;
        eyeState.renderPath = ui::EyeRenderPath::DirectBand;
        eyeState.flags      = character.contact ? ui::kEyeFlagContact : 0u;
        eyeState.gazeX      = s.eyeFloatX;
        eyeState.gazeY      = s.eyeFloatY;
        eyeState.squeeze    = character.squeeze;
        eyeState.elapsedMs  = nowMs;
        ui::eyeRenderer()->update(eyeState, static_cast<uint32_t>(dt * 1000.f));
        const bool settling=character.squeeze<.95f || character.now-character.lastMove>=.18f;
        const bool strong=character.unmoored && character.agitation>=1.6f;
        services::vibration::dizzyFeedback(dizzy.update(nowMs,strong,settling));

        render::serviceEyesShellTick(s);
        // Bottom hint follows the actual agent transport during warmup, but
        // recording is allowed before the socket is ready because audio buffers
        // locally. Do not leave "Connecting..." pinned forever when WiFi is up
        // and the user can start a buffered recording.
        const bool ready = flow::isTransportReady();
        if (ready && !sConnWasReady) sConnReadyAtMs = nowMs;
        sConnWasReady = ready;

        const bool wifiReady = (hal::wifi::connected() && !hal::wifi::suspended()) ||
                               services::agent_transport::relayAvailable();
        int hintMode = 0;
        if (ready) {
            hintMode = ((nowMs - sConnReadyAtMs) < 2000u) ? 2 : 0;
        } else if (!wifiReady || (uint32_t)(nowMs - sConnHintEnterMs) < kConnHintWarmupMs) {
            hintMode = 1;
        }
        render::paintHomeConnStatus(hintMode == 0 ? 3 : hintMode);
    }
}

void onInput(AgentState& s, hal::input::InputEvent ev) {
    using ET = hal::input::EventType;
    // C is reserved for wake/hold-to-sleep on Home; a short tap does nothing.
    if (ev.type == ET::ButtonC_Tap) {services::vibration::suppressInputFeedback();return;}

    if (ev.type == ET::Scroll && ev.delta != 0) {
        NavHandler::instance().push(&apps::menu::app);
        return;
    }
    if (ev.type == ET::ButtonA_Tap) {
        services::notifyUserActivity();
        NavHandler::instance().push(&apps::voice_recorder::app);
        return;
    }
    if (ev.type == ET::ButtonB_Tap) {
        NavHandler::instance().push(&apps::cine_camera::app);
        return;
    }
}

bool onChord(AgentState& s) {
    // A+B: hold to ask one thing (push-to-talk, ends when BOTH are released),
    // tap for agent mode. The talk-start cue plays now; onTick decides.
    (void)s;
    return flow::beginTurnGesture();
}

void tickScreen(uint32_t nowMs) {
    // Time spent in the transition is not a physics step. Resume gravity
    // from the last drawn frame rather than integrating the entire animation.
    if (motion::tick(flow::state(),nowMs)) motionAt=nowMs;
    else onTick(flow::state(), nowMs);
    serviceScreenTick(nowMs);
}

void inputScreen(hal::input::InputEvent ev) {
    // The "files from another account" sheet drawn over Home takes every control
    // while it is open; the eyes keep animating and do not react.
    if (apps::media_adoption::homeInput(ev)) return;
    prepareScreenInput(ev);
    onInput(flow::state(), ev);
}

bool chordScreen() {
    if (apps::media_adoption::homeSheetOpen()) return true;  // no talk turn under the sheet
    return onChord(flow::state());
}

}  // namespace

void stopEyesFeedback(){
    render::resetHomeReadout(false);
    dizzy=core::haptic::DizzyFeedback{};
    services::vibration::dizzyFeedback(false);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    testShakeUntil=0;
#endif
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
bool testEyesShake(uint32_t duration){
    if(!duration || duration>10000 || NavHandler::instance().top()!=&app || app.currentScreen!=&kScreenEyes)return false;
    testShakeUntil=millis()+duration;return true;
}
#endif

void prepareEyesView(AgentState& s) {
    stopEyesFeedback();
    character=ui::home_motion::Model{};motionAt=millis();gravityReady=false;
    // Re-entry with a readout running starts with the room already made.
    readoutStage=render::homeReadoutActive()?1.f:0.f;
    applyReadoutStage(readoutStage);
    character.y=character.restY;
    render::resetHomeReadout(true);
    ui::home_eyes::setHomeMotion(0,false);
    // paintEyesHomeStatic already resets physics fields and offset to (0,0).
    render::paintEyesHomeStatic(s);
    s.miniEyesOpen = true;
    sConnHintEnterMs = millis();
    sConnReadyAtMs = 0;
    sConnWasReady = false;
}

const ::scene::Screen kScreenEyes = {
    /*name   */ "Eyes",
    /*onEnter*/ enterEyesScreen,
    /*onExit */ stopEyesFeedback,
    /*onTick */ tickScreen,
    /*onInput*/ inputScreen,
    /*onChord*/ chordScreen,
    /*onDraw */ nullptr,
    /*id     */ "eyes",
    /*builder*/ render::buildEyesScene,
    &screen_chrome_layout::kKamiEyesTopBarColor,
};

}  // namespace agent
}  // namespace apps
