"""Exercise the actual alarm editor row builder with menu_list proportional font metrics."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
def function(source,signature):
    a=source.index(signature);b=source.index('{',a)+1;depth=1
    while depth:
        depth+=(source[b]=='{')-(source[b]=='}');b+=1
    return source[a:b]
code=r'''
#include "ui/menu_list.h"
#include <cassert>
#include <cstdio>
#include <cstring>
enum class EditField {Hours,Minutes,Sound,Vibration,Enabled};
EditField s_editField=EditField::Hours;bool s_adjustingField=false,s_editHighlight=true;
struct {int hour=0,minute=0,sound=0,vibration=0;bool enabled=true;}s_editAlarm;
const char* s_saveError=nullptr;int s_saveErrorRow=-1;
const char* sound="Daybreak";const char* vibration="Classic";
namespace sfx {namespace alarms {struct Preset{const char* name;};Preset preset(uint8_t){return {sound};}}}
namespace core {namespace alert_vibration {const char* name(int){return vibration;}}}
'''+function((ROOT/'src/apps/alarm_clock_app.cpp').read_text(),'static ui::ListItem editItemFn(')+r'''
void check(){
 assert(!editItemFn(4,nullptr).label);  // Four rows: no Save row (autosave).
 for(int i=0;i<4;++i){
  const auto item=editItemFn(i,nullptr);
  assert(item.label && item.label[0] && !ui::menu_list::cues(item).caret);
  {
   assert(ui::menu_list::hasValue(item));
   const int vx=ui::menu_list::valueX(item);
   const int lr=ui::menu_list::labelRight(item);
   const int tx=ui::menu_list::textX(item);
   assert(vx>tx && lr>tx && vx-lr>=ui::menu_list::valueGap);
  }
 }
 const auto t=editItemFn(0,nullptr);
 if(s_saveErrorRow!=0)assert(strlen(t.value)==5 && t.value[2]==':');
}
int main(){
 for(int hour=0;hour<24;++hour)for(int minute=0;minute<60;++minute){s_editAlarm.hour=hour;s_editAlarm.minute=minute;check();}
 for(const char* name:{"Daybreak","Sunrise","Morning Steps","Gentle Bells"}){sound=name;check();}
 for(const char* name:{"Classic","Soft reminder","Double tap","Long wave","Breathing","Three steps","Heartbeat","Patient nudge","Long-short","Dawn pulses","Custom 1","Off"}){
  vibration=name;for(int f=0;f<5;++f){s_editField=EditField(f);for(bool editing:{false,true}){s_adjustingField=editing;check();}}
 }
 s_saveError="Not saved";
 for(int row=0;row<4;++row){s_saveErrorRow=row;check();assert(!strcmp(editItemFn(row,nullptr).value,"Not saved"));
  for(int other=0;other<4;++other)if(other!=row)assert(strcmp(editItemFn(other,nullptr).value,"Not saved"));}
 puts("PASS actual alarm editor menu_list items: four rows, all 1440 times, all preset labels, every field/edit state and a failed autosave on each row");
}
'''
with tempfile.TemporaryDirectory() as directory:
    p=Path(directory);(p/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-I'+str(ROOT/'include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
