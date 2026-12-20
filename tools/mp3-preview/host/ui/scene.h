#pragma once
// Host-only adapter for the recorder's real scene-building code.
#include <array>
#include "ui/rounded_fill.h"
#include <algorithm>
#include <string>
#include <cmath>
#include "ui/safe_area_layout.h"
#include "ui/row_ink_alignment.h"
#include "ui/row_icon.h"
#include "ui/proposals/design_system.h"
#include "../../../../lib/TB_TFT_eSPI/Fonts/glcdfont.c"
namespace ui {
struct Rect { int16_t x,y,w,h; };
namespace scene {
enum class TextAlign { TopLeft, TopCenter, MiddleCenter };
enum class FrameStyle { Plain, Dialogue, Speech };
struct Node {
 FrameStyle frameStyle=FrameStyle::Plain; bool scrollOnFocus=false;
 bool smoothFill=false;
 bool screenRegion=false; int kind=0,z=0,radius=0,strokeWidth=0; Rect rect{};
 std::string id; uint16_t fgColor=0,bgColor=0; uint16_t fillColor=0,strokeColor=0,bg=0; std::string text; int scale=1;
 TextAlign align=TextAlign::TopLeft; const uint8_t* bitmap=nullptr; int sw=0,sh=0,bpp=1;
};
struct Scene {
 std::array<Node,96> nodes; int count=0;
 void clear(){count=0;}
 Node* addRect(const char* id,Rect r,uint16_t color,int radius=0,int z=0){
  auto& n=nodes.at(count++);n=Node{};n.id=id;n.rect=r;n.fillColor=color;n.radius=radius;n.z=z;return &n;
 }
 Node* addLabel(const char* id,Rect r,const char* txt,uint16_t fg,uint16_t bg,int scale=1,TextAlign align=TextAlign::TopLeft,int z=0){
  auto n=addRect(id,r,fg,0,z);n->kind=1;n->text=txt;n->fgColor=fg;n->bgColor=bg;n->bg=bg;n->scale=scale;n->align=align;return n;
 }
 Node* addLine(const char* id,int x,int y,int xx,int yy,uint16_t color,int z=0){auto n=addRect(id,{(int16_t)x,(int16_t)y,(int16_t)xx,(int16_t)yy},color,0,z);n->kind=2;return n;}
 Node* addBitmap(const char* id,Rect r,const uint8_t* bits,int sw,int sh,uint16_t fg,uint16_t bg,int z=0,int bpp=1){auto n=addRect(id,r,fg,0,z);n->kind=3;n->bitmap=bits;n->sw=sw;n->sh=sh;n->bg=bg;n->bpp=bpp;return n;}
 Node* addCircle(const char* id,int x,int y,int radius,uint16_t color,int stroke=1,uint16_t fill=0,bool filled=false,int z=0){auto n=addRect(id,{(int16_t)x,(int16_t)y,(int16_t)radius,(int16_t)radius},filled?fill:color,0,z);n->kind=4;n->strokeWidth=filled?0:stroke;return n;}
 Node* find(const char* id){for(int i=0;i<count;i++)if(nodes[i].id==id)return &nodes[i];return nullptr;}
 void addProgressBar(const char* id,Rect r,unsigned value,unsigned maximum,uint16_t track,uint16_t fill,int radius,int z){addRect(id,r,track,radius,z);r.w=maximum?r.w*std::min(value,maximum)/maximum:0;if(r.w)addRect(id,r,fill,radius,z+1);}
 template<class C>void render(C& c){
  std::stable_sort(nodes.begin(),nodes.begin()+count,[](const Node&a,const Node&b){return a.z<b.z;});
  for(int i=0;i<count;i++){
   const auto& n=nodes[i];auto r=n.rect;
   if(n.kind==0){
    if(n.frameStyle!=FrameStyle::Plain){
     ui::pixel_dialogue::draw(c,{r.x,r.y,r.w,r.h},n.strokeColor,n.fillColor);
     if(n.frameStyle==FrameStyle::Speech)ui::pixel_dialogue::speechCorner(c,r.x,r.y,n.strokeColor,n.fillColor);
     continue;
    }
    if(!n.radius){
     c.fillRect(r.x,r.y,r.w,r.h,n.fillColor);
     if(n.strokeWidth){c.fillRect(r.x,r.y,r.w,1,n.strokeColor);c.fillRect(r.x,r.y+r.h-1,r.w,1,n.strokeColor);c.fillRect(r.x,r.y,1,r.h,n.strokeColor);c.fillRect(r.x+r.w-1,r.y,1,r.h,n.strokeColor);}
     continue;
    }
    if(n.smoothFill&&!n.strokeWidth){
     ui::rounded_fill::draw(c,{float(r.x),float(r.y),float(r.w),float(r.h),float(n.radius)},n.fillColor,n.bgColor,{r.x,r.y,r.w,r.h});continue;
    }
    for(int y=0;y<r.h;y++)for(int x=0;x<r.w;x++){
     int dx=x<n.radius?n.radius-x-1:x>=r.w-n.radius?x-(r.w-n.radius):0;
     int dy=y<n.radius?n.radius-y-1:y>=r.h-n.radius?y-(r.h-n.radius):0;
     if(dx*dx+dy*dy>n.radius*n.radius)continue;
     c.fillRect(r.x+x,r.y+y,1,1,n.strokeWidth&&(x==0||y==0||x==r.w-1||y==r.h-1)?n.strokeColor:n.fillColor);
    }
   } else if(n.kind==1){
#ifdef ORIGAMI_INSTRUMENT_FONT
    {
    const int size=n.scale==2?18:12;
    const int w=ui::proportional::width(n.text.c_str(),size),h=ui::proportional::height(n.text.c_str(),size);
    const int x=r.x+(n.align!=TextAlign::TopLeft?(r.w-w)/2:0);int y=r.y+(n.align==TextAlign::MiddleCenter?(r.h-h)/2:0);
    if(n.id.rfind("list.row.",0)==0){const auto id=n.id.substr(0,n.id.find_last_of('.'))+".bg";if(const auto* row=find(id.c_str())){
     y=ui::row_ink::textY(n.text.c_str(),size,row->rect.y,row->rect.h);
    }}
    ui::design::text(c,n.text.c_str(),x,y,size,n.fgColor,n.bgColor);
    continue;
    }
#endif
    int w=std::min((int)n.text.size()*6*n.scale,(int)r.w),h=8*n.scale;
    int x=r.x+(n.align!=TextAlign::TopLeft?r.w/2-w/2:0),y=r.y+(n.align==TextAlign::MiddleCenter?r.h/2-h/2:0);
    auto box=ui::safe_area::fitBox({x,y,w,h},n.screenRegion?ui::safe_area::Region::Screen:ui::safe_area::Region::Content);
    std::string text=n.text;
    if((int)text.size()*6*n.scale>box.w){while(text.size()&&(int)(text.size()+3)*6*n.scale>box.w)text.pop_back();text+="...";}
    c.fillRect(box.x,box.y,box.w,box.h,n.bgColor);
    for(unsigned j=0;j<text.size();j++)for(int col=0;col<5;col++)for(int row=0;row<8;row++)
     if(font[(unsigned char)text[j]*5+col]&(1<<row))c.fillRect(box.x+j*6*n.scale+col*n.scale,box.y+row*n.scale,n.scale,n.scale,n.fgColor);
   } else if(n.kind==2){
    int x=r.x,y=r.y,dx=abs(r.w-x),sx=x<r.w?1:-1,dy=-abs(r.h-y),sy=y<r.h?1:-1,e=dx+dy;
    for(;;){c.fillRect(x,y,1,1,n.fillColor);if(x==r.w&&y==r.h)break;int e2=2*e;if(e2>=dy){e+=dy;x+=sx;}if(e2<=dx){e+=dx;y+=sy;}}
   } else if(n.kind==4){
    for(int y=-r.w;y<=r.w;y++)for(int x=-r.w;x<=r.w;x++){int d=x*x+y*y;if(d<=r.w*r.w&&(!n.strokeWidth||d>=(r.w-1)*(r.w-1)))c.fillRect(r.x+x,r.y+y,1,1,n.fillColor);}
   } else {
    if(n.bpp==4&&n.id.rfind("list.row.",0)==0){const auto id=n.id.substr(0,n.id.find_last_of('.'))+".bg";if(const auto* row=find(id.c_str())){if(n.sw==r.w&&n.sh==r.h){ui::row_icon::icon(c,n.bitmap,n.sw,n.sh,r.x,row->rect.y,row->rect.h,n.fillColor,n.bg);continue;}r.y=ui::row_ink::iconY(n.bitmap,n.sw,n.sh,row->rect.y,row->rect.h);}}
    c.fillRect(r.x,r.y,r.w,r.h,n.bg);
    for(int y=0;y<r.h;y++)for(int x=0;x<r.w;x++){
     int sx=x*n.sw/r.w,sy=y*n.sh/r.h;
     if(n.bpp==4){
      const uint8_t pair=n.bitmap[sy*((n.sw+1)/2)+sx/2];const int a=sx&1?pair&15:pair>>4;
      const int red=(((n.fillColor>>11)&31)*a+((n.bg>>11)&31)*(15-a)+7)/15;
      const int green=(((n.fillColor>>5)&63)*a+((n.bg>>5)&63)*(15-a)+7)/15;
      const int blue=((n.fillColor&31)*a+(n.bg&31)*(15-a)+7)/15;
      c.fillRect(r.x+x,r.y+y,1,1,(red<<11)|(green<<5)|blue);
     }else if(n.bitmap[sy*((n.sw+7)/8)+sx/8]&(128>>(sx%8)))c.fillRect(r.x+x,r.y+y,1,1,n.fillColor);
    }
   }
  }
 }
};
inline void setCurrentScene(Scene*){}
}}
