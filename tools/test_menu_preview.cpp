#include "ui/menu_motion.h"
#include <cassert>
#include <cstdio>
// The menu highlight and list scroll snap: every sample, including the one
// taken in the same millisecond as move(), is already the target pose.
static void expect(const ui::menu_list::Pose& p,float top,float scroll){
 assert(p.top==top&&p.bottom==top+ui::menu_list::rowHeight&&p.scroll==scroll);
}
int main(){
 using namespace ui::menu_list;
 static_assert(duration==0,"Menu highlight snaps; no transition");
 Motion m;m.reset(0,0,0);expect(m.sample(0),16,0);
 m.move(1,0,5);expect(m.sample(5),72,0);expect(m.sample(6),72,0);           // down one row
 m.move(4,1,9);expect(m.sample(9),240,56);                                  // down, list scrolls one row
 m.move(5,2,10);expect(m.sample(10),296,112);                               // next step 1 ms later
 m.move(2,2,11);expect(m.sample(11),128,112);                               // up, no scroll
 m.move(1,1,12);expect(m.sample(12),72,56);                                 // up, list scrolls back
 m.move(1,1,4000000000u);expect(m.sample(4000000000u),72,56);               // late timestamps
 assert(m.durationMs==0);                                                   // State::draw stops "moving" on the same frame
 puts("PASS menu highlight and list scroll snap in one frame");
}
