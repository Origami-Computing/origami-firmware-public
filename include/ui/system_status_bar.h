#pragma once

#include <stdint.h>

class TFT_eSPI;

namespace ui {

/** Always-on status strip: connectivity, sync, clock and battery. */
class SystemStatusBar {
 public:
  void service(uint32_t millis_now);
  // Returns true only when pixels changed.
  bool paint(TFT_eSPI& tft);
  // Compose a complete strip off-panel, then transfer it once. NavHandler is
  // the caller; direct-display apps never paint or erase system glyphs.
  void paintDirect();
  /** Blend the bar over the pixels already in the framebuffer strip, for a view
   *  that fades the bar in with its content. The view repaints that strip every
   *  frame while opacity is below 255; `tft` is the 280 px framebuffer. */
  void paintFaded(TFT_eSPI& tft, uint8_t opacity);
  /** Redraw only the clock/wifi/battery glyphs (opaque) on top of whatever is
   *  already there — used to composite the bar above the recording edge glow so
   *  the ring can colour the top edge while the content stays readable. Uses the
   *  values cached by the last paint(); call paint() first each frame. */
  void paintContentOverlay(TFT_eSPI& tft);
  /** Recompute and draw only status glyphs over an already-painted bar background. */
  void paintGlyphOverlay(TFT_eSPI& tft, uint16_t bg);
  /** Next paint() runs immediately (e.g. after full-screen menu redraw). */
  void invalidate();
  void setBackgroundColor(uint16_t color);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  struct PaintStats { uint32_t paints=0, full=0, clock=0, wifi=0, battery=0; };
  PaintStats paintStats() const { return paint_stats_; }
  const char* displayedClock() const { return shown_clock_; }
  // Last painted mask, for timing-sensitive bench checks without full USB frames.
  int8_t displayedWifiTier() const { return shown_wifi_tier_; }
  // Last painted upload meter: filled pixels 0..31, or 255 when hidden.
  uint8_t displayedSyncProgress() const { return shown_sync_progress_; }
  // Display-only fixture for the sync glyph and its progress meter (no queue
  // or network change). count 0 clears it; it also expires after 120 s.
  static void setSyncFixture(uint16_t count, uint32_t sent, uint32_t total, bool blocked);
  // Display-only rule fixture: feeds these inputs (instead of the live account,
  // route and queue) through the same appearance rule as live work. Without
  // Wi-Fi, phone=true is a linked relay route; videos are the pending videos
  // (held without Wi-Fi, or with charger=true). Expires in 120 s; on=false clears it.
  static void setSyncRuleFixture(bool on, bool linked, bool wifi, int pending, int active,
                                 int stalled, int failed, uint8_t progress,
                                 int videos = 0, bool phone = false, bool charger = false);
  uint16_t displayedSyncCount() const { return shown_sync_count_; }
  // 0 hidden, 1 upload, 2 download, 3 blocked (red capsule, closed cloud),
  // 4 no account (grey cloud, struck-through person badge), 5/6 videos held for
  // Wi-Fi/charger (grey cloud with camcorder/bolt, grey capsule).
  uint8_t displayedSyncDirection() const { return shown_sync_direction_; }
  // Moving items shown beside held videos (grey camcorder after the capsule).
  bool displayedSyncHeldMark() const { return shown_sync_held_mark_; }
  // Copy the next painted 280 x kSystemStatusBarH strip (RGB565) for bench proof.
  static void requestCapture();
  static const uint16_t* capturedStrip();  // nullptr until a requested capture lands
#endif

 private:
  /** invalidate() forces next paint regardless of cached vs live comparison. */
#ifdef ORIGAMI_DEV_SERIAL_INPUT
  PaintStats paint_stats_{};
#endif
  uint8_t painted_parts_ = 0;
  bool last_battery_dim_ = false;
  uint8_t last_bolt_alpha_ = 255;
  bool force_repaint_ = true;
  TFT_eSPI* last_target_ = nullptr;  // Cached values describe only this drawing target.
  char last_clock_[8]{};
  int8_t last_wifi_tier_ = -1;
  uint8_t last_bat_segs_ = 0xFF;
  uint8_t last_bat_percent_ = 0xFF;
  bool last_bat_estimated_ = false;
  bool last_ext_power_ = false;
  uint8_t last_phone_ = 0;      // services::phone_link::Presence
  bool last_hotspot_ = false;
  bool last_sync_held_mark_ = false;
  uint16_t last_sync_count_ = 0;
  uint8_t last_sync_frame_ = 0;
  uint8_t last_sync_direction_ = 0;
  uint8_t last_sync_progress_ = 0xFF;
  uint16_t background_color_ = 0xFFFF;
  uint16_t last_background_color_ = 0xFFFF;

  // Snapshot of the last painted values, so paintContentOverlay() can redraw the
  // glyphs on top of the edge glow without recomputing battery/wifi/clock state.
  uint8_t  shown_segs_      = 0;
  uint8_t  shown_percent_   = 0xFF;
  bool     shown_estimated_ = false;
  bool     shown_ext_       = false;
  bool     shown_charging_ = false;
  int8_t   shown_wifi_tier_ = 0;
  bool     shown_wifi_conn_ = false;
  uint8_t  shown_phone_     = 0;
  bool     shown_hotspot_   = false;
  bool     shown_red_alert_ = false;
  uint16_t shown_sync_count_ = 0;
  uint8_t  shown_sync_frame_ = 0;
  uint8_t  shown_sync_direction_ = 0;
  uint8_t  shown_sync_progress_ = 0xFF;
  bool     shown_sync_held_mark_ = false;
  char     shown_clock_[8]{};
};

}  // namespace ui
