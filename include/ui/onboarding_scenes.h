#pragma once
#include "assets/kami_dialogue.h"
#include "ui/agent_conversation.h"
#include "ui/onboarding_power_view.h"
#include "apps/onboarding_demo.h"
#include "ui/onboarding_flow_view.h"
#include "ui/onboarding_connect_view.h"
#include "ui/qr_scanner_view.h"
#include "ui/list_view.h"
#include "ui/scene.h"
#include "ui/onboarding_menu_scene.h"
#include "assets/menu_icons.h"
#include "ui/agent_transition_motion.h"
#include "ui/listening_styles_generated.h"
// Studio adapters call the production painters. No HTML redraw of device UI.
namespace ui { namespace onboarding_scenes {
template<class C> void backPrompt(C& c,bool demo=false){
 ui::onboarding_approved::menuInstruction(c,true);
 c.fillRect(66,172,148,20,0xffff);c.fillRect(30,196,220,22,0xffff);
 ui::design::center(c,demo?"Hold A+B":"A+B",175);
 ui::design::center(c,demo?"to see a demo":"Continue back to home",199,16);
}
// Smooth coverage circles and strokes at the native framebuffer resolution.
template<class C> void circle(C& c,float cx,float cy,float r,uint16_t ink,uint16_t bg){
 for(int y=int(cy-r)-1;y<=int(cy+r)+1;++y)for(int x=int(cx-r)-1;x<=int(cx+r)+1;++x){
  int n=0;for(int sy=0;sy<4;++sy)for(int sx=0;sx<4;++sx){float dx=x+(sx+.5f)/4-cx,dy=y+(sy+.5f)/4-cy;if(dx*dx+dy*dy<=r*r)++n;}
  if(n)c.fillRect(x,y,1,1,ui::proportional::blend(ink,bg,n*255/16));
 }
}
template<class C> void loading(C& c,unsigned ms,int cy=86){
 for(int i=0;i<3;++i){float phase=ms*6.2831853f/1200-i*.9f;circle(c,124+i*16,cy-4*std::max(0.f,std::sin(phase)),3.4f,0x2104,0xffff);}
}
template<class C> void scannerLoading(C& canvas,unsigned elapsed){
 canvas.fillRect(0,0,280,240,0xffff);
 loading(canvas,elapsed);
 ui::design::center(canvas,"Loading",124,24);
}
template<class C> void customMenu(C& c,bool installed,bool more,unsigned ms,const char* const* names=nullptr,unsigned count=0){
 c.fillRect(0,0,280,240,0xffff);ui::onboarding_flow::promptArrows(c,ms);ui::design::center(c,"Custom Apps",16);
 struct Rows {const char* const* names;unsigned count;};
 const char* example[]={"Recipe Timer"};if(!names){names=example;count=installed?1:0;}Rows rows{names,count};
 ui::ListView list;list.totalItems=count+1;list.selected=more?list.totalItems-1:0;list.dialogueFrame=false;
 list.rowH=30;list.rowPitch=34;list.topPad=0;list.leftX=24;
 auto item=[](int i,void* ctx){auto& rows=*static_cast<Rows*>(ctx);ui::ListItem v;v.label=unsigned(i)<rows.count?rows.names[i]:"App Downloader";v.icon=assets::menu_icons::kTools;v.fg=kUiFg;return v;};
#ifdef ESP32
 auto& scene=ui::scene::scratchScene();scene.clear();
#else
 ui::scene::Scene scene;
#endif
 list.buildScene(scene,0,48,280,108,item,&rows,kUiSelBg,kUiSelFg,kUiBg,kUiMuted,kUiFg);ui::onboarding_menu::render(c,scene);
 ui::pixel_dialogue::draw(c,{24,164,232,60},0,0xffff);
 if(more){ui::design::center(c,"Download more apps by",170,16);ui::design::center(c,"visiting the App Downloader",187,16);ui::design::center(c,"in settings",204,16);}
 else{ui::design::center(c,"Installed apps appear",179,16);ui::design::center(c,"here in navigation",201,16);}
}
template<class C> void listeningBorder(C& c,unsigned ms){
 const auto& v=ui::listening_style::kStyles[0];
 float level=.3f+.25f*std::sin(ms*.006f)+.12f*std::sin(ms*.019f),width=v.minimum+(v.maximum-v.minimum)*level;
 float low=std::min(0.f,v.ax)+std::min(0.f,v.ay),span=std::abs(v.ax)+std::abs(v.ay);
 for(int y=0;y<240;++y)for(int x=0;x<280;++x){
  float qx=std::abs(x+.5f-141)-99,qy=std::abs(y+.5f-122)-78;
  float distance=std::max(0.f,-(std::hypot(std::max(qx,0.f),std::max(qy,0.f))+std::min(std::max(qx,qy),0.f)-39));
  float alpha=v.opacity*(1-ui::agent_motion::ease((distance-width*v.solid)/(width*(1-v.solid))));
  float t=ui::agent_motion::ease((v.ax*(x+.5f)/280+v.ay*(y+.5f)/240-low)/span);
  int r=std::lround(v.colors[0][0]+(v.colors[1][0]-v.colors[0][0])*t),g=std::lround(v.colors[0][1]+(v.colors[1][1]-v.colors[0][1])*t),b=std::lround(v.colors[0][2]+(v.colors[1][2]-v.colors[0][2])*t);
  c.fillRect(x,y,1,1,ui::proportional::blend(uint16_t((r>>3)<<11|(g>>2)<<5|(b>>3)),0xffff,uint8_t(alpha*255)));
 }
}
template<class C> void render(C& c,unsigned page,unsigned ms,unsigned selection,const char* detail){
 if(page>=160&&page<=162){ui::onboarding_power::render(c,page,ms);return;}
#ifdef SCREEN_STUDIO_HOST
 if(page==129 && !strcmp(detail,"scanner-startup") && ms<3000){scannerLoading(c,ms);return;}
#endif
 if(page==0)ui::onboarding_flow::welcome(c,ms);
 else if(page>=3&&page<=6){float angle=0;int held=0,success=0;sscanf(detail,"%f,%d,%d",&angle,&held,&success);ui::onboarding_flow::control(c,page,ms,angle,held,success);}
 else if(page==36)ui::onboarding_flow::selection(c,selection);
 else if(page>=37&&page<=39)ui::onboarding_flow::menu(c,page,selection);
#ifdef STUDIO_QR_VARIANTS
 else if(page>=40&&page<=42)ui::onboarding_flow::qr(c,page,selection==0,ms);
#else
 else if(page>=40&&page<=42)ui::onboarding_flow::qr(c,page);
#endif
#ifdef STUDIO_KAMI_NOD
 else if(page>=45&&page<=49)ui::onboarding_flow::build(c,page,ms,selection==1);
 else if(page==21||page==22)ui::onboarding_flow::speaking(c,page,ms);
#else
 else if(page>=45&&page<=49)ui::onboarding_flow::build(c,page);
#endif

#ifdef SCREEN_STUDIO_HOST
 else if(page==121){
 c.fillRect(0,0,280,240,kUiBg);onboarding_navigation::chrome(c,true);
 navigation_existing::s_page=0;navigation_existing::s_selection[0]=selection;
 navigation_existing::lesson=true;navigation_existing::practiced=true;
 ui::scene::Scene scene;navigation_existing::buildMenuScene(scene,280,240);scene.render(c);
 backPrompt(c);
 }
 else if(page==137){agent_transition_preview::render(c,ms,2,0);}
 else if(page==139){
  if(detail&&!strcmp(detail,"transition"))agent_transition_preview::render(c,ms,3,0);
  else if(detail&&!strcmp(detail,"long"))ui::agent_conversation::onboardingTalkReplyScene(c,"Start with one small step. Pick something you can finish today, and give yourself time to notice how it feels. Keep going gently.",int(selection),0,1);
  else ui::agent_conversation::onboardingTalkReplyScene(c,"Nice to meet you!",0,0,1);
 }
 else if(page==144){
  c.fillRect(0,0,280,240,kUiBg);
  onboarding_navigation::chrome(c,true);
  ui::raster::mask(c,assets::kami_dialogue::kBody,26,40,24,26,ui::agent_conversation::kLive,kUiBg);
  ui::raster::mask(c,assets::kami_dialogue::kEyes,30,47,16,10,kUiFg,ui::agent_conversation::kLive);
  ui::agent_conversation::onboardingTalkNoticeBox(c,detail&&detail[0]?detail:"I need Wi-Fi to chat. Let's connect.");
 }
 else if(page==138){agent_transition_preview::render(c,800,3,0);c.fillRect(112,120,60,32,0xffff);loading(c,ms,136);}

#endif
 else if(page==140){c.fillRect(0,0,280,240,0xffff);ui::onboarding_flow::promptArrows(c,ms);ui::onboarding_flow::nod(c,110,36,ms);
 ui::design::center(c,"With navigation complete",132);ui::design::center(c,"lets move on",156);}
 else if(page==126){c.fillRect(0,0,280,240,0xffff);ui::onboarding_flow::promptArrows(c,ms,true,false);ui::onboarding_flow::nod(c,110,24,ms);
 ui::design::center(c,"Public apps only need Wi-Fi.",104,18);ui::design::center(c,"Set up now?",128,18);
 const char* labels[]={"Set up Wi-Fi","Skip for now"};const uint8_t* icons[]={assets::menu_icons::kWifi,ui::onboarding_proposals::kSkip};
 ui::onboarding_proposals::rows(c,labels,icons,2,selection,148,36);
 }
 else if(page==135||page==136){
 c.fillRect(0,0,280,240,0xffff);ui::onboarding_flow::promptArrows(c,ms);ui::onboarding_flow::nod(c,110,36,ms);
 if(page==135){ui::design::center(c,"That's okay, we can",132);ui::design::center(c,"set this up later.",156);}
 else{ui::design::center(c,"Scan a QR code on the",120);ui::design::center(c,"Published Apps website",144);ui::design::center(c,"to download an app.",168);}
 }
 else if(page==133||page==134){customMenu(c,selection!=0,page==134,ms);}
 else if(page==124){
 const unsigned promptMs=ms;ms%=11000;
 using namespace ui::onboarding_flow;
 c.fillRect(0,0,280,240,0xffff);ui::onboarding_flow::promptArrows(c,promptMs);
 if(ms<2100){
  listeningBorder(c,ms);
  // Fade against the live listening gradient, not white. Snapshot before drawing
  // so overlapping arrow strokes cannot accumulate opacity.
  uint16_t paper[32*24];for(int y=0;y<24;++y)for(int x=0;x<32;++x)paper[y*32+x]=c.readPixel(224+x,8+y);
  struct GradientArrow {C& c;const uint16_t* paper;unsigned alpha;
   void fillRect(int x,int y,int w,int h,uint16_t ink){for(int yy=y;yy<y+h;++yy)for(int xx=x;xx<x+w;++xx)c.fillRect(xx,yy,1,1,ui::proportional::blend(ink,paper[(yy-8)*32+xx-224],alpha));}
  } gradient{c,paper,unsigned((1+cos(promptMs*.002244))*64)};
  onboarding_wifi::backArrow(c,kUiFg);ui::onboarding_intro::Mirror<GradientArrow> mirrored{gradient};onboarding_wifi::backArrow(mirrored,kUiFg);
  ui::design::center(c,"Listening...",26);
  for(int i=0;i<19;++i){int h=6+int(26*(1+std::sin(ms*.011+i*.8))*.5);c.fillRect(65+i*8,86-h/2,3,h,0xf945);}
  const auto speech=apps::onboarding::DemoSpeech::at(ms);
  const std::string words(speech.text,speech.count);
  const char* remaining=words.c_str();for(int line=0;*remaining&&line<3;++line){auto wrap=ui::proportional::line(remaining,232,ui::design::standard);std::string text(remaining,wrap.bytes);ui::design::center(c,text.c_str(),136+line*24);if(!wrap.next)break;remaining+=wrap.next;}
 }else if(ms<3100){
  nod(c,110,42,ms);ui::design::center(c,"Thinking",138);
  for(int i=0;i<3;++i)ui::pixel_dialogue::fillStepped(c,{120+i*16,173,7,7},2,((ms/300)%3==unsigned(i))?0:0xc618);
 }else{
  nod(c,110,32,ms);
  const auto speech=apps::onboarding::DemoSpeech::at(ms);
  const unsigned lengths[]={22,25,23};unsigned offset=0;
  for(unsigned line=0;line<3;++line){unsigned n=speech.count>offset?std::min(lengths[line],speech.count-offset):0;
   const std::string text(speech.text+offset,n);ui::design::center(c,text.c_str(),120+line*24);offset+=lengths[line];}
 }
 }
 else if(page>=120&&page<=134){
  using namespace ui::onboarding_flow;
  const uint16_t paper=page==132?kUiSuccessBg:0xffff;
  c.fillRect(0,0,280,240,paper);if(page!=130)promptArrows(c,ms,page!=132,page!=123,paper);
  if(page==128){qr(c,page,selection==0,ms);}
  else if(page==129){c.fillRect(0,0,280,240,0);qr_scanner_view::overlay(c);c.fillRect(0,0,280,35,0xffff);ui::design::center(c,"Hold steady over app QR",14,18);c.fillRect(0,194,280,46,0xffff);ui::design::choice(c,"A back",24,194,112,30,false);ui::design::choice(c,"B skip",144,194,112,30,false);}
  else if(page==121||page==133||page==134){
   ui::design::center(c,page==121?"Menu":"Custom Apps",18);
   if(page==121){pill(c,56,"Camera",true);pill(c,96,"Photos",false);ui::design::instruction(c,"Continue back to Home",24,160,232,32);ui::design::center(c,"Press A+B together",202);}
   else{if(selection)pill(c,56,"Recipe Timer",false);pill(c,102,"App Downloader",page==134);ui::design::center(c,page==134?"Install more apps here":"Installed apps appear here",160,18);ui::design::center(c,page==134?"C: Open   B: Continue":"B: Continue",192,18);}
  }else if(page==131){wifiError(c,"App could not install",detail&&detail[0]?detail:"Check the app QR and connection.",false,selection,80);
 c.fillRect(0,148,280,92,0xffff);const char* labels[]={"Try again","Skip"};const uint8_t* icons[]={ui::onboarding_proposals::kRestart,ui::onboarding_proposals::kSkip};ui::onboarding_proposals::rows(c,labels,icons,2,selection,148,36);
 }
  else if(page==130){loading(c,ms);ui::design::center(c,"Installing App",124,24);}
  else if(page==132){ui::design::center(c,"App installed!",92,24,0,paper);ui::design::center(c,detail&&detail[0]?detail:"Recipe Timer",134,18,0,paper);}
  else if(page==123){nod(c,110,48,ms,60);backPrompt(c,true);}
  else{
   const int kamiX=(page==127||page==120)?180:110;
   nod(c,kamiX,42,ms,60);
   if(page==120||page==127){
    struct HandPosition {C& c;int dx;void fillRect(int x,int y,int w,int h,uint16_t ink){c.fillRect(x+dx,y,w,h,ink);}} positionedHand{c,kamiX-180};
    hand(positionedHand,ms);
   }
   const char* l1=page==120?"Let's get started with":page==122?"You'll need an account":page==124?"Try a quick rice bowl.":page==125?"You can also download":page==126?"You need Wi-Fi and":"Follow this link to";
   const char* l2=page==120?"a tour of my navigation.":page==122?"to speak with me.":page==124?"Cook rice, add vegetables":page==125?"apps published on the web.":page==126?"an account. Set up now?":"view public apps.";
   if(page==127)centeredCopy(c,ui::onboarding_copy::published_browse,120);else{ui::design::center(c,l1,120);ui::design::center(c,l2,144);}
   if(page==122)ui::design::center(c,"Let's start with a demo.",172);
   if(page==124)ui::design::center(c,"and a fried egg. Enjoy!",168);
   if(page==126){ui::design::choice(c,"Set up",24,184,112,36,selection==0);ui::design::choice(c,"Skip",144,184,112,36,selection==1);}
  }
 }
 else if(page==141){
 c.fillRect(0,0,280,240,kUiBg);ui::onboarding_flow::promptArrows(c,ms);
 ui::onboarding_flow::nod(c,110,36,ms,60);
 ui::design::center(c,"To get started, please",120);
 ui::design::center(c,"follow the link on the",144);
 ui::design::center(c,"next page to create",168);
 ui::design::center(c,"an account",192);
 }
 else if(page==43){c.fillRect(0,0,280,240,kUiBg);loading(c,ms);ui::design::center(c,"Sending photo...",122,24);ui::design::center(c,"Waiting for web upload",160,18);}
 else if(page==100)ui::onboarding_connect::listening(c,false,0,0,"",ms);
 else if(page==101)ui::onboarding_connect::listening(c,true,selection+1,4,"",ms);
 else if(page==102)ui::onboarding_connect::listening(c,false,0,0,detail,ms);
 else if(page==103){c.fillRect(0,0,280,240,0);qr_scanner_view::overlay(c);}
 else if(page==150){ui::design::instruction(c,"Press B to take photo");}
 else if(page==151){ui::design::actions(c,"A retake","B send");}
 else if(page==113){c.fillRect(0,160,280,80,kUiBg);backPrompt(c);}
 else if(page==112){c.fillRect(0,160,280,80,kUiBg);ui::onboarding_approved::menuInstruction(c,true);}

#ifdef SCREEN_STUDIO_HOST
 else if(page==110){
  c.fillRect(0,0,280,240,kUiBg);
  onboarding_navigation::chrome(c,true);
  navigation_existing::s_page=0;navigation_existing::s_selection[0]=selection;
  navigation_existing::lesson=true;navigation_existing::practiced=false;
  ui::scene::Scene scene;navigation_existing::buildMenuScene(scene,280,240);scene.render(c);
  ui::onboarding_approved::menuInstruction(c,false);
 }

#endif
 else if(page==104){const std::string message(detail);const auto split=message.find('\n');ui::onboarding_flow::wifiError(c,message.substr(0,split).c_str(),split==std::string::npos?"":message.c_str()+split+1,false,selection);}
 else if(page==143){
 ui::onboarding_flow::wifiError(c,"Photo could not send",detail,false,selection,80);
 c.fillRect(0,148,280,92,0xffff);const char* labels[]={"Try again","Retake photo"};const uint8_t* icons[]={ui::onboarding_proposals::kRestart,assets::menu_icons::kCamera};ui::onboarding_proposals::rows(c,labels,icons,2,selection,148,36);
 }
 else if(page==105||page==106||page==142){
  const uint16_t bg=page!=105?kUiSuccessBg:0xffff;c.fillRect(0,0,280,240,bg);ui::onboarding_flow::promptArrows(c,ms,page!=142,page!=105,bg);
  if(page==105)loading(c,ms);
  else{
   circle(c,140,86,23,0,bg);circle(c,140,86,21.5f,bg,0);
   for(int y=68;y<104;++y)for(int x=123;x<157;++x){
    float d=100;for(int leg=0;leg<2;++leg){float ax=leg?136:128,ay=leg?95:86,bx=leg?153:136,by=leg?76:95;
     float vx=bx-ax,vy=by-ay,t=std::max(0.f,std::min(1.f,((x+.5f-ax)*vx+(y+.5f-ay)*vy)/(vx*vx+vy*vy)));
     d=std::min(d,std::hypot(x+.5f-ax-t*vx,y+.5f-ay-t*vy));}
    float a=std::max(0.f,std::min(1.f,2.1f-d));if(a)c.fillRect(x,y,1,1,ui::proportional::blend(0,bg,unsigned(a*255)));
   }
  }
  ui::design::center(c,page==105?"Connecting...":page==142?"Photo sent":"Connected",124,24,0,bg);
  ui::design::center(c,detail,160,18,0,bg);
 }
 else if(page==18){c.fillRect(0,0,280,240,kUiBg);
 // Preserve the canonical eye silhouette, with subpixel gaze and a soft blink.
 struct EyeMask {
  unsigned char* pixels;
  void fillRect(int x,int y,int w,int h,uint16_t ink){
   const unsigned char alpha=255-((ink>>11)&31)*255/31;
   for(int row=std::max(0,y-36);row<std::min(130,y-36+h);++row)
    for(int col=std::max(0,x-45);col<std::min(190,x-45+w);++col)pixels[row*190+col]=alpha;
  }
  float sample(int x,int y)const{return x>=0&&x<190&&y>=0&&y<130?pixels[y*190+x]:0;}
 };auto* mask=static_cast<unsigned char*>(ui::onboarding_flow::rasterScratch());if(!mask)return;std::fill(mask,mask+190*130,0);EyeMask eyes{mask};
 ui::onboarding_baked::eyes(eyes,0);
 auto ease=[](float t){t=std::max(0.f,std::min(1.f,t));return t*t*t*(t*(t*6-15)+10);};
 const float positions[][2]={{0,-6},{12,-11},{-13,-4},{-8,-12},{11,-3},{0,-6},{0,-6}};
 const unsigned time=ms%12000,step=time/2000;
 const float travel=ease((time%2000)/1350.f);
 const float dx=positions[step][0]+(positions[step+1][0]-positions[step][0])*travel;
 const float dy=positions[step][1]+(positions[step+1][1]-positions[step][1])*travel;
 float close=0;
 for(unsigned start:{2800u,7200u,10800u})if(time>=start&&time<start+360){
  unsigned t=time-start;close=t<110?ease(t/110.f):t<150?1:1-ease((t-150)/210.f);
 }
 const float scale=1-.96f*close;
 for(int y=26;y<162;++y){
  int run=24;uint16_t last=0xffff;
  for(int x=24;x<=252;++x){
   uint16_t color=0xffff;
   if(x<252){
    float sx=x-dx-45,sy=(y-dy-96)/scale+96-36;
    int ix=int(std::floor(sx)),iy=int(std::floor(sy));float fx=sx-ix,fy=sy-iy;
    float alpha=(eyes.sample(ix,iy)*(1-fx)+eyes.sample(ix+1,iy)*fx)*(1-fy)+(eyes.sample(ix,iy+1)*(1-fx)+eyes.sample(ix+1,iy+1)*fx)*fy;
    color=ui::proportional::blend(0,kUiBg,unsigned(alpha));
   }
   if(color!=last||x==252){if(last!=kUiBg)c.fillRect(run,y,x-run,1,last);run=x;last=color;}
  }
 }
 // Keep the half-wheel in the clear strip right of both eyes and dialogue.
 struct WheelEdge {C& c;void fillRect(int x,int y,int w,int h,uint16_t ink){
  x+=42;y-=26;const int right=std::min(280,x+w),bottom=std::min(164,y+h);
  if(x<right&&y>=0&&y<bottom)c.fillRect(x,y,right-x,bottom-y,ink);
 }} edge{c};
 ui::onboarding_flow::wheel(edge,0,false,kUiBg);
 ui::pixel_dialogue::draw(c,{24,164,232,60},0,0xffff);ui::onboarding_approved::wheelText(c,120000);}
 else if(page==30){
  // Seamless handoff into cine_camera View::Opening while agent transport pauses.
  c.fillRect(0,0,280,240,kUiBg);
  ui::design::center(c,"Opening camera",104,24,kUiFg,kUiBg);
  for(int i=0;i<3;++i){
   const unsigned phase=(ms/50u+24u-unsigned(i)*5u)%24u;
   const int rise=phase<6?int(phase):phase<12?int(12-phase):0;
   circle(c,120.f+i*20.f,161.f-float(rise),4.f,kUiFg,kUiBg);
  }
 }
 else if(page==34){
  // Celebratory onboarding completion screen: happy Kami eyes + copy drawn first,
  // then full-screen transparent-blended geometric confetti & starburst bursts on top.
  c.fillRect(0,0,280,240,kUiBg);
  // Happy Kami eyes with a snappy celebratory pop-in bounce.
  const float introT=std::min(1.f,float(ms)/420.f);
  const float bounce=introT<1.f?std::exp(-float(ms)/170.f)*std::cos(float(ms)*6.2831853f/320.f):0.f;
  const float nominal=72.f*(1.f+0.09f*bounce);
  const auto* happy=ui::eye_rig::preset("happy");
  const auto pose=happy?happy->pose:ui::eye_rig::kPresets[0].pose;
  float closure=(1.f-0.13f*bounce);
  if(ms>=1100u)closure*=ui::eye_rig::blink(uint32_t(ms-1100u)%4200u);
  ui::eye_rig::RectSurface<C> eyes{c,kUiBg};
  ui::eye_rig::drawRaster(eyes,0,28,280,124,pose,closure,kUiBg,nominal,0.f,0.f,false,255,0,-1,ui::eye_rig::kHomeSpacing,1.f);
  ui::design::center(c,"Congrats, you're",162,20,kUiFg,kUiBg);
  ui::design::center(c,"all done!",188,20,kUiFg,kUiBg);
  // True transparent alpha-compositing over the existing framebuffer pixel so
  // confetti overlapping black eyes or text has zero white halos or artifacts.
  const auto opening=ui::safe_area::opening(display_safe_area::kProfile);
  auto putBlend=[&](int x,int y,uint16_t color,float alpha){
   if(alpha<=0.02f||!ui::safe_area::contains(opening,x,y))return;
   const uint8_t a=uint8_t(std::min(255.f,alpha*255.f));
   if(a>=250){c.fillRect(x,y,1,1,color);return;}
   const uint16_t under=c.readPixel(x,y);
   c.fillRect(x,y,1,1,ui::proportional::blend(color,under,a));
  };
  auto drawCapsule=[&](float ax,float ay,float bx,float by,float r,uint16_t color,float opacity){
   if(opacity<=0.02f||r<=0.25f)return;
   const float vx=bx-ax,vy=by-ay,len2=vx*vx+vy*vy;
   const int x0=std::max(0,int(std::floor(std::min(ax,bx)-r-1.5f)));
   const int x1=std::min(279,int(std::ceil(std::max(ax,bx)+r+1.5f)));
   const int y0=std::max(0,int(std::floor(std::min(ay,by)-r-1.5f)));
   const int y1=std::min(239,int(std::ceil(std::max(ay,by)+r+1.5f)));
   for(int y=y0;y<=y1;++y)for(int x=x0;x<=x1;++x){
    const float px=x+0.5f,py=y+0.5f;
    const float t=len2>1e-4f?std::max(0.f,std::min(1.f,((px-ax)*vx+(py-ay)*vy)/len2)):0.f;
    const float d=std::hypot(px-ax-t*vx,py-ay-t*vy)-r;
    if(d<0.75f)putBlend(x,y,color,std::max(0.f,std::min(1.f,0.65f-d))*opacity);
   }
  };
  auto drawDot=[&](float cx,float cy,float r,uint16_t color,float opacity){
   if(opacity<=0.02f||r<=0.25f)return;
   const int x0=std::max(0,int(std::floor(cx-r-1.5f))),x1=std::min(279,int(std::ceil(cx+r+1.5f)));
   const int y0=std::max(0,int(std::floor(cy-r-1.5f))),y1=std::min(239,int(std::ceil(cy+r+1.5f)));
   for(int y=y0;y<=y1;++y)for(int x=x0;x<=x1;++x){
    const float d=std::hypot(x+0.5f-cx,y+0.5f-cy)-r;
    if(d<0.75f)putBlend(x,y,color,std::max(0.f,std::min(1.f,0.65f-d))*opacity);
   }
  };
  auto drawTriangle=[&](float cx,float cy,float r,float ang,uint16_t color,float opacity){
   if(opacity<=0.02f||r<=0.5f)return;
   float vx[3],vy[3];
   for(int i=0;i<3;++i){const float a=ang+i*2.0943951f;vx[i]=cx+r*std::cos(a);vy[i]=cy+r*std::sin(a);}
   const int x0=std::max(0,int(std::floor(cx-r-1.5f))),x1=std::min(279,int(std::ceil(cx+r+1.5f)));
   const int y0=std::max(0,int(std::floor(cy-r-1.5f))),y1=std::min(239,int(std::ceil(cy+r+1.5f)));
   for(int y=y0;y<=y1;++y)for(int x=x0;x<=x1;++x){
    const float px=x+0.5f,py=y+0.5f;
    float maxSigned=-1e6f;
    for(int i=0;i<3;++i){
     const int j=(i+1)%3;
     const float ex=vx[j]-vx[i],ey=vy[j]-vy[i],el=std::hypot(ex,ey);
     const float sd=((px-vx[i])*ey-(py-vy[i])*ex)/el;
     if(sd>maxSigned)maxSigned=sd;
    }
    if(maxSigned<0.75f)putBlend(x,y,color,std::max(0.f,std::min(1.f,0.65f-maxSigned))*opacity);
   }
  };
  // Reference confetti palette (RGB565).
  constexpr uint16_t kMint=0x1F11,kCoral=0xFAA9,kOrange=0xFBC5,kYellow=0xFE42,
                     kMagenta=0xC1D9,kNavy=0x314B,kPurple=0x6235;
  // Celebratory radial starburst pops across the full screen (above eyes & text).
  struct Burst{float cx,cy;int rays;float startAng,spanAng,maxR,thick;unsigned startMs,durMs;uint16_t color;};
  static constexpr Burst kBursts[]={
   {258.f,172.f,7,1.85f,2.85f,40.f,2.2f,60u,900u,kMint},
   {22.f,74.f,7,-1.15f,2.65f,36.f,2.0f,260u,850u,kOrange},
   {148.f,44.f,8,0.15f,5.45f,30.f,1.9f,760u,820u,kYellow},
   {242.f,62.f,7,1.95f,2.75f,34.f,1.9f,1420u,850u,kMagenta},
   {32.f,176.f,7,-1.25f,2.65f,36.f,2.0f,1700u,880u,kMint},
  };
  for(const auto& b:kBursts){
   if(ms<b.startMs||ms>b.startMs+b.durMs)continue;
   const float u=float(ms-b.startMs)/float(b.durMs);
   const float easeOut=1.f-(1.f-u)*(1.f-u)*(1.f-u);
   const float easeIn=u*u;
   const float r0=8.f+b.maxR*0.62f*easeIn;
   const float r1=10.f+b.maxR*easeOut;
   const float opacity=u<0.72f?1.f:std::max(0.f,1.f-(u-0.72f)/0.28f);
   const float thick=b.thick*(1.f-0.35f*u);
   if(r1<=r0+1.f)continue;
   for(int i=0;i<b.rays;++i){
    const float ang=b.startAng+(b.rays>1?b.spanAng*float(i)/float(b.rays-1):0.f);
    const float ca=std::cos(ang),sa=std::sin(ang);
    drawCapsule(b.cx+ca*r0,b.cy+sa*r0,b.cx+ca*r1,b.cy+sa*r1,thick,b.color,opacity);
   }
  }
  // Full-screen geometric confetti bursting & raining cleanly over eyes and text.
  enum Shape:uint8_t{Stick=0,Tri=1,Dot=2};
  struct Piece{float x0,y0,vx,vy,size,ang0,spin;unsigned startMs,durMs;uint16_t color;Shape shape;};
  static constexpr Piece kConfetti[]={
   // Full-screen burst from left, right, and top (wave 1: 0..240ms)
   {10.f,78.f,96.f,-72.f,6.5f,0.7f,2.4f,0u,2200u,kNavy,Stick},
   {14.f,92.f,155.f,-86.f,7.0f,-1.1f,-2.8f,20u,2300u,kCoral,Stick},
   {22.f,60.f,195.f,-52.f,4.4f,0.4f,3.1f,40u,2400u,kYellow,Tri},
   {12.f,118.f,130.f,-42.f,2.3f,0.f,0.f,50u,2100u,kYellow,Dot},
   {18.f,128.f,175.f,-22.f,4.2f,1.3f,-3.4f,30u,2200u,kMagenta,Tri},
   {14.f,144.f,220.f,-34.f,2.4f,0.f,0.f,70u,2300u,kCoral,Dot},
   {12.f,152.f,145.f,14.f,7.5f,1.0f,2.6f,50u,2350u,kOrange,Stick},
   {16.f,164.f,110.f,32.f,6.2f,-0.8f,-2.2f,90u,2200u,kNavy,Stick},
   {10.f,176.f,185.f,36.f,7.2f,0.45f,1.9f,110u,2400u,kOrange,Stick},
   {20.f,136.f,260.f,-68.f,4.1f,2.1f,3.6f,60u,2200u,kMint,Tri},
   {18.f,148.f,190.f,10.f,2.3f,0.f,0.f,100u,2150u,kPurple,Dot},
   // Right emitter arcing across center & left
   {270.f,140.f,-145.f,-118.f,7.0f,0.12f,-2.1f,30u,2350u,kMint,Stick},
   {266.f,128.f,-195.f,-86.f,4.4f,0.9f,3.2f,50u,2300u,kMint,Tri},
   {268.f,108.f,-125.f,-58.f,4.2f,-0.5f,-2.9f,80u,2200u,kYellow,Tri},
   {266.f,122.f,-240.f,-38.f,4.2f,1.7f,3.5f,60u,2300u,kMagenta,Tri},
   {264.f,138.f,-175.f,-26.f,2.4f,0.f,0.f,100u,2200u,kMagenta,Dot},
   {270.f,152.f,-110.f,-40.f,2.2f,0.f,0.f,120u,2100u,kYellow,Dot},
   {266.f,160.f,-160.f,-16.f,4.3f,0.3f,-3.0f,70u,2250u,kCoral,Tri},
   {268.f,170.f,-195.f,12.f,6.8f,-0.75f,2.3f,40u,2350u,kNavy,Stick},
   {270.f,156.f,-95.f,26.f,6.2f,1.1f,-2.6f,90u,2200u,kOrange,Stick},
   {266.f,184.f,-140.f,34.f,2.3f,0.f,0.f,110u,2250u,kPurple,Dot},
   // Upper-center shower drifting straight across eyes & text
   {92.f,12.f,28.f,72.f,6.6f,0.5f,2.7f,80u,2300u,kCoral,Stick},
   {136.f,10.f,-16.f,86.f,4.3f,-0.7f,-3.1f,120u,2350u,kMint,Tri},
   {176.f,12.f,22.f,78.f,6.8f,1.2f,2.2f,150u,2300u,kYellow,Stick},
   {208.f,14.f,-34.f,82.f,2.4f,0.f,0.f,180u,2200u,kMagenta,Dot},
   {64.f,14.f,38.f,68.f,4.2f,1.6f,-2.9f,200u,2250u,kPurple,Tri},
   // Second staggered full-screen wave (t=900..1650ms)
   {12.f,166.f,170.f,-102.f,6.8f,-0.6f,2.5f,950u,2350u,kCoral,Stick},
   {18.f,120.f,210.f,-54.f,4.3f,0.5f,-3.2f,1080u,2250u,kMint,Tri},
   {118.f,10.f,34.f,94.f,6.6f,-0.4f,2.9f,1150u,2300u,kOrange,Stick},
   {162.f,10.f,-26.f,98.f,4.3f,0.9f,-2.6f,1220u,2250u,kYellow,Tri},
   {268.f,82.f,-180.f,-24.f,6.8f,0.8f,-2.4f,1280u,2250u,kNavy,Stick},
   {266.f,102.f,-225.f,8.f,4.3f,-1.0f,3.1f,1360u,2150u,kMagenta,Tri},
   {264.f,150.f,-155.f,-38.f,6.6f,-0.4f,2.7f,1440u,2050u,kCoral,Stick},
   {84.f,14.f,46.f,88.f,2.4f,0.f,0.f,1520u,2000u,kMint,Dot},
   {196.f,14.f,-42.f,92.f,6.5f,0.6f,-2.5f,1580u,1950u,kPurple,Stick},
  };
  for(const auto& p:kConfetti){
   if(ms<p.startMs||ms>p.startMs+p.durMs)continue;
   const float dt=float(ms-p.startMs)/1000.f;
   const float u=float(ms-p.startMs)/float(p.durMs);
   // Snappy burst with aerodynamic drag + gentle gravity drift across the full screen.
   const float drag=(1.f-std::exp(-dt*2.1f))/2.1f;
   const float cx=p.x0+p.vx*drag;
   const float cy=p.y0+p.vy*drag+26.f*dt*dt;
   const float pop=u<0.08f?u/0.08f:1.f;
   const float fade=u>0.78f?std::max(0.f,1.f-(u-0.78f)/0.22f):1.f;
   const float ang=p.ang0+p.spin*dt;
   if(p.shape==Stick){
    const float hl=p.size*pop,dx=hl*std::cos(ang),dy=hl*std::sin(ang);
    drawCapsule(cx-dx,cy-dy,cx+dx,cy+dy,1.3f,p.color,fade);
   }else if(p.shape==Tri){
    drawTriangle(cx,cy,p.size*pop,ang,p.color,fade);
   }else{
    drawDot(cx,cy,p.size*pop,p.color,fade);
   }
  }
 }
 else if(page==25)ui::onboarding_approved::navigation(c,25,120000,selection);
 else if(page==21||page==22){
  ui::onboarding_approved::background(c,page,120000,88,120,page==22,true);
  c.fillRect(34,132,212,80,kUiBg);
  ui::onboarding_approved::draftText(c,ui::onboarding_approved::wrap(ui::onboarding_approved::copy(page)),10000,selection,120,true);
 }
 else {c.fillRect(0,0,280,240,kUiBg);}
}
}

}
