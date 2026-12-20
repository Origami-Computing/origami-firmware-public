#include "hal/hal_display.h"
#include "core/image_cover.h"
#include <Arduino.h>
#include <stdarg.h>
#include <stdio.h>
#include <SD.h>
#include <TB_TFT_eSPI.h>
#include <esp_jpeg_dec.h>
#include <esp_heap_caps.h>
#include <limits.h>
#include "Pins.h"
#include "config/ui_layout.h"
#include "config/ui_theme.h"
#include "ui/screen_chrome.h"
#include "hal/hal_bus.h"
#include "hal/hal_io.h"
#include "hal/display_rotate.h"
#include "hal/display_dirty.h"
#include "hal/display_brightness_curve.h"

namespace hal {
namespace display {

static TFT_eSPI s_tft;
// ST7789 timing: 120 ms must separate SLPIN and SLPOUT in either order, and
// commands may resume 5 ms after SLPOUT. GRAM survives sleep-in.
static bool s_panelAsleep = false;
static uint32_t s_panelSleepChangedMs = 0;
static PixelScale565 s_brightness;
static unsigned s_brightnessPercent = 100;
static bool s_frozen = false;
static bool s_pinsReady = false;

// FRCTRL2 values for the normal UI and full-width portrait video transfers.
static constexpr uint8_t kUiFrameRate = 0x13;     // nominal 53 Hz
static constexpr uint8_t kVideoFrameRate = 0x1f;  // nominal 39 Hz
static bool s_videoScan = false;
static volatile bool s_vsyncFlag = false;
static volatile uint32_t s_teEdgeCount = 0;

static void IRAM_ATTR teISR() {
  s_vsyncFlag = true;
  s_teEdgeCount++;
}

static void ensureControlPins() {
  if (s_pinsReady) {
    return;
  }
  pinMode(LCD_CS_PIN, OUTPUT);
  pinMode(LCD_RESET_PIN, OUTPUT);
  // GPIO45 has a board-level 100k pulldown. Keep the newly wired active-low
  // panel reset asserted until DISP.EN is stable and TFT_eSPI performs its
  // documented HIGH->LOW->HIGH reset pulse.
  digitalWrite(LCD_RESET_PIN, LOW);
  // rev4: LCD_ENABLE_PIN / LCD_BACKLIGHT_PIN are -1 (on the expander). Only drive
  // real ESP GPIOs here; the expander lines are driven via hal::io in
  // setEnabled()/setBacklight().
#if LCD_ENABLE_PIN >= 0
  pinMode(LCD_ENABLE_PIN, OUTPUT);
#endif
#if LCD_BACKLIGHT_PIN >= 0
  pinMode(LCD_BACKLIGHT_PIN, OUTPUT);
#endif
  s_pinsReady = true;
}

// ---------------------------------------------------------------------------
// Framebuffer pipeline state
// ---------------------------------------------------------------------------
// Tear-free path per docs/display_rendering.md:
//   - Draw into a 280x240 landscape canvas (PSRAM sprite).
//   - setRotation(0) on the panel (no MADCTL MV bit).
//   - Software-transpose canvas -> 240x280 portrait rot buffer.
//   - TE wait, then pushImage to SPI (write direction matches panel scan).
// Hardware rotation 3 (landscape MADCTL) writes perpendicular to the panel
// scan and produces diagonal tearing that TE sync cannot fix.

static TFT_eSprite s_canvas(&s_tft);
static uint16_t*   s_rotBuf     = nullptr;  // 240×280 portrait frame in PSRAM
static bool        s_canvasReady = false;
static volatile bool s_canvasRedirect = true;
static uint32_t    s_lastFlushUs = 0;
static FlushStats s_flushStats{};
static float       s_fps        = 0.0f;
static uint32_t    s_lastFlushTimeUs = 0;

static DirtyBands s_dirty;

static void initFramebuffer() {
  if (s_canvasReady) return;
  s_canvas.setColorDepth(16);
  void* ptr = s_canvas.createSprite(kCanvasW, kCanvasH);
  if (!ptr) {
    Serial.println("[display] WARN: canvas sprite alloc failed");
    s_canvasReady = false;
    return;
  }

  s_rotBuf = (uint16_t*)heap_caps_calloc(
      (size_t)kCanvasH * kCanvasW, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  if (!s_rotBuf) {
    Serial.println("[display] WARN: rotated buffer alloc failed");
    s_canvas.deleteSprite();
    s_canvasReady = false;
    return;
  }

  s_canvasReady = true;
  s_dirty.add(0,0,kCanvasW,kCanvasH);  // all dirty initially
  Serial.printf("[display] Framebuffer ready: canvas %dx%d + rotBuf in PSRAM\n",
                kCanvasW, kCanvasH);
}


static void applyPanelTimingLocked() {
  // PORCTRL — 12-line front/back porch (ST7789 default).
  s_tft.writecommand(0xB2);
  s_tft.writedata(0x0C);
  s_tft.writedata(0x0C);
  s_tft.writedata(0x00);
  s_tft.writedata(0x33);
  s_tft.writedata(0x33);

  // FRCTR2 — 0x13 (~53 Hz) slows panel scan so full-frame SPI push completes
  // before the scan catches up; 0x1f (~39 Hz) during video playback.
  s_tft.writecommand(0xC6);
  s_tft.writedata(s_videoScan ? kVideoFrameRate : kUiFrameRate);

  // TE (tearing effect) output on ST7789 — pulses HIGH during vblank.
  s_tft.writecommand(0x35);
  s_tft.writedata(0x00);
}

bool init() {
  pinMode(LCD_CS_PIN, OUTPUT);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(LCD_CS_PIN, HIGH);
  digitalWrite(SD_CS, HIGH);

  ensureControlPins();
  s_tft.init();
  s_panelAsleep = false;  // init() resets the controller out of sleep-in
  s_tft.setOutputScale(&s_brightness);
  s_tft.setRotation(0);
  // The backlight is still off, but initialize panel RAM to black so an early
  // light-up can never expose a white controller-default frame.
  s_tft.fillScreen(TFT_BLACK);

  s_videoScan = false;
  applyPanelTimingLocked();
  // Keep TE defined when the display/FPC is absent. The disconnected bare-board
  // input otherwise floats and can generate hundreds of thousands of bogus
  // rising-edge interrupts. The panel's driven TE output easily overrides the
  // ESP32's weak internal pulldown when connected.
  pinMode(LCD_TEAR_PIN, INPUT_PULLDOWN);
  s_vsyncFlag = false;
  s_teEdgeCount = 0;
  attachInterrupt(digitalPinToInterrupt(LCD_TEAR_PIN), teISR, RISING);

  initFramebuffer();

  return true;
}

bool coldResetAndInit(uint16_t offMs, uint16_t settleMs) {
  // Rev-4 rework wires the ST7789 active-low reset (J5.4) to GPIO45. Assert it
  // before removing panel power and keep it low through rail stabilization.
  // SPI outputs are also held low to prevent parasitic panel powering.
  ensureControlPins();
  setBacklight(false);
  digitalWrite(LCD_RESET_PIN, LOW);
  setEnabled(false);

  pinMode(LCD_CS_PIN, OUTPUT);
  pinMode(LCD_DC_PIN, OUTPUT);
  pinMode(SPI_MOSI, OUTPUT);
  pinMode(SPI_SCK, OUTPUT);
  digitalWrite(LCD_CS_PIN, LOW);
  digitalWrite(LCD_DC_PIN, LOW);
  digitalWrite(SPI_MOSI, LOW);
  digitalWrite(SPI_SCK, LOW);
  delay(offMs);

  // Deassert CS before restoring power, then allow the load switch and panel
  // rail to settle. s_tft.init() owns GPIO45 through TFT_RST and performs the
  // required HIGH->LOW->HIGH hardware-reset pulse before the init commands.
  digitalWrite(LCD_CS_PIN, HIGH);
  setEnabled(true);
  delay(settleMs);

  Serial.printf("[display] cold reset: rail off %u ms, settle %u ms\n",
                (unsigned)offMs, (unsigned)settleMs);
  return init();
}

TFT_eSPI& tft() {
  if (s_canvasReady && s_canvasRedirect) return s_canvas;
  return s_tft;
}

void setBrightness(unsigned percent) {
  hal::bus::lockSpi();
  s_tft.dmaWait();
  s_brightnessPercent = percent > 100 ? 100 : percent;
  s_brightness.set(calibratedBrightnessDrive(s_brightnessPercent));
  s_tft.setOutputScale(&s_brightness);
  hal::bus::unlockSpi();
  markAllDirty();
}
unsigned brightness() { return s_brightnessPercent; }
uint16_t brightnessColor(uint16_t rgb) { return s_brightness.map(rgb); }

uint16_t* prepareNativeOutput(uint16_t* pixels) {
  if (!s_brightness.active()) return pixels;
  if (!s_rotBuf) return nullptr;
  // UI-task preparation cannot interleave with canvas flush or brightness
  // updates. Reuse portrait scratch without holding SPI during CPU conversion;
  // preserve the decoded camera/QR source and its overlays.
  for (unsigned y=0; y<280; ++y) for (unsigned x=0; x<240; ++x) {
    const unsigned i=y*240+x;
    const uint16_t wire=pixels[i];
    const uint16_t rgb=(wire>>8)|(wire<<8);
    const uint16_t output=s_brightness.mapDithered(rgb,x,y);
    s_rotBuf[i]=(output>>8)|(output<<8);
  }
  return s_rotBuf;
}

TFT_eSPI& directTft() {
  return s_tft;
}

void setCanvasRedirect(bool on) {
  hal::bus::lockSpi();
  s_canvasRedirect = on;
  // Restore portrait MADCTL whenever canvas redirect comes back so the flush
  // pipeline transposes correctly. Direct-mode callers set rotation 3 themselves.
  if (on) {
    s_tft.setRotation(0);
  }
  hal::bus::unlockSpi();
}

static volatile bool s_optimizedRender = false;

void enterOptimizedRender(bool videoPlayback) {
  hal::bus::lockSpi();
  if (videoPlayback && !s_videoScan) {
    // The final portrait rows are the landscape left edge. Give the panel
    // writer time to reach those rows before scanout reaches them.
    s_tft.writecommand(0xC6);
    s_tft.writedata(kVideoFrameRate);
    s_videoScan = true;
  }
  if (s_optimizedRender) {
    hal::bus::unlockSpi();
    return;
  }
  s_optimizedRender = true;
  s_canvasRedirect = false;
  s_tft.setRotation(3);
  hal::bus::unlockSpi();
}

void exitOptimizedRender() {
  hal::bus::lockSpi();
  if (!s_optimizedRender) {
    hal::bus::unlockSpi();
    return;
  }
  if (s_videoScan) {
    s_tft.writecommand(0xC6);
    s_tft.writedata(kUiFrameRate);
    s_videoScan = false;
  }
  s_optimizedRender = false;
  s_canvasRedirect = true;
  s_tft.setRotation(0);
  hal::bus::unlockSpi();
  markAllDirty();
}

bool isOptimizedRender() {
  return s_optimizedRender;
}

SPIClass& spi() {
  return TFT_eSPI::getSPIinstance();
}

// ---------------------------------------------------------------------------
// Framebuffer public API
// ---------------------------------------------------------------------------

TFT_eSprite& canvas() {
  return s_canvas;
}

void markDirtyRect(int x,int y,int w,int h) { s_dirty.add(x,y,w,h); }
void markDirty(int y, int h) { markDirtyRect(0,y,kCanvasW,h); }
void markAllDirty() { markDirtyRect(0,0,kCanvasW,kCanvasH); }
static_assert(kDirtyBandHeight == DirtyBands::BandHeight, "dirty band height");
bool dirtyBand(int band, int& left, int& right) {
  if (band < 0 || band >= DirtyBands::Count || !(s_dirty.bits & (uint32_t(1) << band))) return false;
  left = s_dirty.left[band]; right = s_dirty.right[band];
  return true;
}

static void (*s_flushService)() = nullptr;
void setFlushService(void (*service)()) { s_flushService=service; }

static void (*s_flushObserver)(uint32_t,int,int)=nullptr;
void setFlushObserver(void (*observer)(uint32_t,int,int)){s_flushObserver=observer;}

void flush() {
  if (!s_canvasReady) return;
  // No-op when canvas redirect is off — an app (e.g. MP3 now-playing) is
  // drawing direct to hardware. Pushing the stale canvas would clobber it
  // and waste SPI traffic that the app needs for SD reads.
  if (!s_canvasRedirect) return;
  if (s_dirty.bits == 0) return;

  uint32_t t0 = micros();
  if (s_flushService) s_flushService();

  const uint16_t* src = (const uint16_t*)s_canvas.getPointer();
  if (!src) return;

  // Pack each dirty rectangle into the existing rotation scratch. The windows
  // occupy disjoint row bands and therefore never exceed one full frame.
  DirtyBands::Window windows[DirtyBands::Count];
  int count=0, cursor=0, cyMin=kCanvasH, cyMax=0;
  uint32_t pixelCount=0;
  while (s_dirty.next(cursor, windows[count])) {
    const auto& r=windows[count++];
    // Finish conversion before TE: the transfer must keep the full-brightness
    // SPI cadence so the panel cannot catch a slower dimmed pixel stream.
    if (s_brightness.active()) {
      rotateRect(src,s_rotBuf+pixelCount,kCanvasW,r.x,r.x+r.w,r.y,r.y+r.h,
                 [](uint16_t pixel){return s_brightness.map(pixel);});
    } else rotateRect(src,s_rotBuf+pixelCount,kCanvasW,r.x,r.x+r.w,r.y,r.y+r.h);
    pixelCount+=r.w*r.h;
    if(r.y<cyMin)cyMin=r.y;
    if(r.y+r.h>cyMax)cyMax=r.y+r.h;
    if(count==DirtyBands::Count)break;
  }
  if (s_flushService) s_flushService();

  // Live microphone capture has a 32 ms DMA ring: retain its drain between
  // the TE wait and transfer, outside SPI ownership. Ordinary paints acquire
  // the bus first so SD contention cannot consume their synchronization edge.
  if (s_flushService) {
    waitForVSync();
    s_flushService();
  }
  hal::bus::lockSpi();
  // Mode may have changed on Core 0 after the early redirect check but before
  // this task acquired SPI. Never push a stale canvas over a direct-rendering
  // app (Music/Camera), and leave the dirty bits for the eventual mode exit.
  if (!s_canvasRedirect) {
    hal::bus::unlockSpi();
    return;
  }
  if (!s_flushService) waitForVSync();
  const uint32_t transferStartedUs = micros();
  // INVON is an SPI command too. It must be in the same critical section as
  // the frame push; issuing it before lockSpi can land in the middle of an SD
  // sector read on the shared bus and poison an open MP3 file.
  s_tft.writecommand(0x21);
  s_tft.setSwapBytes(true);
  s_tft.startWrite();
  uint32_t offset=0;
  for(int i=0;i<count;++i) {
    const auto& r=windows[i];
    s_tft.pushImageOutput(r.y,kCanvasW-r.x-r.w,r.h,r.w,s_rotBuf+offset);
    offset+=r.w*r.h;
  }
  s_tft.endWrite();
  s_tft.setSwapBytes(false);
  s_flushStats.lastTransferUs = micros() - transferStartedUs;
  s_flushStats.transferUs += s_flushStats.lastTransferUs;
  hal::bus::unlockSpi();
  const uint32_t completedMs=millis();

  s_dirty.clear();
  if (s_flushService) s_flushService();

  uint32_t elapsed = micros() - t0;
  s_lastFlushUs = elapsed;
  ++s_flushStats.frames;
  s_flushStats.pixels += pixelCount;
  s_flushStats.elapsedUs += elapsed;

  if (s_lastFlushTimeUs != 0) {
    uint32_t frameDelta = t0 - s_lastFlushTimeUs;
    if (frameDelta > 0) {
      float instantFps = 1000000.0f / (float)frameDelta;
      s_fps = s_fps * 0.9f + instantFps * 0.1f;
    }
  }
  s_lastFlushTimeUs = t0;
  if(s_flushObserver)s_flushObserver(completedMs,cyMin,cyMax);
}

FlushStats flushStats() { return s_flushStats; }
uint32_t lastFlushUs() { return s_lastFlushUs; }
float currentFps() { return s_fps; }
uint32_t teEdgeCount() { return s_teEdgeCount; }

void fixColorInversion() {
  hal::bus::lockSpi();
  s_tft.writecommand(0x21);  // ST7789 INVON
  hal::bus::unlockSpi();
}

bool waitForVSync() {
  s_vsyncFlag = false;
  const uint32_t t0 = micros();
  const uint32_t timeoutUs = s_videoScan ? 30000 : 22000;
  while (!s_vsyncFlag) {
    // FRCTR2 targets roughly 53 Hz (18.9 ms). The former 18 ms timeout could
    // expire immediately before a valid TE edge, defeating synchronization.
    if (micros() - t0 > timeoutUs) return false;
  }
  s_vsyncFlag = false;
  return true;
}

void fillScreen(uint16_t color) {
  tft().fillScreen(color);
}

void fillRect(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t color) {
  tft().fillRect(x, y, w, h, color);
}

void clearContentArea(uint16_t bg) {
  setSceneChromeBackground(bg);
  TFT_eSPI& d = tft();
  const int top = kSystemStatusBarH;
  const int h   = d.height() - top;
  if (h > 0) {
    d.fillRect(0, top, d.width(), h, bg);
    markDirty(top, h);
  }
}

void setTextColor(uint16_t fg, uint16_t bg) {
  tft().setTextColor(fg, bg);
}

void setTextSize(uint8_t size) {
  tft().setTextSize(size);
}

void setCursor(int16_t x, int16_t y) {
  tft().setCursor(x, y);
}

void print(const char* s) {
  tft().print(s);
}

void print(unsigned long n) {
  tft().print(n);
}

void printf(const char* fmt, ...) {
  char buf[128];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  tft().print(buf);
}

namespace {
bool parseJpegSofDimensions(const uint8_t* data, size_t len, unsigned& w, unsigned& h) {
  if (!data || len < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
  size_t i = 2;
  while (i + 3 < len) {
    if (data[i++] != 0xFF) return false;
    while (i < len && data[i] == 0xFF) ++i;
    if (i >= len) return false;
    const uint8_t marker = data[i++];
    if (marker == 0xD9 || marker == 0xDA) return false;
    if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;
    if (i + 2 > len) return false;
    const size_t segLen = (size_t(data[i]) << 8) | data[i + 1];
    if (segLen < 2 || segLen > len - i) return false;
    if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
      if (segLen < 7) return false;
      h = (unsigned(data[i + 3]) << 8) | data[i + 4];
      w = (unsigned(data[i + 5]) << 8) | data[i + 6];
      return w > 0 && h > 0;
    }
    i += segLen;
  }
  return false;
}

bool decodeJpegToRgb565(const uint8_t* data, size_t len, jpeg_pixel_format_t fmt,
                        unsigned targetW, unsigned targetH,
                        uint16_t** outPixels, unsigned& outW, unsigned& outH) {
  *outPixels = nullptr;
  outW = outH = 0;
  if (!data || len < 4 || len > INT32_MAX) return false;

  unsigned srcW = 0, srcH = 0;
  const bool haveDims = parseJpegSofDimensions(data, len, srcW, srcH);

  auto tryDecode = [&](uint16_t scaleW, uint16_t scaleH) -> bool {
    jpeg_dec_config_t cfg{};
    cfg.output_type = fmt;
    cfg.scale.width = scaleW;
    cfg.scale.height = scaleH;
    cfg.rotate = JPEG_ROTATE_0D;
    cfg.block_enable = false;
    jpeg_dec_handle_t dec = nullptr;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK || !dec) return false;

    jpeg_dec_io_t io{};
    jpeg_dec_header_info_t hdr{};
    io.inbuf = const_cast<uint8_t*>(data);
    io.inbuf_len = static_cast<int>(len);
    int outLen = 0;
    if (jpeg_dec_parse_header(dec, &io, &hdr) != JPEG_ERR_OK ||
        hdr.width == 0 || hdr.height == 0 ||
        jpeg_dec_get_outbuf_len(dec, &outLen) != JPEG_ERR_OK ||
        outLen <= 0 || outLen > 4 * 1024 * 1024) {
      jpeg_dec_close(dec);
      return false;
    }

    auto* buf = static_cast<uint16_t*>(
        heap_caps_aligned_calloc(16, 1, size_t(outLen), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
      jpeg_dec_close(dec);
      return false;
    }
    io.outbuf = reinterpret_cast<uint8_t*>(buf);
    const bool ok = jpeg_dec_process(dec, &io) == JPEG_ERR_OK && io.out_size == outLen;
    jpeg_dec_close(dec);
    if (!ok) {
      heap_caps_free(buf);
      return false;
    }
    *outPixels = buf;
    outW = hdr.width;
    outH = hdr.height;
    return true;
  };

  if (haveDims && targetW > 0 && targetH > 0 &&
      (srcW % 8 == 0) && (srcH % 8 == 0) &&
      (srcW > targetW * 2 || srcH > targetH * 2)) {
    unsigned minW = (srcW + 7) / 8;
    unsigned minH = (srcH + 7) / 8;
    unsigned sw = targetW > minW ? targetW : minW;
    unsigned sh = targetH > minH ? targetH : minH;
    sw = (sw + 7u) & ~7u;
    sh = (sh + 7u) & ~7u;
    if (sw > srcW) sw = srcW;
    if (sh > srcH) sh = srcH;
    if (sw >= 8 && sh >= 8 && (sw < srcW || sh < srcH)) {
      if (tryDecode(uint16_t(sw), uint16_t(sh))) return true;
    }
  }
  return tryDecode(0, 0);
}
}  // namespace

bool drawJpegFrame(const uint8_t* buf, size_t len, int screenW, int screenH) {
  if (!buf || len == 0 || screenW <= 0 || screenH <= 0) return false;
  uint16_t* pixels = nullptr;
  unsigned imgW = 0, imgH = 0;
  if (!decodeJpegToRgb565(buf, len, JPEG_PIXEL_FORMAT_RGB565_BE, 0, 0, &pixels, imgW, imgH)) {
    return false;
  }
  const int drawW = (int)imgW < screenW ? (int)imgW : screenW;
  const int drawH = (int)imgH < screenH ? (int)imgH : screenH;
  hal::bus::lockSpi();
  s_tft.startWrite();
  for (int y = 0; y < drawH; ++y) {
    s_tft.pushImage(0, y, drawW, 1, pixels + size_t(y) * imgW);
  }
  s_tft.endWrite();
  hal::bus::unlockSpi();
  heap_caps_free(pixels);
  return true;
}

bool drawJpegFileScaled(const char* path,
                        int32_t dstX, int32_t dstY,
                        int32_t maxW, int32_t maxH, ImageFit fit) {
  if (!path || maxW <= 0 || maxH <= 0) return false;
  constexpr size_t kMaxBytes = 2u * 1024u * 1024u;
  uint8_t* data = nullptr;
  size_t bytes = 0;

  hal::bus::lockSpi();
  File f = SD.open(path, FILE_READ);
  if (f) {
    const size_t sz = f.size();
    if (sz >= 4 && sz <= kMaxBytes) {
      data = static_cast<uint8_t*>(
          heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (data) {
        size_t got = 0;
        while (got < sz) {
          const size_t n = f.read(data + got, sz - got);
          if (n == 0) break;
          got += n;
        }
        if (got == sz) {
          bytes = sz;
        } else {
          heap_caps_free(data);
          data = nullptr;
        }
      }
    }
    f.close();
  }
  hal::bus::unlockSpi();
  if (!data || !bytes) return false;

  const bool ok = drawJpegBufferScaled(data, bytes, dstX, dstY, maxW, maxH, fit);
  heap_caps_free(data);
  return ok;
}

bool drawJpegBufferScaled(const uint8_t* data, size_t bytes,
                          int32_t dstX, int32_t dstY,
                          int32_t maxW, int32_t maxH, ImageFit fit) {
  if (!data || !bytes || maxW <= 0 || maxH <= 0) return false;
  uint16_t* src = nullptr;
  unsigned imgW = 0, imgH = 0;
  if (!decodeJpegToRgb565(data, bytes, JPEG_PIXEL_FORMAT_RGB565_BE,
                          unsigned(maxW), unsigned(maxH), &src, imgW, imgH)) {
    return false;
  }

  if (fit == ImageFit::Cover) {
    if (maxW > 280 || maxH > 240) {
      heap_caps_free(src);
      return false;
    }
    auto* fb = static_cast<uint16_t*>(
        heap_caps_malloc(size_t(maxW) * size_t(maxH) * 2u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!fb) {
      heap_caps_free(src);
      return false;
    }
    core::images::Cover cover((int)imgW, (int)imgH, (int)maxW, (int)maxH);
    for (int y = 0; y < maxH; ++y) {
      const int sy = cover.y(y);
      const uint16_t* srcRow = src + size_t(sy) * imgW;
      uint16_t* dstRow = fb + size_t(y) * size_t(maxW);
      for (int x = 0; x < maxW; ++x) {
        dstRow[x] = srcRow[cover.x(x)];
      }
    }
    heap_caps_free(src);
    tft().pushImage(dstX, dstY, maxW, maxH, fb);
    heap_caps_free(fb);
    return true;
  }

  float scaleW = (float)maxW / (float)imgW;
  float scaleH = (float)maxH / (float)imgH;
  float scale = (scaleW < scaleH) ? scaleW : scaleH;
  if (scale > 1.0f) scale = 1.0f;

  const int dstW = (int)((float)imgW * scale);
  const int dstH = (int)((float)imgH * scale);
  if (dstW <= 0 || dstH <= 0) {
    heap_caps_free(src);
    return false;
  }
  const int offX = (int)(dstX + (maxW - dstW) / 2);
  const int offY = (int)(dstY + (maxH - dstH) / 2);

  auto* fb = static_cast<uint16_t*>(
      heap_caps_malloc(size_t(dstW) * size_t(dstH) * sizeof(uint16_t),
                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!fb) {
    heap_caps_free(src);
    return false;
  }
  const float invScale = 1.0f / scale;
  for (int py = 0; py < dstH; ++py) {
    int sy = (int)((float)py * invScale);
    if (sy >= (int)imgH) sy = (int)imgH - 1;
    const uint16_t* srcRow = src + size_t(sy) * imgW;
    uint16_t* dstRow = fb + size_t(py) * size_t(dstW);
    for (int px = 0; px < dstW; ++px) {
      int sx = (int)((float)px * invScale);
      if (sx >= (int)imgW) sx = (int)imgW - 1;
      dstRow[px] = srcRow[sx];
    }
  }
  heap_caps_free(src);
  tft().pushImage(offX, offY, dstW, dstH, fb);
  heap_caps_free(fb);
  return true;
}

void drawImage(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t* rgb565Buffer) {
  if (!rgb565Buffer || w <= 0 || h <= 0) return;
  TFT_eSPI& d = tft();
  hal::bus::lockSpi();
  d.setSwapBytes(true);
  d.pushImage(x, y, w, h, const_cast<uint16_t*>(rgb565Buffer));
  d.setSwapBytes(false);
  hal::bus::unlockSpi();
}

void beginDirectDraw() { hal::bus::lockSpi(); }
void endDirectDraw()   { hal::bus::unlockSpi(); }

void setEnabled(bool on) {
  ensureControlPins();
#if LCD_ENABLE_PIN >= 0
  digitalWrite(LCD_ENABLE_PIN, on ? HIGH : LOW);
#else
  // rev4: display enable is on the expander (DISP.EN).
  hal::io::setDisplayEnable(on);
#endif
}

void setBacklight(bool on) {
  ensureControlPins();
#if LCD_BACKLIGHT_PIN >= 0
  digitalWrite(LCD_BACKLIGHT_PIN, on ? HIGH : LOW);
#else
  // rev4: backlight is on the expander (DISP.BL) — simple on/off, no PWM.
  hal::io::setBacklight(on);
#endif
}

static void restoreControllerStateLocked() {
  // Defense-in-depth after sleep-out: re-apply critical ST7789 registers so an
  // unexpected controller reset cannot leave COLMOD=0x66 (RGB666), INVOFF,
  // TEOFF, or default MADCTL/timing active on wake.
  s_tft.writecommand(0x13);  // NORON
  s_tft.writecommand(0xB0);  // RAMCTRL (5-to-6 bit conversion: r0=r5, b0=b5)
  s_tft.writedata(0x00);
  s_tft.writedata(0xE0);
  s_tft.writecommand(0x3A);  // COLMOD (16-bit RGB565)
  s_tft.writedata(0x55);
  s_tft.setRotation(s_canvasRedirect ? 0 : 3);
  applyPanelTimingLocked();
  s_tft.writecommand(0x21);  // INVON
}

void setPanelSleep(bool asleep) {
  if (asleep == s_panelAsleep) return;
  const uint32_t since = millis() - s_panelSleepChangedMs;
  if (s_panelSleepChangedMs && since < 120u) delay(120u - since);
  hal::bus::lockSpi();
  s_tft.dmaWait();
  if (asleep) {
    s_tft.writecommand(0x28);  // DISPOFF: no garbage while the clocks stop
    s_tft.writecommand(0x10);  // SLPIN
  } else {
    s_tft.writecommand(0x11);  // SLPOUT
    delay(5);
    restoreControllerStateLocked();
    s_tft.writecommand(0x29);  // DISPON
  }
  hal::bus::unlockSpi();
  if (!asleep) markAllDirty();
  s_panelAsleep = asleep;
  s_panelSleepChangedMs = millis();
  if (!s_panelSleepChangedMs) s_panelSleepChangedMs = 1;
}

void rampBacklight(uint16_t durationMs) {
  ensureControlPins();
#if LCD_BACKLIGHT_PIN >= 0
  // LEDC channel 2 / timer 1 — deliberately NOT channel 0 / timer 0, which the
  // esp32-camera driver uses for XCLK (hal_camera). 5 kHz @ 8-bit is flicker-free.
  constexpr uint8_t  kCh    = 2;
  constexpr uint8_t  kRes   = 8;     // 0..255 duty
  constexpr uint32_t kFreq  = 5000;
  constexpr int      kSteps = 32;
  ledcAttachChannel(LCD_BACKLIGHT_PIN, kFreq, kRes, kCh);
  for (int i = 1; i <= kSteps; i++) {
    ledcWrite(LCD_BACKLIGHT_PIN, (255 * i) / kSteps);
    delay(durationMs / kSteps);
  }
  ledcWrite(LCD_BACKLIGHT_PIN, 255);
  // Revert to plain GPIO so setBacklight()/sleep stay digital-consistent.
  ledcDetach(LCD_BACKLIGHT_PIN);
  pinMode(LCD_BACKLIGHT_PIN, OUTPUT);
  digitalWrite(LCD_BACKLIGHT_PIN, HIGH);
#else
  // TODO(rev4): no PWM dimming on the expander backlight (DISP.BL is a plain
  // on/off line). Soft-start is not possible; just switch it on.
  (void)durationMs;
  hal::io::setBacklight(true);
#endif
}

void setChipSelect(bool selected) {
  ensureControlPins();
  digitalWrite(LCD_CS_PIN, selected ? LOW : HIGH);
}

bool chipSelectLevel() {
  ensureControlPins();
  return digitalRead(LCD_CS_PIN) == HIGH;
}

void releaseSpiForSd() {
  ensureControlPins();
  digitalWrite(LCD_CS_PIN, HIGH);
  digitalWrite(SD_CS, HIGH);
}

void recoverAfterSharedSpiFailure() {
  hal::bus::lockSpi();
  ensureControlPins();
  digitalWrite(LCD_CS_PIN, HIGH);
  digitalWrite(SD_CS, HIGH);

  // A failed third-party driver probe must not define the bus state seen by
  // the next frame. Reapply the panel orientation through TFT_eSPI so it opens
  // a fresh display transaction with the correct mode and clock, then issue a
  // harmless controller command in the same owned window.
  s_tft.setRotation(s_canvasRedirect ? 0 : 3);
  s_tft.startWrite();
  s_tft.writecommand(0x21);  // ST7789 INVON
  s_tft.endWrite();
  markAllDirty();
  hal::bus::unlockSpi();
  Serial.println("[display] shared SPI restored after SD failure");
}

void freeze(bool on) {
  s_frozen = on;
}

bool frozen() {
  return s_frozen;
}

}  // namespace display
}  // namespace hal
