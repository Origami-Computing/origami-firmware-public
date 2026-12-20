"""Exercise the same Home rig and lossless return frames as the device."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / 'src/ui/home_eyes.cpp').read_text()
cache = src[src.index('static const uint16_t* framePixels('):src.index('static void prepareMotionCache(')]
reaction = src[src.index('namespace {\n// One preset,'):src.index('float sharedBlink(')]
code = r"""
#include "ui/eye_rig_raster.h"
#include "assets/reaction_pixels.h"
#include "core/pixel_rle.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
namespace rig=ui::eye_rig;
constexpr int kCacheW=184,kHeight=170,kTop=42,kWakeW=196,kWakeH=144;
constexpr uint16_t TFT_WHITE=0xffff;
constexpr int MALLOC_CAP_SPIRAM=0,MALLOC_CAP_8BIT=0;
bool available=false;
void* heap_caps_malloc(size_t n,int){return available?malloc(n):nullptr;}
uint16_t buffer[kWakeW*kWakeH],*decodedFrame=buffer;
const uint16_t* decodedOwner=nullptr;int decodedIndex=-1;
namespace hal {namespace display {void markDirtyRect(int,int,int,int){}}}
float closure(uint32_t){return 1;}
struct TFT_eSPI {
 uint16_t frame[240][280];
 TFT_eSPI(){memset(frame,255,sizeof(frame));}
 int width(){return 280;}
 bool getSwapBytes(){return false;}
 void setSwapBytes(bool){}
 uint16_t readPixel(int,int){return 0xffff;}
 void pushImage(int x,int y,int w,int h,const uint16_t* row){
   assert(x>=0&&x+w<=280&&y>=0&&y+h<=240);
   for(int i=0;i<h;i++)memcpy(frame[y+i]+x,row+i*w,w*2);
 }
};
void drawConversationEyes(TFT_eSPI&,int,int,uint32_t,bool){assert(false);}
""" + cache + reaction + r"""
int main(){
 size_t peak=0;
 prepareReactionFrame("neutral");assert(!reactionCache);
 available=true;
 for(auto name:ui::reactions::poses){
   auto* p=rig::preset(name);assert(p);
   for(int i=0;i<=kReactionSteps;++i)prepareReactionFrame(name);
   peak=std::max(peak,reactionOffsets[reactionFrames]*2);
   assert(reactionFrames==kReactionSteps+1);
   for(int i=0;i<=kReactionSteps;++i){
     TFT_eSPI expected,actual;
     const float amount=i/float(kReactionSteps);
     reactionRig(expected,48,42,*p,amount,1);
     drawReactionEyes(actual,name,amount,0);
     assert(!memcmp(actual.frame,expected.frame,sizeof(actual.frame)));
     for(auto& row:actual.frame)assert(row[139]==TFT_WHITE&&row[140]==TFT_WHITE);
   }
 }
 printf("PASS all 28 reactions, 17 frames each, peak %zu bytes\n",peak);
 free(reactionCache);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / 'rig'
    subprocess.run(['c++', '-std=c++17', '-O1', '-fsanitize=address,undefined',
                    '-I'+str(root/'include'), '-x', 'c++', '-', '-o', str(binary)],
                   input=code, text=True, check=True)
    subprocess.run([str(binary)], check=True)
