#include "ui/qr_code.h"
#include "ui/safe_area_draw.h"

namespace ui {

void renderQrCode(TFT_eSPI& tft, const uint8_t* qr, int x, int y, int px, uint16_t fg, uint16_t bg) {
    if (!qr || px <= 0) return;
    const int size = qrcodegen_getSize(qr);
    if (size <= 0) return;
    if (safe_area::applies(tft)) {
        auto box = safe_area::fitBox({x-3,y-3,size*px+6,size*px+6});
        px = min(px,(min(box.w,box.h)-6)/size);
        if (px < 1) return;
        box = safe_area::fitBox({x-3,y-3,size*px+6,size*px+6});
        x = box.x+3; y = box.y+3;
    }
    const int totalPx = size * px;
    tft.fillRect(x - 3, y - 3, totalPx + 6, totalPx + 6, bg);
    for (int my = 0; my < size; my++) {
        for (int mx = 0; mx < size; mx++) {
            const uint16_t col = qrcodegen_getModule(qr, mx, my) ? fg : bg;
            tft.fillRect(x + mx * px, y + my * px, px, px, col);
        }
    }
}

}  // namespace ui
