#include "services/cine_camera.h"
#include "core/watchdog.h"
#include "core/cine_frame.h"
#include <esp_heap_caps.h>
#include <esp_jpeg_dec.h>
#include <cstring>

namespace services {
namespace cine_camera {

void Session::releaseIspPreview() {
  if (videoPreviewDecoder_) jpeg_dec_close(videoPreviewDecoder_);
  videoPreviewDecoder_ = nullptr;
  previewSrcW_ = previewSrcH_ = 0;
  heap_caps_free(previewWork_);
  previewWork_ = nullptr;
}

bool Session::renderIspPreview(const hal::camera::CameraFrame &frame, bool (*shouldAbort)(void *),
                               void *context) {
  status_.previewInterrupted = false;
  const bool still = frame.width == 2048 && frame.height == 1536;
  const bool hd = frame.width == 1280 && frame.height == 720;
  const bool vga = frame.width == 640 && frame.height == 480;
  const bool qvga = frame.width == 320 && frame.height == 240;
  if (!preview_ || !(still || hd || vga || qvga) ||
      !core::cine::validJpeg(frame.buf, frame.len, frame.width, frame.height, frame.width, frame.height))
    return false;
  if (shouldAbort && shouldAbort(context)) {
    status_.previewInterrupted = true;
    return false;
  }
  if (!previewWork_)
    previewWork_ = static_cast<uint16_t *>(
        heap_caps_aligned_alloc(16, previewWidth * previewHeight * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!previewWork_)
    return false;

  if (!videoPreviewDecoder_ || previewSrcW_ != frame.width || previewSrcH_ != frame.height) {
    if (videoPreviewDecoder_) {
      jpeg_dec_close(videoPreviewDecoder_);
      videoPreviewDecoder_ = nullptr;
    }
    jpeg_dec_config_t config{};
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.scale.width = previewWidth;
    config.scale.height = previewHeight;
    config.clipper.width = previewWidth;
    config.clipper.height = previewHeight;
    if (jpeg_dec_open(&config, &videoPreviewDecoder_) != JPEG_ERR_OK) {
      videoPreviewDecoder_ = nullptr;
      previewSrcW_ = previewSrcH_ = 0;
      return false;
    }
    previewSrcW_ = frame.width;
    previewSrcH_ = frame.height;
  }

  jpeg_dec_io_t io{};
  jpeg_dec_header_info_t header{};
  io.inbuf = const_cast<uint8_t *>(frame.buf);
  io.inbuf_len = int(frame.len);
  io.outbuf = reinterpret_cast<uint8_t *>(previewWork_);
  int bytes = 0;
  core::watchdog::feed();
  const bool ok =
      jpeg_dec_parse_header(videoPreviewDecoder_, &io, &header) == JPEG_ERR_OK &&
      header.width == previewWidth && header.height == previewHeight &&
      jpeg_dec_get_outbuf_len(videoPreviewDecoder_, &bytes) == JPEG_ERR_OK &&
      bytes == int(previewWidth * previewHeight * sizeof(uint16_t)) &&
      jpeg_dec_process(videoPreviewDecoder_, &io) == JPEG_ERR_OK && io.out_size == bytes;
  if (shouldAbort && shouldAbort(context)) {
    status_.previewInterrupted = true;
    return false;
  }
  if (ok) {
    auto *completed = preview_;
    preview_ = previewWork_;
    previewWork_ = completed;
  }
  return ok;
}

} // namespace cine_camera
} // namespace services
