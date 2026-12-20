#include "hal/hal_photo_preview.h"
#include "hal/hal_display.h"
#include "hal/hal_sd.h"
#include "core/watchdog.h"
#include <Arduino.h>
#include <esp_jpeg_dec.h>
#include <esp_heap_caps.h>
#include <limits.h>
#include <string.h>

namespace hal {
namespace display {
namespace {
constexpr size_t kMaxJpeg = 2u * 1024u * 1024u;
constexpr size_t kMaxDecodeBytes = 4u * 1024u * 1024u;

void *allocate(size_t bytes) {
  return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void *allocateAligned16(size_t bytes) {
  return heap_caps_aligned_calloc(16, 1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

struct Reader {
  hal::sd::StreamReader stream;
  ~Reader() { hal::sd::closeStream(&stream); }
};

bool parseJpegSof(const uint8_t *data, size_t len, unsigned &width, unsigned &height) {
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
      height = (unsigned(data[i + 3]) << 8) | data[i + 4];
      width = (unsigned(data[i + 5]) << 8) | data[i + 6];
      return width > 0 && height > 0 && width <= 16384 && height <= 16384;
    }
    i += segLen;
  }
  return false;
}
} // namespace

void PhotoPreview::close() {
  heap_caps_free(jpeg_);
  heap_caps_free(pixels_);
  heap_caps_free(decodeBuf_);
  jpeg_ = nullptr;
  pixels_ = nullptr;
  decodeBuf_ = nullptr;
  jpegCapacity_ = pixelCapacity_ = decodeCapacity_ = 0;
  jpegLoaded_ = false;
}

bool PhotoPreview::draw(const char *path, int x, int y, int maxW, int maxH, Mode mode) {
  timing_ = Timing{};
  if (!path || maxW <= 0 || maxH <= 0 || maxW > 280 || maxH > 240 || x < 0 || y < 0 ||
      x > 280 - maxW || y > 240 - maxH)
    return false;
  const uint32_t started = micros();
  jpegLoaded_ = false;
  auto legacy = [&]() {
    const uint32_t at = micros();
    const bool ok = drawJpegFileScaled(path, x, y, maxW, maxH,
                                       cover_ ? ImageFit::Cover : ImageFit::Contain);
    timing_.decodeUs += uint32_t(micros() - at);
    timing_.totalUs = micros() - started;
    return ok;
  };
  if (mode == Mode::Legacy) {
    close();
    return legacy();
  }
  bool loaded = false;
  {
    Reader file;
    uint32_t at = micros();
    const bool opened = hal::sd::openStream(path, &file.stream);
    timing_.openUs = micros() - at;
    if (opened && file.stream.size >= 4 && file.stream.size <= kMaxJpeg) {
      timing_.bytes = file.stream.size;
      at = micros();
      if (jpegCapacity_ < timing_.bytes) {
        heap_caps_free(jpeg_);
        jpeg_ = static_cast<uint8_t *>(allocate(timing_.bytes));
        jpegCapacity_ = jpeg_ ? timing_.bytes : 0;
      }
      timing_.allocUs += uint32_t(micros() - at);
      if (jpeg_) {
        size_t used = 0;
        at = micros();
        while (used < timing_.bytes) {
          core::watchdog::feed();
          size_t n = timing_.bytes - used;
          if (n > 32768) n = 32768;
          const size_t got = hal::sd::readStream(&file.stream, jpeg_ + used, n);
          if (!got || got > n) break;
          used += got;
        }
        timing_.readUs = micros() - at;
        loaded = used == timing_.bytes;
        jpegLoaded_ = loaded;
      }
    }
  }
  bool ok = false;
  if (loaded) {
    if (mode == Mode::Buffered) {
      const uint32_t at = micros();
      ok = drawJpegBufferScaled(jpeg_, timing_.bytes, x, y, maxW, maxH,
                                cover_ ? ImageFit::Cover : ImageFit::Contain);
      timing_.decodeUs = micros() - at;
    } else {
      ok = reduced(jpeg_, x, y, maxW, maxH);
    }
  }
  if (!ok) {
    timing_.fallback = true;
    close();
    return legacy();
  }
  timing_.totalUs = micros() - started;
  return true;
}

bool PhotoPreview::drawBuffer(const uint8_t *data, size_t bytes, int x, int y, int maxW, int maxH) {
  timing_ = Timing{};
  jpegLoaded_ = false; // jpeg() describes file draws only; this buffer is borrowed
  if (!data || bytes < 4 || bytes > kMaxJpeg || maxW <= 0 || maxH <= 0 || maxW > 280 || maxH > 240 ||
      x < 0 || y < 0 || x > 280 - maxW || y > 240 - maxH)
    return false;
  const uint32_t started = micros();
  timing_.bytes = bytes;
  const bool ok = reduced(data, x, y, maxW, maxH);
  timing_.totalUs = micros() - started;
  return ok;
}

bool PhotoPreview::reduced(const uint8_t *data, int x, int y, int maxW, int maxH) {
  if (!data || timing_.bytes < 4 || timing_.bytes > INT32_MAX) return false;
  uint32_t at = micros();
  unsigned width = 0, height = 0;
  if (!parseJpegSof(data, timing_.bytes, width, height)) return false;

  timing_.width = width;
  timing_.height = height;
  unsigned dw = width, dh = height;
  if (cover_) {
    if (uint64_t(width) * maxH >= uint64_t(height) * maxW) {
      dh = maxH;
      dw = unsigned((uint64_t(width) * maxH + height - 1) / height);
    } else {
      dw = maxW;
      dh = unsigned((uint64_t(height) * maxW + width - 1) / width);
    }
  } else if (dw > unsigned(maxW) || dh > unsigned(maxH)) {
    if (uint64_t(dw) * maxH > uint64_t(dh) * maxW) {
      dh = uint64_t(dh) * maxW / dw;
      dw = maxW;
    } else {
      dw = uint64_t(dw) * maxH / dh;
      dh = maxH;
    }
  }
  if (!dw || !dh) return false;

  const unsigned ow = cover_ ? unsigned(maxW) : dw;
  const unsigned oh = cover_ ? unsigned(maxH) : dh;
  const unsigned ox = (dw - ow) / 2;
  const unsigned oy = (dh - oh) / 2;
  const size_t outBytes = size_t(ow) * oh * 2u;

  const uint32_t pixelAllocAt = micros();
  if (pixelCapacity_ < outBytes) {
    heap_caps_free(pixels_);
    pixels_ = static_cast<uint16_t *>(allocate(outBytes));
    pixelCapacity_ = pixels_ ? outBytes : 0;
  }
  const uint32_t pixelAllocUs = micros() - pixelAllocAt;
  timing_.allocUs += pixelAllocUs;
  if (!pixels_) return false;

  unsigned sw = 0, sh = 0;
  auto runDecode = [&](uint16_t scaleW, uint16_t scaleH) -> bool {
    jpeg_dec_config_t cfg{};
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.scale.width = scaleW;
    cfg.scale.height = scaleH;
    cfg.rotate = JPEG_ROTATE_0D;
    cfg.block_enable = false;
    jpeg_dec_handle_t dec = nullptr;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK || !dec) return false;

    jpeg_dec_io_t io{};
    jpeg_dec_header_info_t hdr{};
    io.inbuf = const_cast<uint8_t *>(data);
    io.inbuf_len = static_cast<int>(timing_.bytes);
    int need = 0;
    if (jpeg_dec_parse_header(dec, &io, &hdr) != JPEG_ERR_OK ||
        hdr.width == 0 || hdr.height == 0 ||
        jpeg_dec_get_outbuf_len(dec, &need) != JPEG_ERR_OK ||
        need <= 0 || size_t(need) > kMaxDecodeBytes) {
      jpeg_dec_close(dec);
      return false;
    }
    if (decodeCapacity_ < size_t(need)) {
      heap_caps_free(decodeBuf_);
      decodeBuf_ = static_cast<uint16_t *>(allocateAligned16(size_t(need)));
      decodeCapacity_ = decodeBuf_ ? size_t(need) : 0;
    }
    if (!decodeBuf_) {
      jpeg_dec_close(dec);
      return false;
    }
    io.outbuf = reinterpret_cast<uint8_t *>(decodeBuf_);
    core::watchdog::feed();
    const bool decoded = jpeg_dec_process(dec, &io) == JPEG_ERR_OK && io.out_size == need;
    jpeg_dec_close(dec);
    if (!decoded) return false;
    sw = hdr.width;
    sh = hdr.height;
    return true;
  };

  bool ok = false;
  unsigned scaleFactor = 1;
  if ((width % 8 == 0) && (height % 8 == 0)) {
    for (unsigned trial = 2; trial <= 8; trial *= 2) {
      if (width / trial >= dw && height / trial >= dh &&
          (width / trial) % 8 == 0 && (height / trial) % 8 == 0) {
        scaleFactor = trial;
      }
    }
    if (scaleFactor > 1) {
      ok = runDecode(uint16_t(width / scaleFactor), uint16_t(height / scaleFactor));
    }
  }
  if (!ok) {
    scaleFactor = 1;
    ok = runDecode(0, 0);
  }
  timing_.scale = scaleFactor;
  if (!ok || !sw || !sh) return false;

  for (unsigned dy = oy; dy < oy + oh; ++dy) {
    const unsigned sy = (dy * sh) / dh;
    const uint16_t *srcRow = decodeBuf_ + size_t(sy) * sw;
    uint16_t *dstRow = pixels_ + size_t(dy - oy) * ow;
    for (unsigned dx = ox; dx < ox + ow; ++dx) {
      dstRow[dx - ox] = srcRow[(dx * sw) / dw];
    }
  }
  timing_.decodeUs = uint32_t(micros() - at) - pixelAllocUs;

  at = micros();
  auto &output = tft();
  const bool swap = output.getSwapBytes();
  output.setSwapBytes(true);
  output.pushImage(x + (maxW - int(ow)) / 2, y + (maxH - int(oh)) / 2, ow, oh, pixels_);
  output.setSwapBytes(swap);
  timing_.composeUs = micros() - at;
  return true;
}
} // namespace display
} // namespace hal
