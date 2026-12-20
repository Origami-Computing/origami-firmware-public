#include "assets/reaction_pixels.h"
#include "services/agent_transport.h"
#include "ui/agent_conversation.h"
#include "services/agent_speech.h"
#include "services/agent_latency.h"
#include "ui/default_font_metrics.h"
#include "apps/agent/agent_motion.h"
#include "services/agent_voice.h"
#include "apps/agent/agent_render.h"

#include <Arduino.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdio.h>

#include "apps/agent/agent_config.h"
#include "apps/agent/agent_flow.h"
#include "apps/agent/agent_emotion.h"
#include "apps/agent_app.h"
#include "config/app_config.h"
#include "config/agent_layout.h"
#include "config/ui_layout.h"
#include "config/ui_theme.h"
#include "core/memory.h"
#include "core/str_utils.h"
#include "hal/hal_display.h"
#include "sfx/sfx.h"
#include "sfx/sfx_typewriter.h"
#include "sfx/product_sounds.h"
#include "ui/agent_overlays.h"
#include "ui/dialogue_box.h"
#include "ui/home_eyes.h"
#include "ui/home_readout.h"
#include "services/countdown.h"
#include "services/stopwatch.h"
#include "ui/agent_transition_motion.h"
#include "ui/kami_motion.h"
#include "ui/scene.h"
#include "ui/text_wrap.h"
#include "ui/kami_dialogue.h"
#include "assets/kami_dialogue.h"
#include "assets/boot_double_blink_kami.h"
#include "ui/alpha_bitmap.h"
#include "ui/color.h"
#include "ui/listening_style.h"
#include "ui/reply_renderer.h"

namespace apps {
namespace agent {
namespace render {

static inline TFT_eSPI& T() { return hal::display::tft(); }
static inline int       scrW() { return T().width(); }
static inline int       scrH() { return T().height(); }

void buildEyesScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
    scene.clear();
    scene.addRect("eyes.sprite",
                  {HOME_SCREEN_PUSH_X, HOME_SCREEN_PUSH_Y, HOME_SCREEN_W, HOME_SCREEN_H},
                  TFT_WHITE, 0, 0);
    scene.addRect("eyes.frame",
                  {HOME_SCREEN_PUSH_X, HOME_SCREEN_PUSH_Y, HOME_SCREEN_W, HOME_SCREEN_FRAME_H},
                  kUiFg, 12, 1);
    scene.addRect("eyes.band",
                  {HOME_SCREEN_PUSH_X, (int16_t)(HOME_SCREEN_PUSH_Y + HOME_SCREEN_BAND_OFFSET),
                   HOME_SCREEN_W, HOME_SCREEN_BAND_H},
                  kUiBg, 0, 2);
    scene.addLabel("layout.constants", {8, (int16_t)(height - 18), (int16_t)(width - 16), 12},
                   "Eye sprite layout", kUiMuted, kUiBg, 1,
                   ui::scene::TextAlign::TopLeft, 3);
}

// Tooling previews mirror the full-panel conversation layout (no status bar).
void buildRecordingScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
    scene.clear();
    scene.addRect("conversation.bg",{0,0,width,height},kUiBg,0,0);
    scene.addRect("conversation.eyes",{40,40,200,116},kUiBg,0,1);
    scene.addLabel("conversation.line",{24,196,232,20},"Listening...",kUiMuted,kUiBg,2,ui::scene::TextAlign::TopCenter,2);
}

void buildThinkingScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
    scene.clear();
    scene.addRect("conversation.bg",{0,0,width,height},kUiBg,0,0);
    scene.addRect("conversation.eyes",{40,40,200,116},kUiBg,0,1);
    scene.addLabel("conversation.line",{24,196,232,20},"Your words stay here, dimmed",kUiMuted,kUiBg,2,ui::scene::TextAlign::TopCenter,2);
}

void buildReplyScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
    scene.clear();
    scene.addRect("conversation.bg",{0,0,width,height},kUiBg,0,0);
    scene.addRect("conversation.eyes",{100,16,80,48},kUiBg,0,1);
    scene.addLabel("conversation.reply",{24,84,232,120},"Replies appear as they arrive",kUiFg,kUiBg,2,ui::scene::TextAlign::TopLeft,2);
}

void buildErrorScene(ui::scene::Scene& scene, int16_t width, int16_t height) {
    scene.clear();
    const auto kind=flow::state().noticeKind;
    scene.addRect("error.bg", {0,kSystemStatusBarH,width,(int16_t)(height-kSystemStatusBarH)},kUiBg,0,0);
    if(const char* title=notice::title(kind))scene.addLabel("error.title",{36,70,208,16},title,ui::agent_conversation::kLive,kUiBg,2,ui::scene::TextAlign::TopLeft,1);
    scene.addLabel("error.text",{36,90,208,110},notice::message(kind),kUiFg,kUiBg,2,ui::scene::TextAlign::TopLeft,1);
    scene.addLabel("error.footer",{36,224,208,12},notice::hint(kind),kUiFg,kUiBg,1,ui::scene::TextAlign::TopLeft,1);
}

static void publishEyesRuntimeScene(AgentState& s) {
    ui::scene::Scene& scene = ui::scene::scratchScene();
    scene.clear();
    ui::scene::setCurrentScene(&scene);

    int x = 0, y = kSystemStatusBarH, w = scrW(), h = scrH() - kSystemStatusBarH;
    (void)ui::home_eyes::currentFrameBounds(T(), &x, &y, &w, &h);

    ui::scene::Node* bg = scene.addRect(
        "eyes.bg",
        {0, kSystemStatusBarH, (int16_t)scrW(), (int16_t)(scrH() - kSystemStatusBarH)},
        TFT_WHITE, 0, 0);
    if (bg) bg->visible = false;

    ui::scene::Node* frame = scene.addRect(
        "eyes.frame",
        {(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h},
        TFT_WHITE, 0, 1);
    if (frame) frame->visible = false;

    char offset[40];
    snprintf(offset, sizeof(offset), "offset %d,%d", (int)s.eyeFloatX, (int)s.eyeFloatY);
    ui::scene::Node* info = scene.addLabel(
        "eyes.offset",
        {8, (int16_t)(scrH() - 18), (int16_t)(scrW() - 16), 12},
        offset, kUiMuted, TFT_WHITE, 1, ui::scene::TextAlign::TopLeft, 2);
    if (info) info->visible = false;
}

namespace view = ui::agent_conversation;

// Reply buttons. A goes back a page and exits from the first; B goes forward and
// exits from the last once Kami has finished sending. One page: A Exit only.
const char* const kExit = "Exit";
const char* const kBack = "Back";
const char* const kNext = "Next";
view::Footer replyControls(AgentState& s) {
    view::Footer f;
    f.pages = s.conv.segmentCount(); f.page = s.msgIndex;
    f.a = s.msgIndex > 0 ? kBack : kExit;
    if (s.msgIndex + 1 < f.pages) f.b = kNext;
    else if (f.pages > 1 && !flow::isSessionActive()) f.b = kExit;
    return f;
}

void computeDialogueLayout(AgentState& s) {
    const int rows = view::replyRowsFor(s.onboardingTalk);
    s.agentTextX = view::x; s.agentTextY = view::replyY; s.agentTextW = view::width;
    s.agentMaxLines = rows; s.agentLineH = view::pitch;
    s.agentTextH = rows * view::pitch;
}

// ─── Sprite lifecycle ────────────────────────────────────────────────────────

void releaseChatSprites(AgentState& s) {
    s.spritesReady = false;
    core::memory::freeSprite(s.sprMiniEye);
    core::memory::freeSprite(s.sprDialogue);
    s.sprDialogueW = s.sprDialogueH = 0;
}

// ─── Conversation view ───────────────────────────────────────────────────────
//
// One painter for listening, thinking and replying. compose() decides what the
// panel shows from workflow state; paintConversation() draws the whole panel
// (the status bar is hidden outside Home) and skips frames where nothing
// visible changed. Eye size eases between the listening and reply sizes.

namespace {
enum class Mode : uint8_t { Listening, Thinking, Reply, Answer }; // Answer: one line, big
struct Content {
    Mode mode = Mode::Listening;
    const char* line = nullptr; bool interim = false;
    const char* hint = nullptr;
    const char* reply = nullptr; int scroll = 0, rows = view::replyRows;
    const char* answer = nullptr; int answerPx = 0;
    bool handsFree = false;    // hands-free: top row and the live dot
    bool footer = false; view::Footer controls;
    int page = 0, pages = 0;   // one message per screen
};

constexpr uint32_t kBandFrameMs = 30;       // the sweep and ring: every second pass of a 60 Hz UI loop
constexpr uint32_t kAnswerLiftMs = 300;     // a one-line answer lifts the eyes this quickly
float easeOut(float p) { p = p < 0 ? 0 : p > 1 ? 1 : p; const float q = 1 - p; return 1 - q * q * q; }

// Reply prefix revealed so far; copied into the conversation's wrap scratch so
// the display buffer stays intact. Falls back to the full text if it can't fit.
const char* revealedReply(AgentState& s) {
    s.conv.refreshDisplay(s.msgIndex);
    const char* full = s.conv.displayText();
    const size_t n = strlen(full);
    char* scratch = s.conv.wrapScratch();
    if (s.twRevealLen >= n || !scratch || s.conv.wrapScratchSize() <= s.twRevealLen) return full;
    memcpy(scratch, full, s.twRevealLen); scratch[s.twRevealLen] = 0;
    return scratch;
}

static Content composeView(AgentState& s);
Content compose(AgentState& s) {
    Content c = composeView(s);
    if ((s.eyesUp || (s.onboardingTalk && s.stage == Stage::Reply)) && c.mode == Mode::Answer) {
        // Eyes stay up: a one-line answer becomes ordinary reply text below them.
        c.mode = Mode::Reply; c.reply = c.answer; c.answer = nullptr; c.answerPx = 0;
        c.rows = view::replyRowsFor(s.onboardingTalk, c.handsFree); c.scroll = 0;
    }
    return c;
}
static Content composeView(AgentState& s) {
    using View = AgentState::ConversationView;
    Content c;
    c.rows = view::replyRowsFor(s.onboardingTalk);
    c.handsFree = s.continuous && s.stage == Stage::Recording;
    if (s.stage == Stage::Reply) {
        // Decide on everything received so far, so a short answer keeps the big
        // eyes and a long one moves to the paragraph view as soon as it outgrows.
        s.conv.refreshDisplay(s.msgIndex);
        c.page = s.msgIndex; c.pages = s.conv.segmentCount();
        c.footer = !s.onboardingTalk; c.controls = replyControls(s);
        const int px = s.reaction ? 0 : view::answerPx(s.conv.displayText());
        if (px) {
            c.mode = Mode::Answer; c.answer = revealedReply(s); c.answerPx = px;
            return c;
        }
        c.mode = Mode::Reply;
        c.reply = revealedReply(s);
        const int lines = view::count(c.reply), maxScroll = std::max(0, lines - c.rows);
        if (s.followReply && s.msgIndex == s.conv.segmentCount() - 1) s.scrollLines = maxScroll;
        else if (s.scrollLines > maxScroll) s.scrollLines = maxScroll;
        c.scroll = s.scrollLines;
        return c;
    }
    if (s.stage == Stage::Thinking) {
        c.mode = Mode::Thinking; c.line = s.transcript;
        return c;
    }
    if (s.continuous) {
        // Agent mode: Kami's answer stays until a new turn really starts (the
        // server clears it on input_begin). Stray noise transcripts and rejected
        // turns show only in the bottom row, so the answer never flickers away.
        const bool wordsHeard = s.transcript[0] != 0;
        if (s.conv.anyNonEmpty()) {
            if (s.conversationView == View::Thinking && wordsHeard) {
                c.mode = Mode::Thinking; c.line = s.transcript;
                return c;
            }
            // The page you are on: page 1 first, B for the next one.
            c.pages = s.conv.segmentCount();
            s.msgIndex = std::max(0, std::min(s.msgIndex, c.pages - 1));
            c.page = s.msgIndex;
            s.conv.refreshDisplay(c.page);
            const char* text = s.conv.displayText();
            if (wordsHeard && s.conversationView == View::User) { c.line = s.transcript; c.interim = !s.transcriptFinal; }
            else if (c.pages > 1) {
                c.footer = true; c.controls.page = c.page; c.controls.pages = c.pages;
                if (c.page + 1 < c.pages) c.controls.b = kNext;
            } else c.hint = "Listening...";
            if (const int px = s.reaction ? 0 : view::answerPx(text)) {
                c.mode = Mode::Answer; c.answer = text; c.answerPx = px;
                return c;
            }
            c.mode = Mode::Reply; c.reply = text; c.rows = view::replyRowsFor(s.onboardingTalk, true);
            const int maxScroll = std::max(0, view::count(text) - c.rows);
            if (s.listeningReplyFollowTail) s.previousScrollLines = maxScroll;
            s.previousScrollLines = std::min(s.previousScrollLines, maxScroll);
            c.scroll = s.previousScrollLines;
            return c;
        }
        if (s.conversationView == View::Thinking) {
            c.mode = Mode::Thinking; c.line = s.transcript;
            return c;
        }
    }
    if (s.transcript[0]) { c.line = s.transcript; c.interim = !s.transcriptFinal; }
    else c.hint = "Listening...";
    return c;
}

float eyeT(const AgentState& s, uint32_t now) {
    const float target = s.viewTarget;
    const float duration = target > 0 ? 380.f : 300.f;
    const float p = easeOut((float)(now - s.viewSinceMs) / duration);
    return s.viewFromT + (target - s.viewFromT) * p;
}

// Every eye view uses the Home renderer's natural blink.
float blinkOpen(uint32_t now) { return ui::home_eyes::isLoaded() ? ui::home_eyes::sharedBlink(now) : 1.f; }
bool blinkClosed(uint32_t now) { return blinkOpen(now) < .5f; }

// Eye travel between the Home size and the reply size reuses the cached Home
// "travel" frames (as staging's agent motion did). kTravelEnd is how far along
// that path the reply size sits; the small resting eyes match its last frame.
// The one small eye size is shared with documents and the host previews.
using view::kTravelEnd; using view::kSmallNominal; using view::kSmallSpacing; using view::kSmallCenterY;
float travelOffsetY(float a) { return kSmallCenterY - (127.f - 75.f * kTravelEnd) * (a / kTravelEnd); }

void paintDocument(AgentState& s, uint32_t now, bool force) {
    using View = AgentState::ConversationView;
    const bool showingReply = s.conversationView == View::Reply && s.conv.anyNonEmpty();
    const uint32_t sig = 0x9e3779b9u ^ (uint32_t)s.documentScroll * 131u ^ s.replyRevision * 40503u ^
                         s.transcriptRevision * 2654435761u ^ (uint32_t)s.conversationView * 7u ^ (s.documentPreview ? 1u : 0u);
    if (!force && sig == s.viewSignature) return;
    if (!force && now - s.viewPaintMs < 30u) return;
    const auto pose = emotion::snapshot(s.msgIndex).pose;
    view::documentEyes(T(), pose, blinkClosed(now) ? .12f : 1.f);
    if (s.continuous) {
        s.conv.refreshDisplay(std::max(0, s.conv.segmentCount() - 1));
        const char* live = showingReply ? s.conv.displayText()
                         : s.conversationView == View::User && s.transcript[0] ? s.transcript : "Listening...";
        if (!live) live = "";
        if (strlen(live) > 140) live += strlen(live) - 140;
        char footer[160];
        snprintf(footer, sizeof(footer), "%s: %.145s", showingReply ? "Kami" : "You", live);
        ui::ReplyModel docModel{};
        docModel.kind            = ui::ReplyKind::Document;
        docModel.streamingActive = s.documentPreview;
        docModel.truncated       = s.documentTruncated;
        docModel.dirty           = true;
        docModel.title           = s.documentTitle;
        docModel.bodyText        = s.documentText;
        docModel.footerText      = footer;
        docModel.scrollY         = (int16_t)s.documentScroll;
        docModel.maxScrollY      = (int16_t)std::max(0, view::count(s.documentText) - 2);
        docModel.revision        = s.replyRevision;
        docModel.surface         = &T();
        (void)ui::replyRenderer()->render(docModel, 0, 80, 280, 160);
    } else {
        ui::ReplyModel docModel{};
        docModel.kind            = ui::ReplyKind::Document;
        docModel.streamingActive = s.documentPreview;
        docModel.truncated       = s.documentTruncated;
        docModel.dirty           = true;
        docModel.title           = s.documentTitle;
        docModel.bodyText        = s.documentText;
        docModel.scrollY         = (int16_t)s.documentScroll;
        docModel.maxScrollY      = (int16_t)std::max(0, view::count(s.documentText) - 4);
        docModel.revision        = s.replyRevision;
        docModel.surface         = &T();
        (void)ui::replyRenderer()->render(docModel, 0, 80, 280, 160);
    }
    hal::display::markDirty(0, 240);
    s.viewSignature = sig; s.viewPaintMs = now; s.viewInit = false;
    s.transcriptPainted = s.transcriptRevision; s.replyPainted = s.replyRevision;
}
}  // namespace

// The bottom row: your words, the hint, the buttons and, hands-free, the live dot.
// It is the only text that animates (the light sweep and the ring), so it can be
// repainted alone over its own strip.
static bool bandAnimates(const Content& c) { return c.mode == Mode::Thinking || c.handsFree; }
#ifdef ORIGAMI_DEV_SERIAL_INPUT
static uint32_t s_bandPaints = 0;
uint32_t bottomRowPaintsForDevelopment() { return s_bandPaints; }
#endif
static void paintBottom(AgentState& s, const Content& c, uint32_t now) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    ++s_bandPaints;
#endif
    if (c.mode == Mode::Thinking) view::readingLine(T(), c.line, now - s.viewSinceMs);
    else if (c.line) view::line(T(), c.line, c.interim);
    else if (c.hint) view::hint(T(), c.hint);
    if (c.footer) view::footer(T(), c.controls);
    if (c.handsFree) view::liveDot(T(), now);
    s.bandPaintMs = now;
}
static void repaintBottom(AgentState& s, const Content& c, uint32_t now) {
    T().fillRect(0, view::bottomTop, 280, view::bottomH, kUiBg);
    paintBottom(s, c, now);
    hal::display::markDirty(view::bottomTop, view::bottomH);
}
static void paintAnswer(AgentState& s, const Content& c) {
    ui::ReplyModel model{};
    model.kind       = ui::ReplyKind::Answer;
    model.dirty      = true;
    model.bodyText   = c.answer;
    model.revision   = s.replyRevision;
    model.surface    = &T();
    constexpr int top = view::answerBaseline - 24;
    (void)ui::replyRenderer()->render(model, view::x, top, view::width, 32);
    if (c.answer[0]) services::agent_latency::painted(top, top + 32);
}

// Text layer: everything except the eyes. Drawn after the eyes.
static void paintText(AgentState& s, const Content& c, uint32_t now) {
    if (c.handsFree) view::handsFreeRow(T());
    if (c.reply) {
        const bool streaming = (s.stage == Stage::Reply &&
                                s.twRevealLen < strlen(s.conv.displayText()));
        ui::ReplyModel model{};
        model.kind            = streaming ? ui::ReplyKind::Streaming : ui::ReplyKind::Answer;
        model.streamingActive = streaming;
        model.dirty           = true;
        model.bodyText        = c.reply;
        model.scrollY         = (int16_t)c.scroll;
        model.maxScrollY      = (int16_t)std::max(0, view::count(c.reply) - c.rows);
        // Onboarding keeps its "2 of 3" corner marker; everything else uses the dots.
        model.pageIndex       = (uint16_t)c.page;
        model.pageCount       = (uint16_t)(s.onboardingTalk ? c.pages : 1);
        model.revision        = s.replyRevision;
        model.surface         = &T();
        (void)ui::replyRenderer()->render(model, view::x, view::replyY,
                                          view::width, (int16_t)(c.rows * view::pitch));
        if (c.reply[0]) services::agent_latency::painted(view::replyY, view::replyY + c.rows * view::pitch);
    }
    if (c.answer) paintAnswer(s, c);
    paintBottom(s, c, now);
    if (s.onboardingTalk && s.stage == Stage::Reply) view::onboardingTalkFooter(T());
}

// RGB565 baked on white. Draw directly into the existing surface without
// allocating a sprite or decoding a font during a voice turn.
static void reactionIcon(unsigned icon, int cx, int cy, int size) {
    const auto& pixels = ui::reactions::pixels[icon-1];
    uint16_t line[52];
    const bool swap=T().getSwapBytes();
    T().setSwapBytes(true);
    for (int y=0; y<size; ++y) {
        const auto* row = pixels + (y*48/size)*48;
        for (int x=0; x<size; ++x) line[x]=row[x*48/size];
        T().pushImage(cx-size/2, cy-size/2+y, size, 1, line);
    }
    T().setSwapBytes(swap);
}

static constexpr unsigned kReactionLayer=4;
unsigned visibleReaction(const AgentState& s) {
    return s.viewLayer==kReactionLayer ? s.reactionPainted : 0;
}

// The emoji is the only separate object. The same Home rig travels both ways.
void paintReactionReturn(unsigned icon, unsigned age, uint32_t now) {
    const float t=std::min(1.f,age/300.f);
    const float amount=1.f-t*t*(3.f-2.f*t);
    // Erase the outgoing icon before the eyes descend into the same rows.
    T().fillRect(114,174,52,52,kUiBg);
    ui::home_eyes::drawReactionEyes(T(),ui::reactions::poses[icon-1],amount,now);
    const int size=int(48.f*(1.f-std::min(1.f,age/155.f))+.5f);
    hal::display::markDirtyRect(114,174,52,52);
    if(size>=4) reactionIcon(icon,140,200,size);
}

static void paintReaction(AgentState& s, uint32_t now, bool force) {
    if (!s.reactionSince) s.reactionSince=now;
    const uint32_t age=now-s.reactionSince;
    const float open=blinkOpen(now);
    const int size=age<160 ? 24+int(28*easeOut(age/160.f)) :
                   age<250 ? 52-int(4*easeOut((age-160)/90.f)) : 48;
    const float t=std::min(1.f,age/280.f);
    const float amount=t*t*(3.f-2.f*t);
    const uint32_t sig=size*65536u+uint32_t(amount*255)*256u+uint32_t(open*40);
    if (!s.continuous && age>320 && sig==s.viewSignature)
        ui::home_eyes::prepareReactionFrame(ui::reactions::poses[s.reaction-1]);
    if (!force && s.reactionPainted && ((sig==s.viewSignature && (!s.continuous || now-s.viewPaintMs<50)) || now-s.viewPaintMs<16)) return;
    const bool full=force || !visibleReaction(s) || s.continuous;
    if(full) view::clear(T());
    else T().fillRect(114,174,52,52,kUiBg);
    ui::home_eyes::drawReactionEyes(T(),ui::reactions::poses[s.reaction-1],amount,now);
    reactionIcon(s.reaction,140,s.continuous ? 194 : 200,size);
    if (s.continuous) {
        view::handsFreeRow(T());
        view::liveDot(T(),now);
    }
    if(full) hal::display::markDirty(0,240);
    else hal::display::markDirtyRect(114,174,52,52);
    if (!s.reactionPainted) services::agent_latency::painted(170,222);
    s.reactionPainted=s.reaction;
    s.viewPaintMs=now; s.viewSignature=sig; s.viewLayer=kReactionLayer;
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
static bool s_clockHeld = false;
static uint32_t s_heldNow = 0;
void holdClockForDevelopment(bool hold, uint32_t nowMs) { s_clockHeld = hold; s_heldNow = nowMs; }
#endif

void paintConversation(AgentState& s, uint32_t now, bool force) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    if (s_clockHeld) { if (!force) return; now = s_heldNow; }
#endif
    if (s.documentVisible && s.documentText) { paintDocument(s, now, force); return; }
    // Hands-free turns share the recording screen. New speech takes priority
    // immediately, even if the previous tapback has not timed out.
    const bool listening = s.continuous && s.stage==Stage::Recording;
    if (listening && s.reaction && !s.conv.anyNonEmpty() &&
        (s.conversationView==AgentState::ConversationView::User ||
         (s.reactionSince && now-s.reactionSince>=cfg::agent::kReturnHomeAfterHandoffMs))) {
        s.reaction=0;
        force=true;
    }
    if ((s.stage==Stage::Reply || listening) && s.reaction && !s.conv.anyNonEmpty()) {
        paintReaction(s,now,force);
        return;
    }
    const Content c = compose(s);
    const bool raising = c.mode == Mode::Reply && c.reply;
    if (!s.viewInit) {
        s.viewInit = true; s.viewMode = (uint8_t)c.mode; s.viewSinceMs = now;
        s.viewFromT = c.mode == Mode::Reply || s.eyesUp ? 1.f : 0.f; s.levelSmooth = 0; s.viewLayer = 0;
        s.viewTarget = s.viewFromT;
    } else if ((uint8_t)c.mode != s.viewMode) {
        s.viewFromT = eyeT(s, now); s.viewMode = (uint8_t)c.mode; s.viewSinceMs = now;
    }
    // Set after the starting point is captured so the rise still animates.
    if (raising) s.eyesUp = true;
    // Ease from wherever the eyes are whenever the size changes. Once a reply
    // raised them, the eyes stay small for follow-up turns until Home.
    if (const float want = c.mode == Mode::Reply || s.eyesUp ? 1.f : 0.f; want != s.viewTarget) {
        s.viewFromT = eyeT(s, now); s.viewTarget = want; s.viewSinceMs = now;
    }
    const float t = eyeT(s, now);
    const uint32_t age = now - s.viewSinceMs;
    const uint32_t contentSig = (uint32_t)c.mode * 0x45d9f3bu ^ s.transcriptRevision * 2654435761u ^
                                s.replyRevision * 40503u ^ (uint32_t)s.twRevealLen * 97u ^ (uint32_t)c.scroll * 131u ^
                                (s.transcriptFinal ? 0x1000u : 0u) ^ (c.handsFree ? 0x2000u : 0u) ^ (uint32_t)s.msgIndex * 7919u ^
                                (uint32_t)s.conversationView * 0x9e37u ^ (uint32_t)c.pages * 0x51u ^
                                (s.onboardingTalk ? 0x4000u : 0u) ^ (c.controls.b ? (uint32_t)c.controls.b[0] << 20 : 0u);
    const auto pose = c.mode == Mode::Reply || c.mode == Mode::Answer ? emotion::snapshot(s.msgIndex).pose : ui::eye_rig::kPresets[0].pose;
    const bool bandDue = bandAnimates(c) && now - s.bandPaintMs >= kBandFrameMs;
    // The Home eyes take the reply's emotion too, eased by the Home emotion
    // curve (setEmotion ignores a repeat of its current target); listening and
    // thinking are neutral. Custom/shape-only emotions have no preset: neutral.
    {
        const char* wanted = c.mode == Mode::Reply || c.mode == Mode::Answer ? emotion::snapshot(s.msgIndex).name : "neutral";
        if (!ui::home_eyes::setEmotion(wanted)) ui::home_eyes::setEmotion("neutral");
    }

    // The microphone level lifts the eyes slightly: "I hear you" before words arrive.
    float bob = 0;
    if (c.mode == Mode::Listening && s.stage == Stage::Recording) {
        const float level = std::min(1.f, flow::micLevel() / 160.f);
        s.levelSmooth = s.levelSmooth * .7f + level * .3f;
        bob = -3.f * s.levelSmooth;
    }

    if (ui::home_eyes::isLoaded()) {
        // ── Home-size eyes: literally the Home renderer (same blink, motion, frames).
        if (t <= 0.f && c.mode != Mode::Reply && !s.eyesUp) {
            // A one-line answer lifts the eyes clear of it; repaint whole frames while they rise.
            const bool answer = c.mode == Mode::Answer;
            const bool lifting = answer && age < kAnswerLiftMs;
            const bool textChanged = force || lifting || s.viewLayer != 1 || contentSig != s.viewContentSig;
            if (textChanged && !force && now - s.viewPaintMs < (lifting ? 16u : 33u)) return;
            if (textChanged) {
                view::clear(T());
                ui::home_eyes::invalidatePaint();
            }
            bool eyesPainted = false;
            // The lids move with the sweep, in the same frame, so the two share one
            // flush instead of competing for the panel.
            if (c.mode == Mode::Thinking) {
                if (textChanged || bandDue)
                    eyesPainted = ui::home_eyes::drawThinkingEyes(T(), ui::eye_rig::readingLidMix(age), now, !textChanged);
            }
            else
                eyesPainted = ui::home_eyes::drawConversationEyes(
                    T(), 0, bob + (answer ? view::answerLift * easeOut(age / float(kAnswerLiftMs)) : 0.f), now, !textChanged,
                    view::bottomTop);   // never paint into the line / button row
            if (textChanged) {
                paintText(s, c, now);
                hal::display::markDirty(0, 240);
                s.viewLayer = 1; s.viewContentSig = contentSig; s.viewPaintMs = now;
            } else {
                // The eye band can reach the answer's top rows: put them back.
                if (answer && eyesPainted) {
                    T().fillRect(0, view::answerBaseline - 24, 280, 30, kUiBg);
                    paintAnswer(s, c);
                    hal::display::markDirty(view::answerBaseline - 24, 30);
                }
                if (bandDue) repaintBottom(s, c, now);
            }
            s.transcriptPainted = s.transcriptRevision; s.replyPainted = s.replyRevision;
            return;
        }
        // ── Travelling between sizes: the cached travel frames, every frame.
        if (t < 1.f && (t > 0.f || c.mode == Mode::Reply || s.eyesUp)) {
            if (!force && now - s.viewPaintMs < 16u) return;
            const float a = t * kTravelEnd;
            view::clear(T());
            if (!ui::home_eyes::drawTravelEyes(T(), a, 102.f * a, travelOffsetY(a))) {
                view::EyeFrame e; e.t = t; view::eyes(T(), pose, e);
            }
            paintText(s, c, now);
            hal::display::markDirty(0, 240);
            s.viewLayer = 2; s.viewContentSig = contentSig; s.viewPaintMs = now;
            s.transcriptPainted = s.transcriptRevision; s.replyPainted = s.replyRevision;
            return;
        }
    }

    // ── Small resting eyes (reply) or no Home renderer: one full paint per change.
    const float open = blinkOpen(now);
    // Reading your words: the lids deepen and relax as on the large eyes.
    const float lids = c.mode == Mode::Thinking ? ui::eye_rig::readingLidMix(age) : 0.f;
    const auto eyePose = c.mode == Mode::Thinking ? ui::eye_rig::thinkingPose(lids) : pose;
    const uint32_t eyeSig = (uint32_t)(open * 40.f) | (uint32_t)(t * 100.f) << 8 | (uint32_t)(int)(bob * 4 + 64) << 16 |
                            (uint32_t)(lids * 120.f) << 24;
    const uint32_t sig = eyeSig * 31u ^ contentSig;
    if (!force && s.viewLayer == 3 && sig == s.viewSignature) {
        if (bandDue) repaintBottom(s, c, now);
        return;
    }
    if (!force && now - s.viewPaintMs < 16u) return;
    const int eyeH = (int)(kSmallNominal * 91.f / 67.f * 1.3f) + 8, eyeTop = (int)kSmallCenterY - eyeH / 2;
    auto smallEyes = [&] {
        ui::eye_rig::drawRaster(T(), 0, eyeTop, 280, eyeH, eyePose, open, kUiBg, kSmallNominal,
                                0, .5f * bob, false, 255, 0, -1, kSmallSpacing, 1);
    };
    if (!force && s.viewLayer == 3 && contentSig == s.viewContentSig && ui::home_eyes::isLoaded()) {
        // Only the eyes moved (a lid step or a blink): their rectangle fills its own
        // background, so repaint it and the top row that overlaps it, not the panel.
        smallEyes();
        if (c.handsFree) view::handsFreeRow(T());
        hal::display::markDirty(eyeTop, eyeH);
        if (bandDue) repaintBottom(s, c, now);
        s.viewSignature = sig; s.viewPaintMs = now;
        return;
    }
    view::clear(T());
    if (ui::home_eyes::isLoaded()) {
        smallEyes();
    } else {
        view::EyeFrame e; e.t = t; e.open = open; e.offsetY = bob;
        view::eyes(T(), eyePose, e);
    }
    paintText(s, c, now);
    if (s.reaction && ((s.stage==Stage::Reply && s.msgIndex==0) || (listening && c.mode==Mode::Reply))) {
        reactionIcon(s.reaction,209,40,30);
        s.reactionPainted=s.reaction;
    }
    hal::display::markDirty(0, 240);
    s.viewLayer = 3; s.viewSignature = sig; s.viewContentSig = contentSig; s.viewPaintMs = now;
    s.transcriptPainted = s.transcriptRevision; s.replyPainted = s.replyRevision;
}

void paintReplyText(AgentState& s) { paintConversation(s, millis(), true); }

void paintMiniEyes(AgentState& s) {
    // Expression changed: repaint now so the new pose shows without waiting for text.
    s.miniEmotionRevision = emotion::snapshot(s.msgIndex).revision; s.miniEmotionSegment = s.msgIndex;
    paintConversation(s, millis(), true);
}

void beginRecordingView(AgentState& s, uint32_t nowMs) {
    motion::cancel();
    s.miniEyesOpen = true;
    hal::display::setFlushService(serviceMicCaptureEarly);
    s.transcriptPainted = UINT32_MAX;
    paintConversation(s, nowMs, true);
}

bool scrollListeningReply(AgentState& s, int delta) {
    if (s.handsFree && (s.continuous || !s.transcript[0]) && s.documentVisible && s.documentText) {
        const int maximum = std::max(0, view::count(s.documentText) - view::documentRows(s.continuous));
        const int next = std::max(0, std::min(maximum, s.documentScroll + delta));
        if (next == s.documentScroll) {
            const int offset = delta > 0 ? s.documentNextOffset : s.documentOffset > 0 ? std::max(0, s.documentOffset - 4095) : -1;
            if (offset >= 0 && !s.documentPagePending) { s.documentPagePending = true; services::agent_transport::requestDocumentWindow(offset); return true; }
            return false;
        }
        s.documentScroll = next;
        s.transcriptPainted = UINT32_MAX;
        return true;
    }
    // Agent mode scrolls the page on screen.
    if (!delta || !s.continuous || !s.conv.anyNonEmpty()) return false;
    s.conv.refreshDisplay(std::max(0, std::min(s.msgIndex, s.conv.segmentCount() - 1)));
    const int maximum = std::max(0, view::count(s.conv.displayText()) - view::replyRowsFor(s.onboardingTalk, true));
    const int next = std::max(0, std::min(maximum, s.previousScrollLines + delta));
    s.listeningReplyFollowTail = delta > 0 && next == maximum;
    if (next == s.previousScrollLines) return false;
    s.previousScrollLines = next;
    s.transcriptPainted = UINT32_MAX;
    return true;
}

bool nextListeningPage(AgentState& s) {
    if (!s.continuous || s.documentVisible || s.msgIndex + 1 >= s.conv.segmentCount()) return false;
    ++s.msgIndex;
    s.previousScrollLines = 0; s.listeningReplyFollowTail = false;
    s.transcriptPainted = UINT32_MAX;
    return true;
}

void paintRecordingBorder(AgentState& s, uint32_t nowMs, bool clear) {
    if (clear) { hal::display::setFlushService(nullptr); return; }
    paintConversation(s, nowMs, false);
}

void paintReplyShell(AgentState& s) {
    computeDialogueLayout(s);
    paintConversation(s, millis(), true);
}

// ─── Recording dot ───────────────────────────────────────────────────────────

void paintRecDot(AgentState& s, AgentState::RecDot mode, uint32_t nowMs) {
    (void)mode; (void)nowMs;
    s.recDotMode = AgentState::RecDot::Off;
}

// ─── Thinking shell ──────────────────────────────────────────────────────────

void paintThinkingShell(AgentState& s, uint8_t dotPhase) {
    s.thinkDotPhase = dotPhase % 3;
    paintConversation(s, millis(), false);
}

// ─── Home timekeeping readout ────────────────────────────────────────────────
// Painted only when its text or dial step changes (at most ~1 Hz, plus the
// dial's fine steps). The eyes are clipped above kBandTop while it shows.

static bool s_readoutShown = false, s_readoutStale = true;
static ui::home_readout::Key s_readoutKey{};

static ui::home_readout::Readout currentReadout() {
    namespace hr = ui::home_readout;
    hr::Readout r;
    const auto timer = services::countdown::snapshot();
    if (timer.state == services::countdown::TimerState::Running ||
        timer.state == services::countdown::TimerState::Paused) {
        r.countdown.state = timer.state == services::countdown::TimerState::Running
                                ? hr::Countdown::State::Running : hr::Countdown::State::Paused;
        r.countdown.remainingSec = timer.remaining;
        r.countdown.cycleSec = timer.cycleDuration ? timer.cycleDuration : timer.duration;
    }
    const auto watch = services::stopwatch::snapshot(millis());
    r.stopwatch.running = watch.running;
    r.stopwatch.lapCount = watch.lapCount;
    r.stopwatch.totalMs = watch.elapsedMs;
    r.stopwatch.lapMs = watch.currentLapMs;
    return r;
}

bool homeReadoutActive() { return currentReadout().active(); }

#ifdef ORIGAMI_DEV_SERIAL_INPUT
void printHomeReadout() {
    const auto r = currentReadout();
    Serial.printf("[home-readout] layout=%s shown=%u countdown=%u remaining=%lu cycle=%lu "
                  "stopwatch=%u laps=%u total_ms=%lu lap_ms=%lu\n",
                  ui::home_readout::name(ui::home_readout::layout(r)), s_readoutShown,
                  (unsigned)r.countdown.state, (unsigned long)r.countdown.remainingSec,
                  (unsigned long)r.countdown.cycleSec, r.stopwatch.running, r.stopwatch.lapCount,
                  (unsigned long)r.stopwatch.totalMs, (unsigned long)r.stopwatch.lapMs);
}
#endif

void resetHomeReadout(bool homeVisible) {
    s_readoutStale = true;
    if (homeVisible) return;
    s_readoutShown = false;
    ui::home_eyes::setReadoutFloor(0);
    ui::home_eyes::setVerticalTravel(-23.25f, 23.25f);
}

void paintEyesHomeStatic(AgentState& s) {
    const uint32_t paintStartUs = micros();
    releaseChatSprites(s);

    // Reset physics so eyes start centered on every entry to the home screen.
    s.eyeFloatX   = 0.f;
    s.eyeFloatY   = 0.f;
    ui::home_eyes::setEyeOffset(0, 0);

    // Clear AND invalidate every content row on scene entry. Raw sprite writes
    // alone leave menu/reply rows on the panel when only the eyes are flushed.
    // Do this before allocation/session setup so a failed setup is clean too.
    hal::display::clearContentArea(kUiBg);

    if (ui::home_eyes::isLoaded() && ui::home_eyes::isProcedural()) {
        ui::home_eyes::endSession();
    }
    hal::display::releaseSpiForSd();

    const uint32_t sessionStartUs = micros();
    const bool sessionReady = ui::home_eyes::beginSession(T());
    ui::home_eyes::setEmotion("neutral", true);   // a reply's emotion never follows you Home
    Serial.printf("[boot-timing] event=home_eye_begin_session_return elapsed_us=%lu ready=%d\n",
                  (unsigned long)(micros() - sessionStartUs), sessionReady ? 1 : 0);
    if (sessionReady) {
        if (!ui::home_eyes::isProcedural() &&
            ui::home_eyes::numFrames() < HOME_SCREEN_NUM_FRAMES) {
            (void)ui::home_eyes::upgradeToFullSession(T());
        }
        if (ui::home_eyes::isProcedural()) {
            ui::home_eyes::resetProceduralPaintState(0);
        }
        const uint32_t drawStartUs = micros();
        ui::home_eyes::drawFrame(T(), 0, 0);
        Serial.printf("[boot-timing] event=home_eye_draw_ready draw_us=%lu total_paint_us=%lu\n",
                      (unsigned long)(micros() - drawStartUs),
                      (unsigned long)(micros() - paintStartUs));
    }
    ui::home_eyes::resetShellBlink();
    publishEyesRuntimeScene(s);
}

void serviceEyesShellTick(AgentState& s) {
    namespace hr = ui::home_readout;
    const auto readout = currentReadout();
    const bool active = readout.active();
    if (!active && s_readoutShown) {
        // Band first, so the eyes regain these rows on a clean background.
        T().fillRect(0, hr::kBandTop, scrW(), scrH() - hr::kBandTop, kUiBg);
        hal::display::markDirty(hr::kBandTop, scrH() - hr::kBandTop);
        s_readoutShown = false;
    }
    ui::home_eyes::setReadoutFloor(active ? hr::kBandTop : 0);
    ui::home_eyes::setEyeOffset(s.eyeFloatX, s.eyeFloatY);
    ui::home_eyes::serviceEyesShell(T(), 0);
    if (active) {
        const auto key = hr::key(readout);
        if (s_readoutStale || !s_readoutShown || key != s_readoutKey) {
            hr::paint(T(), readout);
            hal::display::markDirty(hr::kBandTop, scrH() - hr::kBandTop);
            s_readoutKey = key;
            s_readoutShown = true;
            s_readoutStale = false;
        }
    }
    publishEyesRuntimeScene(s);
}

void paintHomeConnStatus(int mode) {
    // Keep transport warmup state off the home screen; the eyes remain the only
    // persistent content there. Recording and connection behavior are unchanged.
    (void)mode;
}

void paintError(AgentState& s) {
    releaseChatSprites(s);
    ui::paintKamiNotice(T(), s.noticeKind, kSystemStatusBarH, s.onboardingTalk);
}

// ─── Reply reveal ────────────────────────────────────────────────────────────
//
// The reveal chases the received text instead of gating it: the first chunk
// paints one character at once, then text appears at a natural rate and never
// lags more than kRevealMaxLag characters behind what has arrived. Typing ticks
// play at most every kTypingCueMs while it moves, only when the microphone is
// closed and Kami is not speaking.

bool typewriterInProgress(const AgentState& s) {
    if (s.stage != Stage::Reply) return false;
    const char* text = s.conv.displayText();
    return text && s.twRevealLen < strlen(text);
}

void resetTypewriter(AgentState& s) {
    s.twRevealLen = 0;
    s.twLastMs    = millis();
}

void snapTypewriterToView(AgentState& s) {
    s.conv.refreshDisplay(s.msgIndex); s.twRevealLen = strlen(s.conv.displayText());
}

bool typewriterRevealed(AgentState& s) {
    if (s.stage != Stage::Reply) return false;
    s.conv.refreshDisplay(s.msgIndex);
    return s.twRevealLen >= strlen(s.conv.displayText());
}

static bool typingCueAllowed(const AgentState& s) {
    return !s.continuous && !services::agent_speech::enabled() && !services::agent_speech::busy() &&
           !services::agent_voice::isCapturing();
}

void serviceTypewriter(AgentState& s, uint32_t nowMs) {
    if (s.stage != Stage::Reply) return;
    s.conv.refreshDisplay(s.msgIndex);
    const char* full = s.conv.displayText();
    const size_t target = strlen(full);
    if (s.twRevealLen > target) s.twRevealLen = target;
    if (s.twRevealLen < target) {
        const uint32_t elapsed = nowMs - s.twLastMs;
        if (s.twRevealLen == 0 || elapsed >= cfg::agent::kRevealCharMs) {
            const size_t step = s.twRevealLen == 0 ? 1 : std::max<size_t>(1, elapsed / cfg::agent::kRevealCharMs);
            if (target - s.twRevealLen > cfg::agent::kRevealMaxLag) s.twRevealLen = target - cfg::agent::kRevealMaxLag;
            s.twRevealLen = std::min(target, s.twRevealLen + step);
            s.twLastMs = nowMs;
            if ((unsigned char)full[s.twRevealLen - 1] > ' ' && typingCueAllowed(s) &&
                nowMs - s.typingCueMs >= cfg::agent::kTypingCueMs &&
                sfx::product::play(sfx::product::Sound::Typing)) s.typingCueMs = nowMs;
        }
    }
    paintConversation(s, nowMs, false);
}

}  // namespace render
}  // namespace agent
}  // namespace apps
