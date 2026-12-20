#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "services/kapp_abi.h"
#include "ui/safe_area_layout.h"

#ifndef TL_DATUM
#define TL_DATUM 0
#define TC_DATUM 1
#define TR_DATUM 2
#define ML_DATUM 3
#define MC_DATUM 4
#define MR_DATUM 5
#define BL_DATUM 6
#define BC_DATUM 7
#define BR_DATUM 8
#endif

#ifndef TFT_BLACK
#define TFT_BLACK   0x0000
#define TFT_WHITE   0xFFFF
#define TFT_RED     0xF800
#define TFT_GREEN   0x07E0
#define TFT_BLUE    0x001F
#define TFT_YELLOW  0xFFE0
#define TFT_CYAN    0x07FF
#define TFT_MAGENTA 0xF81F
#endif

class KappCanvas {
 public:
  uint8_t textfont = 1;
  uint8_t textsize = 1;
  uint16_t textcolor = 0xFFFF;
  uint16_t textbgcolor = 0xFFFF;
  uint8_t textdatum = TL_DATUM;

  KappCanvas(const KamiAppAbiV1* abi = nullptr,
             uint16_t* px = nullptr,
             int16_t w = 280,
             int16_t h = 240) {
    attach(abi, px, w, h);
  }

  void attach(const KamiAppAbiV1* abi, uint16_t* px, int16_t w = 280, int16_t h = 240) {
    abi_ = abi;
    px_ = px;
    w_ = w > 0 ? w : 280;
    h_ = h > 0 ? h : 240;
    resetViewport();
  }

  const KamiAppAbiV1* abi() const { return abi_; }
  int16_t width() const { return w_; }
  int16_t height() const { return h_; }
  uint16_t* getPointer() const { return px_; }

  static constexpr uint16_t swap16(uint16_t c) {
    return static_cast<uint16_t>((c >> 8) | (c << 8));
  }

  void setViewport(int32_t x, int32_t y, int32_t w, int32_t h, bool vpDatum = true) {
    xDatum_ = x;
    yDatum_ = y;
    xWidth_ = w;
    yHeight_ = h;

    vpDatum_ = false;
    vpOoB_ = false;
    vpX_ = 0;
    vpY_ = 0;
    vpW_ = w_;
    vpH_ = h_;

    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if ((x + w) > w_) { w = w_ - x; }
    if ((y + h) > h_) { h = h_ - y; }

    if (w < 1 || h < 1) {
      xDatum_ = 0;
      yDatum_ = 0;
      xWidth_ = w_;
      yHeight_ = h_;
      vpOoB_ = true;
      return;
    }

    if (!vpDatum) {
      xDatum_ = 0;
      yDatum_ = 0;
      xWidth_ = w_;
      yHeight_ = h_;
    }

    vpX_ = x;
    vpY_ = y;
    vpW_ = x + w;
    vpH_ = y + h;
    vpDatum_ = vpDatum;
  }

  void resetViewport() {
    vpDatum_ = false;
    vpOoB_ = false;
    xDatum_ = 0;
    yDatum_ = 0;
    xWidth_ = w_;
    yHeight_ = h_;
    vpX_ = 0;
    vpY_ = 0;
    vpW_ = w_;
    vpH_ = h_;
  }

  void drawPixel(int32_t x, int32_t y, uint32_t color) {
    if (vpOoB_) return;
    x += xDatum_;
    y += yDatum_;
    if (x < vpX_ || x >= vpW_ || y < vpY_ || y >= vpH_) return;
    if (px_) {
      px_[static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x)] =
          swap16(static_cast<uint16_t>(color));
    } else if (abi_ && abi_->display_fill_rect) {
      abi_->display_fill_rect(static_cast<int16_t>(x), static_cast<int16_t>(y),
                              1, 1, static_cast<uint16_t>(color));
    }
  }

  uint16_t readPixel(int32_t x, int32_t y) const {
    x += xDatum_;
    y += yDatum_;
    if (!px_ || x < 0 || x >= w_ || y < 0 || y >= h_) return 0;
    return swap16(px_[static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x)]);
  }

  void drawFastHLine(int32_t x, int32_t y, int32_t w, uint32_t color) {
    if (vpOoB_ || w <= 0) return;
    x += xDatum_;
    y += yDatum_;
    if (y < vpY_ || y >= vpH_) return;
    if (x < vpX_) {
      w -= (vpX_ - x);
      x = vpX_;
    }
    if (x + w > vpW_) w = vpW_ - x;
    if (w <= 0) return;
    if (px_) {
      const uint16_t sw = swap16(static_cast<uint16_t>(color));
      uint16_t* row = px_ + static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x);
      for (int32_t i = 0; i < w; ++i) row[i] = sw;
    } else if (abi_ && abi_->display_fill_rect) {
      abi_->display_fill_rect(static_cast<int16_t>(x), static_cast<int16_t>(y),
                              static_cast<int16_t>(w), 1, static_cast<uint16_t>(color));
    }
  }

  void drawFastVLine(int32_t x, int32_t y, int32_t h, uint32_t color) {
    if (vpOoB_ || h <= 0) return;
    x += xDatum_;
    y += yDatum_;
    if (x < vpX_ || x >= vpW_) return;
    if (y < vpY_) {
      h -= (vpY_ - y);
      y = vpY_;
    }
    if (y + h > vpH_) h = vpH_ - y;
    if (h <= 0) return;
    if (px_) {
      const uint16_t sw = swap16(static_cast<uint16_t>(color));
      uint16_t* p = px_ + static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x);
      for (int32_t i = 0; i < h; ++i) {
        *p = sw;
        p += w_;
      }
    } else if (abi_ && abi_->display_fill_rect) {
      abi_->display_fill_rect(static_cast<int16_t>(x), static_cast<int16_t>(y),
                              1, static_cast<int16_t>(h), static_cast<uint16_t>(color));
    }
  }

  void fillRect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color) {
    if (vpOoB_ || w <= 0 || h <= 0) return;
    x += xDatum_;
    y += yDatum_;
    if (x < vpX_) {
      w -= (vpX_ - x);
      x = vpX_;
    }
    if (y < vpY_) {
      h -= (vpY_ - y);
      y = vpY_;
    }
    if (x + w > vpW_) w = vpW_ - x;
    if (y + h > vpH_) h = vpH_ - y;
    if (w <= 0 || h <= 0) return;
    if (px_) {
      const uint16_t sw = swap16(static_cast<uint16_t>(color));
      for (int32_t yy = 0; yy < h; ++yy) {
        uint16_t* row = px_ + static_cast<size_t>(y + yy) * static_cast<size_t>(w_) + static_cast<size_t>(x);
        for (int32_t xx = 0; xx < w; ++xx) row[xx] = sw;
      }
    } else if (abi_ && abi_->display_fill_rect) {
      abi_->display_fill_rect(static_cast<int16_t>(x), static_cast<int16_t>(y),
                              static_cast<int16_t>(w), static_cast<int16_t>(h),
                              static_cast<uint16_t>(color));
    }
  }

  void drawRect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    drawFastHLine(x, y, w, color);
    drawFastHLine(x, y + h - 1, w, color);
    if (h > 2) {
      drawFastVLine(x, y + 1, h - 2, color);
      drawFastVLine(x + w - 1, y + 1, h - 2, color);
    }
  }

  void fillScreen(uint32_t color) {
    fillRect(0, 0, w_, h_, color);
  }

  void clearContent(uint16_t color) {
    const int16_t top = abi_ && abi_->display_content_top ? abi_->display_content_top() : 38;
    if (px_) {
      const uint16_t sw = swap16(color);
      const int32_t y0 = top > 0 ? top : 0;
      for (int32_t y = y0; y < h_; ++y) {
        uint16_t* row = px_ + static_cast<size_t>(y) * static_cast<size_t>(w_);
        for (int32_t x = 0; x < w_; ++x) row[x] = sw;
      }
    } else if (abi_ && abi_->display_clear) {
      abi_->display_clear(color);
    }
  }

  void drawCircle(int32_t x0, int32_t y0, int32_t r, uint32_t color) {
    if (r <= 0) return;
    int32_t f = 1 - r;
    int32_t ddF_y = -2 * r;
    int32_t ddF_x = 1;
    int32_t xs = -1;
    int32_t xe = 0;
    bool first = true;
    do {
      while (f < 0) {
        ++xe;
        f += (ddF_x += 2);
      }
      f += (ddF_y += 2);
      if (xe - xs > 1) {
        if (first) {
          const int32_t len = 2 * (xe - xs) - 1;
          drawFastHLine(x0 - xe, y0 + r, len, color);
          drawFastHLine(x0 - xe, y0 - r, len, color);
          drawFastVLine(x0 + r, y0 - xe, len, color);
          drawFastVLine(x0 - r, y0 - xe, len, color);
          first = false;
        } else {
          const int32_t len = xe - xs++;
          drawFastHLine(x0 - xe, y0 + r, len, color);
          drawFastHLine(x0 - xe, y0 - r, len, color);
          drawFastHLine(x0 + xs, y0 - r, len, color);
          drawFastHLine(x0 + xs, y0 + r, len, color);
          drawFastVLine(x0 + r, y0 + xs, len, color);
          drawFastVLine(x0 + r, y0 - xe, len, color);
          drawFastVLine(x0 - r, y0 - xe, len, color);
          drawFastVLine(x0 - r, y0 + xs, len, color);
        }
      } else {
        ++xs;
        drawPixel(x0 - xe, y0 + r, color);
        drawPixel(x0 - xe, y0 - r, color);
        drawPixel(x0 + xs, y0 - r, color);
        drawPixel(x0 + xs, y0 + r, color);
        drawPixel(x0 + r, y0 + xs, color);
        drawPixel(x0 + r, y0 - xe, color);
        drawPixel(x0 - r, y0 - xe, color);
        drawPixel(x0 - r, y0 + xs, color);
      }
      xs = xe;
    } while (xe < --r);
  }

  void fillCircle(int32_t x0, int32_t y0, int32_t r, uint32_t color) {
    if (r < 0) return;
    int32_t x = 0;
    int32_t dx = 1;
    int32_t dy = r + r;
    int32_t p = -(r >> 1);
    drawFastHLine(x0 - r, y0, dy + 1, color);
    while (x < r) {
      if (p >= 0) {
        drawFastHLine(x0 - x, y0 + r, dx, color);
        drawFastHLine(x0 - x, y0 - r, dx, color);
        dy -= 2;
        p -= dy;
        r--;
      }
      dx += 2;
      p += dx;
      x++;
      drawFastHLine(x0 - r, y0 + x, dy + 1, color);
      drawFastHLine(x0 - r, y0 - x, dy + 1, color);
    }
  }

  void drawRoundRect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    drawFastHLine(x + r, y, w - r - r, color);
    drawFastHLine(x + r, y + h - 1, w - r - r, color);
    drawFastVLine(x, y + r, h - r - r, color);
    drawFastVLine(x + w - 1, y + r, h - r - r, color);
    drawCircleHelper(x + r, y + r, r, 1, color);
    drawCircleHelper(x + w - r - 1, y + r, r, 2, color);
    drawCircleHelper(x + w - r - 1, y + h - r - 1, r, 4, color);
    drawCircleHelper(x + r, y + h - r - 1, r, 8, color);
  }

  void fillRoundRect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    fillRect(x, y + r, w, h - r - r, color);
    fillCircleHelper(x + r, y + h - r - 1, r, 1, w - r - r - 1, color);
    fillCircleHelper(x + r, y + r, r, 2, w - r - r - 1, color);
  }

  void drawEllipse(int16_t x0, int16_t y0, int32_t rx, int32_t ry, uint16_t color) {
    if (rx < 2 || ry < 2) return;
    int32_t x, y;
    const int32_t rx2 = rx * rx;
    const int32_t ry2 = ry * ry;
    const int32_t fx2 = 4 * rx2;
    const int32_t fy2 = 4 * ry2;
    int32_t s;
    for (x = 0, y = ry, s = 2 * ry2 + rx2 * (1 - 2 * ry); ry2 * x <= rx2 * y; x++) {
      drawPixel(x0 + x, y0 + y, color);
      drawPixel(x0 - x, y0 + y, color);
      drawPixel(x0 - x, y0 - y, color);
      drawPixel(x0 + x, y0 - y, color);
      if (s >= 0) {
        s += fx2 * (1 - y);
        y--;
      }
      s += ry2 * ((4 * x) + 6);
    }
    for (x = rx, y = 0, s = 2 * rx2 + ry2 * (1 - 2 * rx); rx2 * y <= ry2 * x; y++) {
      drawPixel(x0 + x, y0 + y, color);
      drawPixel(x0 - x, y0 + y, color);
      drawPixel(x0 - x, y0 - y, color);
      drawPixel(x0 + x, y0 - y, color);
      if (s >= 0) {
        s += fy2 * (1 - x);
        x--;
      }
      s += rx2 * ((4 * y) + 6);
    }
  }

  void fillEllipse(int16_t x0, int16_t y0, int32_t rx, int32_t ry, uint16_t color) {
    if (rx < 2 || ry < 2) return;
    int32_t x, y;
    const int32_t rx2 = rx * rx;
    const int32_t ry2 = ry * ry;
    const int32_t fx2 = 4 * rx2;
    const int32_t fy2 = 4 * ry2;
    int32_t s;
    for (x = 0, y = ry, s = 2 * ry2 + rx2 * (1 - 2 * ry); ry2 * x <= rx2 * y; x++) {
      drawFastHLine(x0 - x, y0 - y, x + x + 1, color);
      drawFastHLine(x0 - x, y0 + y, x + x + 1, color);
      if (s >= 0) {
        s += fx2 * (1 - y);
        y--;
      }
      s += ry2 * ((4 * x) + 6);
    }
    for (x = rx, y = 0, s = 2 * rx2 + ry2 * (1 - 2 * rx); rx2 * y <= ry2 * x; y++) {
      drawFastHLine(x0 - x, y0 - y, x + x + 1, color);
      drawFastHLine(x0 - x, y0 + y, x + x + 1, color);
      if (s >= 0) {
        s += fy2 * (1 - x);
        x--;
      }
      s += rx2 * ((4 * y) + 6);
    }
  }

  void drawLine(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t color) {
    if (vpOoB_) return;
    const bool steep = absI32(y1 - y0) > absI32(x1 - x0);
    if (steep) {
      swapI32(x0, y0);
      swapI32(x1, y1);
    }
    if (x0 > x1) {
      swapI32(x0, x1);
      swapI32(y0, y1);
    }
    const int32_t dx = x1 - x0;
    const int32_t dy = absI32(y1 - y0);
    int32_t err = dx >> 1;
    const int32_t ystep = (y0 < y1) ? 1 : -1;
    int32_t xs = x0;
    int32_t dlen = 0;

    if (steep) {
      for (; x0 <= x1; x0++) {
        dlen++;
        err -= dy;
        if (err < 0) {
          if (dlen == 1) drawPixel(y0, xs, color);
          else drawFastVLine(y0, xs, dlen, color);
          dlen = 0;
          y0 += ystep;
          xs = x0 + 1;
          err += dx;
        }
      }
      if (dlen) drawFastVLine(y0, xs, dlen, color);
    } else {
      for (; x0 <= x1; x0++) {
        dlen++;
        err -= dy;
        if (err < 0) {
          if (dlen == 1) drawPixel(xs, y0, color);
          else drawFastHLine(xs, y0, dlen, color);
          dlen = 0;
          y0 += ystep;
          xs = x0 + 1;
          err += dx;
        }
      }
      if (dlen) drawFastHLine(xs, y0, dlen, color);
    }
  }

  void drawTriangle(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t color) {
    drawLine(x0, y0, x1, y1, color);
    drawLine(x1, y1, x2, y2, color);
    drawLine(x2, y2, x0, y0, color);
  }

  void fillTriangle(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t color) {
    int32_t a, b, y, last;
    if (y0 > y1) { swapI32(y0, y1); swapI32(x0, x1); }
    if (y1 > y2) { swapI32(y2, y1); swapI32(x2, x1); }
    if (y0 > y1) { swapI32(y0, y1); swapI32(x0, x1); }
    if (y0 == y2) {
      a = b = x0;
      if (x1 < a) a = x1;
      else if (x1 > b) b = x1;
      if (x2 < a) a = x2;
      else if (x2 > b) b = x2;
      drawFastHLine(a, y0, b - a + 1, color);
      return;
    }
    const int32_t dx01 = x1 - x0, dy01 = y1 - y0;
    const int32_t dx02 = x2 - x0, dy02 = y2 - y0;
    const int32_t dx12 = x2 - x1, dy12 = y2 - y1;
    int32_t sa = 0, sb = 0;
    last = (y1 == y2) ? y1 : (y1 - 1);
    for (y = y0; y <= last; y++) {
      a = x0 + sa / dy01;
      b = x0 + sb / dy02;
      sa += dx01;
      sb += dx02;
      if (a > b) swapI32(a, b);
      drawFastHLine(a, y, b - a + 1, color);
    }
    sa = dx12 * (y - y1);
    sb = dx02 * (y - y0);
    for (; y <= y2; y++) {
      a = x1 + sa / dy12;
      b = x0 + sb / dy02;
      sa += dx12;
      sb += dx02;
      if (a > b) swapI32(a, b);
      drawFastHLine(a, y, b - a + 1, color);
    }
  }

  void setTextFont(uint8_t f) { textfont = f ? f : 1; }
  void setTextSize(uint8_t s) { textsize = s ? s : 1; }
  void setTextColor(uint16_t fg) {
    textcolor = fg;
    textbgcolor = fg;
  }
  void setTextColor(uint16_t fg, uint16_t bg, bool /*fillBg*/ = false) {
    textcolor = fg;
    textbgcolor = bg;
  }
  void setTextDatum(uint8_t d) { textdatum = d; }
  uint8_t getTextDatum() const { return textdatum; }

  int16_t textWidth(const char* string, uint8_t font) const {
    if (!string) return 0;
    const uint8_t f = font ? font : textfont;
    const uint8_t sz = (f == 2 && textsize == 1) ? 2 : (textsize ? textsize : 1);
    int32_t len = 0;
    for (const char* p = string; *p; ++p) ++len;
    return static_cast<int16_t>(len * 6 * sz);
  }
  int16_t textWidth(const char* string) const { return textWidth(string, textfont); }

  int16_t fontHeight(int16_t font) const {
    const uint8_t f = font > 0 ? static_cast<uint8_t>(font) : textfont;
    const uint8_t sz = (f == 2 && textsize == 1) ? 2 : (textsize ? textsize : 1);
    return static_cast<int16_t>(8 * sz);
  }
  int16_t fontHeight() const { return fontHeight(textfont); }

  int16_t drawString(const char* text, int32_t x, int32_t y) {
    return drawString(text, x, y, textfont);
  }

  int16_t drawString(const char* text, int32_t x, int32_t y, uint8_t font) {
    if (!text || vpOoB_) return 0;
    const uint8_t f = font ? font : textfont;
    const uint8_t sz = (f == 2 && textsize == 1) ? 2 : (textsize ? textsize : 1);
    const int16_t w = textWidth(text, f);
    const int16_t h = fontHeight(f);

    if (textdatum % 3 == 1) x -= w / 2;
    else if (textdatum % 3 == 2) x -= w;
    if (textdatum >= 3 && textdatum <= 5) y -= h / 2;
    else if (textdatum >= 6) y -= h;

    if (abi_ && abi_->display_draw_text) {
      abi_->display_draw_text(text,
                              static_cast<int16_t>(x + xDatum_),
                              static_cast<int16_t>(y + yDatum_),
                              textcolor, textbgcolor, sz);
    }
    return w;
  }

  int16_t drawCentreString(const char* text, int32_t cx, int32_t y, uint8_t font = 0) {
    if (!text || vpOoB_) return 0;
    const uint8_t f = font ? font : textfont;
    const uint8_t sz = (f == 2 && textsize == 1) ? 2 : (textsize ? textsize : 1);
    if (abi_ && abi_->display_draw_centered_text) {
      abi_->display_draw_centered_text(text,
                                       static_cast<int16_t>(cx + xDatum_),
                                       static_cast<int16_t>(y + yDatum_),
                                       textcolor, textbgcolor, sz);
      return textWidth(text, f);
    }
    const uint8_t old = textdatum;
    textdatum = TC_DATUM;
    const int16_t w = drawString(text, cx, y, f);
    textdatum = old;
    return w;
  }

  int16_t drawRightString(const char* text, int32_t rx, int32_t y, uint8_t font = 0) {
    const uint8_t old = textdatum;
    textdatum = TR_DATUM;
    const int16_t w = drawString(text, rx, y, font ? font : textfont);
    textdatum = old;
    return w;
  }

 private:
  static int32_t absI32(int32_t v) { return v < 0 ? -v : v; }
  static void swapI32(int32_t& a, int32_t& b) {
    const int32_t t = a;
    a = b;
    b = t;
  }

  void drawCircleHelper(int32_t x0, int32_t y0, int32_t rr, uint8_t cornername, uint32_t color) {
    if (rr <= 0) return;
    int32_t f = 1 - rr;
    int32_t ddF_x = 1;
    int32_t ddF_y = -2 * rr;
    int32_t xe = 0;
    int32_t xs = 0;
    while (xe < rr--) {
      while (f < 0) {
        ++xe;
        f += (ddF_x += 2);
      }
      f += (ddF_y += 2);
      if (xe - xs == 1) {
        if (cornername & 0x1) { drawPixel(x0 - xe, y0 - rr, color); drawPixel(x0 - rr, y0 - xe, color); }
        if (cornername & 0x2) { drawPixel(x0 + rr, y0 - xe, color); drawPixel(x0 + xs + 1, y0 - rr, color); }
        if (cornername & 0x4) { drawPixel(x0 + xs + 1, y0 + rr, color); drawPixel(x0 + rr, y0 + xs + 1, color); }
        if (cornername & 0x8) { drawPixel(x0 - rr, y0 + xs + 1, color); drawPixel(x0 - xe, y0 + rr, color); }
      } else {
        const int32_t len = xe - xs++;
        if (cornername & 0x1) { drawFastHLine(x0 - xe, y0 - rr, len, color); drawFastVLine(x0 - rr, y0 - xe, len, color); }
        if (cornername & 0x2) { drawFastVLine(x0 + rr, y0 - xe, len, color); drawFastHLine(x0 + xs, y0 - rr, len, color); }
        if (cornername & 0x4) { drawFastHLine(x0 + xs, y0 + rr, len, color); drawFastVLine(x0 + rr, y0 + xs, len, color); }
        if (cornername & 0x8) { drawFastVLine(x0 - rr, y0 + xs, len, color); drawFastHLine(x0 - xe, y0 + rr, len, color); }
      }
      xs = xe;
    }
  }

  void fillCircleHelper(int32_t x0, int32_t y0, int32_t r, uint8_t cornername, int32_t delta, uint32_t color) {
    int32_t f = 1 - r;
    int32_t ddF_x = 1;
    int32_t ddF_y = -r - r;
    int32_t y = 0;
    delta++;
    while (y < r) {
      if (f >= 0) {
        if (cornername & 0x1) drawFastHLine(x0 - y, y0 + r, y + y + delta, color);
        if (cornername & 0x2) drawFastHLine(x0 - y, y0 - r, y + y + delta, color);
        r--;
        ddF_y += 2;
        f += ddF_y;
      }
      y++;
      ddF_x += 2;
      f += ddF_x;
      if (cornername & 0x1) drawFastHLine(x0 - r, y0 + y, r + r + delta, color);
      if (cornername & 0x2) drawFastHLine(x0 - r, y0 - y, r + r + delta, color);
    }
  }

  const KamiAppAbiV1* abi_ = nullptr;
  uint16_t* px_ = nullptr;
  int16_t w_ = 280;
  int16_t h_ = 240;
  int32_t vpX_ = 0;
  int32_t vpY_ = 0;
  int32_t vpW_ = 280;
  int32_t vpH_ = 240;
  int32_t xDatum_ = 0;
  int32_t yDatum_ = 0;
  int32_t xWidth_ = 280;
  int32_t yHeight_ = 240;
  bool vpDatum_ = false;
  bool vpOoB_ = false;
};

namespace ui {
namespace safe_area {

inline bool applies(KappCanvas& c) {
  return c.width() == kWidth && c.height() == kHeight;
}

namespace detail_draw {
inline int16_t paint(KappCanvas& c, const char* text, Box requested, uint8_t font, Region region) {
  const Box box = fitBox(requested, region);
  char fitted[160];
  const size_t length = strlen(text);
  size_t n = min(static_cast<int>(length), static_cast<int>(sizeof(fitted) - 1));
  memcpy(fitted, text, n);
  fitted[n] = 0;
  if (length > n || c.textWidth(fitted, font) > box.w) {
    n = min(static_cast<int>(n), static_cast<int>(sizeof(fitted) - 4));
    do {
      while (n && (static_cast<uint8_t>(text[n]) & 0xC0u) == 0x80u) --n;
      memcpy(fitted + n, "...", 4);
      if (c.textWidth(fitted, font) <= box.w) break;
      if (!n) { fitted[0] = 0; break; }
      --n;
    } while (true);
  }
  const uint8_t oldDatum = c.getTextDatum();
  c.setTextDatum(TL_DATUM);
  const int16_t result = c.drawString(fitted, box.x, box.y, font);
  c.setTextDatum(oldDatum);
  return result;
}
}  // namespace detail_draw

inline int16_t drawString(KappCanvas& c, const char* text, int x, int y,
                          uint8_t font = 0, Region region = Region::Content) {
  if (!text) text = "";
  if (!font) font = c.textfont;
  if (!applies(c)) return c.drawString(text, x, y, font);
  const int w = c.textWidth(text, font);
  const int h = c.fontHeight(font);
  const uint8_t datum = c.getTextDatum();
  if (datum % 3 == 1) x -= w / 2;
  else if (datum % 3 == 2) x -= w;
  if (datum >= 3 && datum <= 5) y -= h / 2;
  else if (datum >= 6) y -= h;
  return detail_draw::paint(c, text, {x, y, max(1, w), h}, font, region);
}

inline int16_t drawLabel(KappCanvas& c, const char* text, Box box, uint8_t datum,
                         uint8_t font = 0, Region region = Region::Content) {
  if (!text) text = "";
  if (!font) font = c.textfont;
  const uint8_t oldDatum = c.getTextDatum();
  c.setTextDatum(datum);
  const int w = c.textWidth(text, font);
  const int h = c.fontHeight(font);
  int x = box.x, y = box.y;
  if (datum % 3 == 1) x += box.w / 2;
  else if (datum % 3 == 2) x += box.w;
  if (datum >= 3 && datum <= 5) y += box.h / 2;
  else if (datum >= 6) y += box.h;
  int16_t result;
  if (!applies(c)) {
    result = c.drawString(text, x, y, font);
  } else {
    const int actualW = min(w, max(1, box.w));
    if (datum % 3 == 1) x -= actualW / 2;
    else if (datum % 3 == 2) x -= actualW;
    if (datum >= 3 && datum <= 5) y -= h / 2;
    else if (datum >= 6) y -= h;
    result = detail_draw::paint(c, text, {x, y, max(1, actualW), h}, font, region);
  }
  c.setTextDatum(oldDatum);
  return result;
}

inline int16_t drawCentreString(KappCanvas& c, const char* text, int x, int y, uint8_t font = 0) {
  const uint8_t old = c.getTextDatum();
  c.setTextDatum(TC_DATUM);
  const int16_t result = drawString(c, text, x, y, font);
  c.setTextDatum(old);
  return result;
}

inline int16_t drawRightString(KappCanvas& c, const char* text, int x, int y, uint8_t font = 0) {
  const uint8_t old = c.getTextDatum();
  c.setTextDatum(TR_DATUM);
  const int16_t result = drawString(c, text, x, y, font);
  c.setTextDatum(old);
  return result;
}

}  // namespace safe_area
}  // namespace ui

namespace kapp_ui {

// Exact tile grid geometry matching src/ui/scene.cpp:392-417.
inline void addTileGrid(KappCanvas& c,
                        int16_t rectX, int16_t rectY, int16_t rectW, int16_t rectH,
                        const uint16_t* tileColors,
                        uint8_t tileCols, uint8_t tileRows, uint8_t tileGap,
                        uint16_t emptyColor, uint16_t trackColor, bool filled = false) {
  if (!tileColors || tileCols == 0 || tileRows == 0) return;
  const int16_t cellW = rectW / tileCols;
  const int16_t cellH = rectH / tileRows;
  if (cellW <= 0 || cellH <= 0) return;

  if (filled) c.fillRect(rectX, rectY, rectW, rectH, emptyColor);

  const int16_t inset = tileGap;
  const uint16_t skipColor = trackColor;
  const uint16_t tileCount = static_cast<uint16_t>(tileCols) * tileRows;
  for (uint8_t row = 0; row < tileRows; ++row) {
    for (uint8_t col = 0; col < tileCols; ++col) {
      const uint16_t idx = static_cast<uint16_t>(row) * tileCols + col;
      if (idx >= tileCount) return;
      const uint16_t color = tileColors[idx];
      if (color == skipColor && !filled) continue;
      const uint16_t drawColor = (color == skipColor) ? emptyColor : color;
      const int16_t x = static_cast<int16_t>(rectX + col * cellW + inset);
      const int16_t y = static_cast<int16_t>(rectY + row * cellH + inset);
      const int16_t w = static_cast<int16_t>(cellW - inset * 2);
      const int16_t h = static_cast<int16_t>(cellH - inset * 2);
      if (w > 0 && h > 0) c.fillRect(x, y, w, h, drawColor);
    }
  }
}

}  // namespace kapp_ui

namespace kapp_sfx {

enum Wave : uint8_t {
  Square = 0,
  Sine = 1,
  Saw = 2,
  Noise = 3,
};

namespace detail {
template <typename T>
auto callPlayDef(const T* abi, uint8_t wave, float f0, float f1, float dur,
                 float vol, float atk, float dec, float a1, float a2, int)
    -> decltype(abi->sfx_play_def(wave, f0, f1, dur, vol, atk, dec, a1, a2), bool()) {
  if (!abi || abi->struct_size < offsetof(T, sfx_play_def) + sizeof(abi->sfx_play_def) ||
      !abi->sfx_play_def) {
    return false;
  }
  abi->sfx_play_def(wave, f0, f1, dur, vol, atk, dec, a1, a2);
  return true;
}

template <typename T>
bool callPlayDef(const T*, uint8_t, float, float, float, float, float, float, float, float, long) {
  return false;
}
}  // namespace detail

inline void playDef(const KamiAppAbiV1* abi,
                    uint8_t wave,
                    float freqStart,
                    float freqEnd,
                    float durationS,
                    float volume,
                    float attack,
                    float decay,
                    float arp1 = 0.0f,
                    float arp2 = 0.0f) {
  if (!abi) return;
  if (detail::callPlayDef(abi, wave, freqStart, freqEnd, durationS, volume, attack, decay, arp1, arp2, 0)) {
    return;
  }
  if (abi->sfx_tone) {
    const uint16_t f0 = freqStart > 1.0f ? static_cast<uint16_t>(freqStart) : 440u;
    const uint16_t f1 = freqEnd > 1.0f ? static_cast<uint16_t>(freqEnd) : f0;
    const uint16_t ms = durationS > 0.01f ? static_cast<uint16_t>(durationS * 1000.0f) : 10u;
    const float pctF = volume * 100.0f;
    const uint8_t pct = pctF < 0.0f ? 0u : (pctF > 100.0f ? 100u : static_cast<uint8_t>(pctF));
    abi->sfx_tone(f0, f1, ms, pct);
  }
}

}  // namespace kapp_sfx
