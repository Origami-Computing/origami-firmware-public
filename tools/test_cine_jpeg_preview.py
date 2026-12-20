"""Exercise production Cine ISP JPEG preview decoder (esp_new_jpeg scale/clipper, double-buffer swap, bounds and cancellation)."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory() as tmp:
    p = Path(tmp)
    (p / "hal").mkdir()
    (p / "core").mkdir()
    (p / "services").mkdir()
    (p / "esp_heap_caps.h").write_text(r'''#pragma once
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
void* heap_caps_aligned_alloc(size_t alignment, size_t size, int caps);
void heap_caps_free(void* ptr);
''')
    (p / "esp_jpeg_dec.h").write_text(r'''#pragma once
#include <stdint.h>
#include <stddef.h>
typedef int jpeg_error_t;
constexpr jpeg_error_t JPEG_ERR_OK = 0;
constexpr jpeg_error_t JPEG_ERR_FAIL = -1;
typedef int jpeg_pixel_format_t;
constexpr jpeg_pixel_format_t JPEG_PIXEL_FORMAT_RGB565_LE = 2;
typedef void* jpeg_dec_handle_t;
struct jpeg_dec_scale_t { int width; int height; };
struct jpeg_dec_clipper_t { int width; int height; };
struct jpeg_dec_config_t {
  jpeg_pixel_format_t output_type;
  jpeg_dec_scale_t scale;
  jpeg_dec_clipper_t clipper;
};
struct jpeg_dec_io_t {
  uint8_t* inbuf;
  int inbuf_len;
  uint8_t* outbuf;
  int out_size;
};
struct jpeg_dec_header_info_t {
  int width;
  int height;
};
jpeg_error_t jpeg_dec_open(jpeg_dec_config_t*, jpeg_dec_handle_t*);
jpeg_error_t jpeg_dec_parse_header(jpeg_dec_handle_t, jpeg_dec_io_t*, jpeg_dec_header_info_t*);
jpeg_error_t jpeg_dec_get_outbuf_len(jpeg_dec_handle_t, int*);
jpeg_error_t jpeg_dec_process(jpeg_dec_handle_t, jpeg_dec_io_t*);
jpeg_error_t jpeg_dec_close(jpeg_dec_handle_t);
''')
    (p / "core" / "watchdog.h").write_text('#pragma once\nnamespace core { namespace watchdog { void feed(); } }\n')
    (p / "core" / "cine_frame.h").write_text(r'''#pragma once
#include <stddef.h>
#include <stdint.h>
namespace core { namespace cine {
bool validJpeg(const uint8_t* data, size_t len, uint16_t minW, uint16_t minH, uint16_t maxW, uint16_t maxH);
} }
''')
    (p / "services" / "cine_camera.h").write_text(r'''#pragma once
#include <stddef.h>
#include <stdint.h>
#include <esp_jpeg_dec.h>
namespace hal { namespace camera {
struct CameraFrame {
  const uint8_t* buf = nullptr;
  size_t len = 0;
  uint16_t width = 0;
  uint16_t height = 0;
};
} }
namespace services { namespace cine_camera {
class Session {
public:
  static constexpr unsigned previewWidth = 256;
  static constexpr unsigned previewHeight = 192;
  struct Status { bool previewInterrupted = false; } status_{};
  uint16_t* preview_ = nullptr;
  uint16_t* previewWork_ = nullptr;
  jpeg_dec_handle_t videoPreviewDecoder_ = nullptr;
  uint16_t previewSrcW_ = 0, previewSrcH_ = 0;
  void releaseIspPreview();
  bool renderIspPreview(const hal::camera::CameraFrame& frame,
                        bool (*shouldAbort)(void*) = nullptr, void* context = nullptr);
};
} }
''')
    (p / "test.cpp").write_text(r'''
#include "services/cine_camera.h"
#include "core/cine_frame.h"
#include "core/watchdog.h"
#include <esp_heap_caps.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>

std::set<void*> allocs;
bool failAlloc = false, failOpen = false, failHeader = false, failOutLen = false, failProcess = false;
bool validJpegReturn = true;
int watchdogFeeds = 0, opens = 0, closes = 0;
jpeg_dec_config_t lastCfg{};
int fakeHeaderW = 256, fakeHeaderH = 192, fakeOutBytes = 256 * 192 * 2, fakeProcessOutSize = 256 * 192 * 2;
uint16_t fillPattern = 0x1234;
bool abortAfterProcess = false;
int abortCalls = 0;

void* heap_caps_aligned_alloc(size_t alignment, size_t size, int caps) {
  assert(alignment == 16 && caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (failAlloc) return nullptr;
  void* ptr = nullptr;
  assert(posix_memalign(&ptr, alignment, size) == 0 && ptr);
  allocs.insert(ptr);
  return ptr;
}
void heap_caps_free(void* ptr) {
  if (!ptr) return;
  assert(allocs.erase(ptr) == 1);
  free(ptr);
}
namespace core {
namespace watchdog { void feed() { ++watchdogFeeds; } }
namespace cine {
bool validJpeg(const uint8_t* data, size_t len, uint16_t minW, uint16_t minH, uint16_t maxW, uint16_t maxH) {
  return validJpegReturn && data && len > 0 && minW == maxW && minH == maxH;
}
}
}

jpeg_error_t jpeg_dec_open(jpeg_dec_config_t* cfg, jpeg_dec_handle_t* out) {
  if (failOpen || !cfg || !out) return JPEG_ERR_FAIL;
  lastCfg = *cfg;
  ++opens;
  *out = reinterpret_cast<jpeg_dec_handle_t>(uintptr_t(0x1000 + opens));
  return JPEG_ERR_OK;
}
jpeg_error_t jpeg_dec_parse_header(jpeg_dec_handle_t h, jpeg_dec_io_t* io, jpeg_dec_header_info_t* hdr) {
  assert(h && io && hdr);
  if (failHeader) return JPEG_ERR_FAIL;
  hdr->width = fakeHeaderW;
  hdr->height = fakeHeaderH;
  return JPEG_ERR_OK;
}
jpeg_error_t jpeg_dec_get_outbuf_len(jpeg_dec_handle_t h, int* bytes) {
  assert(h && bytes);
  if (failOutLen) return JPEG_ERR_FAIL;
  *bytes = fakeOutBytes;
  return JPEG_ERR_OK;
}
jpeg_error_t jpeg_dec_process(jpeg_dec_handle_t h, jpeg_dec_io_t* io) {
  assert(h && io && io->outbuf);
  if (failProcess) return JPEG_ERR_FAIL;
  auto* dst = reinterpret_cast<uint16_t*>(io->outbuf);
  for (unsigned i = 0; i < 256u * 192u; ++i) dst[i] = fillPattern;
  io->out_size = fakeProcessOutSize;
  return JPEG_ERR_OK;
}
jpeg_error_t jpeg_dec_close(jpeg_dec_handle_t h) {
  assert(h);
  ++closes;
  return JPEG_ERR_OK;
}

int main() {
  using services::cine_camera::Session;
  using hal::camera::CameraFrame;
  const uint8_t jpeg[4] = {0xff, 0xd8, 0xff, 0xd9};

  Session s;
  // Null preview buffer or unsupported dimensions rejected before any allocation/open.
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 640, 480}));
  assert(allocs.empty() && opens == 0);

  std::vector<uint16_t> initialBuf(256 * 192, 0xbeef);
  s.preview_ = initialBuf.data();

  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 800, 600}));
  validJpegReturn = false;
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 640, 480}));
  validJpegReturn = true;
  assert(allocs.empty() && opens == 0);

  // Pre-decode abort flags previewInterrupted without allocating or decoding.
  auto alwaysAbort = [](void*) { return true; };
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 640, 480}, alwaysAbort, nullptr));
  assert(s.status_.previewInterrupted && allocs.empty() && opens == 0);

  // Allocation failure fails cleanly.
  failAlloc = true;
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 640, 480}));
  assert(!s.status_.previewInterrupted && allocs.empty() && opens == 0);
  failAlloc = false;

  // Decoder open failure leaves no dangling handle.
  failOpen = true;
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 640, 480}));
  assert(s.videoPreviewDecoder_ == nullptr && s.previewSrcW_ == 0 && opens == 0);
  failOpen = false;

  // VGA (640x480) opens RGB565_LE 256x192 scale+clipper, feeds watchdog, swaps preview_.
  fillPattern = 0x1234;
  uint16_t* beforePreview = s.preview_;
  assert(s.renderIspPreview({jpeg, sizeof(jpeg), 640, 480}));
  assert(opens == 1 && closes == 0 && watchdogFeeds == 1);
  assert(lastCfg.output_type == JPEG_PIXEL_FORMAT_RGB565_LE);
  assert(lastCfg.scale.width == 256 && lastCfg.scale.height == 192);
  assert(lastCfg.clipper.width == 256 && lastCfg.clipper.height == 192);
  assert(s.preview_ != beforePreview && s.previewWork_ == beforePreview);
  assert(s.preview_[0] == 0x1234 && s.preview_[256 * 192 - 1] == 0x1234);

  // Second VGA frame reuses the existing decoder (no close/reopen) and swaps buffers back.
  fillPattern = 0x5678;
  assert(s.renderIspPreview({jpeg, sizeof(jpeg), 640, 480}));
  assert(opens == 1 && closes == 0 && s.preview_ == beforePreview && s.preview_[0] == 0x5678);

  // HD (1280x720) reopens decoder with 16:9->4:3 center crop (scale.width=344, clipper=256x192).
  fillPattern = 0x9abc;
  assert(s.renderIspPreview({jpeg, sizeof(jpeg), 1280, 720}));
  assert(opens == 2 && closes == 1);
  assert(lastCfg.scale.width == 344 && lastCfg.scale.height == 192);
  assert(lastCfg.clipper.width == 256 && lastCfg.clipper.height == 192);
  assert(s.preview_[0] == 0x9abc);

  // Still (2048x1536) and QVGA (320x240) also succeed with 256x192 scale+clipper.
  assert(s.renderIspPreview({jpeg, sizeof(jpeg), 2048, 1536}));
  assert(opens == 3 && closes == 2 && lastCfg.scale.width == 256);
  assert(s.renderIspPreview({jpeg, sizeof(jpeg), 320, 240}));
  assert(opens == 4 && closes == 3 && lastCfg.scale.width == 256);

  // Post-decode abort preserves previous preview_ without swapping.
  uint16_t* stablePreview = s.preview_;
  abortCalls = 0;
  auto abortSecond = [](void*) { return ++abortCalls >= 2; };
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 320, 240}, abortSecond, nullptr));
  assert(s.status_.previewInterrupted && s.preview_ == stablePreview);

  // Header/dimension/outbuf/process errors do not swap preview_.
  fakeHeaderW = 128;
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 320, 240}) && s.preview_ == stablePreview);
  fakeHeaderW = 256; fakeOutBytes = 100;
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 320, 240}) && s.preview_ == stablePreview);
  fakeOutBytes = 256 * 192 * 2; failProcess = true;
  assert(!s.renderIspPreview({jpeg, sizeof(jpeg), 320, 240}) && s.preview_ == stablePreview);
  failProcess = false;

  // Put initialBuf back in preview_ before release so previewWork_ holds the heap allocation.
  if (s.preview_ != initialBuf.data()) {
    assert(s.renderIspPreview({jpeg, sizeof(jpeg), 320, 240}));
    assert(s.preview_ == initialBuf.data());
  }
  s.releaseIspPreview();
  s.releaseIspPreview(); // Idempotent.
  assert(closes == opens && allocs.empty() && s.videoPreviewDecoder_ == nullptr && s.previewWork_ == nullptr);
  puts("PASS Cine ISP preview (esp_new_jpeg): still/HD/VGA/QVGA scale+clipper, double-buffer swap, decoder reuse, error preservation and cancellation; ASan/UBSan");
}
''')
    subprocess.run(
        [
            "c++", "-std=c++17", "-O1", "-fsanitize=address,undefined",
            "-I" + str(p),
            str(ROOT / "src/services/cine_camera_resize.cpp"),
            str(p / "test.cpp"),
            "-o", str(p / "test"),
        ],
        check=True,
    )
    subprocess.run([str(p / "test")], check=True)
