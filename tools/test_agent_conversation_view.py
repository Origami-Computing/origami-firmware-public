"""Exercise the production conversation painter on an instrumented 280x240 surface."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <algorithm>
#include <cmath>
#include "ui/agent_conversation.h"
struct Surface {
  uint16_t pixels[280*240]; bool outside=false; bool swap=false;
  Surface(){ for(auto& p:pixels) p=0x1234; }
  void put(int x,int y,uint16_t c){ if(x<0||y<0||x>=280||y>=240){outside=true;return;} pixels[y*280+x]=c; }
  void fillRect(int x,int y,int w,int h,uint16_t c){ for(int j=y;j<y+h;++j)for(int i=x;i<x+w;++i)put(i,j,c); }
  void drawRect(int x,int y,int w,int h,uint16_t c){ fillRect(x,y,w,1,c);fillRect(x,y+h-1,w,1,c);fillRect(x,y,1,h,c);fillRect(x+w-1,y,1,h,c); }
  void fillCircle(int cx,int cy,int r,uint16_t c){ for(int j=-r;j<=r;++j)for(int i=-r;i<=r;++i) if(i*i+j*j<=r*r) put(cx+i,cy+j,c); }
  void pushImage(int x,int y,int w,int h,const uint16_t* d){ for(int j=0;j<h;++j)for(int i=0;i<w;++i){uint16_t v=d[j*w+i]; put(x+i,y+j,(uint16_t)((v>>8)|(v<<8)));} }
  void drawPixel(int x,int y,uint16_t c){ put(x,y,c); }
  uint16_t readPixel(int x,int y) const { return (x<0||y<0||x>=280||y>=240)?0xffff:pixels[y*280+x]; }
  bool getSwapBytes() const { return swap; } void setSwapBytes(bool v){ swap=v; }
  int width() const { return 280; } int height() const { return 240; }
  uint16_t at(int x,int y) const { return pixels[y*280+x]; }
  int inkIn(int x0,int y0,int x1,int y1) const { int n=0; for(int y=y0;y<y1;++y)for(int x=x0;x<x1;++x) if(at(x,y)!=0xffff) ++n; return n; }
  void rowsInk(int& top,int& bottom) const { top=240;bottom=-1; for(int y=0;y<240;++y)for(int x=0;x<280;++x) if(at(x,y)!=0xffff){ if(y<top)top=y; bottom=y; } }
};
namespace v=ui::agent_conversation;
int main(){
  const auto pose=ui::eye_rig::kPresets[0].pose;
  // Listening eyes are large and centred above the line; reply eyes are small, near the top.
  { Surface s; v::clear(s); v::EyeFrame e; v::eyes(s,pose,e); assert(!s.outside);
    int top,bottom; s.rowsInk(top,bottom); assert(top>=30 && bottom<=160 && bottom-top>=70);
    Surface r; v::clear(r); e.t=1; v::eyes(r,pose,e); int rt,rb; r.rowsInk(rt,rb); assert(rt>=10 && rb<=70 && rb-rt<=45); }
  // Your words: centred when short, nothing near the left edge.
  { Surface s; v::clear(s); v::line(s,"what's on my calendar",false); assert(!s.outside);
    int left=280,right=0; for(int y=180;y<230;++y)for(int x=0;x<280;++x) if(s.at(x,y)!=0xffff){left=std::min(left,x);right=std::max(right,x);}
    assert(left>24 && right<256 && std::abs((left+right)/2-140)<=3); assert(s.inkIn(0,0,280,180)==0); }
  // Long words: anchored right, faded to nothing at the left edge, still one line.
  { Surface s; v::clear(s); v::line(s,"what's on my calendar tomorrow and can you move the dentist to Friday please",false);
    assert(!s.outside); assert(s.inkIn(0,180,v::fadeFrom+1,240)==0); assert(s.inkIn(200,180,257,240)>0);
    assert(s.inkIn(257,180,280,240)==0); assert(s.inkIn(0,0,280,185)==0); }
  // Interim: the last word is grey.
  { Surface s; v::clear(s); v::line(s,"hello there",true);
    bool black=false,grey=false; for(int y=190;y<230;++y)for(int x=0;x<280;++x){ uint16_t p=s.at(x,y); if(p==0x0000)black=true; if(p==v::kInterim)grey=true; }
    assert(black&&grey); }
  // Reading your words: grey, with a light band crossing left to right every 2.4 s.
  { assert(v::sheenInk(140,0)==v::kInterim);                       // band still left of the screen
    // Its left edge is at x 300*t-110 (preview); the brightest column is 45 px right of it.
    const uint32_t t=1200; const int peak=(int)(-110+410*.5f)+45;
    auto green=[](uint16_t c){return (c>>5)&63;};
    assert(green(v::sheenInk(peak,t))>=green(v::kSheen)-1);
    assert(v::sheenInk(peak-46,t)==v::kInterim&&v::sheenInk(peak+46,t)==v::kInterim);
    const int half=green(v::sheenInk(peak-22,t)); assert(half>green(v::kInterim)&&half<green(v::kSheen)-2);
    assert(v::sheenInk(peak,t+v::kSheenMs)==v::sheenInk(peak,t));  // it repeats
    Surface s; v::clear(s); v::readingLine(s,"what's on my calendar",t); assert(!s.outside&&s.inkIn(0,0,280,195)==0);
    bool bright=false,black=false; for(int y=195;y<230;++y)for(int x=0;x<280;++x){uint16_t p=s.at(x,y); if(((p>>5)&63)>=((v::kSheen>>5)&63)-1)bright=true; if(p==0)black=true;}
    assert(bright&&!black);
    Surface e; v::clear(e); v::readingLine(e,nullptr,t); assert(e.inkIn(0,195,280,230)>0); }   // "Thinking..." before words arrive
  // Hints and the hands-free dot stay in the bottom band; the ring grows and fades.
  { Surface s; v::clear(s); v::hint(s,"Listening..."); v::liveDot(s,0); assert(!s.outside); assert(s.inkIn(0,0,280,v::bottomTop)==0);
    assert(s.at(14,210)==v::kLive&&s.at(14,215)==0xffff);
    Surface r; v::clear(r); v::liveDot(r,v::kRingMs/3); assert(r.at(14,218)!=0xffff&&r.at(14,218)!=v::kLive&&r.inkIn(0,0,280,v::bottomTop)==0);
    Surface q; v::clear(q); v::liveDot(q,v::kRingMs-1); assert(q.at(14,218)==0xffff); }
  // Button rows: icons and labels where the design puts them; dots up to five pages, then a count.
  { Surface s; v::clear(s); v::Footer f; f.a="Exit"; v::footer(s,f); assert(!s.outside&&s.inkIn(0,0,280,v::footerIconY)==0);
    assert(s.inkIn(24,207,48,226)>0&&s.inkIn(54,205,100,226)>0&&s.inkIn(100,200,280,240)==0);   // one page: A Exit only
    Surface p; v::clear(p); f.a="Back"; f.b="Next"; f.page=1; f.pages=3; v::footer(p,f);
    assert(p.at(127,216)==0&&p.at(140,216)==0&&p.at(153,216)==kUiScrollTrack&&p.inkIn(232,207,256,226)>0);
    int right=0; for(int y=200;y<230;++y)for(int x=160;x<231;++x) if(p.at(x,y)!=0xffff) right=std::max(right,x); assert(right<=226&&right>=222);
    Surface n; v::clear(n); f.page=6; f.pages=9; v::footer(n,f); assert(n.at(140,216)!=0&&n.inkIn(110,205,170,222)>0);
  }
  // Hands-free top row: A Stop on the left, padlock and "Hands-free" ending at x 256.
  { Surface s; v::clear(s); v::handsFreeRow(s); assert(!s.outside&&s.inkIn(0,32,280,240)==0);
    assert(s.inkIn(28,10,52,29)>0&&s.inkIn(57,10,90,24)>0);
    int right=0; for(int y=8;y<26;++y)for(int x=150;x<280;++x) if(s.at(x,y)!=0xffff) right=std::max(right,x); assert(right>=253&&right<=256); }
  // Lids deepen from 30% to 50% of "thinking" and back every 2.8 s, after settling.
  { namespace r=ui::eye_rig; assert(r::readingLidMix(0)==0&&std::fabs(r::readingLidMix(5600)-.3f)<.01f&&std::fabs(r::readingLidMix(4200)-.5f)<.01f);
    assert(std::fabs(r::readingLidMix(1400)-.5f)<.01f&&std::fabs(r::readingLidMix(2800)-.3f)<.01f);
    const float mid=r::readingLidMix(700); assert(mid>.3f&&mid<.5f); }
  // Reply: measured wrapping, five rows, scrollbar only when it overflows, no overflow outside.
  for(auto text:{"", "short", "A deliberately long sentence with measured proportional words and lines that keeps going for a while so it needs more than five rows of text on this little screen, really."}) {
    const int lines=v::count(text); assert(*v::skip(text,lines)==0);
    for(int scroll=0;scroll<=lines;++scroll){ Surface s; v::clear(s); v::reply(s,text,scroll,v::replyRows); assert(!s.outside);
      assert(s.inkIn(0,0,280,v::replyY-8)==0); assert(s.inkIn(0,v::replyY+v::replyRows*v::pitch,280,240)==0);
      assert((s.inkIn(266,0,269,240)>0)==(lines>v::replyRows)); }
  }
  // Onboarding's message marker sits in the top-right corner and only for several messages.
  { Surface s; v::clear(s); v::pageMarker(s,0,1); assert(s.inkIn(0,0,280,240)==0);
    v::pageMarker(s,1,12); assert(!s.outside&&s.inkIn(200,4,258,28)>0&&s.inkIn(0,30,280,240)==0&&s.inkIn(258,0,280,240)==0); }
  // Documents sit inside the dialogue border and stay in bounds.
  { Surface s; v::clear(s); v::documentEyes(s,pose); v::document(s,"A long note title that should be clipped safely","One\nTwo\nThree\nFour\nFive",0,false,"Kami: hello"); assert(!s.outside); }
}
'''
with tempfile.TemporaryDirectory() as directory:
    p = Path(directory); (p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS conversation painter: eye sizes, centred and faded one-line words, interim ink, reading sweep and lids, button rows, hands-free row and ring, reply rows and scrollbar, bounds')
