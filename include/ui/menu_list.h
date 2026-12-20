#pragma once
#include "ui/menu_motion.h"
#include "ui/icon_motion.h"
#include "ui/focused_label.h"
#include "ui/list_row.h"
#include "ui/proportional_text.h"
#include "ui/rounded_fill.h"
#include "config/ui_theme.h"
#include <cmath>
#include <cstring>

// Shared four-row menu painter. Uses the existing surface, native icon masks,
// and ListView's input/window state; no extra framebuffer or navigation stack.
namespace ui { namespace menu_list {
struct Layout {int top=16,pitch=56,height=50,bottom=234;};
constexpr int fontSize=20, textLeft=68, textRight=246;
// Canvas rows [y0,y1) a draw changed. Empty when nothing needs a transfer.
struct Band {
 int y0=0,y1=0;
 constexpr Band()=default;
 constexpr Band(int top,int bottom):y0(top),y1(bottom){}
 explicit operator bool()const{return y1>y0;}
 // Adds a fractional span plus a pixel of anti-aliased edge either side.
 void add(float a,float b){
  const int lo=std::max(0,int(std::floor(a))-1),hi=std::min(240,int(std::ceil(b))+1);
  if(hi<=lo)return;
  if(!*this){y0=lo;y1=hi;}else{y0=std::min(y0,lo);y1=std::max(y1,hi);}
 }
};
constexpr Band kFullFrame{0,240};
// Optional right-aligned value (ListItem::value): grey on white, white in the
// pill, kUiEdit while editing. It replaces the caret unless valueCaret is set.
// The label ends valueGap px before the value (the marquee scrolls inside it).
constexpr int valueRight=248, valueGap=8;
constexpr uint16_t kValueInk=0x94B2; // #949494
inline int textX(const ListItem& item){return item.icon?textLeft:32;}
inline bool hasValue(const ListItem& item){return item.value&&*item.value;}
// Right-hand cues, placed so that no cue covers text. A caret marks a row that
// opens another screen; a dot marks a chosen or active row; both can show.
//   caret only: label ends 241       dot only: dot at 252, label ends 241
//   dot + caret: dot at 238, label ends 227
//   value: ends 248, 238 beside a caret, 11 px left of a dot.
//   valueScrolls: the label ends where its text does; the value window
//   starts valueGap after it. centered: no cue at all.
struct Cues {bool caret;int dotX,valueRight,labelRight;};
inline int labelWidth(const ListItem& item){return proportional::width(item.label?item.label:"",fontSize);}
inline Cues cues(const ListItem& item){
 if(item.centered)return {false,0,valueRight,textRight};
 const bool value=hasValue(item),caret=!item.choice&&item.opensScreen&&(!value||item.valueCaret);
 const int dot=item.checked?(caret?238:252):0;
 const int right=dot?dot-11:caret?238:valueRight;
 int end=value?right-proportional::width(item.value,fontSize)-valueGap:dot?dot-11:caret?241:textRight;
 if(value&&item.valueScrolls)end=std::min(right-valueGap,textX(item)+labelWidth(item));
 return {caret,dot,right,end};
}
inline int labelRight(const ListItem& item){return std::max(textX(item),cues(item).labelRight);}
// Left edge of the value's window: after the label for valueScrolls rows.
inline int valueLeft(const ListItem& item){return item.valueScrolls?labelRight(item)+valueGap:textX(item);}
inline int valueX(const ListItem& item){const int right=cues(item).valueRight;return hasValue(item)?std::max(valueLeft(item),right-proportional::width(item.value,fontSize)):right;}
// Pixels of a valueScrolls value that do not fit its window (0 otherwise).
inline int valueOverflow(const ListItem& item){
 return item.valueScrolls&&hasValue(item)?std::max(0,proportional::width(item.value,fontSize)-(cues(item).valueRight-valueLeft(item))):0;
}
// An unfocused label that does not fit ends in "..." instead of being cut
// mid-letter; the focused row scrolls the whole label instead.
inline const char* fitted(const char* label,int width,char (&out)[96]){
 if(proportional::width(label,fontSize)<=width)return label;
 size_t n=strnlen(label,sizeof(out)-4);
 for(;n;--n){while(n&&label[n-1]==' ')--n;memcpy(out,label,n);memcpy(out+n,"...",4);if(proportional::width(out,fontSize)<=width)return out;}
 return "...";
}
// The focused row's icon turns (unless the row is being edited in place).
inline bool spins(const ListItem& item){return item.spinColor&&item.icon&&!(item.editing&&!hasValue(item));}
// The focused row's moving text: the label, or the value of a valueScrolls row.
inline int textOffset(const ListItem& item,unsigned elapsed){
 if(item.valueScrolls)return focused_label::offset(elapsed,valueOverflow(item));
 if(item.centered)return 0;
 return focused_label::offset(elapsed,labelWidth(item)-(labelRight(item)-textX(item)));
}
template<class C> struct Ink {
 C& c; float y0,y1; bool highlight; bool editing; int clipLeft,clipRight; const Layout& layout; int clipTop,clipBottom;
 // Tinted ink: inkOff on white, inkOn inside the pill, blended by pill coverage.
 // Off keeps the original black/white inversion bit-for-bit.
 bool tinted=false; uint16_t inkOff=0,inkOn=0xffff;
 unsigned coverage(int x,int y)const{return highlight?rounded_fill::coverage({12,y0,256,y1-y0,float(layout.height)/2},x,y):0;}
 void fillRect(int x,int y,int w,int h,uint16_t color){
  const int x0=std::max(clipLeft,x),x1=std::min(clipRight,x+w);
  for(int yy=std::max(clipTop,y);yy<std::min(clipBottom,y+h);++yy){
   // Equal neighbouring pixels go out as one span: same pixels, fewer calls.
   int run=x0;uint16_t runColor=0;
   for(int xx=x0;xx<x1;++xx){
    uint16_t pixel;
    if(editing)pixel=rounded_fill::blend(kUiEdit,rounded_fill::blend(0,0xffff,coverage(xx,yy)),255-unsigned(color>>11)*255/31);
    else if(tinted){const unsigned cover=coverage(xx,yy);
     pixel=rounded_fill::blend(rounded_fill::blend(inkOn,inkOff,cover),rounded_fill::blend(0,0xffff,cover),255-unsigned(color>>11)*255/31);}
    else pixel=rounded_fill::blend(uint16_t(~color),color,coverage(xx,yy));
    if(xx>run&&pixel!=runColor){c.fillRect(run,yy,xx-run,1,runColor);run=xx;}
    runColor=pixel;
   }
   if(x1>run)c.fillRect(run,yy,x1-run,1,runColor);
  }
 }
};
// selected < 0 draws the rows with no highlight (focus is elsewhere on the screen).
template<class C,class Items> void paint(C& c,Pose p,int count,int selected,Items itemAt,unsigned focusedMs=0,Layout layout=Layout{},Band clip=kFullFrame){
 // Only rows inside clip are cleared and repainted; the result inside the
 // band is identical to a full-frame paint.
 if(!clip)return;
 c.fillRect(0,clip.y0,280,clip.y1-clip.y0,0xffff);
 const int clipTop=std::max(layout.top,clip.y0),clipBottom=std::min(layout.bottom,clip.y1);
 if(clipBottom<=clipTop)return;
 const auto selection=count&&selected>=0?itemAt(selected):ListItem{};
 const bool highlight=count && selected>=0 && (!selection.editing||selection.blinkOn);
 const float y0=p.top-p.scroll,y1=p.bottom-p.scroll;
 if(highlight)rounded_fill::draw(c,{12,y0,256,y1-y0,float(layout.height)/2},0,0xffff,{0,clipTop,280,clipBottom-clipTop});
 Ink<C> ink{c,y0,y1,highlight,false,0,280,layout,clipTop,clipBottom};
 for(int i=0;i<count;++i){
  int y=int(std::round(layout.top+i*layout.pitch-p.scroll));if(y+layout.height<=clipTop||y>=clipBottom)continue;
  const auto item=itemAt(i); const char* label=item.label?item.label:"";
  int x=textX(item),iconX=44;
  if(item.centered){
   // Icon and label centred together in the pill (12..268), spaced as in a row.
   const int left=140-((item.icon?textLeft-34:0)+labelWidth(item))/2;
   x=item.icon?left+textLeft-34:left;iconX=left+10;
  }
  const int baseline=proportional::rowBaseline(y,layout.height,fontSize);
  const bool value=hasValue(item);
  // Muted rows (fg == kUiMuted, e.g. disabled alarms) dim on white and
  // invert to white in the pill; the value carries the editing cue when set.
  ink.editing=item.editing&&!value;ink.clipLeft=x;ink.clipRight=item.centered?std::min(268,x+labelWidth(item)+1):labelRight(item);
  ink.tinted=item.fg==kUiMuted;ink.inkOff=kUiMuted;ink.inkOn=0xffff;
  // Keep the full caption; only its selected text window moves. Icons and
  // entry cues remain stationary, and short captions never change size.
  const int offset=i==selected?textOffset(item,focusedMs):0;
  char shortened[96];
  if(i!=selected&&!item.centered&&!item.valueScrolls)label=fitted(label,labelRight(item)-x,shortened);
  const int labelOffset=item.valueScrolls?0:offset;
  proportional::atBaseline(ink,label,x-labelOffset,baseline,fontSize,0,0xffff);
  const Cues cue=cues(item);
  if(value){
   const int vx=valueX(item);
   ink.editing=item.editing;ink.tinted=true;ink.inkOff=kValueInk;ink.inkOn=0xffff;
   ink.clipLeft=item.valueScrolls?valueLeft(item):vx;ink.clipRight=cue.valueRight+1;
   const char* shown=item.value;char shortValue[96];
   // valueScrolls: an unfocused value that does not fit ends in "...", the focused one scrolls.
   if(item.valueScrolls&&i!=selected)shown=fitted(item.value,cue.valueRight-valueLeft(item),shortValue);
   proportional::atBaseline(ink,shown,vx-(item.valueScrolls?offset:0),baseline,fontSize,0,0xffff);
  }
  ink.editing=false;ink.tinted=false;ink.clipLeft=0;ink.clipRight=280;
  const uint8_t* icon=item.icon;int size=item.iconSize;uint16_t iconColor=item.iconColor;
  if(i==selected&&spins(item))if(const uint8_t* turning=icon_motion::frame(item.icon,icon_motion::frameAt(focusedMs))){icon=turning;size=icon_motion::kSize;iconColor=item.spinColor;}
  if(icon){
   const int xx0=iconX-size/2,yy0=y+(layout.height-size)/2;
   for(int iy=0;iy<size;++iy){
    const int yy=yy0+iy;if(yy<clipTop||yy>=clipBottom)continue;
    int run=-1;uint16_t runColor=0;
    for(int ix=0;ix<=size;++ix){
     const int xx=xx0+ix,bit=iy*size+ix;
     const unsigned a=ix<size?((icon[bit/2]>>(bit%2?0:4))&15)*17:0;
     uint16_t pixel=0;
     if(a){
      const unsigned cover=ink.coverage(xx,yy);
      const auto bg=rounded_fill::blend(0,0xffff,cover);
      const auto fg=iconColor?iconColor:rounded_fill::blend(0xffff,0x9492,cover);
      pixel=rounded_fill::blend(fg,bg,a);
     }
     if(run>=0&&(!a||pixel!=runColor)){c.fillRect(xx0+run,yy,ix-run,1,runColor);run=-1;}
     if(a&&run<0){run=ix;runColor=pixel;}
    }
   }
  }
  if(cue.caret)for(int d=0;d<6;++d){ink.fillRect(249+d,y+layout.height/2-6+d,2,2,0);ink.fillRect(249+d,y+layout.height/2+4-d,2,2,0);}
  if(cue.dotX){
   // A fixed indicatorFg (e.g. green active-alarm dot) keeps its colour on
   // white and inside the black pill; zero keeps black/white inversion.
   if(item.indicatorFg){ink.tinted=true;ink.inkOff=ink.inkOn=item.indicatorFg;}
   for(int dy=-3;dy<=3;++dy)for(int dx=-3;dx<=3;++dx)if(dx*dx+dy*dy<=9)ink.fillRect(cue.dotX+dx,y+layout.height/2+dy,1,1,0);
   ink.tinted=false;
  }
 }
}
// Draws when something changed and returns the rows to transfer: the band the
// highlight swept since the last paint, the focused row for marquee/icon
// frames (focusDirty), or the whole frame for scrolling, entry and dirty.
struct State {
 Motion motion;Pose painted{};int selected=-1,first=-1;bool moving=false;unsigned lastFrame=0;
 unsigned focusAt=0,lastSeen=0;int lastTextOffset=-1,lastIconFrame=-1;uint32_t focusedHash=0;
 // FNV-1a of the focused label: restarts its marquee when the text changes
 // without retaining a per-menu copy in internal RAM.
 static uint32_t labelHash(const char* s){uint32_t h=2166136261u;while(*s)h=(h^(uint8_t)*s++)*16777619u;return h;}
 template<class C,class List,class Items> Band draw(C& c,List& list,Items items,unsigned now,bool dirty,bool focusDirty=false,int visibleRows=4,Layout layout=Layout{}){
  list.visibleRows=visibleRows;list.clampScroll();
  const auto focus=items(list.selected);
  const char* label=focus.label?focus.label:"";
  const uint32_t hash=labelHash(label);
  if(selected!=list.selected || hash!=focusedHash || now-lastSeen>200){
   focusedHash=hash;focusAt=now;
  }
  lastSeen=now;
  const int nextTextOffset=textOffset(focus,now-focusAt);
  const bool textMoved=nextTextOffset!=lastTextOffset;
  // A turning icon repaints its row once per frame (75 ms), like the marquee.
  const int nextIconFrame=spins(focus)?icon_motion::frameAt(now-focusAt):-1;
  if(nextIconFrame!=lastIconFrame)focusDirty=true;
  bool step=false;const int previous=selected;
  if(selected<0){motion.reset(list.selected,list.scrollFirst,now);dirty=true;}
  else if(selected!=list.selected||first!=list.scrollFirst){motion.move(list.selected,list.scrollFirst,now);moving=true;step=true;}
  selected=list.selected;first=list.scrollFirst;
  if(moving && now-lastFrame>=16)step=true;
  if(!dirty&&!step&&!textMoved&&!focusDirty)return {};
  const Pose pose=motion.sample(now);
  Band band;
  if(dirty||pose.scroll!=painted.scroll)band=kFullFrame;
  else{
   if(step){band.add(painted.top-painted.scroll,painted.bottom-painted.scroll);band.add(pose.top-pose.scroll,pose.bottom-pose.scroll);}
   // A new focus changes both rows' icon and caption at once, ahead of the highlight.
   auto addRow=[&](int i){const float y=float(layout.top+i*layout.pitch)-pose.scroll;band.add(y,y+layout.height);};
   if(textMoved||focusDirty)addRow(list.selected);
   if(previous!=list.selected){addRow(previous);addRow(list.selected);}
  }
  paint(c,pose,list.totalItems,list.selected,items,now-focusAt,layout,band);
  painted=pose;lastTextOffset=nextTextOffset;lastIconFrame=nextIconFrame;
  lastFrame=now;if(now-motion.at>=motion.durationMs)moving=false;
  return band;
 }
};
}}
