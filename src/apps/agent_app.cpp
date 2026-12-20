#include "core/secrets.h"
#include "ui/reaction_keys.h"
#include "services/agent_speech.h"
#include "services/onboarding_progress.h"
#include "services/agent_voice.h"
#include "services/agent_transport.h"
// agent_app.cpp — Kami app coordinator.
//
// Coordinates app workflow and view entry around the NavHandler-managed
// lifecycle. Rendering and operational implementation are delegated:
//
//   • Per-screen rendering / event handling → src/apps/agent/screen_*.cpp
//   • Cross-screen flow (record, send, return-to-home) → agent_flow.cpp
//   • PSRAM diagnostics / sprite alloc → core::memory
//   • Persistent WebSocket PCM/reply streaming → services/agent_transport.cpp
//
// Tweakable knobs live in include/apps/agent/agent_config.h.
// Shared state lives in include/apps/agent/agent_state.h.
//
// External callers (main_menu.cpp and tooling) interact
// only via the functions declared in include/apps/agent_app.h.

#include "apps/agent_app.h"
#include "apps/media_adoption_app.h"
#include "apps/menu_app.h"
#include "nav_handler.h"

#include <Arduino.h>

#include "app.h"
#include "apps/agent/agent_config.h"
#include "apps/agent/agent_flow.h"
#include "apps/agent/agent_emotion.h"
#include "apps/agent/agent_render.h"
#include "apps/agent/agent_screens.h"
#include "ui/kami_motion.h"
#include "core/memory.h"
#include "scene/screen.h"
#include "sfx/sfx_typewriter.h"
#include "ui/listening_style.h"
#include "apps/agent/agent_motion.h"
#include "nav_handler.h"
#include "sfx/sfx.h"


// The Agent's socket task takes internal RAM that phone setup needs for Wi-Fi
// beside BLE; wait until a network exists and onboarding has finished.
static bool transportAllowed() {
    return core::secrets::wifiNetworkCount() > 0 && services::onboarding_progress::load().completed;
}

namespace apps {
namespace agent {

// ─── Convenience accessor ────────────────────────────────────────────────────

static inline AgentState& S() { return flow::state(); }

#ifdef ORIGAMI_DEV_SERIAL_INPUT
// The agent UI design review's sample content (docs/agent-ui/agent-ui-source-of-truth.html).
static const char* const kFixturePages[]={
  "Tomorrow starts with a 9:30 standup with the design team, then lunch with Maya at noon at the usual place.",
  "At 3:15 you have the dentist on Market Street. Leave by 2:45 to beat traffic and find parking.",
  "The evening is free. It should be clear and cool, around 58 degrees, so a light jacket is a good idea."};
static int32_t s_fixtureMs=-1;
static bool s_fixtureRecording=false;   // a hands-free fixture holds the recording stage, mic closed
// The cycles of the sweep, lids and ring all divide this, so a frozen fixture at
// `ms` shows each of them `ms` into its cycle.
static constexpr uint32_t kFixtureClockBase=319200;
static bool repaintFixture(){
  AgentState& s=S();
  if(s_fixtureMs<0){render::holdClockForDevelopment(false);s.transcriptPainted=UINT32_MAX;render::paintConversation(s,millis(),true);return true;}
  // Two forced paints: the first starts the state's clock, the second is the frame.
  s.viewInit=false;
  render::holdClockForDevelopment(true,kFixtureClockBase);render::paintConversation(s,kFixtureClockBase,true);
  render::holdClockForDevelopment(true,kFixtureClockBase+(uint32_t)s_fixtureMs);render::paintConversation(s,0,true);
  return true;
}
static bool showFixture(const char* spec){
  AgentState& s=S();
  char name[24]={};int ms=-1;
  if(sscanf(spec,"%23s %d",name,&ms)<1)return false;
  struct Fixture{const char* name;Stage stage;bool handsFree,eyesUp;const char* heard;int pages;bool single;AgentState::ConversationView view;};
  using V=AgentState::ConversationView;
  static const Fixture kFixtures[]={
    {"think",Stage::Thinking,false,false,"What's on tomorrow?",0,false,V::Thinking},
    {"think-empty",Stage::Thinking,false,false,"",0,false,V::Thinking},
    {"think-long",Stage::Thinking,false,false,"can you move the dentist to Friday and tell Maya I'll be late",0,false,V::Thinking},
    {"think-small",Stage::Thinking,false,true,"What's on tomorrow?",0,false,V::Thinking},
    {"reply",Stage::Reply,false,false,"",3,false,V::Reply},
    {"reply-single",Stage::Reply,false,false,"",1,true,V::Reply},
    {"reply-many",Stage::Reply,false,false,"",9,false,V::Reply},
    {"answer",Stage::Reply,false,false,"",-1,false,V::Reply},
    {"hf-listen",Stage::Recording,true,false,"",0,false,V::Listening},
    {"hf-hear",Stage::Recording,true,false,"Remind me at six",0,false,V::User},
    {"hf-think",Stage::Recording,true,false,"What's on tomorrow?",0,false,V::Thinking},
    {"hf-reply",Stage::Recording,true,true,"",3,false,V::Reply},
    {"hf-reply-hear",Stage::Recording,true,true,"Remind me at six",3,false,V::User},
    {"hf-answer",Stage::Recording,true,false,"",-1,false,V::Reply},
  };
  const Fixture* f=nullptr;
  for(const auto& c:kFixtures)if(!strcmp(c.name,name))f=&c;
  if(!f||(s.stage==Stage::Recording&&!s_fixtureRecording)||flow::isSessionActive())return false;
  render::holdClockForDevelopment(false);
  if(s_fixtureRecording){s.stage=Stage::Reply;s.continuous=false;s_fixtureRecording=false;}
  flow::returnToHome();
  if(!s.conv.ensure())return false;
  s.conv.clear();
  for(int i=0;i<f->pages;++i){
    if(f->single){s.conv.pushMessage("It's 72 degrees and sunny in San Francisco right now, with a light breeze off the bay.");break;}
    s.conv.pushMessage(kFixturePages[i%3]);
  }
  if(f->pages<0)s.conv.pushMessage("It's 72 and sunny.");
  s_fixtureMs=ms;
  // Thinking is the real screen (it times out as usual); hands-free states sit on
  // the reply screen with the recording stage, so the live dot animates without a mic.
  // Screen entry resets paging and the reveal, so the content state is set after it.
  flow::goTo(f->stage==Stage::Thinking?Stage::Thinking:Stage::Reply);
  motion::cancel();
  s.msgIndex=0;s.scrollLines=s.previousScrollLines=0;s.followReply=false;s.listeningReplyFollowTail=false;
  s.twRevealLen=SIZE_MAX;   // fully revealed
  // The transcript is a PSRAM buffer allocated on first use, as the live flow does.
  if(s.transcript==AgentState::kNoTranscript)
    if(void* storage=core::memory::allocPsram("agent.transcript",AgentState::kTranscriptBytes))s.transcript=static_cast<char*>(storage);
  if(s.transcript!=AgentState::kNoTranscript)snprintf(s.transcript,AgentState::kTranscriptBytes,"%s",f->heard);
  s.transcriptFinal=true;++s.transcriptRevision;++s.replyRevision;
  s.conversationView=f->view;
  if(f->stage==Stage::Recording){s.stage=Stage::Recording;s.continuous=true;s_fixtureRecording=true;}
  s.eyesUp=f->eyesUp;s.viewInit=false;
  return repaintFixture();
}

bool developmentUi(const char* command) {
    AgentState& s=S();
    if(strncmp(command,"shake ",6)==0){
        char* end=nullptr;long duration=strtol(command+6,&end,10);
        return end!=command+6 && !*end && duration>0 && testEyesShake(duration);
    }
    if(strcmp(command,"cancel")==0){
        render::holdClockForDevelopment(false);
        if(s_fixtureRecording){s.stage=Stage::Reply;s.continuous=false;s_fixtureRecording=false;}
        flow::cancelDelegation();flow::returnToHome();NavHandler::instance().popToRoot();return true;
    }
    // Agent UI review fixtures, without microphone or network:
    //   fixture <state> [ms]   show a state; with ms, frozen that far into its animation
    //   fixture-page <n>       show page n of the current fixture reply
    if(!strncmp(command,"fixture ",8)) return showFixture(command+8);
    if(!strncmp(command,"fixture-page ",13)) {
        const int page=atoi(command+13);
        if(page<0||page>=s.conv.segmentCount())return false;
        s.msgIndex=page;s.scrollLines=s.previousScrollLines=0;s.followReply=false;s.twRevealLen=SIZE_MAX;
        return repaintFixture();
    }

    if(strncmp(command,"motion ",7)==0){
        char* end=nullptr;long age=strtol(command+7,&end,10);
        return end!=command+7 && !*end && motion::seek(age);
    }
    if(strcmp(command,"delegate-wait")==0) {
        flow::returnToHome();
        if(!s.conv.ensure() || !s.conv.pushMessage("I'm checking..."))return false;
        flow::awaitDelegatedReplies(1);
        flow::goTo(Stage::Reply);return true;
    }
    if(strcmp(command,"status")==0) {
        Serial.printf("[agent-delivery] waiting=%u\n",flow::waitingForDelegation()?1:0);
        motion::status();
        Serial.printf("[agent-style] id=%d name=%s ready=%d render_us=%lu\n",
            ui::listening_style::selected(),ui::listening_style::kStyles[ui::listening_style::selected()].name,
            ui::listening_style::ready(),(unsigned long)ui::listening_style::lastRenderUs());
        Serial.printf("[agent-ui] stage=%d segment=%d scroll=%d lines=%d lineHeight=%d typing=%d open=%d emotion=%s revision=%lu onboardingTalk=%u\n",
          (int)s.stage,s.msgIndex,s.scrollLines,s.agentMaxLines,s.agentLineH,
          render::typewriterInProgress(s)?1:0,s.miniEyesOpen?1:0,s.miniEmotionName,(unsigned long)s.miniEmotionRevision,
          s.onboardingTalk?1u:0u);
        Serial.printf("[agent-view] state=%u working=%u bottom_paints=%lu\n",(unsigned)s.conversationView,s.agentWorking?1:0,(unsigned long)render::bottomRowPaintsForDevelopment());
        // Development serial only: what Kami heard and answered, for local tuning.
        Serial.printf("[agent-text] heard=\"%.200s\" final=%u reply=\"%.240s\" reveal=%u\n",
          s.transcript,s.transcriptFinal?1:0,s.conv.displayText()?s.conv.displayText():"",(unsigned)s.twRevealLen);
        Serial.printf("[agent-ui] reaction=%u painted=%u\n",s.reaction,s.reactionPainted);
        Serial.printf("[agent-ui] transcript received=%lu painted=%lu final=%u up=%lu\n",
          (unsigned long)s.transcriptRevision,(unsigned long)s.transcriptPainted,
          s.transcriptFinal?1u:0u,(unsigned long)millis());
        Serial.printf("[agent-ui] text received=%lu painted=%lu chars=%u\n",
          (unsigned long)s.replyRevision,(unsigned long)s.replyPainted,(unsigned)(s.conv.displayText() ? strlen(s.conv.displayText()) : 0));
        const auto replies=services::agent_transport::replyQueueStats();
        Serial.printf("[agent-ui] reply queued=%lu peak=%lu events=%lu done=%u\n",
          (unsigned long)replies.bytes,(unsigned long)replies.peakBytes,
          (unsigned long)replies.events,services::agent_transport::status().done?1:0);
        Serial.printf("[agent-notice] kind=%u mic=%u slab=%u previous=%u armed=%u wifi=%u\n",(unsigned)s.noticeKind,services::agent_voice::isCapturing(),services::agent_voice::capacity()!=0,s.hasPreviousReply,s.noticeInput.armed,flow::wifiReady());
        if (s.stage == Stage::Recording) {
            Serial.printf("[agent-border] raw=%u thickness=%d override=%d\n",
                flow::micLevel(),s.recordingBorderThickness,s.recordingLevelOverride);
            Serial.printf("[agent-ui] listening=1 samples=%lu level=%u wave=",
                (unsigned long)s.pcmN,flow::micLevel());
            for (int i=0; i<core::audio::RecordingWaveform::kBars; ++i)
                Serial.printf("%u,",services::agent_voice::waveform().data()[i]);
            Serial.println();
        }
        return true;
    }
    if (strncmp(command,"style ",6)==0) {
        char* end=nullptr; const long index=strtol(command+6,&end,10);
        if(end==command+6 || *end) return false;
        return ui::listening_style::select(index);
    }
    if (strncmp(command,"level ",6)==0 && s.stage==Stage::Recording) {
        char* end = nullptr;
        const long level = strtol(command+6,&end,10);
        if (end==command+6 || *end || level < -1 || level > 255) return false;
        s.recordingLevelOverride = int(level);
        return true;
    }
    if(!strncmp(command,"wifi ",5)){
        if(s.stage==Stage::Recording||s.stage==Stage::Thinking||flow::isSessionActive())return false;
        const char* v=command+5;
        if(strcmp(v,"auto")&&strcmp(v,"offline")&&strcmp(v,"online"))return false;
        s.wifiOverride=!strcmp(v,"auto")?-1:!strcmp(v,"online")?1:0;return true;
    }
    if(!strncmp(command,"onboarding-talk ",16)){
        const char* v=command+16;
        if(strcmp(v,"on") && strcmp(v,"off"))return false;
        s.onboardingTalk=!strcmp(v,"on");
        if(s.stage==Stage::Reply)render::paintReplyShell(s);
        else if(s.stage==Stage::Error)render::paintError(s);
        return true;
    }
    if(s.stage==Stage::Recording || s.stage==Stage::Thinking || flow::isSessionActive())return false;
    if(!strncmp(command,"notice ",7)){
        const char* v=command+7;
        const char* raw=!strcmp(v,"offline")?"WiFi not connected":!strcmp(v,"reconnecting")?"Reconnecting Wi-Fi":!strcmp(v,"mic")?"Mic init failed":!strcmp(v,"empty")?"No audio recorded":!strcmp(v,"timeout")?"Agent connection timed out":!strcmp(v,"service")?"WebSocket error":nullptr;
        if(!raw)return false;
        snprintf(s.errBuf,sizeof(s.errBuf),"%s",raw);
        if(s.stage==Stage::Error){s.noticeKind=notice::classify(raw,flow::wifiReady());s.noticeSince=millis();s.noticeInput.reset();render::paintError(s);}
        else flow::goTo(Stage::Error);
        return true;
    }

    if(!strncmp(command,"preview ",8)) {
        const char* step=command+8;
        if(strcmp(step,"listen") && strcmp(step,"followup") && strcmp(step,"think") && strcmp(step,"reply"))return false;
        if(s.stage!=Stage::Reply){
            const bool keepOnboardingTalk=s.onboardingTalk;
            flow::returnToHome();
            s.onboardingTalk=keepOnboardingTalk;
            if(!s.conv.ensure()){s.onboardingTalk=false;return false;}
            s.conv.clear();
            s.conv.pushMessage("A quiet moment. What would you like to explore next?");
            flow::goTo(Stage::Reply);
        }
        if(!strcmp(step,"listen")||!strcmp(step,"followup")){
            motion::beforeStage(!strcmp(step,"followup")?Stage::Reply:Stage::Eyes,Stage::Recording);
            motion::startListening(millis());
        }else if(!strcmp(step,"think")){
            motion::beforeStage(Stage::Recording,Stage::Thinking);motion::startThinking();
        }else motion::startReply();
        return true;
    }
    if(!strncmp(command,"emotion ",8)&&s.stage==Stage::Reply) {
        if(!emotion::developmentSet(command+8))return false;
        s.msgIndex=0;s.miniEyesOpen=true;s.miniBlinkMs=millis()+10000;
        render::paintMiniEyes(s);return true;
    }
    const bool reply=strcmp(command,"reply")==0;
    const bool replyShort=strcmp(command,"reply-short")==0;
    const bool thinking=strcmp(command,"thinking")==0;
    const bool direct=strcmp(command,"direct")==0;
    if(direct && s.stage==Stage::Reply) {
        render::releaseChatSprites(s);render::paintReplyText(s);return true;
    }
    if(strcmp(command,"blink")==0 && s.stage==Stage::Reply) {
        s.miniEyesOpen=!s.miniEyesOpen;s.miniBlinkMs=millis()+10000;
        render::paintMiniEyes(s);return true;
    }
    // Development-only visual QA with no microphone or network traffic.
    const bool paired=!strncmp(command,"reaction-text ",14);
    const unsigned icon=paired ? ui::reactions::lookup(command+14) :
        !strncmp(command,"reaction ",9) ? ui::reactions::lookup(command+9) : 0;
    if(!reply && !replyShort && !thinking && !icon)return false;
    const bool keepOnboardingTalk=s.onboardingTalk;
    flow::returnToHome();
    s.onboardingTalk=keepOnboardingTalk;
    if(!s.conv.ensure()){s.onboardingTalk=false;return false;}
    s.conv.clear();
    s.reaction=icon;
    s.reactionPainted=0;
    s.reactionSince=0;
    s.returnHomeAfterReply=icon && !paired;
    s.returnHomeAtMs=0;
    if(reply) {
        s.conv.pushMessage("Start with one small step. Pick something you can finish today, and give yourself time to notice how it feels. Keep going gently.");
        s.conv.pushMessage("You have a lot on your mind. What feels most important today?");
    } else if(replyShort || paired) {
        s.conv.pushMessage("Nice to meet you!");
    }
    flow::goTo(Stage::Reply);
    if(thinking) {
        // Exercise the live renderer without starting the microphone/network flow.
        strlcpy(s.thinkStatus,"Thinking",sizeof(s.thinkStatus));
        render::paintThinkingShell(s,2);
    }
    return true;
}
#endif

// ─── App lifecycle (NavHandler vtable) ───────────────────────────────────────

void prepareHome() {

    AgentState& s = S();
    s.viewInit=false; s.eyesUp=false; s.agentStartAtMs=0;
    void* document=s.documentText;core::memory::freePsram(document);s.documentText=nullptr;
    void* savedDocument=s.documentSavedText;core::memory::freePsram(savedDocument);s.documentSavedText=nullptr;s.documentPreview=false;
    s.documentVisible=false;s.documentId[0]=0;
    s.cancelResult       = CancelTarget::None;
    s.chordHoldDeadlineMs = 0;
    s.prevStageForIdle   = Stage::Eyes;
    s.sendJustFinished   = false;
    s.onboardingTalk     = false;
    s.animFrame          = 0;
    s.pcmN = 0;
    if (!flow::waitingForDelegation()) services::agent_voice::resetForEntry();

    // Do NOT acquire the slab here — slab lives alongside eye sprites on the
    // home screen and routinely exhausts contiguous PSRAM. Acquired on first
    // PTT instead (see flow::startRecording).
    render::releaseChatSprites(s);

    // First-time phone setup has no network and needs this task's internal
    // stack for Wi-Fi beside BLE. Eyes entry and recording prepare it later.
    if (transportAllowed()) (void)flow::ensureTransport(true);

    // The agent is the root app; on first push we're always on Eyes.
    s.stage = Stage::Eyes;
    (void)ui::listening_style::prepare();
    NavHandler::instance().runtimePolicyChanged();
}

void enterEyesScreen() {
    if(S().resumeNotice){
        S().resumeNotice=false; S().stage=Stage::Eyes; flow::goTo(Stage::Error); return;
    }
    motion::prepareHome();
    prepareEyesView(S());
    motion::startHome();
    motion::tick(S(),millis());
    sfx::loadVolume();
    // Preserve the post-view retry if initial app preparation could not spawn
    // the persistent transport. View allocation and volume loading precede it.
    if (transportAllowed()) (void)flow::ensureTransport();
}

static void resumeWorkflow() {
    // Overlay dismissal retains its interrupted view; only an Eyes return
    // performs Home workflow setup. Uncover/root refresh select Eyes first.
    if (app.currentScreen == &kScreenEyes) prepareHome();
}

void exitApp() {
    S().handsFree=S().handsFreeReady=false;
    S().onboardingTalk=false;
    S().viewInit=false; S().eyesUp=false; S().agentStartAtMs=0; S().pendingCue=0;
    services::agent_speech::stop();
    stopEyesFeedback();
    flow::cancelDelegation();
    motion::cancel();
    ui::listening_style::releaseCache();
    // Teardown owns cancellation; callers need not know the Agent's stage.
    requestAbortSendingToEyes();
    services::agent_voice::releaseResources();

    AgentState& s = S();
    void* document=s.documentText;core::memory::freePsram(document);s.documentText=nullptr;
    void* savedDocument=s.documentSavedText;core::memory::freePsram(savedDocument);s.documentSavedText=nullptr;s.documentPreview=false;
    s.documentVisible=false;s.documentId[0]=0;
    s.cancelResult       = CancelTarget::None;
    s.recStartedByChord  = false;
    s.chordHoldDeadlineMs = 0;

    if (s.stage == Stage::Recording) {
        services::agent_voice::finish();
        s.pcmN = services::agent_voice::samples();
        flow::cancelSend(CancelTarget::Eyes);
    }
    sfx::typewriterTeardown();
    services::agent_voice::restorePlayback();

    s.stage = Stage::Eyes;
    NavHandler::instance().runtimePolicyChanged();
    render::releaseChatSprites(s);
    services::agent_voice::releaseBuffers();
    s.conv.release();
    s.previousReply.release();s.hasPreviousReply=false;
}

void serviceScreenTick(uint32_t now) {
    AgentState& s = S();
    ui::kami_motion::poll(now,s.stage==Stage::Eyes,s.stage==Stage::Eyes);

    // Track stage transitions so the menu idle pulse fires after a finished
    // send/record (otherwise a long send would trigger battery sleep instantly).
    // The Thinking → * transition fires for all destinations (Reply, Error,
    // Eyes) since the user clearly just interacted regardless of outcome.
    if (s.prevStageForIdle == Stage::Thinking && s.stage != Stage::Thinking) {
        s.pulseMenuActivity = true;
    } else if (s.prevStageForIdle == Stage::Recording && s.stage != Stage::Recording &&
               !s.conv.held()) {
        s.pulseMenuActivity = true;
    }
    s.prevStageForIdle = s.stage;
}

void prepareScreenInput(hal::input::InputEvent ev) {
    AgentState& s = S();
    using ET = hal::input::EventType;

    // An early A/B release during the A+B decision window is a tap, not a
    // cancellation: flow::serviceTurnGesture reads the buttons on the next tick.
    (void)s; (void)ev;
}

// ─── Public predicates ───────────────────────────────────────────────────────

bool isAtHomescreen()    { return S().stage == Stage::Eyes; }
bool isOnReplyScreen()   { return S().stage == Stage::Reply; }
bool isShowingError()    { return S().stage == Stage::Error; }
void setOnboardingTalkMode(bool enabled) { S().onboardingTalk = enabled; }
bool isOnboardingTalkMode() { return S().onboardingTalk; }
bool isRecording()       { return S().stage == Stage::Recording; }
void drawRecordingOverlay() {
    if (isRecording()) render::paintRecordingBorder(S(), millis());
}
uint8_t recordingLevel() { return flow::micLevel(); }
bool isSending()         { return S().stage == Stage::Thinking; }
size_t copyReplyText(char* out, size_t capacity) {
    if (!out || !capacity) return 0;
    out[0] = '\0';
    if (S().stage != Stage::Reply) return 0;
    size_t length = 0;
    for (int i = 0; i < S().conv.segmentCount() && length + 1 < capacity; ++i) {
        const char* part = S().conv.segment(i);
        if (!part || !part[0]) continue;
        if (length) out[length++] = ' ';
        for (; *part && length + 1 < capacity; ++part) out[length++] = *part;
    }
    out[length] = '\0';
    return length;
}
bool isConversationTyping() { return render::typewriterInProgress(S()); }

// ─── App workflow service before the visible screen ticks ───────────────────

void serviceMicCaptureEarly() {
    AgentState& s = S();
    if (s.stage != Stage::Recording || !services::agent_voice::isCapturing()) return;
    const bool first = s.pcmN == 0;
    services::agent_voice::tick();
    s.pcmN = services::agent_voice::samples();
    if (first && s.pcmN) Serial.printf("[voice-entry] first_pcm_ms=%lu samples=%lu\n",
        (unsigned long)(millis()-s.voiceEntryMs), (unsigned long)s.pcmN);
}

static void preTick(uint32_t now) {
    serviceMicCaptureEarly();
    flow::serviceCue(now);   // plays a waiting cue once the mic has closed; never navigates
    if(!hal::input::buttonADown() && !hal::input::buttonBDown()) S().suppressHeldChord=false;
    flow::pollDelegation(now);
    if(NavHandler::instance().top()!=&app) {
        flow::cancelDelegation();
        if(flow::isSessionActive()) services::agent_transport::abandon();
    }
}

void returnToHomescreen() { flow::returnToHome(); }
void requestExitToMenu() {
    NavHandler& nav = NavHandler::instance();
    if (nav.depth() <= 1) nav.push(&apps::menu::app);
    else nav.pop();
}

// ─── Send abort API (called from services / nav_handler) ─────────────────────

void requestAbortSendingToMenu() {
    if (S().stage != Stage::Thinking) return;
    flow::cancelSend(CancelTarget::Menu);
}

void requestAbortSendingToEyes() {
    if (S().stage != Stage::Thinking) return;
    flow::cancelSend(CancelTarget::Eyes);
}

// ─── Reply screen accessors (legacy public API) ──────────────────────────────

// Forward declarations of helpers defined in screen_reply.cpp.
bool replyScrollByLines(int delta);
bool replyAdvancePage();

bool scrollReplyWithRotary(int lineDelta) {
    if (S().stage != Stage::Reply) return false;
    return replyScrollByLines(lineDelta);
}

bool advanceReplyPage() {
    if (S().stage != Stage::Reply) return false;
    return replyAdvancePage();
}

void scrollConversationDown() {
    if (S().stage != Stage::Reply) return;
    replyScrollByLines(1);
}

// ─── One-shot pulse consumers ────────────────────────────────────────────────

bool takeMenuActivityPulse() {
    if (!S().pulseMenuActivity) return false;
    S().pulseMenuActivity = false;
    return true;
}

bool takeSendJustFinished() {
    if (!S().sendJustFinished) return false;
    S().sendJustFinished = false;
    return true;
}

// ─── App descriptor ─────────────────────────────────────────────────────────

static const ::scene::Screen* const kScreens[] = {
    &kScreenEyes,
    &kScreenRecording,
    &kScreenThinking,
    &kScreenReply,
    &kScreenError,
};
static AppPresentation presentationPolicy() {
    AppPresentation p{};
    if (motion::ownsStatusBackground()) p.statusBar=AppPresentation::StatusBar::GlyphOverlay;
    p.statusBarOpacity=motion::statusBarOpacity();
    // Time, Wi-Fi and battery show only on Home; the conversation uses the
    // whole panel. Errors keep the bar (the notice painter sits below it).
    const Stage stage=S().stage;
    if (stage==Stage::Recording || stage==Stage::Thinking || stage==Stage::Reply) {
        p.contentUsesStatusArea=true;
        p.statusBar=AppPresentation::StatusBar::Hidden;
    }
    // A covered recording retains its stage until resume; cancellation is async.
    // Its full listening scene must not overwrite the newly mounted app.
    p.drawOverlay=[](TFT_eSprite& canvas) {
        if(NavHandler::instance().top()!=&app) return;
        if(isRecording()) drawRecordingOverlay();
        // The "files from another account" sheet sits over the live eyes, which keep
        // animating above it (nothing is pushed over Home while it is open).
        if(app.currentScreen==&kScreenEyes) apps::media_adoption::drawOverHome(canvas);
    };
    return p;
}
static core::health::RuntimePolicy runtimePolicy() {
    const bool recording=isRecording();
    const bool midOperation=services::agent_speech::busy() || recording || isSending() || flow::waitingForDelegation();
    const bool reading=isOnReplyScreen() || isShowingError();
    core::health::RuntimePolicy policy{!recording, !midOperation, !(midOperation || reading), false};
    policy.allowBackgroundUploads = !midOperation;
    policy.allowAutomaticUpdate = isAtHomescreen();
    return policy;
}
static void prepareForSleep() {
    apps::media_adoption::closeHomeSheet();  // unanswered; offered again after wake
    S().handsFree=S().handsFreeReady=false;
    stopEyesFeedback();
    // Preserve the existing sleep contract: an in-flight turn is cancelled;
    // idle/reply/error state keeps its resources until the normal wake refresh.
    if (isRecording() || isSending()) {
        requestAbortSendingToEyes();
        exitApp();
    }
}
App app = [] {
    App descriptor = SCENE_APP_CATALOG_POLICIES("Kami", "kami", &kScreenEyes, exitApp,
                            "src/apps/agent_app.cpp", kScreens, presentationPolicy, runtimePolicy);
    descriptor.onCover = [] {
        S().handsFree=S().handsFreeReady=false;
        services::agent_speech::stop();
        stopEyesFeedback();
        flow::cancelDelegation();
        if(flow::isSessionActive()) services::agent_transport::cancel(static_cast<uint8_t>(CancelTarget::Eyes));
    };
    descriptor.onEnter = prepareHome;
    descriptor.onResume = resumeWorkflow;
    descriptor.onPrepareSleep = prepareForSleep;
    descriptor.onPreTick = preTick;
    return descriptor;
}();

}  // namespace agent
}  // namespace apps
