#include "core/preview_decoder.h"
#include "core/mjpeg_avi.h"
#include <Arduino.h>
#include <esp_jpeg_dec.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include <limits.h>
#include <string.h>

namespace core { namespace images {
namespace {
// Validate the supported baseline layout before entering the binary decoder.
// This is not an entropy-stream validator.
bool supportedVideoJpeg(const uint8_t* data, size_t length) {
    if (length<2 || data[0]!=0xff || data[1]!=0xd8) return false;
    bool frame=false;
    size_t at=2;
    while (at<length) {
        if (data[at++]!=0xff) return false;
        while (at<length && data[at]==0xff) ++at;
        if (at==length) return false;
        const uint8_t marker=data[at++];
        if (!marker || marker==0x01 || (marker>=0xd0 && marker<=0xd9)) return false;
        if (length-at<2) return false;
        const size_t bytes=(size_t(data[at])<<8)|data[at+1];
        if (bytes<2 || bytes>length-at) return false;
        if (marker==0xda) return frame; // Vendor validates scan and entropy data.
        if (marker>=0xc0 && marker<=0xcf && marker!=0xc4) {
            if (marker!=0xc0 || frame || bytes<8 || data[at+2]!=8) return false;
            const unsigned height=(unsigned(data[at+3])<<8)|data[at+4];
            const unsigned width=(unsigned(data[at+5])<<8)|data[at+6];
            if (!core::avi::supportedDimensions(width,height)) return false;
            const unsigned components=data[at+7];
            if (bytes!=8+3*components) return false;
            if (components==1) {
                if (data[at+9]!=0x11) return false;
            } else if (components==3) {
                const uint8_t y=data[at+9];
                if ((y!=0x11 && y!=0x21 && y!=0x22) ||
                    data[at+12]!=0x11 || data[at+15]!=0x11) return false;
            } else return false;
            frame=true;
        }
        at+=bytes;
    }
    return false;
}
}
PreviewDecoder::~PreviewDecoder() { close(); }
void PreviewDecoder::close() {
    if (videoDecoder_) jpeg_dec_close(videoDecoder_);
    videoDecoder_=nullptr;cameraCrop_=false;
    heap_caps_free(videoPixels_);videoPixels_=nullptr;videoPixelBytes_=0;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    profileCount_=profileTotalUs_=profileWriteUs_=profileBlocks_=profileBytes_=0;
#endif
}
bool PreviewDecoder::prepare() {
    return prepareNative(false);
}
bool PreviewDecoder::prepareNative(bool cameraCrop) {
    close();
    if (!cameraCrop) {
        videoPixels_=static_cast<uint16_t*>(heap_caps_aligned_calloc(16,1,640u*16u*2u,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        if (!videoPixels_) return false;
        videoPixelBytes_=640u*16u*2u;
    }
    jpeg_dec_config_t config{};
    config.output_type=JPEG_PIXEL_FORMAT_RGB565_BE;
    config.scale.width=0;config.scale.height=0;
    config.rotate=cameraCrop ? JPEG_ROTATE_270D : JPEG_ROTATE_0D;
    config.block_enable=!cameraCrop;
    if (cameraCrop) {config.scale.width=320;config.scale.height=240;config.clipper.width=280;config.clipper.height=240;}
    if (jpeg_dec_open(&config,&videoDecoder_)!=JPEG_ERR_OK || !videoDecoder_) {
        close();return false;
    }
    cameraCrop_=cameraCrop;
    return true;
}
PreviewDecoder::Result PreviewDecoder::decodeVideo(const uint8_t* data,size_t length,
        uint16_t* destination,ShouldAbort abort,void* user,bool fit) {
    if (!videoDecoder_ || (!cameraCrop_ && !videoPixels_) || !data || !destination || !length || length>INT32_MAX) return Result::Invalid;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    const uint32_t started=micros();
    uint32_t pixelUs=0;
#endif
    if (abort && abort(user)) return Result::Interrupted;
    if (!supportedVideoJpeg(data,length)) return Result::Invalid;
    jpeg_dec_io_t io{};jpeg_dec_header_info_t header{};
    io.inbuf=const_cast<uint8_t*>(data);io.inbuf_len=static_cast<int>(length);
    if (jpeg_dec_parse_header(videoDecoder_,&io,&header)!=JPEG_ERR_OK) return Result::Invalid;
    if (cameraCrop_) {
        // Native header reports transformed output dimensions, not JPEG SOF dimensions.
        if (header.width!=240 || header.height!=280) return Result::Invalid;
        if (fit || (reinterpret_cast<uintptr_t>(destination)&15u)) return Result::Invalid;
        int bytes=0,blocks=0;
        if (jpeg_dec_get_outbuf_len(videoDecoder_,&bytes)!=JPEG_ERR_OK || bytes!=int(kPixels*2) ||
            jpeg_dec_get_process_count(videoDecoder_,&blocks)!=JPEG_ERR_OK || blocks!=1) return Result::Invalid;
        if (abort && abort(user)) return Result::Interrupted;
        io.outbuf=reinterpret_cast<uint8_t*>(destination);
        if (jpeg_dec_process(videoDecoder_,&io)!=JPEG_ERR_OK || io.out_size!=bytes) return Result::Invalid;
        if (abort && abort(user)) return Result::Interrupted;
        return Result::Decoded;
    }
    if (!core::avi::supportedDimensions(header.width,header.height)) return Result::Invalid;
    // Without fit, cover the 280x240 viewport: scale to the full 240 rows and
    // keep the centre 280 columns (4:3 crops 20 per side, 16:9 crops ~73).
    const int coverWidth=header.width*240/header.height;
    const int coverLeft=(coverWidth-280)/2;
    if (!fit && coverWidth<280) return Result::Invalid;
    int bytes=0,blocks=0;
    if (jpeg_dec_get_outbuf_len(videoDecoder_,&bytes)!=JPEG_ERR_OK || bytes<=0 || bytes>header.width*16*2 ||
        bytes%(header.width*2)!=0 || jpeg_dec_get_process_count(videoDecoder_,&blocks)!=JPEG_ERR_OK ||
        blocks<=0 || blocks>header.height/8 || bytes*blocks!=header.width*header.height*2) return Result::Invalid;
    if (size_t(bytes)>videoPixelBytes_) {
        auto* expanded=static_cast<uint16_t*>(heap_caps_aligned_calloc(16,1,bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        if (!expanded) return Result::Invalid;
        heap_caps_free(videoPixels_);videoPixels_=expanded;videoPixelBytes_=bytes;
    }
    io.outbuf=reinterpret_cast<uint8_t*>(videoPixels_);
    // Successful decoding replaces every image pixel; only fitted output has bars.
    const int outputHeight=fit ? 280*header.height/header.width : 240;
    const int top=fit ? (240-outputHeight)/2 : 0;
    for (int x=0;fit && x<280;++x) {
        auto* column=destination+x*240;
        memset(column,0,top*sizeof(uint16_t));
        memset(column+top+outputHeight,0,(240-top-outputHeight)*sizeof(uint16_t));
    }
    uint16_t sourceX[280],rowOffsets[240];
    for (int x=0;x<280;++x) sourceX[x]=fit ? x*header.width/280 : (x+coverLeft)*header.height/240;
    int sourceRow=0;
    for (int block=0;block<blocks;++block) {
        if (abort && abort(user)) return Result::Interrupted;
        if (jpeg_dec_process(videoDecoder_,&io)!=JPEG_ERR_OK || io.out_size!=bytes) return Result::Invalid;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        const uint32_t pixelStarted=micros();
#endif
        const int rows=bytes/(header.width*2);
        const int y0=(sourceRow*outputHeight+header.height-1)/header.height;
        const int y1=((sourceRow+rows)*outputHeight+header.height-1)/header.height;
        for (int y=y0;y<y1;++y) rowOffsets[y]=(y*header.height/outputHeight-sourceRow)*header.width;
        for (int x=0;x<280;++x) {
            auto* dst=destination+(279-x)*240+top;
            const int sx=sourceX[x];
            for (int y=y0;y<y1;++y) dst[y]=videoPixels_[rowOffsets[y]+sx];
        }
        sourceRow+=rows;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        pixelUs+=uint32_t(micros()-pixelStarted);
#endif
    }
    if (abort && abort(user)) return Result::Interrupted;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    ++profileCount_;profileTotalUs_+=uint32_t(micros()-started);
    profileWriteUs_+=pixelUs;profileBlocks_+=blocks;profileBytes_+=length;
    if (profileCount_==16) {
        Serial.printf("[video-native-decode] frames=%lu total_us=%lu pixel_us=%lu blocks=%lu jpeg_bytes=%lu\n",
            (unsigned long)profileCount_,(unsigned long)profileTotalUs_,
            (unsigned long)profileWriteUs_,(unsigned long)profileBlocks_,(unsigned long)profileBytes_);
        profileCount_=profileTotalUs_=profileWriteUs_=profileBlocks_=profileBytes_=0;
    }
#endif
    return Result::Decoded;
}
PreviewDecoder::Result PreviewDecoder::decode(const uint8_t* data, size_t length,
        uint16_t* destination, ShouldAbort shouldAbort, void* user, bool fit) {
    return decodeVideo(data,length,destination,shouldAbort,user,fit);
}
} }
