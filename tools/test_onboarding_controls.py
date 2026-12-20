"""Exercise the production lesson state and native rendering repeatedly."""
from pathlib import Path
import json, os, shlex, subprocess, tempfile
ROOT=Path(__file__).resolve().parents[1]
CONTROL_DEMO_CPP=r'''
#define SCREEN_STUDIO_HOST 1
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>
#include "ui/default_font_metrics.h"
#ifdef ORIGAMI_INSTRUMENT_FONT
#include "Fonts/Instrument/data.inc"
#endif
#include "ui/list_row.h"
#include "ui/onboarding_flow_view.h"
#include "apps/onboarding_controls.h"
struct Commands {
    bool first=true;
    uint16_t pixels[280*240]={};
    uint16_t readPixel(int x,int y)const{return x>=0&&x<280&&y>=0&&y<240?pixels[y*280+x]:kUiBg;}
    void fillRect(int x,int y,int w,int h,uint16_t color) {
        if(!w || !h) return;
        if(x<0 || y<0 || w<0 || h<0 || x+w>280 || y+h>240)
            throw std::runtime_error("Draw outside physical display");
        for(int row=y;row<y+h;++row)std::fill(pixels+row*280+x,pixels+row*280+x+w,color);
        printf("%s[%d,%d,%d,%d,%u]",first?"":",",x,y,w,h,color);
        first=false;
    }
};
int main(int argc,char** argv) {
    if(argc!=5||strcmp(argv[1],"--control-demo")!=0) return 2;
    using apps::onboarding::Controls;Controls lesson;lesson.reset(atoi(argv[2]));
    unsigned haptics=0;bool done=false;std::stringstream stream(argv[3]);std::string event;
    while(std::getline(stream,event,';')){
        unsigned at=0;int value=0;char kind=0;sscanf(event.c_str(),"%u,%c,%d",&at,&kind,&value);
        if(lesson.complete(at)){const auto next=lesson.next();if(next==36)done=true;else lesson.reset(next);}
        if(done)continue;
        if(kind=='d'||kind=='u')haptics+=lesson.button(unsigned(value),kind=='d',at);
        if(kind=='r')haptics+=lesson.turn(value,at);
        if(kind=='x')haptics+=lesson.turn(value,at,true);
    }
    const unsigned now=strtoul(argv[4],nullptr,10);
    if(!done&&lesson.complete(now)){const auto next=lesson.next();if(next==36)done=true;else lesson.reset(next);}
    printf("{\"page\":%u,\"angle\":%.2f,\"held\":%s,\"success\":%s,\"haptics\":%u,\"done\":%s,\"pixels\":[",done?36:lesson.page,lesson.angleDegrees(),lesson.held?"true":"false",lesson.success?"true":"false",haptics,done?"true":"false");
    Commands c;if(done)ui::onboarding_flow::selection(c,0);else ui::onboarding_flow::control(c,lesson.page,now,lesson.angleDegrees(),lesson.held,lesson.success);
    printf("]}\n");return 0;
}
'''
cxx=shlex.split(os.environ.get('CXX','c++'))
with tempfile.TemporaryDirectory() as temp:
 tdir=Path(temp)
 exe=tdir/'controls'
 subprocess.run(cxx+['-std=c++17','-I'+str(ROOT/'include'),str(ROOT/'test/onboarding_host/controls.cpp'),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
 print('PASS 1000 repeated native hold/release, wrong button, reversal, threshold, rollback and timer-wrap runs')
 demo_src=tdir/'control_demo.cpp'
 demo_src.write_text(CONTROL_DEMO_CPP)
 binary=tdir/'control_demo'
 subprocess.run(cxx+['-std=c++17','-O2','-DORIGAMI_INSTRUMENT_FONT',
                     '-I'+str(ROOT/'tools/mp3-preview/host'),'-I'+str(ROOT/'include'),
                     '-I'+str(ROOT/'lib/TB_TFT_eSPI'),'-I'+str(ROOT/'lib/qrcodegen/src'),
                     '-x','c++',str(demo_src),str(ROOT/'src/ui/list_row.cpp'),
                     str(ROOT/'lib/qrcodegen/src/qrcodegen.c'),'-o',str(binary)],check=True)
 def render(page,events,now):
  return json.loads(subprocess.check_output([str(binary),'--control-demo',str(page),events,str(now)]))
 def pixel(frame,x,y):
  color=None
  for xx,yy,w,h,c in frame['pixels']:
   if xx<=x<xx+w and yy<=y<yy+h:color=c
  return color
 for direction in [-1,1]:
  events='0,d,0;100,u,0;700,w,0;710,d,1;800,u,1;1400,w,0;'
  events+=';'.join(f'{1410+i*10},r,{direction}' for i in range(4))
  for repeat in range(20):
   f=render(3,events,1480);assert f['page']==6 and f['success'] and f['angle']==direction*90 and f['haptics']==6
   assert pixel(f,30,120)==0x364a
   held=events+';2100,w,0;2200,d,2;10000,w,0'
   f=render(3,held,10000);assert f['page']==5 and f['held'] and not f['success'] and f['haptics']==6
   assert not f["success"]
   released=held+';10010,u,2'
   f=render(3,released,10010);assert f['success'] and not f['held'] and f['haptics']==7
   assert pixel(f,30,120)==0x364a
   f=render(3,released+';10560,w,0',10560);assert f['done'] and f['page']==36 and f['haptics']==7
 print('PASS 20 complete native rendered sequences, hard stops, held C, green success, haptic counts and final selection')
