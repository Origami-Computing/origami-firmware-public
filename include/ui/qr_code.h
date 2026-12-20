#pragma once

#include <TB_TFT_eSPI.h>
#include <stdint.h>
#include "qrcodegen.h"

namespace ui {

/**
 * Render a pre-encoded qrcodegen QR code buffer onto `tft` as pixel-aligned filled squares.
 *
 * `qr`      — encoded qrcodegen buffer (from qrcodegen_encodeText / qrcodegen_encodeBinary).
 * `x`, `y`  — top-left corner of the QR matrix in pixels.
 * `px`      — size of each QR module in screen pixels (1 = 1:1, 3 = 3×3 per module, etc.).
 * `fg`      — module colour (dark squares). Typically kUiFg.
 * `bg`      — background colour (light squares + quiet-zone border). Typically kUiBg.
 *
 * Draws a 3-pixel quiet-zone border around the matrix in `bg`, then fills each
 * module cell with `fg` or `bg`. Total rendered area is (size * px + 6) px square.
 */
void renderQrCode(TFT_eSPI& tft, const uint8_t* qr, int x, int y, int px, uint16_t fg, uint16_t bg);

}  // namespace ui
