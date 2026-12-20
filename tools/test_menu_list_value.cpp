// menu_list value column, muted labels and fixed-colour indicators.
// c++ -std=c++17 -Iinclude tools/test_menu_list_value.cpp
#include "ui/menu_list.h"
#include "assets/menu_extra_icons.h"
#include <array>
#include <cassert>
#include <cstdio>
struct Canvas {
 std::array<uint16_t,280*240> pixels{};
 void fillRect(int x,int y,int w,int h,uint16_t color){
  assert(x>=0&&y>=0&&x+w<=280&&y+h<=240);
  for(int yy=y;yy<y+h;++yy)for(int xx=x;xx<x+w;++xx)pixels[yy*280+xx]=color;
 }
 uint16_t at(int x,int y)const{return pixels[y*280+x];}
};
using namespace ui::menu_list;
static ui::ListItem items[4];
static ui::ListItem itemAt(int i){return items[i];}
static Canvas canvas;
static void paintSel(int sel){Layout L;Pose p;p.top=L.top+sel*L.pitch;p.bottom=p.top+L.height;p.scroll=0;paint(canvas,p,4,sel,itemAt);}
static bool rowHas(int row,int x0,int x1,uint16_t color){
 Layout L;const int y=L.top+row*L.pitch;
 for(int yy=y;yy<y+L.height;++yy)for(int x=x0;x<x1;++x)if(canvas.at(x,yy)==color)return true;
 return false;
}
static bool rowInk(int row,int x0,int x1,uint16_t paper){
 Layout L;const int y=L.top+row*L.pitch;
 for(int yy=y+4;yy<y+L.height-4;++yy)for(int x=x0;x<x1;++x)if(canvas.at(x,yy)!=paper)return true;
 return false;
}
int main(){
 const uint16_t green=0x07E0;
 items[0].label="A very long label that would run straight into its value";items[0].value="1/60";items[0].icon=assets::menu_extra_icons::kShutter;
 items[1].label="7:30";items[1].choice=true;items[1].checked=true;items[1].indicatorFg=green;
 items[2].label="8:15";items[2].fg=kUiMuted;items[2].choice=true;
 items[3].label="Time";items[3].value="07:30";items[3].editing=true;items[3].blinkOn=true;
 // Unselected row 0: grey value right-aligned ending by x=248, nothing between label clip and value.
 paintSel(1);
 const int vx=valueX(items[0]);
 assert(vx<valueRight&&vx>textX(items[0]));
 assert(labelRight(items[0])==vx-valueGap);
 assert(rowHas(0,vx,valueRight+1,kValueInk));
 assert(!rowInk(0,labelRight(items[0]),vx,0xffff));   // clean >=8px gap
 assert(!rowInk(0,valueRight+1,268,0xffff));          // no chevron after value
 // Selected row 1: green dot inside black pill; unselected row 2 muted.
 assert(rowHas(1,248,256,green));
 assert(rowHas(2,32,120,kUiMuted)&&!rowHas(2,32,120,0x0000));
 // Editing value is blue.
 assert(rowHas(3,valueX(items[3]),valueRight+1,kUiEdit));
 // Selected row 0: value turns white in the pill, gap stays pill-black.
 paintSel(0);
 assert(rowHas(0,vx,valueRight+1,0xffff));
 assert(!rowInk(0,labelRight(items[0]),vx,0x0000));
 // Unselected checked row keeps green on white; selected muted row inverts to white.
 assert(rowHas(1,248,256,green));
 paintSel(2);
 assert(rowHas(2,32,120,0xffff));
 // Default rows keep the original pure black/white rendering.
 items[2].fg=0xffff;paintSel(1);assert(rowHas(2,32,120,0x0000));
 std::printf("PASS menu_list value column, muted labels, fixed indicators\n");
}
