"""Host test of core/sleep_wake.h: wake classification, nap length, upload drain."""
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[1]
code=r'''
#include <cassert>
#include "core/sleep_wake.h"
using namespace core::sleep_wake;
int main(){
 const Inputs idle{0xFF,0xFF,0xFF};
 const uint8_t c=portBit(IOX_BUTTON_C),pg=portBit(IOX_CHARGER_PG),imu=portBit(IOX_IMU_INT1);
 Inputs pressed=idle;pressed.port1&=(uint8_t)~c;
 // A held button wakes, with or without the interrupt.
 assert(classify(idle,pressed,true)==Wake::Button);
 assert(classify(idle,pressed,false)==Wake::Button);
 // Releasing the C sleep hold is not a wake.
 assert(classify(pressed,idle,true)==Wake::None);
 // An interrupt with every port unchanged is a tap released before the read.
 assert(classify(idle,idle,true)==Wake::Button);
 assert(classify(idle,idle,false)==Wake::None);
 // Another input changing (IMU line) is not a wake.
 Inputs moved=idle;moved.port0&=(uint8_t)~imu;
 assert(classify(idle,moved,true)==Wake::None);
 // Plug-in wakes on the edge only; staying plugged in (USB sleep) does not.
 Inputs plugged=idle;plugged.port2&=(uint8_t)~pg;
 assert(classify(idle,plugged,true)==Wake::ExternalPower);
 assert(classify(plugged,plugged,false)==Wake::None);
 // Nap: backstop, shortened by the handoff deadline and by an alarm, never zero.
 assert(napMs(0,3600000,60000,-1)==60000);
 assert(napMs(3590000,3600000,60000,-1)==10000);
 assert(napMs(3600000,3600000,60000,-1)==60000);
 assert(napMs(0,3600000,60000,5000)==5000);
 assert(napMs(0,3600000,60000,0)==1);
 // Drain: active or fresh pending work; retry-backoff items alone do not count.
 assert(uploadDrainWanted(1,0,0)&&uploadDrainWanted(0,2,1));
 assert(!uploadDrainWanted(0,1,1)&&!uploadDrainWanted(0,0,0));
 // Gauge plug-in: real charge current only; discharge and noise do not count.
 assert(gaugeShowsCharging(kPluggedChargeMa)&&gaugeShowsCharging(400));
 assert(!gaugeShowsCharging(kPluggedChargeMa-1)&&!gaugeShowsCharging(0)&&!gaugeShowsCharging(-30));
}
'''
with tempfile.TemporaryDirectory() as directory:
    root=Path(directory);(root/'test.cpp').write_text(code)
    subprocess.run(['c++','-std=c++11','-Wall','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(root/'test.cpp'),'-o',str(root/'test')],check=True)
    subprocess.run([str(root/'test')],check=True)
print('PASS sleep wake rules: held/tapped buttons wake, release and other inputs do not, plug-in edge only, nap bounds, upload drain, gauge plug-in')
