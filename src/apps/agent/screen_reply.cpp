#include "services/agent_speech.h"
#include "sfx/product_sounds.h"
#include "services/agent_transport.h"
#include "apps/agent/agent_motion.h"
#include "config/screen_chrome_layout.h"
#include "apps/agent/agent_screens.h"

#include <Arduino.h>
#include <esp_random.h>

#include "apps/agent/agent_config.h"
#include "apps/agent/agent_flow.h"
#include "apps/agent/agent_emotion.h"
#include "apps/agent/agent_render.h"
#include "core/str_utils.h"
#include "hal/hal_input.h"
#include "ui/agent_conversation.h"
#include "ui/kami_reply_renderer.h"
#include "ui/reply_renderer.h"

namespace apps {
namespace agent {

namespace {

// Streamed text is readable immediately. The wheel scrolls measured lines;
// A/B preserve existing segment navigation and the chord starts a follow-up.
void scheduleNextMiniBlink(AgentState& s, uint32_t nowMs) {
    s.miniBlinkMs = nowMs + cfg::agent::kMiniBlinkMinOpenMs +
                    (esp_random() % (cfg::agent::kMiniBlinkMaxOpenMs -
                                     cfg::agent::kMiniBlinkMinOpenMs));
}

void onEnter(AgentState& s) {
    render::computeDialogueLayout(s);
    ui::resetReplyRenderState();
    if(s.restoringReply){
        s.restoringReply=false;s.followReply=false;s.viewInit=false;s.replyDoneCue=true;
        s.miniEyesOpen=true;scheduleNextMiniBlink(s,millis());
        motion::cancel();render::paintReplyShell(s);
        render::snapTypewriterToView(s);render::paintReplyText(s);return;
    }
    s.msgIndex      = 0;
    s.scrollLines   = 0;
    // Keep the opening words readable as live chunks arrive. Explicitly
    // scrolling to the bottom opts into following subsequent text.
    s.followReply = false;
    s.replyDoneCue = false;
    s.replyPainted = s.replyRevision;
    render::resetTypewriter(s);

    s.miniEyesOpen = true;
    scheduleNextMiniBlink(s, millis());

    motion::cancel();
    render::paintReplyShell(s);
}

void onExit(AgentState& /*s*/) {
}

void onTick(AgentState& s, uint32_t nowMs) {
    flow::pollCompletion();
    services::agent_speech::tick(nowMs);
    if(flow::serviceTurnGesture(nowMs))return;
    if(flow::continueHandsFree())return;
    if(flow::showInboxReply())return;

    if(s.stage!=Stage::Reply || motion::tick(s,nowMs))return;
    render::serviceTypewriter(s, nowMs);
    flow::pollReturnHomeAfterReply(nowMs, render::typewriterRevealed(s));
    if (s.stage != Stage::Reply) return;
    const auto expression=emotion::snapshot(s.msgIndex);
    if(expression.revision!=s.miniEmotionRevision||s.msgIndex!=s.miniEmotionSegment)
        render::paintMiniEyes(s);
    // Push-to-talk turn finished and fully shown: "your turn" water drop.
    if(!s.replyDoneCue && !s.continuous && !flow::isSessionActive() && render::typewriterRevealed(s)) {
        s.replyDoneCue=true;
        if(!services::agent_speech::busy()) flow::cue((uint8_t)sfx::product::Sound::WaterDrop);
    }
}

// ── Scroll helpers ──────────────────────────────────────────────────────────

int measureSegmentLines(const AgentState& s, const char* text) {
    if (!text || !text[0] || s.agentTextW <= 0) return 0;
    ui::ReplyModel model{};
    model.kind            = render::typewriterInProgress(s) ? ui::ReplyKind::Streaming
                                                            : ui::ReplyKind::Answer;
    model.streamingActive = (model.kind == ui::ReplyKind::Streaming);
    model.bodyText        = text;
    model.revision        = s.replyRevision;
    const int16_t px = ui::replyRenderer()->measureHeight(model, (int16_t)s.agentTextW);
    if (px <= 0) return 0;
    const int pitch = s.agentLineH > 0 ? s.agentLineH : ui::agent_conversation::pitch;
    return (px + pitch - 1) / pitch;
}

bool scrollByLines(AgentState& s, int delta) {
    if(s.documentVisible && s.documentText) {
        const int maximum=std::max(0,ui::agent_conversation::count(s.documentText)-ui::agent_conversation::documentRows(false));
        const int next=std::max(0,std::min(maximum,s.documentScroll+delta));
        (void)ui::replyRenderer()->handleScroll((int16_t)delta);
        s.documentScroll=next;
        render::paintReplyText(s);return true;
    }
    if (delta == 0)                       return false;
    if (s.agentTextW <= 0)                 return false;
    if (s.conv.segmentCount() <= 0)        return false;
    if (!s.conv.ensure())                  return false;

    // Compute the highest valid scrollLines value for the current segment via
    // the active IReplyRenderer so swapped renderers control layout metrics.
    int maxStart = 0;
    if (s.msgIndex >= 0 && s.msgIndex < s.conv.segmentCount()) {
        const char* seg = s.conv.segment(s.msgIndex);
        if (seg && seg[0]) {
            core::str::utf8LossyToAscii(seg, s.conv.wrapScratch(),
                                        s.conv.wrapScratchSize());
            const int n = measureSegmentLines(s, s.conv.wrapScratch());
            maxStart = (n > s.agentMaxLines) ? (n - s.agentMaxLines) : 0;
        }
    }

    // Scroll is single-segment now: clamp to [0, maxStart]. Crossing into the
    // next/previous segment is done explicitly via B (forward) or A
    // (back) — see onInput below.
    int ns = s.scrollLines + delta;
    if (ns < 0)        ns = 0;
    if (ns > maxStart) ns = maxStart;
    s.followReply=ns==maxStart;
    if (ns == s.scrollLines) return false;
    s.scrollLines = ns;
    (void)ui::replyRenderer()->handleScroll((int16_t)delta);
    render::snapTypewriterToView(s);
    render::paintReplyText(s);
    return true;
}

bool advancePage(AgentState& s) {
    if (s.conv.segmentCount() > 1 && s.msgIndex + 1 < s.conv.segmentCount()) {
        const int next = s.msgIndex + 1;
        s.msgIndex = next;
        s.scrollLines = 0;
        s.followReply=false;
        render::snapTypewriterToView(s);
        render::paintReplyText(s);
        return true;
    }

    return false;
}

void onInput(AgentState& s, hal::input::InputEvent ev) {
    flow::keepReply();
    using ET = hal::input::EventType;
    if(ev.type==ET::Scroll || ev.type==ET::ButtonA_Tap || ev.type==ET::ButtonB_Tap)
        motion::completeReply(s);

    if (ev.type == ET::ButtonC_Tap) return;   // C keeps its OS meaning only
    if (ev.type == ET::Scroll && ev.delta != 0) {
        scrollByLines(s, ev.delta);
        return;
    }
    if(s.documentVisible && (ev.type==ET::ButtonA_Tap || ev.type==ET::ButtonB_Tap)) {
        s.documentVisible=false;render::paintReplyShell(s);return;
    }
    if (ev.type == ET::ButtonA_Tap) {
        // During onboarding Talk, A exits immediately to Home from any segment.
        // Otherwise A goes BACK through segments and exits on the first segment.
        if (s.onboardingTalk || s.msgIndex == 0) {
            flow::returnToHome();
        } else {
            s.msgIndex--;
            s.scrollLines = 0;
            s.followReply=false;
            render::snapTypewriterToView(s);
            render::paintReplyText(s);
        }
        return;
    }
    if (ev.type == ET::ButtonB_Tap) {
        // B is Next, then Exit on the last of several pages once Kami has
        // finished sending. One page: B has no label and does nothing.
        // Onboarding Talk keeps its own "Press A to continue" contract.
        if (advancePage(s)) return;
        if (s.onboardingTalk || (s.conv.segmentCount() > 1 && !flow::isSessionActive())) flow::returnToHome();
        return;
    }
}

bool onChord(AgentState& s) {
    // Follow-up: hold for push-to-talk, tap for agent mode (decided in onTick).
    (void)s;
    return flow::beginTurnGesture();
}

void enterScreen() {
    onEnter(flow::state());
}

void exitScreen() {
    onExit(flow::state());
}

void tickScreen(uint32_t nowMs) {
    onTick(flow::state(), nowMs);
    serviceScreenTick(nowMs);
}

void inputScreen(hal::input::InputEvent ev) {
    prepareScreenInput(ev);
    onInput(flow::state(), ev);
}

bool chordScreen() {
    return onChord(flow::state());
}

}  // namespace

// External accessors used by agent_app for legacy public API.

bool replyScrollByLines(int delta) {
    return scrollByLines(flow::state(), delta);
}

bool replyAdvancePage() {
    return advancePage(flow::state());
}

const ::scene::Screen kScreenReply = {
    /*name   */ "Reply",
    /*onEnter*/ enterScreen,
    /*onExit */ exitScreen,
    /*onTick */ tickScreen,
    /*onInput*/ inputScreen,
    /*onChord*/ chordScreen,
    /*onDraw */ nullptr,
    /*id     */ "reply",
    /*builder*/ render::buildReplyScene,
    &screen_chrome_layout::kKamiReplyTopBarColor,
};

}  // namespace agent
}  // namespace apps
