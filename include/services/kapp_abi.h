#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Stable C ABI vtable for dynamically loaded KamiOS .kapp native modules.
//
// Design invariants:
//   - Pure C linkage (extern "C"); zero C++ name-mangled symbol dependencies.
//   - Explicit version + struct_size for forward/backward compatibility checks.
//   - Modules import ONLY `kami_kapp_abi_v1` (plus standard C math/libc).
//   - Modules return a pointer to a static `KamiCAppDescriptor` from `app_main`
//     (stored via `*argv = (char*)&descriptor; return 0;`), decoupling the
//     module from internal firmware C++ `App` / `Screen` / `TFT_eSprite` layouts.
#define KAMI_KAPP_ABI_VERSION 1u
#define KAMI_CAPP_MAGIC 0x5041434Bu  /* 'K','C','A','P' (little-endian) */

enum KamiInputEventType {
  KAMI_INPUT_NONE = 0,
  KAMI_INPUT_SCROLL = 1,
  KAMI_INPUT_BTN_A_TAP = 2,
  KAMI_INPUT_BTN_B_TAP = 3,
  KAMI_INPUT_BTN_C_TAP = 4,
  KAMI_INPUT_BTN_A_PRESS = 5,
  KAMI_INPUT_BTN_A_RELEASE = 6,
  KAMI_INPUT_BTN_B_PRESS = 7,
  KAMI_INPUT_BTN_B_RELEASE = 8,
  KAMI_INPUT_BTN_C_PRESS = 9,
  KAMI_INPUT_BTN_C_RELEASE = 10,
  KAMI_INPUT_CHORD_AB = 11,
};

enum KamiSfxCue {
  KAMI_SFX_TAP = 0,
  KAMI_SFX_SELECT = 1,
  KAMI_SFX_HIT = 2,
  KAMI_SFX_SCORE = 3,
  KAMI_SFX_WIN = 4,
  KAMI_SFX_LOSE = 5,
};

typedef struct KamiMotionSample {
  uint32_t ms;
  float dps[3];
} KamiMotionSample;

typedef struct KamiMicWindowStats {
  uint32_t sample_count;
  uint64_t square_sum;
  uint32_t abs_peak;
} KamiMicWindowStats;

typedef struct KamiAppAbiV1 {
  uint32_t abi_version;
  uint32_t struct_size;

  /* Lifecycle / navigation / system */
  void (*nav_pop)(void);
  void (*notify_activity)(void);
  void (*watchdog_feed)(void);

  /* Display / 2D canvas drawing (280x240 RGB565, status bar top 38 px) */
  int16_t (*display_width)(void);
  int16_t (*display_height)(void);
  int16_t (*display_content_top)(void);
  uint16_t* (*display_canvas_pixels)(void);
  void (*display_clear)(uint16_t rgb565);
  void (*display_fill_rect)(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t rgb565);
  void (*display_draw_rect)(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t rgb565);
  void (*display_fill_round_rect)(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t rgb565);
  void (*display_draw_round_rect)(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t rgb565);
  void (*display_fill_circle)(int16_t cx, int16_t cy, int16_t r, uint16_t rgb565);
  void (*display_draw_circle)(int16_t cx, int16_t cy, int16_t r, uint16_t rgb565);
  void (*display_draw_line)(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t rgb565);
  void (*display_fill_triangle)(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int16_t x2, int16_t y2, uint16_t rgb565);
  void (*display_draw_text)(const char* text, int16_t x, int16_t y, uint16_t fg, uint16_t bg, uint8_t size);
  void (*display_draw_centered_text)(const char* text, int16_t cx, int16_t y, uint16_t fg, uint16_t bg, uint8_t size);
  void (*display_mark_dirty)(int16_t y, int16_t h);
  void (*display_mark_all_dirty)(void);
  void (*display_set_chrome_bg)(uint16_t rgb565, bool repainted_bar);

  /* Audio / SFX / Haptics */
  void (*sfx_tone)(uint16_t freq_start_hz, uint16_t freq_end_hz, uint16_t duration_ms, uint8_t volume_pct);
  void (*sfx_cue)(uint8_t cue_id);
  void (*haptic_pulse)(uint32_t duration_ms);
  void (*haptic_release)(void);

  /* IMU / Motion */
  bool (*imu_ready)(void);
  bool (*imu_read_axes)(int32_t accel_mg[3], int32_t gyro_mdps[3]);
  bool (*imu_read_accel)(int32_t accel_mg[3]);

  /* Binary resource pack (.kres) */
  bool (*kres_available)(void);
  const uint8_t* (*kres_load)(const char* id, size_t* out_size);
  void (*kres_release)(const char* id);

  /* Key-value persistent storage (NVS shadow-backed) */
  uint32_t (*store_get_u32)(const char* ns, const char* key, uint32_t fallback);
  bool (*store_put_u32)(const char* ns, const char* key, uint32_t value);

  /* Time / RNG / Memory / Diagnostics */
  uint32_t (*time_millis)(void);
  uint32_t (*time_micros)(void);
  uint32_t (*rng_u32)(void);
  void* (*mem_alloc)(size_t bytes, bool prefer_psram);
  void* (*mem_calloc)(size_t count, size_t size, bool prefer_psram);
  void* (*mem_realloc)(void* ptr, size_t bytes, bool prefer_psram);
  void (*mem_free)(void* ptr);
  void (*log_print)(const char* msg);

  /* Motion FIFO (GyroFifo) & Sports Motion (services::motion_input) */
  bool (*gyro_fifo_open)(void);
  bool (*gyro_fifo_reset)(void);
  void (*gyro_fifo_close)(void);
  int32_t (*gyro_fifo_poll)(int32_t out_mdps[][3], int32_t max_samples);
  bool (*gyro_fifo_read_accel)(int32_t out_mg[3]);

  bool (*sports_motion_open)(void);
  void (*sports_motion_close)(void);
  bool (*sports_motion_is_open)(void);
  int32_t (*sports_motion_poll)(uint32_t now_ms, KamiMotionSample* out_samples, int32_t max_samples);
  void (*sports_motion_cal_begin)(uint32_t now_ms, uint16_t hold_ms);
  uint8_t (*sports_motion_cal_step)(uint32_t now_ms);
  void (*sports_motion_bias)(float out_dps[3]);
  void (*sports_motion_up_mg)(float out_mg[3]);
  bool (*sports_motion_read_accel)(float out_mg[3]);

  /* Microphone stream stats (MicrophoneStream) */
  bool (*mic_stream_open)(void);
  bool (*mic_stream_poll_stats)(KamiMicWindowStats* out_stats);
  void (*mic_stream_close)(void);

  /* Richer SFX definition (sfx::play(SfxDef)) */
  void (*sfx_play_def)(uint8_t wave, float freq_start, float freq_end, float duration_s,
                       float volume, float attack, float decay, float arp1, float arp2);

  /* Read-only Doodle Controls tuning getter */
  void (*doodle_roll_tuning)(float out_tuning[6]);

  /* Cover/resume lifecycle hooks */
  void (*set_cover_resume_hooks)(void (*on_cover)(void), void (*on_resume)(void));
} KamiAppAbiV1;

// Descriptor exported by C-ABI .kapp modules.
// `app_main(int argc, char** argv)` stores `&descriptor` in `*(void**)argv`
// and returns 0. Host `control::native_apps` detects `magic == KAMI_CAPP_MAGIC`
// and adapts the module onto the UI navigation stack without C++ ABI coupling.
typedef struct KamiCAppDescriptor {
  uint32_t magic;
  uint32_t abi_version;
  const char* id;
  const char* name;
  void (*on_enter)(const KamiAppAbiV1* abi);
  void (*on_exit)(void);
  void (*on_tick)(uint32_t now_ms);
  void (*on_input)(int32_t event_type, int32_t delta);
  bool (*on_chord)(void);
  void (*on_draw)(uint16_t* rgb565, int16_t width, int16_t height);
} KamiCAppDescriptor;

// Canonical firmware export symbol resolved by esp_elf_loader.
const KamiAppAbiV1* kami_kapp_abi_v1(void);

#ifdef __cplusplus
}

namespace services {
namespace kapp_abi {

// Per-app heap sandbox limits enforced by KamiAppAbiV1 mem_* wrappers.
constexpr size_t kDefaultHeapCapBytes = 768u * 1024u;
constexpr size_t kMaxTrackedAllocs    = 128u;
constexpr size_t kMaxTrackedKres      = 256u;

// Start a sandbox session for the active .kapp module:
//   - Scopes store_get_u32 / store_put_u32 strictly to "kapp_<app_id>"
//     (invalid/empty app_id fails closed and denies all store operations).
//   - Resets per-app heap tracking (reclaiming any leftover allocations first).
void beginSession(const char* appId, size_t heapCapBytes = kDefaultHeapCapBytes);

// End the active .kapp sandbox session:
//   - Reclaims and frees every tracked allocation still live for the app (0 B leaked).
//   - Releases haptics, MicrophoneStream, GyroFifo / sports_motion, and .kres pins.
//   - Clears active app_id so subsequent store/heap operations fail closed.
void endSession();

// Cover/resume coordination invoked by control::native_apps.
void onCover();
void onResume();

// Session inspection / diagnostics helpers.
bool        sessionActive();
const char* activeAppId();
const char* scopedStoreNamespace();
size_t      trackedAllocBytes();
size_t      trackedAllocCount();
size_t      trackedKresPinCount();
size_t      heapCapBytes();
size_t      lastReclaimedBytes();
size_t      lastReclaimedCount();
bool        isMicStreamOpen();
bool        isGyroFifoOpen();
bool        isSportsMotionOpen();

#if defined(ORIGAMI_DEV_SERIAL_INPUT) || defined(KAPP_ABI_HOST_TEST)
// Dev/test synthetic GyroFifo stream for autonomous motion-game verification.
// Automatically reset to real hardware mode when the .kapp session ends.
enum class SimSwingKind : int8_t { Backhand = -1, Forehand = 1, Serve = 2 };
void   simImuSetMode(bool enabled);
bool   simImuEnabled();
void   simImuClear();
size_t simImuQueued();
bool   simImuEnqueueSwing(SimSwingKind kind, float peakDps = 420.0f, uint16_t durationMs = 140u);
#endif

}  // namespace kapp_abi
}  // namespace services
#endif
