#pragma once
#include <stdint.h>
class TFT_eSPI;
namespace ui {
constexpr int kWifiIconSize = 22;
// Tier 1=dot only, 2=one arc, 3=two arcs, 4=all arcs; disconnected=muted slash.
void drawWifiIcon(TFT_eSPI& display, int16_t x, int16_t y, int8_t tier, bool connected,
                  uint16_t foreground, uint16_t background, bool transparent = false);
// Status-bar radio masks with the Wi-Fi palette rule (bit 4 = 30% muted ink).
// Hotspot: drawn in the Wi-Fi slot while Kami's own access point is up.
void drawHotspotIcon(TFT_eSPI& display, int16_t x, int16_t y,
                     uint16_t foreground, uint16_t background, bool transparent = false);
// Bluetooth rune, 10 x 22: full ink while the phone link is up, muted while a
// paired phone is not linked.
constexpr int kBluetoothIconWidth = 10;
void drawBluetoothIcon(TFT_eSPI& display, int16_t x, int16_t y, bool linked,
                       uint16_t foreground, uint16_t background, bool transparent = false);
}
