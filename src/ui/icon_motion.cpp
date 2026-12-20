#include "ui/icon_motion.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#if defined(ARDUINO)
#include <esp_heap_caps.h>
#endif

namespace ui { namespace icon_motion {
namespace {
constexpr int kScale = 4, kRaster = kSize * kScale;
constexpr float kDepth = .65f, kPi = 3.14159265358979f;

struct Point { float x, y; bool edge; };

float sample(const uint8_t* mask, int x, int y) {
  if (x < 0 || y < 0 || x >= 20 || y >= 20) return 0;
  const int bit = y * 20 + x;
  return float((mask[bit / 2] >> (bit % 2 ? 0 : 4)) & 15) / 15.f;
}

// Fills a convex polygon the way the bake's Pillow raster does: corners cut
// down to whole pixels, then every pixel row from the top corner to the bottom
// one, edges included.
void fill(uint8_t* raster, const float (*p)[2], int n) {
  int x[6], y[6], top = kRaster, bottom = -1;
  for (int i = 0; i < n; ++i) {
    x[i] = int(std::floor(p[i][0])); y[i] = int(std::floor(p[i][1]));
    top = std::min(top, y[i]); bottom = std::max(bottom, y[i]);
  }
  for (int row = std::max(0, top); row <= std::min(kRaster - 1, bottom); ++row) {
    float left = 1e9f, right = -1e9f;
    for (int i = 0; i < n; ++i) {
      const int j = (i + 1) % n;
      if (row < std::min(y[i], y[j]) || row > std::max(y[i], y[j])) continue;
      if (y[i] == y[j]) {
        left = std::min(left, float(std::min(x[i], x[j]))); right = std::max(right, float(std::max(x[i], x[j])));
        continue;
      }
      const float at = x[i] + float(row - y[i]) * (x[j] - x[i]) / float(y[j] - y[i]);
      left = std::min(left, at); right = std::max(right, at);
    }
    const int x0 = std::max(0, int(std::ceil(left))), x1 = std::min(kRaster - 1, int(std::floor(right)));
    if (x1 >= x0) memset(raster + row * kRaster + x0, 1, size_t(x1 - x0 + 1));
  }
}
}  // namespace

void render(const uint8_t* mask, int index, uint8_t* out, uint8_t* raster) {
  const float angle = float(index) * 2 * kPi / kFrames, c = std::cos(angle), s = std::sin(angle);
  memset(raster, 0, kScratchBytes);
  auto project = [&](float x, float y, float z, float* to) {
    const float xx = c * x + s * z, zz = -s * x + c * z, k = 70 / (70 - zz);
    to[0] = (14 + xx * k) * kScale; to[1] = (14 + y * k - 2 * s) * kScale;
  };
  const bool front = c > -.12f, back = -c > -.12f;
  for (int y = -1; y < 20; ++y) for (int x = -1; x < 20; ++x) {
    const float v[4] = {sample(mask, x, y), sample(mask, x + 1, y), sample(mask, x + 1, y + 1), sample(mask, x, y + 1)};
    const float px[4] = {x - 9.5f, x + 1 - 9.5f, x + 1 - 9.5f, x - 9.5f}, py[4] = {y - 9.5f, y - 9.5f, y + 1 - 9.5f, y + 1 - 9.5f};
    static const int tris[2][3] = {{0, 1, 2}, {0, 2, 3}};
    for (const auto& tri : tris) {
      // The part of the triangle at or above half coverage (bake()'s mesh()).
      Point poly[6]; int n = 0;
      for (int i = 0; i < 3; ++i) {
        const int u = tri[i], w = tri[(i + 1) % 3];
        if (v[u] >= .5f) poly[n++] = {px[u], py[u], false};
        if ((v[u] >= .5f) != (v[w] >= .5f)) {
          const float t = (.5f - v[u]) / (v[w] - v[u]);
          poly[n++] = {px[u] + (px[w] - px[u]) * t, py[u] + (py[w] - py[u]) * t, true};
        }
      }
      if (n < 3) continue;
      float flat[6][2];
      for (int face = 0; face < 2; ++face) {
        if (!(face ? back : front)) continue;
        for (int i = 0; i < n; ++i) project(poly[i].x, poly[i].y, face ? -kDepth : kDepth, flat[i]);
        fill(raster, flat, n);
      }
      for (int i = 0; i < n; ++i) {
        const Point& u = poly[i]; const Point& w = poly[(i + 1) % n];
        const float dx = w.x - u.x, dy = w.y - u.y, length = std::hypot(dx, dy);
        if (!u.edge || !w.edge || length <= 1e-6f) continue;
        if (-s * (dy / length) <= -.12f) continue;  // Side wall facing away.
        float quad[4][2];
        project(u.x, u.y, -kDepth, quad[0]); project(w.x, w.y, -kDepth, quad[1]);
        project(w.x, w.y, kDepth, quad[2]); project(u.x, u.y, kDepth, quad[3]);
        fill(raster, quad, 4);
      }
    }
  }
  // 4x4 box average, then the same 0..255 -> 0..15 rounding as the bake.
  for (int y = 0; y < kSize; ++y) for (int x = 0; x < kSize; ++x) {
    int count = 0;
    for (int j = 0; j < kScale; ++j) for (int i = 0; i < kScale; ++i) count += raster[(y * kScale + j) * kRaster + x * kScale + i];
    const int level = (count * 255 + 8) / 16, nibble = (2 * level + 17) / 34, bit = y * kSize + x;
    if (bit % 2) out[bit / 2] = uint8_t((out[bit / 2] & 0xf0) | nibble);
    else out[bit / 2] = uint8_t(nibble << 4);
  }
}

const uint8_t* frame(const uint8_t* mask, int index) {
  // Retained for the life of the firmware: one allocation, no fragmentation.
  static uint8_t* block = nullptr;
  static const uint8_t* owner = nullptr;
  static uint32_t ownerHash = 0;
  static uint64_t ready = 0;
  if (!mask || index < 0 || index >= kFrames) return nullptr;
  // Contents too: a reloaded app icon can reuse the same buffer.
  uint32_t hash = 2166136261u;
  for (int i = 0; i < 200; ++i) hash = (hash ^ mask[i]) * 16777619u;
  if (!block) {
    const size_t bytes = size_t(kFrames) * kFrameBytes + kScratchBytes;
#if defined(ARDUINO)
    block = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
#else
    block = static_cast<uint8_t*>(malloc(bytes));
#endif
    if (!block) return nullptr;
  }
  if (owner != mask || ownerHash != hash) { owner = mask; ownerHash = hash; ready = 0; }
  uint8_t* out = block + index * kFrameBytes;
  if (!(ready >> index & 1)) {
    render(mask, index, out, block + kFrames * kFrameBytes);
    ready |= uint64_t(1) << index;
  }
  return out;
}
}}
