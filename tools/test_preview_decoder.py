"""Check real esp_new_jpeg PreviewDecoder ownership/crop/transpose/fitting against synthetic MCUs."""
from pathlib import Path
import subprocess, tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    def write(name, text):
        p = root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    write('Arduino.h', '#pragma once\nstruct SerialStub{template<class... T>void printf(const char*,T...) {}};extern SerialStub Serial;\ninline unsigned micros(){static unsigned tick=0;return ++tick;}\n')
    write('esp_heap_caps.h', r'''#pragma once
#include <cstdlib>
constexpr int MALLOC_CAP_INTERNAL=1,MALLOC_CAP_SPIRAM=2,MALLOC_CAP_8BIT=4;
extern bool failInternal,failPsram;extern int allocations,frees,lastCaps;
inline void* heap_caps_malloc(size_t n,int caps){lastCaps=caps;if((caps&1)?failInternal:failPsram)return nullptr;++allocations;return malloc(n);}
inline void* heap_caps_aligned_calloc(size_t,size_t,size_t n,int caps){return heap_caps_malloc(n,caps);}
inline void heap_caps_free(void*p){if(p){++frees;free(p);}}
''')
    write('esp_jpeg_dec.h', r'''#pragma once
#include <cstdint>
#include <cstdlib>
constexpr int JPEG_PIXEL_FORMAT_RGB565_BE=0,JPEG_ROTATE_0D=0,JPEG_ROTATE_270D=270,JPEG_ERR_OK=0;
struct Resolution{int width,height;};
struct jpeg_dec_config_t{int output_type;Resolution scale;Resolution clipper;int rotate;bool block_enable;};
struct jpeg_dec_io_t{uint8_t*inbuf;int inbuf_len;uint8_t*outbuf;int out_size;};
struct jpeg_dec_header_info_t{int width,height;};
extern int sourceWidth,sourceHeight;extern bool openOk,decodeOk;
inline uint16_t pixel(int x,int y){return uint16_t(((y*320+x)*37)^0x5a5a);}
inline int& parseCalls(){static int calls=0;return calls;}
inline bool& parseOk(){static bool ok=true;return ok;}
inline bool& headerSizeOk(){static bool ok=true;return ok;}
inline bool& outputSizeOk(){static bool ok=true;return ok;}
inline bool& returnedSizeOk(){static bool ok=true;return ok;}
inline int jpeg_dec_open(jpeg_dec_config_t*c,void**p){if(!openOk)return -1;*p=malloc(sizeof(*c));if(*p)*static_cast<jpeg_dec_config_t*>(*p)=*c;return *p?0:-1;}
inline int jpeg_dec_close(void*p){free(p);return 0;}
inline int& blockRows(){static int rows=16;return rows;}
inline int& currentRow(){static int row=0;return row;}
inline int jpeg_dec_parse_header(void*handle,jpeg_dec_io_t*,jpeg_dec_header_info_t*h){++parseCalls();currentRow()=0;bool block=static_cast<jpeg_dec_config_t*>(handle)->block_enable;h->width=block?sourceWidth:240;h->height=block?sourceHeight:280;if(!headerSizeOk())++h->width;return parseOk()?0:-1;}
inline int jpeg_dec_get_outbuf_len(void*h,int*n){*n=(static_cast<jpeg_dec_config_t*>(h)->block_enable?sourceWidth*blockRows()*2:280*240*2)+(outputSizeOk()?0:16);return 0;}
inline int jpeg_dec_get_process_count(void*h,int*n){*n=static_cast<jpeg_dec_config_t*>(h)->block_enable?sourceHeight/blockRows():1;return 0;}
inline int jpeg_dec_process(void*h,jpeg_dec_io_t*io){if(!decodeOk)return -1;auto*p=reinterpret_cast<uint16_t*>(io->outbuf);
auto& config=*static_cast<jpeg_dec_config_t*>(h);
if(!config.block_enable){
 if(config.scale.width!=320||config.scale.height!=240||config.clipper.width!=280||config.clipper.height!=240||config.rotate!=JPEG_ROTATE_270D)return -1;
 for(int x=0;x<280;++x)for(int y=0;y<240;++y)p[(279-x)*240+y]=pixel((x+20)*sourceWidth/320,y*sourceHeight/240);
 io->out_size=280*240*2+(returnedSizeOk()?0:2);return 0;
}
for(int y=0;y<blockRows();++y)for(int x=0;x<sourceWidth;++x)p[y*sourceWidth+x]=pixel(x,y+currentRow());currentRow()+=blockRows();io->out_size=sourceWidth*blockRows()*2+(returnedSizeOk()?0:2);return 0;}
''')
    write('main.cpp', r'''
#include "core/preview_decoder.h"
#include <Arduino.h>
#include <esp_jpeg_dec.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include <cassert>
#include <climits>
#include <vector>
SerialStub Serial;
bool failInternal=false,failPsram=false,openOk=true,decodeOk=true;
int allocations=0,frees=0,lastCaps=0,sourceWidth=640,sourceHeight=480;
bool abortAfterTwo(void*p){return ++*static_cast<int*>(p)==2;}
bool abortAfterThree(void*p){return ++*static_cast<int*>(p)==3;}
int main(){using Decoder=core::images::PreviewDecoder;using Result=Decoder::Result;
std::vector<uint16_t> output(Decoder::kPixels,0);
{Decoder decoder;sourceWidth=640;sourceHeight=480;failInternal=false;
assert(!decoder.ready());
assert(decoder.prepareNative()&&decoder.ready());
std::vector<uint8_t> nativeJpeg={0xff,0xd8,0xff,0xc0,0,17,8,1,224,2,128,3,1,0x21,0,2,0x11,1,3,0x11,1,
 0xff,0xda,0,12,3,1,0,2,0x11,3,0x11,0,63,0};
const auto validJpeg=nativeJpeg;
const auto unchanged=output;
const int parsedBefore=parseCalls();
for(size_t length=0;length<nativeJpeg.size();++length)
 assert(decoder.decode(nativeJpeg.data(),length,output.data(),nullptr,nullptr,true)==Result::Invalid&&output==unchanged);
for(auto bad:std::vector<std::pair<int,int>>{{0,0},{7,0},{9,0},{3,0xc2},{4,255},{5,1},{6,12},{11,4},{13,0x12},{16,0x12},{19,0x12},{22,0xd9},{24,255}}){
 nativeJpeg=validJpeg;nativeJpeg[bad.first]=bad.second;
 assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data(),nullptr,nullptr,true)==Result::Invalid&&output==unchanged);
}
assert(parseCalls()==parsedBefore);
nativeJpeg=validJpeg;
nativeJpeg.insert(nativeJpeg.begin()+2,{0xff,0xe1,0,6,0xff,0xc2,0xff,0xd9});
assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data(),nullptr,nullptr,true)==Result::Decoded);
nativeJpeg=validJpeg;
for(int sampling:{0x11,0x21,0x22}){nativeJpeg[13]=sampling;assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data(),nullptr,nullptr,true)==Result::Decoded);}
nativeJpeg={0xff,0xd8,0xff,0xc0,0,11,8,1,224,2,128,1,1,0x11,0,0xff,0xda,0,8,1,1,0,0,63,0};
assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data(),nullptr,nullptr,true)==Result::Decoded);
nativeJpeg=validJpeg;
sourceWidth=1280;sourceHeight=720;
nativeJpeg[7]=sourceHeight>>8;nativeJpeg[8]=sourceHeight;nativeJpeg[9]=sourceWidth>>8;nativeJpeg[10]=sourceWidth;
auto beforeHd=output;failPsram=true;
assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data(),nullptr,nullptr,true)==Result::Invalid && output==beforeHd);
failPsram=false;
for(int rows:{8,16})for(int width:{320,640,1280}){blockRows()=rows;sourceWidth=width;sourceHeight=width==1280?720:width==640?480:240;nativeJpeg[7]=sourceHeight>>8;nativeJpeg[8]=sourceHeight;nativeJpeg[9]=sourceWidth>>8;nativeJpeg[10]=sourceWidth;
std::fill(output.begin(),output.end(),0xdead);
assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data(),nullptr,nullptr,true)==Result::Decoded);
const int height=280*sourceHeight/sourceWidth,top=(240-height)/2;
for(int x=0;x<280;++x)for(int y=0;y<240;++y)assert(output[(279-x)*240+y]==(y>=top&&y<top+height?pixel(x*sourceWidth/280,(y-top)*sourceHeight/height):0));}
for(int rows:{8,16})for(int width:{320,640}){blockRows()=rows;sourceWidth=width;sourceHeight=width==640?480:240;nativeJpeg[7]=sourceHeight>>8;nativeJpeg[8]=sourceHeight;nativeJpeg[9]=sourceWidth>>8;nativeJpeg[10]=sourceWidth;
std::fill(output.begin(),output.end(),0xdead);
assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data())==Result::Decoded);
for(int x=0;x<280;++x)for(int y=0;y<240;++y)
 assert(output[(279-x)*240+y]==pixel((x+20)*sourceWidth/320,y*sourceHeight/240));
int cancelledCrop=0;
assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),output.data(),abortAfterTwo,&cancelledCrop)==Result::Interrupted&&cancelledCrop==2);
}
failPsram=true;assert(decoder.prepareNative(true));failPsram=false;
alignas(16) uint16_t crop[Decoder::kPixels+16];
for(int width:{320,640}){
 sourceWidth=width;sourceHeight=width==640?480:240;nativeJpeg[7]=sourceHeight>>8;nativeJpeg[8]=sourceHeight;nativeJpeg[9]=sourceWidth>>8;nativeJpeg[10]=sourceWidth;
 std::fill(crop,crop+Decoder::kPixels+16,0xabcd);
 assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),crop+8)==Result::Decoded);
 for(int x=0;x<280;++x)for(int y=0;y<240;++y)assert(crop[8+(279-x)*240+y]==pixel((x+20)*sourceWidth/320,y*sourceHeight/240));
 for(int i=0;i<8;++i)assert(crop[i]==0xabcd&&crop[8+Decoder::kPixels+i]==0xabcd);
 assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),crop+1)==Result::Invalid);
 assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),crop+8,nullptr,nullptr,true)==Result::Invalid);
 int cancel=0;assert(decoder.decode(nativeJpeg.data(),nativeJpeg.size(),crop+8,abortAfterThree,&cancel)==Result::Interrupted&&cancel==3);
}
openOk=false;assert(!decoder.prepareNative()&&!decoder.ready());openOk=true;
failPsram=true;assert(!decoder.prepareNative());failPsram=false;
assert(decoder.prepare());assert(decoder.prepareNative(true));decoder.close();decoder.close();
}assert(allocations==frees);
}
''')
    for flags in ([], ['-DORIGAMI_DEV_SERIAL_INPUT']):
        subprocess.run(['c++', '-std=c++11', '-fsanitize=address,undefined', *flags, '-I' + str(root), '-I' + str(ROOT / 'include'), str(ROOT / 'src/core/preview_decoder.cpp'), str(root / 'main.cpp'), '-o', str(root / 'test')], check=True)
        subprocess.run([str(root / 'test')], check=True)
print('PASS esp_new_jpeg PreviewDecoder crop/transpose/fitting/cancellation/cleanup under sanitizers')
