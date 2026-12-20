#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "services/kapp_abi.h"

static inline uint16_t kapp_rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((uint16_t)(r >> 3) << 11) |
                    ((uint16_t)(g >> 2) << 5) |
                    (uint16_t)(b >> 3));
}

static inline int16_t kapp_clamp_i16(int32_t v, int16_t lo, int16_t hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return (int16_t)v;
}

static inline void kapp_u32_to_str(uint32_t val, char* buf, size_t cap) {
  if (!buf || cap < 2) return;
  char tmp[12];
  size_t n = 0;
  if (val == 0) {
    tmp[n++] = '0';
  } else {
    while (val > 0 && n < sizeof(tmp)) {
      tmp[n++] = (char)('0' + (val % 10u));
      val /= 10u;
    }
  }
  size_t out = 0;
  while (n > 0 && out + 1 < cap) {
    buf[out++] = tmp[--n];
  }
  buf[out] = '\0';
}

/* Blit a raw RGB565 buffer (little-endian) clipped to content area [top..h). */
static inline void kapp_blit_rgb565(uint16_t* dst, int16_t dw, int16_t dh,
                                    int16_t top, const uint16_t* src,
                                    int16_t sw, int16_t sh,
                                    int16_t ox, int16_t oy) {
  if (!dst || !src) return;
  for (int16_t y = 0; y < sh; ++y) {
    int16_t dy = (int16_t)(oy + y);
    if (dy < top || dy >= dh) continue;
    for (int16_t x = 0; x < sw; ++x) {
      int16_t dx = (int16_t)(ox + x);
      if (dx < 0 || dx >= dw) continue;
      uint16_t c = src[(size_t)y * (size_t)sw + (size_t)x];
      /* TFT_eSprite 16-bit buffer stores byte-swapped RGB565. */
      dst[(size_t)dy * (size_t)dw + (size_t)dx] = (uint16_t)((c >> 8) | (c << 8));
    }
  }
}

#ifdef __cplusplus
#define KAPP_EXTERN_C extern "C"
#else
#define KAPP_EXTERN_C
#endif

/* Standard entry point macro: validates ABI version and returns descriptor. */
#define KAPP_DEFINE_ENTRY(DESC_SYM)                                      \
  KAPP_EXTERN_C int app_main(int argc, char** argv) {                    \
    (void)argc;                                                          \
    const KamiAppAbiV1* abi = kami_kapp_abi_v1();                        \
    if (!abi || abi->abi_version != KAMI_KAPP_ABI_VERSION ||             \
        abi->struct_size < sizeof(KamiAppAbiV1)) {                       \
      return -1;                                                         \
    }                                                                    \
    if (argv) {                                                          \
      *(const void**)argv = &(DESC_SYM);                                 \
    }                                                                    \
    return 0;                                                            \
  }
