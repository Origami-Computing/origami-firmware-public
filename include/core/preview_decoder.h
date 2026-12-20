#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core { namespace images {
// Synchronous QVGA/VGA/HD JPEG -> centered 280x240 window in native 240x280
// portrait storage, RGB565 big endian, powered by esp_new_jpeg. Optional
// fit=true preserves the whole image with aspect-preserving letterboxing for
// video playback. Owns decoder workspace and row scratch; the caller owns the
// destination and must not present an interrupted partial frame.
// Single-owner use: prepare, decode and close must not run concurrently. A
// service may hand off exclusive ownership to a worker and join before closing.
class PreviewDecoder {
public:
    enum class Result { Decoded, Interrupted, Invalid };
    using ShouldAbort = bool (*)(void*);
    PreviewDecoder() = default;
    ~PreviewDecoder();
    PreviewDecoder(const PreviewDecoder&) = delete;
    PreviewDecoder& operator=(const PreviewDecoder&) = delete;
    // Prepares esp_new_jpeg block-streaming mode (QVGA/VGA/HD, fit or cover).
    bool prepare();
    // Default native decoding uses retained, aligned 20 KiB MCU-row scratch
    // for fitted video or a centered crop; HD fitting grows it to 40 KiB
    // on first decode, with allocation failure reported before drawing.
    // cameraCrop configures whole-frame scale/crop/270-degree rotation directly
    // into a 16-byte-aligned 280x240 destination. No row scratch is allocated;
    // cancellation is checked before/after the indivisible codec call. fit=true
    // is invalid in this mode.
    bool prepareNative(bool cameraCrop = false);
    void close();
    bool ready() const { return videoDecoder_ != nullptr; }
    Result decode(const uint8_t* jpeg, size_t length, uint16_t* destination,
                  ShouldAbort shouldAbort = nullptr, void* user = nullptr, bool fit = false);
    static constexpr size_t kPixels = 280u * 240u;
private:
    void* videoDecoder_ = nullptr;
    bool cameraCrop_ = false;
    uint16_t* videoPixels_ = nullptr;
    size_t videoPixelBytes_ = 0;
    Result decodeVideo(const uint8_t*, size_t, uint16_t*, ShouldAbort, void*, bool fit);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    uint32_t profileCount_=0,profileTotalUs_=0,profileWriteUs_=0,profileBlocks_=0,profileBytes_=0;
#endif
};
} }
