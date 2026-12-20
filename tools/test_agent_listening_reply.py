"""Exercise the production conversation composition and pacing with stubbed painters."""
from pathlib import Path
import subprocess, tempfile
root = Path(__file__).resolve().parents[1]
source = (root/'src/apps/agent/agent_render.cpp').read_text()
a = source.index('namespace view = ui::agent_conversation;')
b = source.index('void paintEyesHomeStatic', a)
code = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
enum class Stage { Eyes, Recording, Thinking, Reply, Error };
uint32_t nowMs=0; uint32_t millis(){return nowMs;}
struct Conversation {
 std::string value; std::vector<std::string> more; int shown=0; char scratch[512]={};
 void refreshDisplay(int i){shown=i;} const char* displayText(){return shown<=0?value.c_str():more[shown-1].c_str();}
 bool anyNonEmpty(){return !value.empty();} int segmentCount(){return value.empty()?0:1+(int)more.size();}
 char* wrapScratch(){return scratch;} size_t wrapScratchSize(){return sizeof(scratch);}
};
struct TFT_eSprite;
struct AgentState {unsigned reaction=0,reactionSince=0,reactionPainted=0;
 enum class ConversationView { Listening, User, Thinking, Reply }; ConversationView conversationView=ConversationView::Listening;
 Stage stage=Stage::Recording; Conversation conv;
 bool continuous=false,handsFree=false,transcriptFinal=false,followReply=false,listeningReplyFollowTail=false,miniEyesOpen=true,onboardingTalk=false;
 bool documentVisible=false,documentTruncated=false,documentPreview=false,documentPagePending=false,spritesReady=false;
 const char* documentText=nullptr; const char* documentTitle="Note"; int documentScroll=0,documentNextOffset=-1,documentOffset=0;
 char transcript[200]={}; int msgIndex=0,scrollLines=0,previousScrollLines=0;
 uint32_t transcriptRevision=0,transcriptPainted=0,replyRevision=0,replyPainted=0;
 size_t twRevealLen=0;
 int agentTextX,agentTextY,agentTextW,agentTextH,agentMaxLines,agentLineH;
 void* sprMiniEye=nullptr; void* sprDialogue=nullptr; int sprDialogueW=0,sprDialogueH=0;
 uint32_t miniEmotionRevision=0; int miniEmotionSegment=0;
 enum class RecDot{Off,Grey,RedBlink}; RecDot recDotMode=RecDot::Off; uint8_t thinkDotPhase=0;
 bool viewInit=false; uint8_t viewMode=0; float viewFromT=0,viewTarget=0,levelSmooth=0;
 uint32_t viewSinceMs=0,viewPaintMs=0,viewSignature=0,viewContentSig=0,bandPaintMs=0;uint8_t viewLayer=0;bool eyesUp=false;
};
namespace core{namespace memory{void freeSprite(void*&p){p=nullptr;}}}
namespace motion{void cancel(){}}
void serviceMicCaptureEarly(){}
namespace hal{namespace display{int dirtyH=0;void markDirtyRect(int,int,int,int){}void markDirty(int,int h){dirtyH=h;}void setFlushService(void(*)()){}}}
namespace services{namespace agent_latency{int painted_=0;void painted(int,int){++painted_;}} namespace agent_transport{int requested=-1;void requestDocumentWindow(int n){requested=n;}}}
namespace flow{uint8_t level=0;uint8_t micLevel(){return level;}bool sessionActive=false;bool isSessionActive(){return sessionActive;}}
namespace ui{namespace eye_rig{struct Pose{int id=0;};struct Preset{Pose pose;};const Preset kPresets[1]={};const Preset* preset(const char*){return kPresets;}float readingLidMix(uint32_t){return .4f;}Pose thinkingPose(float){return {7};}}}
namespace emotion{struct Selection{ui::eye_rig::Pose pose;uint32_t revision=0;const char* name="neutral";};const char* nextName="neutral";Selection snapshot(int){Selection s;s.name=nextName;return s;}}
namespace cfg { namespace agent {constexpr uint32_t kReturnHomeAfterHandoffMs=3000;} }
namespace ui {namespace reactions {const char* poses[]={"happy"};uint16_t pixels[1][48*48]={};}}
struct Canvas{int count=0;
 bool getSwapBytes(){return false;}void setSwapBytes(bool){}
 void pushImage(int x,int y,int w,int h,uint16_t*){assert(x>=0&&x+w<=280&&y>=0&&y+h<=240);count+=w*h;}
 void drawPixel(int x,int y,uint16_t){assert(x>=0&&x<280&&y>=0&&y<240);++count;}int bands=0;void fillRect(int,int y,int,int,uint16_t){if(y==200)++bands;}}; Canvas canvas; Canvas& T(){return canvas;}
constexpr uint16_t kUiBg=0xffff;
namespace ui{namespace home_eyes{float lift=0;int rigFrames=0;
 void prepareReactionFrame(const char*){}
 void drawReactionEyes(Canvas&,const char*,float a,uint32_t){lift=a;++rigFrames;}
 bool loaded=false;int conv=0,think=0,travel=0,invalid=0,incremental=0;float lastTravel=-1;
 bool isLoaded(){return loaded;}float sharedBlink(uint32_t){return 1;}void invalidatePaint(){++invalid;}
 bool drawThinkingEyes(Canvas&,float,uint32_t,bool only){++think;incremental+=only;return true;}
 float lastY=0; int lastFloor=-1; bool drawConversationEyes(Canvas&,float,float y,uint32_t,bool only,int floorY=0){++conv;incremental+=only;lastY=y;lastFloor=floorY;return true;}
 std::string emotionSet="neutral"; bool setEmotion(const char* n,bool=false){emotionSet=n;return true;}
 bool drawTravelEyes(Canvas&,float a,float,float){++travel;lastTravel=a;return true;}}
 namespace eye_rig{template<class T> void drawRaster(T&,int,int,int,int,const Pose&,float,uint16_t,float,float,float,bool,int,int,int,float,float){}}}

// Recording painter: what the last frame showed.
struct Frame{int paints=0;float t=-1,offX=0,offY=0,open=1;std::string line,hint,reply,docFooter,answer,a,b;int answerPx=0,page=-1,pages=0,marker=0;bool interim=false,reading=false,dot=false,top=false,document=false,talkFooter=false;int scroll=-1,rows=0;} f;
int readings=0,dots=0;
namespace ui{namespace agent_conversation{
 constexpr int x=24,width=232,replyY=84,pitch=24,replyRows=5,onboardingReplyRows=4;
 constexpr float kTravelEnd=.75f,kSmallNominal=88.f+(16.f/2.2f-88.f)*kTravelEnd,kSmallSpacing=.9f+.1f*kTravelEnd,kSmallCenterY=46.f;
 int documentRows(bool footer){return footer?2:4;}
 int replyRowsFor(bool onboardingTalk,bool handsFree=false){return onboardingTalk?onboardingReplyRows:(handsFree?replyRows-1:replyRows);}
 constexpr int bottomTop=200,bottomH=40,answerBaseline=194,answerLift=-22;
 struct Footer{const char* a=nullptr;const char* b=nullptr;int page=0,pages=0;};
 void footer(Canvas&,const Footer& x){f.a=x.a?x.a:"";f.b=x.b?x.b:"";f.page=x.page;f.pages=x.pages;}
 void handsFreeRow(Canvas&){f.top=true;}
 void readingLine(Canvas&,const char* t,uint32_t){f.line=t&&*t?t:"Thinking...";f.reading=true;++readings;}
 struct EyeFrame{float t=0,open=1,offsetX=0,offsetY=0;};
 int count(const char* s){if(!*s)return 0;return std::count(s,s+strlen(s),'\n')+1;}
 void clear(Canvas&){f=Frame{f.paints+1};}
 void eyes(Canvas&,const eye_rig::Pose&,const EyeFrame& e){f.t=e.t;f.offX=e.offsetX;f.offY=e.offsetY;f.open=e.open;}
 void reply(Canvas&,const char* t,int scroll,int rows){f.reply=t;f.scroll=scroll;f.rows=rows;}
 void line(Canvas&,const char* t,bool interim){f.line=t;f.interim=interim;}
 void hint(Canvas&,const char* t){f.hint=t;}
 constexpr int lineBaseline=216;
 int answerPx(const char* t){return (t&&*t&&!strchr(t,'\n')&&strlen(t)<=24)?24:0;}
 void answer(Canvas&,const char* t,int px){f.answer=t;f.answerPx=px;}
 void liveDot(Canvas&,uint32_t){f.dot=true;++dots;}
 void pageMarker(Canvas&,int,int n){if(n>1)f.marker=n;}
 void onboardingTalkFooter(Canvas&,uint16_t=kUiBg){f.talkFooter=true;}
 void documentEyes(Canvas&,const eye_rig::Pose&,float){f=Frame{f.paints+1};f.document=true;}
 void document(Canvas&,const char*,const char*,int n,bool,const char* footer=nullptr,bool=false){f.scroll=n;f.docFooter=footer?footer:"";}
}
enum class ReplyKind : uint8_t { Answer=0, Streaming, Document, InlineLuaArtifactCard };
struct ReplyModel {
 ReplyKind kind=ReplyKind::Answer; bool streamingActive=false,truncated=false,dirty=true;
 const char* title=nullptr; const char* bodyText=nullptr; const char* footerText=nullptr;
 int16_t scrollY=0,maxScrollY=0; uint16_t pageIndex=0,pageCount=1; uint32_t revision=0,artifactId=0;
 const char* luaPayload=nullptr; uint32_t luaPayloadBytes=0; void* surface=nullptr;
};
struct IReplyRenderer {
 bool render(const ReplyModel& m, int16_t, int16_t, int16_t, int16_t h) {
  Canvas& c = m.surface ? *static_cast<Canvas*>(m.surface) : T();
  if (m.kind == ReplyKind::Document) {
   agent_conversation::document(c, m.title, m.bodyText, m.scrollY, m.truncated, m.footerText, m.streamingActive);
   return true;
  }
  if (h <= 40 && agent_conversation::answerPx(m.bodyText) > 0) {
   agent_conversation::answer(c, m.bodyText, agent_conversation::answerPx(m.bodyText));
  } else {
   agent_conversation::reply(c, m.bodyText ? m.bodyText : "", m.scrollY, h / agent_conversation::pitch);
  }
  agent_conversation::pageMarker(c, m.pageIndex, m.pageCount);
  return true;
 }
};
inline IReplyRenderer* replyRenderer() { static IReplyRenderer r; return &r; }
}
''' + source[a:b] + r'''
int main(){
 {
  AgentState reaction; reaction.reaction=1;reaction.continuous=true;
  paintConversation(reaction,1000,true);
  assert(reaction.reactionPainted==1&&canvas.count==24*24);
  paintConversation(reaction,1300,false);
  assert(canvas.count==24*24+48*48);
  assert(visibleReaction(reaction)==1&&ui::home_eyes::lift==1);
  paintReactionReturn(1,0,1300);
  assert(ui::home_eyes::lift==1);
  float last=1;
  for(unsigned ms=1;ms<=300;++ms){
    paintReactionReturn(1,ms,1300+ms);
    assert(ui::home_eyes::lift<=last);
    last=ui::home_eyes::lift;
  }
  assert(last==0 && ui::home_eyes::rigFrames==303);
  reaction.conversationView=AgentState::ConversationView::User;
  paintConversation(reaction,1400,false);
  assert(!reaction.reaction);
  reaction.reaction=1;reaction.reactionSince=1500;
  reaction.conversationView=AgentState::ConversationView::Listening;
  paintConversation(reaction,4600,false);
  assert(!reaction.reaction);
  f=Frame{};
 }
 AgentState s;
 // Push-to-talk listening: hint until words arrive, eyes at listening size.
 nowMs=1000; beginRecordingView(s,nowMs);
 assert(f.paints==1&&f.t==0&&f.hint=="Listening..."&&f.line.empty()&&!f.dot);
 // Unchanged state does not repaint; a new transcript within 33 ms waits.
 nowMs=1005; paintRecordingBorder(s,nowMs,false); assert(f.paints==1);
 strcpy(s.transcript,"hello"); ++s.transcriptRevision; nowMs=1010; paintRecordingBorder(s,nowMs,false); assert(f.paints==1);
 nowMs=1080; paintRecordingBorder(s,nowMs,false); assert(f.paints==2&&f.line=="hello"&&f.interim&&!f.reading&&f.hint.empty());
 s.transcriptFinal=true;++s.transcriptRevision; nowMs=1120; paintRecordingBorder(s,nowMs,false); assert(!f.interim);
 // Mic level bobs the eyes; quantized so tiny changes do not repaint.
 flow::level=160; nowMs=1160; paintRecordingBorder(s,nowMs,false); assert(f.offY<0);   // the mic level lifts the eyes
 // Thinking: your words are read (light sweep); the eyes stay put, only the lids move.
 s.stage=Stage::Thinking; nowMs=1200; paintThinkingShell(s,0); assert(f.line=="hello"&&f.reading&&f.offX==0&&f.a.empty());
 nowMs=1500; paintThinkingShell(s,0); assert(f.offX==0&&f.offY==0&&f.t==0&&f.reading);
 // No words yet: "Thinking..." with the same sweep.
 { AgentState e; e.stage=Stage::Thinking; nowMs=1510; paintThinkingShell(e,0); assert(f.line=="Thinking..."&&f.reading); }
 // Reply: eyes ease to reply size over 380 ms; only the revealed prefix shows.
 s.stage=Stage::Reply; s.conv.value="first line\nsecond\nthird\nfourth\nfifth\nsixth"; s.twRevealLen=5; ++s.replyRevision;
 nowMs=1600; paintReplyText(s); assert(f.t<0.05f&&f.reply=="first"&&f.rows==5&&f.line.empty());
 assert(services::agent_latency::painted_>0);
 nowMs=1990; paintConversation(s,nowMs,false); assert(f.t==1.f);
 s.twRevealLen=s.conv.value.size(); nowMs=2030; paintConversation(s,nowMs,false); assert(f.reply==s.conv.value&&f.scroll==0);
 // Opening lines stay put unless following was chosen by scrolling to the end.
 s.followReply=true; ++s.replyRevision; nowMs=2070; paintConversation(s,nowMs,false); assert(f.scroll==1);
 // Agent mode: reply above, "Listening..." and the live marker below, four rows.
 AgentState c; c.stage=Stage::Recording; c.continuous=c.handsFree=true; nowMs=3000; beginRecordingView(c,nowMs);
 assert(f.dot&&f.top&&f.hint=="Listening..."&&f.a.empty());
 c.conversationView=AgentState::ConversationView::Reply; c.conv.value="a\nb\nc\nd\ne\nf"; ++c.replyRevision;
 nowMs=3040; paintRecordingBorder(c,nowMs,false); assert(f.reply==c.conv.value&&f.rows==4&&f.hint=="Listening..."&&f.dot&&f.scroll==0);
 assert(!scrollListeningReply(c,-1)); assert(scrollListeningReply(c,99)&&c.listeningReplyFollowTail&&c.previousScrollLines==2);
 c.conv.value+="\ng"; ++c.replyRevision; nowMs=3080; paintRecordingBorder(c,nowMs,false); assert(f.scroll==3);
 assert(scrollListeningReply(c,-1)&&!c.listeningReplyFollowTail);
 // A stray noise transcript or a rejected turn never hides the answer: your
 // words show in the bottom line and the answer stays until a turn starts.
 c.conversationView=AgentState::ConversationView::User; strcpy(c.transcript,"thanks"); ++c.transcriptRevision;
 nowMs=3500; paintRecordingBorder(c,nowMs,false); assert(f.line=="thanks"&&f.reply==c.conv.value&&f.t==1.f);
 c.conversationView=AgentState::ConversationView::Listening; nowMs=3540; paintRecordingBorder(c,nowMs,false);
 assert(f.reply==c.conv.value&&f.hint=="Listening..."&&f.line.empty());
 c.conversationView=AgentState::ConversationView::Thinking; nowMs=3580; paintRecordingBorder(c,nowMs,false);
 assert(f.reading&&f.line=="thanks"&&f.dot&&f.top&&f.reply.empty());  // real words + Kami working: thinking view
 c.transcript[0]=0;++c.transcriptRevision;nowMs=3620; paintRecordingBorder(c,nowMs,false); assert(f.reply==c.conv.value); // no words: keep answer
 // The server clears the answer when the next turn begins; the eyes stay up
 // for the rest of the conversation instead of jumping back down.
 c.conv.value.clear();++c.replyRevision;c.conversationView=AgentState::ConversationView::User;strcpy(c.transcript,"next one");++c.transcriptRevision;
 nowMs=3700; paintRecordingBorder(c,nowMs,false); assert(f.line=="next one"&&f.reply.empty());
 nowMs=4100; paintRecordingBorder(c,nowMs,false); assert(f.t==1.f&&c.eyesUp);
 // With the eyes up, a one-line answer is ordinary reply text under them.
 c.conversationView=AgentState::ConversationView::Reply;c.conv.value="Sure, done.";++c.replyRevision;c.transcript[0]=0;++c.transcriptRevision;
 nowMs=4150; paintRecordingBorder(c,nowMs,false); assert(f.reply=="Sure, done."&&f.answer.empty()&&f.hint=="Listening..."&&f.t==1.f);
 // A fresh conversation (after Home) starts with the eyes big again.
 { AgentState d; d.stage=Stage::Recording; d.continuous=true; d.conversationView=AgentState::ConversationView::Reply; d.conv.value="Sure, done."; ++d.replyRevision;
   nowMs=4160; beginRecordingView(d,nowMs); assert(f.answer=="Sure, done."&&f.hint=="Listening..."&&f.dot&&f.top&&f.t==0.f&&!d.eyesUp); }
 c.conv.value="a\nb\nc\nd";
 // Documents keep their sheet with a live footer in agent mode.
 c.documentVisible=true; c.documentText="a\nb\nc\nd"; c.documentNextOffset=4095; c.conversationView=AgentState::ConversationView::Reply; ++c.replyRevision;
 nowMs=3900; paintRecordingBorder(c,nowMs,false); assert(f.document&&f.docFooter.find("Kami:")==0);
 assert(scrollListeningReply(c,1)&&scrollListeningReply(c,1)); assert(scrollListeningReply(c,1)&&services::agent_transport::requested==4095);
 c.documentVisible=false; ++c.replyRevision; nowMs=3950; paintRecordingBorder(c,nowMs,false); assert(!f.document);
 computeDialogueLayout(s); assert(s.agentMaxLines==5&&s.agentTextY==84);
 // With the Home renderer loaded every eye view is the Home eyes: listening and
 // thinking use it in place, size changes use its cached travel frames.
 {
  namespace he=ui::home_eyes; he::loaded=true;
  AgentState h; h.stage=Stage::Recording; nowMs=20000; beginRecordingView(h,nowMs);
  assert(he::conv==1&&he::invalid==1&&f.hint=="Listening...");
  const int paintsBefore=f.paints;
  nowMs=20040; paintRecordingBorder(h,nowMs,false);
  assert(he::conv==2&&he::incremental==1&&f.paints==paintsBefore);     // eyes only; text untouched
  h.stage=Stage::Thinking; nowMs=20100; paintThinkingShell(h,0); assert(he::think==1&&he::invalid==2);
  // The sweep repaints the bottom row alone; the eyes repaint only their lids.
  { const int paints=f.paints, read=readings; nowMs=20140; paintThinkingShell(h,0);
    assert(f.paints==paints&&readings==read+1&&he::think==2&&he::incremental>=2); }
  h.stage=Stage::Reply; h.conv.value="a\nb\nc\nd\ne\nf\ng"; h.twRevealLen=h.conv.value.size(); ++h.replyRevision;
  nowMs=20200; paintReplyText(h); assert(he::travel==1&&he::lastTravel<0.05f);   // first frame already travels
  nowMs=20400; paintConversation(h,nowMs,false); assert(he::travel==2&&he::lastTravel>0.3f&&he::lastTravel<0.75f);
  const int travelled=he::travel; nowMs=20700; paintConversation(h,nowMs,false);
  assert(he::travel==travelled&&f.reply==h.conv.value);                  // resting small eyes
  // A one-line answer lifts the big eyes 22 px, eased over 300 ms.
  { AgentState o; o.stage=Stage::Reply; o.conv.value="It's 72 and sunny."; o.twRevealLen=99; ++o.replyRevision;
    nowMs=21000; paintReplyText(o); assert(f.answer=="It's 72 and sunny."&&he::lastY>-1);
    nowMs=21150; paintConversation(o,nowMs,false); assert(he::lastY<-10&&he::lastY>-22);
    nowMs=21400; paintConversation(o,nowMs,false); assert(he::lastY==-22.f);
    // The big eyes wear the reply's emotion and never paint into the bottom row.
    assert(he::emotionSet=="neutral"&&he::lastFloor==ui::agent_conversation::bottomTop); }
  { emotion::nextName="happy"; AgentState o; o.stage=Stage::Reply; o.conv.value="Done!"; o.twRevealLen=99; ++o.replyRevision;
    nowMs=22000; paintReplyText(o); assert(he::emotionSet=="happy"); emotion::nextName="neutral";
    // When Home clears eyesUp, the eyes ease back down from where they are.
    o.eyesUp=true; o.viewTarget=1; o.viewFromT=1; o.viewSinceMs=nowMs; o.viewInit=true; o.viewMode=1;
    o.eyesUp=false; nowMs=22010; paintConversation(o,nowMs,false); assert(o.viewTarget==0.f&&o.viewFromT>.9f); }
  he::loaded=false;
 }
 // A one-line answer keeps the big eyes and shows large; it moves to the
 // paragraph view (eyes shrinking) once more text makes it outgrow the line.
 AgentState a; a.stage=Stage::Reply; a.conv.value="It's 72 and sunny."; a.twRevealLen=a.conv.value.size(); ++a.replyRevision;
 nowMs=5000; paintReplyText(a); assert(f.answer=="It's 72 and sunny."&&f.answerPx==24&&f.reply.empty()&&f.t==0.f);
 a.conv.value+=" Tomorrow looks a bit cooler with rain later."; a.twRevealLen=a.conv.value.size(); ++a.replyRevision;
 nowMs=5040; paintConversation(a,nowMs,false); assert(f.answer.empty()&&f.reply==a.conv.value&&f.t<0.2f);
 nowMs=5450; paintConversation(a,nowMs,false); assert(f.t==1.f);
 // Several messages: one per screen with its position; each can stay big.
 AgentState m; m.stage=Stage::Reply; m.conv.value="First, the weather is mild today and tomorrow it will rain hard."; m.conv.more={"Want a reminder?","Third."};
 m.twRevealLen=100; m.msgIndex=0; ++m.replyRevision; nowMs=6000; paintReplyText(m);
 assert(f.pages==3&&f.page==0&&!f.reply.empty()&&f.answer.empty()&&f.a=="Exit"&&f.b=="Next"&&!f.marker);
 m.msgIndex=1; m.twRevealLen=100; ++m.replyRevision; nowMs=6040; paintReplyText(m);
 // The first message raised the eyes, so this short one stays as reply text.
 assert(f.pages==3&&f.page==1&&f.reply=="Want a reminder?"&&f.answer.empty()&&m.eyesUp&&f.a=="Back"&&f.b=="Next");
 // Last page: B is Exit once Kami has finished sending, no label while more may come.
 m.msgIndex=2; ++m.replyRevision; flow::sessionActive=true; nowMs=6044; paintReplyText(m); assert(f.a=="Back"&&f.b.empty());
 flow::sessionActive=false; nowMs=6047; paintConversation(m,nowMs,false); assert(f.b.empty()); nowMs=6070; paintConversation(m,nowMs,false); assert(f.b=="Exit");
 // One page: A Exit only, no dots.
 { AgentState one; one.stage=Stage::Reply; one.conv.value="It's 72 and sunny."; one.twRevealLen=99; ++one.replyRevision;
   nowMs=6090; paintReplyText(one); assert(f.a=="Exit"&&f.b.empty()&&f.pages==1); }
 // A short message first, in a fresh conversation, stays big.
 { AgentState q; q.stage=Stage::Reply; q.conv.value="Done."; q.conv.more={"Anything else?"}; q.twRevealLen=10; ++q.replyRevision;
   nowMs=6050; paintReplyText(q); assert(f.answer=="Done."&&f.pages==2&&!q.eyesUp); }
 // Agent mode stays on page 1; B shows the next one. No A label (A is Stop, above).
 AgentState n; n.stage=Stage::Recording; n.continuous=true; n.conversationView=AgentState::ConversationView::Reply;
 n.conv.value="Okay."; n.conv.more={"Anything else?"}; ++n.replyRevision; nowMs=6100; beginRecordingView(n,nowMs);
 assert(f.answer=="Okay."&&f.page==0&&f.pages==2&&f.b=="Next"&&f.a.empty()&&f.hint.empty()&&f.top&&f.dot);
 assert(nextListeningPage(n)); nowMs=6140; paintRecordingBorder(n,nowMs,false);
 assert(f.answer=="Anything else?"&&f.page==1&&f.b.empty()&&!nextListeningPage(n));
 // Your words take the bottom row while you speak.
 n.conversationView=AgentState::ConversationView::User; strcpy(n.transcript,"and tomorrow"); ++n.transcriptRevision;
 nowMs=6180; paintRecordingBorder(n,nowMs,false); assert(f.line=="and tomorrow"&&f.pages==0&&f.answer=="Anything else?");
 // The ring keeps moving between content changes, at about 30 frames a second, without a full repaint.
 { const int paints=f.paints, ring=dots; nowMs=6215; paintRecordingBorder(n,nowMs,false); nowMs=6220; paintRecordingBorder(n,nowMs,false);
   assert(f.paints==paints&&dots==ring+1); }
 // Onboarding Talk mode: 4 reply rows, 1-line answers promoted to Reply, footer drawn.
 { AgentState ob; ob.onboardingTalk=true; ob.stage=Stage::Reply; ob.conv.value="Nice to meet you!"; ob.twRevealLen=ob.conv.value.size(); ++ob.replyRevision;
   computeDialogueLayout(ob); assert(ob.agentMaxLines==4&&ob.agentTextH==4*24);
   nowMs=7000; paintReplyText(ob);
   assert(f.reply=="Nice to meet you!"&&f.answer.empty()&&f.rows==4&&f.talkFooter&&f.a.empty()); }
}
'''
with tempfile.TemporaryDirectory() as directory:
    p = Path(directory); (p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS conversation composition: hint/line/reading/reply per state, reply buttons and pages, hands-free pages and ring, eye size tween, mic bob, repaint pacing, agent-mode scroll and takeover, documents')
