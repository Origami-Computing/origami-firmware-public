#include "ui/camera_preview.h"
#include "ui/camera_photographer_view.h"
#include "hal/hal_display.h"
#include <esp_heap_caps.h>
#include <esp_jpeg_dec.h>
#include <string.h>
#include <limits.h>
namespace ui {
namespace {
struct CameraCanvas {
 uint16_t* pixels;
 uint16_t at(int x,int y)const {uint16_t p=pixels[(279-x)*240+y];return (p>>8)|(p<<8);}
 uint16_t readPixel(int x,int y)const {
  return x>=0&&x<280&&y>=0&&y<240?at(x,y):0;
 }
 void drawPixel(int x,int y,uint16_t ink){
  if(x>=0&&x<280&&y>=0&&y<240)pixels[(279-x)*240+y]=(ink>>8)|(ink<<8);
 }
 void fillRect(int x,int y,int w,int h,uint16_t ink){
  uint16_t p=(ink>>8)|(ink<<8);
  for(int xx=x;xx<x+w;xx++)for(int yy=y;yy<y+h;yy++)
   if(xx>=0&&xx<280&&yy>=0&&yy<240)pixels[(279-xx)*240+yy]=p;
 }
};
}
CameraPreview::~CameraPreview() { close(); }
CameraPreview::Result CameraPreview::copyRgb565(const uint8_t* bytes,size_t length,ShouldAbort abort,void* user) {
    frameReady_=false;
    if (!hasSurfaces() || !bytes || length!=320u*240u*2u) return Result::Invalid;
    // Small tiles keep both the row-major sensor data and portrait output hot
    // without reserving internal RAM or changing display-transfer ownership.
    for (int y0=0;y0<240;y0+=16) {
        if (abort && abort(user)) return Result::Interrupted;
        for (int x0=0;x0<280;x0+=8) for(int x=x0;x<x0+8;++x) {
            auto* dst=frame_+(279-x)*240;
            for(int y=y0;y<y0+16;++y) {
                const auto* src=bytes+((y*320+x+20)*2);
                dst[y]=uint16_t(src[0])|(uint16_t(src[1])<<8);
            }
        }
    }
    if (abort && abort(user)) return Result::Interrupted;
    frameReady_=true;
    return Result::Decoded;
}
bool CameraPreview::copyDecoded(const uint16_t* pixels,bool video) {
    if (!hasSurfaces() || !pixels) return false;
    memcpy(frame_,pixels,280u*240u*sizeof(uint16_t));frameReady_=true;  // video also composes from frame_
    (void)video;
    return true;
}
void CameraPreview::closeDecoder() { decoder_.close(); }
void CameraPreview::close() {
    closeDecoder();
    heap_caps_free(frame_);
    heap_caps_free(composite_);
    frame_=composite_=nullptr;
    presented_=nullptr;
    frameReady_=false;
}
bool CameraPreview::prepareSurfaces() {
    close();
    constexpr size_t bytes=280u*240u*sizeof(uint16_t);
    frame_=static_cast<uint16_t*>(heap_caps_aligned_calloc(16,1,bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    composite_=static_cast<uint16_t*>(heap_caps_aligned_calloc(16,1,bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if (!hasSurfaces()) { close(); return false; }
    return true;
}
bool CameraPreview::prepareDecoder(bool video, bool cameraVga, bool reduced) {
    if (!hasSurfaces()) return true;
    if (reduced) return decoder_.prepare();
    return decoder_.prepareNative(!video && cameraVga) || (!video && decoder_.prepare());
}
CameraPreview::Result CameraPreview::decode(const uint8_t* jpeg, size_t length, ShouldAbort abort, void* user, bool fit) {
    if (!ready() || length>INT32_MAX) return Result::Invalid;
    // Decoding overwrites the retained image in place. Cancellation or failure
    // can leave mixed old/new pixels; keep the panel's last complete frame until
    // another decode succeeds, including animation/status-only redraws.
    frameReady_=false;
    const auto result=decoder_.decode(jpeg,length,frame_,abort,user,fit);
    if (result==Result::Decoded) frameReady_=true;
    return result;
}
CameraPreview::Presentation CameraPreview::present(unsigned phase, int pulseAgeMs,
                                                   const char* status, bool recording, bool tutorial) {
    if (!hasFrame()) return {};
    memcpy(composite_,frame_,280u*240u*sizeof(uint16_t));
    CameraCanvas canvas{composite_};
    if (!tutorial) camera_photographer::overlays(canvas,phase);
    if (!tutorial && status && *status) {
        canvas.fillRect(52, 196, 180, 20, 0x0000);
        char caption[29];
        unsigned columns=28;
        do {
            ui::pixel_text::shorten(status,caption,columns);
#ifdef ORIGAMI_INSTRUMENT_FONT
            const int width=ui::instrument_text::width(caption,ui::instrument_text::cell(1));
#else
            const int width=int(strlen(caption))*6;
#endif
            if (width<=172 || columns==3) break;
            --columns;
        } while (true);
        ui::pixel_text::text(canvas, caption, 56, 202, 1, recording ? 0xF800 : 0xFFFF);
    }
    if (pulseAgeMs>=0 && pulseAgeMs<140) {
        const int alpha=pulseAgeMs<35?15:(140-pulseAgeMs)*15/105;
        for (int i=0;i<280*240;++i) {
            uint16_t p=composite_[i];p=(p>>8)|(p<<8);
            p=ui::raster::blend(0xFFFF,p,alpha);
            composite_[i]=(p>>8)|(p<<8);
        }
    }
    // Keep the instruction static even through the white shutter pulse.
    if(tutorial)camera_photographer::overlays(canvas,phase,true);
    return presentNativeFrame(composite_);
}
bool CameraPreview::presentFallback(const uint8_t* jpeg, size_t length) {
  if (!jpeg || !length || length > INT32_MAX) return false;
  jpeg_dec_config_t config{};
  config.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
  config.block_enable = true;
  jpeg_dec_handle_t dec = nullptr;
  if (jpeg_dec_open(&config, &dec) != JPEG_ERR_OK || !dec) return false;

  jpeg_dec_io_t io{};
  jpeg_dec_header_info_t header{};
  io.inbuf = const_cast<uint8_t*>(jpeg);
  io.inbuf_len = static_cast<int>(length);
  int bytes = 0, blocks = 0;
  if (jpeg_dec_parse_header(dec, &io, &header) != JPEG_ERR_OK ||
      header.width == 0 || header.height == 0 ||
      jpeg_dec_get_outbuf_len(dec, &bytes) != JPEG_ERR_OK || bytes <= 0 ||
      bytes % (header.width * 2) != 0 ||
      jpeg_dec_get_process_count(dec, &blocks) != JPEG_ERR_OK || blocks <= 0) {
    jpeg_dec_close(dec);
    return false;
  }

  auto* strip = static_cast<uint16_t*>(
      heap_caps_aligned_calloc(16, 1, size_t(bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!strip) {
    jpeg_dec_close(dec);
    return false;
  }

  io.outbuf = reinterpret_cast<uint8_t*>(strip);
  const int stripRows = bytes / (header.width * 2);
  auto& d = hal::display::directTft();
  d.setViewport(0, 0, d.width(), d.height() - 28, false);
  bool ok = true;
  int y = 0;
  for (int b = 0; b < blocks; ++b) {
    if (jpeg_dec_process(dec, &io) != JPEG_ERR_OK || io.out_size != bytes) {
      ok = false;
      break;
    }
    if (y < d.height()) {
      d.pushImage(0, y, header.width, stripRows, strip);
    }
    y += stripRows;
  }
  d.resetViewport();
  heap_caps_free(strip);
  jpeg_dec_close(dec);
  if (ok) hal::display::markAllDirty();
  return ok;
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
bool CameraPreview::copyCompositeForDevelopment(TFT_eSprite& target)const{
 if(!hasFrame()||!target.created())return false;
 CameraCanvas c{const_cast<uint16_t*>(presented_?presented_:composite_)};
 for(int y=0;y<240;++y)for(int x=0;x<280;++x)target.drawPixel(x,y,c.at(x,y));
 return true;
}
#endif

CameraPreview::Result CameraPreview::decodeVideo(const uint8_t* jpeg, size_t length) {
    if (!ready()) return Result::Invalid;
    // Video owns this presentation surface until the next successful decode.
    // Never expose a partially replaced frame after decoder failure.
    frameReady_=false;
    const auto result=decoder_.decode(jpeg,length,frame_,nullptr,nullptr,false);
    if (result==Result::Decoded) frameReady_=true;
    return result;
}
CameraPreview::Presentation CameraPreview::presentVideo(const photos_view::VideoCard& card, int cardAlpha) {
    if (!hasFrame()) return {};
    if (cardAlpha <= 0) {  // card hidden: present the decoded frame as-is
        presented_=frame_;
        return presentNativeFrame(frame_);
    }
    // Compose over a copy so paused/held frames never accumulate the overlay.
    memcpy(composite_,frame_,280u*240u*sizeof(uint16_t));
    CameraCanvas canvas{composite_};
    photos_view::videoCard(canvas, photos_view::Bounds{280,240}, card, cardAlpha);
    presented_=composite_;
    return presentNativeFrame(composite_);
}

}
