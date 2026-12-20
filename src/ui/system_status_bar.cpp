#include "ui/system_status_bar.h"

#include <Arduino.h>

#include "config/ui_layout.h"
#include "config/ui_theme.h"
#include "services/automation.h"
#include "core/board_time.h"
#include "hal/hal_power.h"
#include "hal/hal_wifi.h"
#include "ui/text_field.h"
#include "ui/alpha_bitmap.h"
#include "assets/battery_icon.h"
#include "assets/wifi_icons.h"
#include "ui/wifi_icon.h"
#include "ui/wifi_connecting_animation.h"
#include "ui/status_bar_palette.h"
#include "hal/hal_display.h"
#include "ui/safe_area_draw.h"
#include "ui/battery_indicator.h"
#include "ui/instrument_text.h"
#include "ui/proportional_text.h"
#include "ui/rounded_fill.h"
#include "services/battery_alerts.h"
#include "services/device_fs.h"
#include "services/uploads.h"
#include "services/photo_upload_backlog.h"
#include "services/phone_link.h"

#include <TB_TFT_eSPI.h>
#include <string.h>
#include <esp_heap_caps.h>

namespace ui {

namespace {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
bool s_batteryPreview=false;
int s_batteryPreviewPower=0;
uint8_t s_boltAlpha=255; bool s_shownCharging=false;
uint8_t s_batteryPreviewPercent=255, s_batteryShownPercent=255;
int s_batteryPreviewPhase=-1;
uint32_t s_batteryPreviewStarted=0, s_batteryShownMs=0;
bool s_batteryShownExternal=false;
uint16_t s_batteryShownOutline=0, s_batteryShownFill=0;
int s_batteryX=0,s_batteryY=0;
#endif
uint32_t batteryAnimationTime() {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if(s_batteryPreview && s_batteryPreviewPhase>=0)
    return s_batteryPreviewPhase*ui::battery::kFlashHalfMs;
#endif
  return millis();
}
hal::power::Status batteryStatusForPaint() {
  auto p=hal::power::read();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if(s_batteryPreview && uint32_t(millis()-s_batteryPreviewStarted)>=120000) { s_batteryPreview=false; services::battery_alerts::setPreview(-1,0,false); }
  if(s_batteryPreview) {
    p.battery_percent=s_batteryPreviewPercent;
    p.charger=s_batteryPreviewPower==1 ? hal::power::ChargerState::Charging : s_batteryPreviewPower==2 ? hal::power::ChargerState::Done : hal::power::ChargerState::Off;
  }
#endif
  return p;
}
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
void battery::setPreview(int percent,int power,int phase,bool audio) {
  services::battery_alerts::setPreview(percent,power,audio);
  s_batteryPreview=percent>=0;
  s_batteryPreviewPercent=uint8_t(percent);
  s_batteryPreviewPower=power;
  s_batteryPreviewPhase=phase;
  s_batteryPreviewStarted=millis();
}
void battery::printPreviewStatus() {
  Serial.printf("[battery-icon] preview=%d percent=%u external=%d outline=%04x fill=%04x ms=%lu x=%d y=%d sound=enabled\n",
    s_batteryPreview,s_batteryShownPercent,s_batteryShownExternal,s_batteryShownOutline,s_batteryShownFill,(unsigned long)s_batteryShownMs,s_batteryX,s_batteryY);
  const auto cues=services::battery_alerts::diagnostics();
  Serial.printf("[battery-cues] low=%lu plug=%lu skipped=%lu frames=%lu charging=%d alpha=%u fixtureAudio=%d volume=%d\n",
    (unsigned long)cues.low,(unsigned long)cues.plug,(unsigned long)cues.skipped,
    (unsigned long)cues.frames,s_shownCharging,s_boltAlpha,cues.fixtureAudio,cues.volume);
}
#endif

/** Instant RSSI tier from driver (disconnected → 0). */
static int8_t wifiTierRawFromEnv() {
  if (!hal::wifi::connected()) return 0;
  int8_t rssi = hal::wifi::rssi();
  if (rssi > 0) return 4;
  if (rssi == 0) return 3;
  if (rssi >= -55) return 4;
  if (rssi >= -67) return 3;
  if (rssi >= -78) return 2;
  return 1;
}

// One animation clock for normal chrome and direct-to-panel overlays. No radio
// mutations here: wifi_mgr owns the join/retry lifecycle.
static int8_t wifiTierForPaint(bool connected, uint32_t now, int8_t connectedTier) {
  static bool animating = false;
  static uint32_t started = 0;
  const bool connecting = !connected && hal::wifi::connecting();
  if (connecting && !animating) started = now;
  animating = connecting;
  return connected ? connectedTier : connecting ? wifiConnectingTier(now - started) : 0;
}

// Per-item upload progress: a 31 x 3 px meter under the cloud and badge.
// kSyncProgressNone hides it; otherwise the value is filled pixels (0..31).
static constexpr uint8_t kSyncProgressNone = 0xFF, kSyncProgressWidth = 31;

// The battery's charging bolt, 7 x 9. Shared by the battery painter and the
// "videos wait for a charger" cloud so both show the same mark.
static const uint8_t kBoltBitmap[9] = {0x0C,0x1C,0x18,0x30,0x7E,0x0C,0x18,0x10,0x20};
static void drawBolt(TFT_eSPI& tft, int x, int y, uint16_t ink) {
  for (int row = 0; row < 9; ++row)
    for (int col = 0; col < 7; ++col)
      if (kBoltBitmap[row] & (1 << (6 - col))) tft.drawPixel(x + col, y + row, ink);
}

// Held videos, 10 x 5 from its top-left: 6 x 5 body, 1 px gap, a 1 x 3 neck
// and a 2 x 5 lens.
static void drawCamcorder(TFT_eSPI& tft, int x, int y, uint16_t ink) {
  tft.fillRect(x, y, 6, 5, ink);
  tft.fillRect(x + 7, y + 1, 1, 3, ink);
  tft.fillRect(x + 8, y, 2, 5, ink);
}

// Left-strip geometry from the real safe area: [Wi-Fi][4 px][rune][4 px][cloud].
// The Wi-Fi slot is fitted past the case corner (x=24 on the rev-4 opening).
// Without a phone the cloud keeps its familiar cx=64; with the rune it starts
// 4 px after the rune (cloud ink spans cx-10..cx+11).
struct RadioLayout { int wifiX, wifiY, runeX, syncCx, syncCy; };
static RadioLayout radioLayout(int barH, bool rune) {
  const auto safe = ui::safe_area::contentBoundary();
  const int centredTop = (safe.y + barH - kWifiIconSize) / 2;
  const auto wifi = ui::safe_area::fitBox({kScreenInsetX, centredTop > safe.y ? centredTop : safe.y,
                                           kWifiIconSize, kWifiIconSize}, ui::safe_area::Region::Screen);
  RadioLayout layout{wifi.x, wifi.y, wifi.x + kWifiIconSize + 4, 64, (safe.y + barH) / 2};
  const int afterRune = layout.runeX + kBluetoothIconWidth + 4 + 10;
  if (rune && afterRune > layout.syncCx) layout.syncCx = afterRune;
  return layout;
}

static void drawSyncProgress(TFT_eSPI& tft, int cx, int cy, uint8_t filled, bool blocked) {
  if (filled == kSyncProgressNone) return;
  constexpr uint16_t kTrack = 0xEF5D, kFill = 0x1B5F, kFillBlocked = 0x94B2;
  tft.fillRect(cx - 10, cy + 13, kSyncProgressWidth, 3, kTrack);
  if (filled) tft.fillRect(cx - 10, cy + 13, filled, 3, blocked ? kFillBlocked : kFill);
}

// Counts of 1000 or more read "1k+"; a four-character "999+" would run into
// the clock's opaque cell box, which starts at x=109 for every time format.
static constexpr uint16_t kSyncCountCap = 1000;
// Everything the sync glyph draws ends by this x; the clock field starts at
// kSyncFieldRight (108), one pixel before the clock cell.
static constexpr int kSyncInkRight = 106;

// Count capsule: 15 px tall, its left cap where the one-digit circle sits.
// Wider labels grow it rightward ("999" ends at x=106, "1k+" at x=99 with the
// cloud at cx=64). Glyph bounds of the 12 px digits equal their ink, so the
// label is centred on its ink with 5 px either side rather than on its advance
// box. When the cloud sits after the Bluetooth rune the capsule must still end
// by kSyncInkRight: it first slides left (never past minLeft, which keeps the
// arrow clear), then counts over 99 read "99+" with tighter side padding.
static int drawSyncCountCapsule(TFT_eSPI& tft, int left, int minLeft, int cy, uint16_t count, uint16_t color) {
  constexpr int kPx = 12, kRadius = 7, kPad = 5, kHeight = 2 * kRadius + 1;
  char label[6];
  int inkLeft = 0, inkWidth = 0;
  auto measure = [&](const char* text) {
    unsigned advance = 0;
    int inkRight = 0;
    for (const char* p = text; *p; ++p) {
      const auto& g = ui::proportional::glyph(*p, kPx);
      const int x = int((advance + 32) / 64) + g.x;
      if (p == text) inkLeft = x;
      inkRight = x + g.w;
      advance += g.advance;
    }
    inkWidth = inkRight - inkLeft;
  };
  auto widthFor = [&](int pad) { return inkWidth + 2 * pad > kHeight ? inkWidth + 2 * pad : kHeight; };
  if (count >= kSyncCountCap) strcpy(label, "1k+");
  else snprintf(label, sizeof(label), "%u", static_cast<unsigned>(count));
  measure(label);
  int width = widthFor(kPad);
  const int room = kSyncInkRight - minLeft + 1;
  if (left + width - 1 > kSyncInkRight) {
    if (width > room && count > 99) { strcpy(label, "99+"); measure(label); }
    int pad = kPad;
    while (widthFor(pad) > room && pad > 1) --pad;
    width = widthFor(pad);
    left = kSyncInkRight - width + 1 < minLeft ? minLeft : kSyncInkRight - width + 1;
  }
  tft.fillCircle(left + kRadius, cy, kRadius, color);
  tft.fillCircle(left + width - 1 - kRadius, cy, kRadius, color);
  tft.fillRect(left + kRadius, cy - kRadius, width - 2 * kRadius, kHeight, color);
  const int inkHeight = ui::proportional::height(label, kPx);
  ui::proportional::text(tft, label, left + (width - inkWidth) / 2 - inkLeft,
                         cy - kRadius + (kHeight - inkHeight) / 2, kPx, 0xFFFF, color);
  return left + width - 1;
}

// Sync directions: 0 hidden, 1 upload, 2 download, 3 blocked, 4 no account,
// 5 videos wait for Wi-Fi, 6 videos wait for a charger. Grey (5, 6) means held
// by policy; red (3) alone means nothing can advance.
static constexpr uint8_t kSyncBlocked = 3, kSyncNoAccount = 4, kSyncHeldWifi = 5, kSyncHeldCharger = 6;
static constexpr uint16_t kSyncHeldCloud = 0x8410, kSyncHeldCapsule = 0x7BEF;

// No-account badge (design G4): grey person, 2 px red strike in a white channel.
static void drawNoAccountBadge(TFT_eSPI& tft, int bx, int by) {
  static const uint8_t kPerson[8] = {0x38, 0x7C, 0x7C, 0x38, 0x00, 0x7C, 0xFE, 0xFE};
  tft.fillCircle(bx, by, 7, 0x7BEF);
  for (int y = 0; y < 8; ++y)
    for (int x = 0; x < 7; ++x)
      if (kPerson[y] & (0x80 >> x)) tft.drawPixel(bx - 3 + x, by - 4 + y, 0xFFFF);
  auto diagonal = [&](int offset, uint16_t color) {
    tft.drawLine(bx - 5, by - 5 + offset, bx + 5, by + 5 + offset, color);
  };
  diagonal(-1, 0xFFFF);
  diagonal(2, 0xFFFF);
  diagonal(0, 0xE986);
  diagonal(1, 0xE986);
}

// A cloud with one directional arrow and a blue count capsule. The cloud stays
// still; sequential dots travel toward the transfer arrowhead. Signed out, a grey
// closed cloud carries the no-account badge instead, with no count. Held videos
// (only) show a grey closed cloud holding a camcorder (waiting for Wi-Fi) or the
// battery bolt (waiting for a charger) and a grey capsule with the held count.
// heldMark: items are moving while videos are held; a grey camcorder follows
// the blue capsule when it still ends by kSyncInkRight (one-digit counts).
static void drawSyncGlyph(TFT_eSPI& tft, int cx, int cy, uint8_t frame,
                          uint8_t direction, uint16_t count, uint16_t ink,
                          uint8_t progress = kSyncProgressNone, bool heldMark = false) {
  const bool noAccount = direction == kSyncNoAccount;
  const bool held = direction == kSyncHeldWifi || direction == kSyncHeldCharger;
  if (!count && !noAccount) return;
  auto boldLine = [&](int x0,int y0,int x1,int y1,uint16_t color) {
    for(int dy=0;dy<2;++dy) for(int dx=0;dx<2;++dx)
      tft.drawLine(x0+dx,y0+dy,x1+dx,y1+dy,color);
  };
  const bool blocked = direction == kSyncBlocked;
  const uint16_t badgeColor = blocked ? 0xF800 : 0x1B5F;
  if (noAccount || held) ink = kSyncHeldCloud;
  // Wi-Fi-width cloud with an open base for the transfer arrow.
  boldLine(cx-3,cy+3,cx-8,cy+3,ink);
  boldLine(cx-8,cy+3,cx-10,cy+1,ink);
  boldLine(cx-10,cy+1,cx-10,cy-3,ink);
  boldLine(cx-10,cy-3,cx-8,cy-5,ink);
  boldLine(cx-8,cy-5,cx-5,cy-6,ink);
  boldLine(cx-5,cy-6,cx-3,cy-9,ink);
  boldLine(cx-3,cy-9,cx+0,cy-10,ink);
  boldLine(cx+0,cy-10,cx+3,cy-9,ink);
  boldLine(cx+3,cy-9,cx+5,cy-6,ink);
  boldLine(cx+5,cy-6,cx+7,cy-5,ink);
  boldLine(cx+7,cy-5,cx+10,cy-2,ink);
  boldLine(cx+10,cy-2,cx+10,cy+0,ink);
  if (blocked || noAccount || held) {
    boldLine(cx-3,cy+3,cx+10,cy+3,ink);
    boldLine(cx+10,cy+0,cx+10,cy+3,ink);
  }
  if (noAccount) {
    drawNoAccountBadge(tft, cx + 13, cy + 5);
    return;
  }
  if (held) {
    // Centred on the cloud interior's centroid (cx + 0.5, cy - 1.7).
    if (direction == kSyncHeldCharger) drawBolt(tft, cx - 3, cy - 7, kSyncHeldCloud);
    else drawCamcorder(tft, cx - 4, cy - 4, kSyncHeldCloud);
    drawSyncCountCapsule(tft, cx + 6, cx + 5, cy + 5, count, kSyncHeldCapsule);
    return;
  }
  // Dots, then shaft, then arrowhead; hold the completed arrow.
  const int phase = frame % 16;
  const bool fullArrow = phase >= 6;
  const int dots = phase / 2 + 1;
  const int ax = cx;
  if (direction == 1 || direction == 2) {
    if (fullArrow) tft.fillRect(ax, cy-5, 2, direction == 2 ? 15 : 12, ink);
    else for (int i = 0; i < dots; ++i) {
      const int y = direction == 2 ? cy - 5 + i * 4 : cy + 5 - i * 4;
      tft.fillRect(ax, y, 2, 2, ink);
    }
    const int tip = direction == 2 ? cy + 9 : cy - 5;
    const int wing = direction == 2 ? tip - 3 : tip + 3;
    if (phase >= 8) {
      boldLine(ax-3,wing,ax,tip,ink);
      boldLine(ax,tip,ax+3,wing,ink);
    }
  }
  drawSyncProgress(tft, cx, cy, progress, blocked);
  const int right = drawSyncCountCapsule(tft, cx + 6, cx + 5, cy + 5, count, badgeColor);
  const int markLeft = right + 5;  // 4 px gap
  if (heldMark && !blocked && markLeft + 9 <= kSyncInkRight)
    drawCamcorder(tft, markLeft, cy + 3, kSyncHeldCloud);
}


void SystemStatusBar::service(uint32_t millis_now) {
  core::time::service(millis_now);

}

void SystemStatusBar::invalidate() {
  force_repaint_ = true;
}

void SystemStatusBar::setBackgroundColor(uint16_t color) {
  if (background_color_ == color) return;
  background_color_ = color;
  force_repaint_ = true;
}

static ui::TextField s_clockField;
enum BarPart : uint8_t { WifiPart = 1, BatteryPart = 2, ClockPart = 4, AllParts = 7 };
// Retained field boundaries: radio + sync [0, 108), clock [108, 186), battery
// [186, 280). The sync glyph ends by x=106 and the clock cell starts at 109 for
// every HH:MM, so a clock-only repaint never erases a capsule or held mark.
static constexpr int kSyncFieldRight = 108, kBatteryFieldLeft = 186;

static void paintClockCentered(TFT_eSPI& tft, int w, int barH, const char* clockBuf, uint16_t fgInk,
                               uint16_t barBg) {
  const auto safe = safe_area::contentBoundary();
  s_clockField.style(1, 2, MC_DATUM, fgInk, barBg).at(safe.x+safe.w/2, (safe.y+barH)/2);
  // An unsynchronized clock is unavailable, not invisible. Keep the same
  // full-contrast, fixed-width field without inventing a time or arming alarms.
  s_clockField.draw(tft, clockBuf && clockBuf[0] ? clockBuf : "--:--");
}

// Draw the wifi/ble/battery/clock glyphs (each with an opaque `barBg` so it stays
// readable over any background). Shared by paint() and paintContentOverlay().
static void drawBarGlyphs(TFT_eSPI& tft, int w, int barH, uint8_t segs, uint8_t percent, bool estimated, bool ext, bool charging,
                          const char* clockBuf, int8_t wifiTierPaint, bool wifiConn,
                          uint8_t phone, bool hotspot, bool redAlertBar, uint16_t syncCount,
                          uint8_t syncDirection, uint8_t syncFrame, uint8_t syncProgress, bool syncHeldMark,
                          uint16_t barBg, bool transparentClock = false, uint8_t parts = AllParts) {
  const uint16_t ink=statusBarInk(barBg);
  const auto safe = safe_area::contentBoundary();
  if (parts & WifiPart) {
    using Presence = services::phone_link::Presence;
    const bool rune = phone != uint8_t(Presence::None);
    const RadioLayout layout = radioLayout(barH, rune);
    // Kami's own access point replaces the Wi-Fi arcs in the same slot.
    if (hotspot) drawHotspotIcon(tft,layout.wifiX,layout.wifiY,ink,barBg,transparentClock);
    else drawWifiIcon(tft,layout.wifiX,layout.wifiY,wifiTierPaint,wifiConn || wifiTierPaint > 0,ink,barBg,transparentClock);
    // Bluetooth rune 4 px after the Wi-Fi slot: full ink while the phone link is
    // up, muted while a paired phone is not linked, absent with no phone.
    if (rune)
      drawBluetoothIcon(tft,layout.runeX,layout.wifiY,phone == uint8_t(Presence::Linked),ink,barBg,transparentClock);
    drawSyncGlyph(tft, layout.syncCx, layout.syncCy, syncFrame, syncDirection, syncCount, ink, syncProgress, syncHeldMark);
  }
  if (parts & BatteryPart) {
    const int bw=assets::battery_icon::kWidth,bh=assets::battery_icon::kHeight;
    const auto battery = safe_area::fitBox({w-kScreenInsetX-bw,(safe.y+barH-bh)/2,bw,bh},safe_area::Region::Screen);
    const int bx=battery.x,by=battery.y;
    const bool critical = ui::battery::critical(percent) && !ext;
    const bool black = ui::battery::blackPhase(percent,ext,batteryAnimationTime());
    const uint16_t outline = critical ? (black ? 0x0000 : ui::battery::kRed) : ink;
    const uint16_t fill = critical ? outline : ui::battery::color(percent);
    // Preserve the existing alpha-mask geometry and proportional fill in both phases.
    drawAlphaBitmap(tft,bx,by,bw,bh,assets::battery_icon::kAlpha4,bw,bh,outline,barBg,false);
    tft.fillRect(bx+ui::battery::kFillX,by+ui::battery::kFillY,
                 ui::battery::kFillW,ui::battery::kFillH,0xFFFF);
    tft.fillRect(bx+ui::battery::kFillX,by+ui::battery::kFillY,
                 ui::battery::fillWidth(percent),ui::battery::kFillH,fill);
    // Reserve/clear the bolt area even when unplugged, including overlay paints.
    tft.fillRect(bx-12,by+7,9,11,barBg);
    const uint16_t boltInk=ui::battery::blend(ink,barBg,ui::battery::boltAlpha(ext,batteryAnimationTime()));
    if (ext) drawBolt(tft,bx-12,by+8,boltInk);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    s_boltAlpha=ui::battery::boltAlpha(ext,batteryAnimationTime()); s_shownCharging=charging;
    s_batteryShownPercent=percent; s_batteryShownExternal=ext;
    s_batteryShownOutline=outline; s_batteryShownFill=fill;
    s_batteryShownMs=millis(); s_batteryX=bx; s_batteryY=by;
#endif
    char value[5];
    if(percent<=100) snprintf(value,sizeof(value),"%u%%",(unsigned)percent);
    else strcpy(value,"--%");
    tft.setTextFont(1);
    tft.setTextSize(1);
    tft.setTextWrap(false,false);
    tft.setTextDatum(MC_DATUM);
    // Transparent text keeps the proportional fill visible behind the number.
    tft.setTextColor(critical ? outline : 0x0000);
    #ifdef ORIGAMI_INSTRUMENT_FONT
      const auto& face=instrument::battery;
      ui::instrument_text::text(tft,value,
          bx+assets::battery_icon::kTextCenterX-ui::instrument_text::width(value,face)/2,
          by+(bh-face.height)/2,face,critical?outline:0x0000);
#else
      tft.drawString(value,bx+assets::battery_icon::kTextCenterX,by+bh/2);
#endif
  }
  if (parts & ClockPart) {
    s_clockField.invalidate();
    if (transparentClock) {
      tft.setTextSize(2);
      tft.setTextColor(ink);
      tft.drawString(clockBuf && clockBuf[0] ? clockBuf : "--:--",safe.x+safe.w/2,(safe.y+barH)/2);
    } else paintClockCentered(tft,w,barH,clockBuf,ink,barBg);
  }
  tft.setTextDatum(TL_DATUM);
  tft.setTextSize(1);
}

struct SyncIndicatorState { uint16_t count = 0; uint8_t direction = 0, frame = 0, progress = kSyncProgressNone; bool heldMark = false; };

#ifdef ORIGAMI_DEV_SERIAL_INPUT
namespace {
struct SyncFixture { uint16_t count = 0; uint32_t sent = 0, total = 0, started = 0; bool blocked = false; } s_syncFixture;
}
void SystemStatusBar::setSyncFixture(uint16_t count, uint32_t sent, uint32_t total, bool blocked) {
  s_syncFixture.count = count; s_syncFixture.sent = sent; s_syncFixture.total = total;
  s_syncFixture.started = millis(); s_syncFixture.blocked = blocked;
}

namespace {
// Bench proof only: one copy of the strip exactly as composed for the panel.
uint16_t* s_capture = nullptr;
volatile bool s_captureWanted = false, s_captureReady = false;
void captureStrip(TFT_eSprite& surface) {
  if (!s_captureWanted || !s_capture) return;
  for (int y = 0; y < kSystemStatusBarH; ++y)
    for (int x = 0; x < 280; ++x) s_capture[y * 280 + x] = surface.readPixel(x, y);
  s_captureWanted = false;
  s_captureReady = true;
}
void captureIfCanvas(TFT_eSPI& target) {
  if (&target == static_cast<TFT_eSPI*>(&hal::display::canvas())) captureStrip(hal::display::canvas());
}
}
void SystemStatusBar::requestCapture() {
  if (!s_capture)
    s_capture = static_cast<uint16_t*>(heap_caps_malloc(280 * kSystemStatusBarH * sizeof(uint16_t),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  s_captureReady = false;
  s_captureWanted = s_capture != nullptr;
}
const uint16_t* SystemStatusBar::capturedStrip() { return s_captureReady ? s_capture : nullptr; }
#endif

// Quantised to meter pixels so a slow upload repaints once per visible step.
static uint8_t syncProgressPixels(const UploadQueue* queue) {
  if (!queue) return kSyncProgressNone;
  const auto progress = queue->itemProgress();
  if (!progress.valid || !progress.total) return kSyncProgressNone;
  return static_cast<uint8_t>(uint64_t(progress.sent) * kSyncProgressWidth / progress.total);
}

// The whole appearance rule, from one observation of its inputs. Pure, so the
// live path and the bench rule fixture paint through identical decisions.
// `routing` is what services::uploads publishes: the route items can take now
// and whether videos are held by policy (no Wi-Fi/hotspot, or low on battery).
static SyncIndicatorState syncStateFrom(bool accountLinked, services::uploads::Routing routing,
                                        const services::device_fs::SyncStatus& fileSync,
                                        const UploadQueue::Counts& uploads, uint32_t photoPending,
                                        uint8_t progress, uint32_t now) {
  using services::uploads::Route;
  using services::uploads::VideoHold;
  SyncIndicatorState state;
  // Signed out there is nothing to sync to: no count, arrow or meter, whatever is
  // on the card or still queued (paused) from before sign-out.
  if (!accountLinked) {
    state.direction = kSyncNoAccount;
    return state;
  }
  const uint32_t total = fileSync.remaining + uploads.total - uploads.photos + photoPending;
  state.count = total > kSyncCountCap ? kSyncCountCap : static_cast<uint16_t>(total);
  if (!state.count) return state;
  // Held videos wait by policy. They are grey, never red: alone they show the
  // held cloud; beside moving items they add a grey mark to the blue capsule.
  const uint32_t heldVideos = routing.videoHold == VideoHold::None ? 0u
      : static_cast<uint32_t>(uploads.videos) < total ? static_cast<uint32_t>(uploads.videos) : total;
  if (heldVideos == total) {
    state.direction = routing.videoHold == VideoHold::Charger ? kSyncHeldCharger : kSyncHeldWifi;
    return state;
  }
  state.progress = progress;
  // Red means the sync cannot advance on any route, not that something once
  // went wrong. A failed or retrying item stays queued while later items upload,
  // so the badge stays blue until every remaining item is offline, failed or
  // retrying. Web-file sync and videos need Wi-Fi (published separately from the
  // route: a relaying phone is preferred even on Wi-Fi). On the phone route the
  // phone claims any due photo or voice note, including ones that failed on
  // Wi-Fi before, so their old errors do not block it.
  const bool wifi = routing.wifi || routing.route == Route::Wifi;
  const bool phone = routing.route == Route::Phone;
  const bool route = wifi || phone || routing.route == Route::Hotspot;
  const bool fileSyncCanAdvance = wifi && fileSync.ok && fileSync.remaining;
  // An upload in flight is progress, even a retry of an item that failed before
  // (it stays counted as stalled until it succeeds).
  const int movablePending = uploads.pending - static_cast<int>(heldVideos);
  const int phonePending = uploads.pending - uploads.videos;
  const bool queueCanAdvance = uploads.active > 0 || (phone && phonePending > 0) ||
                               ((wifi || routing.route == Route::Hotspot) && movablePending > uploads.stalled);
  // Backlog photos not yet admitted can only enter while a queue slot is free.
  const bool backlogCanAdvance = photoPending > static_cast<uint32_t>(uploads.photos) &&
                                 uploads.total < UPLOAD_QUEUE_CAPACITY;
  if (!route || !(fileSyncCanAdvance || queueCanAdvance || backlogCanAdvance)) {
    state.direction = kSyncBlocked; // Closed cloud, red badge, no arrow.
    return state;
  }
  if (heldVideos) {
    const uint32_t moving = total - heldVideos;
    state.count = moving > kSyncCountCap ? kSyncCountCap : static_cast<uint16_t>(moving);
    state.heldMark = true;
  }
  state.frame = 15; // Queued work holds the complete arrow.
  const auto fileDirection = fileSyncCanAdvance ? fileSync.direction : services::device_fs::SyncStatus::Direction::None;
  state.direction = fileDirection == services::device_fs::SyncStatus::Direction::Upload ? 1
      : fileDirection == services::device_fs::SyncStatus::Direction::Download ? 2
      : uploads.active || uploads.pending || photoPending ? 1 : 0;
  if ((fileSync.active && fileDirection != services::device_fs::SyncStatus::Direction::None) || uploads.active)
    state.frame = static_cast<uint8_t>((now / 100u) % 32u);
  return state;
}

#ifdef ORIGAMI_DEV_SERIAL_INPUT
namespace {
// Bench rule fixture: substitutes the observed inputs, never the decision.
struct SyncRuleFixture { bool on = false, linked = true; services::uploads::Routing routing{}; UploadQueue::Counts counts{}; uint8_t progress = kSyncProgressNone; uint32_t started = 0; } s_syncRule;
}
void SystemStatusBar::setSyncRuleFixture(bool on, bool linked, bool wifi, int pending, int active,
                                         int stalled, int failed, uint8_t progress,
                                         int videos, bool phone, bool charger) {
  using services::uploads::Route;
  using services::uploads::VideoHold;
  s_syncRule = SyncRuleFixture{};
  s_syncRule.on = on; s_syncRule.linked = linked;
  // Same derivation as services::uploads::serviceUi, from the fixture's facts.
  s_syncRule.routing.route = phone ? Route::Phone : wifi ? Route::Wifi : Route::None;
  s_syncRule.routing.wifi = wifi;
  s_syncRule.routing.videoHold = !wifi ? VideoHold::Wifi : charger ? VideoHold::Charger : VideoHold::None;
  s_syncRule.counts.videos = videos;
  s_syncRule.progress = progress; s_syncRule.started = millis();
  s_syncRule.counts.pending = pending; s_syncRule.counts.active = active;
  s_syncRule.counts.stalled = stalled; s_syncRule.counts.failed = failed;
  s_syncRule.counts.total = pending + active + failed;
}
#endif

static SyncIndicatorState syncIndicatorState(services::uploads::Routing routing, uint32_t now) {
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  if (s_syncFixture.count && uint32_t(now - s_syncFixture.started) >= 120000u) s_syncFixture.count = 0;
  if (s_syncFixture.count) {
    SyncIndicatorState fixture;
    fixture.count = s_syncFixture.count;
    fixture.direction = s_syncFixture.blocked ? 3 : 1;
    fixture.frame = s_syncFixture.blocked ? 0 : static_cast<uint8_t>((now / 100u) % 32u);
    if (s_syncFixture.total)
      fixture.progress = static_cast<uint8_t>(uint64_t(s_syncFixture.sent) * kSyncProgressWidth / s_syncFixture.total);
    return fixture;
  }
  if (s_syncRule.on && uint32_t(now - s_syncRule.started) >= 120000u) s_syncRule.on = false;
  if (s_syncRule.on) {
    services::device_fs::SyncStatus idle{};
    idle.ok = true;
    return syncStateFrom(s_syncRule.linked, s_syncRule.routing, idle, s_syncRule.counts, 0,
                         s_syncRule.progress, now);
  }
#endif
  services::device_fs::SyncStatus fileSync;
  services::device_fs::getSyncStatus(fileSync);
  const auto* uploadQueue = services::uploads::readyQueue();
  const auto uploads = uploadQueue ? uploadQueue->counts() : UploadQueue::Counts{};
  return syncStateFrom(services::uploads::accountLinked(), routing, fileSync, uploads,
                       services::photo_upload_backlog::pending(uploads),
                       syncProgressPixels(uploadQueue), now);
}

bool SystemStatusBar::paint(TFT_eSPI& tft) {

  static bool sLastWifiConn = false;
  static int8_t sWifiShownTier    = -1;
  static int8_t sWifiCandidateTier = -1;
  static uint32_t sWifiTierSinceMs = 0;

  constexpr uint32_t kWifiTierHoldMs = 520;

  hal::power::Status p = batteryStatusForPaint();
  uint8_t segs = hal::power::batterySegments(p);
  bool ext = hal::power::externalPowerPresent(p);
  char clockBuf[8];
  core::time::formatClockHHMM(clockBuf, sizeof(clockBuf));
  const bool wifiConn = hal::wifi::connected();
  const uint8_t phone = uint8_t(services::phone_link::presence());
  const auto routing = services::uploads::routing();
  const bool hotspot = routing.route == services::uploads::Route::Hotspot;
  const auto sync = syncIndicatorState(routing, millis());
  const bool redAlertBar = services::automation::activeAlertUsesRedStatusBar();

  const int8_t measuredTier = wifiTierRawFromEnv();
  const uint32_t paintMs = millis();
  const uint8_t boltAlpha=ui::battery::boltAlpha(ext,batteryAnimationTime());
  const bool batteryDim = ui::battery::blackPhase(p.battery_percent,ext,batteryAnimationTime());

  if (!wifiConn) {
    sWifiShownTier    = 0;
    sWifiCandidateTier = -1;
  } else {
    if (sWifiShownTier <= 0) sWifiShownTier = measuredTier;
    if (measuredTier == sWifiShownTier) {
      sWifiCandidateTier = measuredTier;
      sWifiTierSinceMs   = paintMs;
    } else {
      if (measuredTier != sWifiCandidateTier) {
        sWifiCandidateTier = measuredTier;
        sWifiTierSinceMs   = paintMs;
      } else if ((uint32_t)(paintMs - sWifiTierSinceMs) >= kWifiTierHoldMs) {
        sWifiShownTier = measuredTier;
      }
    }
  }

  const int8_t wifiTierPaint = wifiTierForPaint(wifiConn, paintMs, sWifiShownTier);

  const bool full = force_repaint_ || last_target_ != &tft ||
                    background_color_ != last_background_color_;
  const bool clockChanged = strcmp(clockBuf, last_clock_) != 0;
  const bool wifiChanged = wifiConn != sLastWifiConn ||
                          wifiTierPaint != last_wifi_tier_ || phone != last_phone_ || hotspot != last_hotspot_ ||
                          sync.count != last_sync_count_ || sync.direction != last_sync_direction_ ||
                          sync.frame != last_sync_frame_ || sync.progress != last_sync_progress_ ||
                          sync.heldMark != last_sync_held_mark_;
  const bool batteryChanged = hal::power::charging(p) != shown_charging_ ||
      last_bolt_alpha_ != boltAlpha || batteryDim != last_battery_dim_ ||
      segs != last_bat_segs_ || p.battery_percent != last_bat_percent_ ||
      p.battery_estimated != last_bat_estimated_ || ext != last_ext_power_;
  uint8_t parts = full ? AllParts :
      (clockChanged ? ClockPart : 0) | (wifiChanged ? WifiPart : 0) |
      (batteryChanged ? BatteryPart : 0);
  if (!parts) return false;
  painted_parts_ = parts;

  const int w = tft.width();
  const int barH = kSystemStatusBarH;
  const uint16_t barBg = background_color_;
  // Three disjoint retained fields. Clear/repaint only the field whose visible
  // state changed; navigation invalidates all fields when their backing changes.
  // Radio and sync glyphs end by x=106; the clock cell starts at 109.
  if (full) {
    tft.fillRect(0, 0, w, barH, barBg);
    hal::display::markDirty(0, barH);
  } else {
    if (parts & WifiPart) {
      tft.fillRect(0, 0, kSyncFieldRight, barH, barBg);
      hal::display::markDirtyRect(0, 0, kSyncFieldRight, barH);
    }
    if (parts & ClockPart) {
      tft.fillRect(kSyncFieldRight, 0, kBatteryFieldLeft-kSyncFieldRight, barH, barBg);
      hal::display::markDirtyRect(kSyncFieldRight, 0, kBatteryFieldLeft-kSyncFieldRight, barH);
    }
    if (parts & BatteryPart) {
      tft.fillRect(kBatteryFieldLeft, 0, w-kBatteryFieldLeft, barH, barBg);
      hal::display::markDirtyRect(kBatteryFieldLeft, 0, w-kBatteryFieldLeft, barH);
    }
  }
  drawBarGlyphs(tft, w, barH, segs, p.battery_percent, p.battery_estimated,
                ext, hal::power::charging(p), clockBuf, wifiTierPaint,
                wifiConn, phone, hotspot, redAlertBar, sync.count, sync.direction, sync.frame,
                sync.progress, sync.heldMark, barBg, false, parts);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  ++paint_stats_.paints;
  if (full) ++paint_stats_.full;
  if (parts & ClockPart) ++paint_stats_.clock;
  if (parts & WifiPart) ++paint_stats_.wifi;
  if (parts & BatteryPart) ++paint_stats_.battery;
#endif

  strncpy(last_clock_, clockBuf, sizeof(last_clock_));
  last_clock_[sizeof(last_clock_) - 1] = '\0';
  last_wifi_tier_      = wifiTierPaint;
  last_bat_segs_       = segs;
  last_bat_percent_    = p.battery_percent;
  last_bat_estimated_  = p.battery_estimated;
  last_ext_power_      = ext;
  sLastWifiConn        = wifiConn;
  last_phone_          = phone;
  last_hotspot_        = hotspot;
  last_sync_held_mark_ = sync.heldMark;
  last_sync_count_ = sync.count;
  last_sync_direction_ = sync.direction;
  last_sync_frame_ = sync.frame;
  last_sync_progress_ = sync.progress;
  last_background_color_ = background_color_;
  force_repaint_       = false;
  last_battery_dim_ = batteryDim;
  last_bolt_alpha_ = boltAlpha;
  last_target_ = &tft;

  // Snapshot for paintContentOverlay().
  shown_segs_      = segs;
  shown_percent_   = p.battery_percent;
  shown_estimated_ = p.battery_estimated;
  shown_ext_       = ext;
  shown_charging_ = hal::power::charging(p);
  shown_wifi_tier_ = wifiTierPaint;
  shown_wifi_conn_ = wifiConn;
  shown_phone_     = phone;
  shown_hotspot_   = hotspot;
  shown_red_alert_ = redAlertBar;
  shown_sync_count_ = sync.count;
  shown_sync_direction_ = sync.direction;
  shown_sync_frame_ = sync.frame;
  shown_sync_progress_ = sync.progress;
  shown_sync_held_mark_ = sync.heldMark;
  strncpy(shown_clock_, clockBuf, sizeof(shown_clock_));
  shown_clock_[sizeof(shown_clock_) - 1] = '\0';
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  captureIfCanvas(tft);
#endif
  return true;
}

// One retained off-panel strip, shared by the direct and faded paths.
static TFT_eSprite* retainedStrip() {
  static TFT_eSprite strip(&hal::display::directTft());
  if (!strip.created()) {
    strip.setColorDepth(16);
    if (!strip.createSprite(280,kSystemStatusBarH)) return nullptr;
  }
  return &strip;
}

void SystemStatusBar::paintFaded(TFT_eSPI& tft, uint8_t opacity) {
  TFT_eSprite* strip = retainedStrip();
  if (!strip) return;  // The complete bar still arrives with the settled frame.
  paint(*strip);
  // Both buffers hold byte-swapped RGB565 rows of 280 pixels. Blend them in
  // place: per-pixel read/draw calls cost about one animation frame.
  TFT_eSprite& canvas = hal::display::canvas();
  if (&tft != static_cast<TFT_eSPI*>(&canvas)) return;
  auto* under = static_cast<uint16_t*>(canvas.getPointer());
  const auto* bar = static_cast<const uint16_t*>(strip->getPointer());
  if (!under || !bar) return;
  const auto swap = [](uint16_t v) { return uint16_t(v >> 8 | v << 8); };
  for (int i = 0; i < 280 * kSystemStatusBarH; ++i) {
    if (bar[i] != under[i]) under[i] = swap(ui::rounded_fill::blend(swap(bar[i]), swap(under[i]), opacity));
  }
  hal::display::markDirty(0, kSystemStatusBarH);
}

void SystemStatusBar::paintDirect() {
  TFT_eSprite* retained = retainedStrip();
  if (!retained) return;
  TFT_eSprite& strip = *retained;
  if (!paint(strip)) return;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  captureStrip(strip);
#endif
  // Never expose the background clear or individual glyph writes on the panel.
  hal::display::beginDirectDraw();
  // Cropped transfers preserve the clock in direct mode too. Each region is
  // already completely composed in the retained strip before taking SPI.
  const int w=strip.width();
  if (painted_parts_ == AllParts) strip.pushSprite(0,0);
  else {
    if (painted_parts_ & WifiPart) strip.pushSprite(0,0,0,0,kSyncFieldRight,kSystemStatusBarH);
    if (painted_parts_ & ClockPart)
      strip.pushSprite(kSyncFieldRight,0,kSyncFieldRight,0,kBatteryFieldLeft-kSyncFieldRight,kSystemStatusBarH);
    if (painted_parts_ & BatteryPart)
      strip.pushSprite(kBatteryFieldLeft,0,kBatteryFieldLeft,0,w-kBatteryFieldLeft,kSystemStatusBarH);
  }
  hal::display::endDirectDraw();
}

void SystemStatusBar::paintContentOverlay(TFT_eSPI& tft) {
  const int w = tft.width();
  const int barH = kSystemStatusBarH;
  const uint16_t barBg = background_color_;
  drawBarGlyphs(tft, w, barH, shown_segs_, shown_percent_, shown_estimated_, shown_ext_, shown_charging_, shown_clock_, shown_wifi_tier_,
                shown_wifi_conn_, shown_phone_, shown_hotspot_, shown_red_alert_, shown_sync_count_, shown_sync_direction_,
                shown_sync_frame_, shown_sync_progress_, shown_sync_held_mark_, barBg,
                /*transparentClock=*/true);
}

void SystemStatusBar::paintGlyphOverlay(TFT_eSPI& tft, uint16_t bg) {
  hal::power::Status p = batteryStatusForPaint();
  const uint8_t segs = hal::power::batterySegments(p);
  const bool ext = hal::power::externalPowerPresent(p);
  char clockBuf[8];
  core::time::formatClockHHMM(clockBuf, sizeof(clockBuf));
  const bool wifiConn = hal::wifi::connected();
  const uint8_t phone = uint8_t(services::phone_link::presence());
  const auto routing = services::uploads::routing();
  const bool hotspot = routing.route == services::uploads::Route::Hotspot;
  const bool redAlertBar = services::automation::activeAlertUsesRedStatusBar();
  const auto sync = syncIndicatorState(routing, millis());
  const int8_t wifiTierPaint = wifiTierForPaint(wifiConn, millis(), wifiTierRawFromEnv());
  const uint16_t barBg = bg;

  drawBarGlyphs(tft, tft.width(), kSystemStatusBarH, segs, p.battery_percent, p.battery_estimated, ext, hal::power::charging(p), clockBuf, wifiTierPaint,
                wifiConn, phone, hotspot, redAlertBar, sync.count, sync.direction, sync.frame, sync.progress, sync.heldMark,
                barBg, /*transparentClock=*/true);
  hal::display::markDirty(0, kSystemStatusBarH);

  shown_segs_ = segs;
  shown_percent_ = p.battery_percent;
  shown_estimated_ = p.battery_estimated;
  shown_ext_ = ext;
  shown_charging_ = hal::power::charging(p);
  shown_wifi_tier_ = wifiTierPaint;
  shown_wifi_conn_ = wifiConn;
  shown_phone_ = phone;
  shown_hotspot_ = hotspot;
  shown_red_alert_ = redAlertBar;
  shown_sync_count_ = sync.count;
  shown_sync_direction_ = sync.direction;
  shown_sync_frame_ = sync.frame;
  shown_sync_progress_ = sync.progress;
  shown_sync_held_mark_ = sync.heldMark;
  strncpy(shown_clock_, clockBuf, sizeof(shown_clock_));
  shown_clock_[sizeof(shown_clock_) - 1] = '\0';
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  captureIfCanvas(tft);
#endif
}

}  // namespace ui

