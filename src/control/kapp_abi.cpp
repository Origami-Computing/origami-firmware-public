#include "services/kapp_abi.h"

#if defined(ARDUINO) || defined(KAPP_ABI_HOST_TEST)

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/store.h"
#include "services/sys_hw.h"

#if defined(ARDUINO) || defined(KAPP_ABI_NAV_POP)
#include "nav_handler.h"
#endif

#if defined(ARDUINO) || defined(KAPP_ABI_HOST_KRES)
#include "core/kres.h"
#endif

#ifdef ARDUINO
#include <Arduino.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

#include "config/menu_layout.h"
#include "core/watchdog.h"
#include "hal/hal_display.h"
#include "services.h"
#include "services/doodle_controls.h"
#include "services/microphone_stream.h"
#include "services/motion.h"
#include "services/sports_motion.h"
#include "services/vibration.h"
#include "sfx/sfx.h"
#include "ui/screen_chrome.h"
#endif

namespace control {
namespace native_apps {
bool inCallback();
void requestPop(void (*popFn)());
}  // namespace native_apps
}  // namespace control

namespace {

// ── Sandbox session state (UI-task owned) ───────────────────────────────────

constexpr size_t kAppIdMaxLen     = 48u;
constexpr size_t kStorePrefixLen  = 5u;   // "kapp_"
constexpr size_t kNvsNameCap      = 16u;  // ESP-IDF NVS max 15 chars + NUL
constexpr size_t kReqNsCap        = kStorePrefixLen + kAppIdMaxLen + 1u;

struct AllocSlot {
  void*  ptr;
  size_t bytes;
};

struct KresPinSlot {
  uint64_t idHash;
  uint32_t refCount;
};

bool      s_sessionActive      = false;
char      s_activeAppId[kAppIdMaxLen + 1u] = {};
char      s_expectedReqNs[kReqNsCap]       = {};
char      s_scopedNvsNs[kNvsNameCap]       = {};
#ifdef ARDUINO
EXT_RAM_BSS_ATTR AllocSlot s_allocs[services::kapp_abi::kMaxTrackedAllocs];
EXT_RAM_BSS_ATTR KresPinSlot s_kresPins[services::kapp_abi::kMaxTrackedKres];
#else
AllocSlot s_allocs[services::kapp_abi::kMaxTrackedAllocs] = {};
KresPinSlot s_kresPins[services::kapp_abi::kMaxTrackedKres] = {};
#endif
size_t    s_allocCount         = 0u;
size_t    s_allocBytes         = 0u;
size_t    s_heapCapBytes       = services::kapp_abi::kDefaultHeapCapBytes;
size_t    s_lastReclaimedBytes = 0u;
size_t    s_lastReclaimedCount = 0u;

bool      s_gyroFifoOpen       = false;
bool      s_sportsMotionOpen   = false;
bool      s_micOpen            = false;
bool      s_gyroOpenBeforeCover   = false;
bool      s_sportsOpenBeforeCover = false;
bool      s_micOpenBeforeCover    = false;
uint32_t  s_micSamples         = 0u;
uint64_t  s_micSquareSum       = 0u;
uint32_t  s_micAbsPeak         = 0u;
void (*s_onCoverHook)(void)    = nullptr;
void (*s_onResumeHook)(void)   = nullptr;

#if defined(ORIGAMI_DEV_SERIAL_INPUT) || defined(KAPP_ABI_HOST_TEST)
constexpr size_t kSimImuQueueCap = 256u;
bool      s_simImuEnabled      = false;
uint32_t  s_simImuLastMs       = 0u;
uint32_t  s_simImuAccumUs      = 0u;
size_t    s_simImuHead         = 0u;
size_t    s_simImuCount        = 0u;
#ifdef ARDUINO
EXT_RAM_BSS_ATTR int32_t s_simImuQueue[kSimImuQueueCap][3];
#else
int32_t   s_simImuQueue[kSimImuQueueCap][3] = {};
#endif

void simImuResetState(bool keepMode) {
  if (!keepMode) s_simImuEnabled = false;
  s_simImuLastMs  = 0u;
  s_simImuAccumUs = 0u;
  s_simImuHead    = 0u;
  s_simImuCount   = 0u;
}

bool simImuPush(int32_t gxMdps, int32_t gyMdps, int32_t gzMdps) {
  if (s_simImuCount >= kSimImuQueueCap) return false;
  const size_t tail = (s_simImuHead + s_simImuCount) % kSimImuQueueCap;
  s_simImuQueue[tail][0] = gxMdps;
  s_simImuQueue[tail][1] = gyMdps;
  s_simImuQueue[tail][2] = gzMdps;
  ++s_simImuCount;
  return true;
}

#if defined(ARDUINO) && defined(ORIGAMI_DEV_SERIAL_INPUT)
int32_t simImuPollSamples(uint32_t nowMs, int32_t outMdps[][3], int32_t maxSamples) {
  if (!outMdps || maxSamples <= 0) return 0;
  // Pace at 104 Hz (~9615 us per sample) matching LSM6DSL FIFO ODR.
  constexpr uint32_t kPeriodUs = 9615u;
  uint32_t produce = 0u;
  if (s_simImuLastMs == 0u) {
    s_simImuLastMs = nowMs;
    produce = 1u;
  } else {
    uint32_t dtMs = nowMs - s_simImuLastMs;
    s_simImuLastMs = nowMs;
    if (dtMs > 200u) dtMs = 200u;
    s_simImuAccumUs += dtMs * 1000u;
    produce = s_simImuAccumUs / kPeriodUs;
    s_simImuAccumUs -= produce * kPeriodUs;
  }
  if (produce > 24u) produce = 24u;
  const int32_t count = static_cast<int32_t>(produce) < maxSamples
                            ? static_cast<int32_t>(produce)
                            : maxSamples;
  for (int32_t i = 0; i < count; ++i) {
    if (s_simImuCount > 0u) {
      outMdps[i][0] = s_simImuQueue[s_simImuHead][0];
      outMdps[i][1] = s_simImuQueue[s_simImuHead][1];
      outMdps[i][2] = s_simImuQueue[s_simImuHead][2];
      s_simImuHead = (s_simImuHead + 1u) % kSimImuQueueCap;
      --s_simImuCount;
    } else {
      outMdps[i][0] = 0;
      outMdps[i][1] = 0;
      outMdps[i][2] = 0;
    }
  }
  return count;
}
#endif
#endif

#ifdef ARDUINO
services::motion::GyroFifo s_gyroFifo;
services::audio::MicrophoneStream s_micStream;
#endif

bool isValidAppId(const char* appId) {
  if (!appId || !appId[0]) return false;
  size_t len = 0u;
  for (; appId[len] != '\0'; ++len) {
    if (len >= kAppIdMaxLen) return false;
    const unsigned char c = static_cast<unsigned char>(appId[len]);
    const bool ok = (c >= 'a' && c <= 'z') ||
                    (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') ||
                    c == '_' || c == '-';
    if (!ok) return false;
  }
  return len > 0u;
}

bool isValidStoreKey(const char* key) {
  if (!key || !key[0]) return false;
  return strnlen(key, kNvsNameCap) < kNvsNameCap;
}

uint16_t fnv1a16(const char* s) {
  uint32_t h = 2166136261u;
  for (size_t i = 0u; s[i] != '\0'; ++i) {
    h ^= static_cast<uint8_t>(s[i]);
    h *= 16777619u;
  }
  return static_cast<uint16_t>((h ^ (h >> 16)) & 0xFFFFu);
}

void buildScopedNvsNamespace(const char* appId, char out[kNvsNameCap]) {
  const size_t idLen = strlen(appId);
  if (kStorePrefixLen + idLen < kNvsNameCap) {
    snprintf(out, kNvsNameCap, "kapp_%s", appId);
  } else {
    // Fit ESP-IDF's 15-char NVS namespace cap while staying strictly under "kapp_"
    // and using '~' (forbidden in app_id) so short IDs can never collide with long IDs.
    const uint16_t hash16 = fnv1a16(appId);
    snprintf(out, kNvsNameCap, "kapp_%.5s~%04x", appId, static_cast<unsigned>(hash16));
  }
}

bool resolveScopedStoreNamespace(const char* requestedNs, const char*& outNvsNs) {
  outNvsNs = nullptr;
  if (!s_sessionActive || !s_activeAppId[0] || !s_expectedReqNs[0] || !s_scopedNvsNs[0]) {
    return false;
  }
  if (!requestedNs || !requestedNs[0]) return false;
  if (strncmp(requestedNs, "kapp_", kStorePrefixLen) != 0) return false;
  if (strcmp(requestedNs, s_expectedReqNs) != 0) return false;
  outNvsNs = s_scopedNvsNs;
  return true;
}

// ── Raw allocator backend ───────────────────────────────────────────────────

void* rawAlloc(size_t bytes, bool preferPsram) {
#ifdef ARDUINO
  if (preferPsram) {
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
  }
  return heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
#else
  (void)preferPsram;
  return malloc(bytes);
#endif
}

void* rawCalloc(size_t count, size_t size, bool preferPsram) {
#ifdef ARDUINO
  if (preferPsram) {
    void* p = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
  }
  return heap_caps_calloc(count, size, MALLOC_CAP_8BIT);
#else
  (void)preferPsram;
  return calloc(count, size);
#endif
}

void* rawRealloc(void* ptr, size_t bytes, bool preferPsram) {
#ifdef ARDUINO
  if (preferPsram) {
    void* p = heap_caps_realloc(ptr, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
  }
  return heap_caps_realloc(ptr, bytes, MALLOC_CAP_8BIT);
#else
  (void)preferPsram;
  return realloc(ptr, bytes);
#endif
}

void rawFree(void* ptr) {
  if (!ptr) return;
#ifdef ARDUINO
  heap_caps_free(ptr);
#else
  free(ptr);
#endif
}

AllocSlot* findAllocSlot(void* ptr) {
  if (!ptr) return nullptr;
  for (size_t i = 0u; i < services::kapp_abi::kMaxTrackedAllocs; ++i) {
    if (s_allocs[i].ptr == ptr) return &s_allocs[i];
  }
  return nullptr;
}

AllocSlot* findFreeAllocSlot() {
  for (size_t i = 0u; i < services::kapp_abi::kMaxTrackedAllocs; ++i) {
    if (s_allocs[i].ptr == nullptr) return &s_allocs[i];
  }
  return nullptr;
}

// ── Display / Lifecycle / Audio / Haptic / Kres ABI callbacks ───────────────

#if defined(ARDUINO) || defined(KAPP_ABI_NAV_POP)
void doNavPop(void) { NavHandler::instance().pop(); }

void abiNavPop(void) {
  if (control::native_apps::inCallback()) {
    control::native_apps::requestPop(doNavPop);
  } else {
    doNavPop();
  }
}
#endif

#ifdef ARDUINO
void abiNotifyActivity(void) { services::notifyUserActivity(); }
void abiWatchdogFeed(void) { core::watchdog::feed(); }

int16_t abiDisplayWidth(void) { return hal::display::canvas().width(); }
int16_t abiDisplayHeight(void) { return hal::display::canvas().height(); }
int16_t abiDisplayContentTop(void) { return menu_layout::kMenuContentBgY; }

uint16_t* abiDisplayCanvasPixels(void) {
  return static_cast<uint16_t*>(hal::display::canvas().getPointer());
}

void abiDisplayClear(uint16_t rgb565) {
  hal::display::clearContentArea(rgb565);
}

void abiDisplayFillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t rgb565) {
  hal::display::canvas().fillRect(x, y, w, h, rgb565);
}

void abiDisplayDrawRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t rgb565) {
  hal::display::canvas().drawRect(x, y, w, h, rgb565);
}

void abiDisplayFillRoundRect(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t rgb565) {
  hal::display::canvas().fillRoundRect(x, y, w, h, r, rgb565);
}

void abiDisplayDrawRoundRect(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t rgb565) {
  hal::display::canvas().drawRoundRect(x, y, w, h, r, rgb565);
}

void abiDisplayFillCircle(int16_t cx, int16_t cy, int16_t r, uint16_t rgb565) {
  hal::display::canvas().fillCircle(cx, cy, r, rgb565);
}

void abiDisplayDrawCircle(int16_t cx, int16_t cy, int16_t r, uint16_t rgb565) {
  hal::display::canvas().drawCircle(cx, cy, r, rgb565);
}

void abiDisplayDrawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t rgb565) {
  hal::display::canvas().drawLine(x0, y0, x1, y1, rgb565);
}

void abiDisplayFillTriangle(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                            int16_t x2, int16_t y2, uint16_t rgb565) {
  hal::display::canvas().fillTriangle(x0, y0, x1, y1, x2, y2, rgb565);
}

void abiDisplayDrawText(const char* text, int16_t x, int16_t y,
                        uint16_t fg, uint16_t bg, uint8_t size) {
  if (!text) return;
  auto& c = hal::display::canvas();
  c.setTextFont(1);
  c.setTextSize(size ? size : 1);
  if (fg == bg) c.setTextColor(fg);
  else c.setTextColor(fg, bg, true);
  c.drawString(text, x, y);
}

void abiDisplayDrawCenteredText(const char* text, int16_t cx, int16_t y,
                                uint16_t fg, uint16_t bg, uint8_t size) {
  if (!text) return;
  auto& c = hal::display::canvas();
  c.setTextFont(1);
  c.setTextSize(size ? size : 1);
  if (fg == bg) c.setTextColor(fg);
  else c.setTextColor(fg, bg, true);
  c.drawCentreString(text, cx, y, 1);
}

void abiDisplayMarkDirty(int16_t y, int16_t h) {
  hal::display::markDirty(y, h);
}

void abiDisplayMarkAllDirty(void) {
  hal::display::markAllDirty();
}

void abiDisplaySetChromeBg(uint16_t rgb565, bool repainted_bar) {
  setSceneChromeBackground(rgb565, repainted_bar);
}

void abiSfxTone(uint16_t freqStartHz, uint16_t freqEndHz, uint16_t durationMs, uint8_t volumePct) {
  const uint16_t dur = durationMs > 1000u ? 1000u : (durationMs ? durationMs : 10u);
  const float vol = (volumePct > 100u ? 100u : volumePct) / 100.0f;
  const SfxDef def = {
      SFX_SQUARE,
      float(freqStartHz ? freqStartHz : 440u),
      float(freqEndHz ? freqEndHz : freqStartHz),
      float(dur) / 1000.0f,
      vol * 0.35f,
      0.05f,
      0.25f,
      0.0f,
      0.0f,
  };
  sfx::play(def);
}

void abiSfxCue(uint8_t cueId) {
  switch (cueId) {
    case KAMI_SFX_TAP:    abiSfxTone(620, 740, 28, 55); break;
    case KAMI_SFX_SELECT: abiSfxTone(520, 880, 55, 65); break;
    case KAMI_SFX_HIT:    abiSfxTone(320, 180, 45, 70); break;
    case KAMI_SFX_SCORE:  abiSfxTone(660, 1040, 80, 75); break;
    case KAMI_SFX_WIN:    abiSfxTone(523, 1046, 160, 80); break;
    case KAMI_SFX_LOSE:   abiSfxTone(340, 130, 180, 75); break;
    default: break;
  }
}

void abiSfxPlayDef(uint8_t wave, float freqStart, float freqEnd, float durationS,
                   float volume, float attack, float decay, float arp1, float arp2) {
  const SfxWaveform w = (wave <= SFX_NOISE) ? static_cast<SfxWaveform>(wave) : SFX_SQUARE;
  float dur = durationS;
  if (!(dur >= 0.005f)) dur = 0.005f;
  if (dur > 1.5f) dur = 1.5f;
  float vol = volume;
  if (!(vol >= 0.0f)) vol = 0.0f;
  if (vol > 1.0f) vol = 1.0f;
  float atk = attack;
  if (!(atk >= 0.0f)) atk = 0.0f;
  if (atk > 1.0f) atk = 1.0f;
  float dec = decay;
  if (!(dec >= 0.0f)) dec = 0.0f;
  if (dec > 1.0f) dec = 1.0f;
  const SfxDef def = {w, freqStart, freqEnd, dur, vol, atk, dec, arp1, arp2};
  sfx::play(def);
}

void abiHapticPulse(uint32_t durationMs) {
  if (durationMs == 0) return;
  if (durationMs > 250u) durationMs = 250u;
  services::vibration::pulse(services::vibration::Owner::Widget, durationMs);
}

void abiHapticRelease(void) {
  services::vibration::release(services::vibration::Owner::Widget);
}

uint32_t abiTimeMillis(void) { return millis(); }
uint32_t abiTimeMicros(void) { return micros(); }
uint32_t abiRngU32(void) { return esp_random(); }

void abiLogPrint(const char* msg) {
  if (msg) Serial.println(msg);
}

bool abiGyroFifoOpen(void) {
  if (!s_sessionActive) return false;
  if (s_gyroFifo.active()) {
    s_gyroFifoOpen = true;
    return true;
  }
  const bool ok = s_gyroFifo.open();
  s_gyroFifoOpen = ok;
  return ok;
}

bool abiGyroFifoReset(void) {
  if (!s_sessionActive) return false;
  const bool ok = s_gyroFifo.reset();
  s_gyroFifoOpen = s_gyroFifo.active();
  return ok;
}

void abiGyroFifoClose(void) {
  s_gyroFifo.close();
  s_gyroFifoOpen = false;
}

int32_t abiGyroFifoPoll(int32_t outMdps[][3], int32_t maxSamples) {
  if (!s_sessionActive) return -1;
#if defined(ORIGAMI_DEV_SERIAL_INPUT)
  if (s_simImuEnabled) {
    if (!s_gyroFifoOpen) return -1;
    if (s_gyroFifo.active()) (void)s_gyroFifo.poll();  // drain HW FIFO cleanly
    return simImuPollSamples(millis(), outMdps, maxSamples);
  }
#endif
  if (!s_gyroFifo.active()) return -1;
  const int n = s_gyroFifo.poll();
  if (n < 0) return -1;
  if (!outMdps || maxSamples <= 0) return 0;
  const int32_t limit = n < maxSamples ? static_cast<int32_t>(n) : maxSamples;
  const auto* src = s_gyroFifo.samples();
  if (!src) return 0;
  for (int32_t i = 0; i < limit; ++i) {
    outMdps[i][0] = src[i][0];
    outMdps[i][1] = src[i][1];
    outMdps[i][2] = src[i][2];
  }
  return limit;
}

bool abiGyroFifoReadAccel(int32_t outMg[3]) {
  if (!s_sessionActive || !outMg) return false;
#if defined(ORIGAMI_DEV_SERIAL_INPUT)
  if (s_simImuEnabled) {
    if (!s_gyroFifoOpen) return false;
    outMg[0] = 0;
    outMg[1] = 0;
    outMg[2] = 1000;
    return true;
  }
#endif
  if (!s_gyroFifo.active()) return false;
  return s_gyroFifo.readAcceleration(outMg);
}

bool abiSportsMotionOpen(void) {
  if (!s_sessionActive) return false;
  if (s_sportsMotionOpen && services::motion_input::isOpen()) return true;
  const bool ok = services::motion_input::open();
  s_sportsMotionOpen = ok;
  return ok;
}

void abiSportsMotionClose(void) {
  if (s_sportsMotionOpen) {
    services::motion_input::close();
    s_sportsMotionOpen = false;
  }
}

bool abiSportsMotionIsOpen(void) {
  return s_sessionActive && s_sportsMotionOpen && services::motion_input::isOpen();
}

int32_t abiSportsMotionPoll(uint32_t nowMs, KamiMotionSample* outSamples, int32_t maxSamples) {
  if (!abiSportsMotionIsOpen()) return 0;
  const int n = services::motion_input::poll(nowMs);
  if (n <= 0 || !outSamples || maxSamples <= 0) return 0;
  const auto* src = services::motion_input::samples();
  if (!src) return 0;
  const int32_t count = n < maxSamples ? static_cast<int32_t>(n) : maxSamples;
  for (int32_t i = 0; i < count; ++i) {
    outSamples[i].ms = src[i].ms;
    outSamples[i].dps[0] = src[i].dps[0];
    outSamples[i].dps[1] = src[i].dps[1];
    outSamples[i].dps[2] = src[i].dps[2];
  }
  return count;
}

void abiSportsMotionCalBegin(uint32_t nowMs, uint16_t holdMs) {
  if (!abiSportsMotionIsOpen()) return;
  services::motion_input::calibrateBegin(nowMs, holdMs);
}

uint8_t abiSportsMotionCalStep(uint32_t nowMs) {
  if (!abiSportsMotionIsOpen()) return 0u;
  return static_cast<uint8_t>(services::motion_input::calibrateStep(nowMs));
}

void abiSportsMotionBias(float outDps[3]) {
  if (!outDps) return;
  const float* b = services::motion_input::bias();
  if (!b) {
    outDps[0] = outDps[1] = outDps[2] = 0.0f;
    return;
  }
  outDps[0] = b[0];
  outDps[1] = b[1];
  outDps[2] = b[2];
}

void abiSportsMotionUpMg(float outMg[3]) {
  if (!outMg) return;
  const float* u = services::motion_input::upMg();
  if (!u) {
    outMg[0] = 0.0f;
    outMg[1] = 0.0f;
    outMg[2] = 1000.0f;
    return;
  }
  outMg[0] = u[0];
  outMg[1] = u[1];
  outMg[2] = u[2];
}

bool abiSportsMotionReadAccel(float outMg[3]) {
  if (!abiSportsMotionIsOpen() || !outMg) return false;
  return services::motion_input::readAccel(outMg);
}

bool abiMicSink(const int16_t* samples, uint32_t count, void*) {
  if (!samples || count == 0u) return true;
  for (uint32_t i = 0u; i < count; ++i) {
    const int32_t v = samples[i];
    const int32_t a = v < 0 ? -v : v;
    s_micSquareSum += static_cast<uint64_t>(static_cast<int64_t>(v) * static_cast<int64_t>(v));
    if (static_cast<uint32_t>(a) > s_micAbsPeak) s_micAbsPeak = static_cast<uint32_t>(a);
  }
  s_micSamples += count;
  return true;
}

bool abiMicStreamOpen(void) {
  if (!s_sessionActive) return false;
  s_micSamples = 0u;
  s_micSquareSum = 0u;
  s_micAbsPeak = 0u;
  const bool ok = s_micStream.open(abiMicSink, nullptr);
  s_micOpen = ok;
  return ok;
}

bool abiMicStreamPollStats(KamiMicWindowStats* outStats) {
  if (!s_sessionActive || !s_micOpen || !s_micStream.isOpen()) return false;
  s_micStream.poll();
  if (outStats) {
    outStats->sample_count = s_micSamples;
    outStats->square_sum = s_micSquareSum;
    outStats->abs_peak = s_micAbsPeak;
  }
  s_micSamples = 0u;
  s_micSquareSum = 0u;
  s_micAbsPeak = 0u;
  return true;
}

void abiMicStreamClose(void) {
  s_micStream.close();
  s_micOpen = false;
  s_micSamples = 0u;
  s_micSquareSum = 0u;
  s_micAbsPeak = 0u;
}

void abiDoodleRollTuning(float outTuning[6]) {
  if (!outTuning) return;
  services::doodle_controls::load();
  const auto& t = services::doodle_controls::tuning();
  outTuning[0] = t.maxSpeedPxPerSec;
  outTuning[1] = t.zeroDeadZoneDeg;
  outTuning[2] = t.softDeadZoneDeg;
  outTuning[3] = t.maxRollDeg;
  outTuning[4] = t.softZoneSpeedFraction;
  outTuning[5] = t.sign;
}

#else  // KAPP_ABI_HOST_TEST

#if !defined(KAPP_ABI_NAV_POP)
void abiNavPop(void) {}
#endif
void abiNotifyActivity(void) {}
void abiWatchdogFeed(void) {}
int16_t abiDisplayWidth(void) { return 280; }
int16_t abiDisplayHeight(void) { return 240; }
int16_t abiDisplayContentTop(void) { return 38; }
uint16_t* abiDisplayCanvasPixels(void) { return nullptr; }
void abiDisplayClear(uint16_t) {}
void abiDisplayFillRect(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayDrawRect(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayFillRoundRect(int16_t, int16_t, int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayDrawRoundRect(int16_t, int16_t, int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayFillCircle(int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayDrawCircle(int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayDrawLine(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayFillTriangle(int16_t, int16_t, int16_t, int16_t, int16_t, int16_t, uint16_t) {}
void abiDisplayDrawText(const char*, int16_t, int16_t, uint16_t, uint16_t, uint8_t) {}
void abiDisplayDrawCenteredText(const char*, int16_t, int16_t, uint16_t, uint16_t, uint8_t) {}
void abiDisplayMarkDirty(int16_t, int16_t) {}
void abiDisplayMarkAllDirty(void) {}
void abiDisplaySetChromeBg(uint16_t, bool) {}
void abiSfxTone(uint16_t, uint16_t, uint16_t, uint8_t) {}
void abiSfxCue(uint8_t) {}
void abiSfxPlayDef(uint8_t, float, float, float, float, float, float, float, float) {}
void abiHapticPulse(uint32_t) {}
void abiHapticRelease(void) {}
uint32_t abiTimeMillis(void) { return 0u; }
uint32_t abiTimeMicros(void) { return 0u; }
uint32_t abiRngU32(void) { return 0x12345678u; }
void abiLogPrint(const char*) {}

bool abiGyroFifoOpen(void) {
  if (!s_sessionActive) return false;
  s_gyroFifoOpen = true;
  return true;
}
bool abiGyroFifoReset(void) { return s_sessionActive && s_gyroFifoOpen; }
void abiGyroFifoClose(void) { s_gyroFifoOpen = false; }
int32_t abiGyroFifoPoll(int32_t outMdps[][3], int32_t maxSamples) {
  if (!s_sessionActive || !s_gyroFifoOpen) return -1;
#if defined(KAPP_ABI_HOST_TEST)
  if (s_simImuEnabled && outMdps && maxSamples > 0) {
    int32_t produced = 0;
    while (produced < maxSamples && s_simImuCount > 0u) {
      outMdps[produced][0] = s_simImuQueue[s_simImuHead][0];
      outMdps[produced][1] = s_simImuQueue[s_simImuHead][1];
      outMdps[produced][2] = s_simImuQueue[s_simImuHead][2];
      s_simImuHead = (s_simImuHead + 1u) % kSimImuQueueCap;
      --s_simImuCount;
      ++produced;
    }
    return produced;
  }
#endif
  return 0;
}
bool abiGyroFifoReadAccel(int32_t outMg[3]) {
  if (!s_sessionActive || !s_gyroFifoOpen || !outMg) return false;
  outMg[0] = 0; outMg[1] = 0; outMg[2] = 1000;
  return true;
}

bool abiSportsMotionOpen(void) {
  if (!s_sessionActive) return false;
  s_sportsMotionOpen = true;
  return true;
}
void abiSportsMotionClose(void) { s_sportsMotionOpen = false; }
bool abiSportsMotionIsOpen(void) { return s_sessionActive && s_sportsMotionOpen; }
int32_t abiSportsMotionPoll(uint32_t, KamiMotionSample*, int32_t) { return 0; }
void abiSportsMotionCalBegin(uint32_t, uint16_t) {}
uint8_t abiSportsMotionCalStep(uint32_t) { return abiSportsMotionIsOpen() ? 1u : 0u; }
void abiSportsMotionBias(float outDps[3]) { if (outDps) { outDps[0] = outDps[1] = outDps[2] = 0.0f; } }
void abiSportsMotionUpMg(float outMg[3]) { if (outMg) { outMg[0] = 0.0f; outMg[1] = 0.0f; outMg[2] = 1000.0f; } }
bool abiSportsMotionReadAccel(float outMg[3]) {
  if (!abiSportsMotionIsOpen() || !outMg) return false;
  outMg[0] = 0.0f; outMg[1] = 0.0f; outMg[2] = 1000.0f;
  return true;
}

bool abiMicStreamOpen(void) {
  if (!s_sessionActive) return false;
  s_micSamples = 0u;
  s_micSquareSum = 0u;
  s_micAbsPeak = 0u;
  s_micOpen = true;
  return true;
}
bool abiMicStreamPollStats(KamiMicWindowStats* outStats) {
  if (!s_sessionActive || !s_micOpen) return false;
  if (outStats) {
    outStats->sample_count = s_micSamples;
    outStats->square_sum = s_micSquareSum;
    outStats->abs_peak = s_micAbsPeak;
  }
  s_micSamples = 0u;
  s_micSquareSum = 0u;
  s_micAbsPeak = 0u;
  return true;
}
void abiMicStreamClose(void) {
  s_micOpen = false;
  s_micSamples = 0u;
  s_micSquareSum = 0u;
  s_micAbsPeak = 0u;
}

void abiDoodleRollTuning(float outTuning[6]) {
  if (!outTuning) return;
  outTuning[0] = 280.0f;
  outTuning[1] = 3.0f;
  outTuning[2] = 5.0f;
  outTuning[3] = 40.0f;
  outTuning[4] = 0.10f;
  outTuning[5] = 1.0f;
}

#endif  // ARDUINO

// ── Deduplicated .kres pin tracking + auto-teardown ─────────────────────────

#if defined(ARDUINO) || defined(KAPP_ABI_HOST_KRES)
bool abiKresAvailable(void) { return core::kres::available(); }

const uint8_t* abiKresLoad(const char* id, size_t* outSize) {
  if (outSize) *outSize = 0;
  if (!s_sessionActive || !id || !id[0]) return nullptr;
  const uint64_t h = core::kres::hashId(id);

  KresPinSlot* target = nullptr;
  KresPinSlot* freeSlot = nullptr;
  for (size_t i = 0u; i < services::kapp_abi::kMaxTrackedKres; ++i) {
    if (s_kresPins[i].refCount > 0u && s_kresPins[i].idHash == h) {
      target = &s_kresPins[i];
      break;
    }
    if (s_kresPins[i].refCount == 0u && !freeSlot) {
      freeSlot = &s_kresPins[i];
    }
  }
  if (!target && !freeSlot) return nullptr;

  const auto view = core::kres::acquire(h);
  if (!view) return nullptr;
  if (target) {
    ++target->refCount;
  } else {
    freeSlot->idHash = h;
    freeSlot->refCount = 1u;
  }
  if (outSize) *outSize = view.size;
  return view.data;
}

void abiKresRelease(const char* id) {
  if (!id || !id[0]) return;
  const uint64_t h = core::kres::hashId(id);
  for (size_t i = 0u; i < services::kapp_abi::kMaxTrackedKres; ++i) {
    if (s_kresPins[i].refCount > 0u && s_kresPins[i].idHash == h) {
      --s_kresPins[i].refCount;
      if (s_kresPins[i].refCount == 0u) s_kresPins[i].idHash = 0u;
      core::kres::release(h);
      return;
    }
  }
}

void reclaimAllKresPins(void) {
  for (size_t i = 0u; i < services::kapp_abi::kMaxTrackedKres; ++i) {
    while (s_kresPins[i].refCount > 0u) {
      core::kres::release(s_kresPins[i].idHash);
      --s_kresPins[i].refCount;
    }
    s_kresPins[i].idHash = 0u;
  }
}
#else
bool abiKresAvailable(void) { return false; }
const uint8_t* abiKresLoad(const char*, size_t* outSize) { if (outSize) *outSize = 0; return nullptr; }
void abiKresRelease(const char*) {}
void reclaimAllKresPins(void) {
  for (size_t i = 0u; i < services::kapp_abi::kMaxTrackedKres; ++i) {
    s_kresPins[i].idHash = 0u;
    s_kresPins[i].refCount = 0u;
  }
}
#endif

void abiSetCoverResumeHooks(void (*onCover)(void), void (*onResume)(void)) {
  if (!s_sessionActive) return;
  s_onCoverHook = onCover;
  s_onResumeHook = onResume;
}

// ── Sandboxed IMU (O(1) lock-free sys_hw snapshot; 0 Core 1 Wire1 reads) ────

bool abiImuReady(void) {
  const auto snap = services::sys_hw::imuSnapshot();
  return snap.ready && snap.valid;
}

bool abiImuReadAxes(int32_t accelMg[3], int32_t gyroMdps[3]) {
  if (!accelMg || !gyroMdps) return false;
  const auto snap = services::sys_hw::imuSnapshot();
  if (!snap.ready || !snap.valid) return false;
  accelMg[0] = snap.accelMg[0];
  accelMg[1] = snap.accelMg[1];
  accelMg[2] = snap.accelMg[2];
  if (snap.gyroValid) {
    gyroMdps[0] = snap.gyroMdps[0];
    gyroMdps[1] = snap.gyroMdps[1];
    gyroMdps[2] = snap.gyroMdps[2];
  } else {
    gyroMdps[0] = 0;
    gyroMdps[1] = 0;
    gyroMdps[2] = 0;
  }
  return true;
}

bool abiImuReadAccel(int32_t accelMg[3]) {
  if (!accelMg) return false;
  const auto snap = services::sys_hw::imuSnapshot();
  if (!snap.ready || !snap.valid) return false;
  accelMg[0] = snap.accelMg[0];
  accelMg[1] = snap.accelMg[1];
  accelMg[2] = snap.accelMg[2];
  return true;
}

// ── Sandboxed Store (strictly prefix-scoped to "kapp_<app_id>") ─────────────

uint32_t abiStoreGetU32(const char* ns, const char* key, uint32_t fallback) {
  const char* scopedNs = nullptr;
  if (!resolveScopedStoreNamespace(ns, scopedNs) || !isValidStoreKey(key)) {
    return fallback;
  }
  return core::store::getU32Ro(scopedNs, key, fallback);
}

bool abiStorePutU32(const char* ns, const char* key, uint32_t value) {
  const char* scopedNs = nullptr;
  if (!resolveScopedStoreNamespace(ns, scopedNs) || !isValidStoreKey(key)) {
    return false;
  }
  return core::store::putU32(scopedNs, key, value);
}

// ── Sandboxed Per-App Capped Heap with Teardown Cleanup ─────────────────────

void* abiMemAlloc(size_t bytes, bool preferPsram) {
  if (!s_sessionActive || bytes == 0u) return nullptr;
  if (bytes > s_heapCapBytes || s_allocBytes > s_heapCapBytes - bytes) return nullptr;
  AllocSlot* slot = findFreeAllocSlot();
  if (!slot) return nullptr;

  void* p = rawAlloc(bytes, preferPsram);
  if (!p) return nullptr;

  slot->ptr   = p;
  slot->bytes = bytes;
  s_allocBytes += bytes;
  ++s_allocCount;
  return p;
}

void* abiMemCalloc(size_t count, size_t size, bool preferPsram) {
  if (!s_sessionActive || count == 0u || size == 0u) return nullptr;
  if (count > SIZE_MAX / size) return nullptr;
  const size_t total = count * size;
  if (total > s_heapCapBytes || s_allocBytes > s_heapCapBytes - total) return nullptr;
  AllocSlot* slot = findFreeAllocSlot();
  if (!slot) return nullptr;

  void* p = rawCalloc(count, size, preferPsram);
  if (!p) return nullptr;

  slot->ptr   = p;
  slot->bytes = total;
  s_allocBytes += total;
  ++s_allocCount;
  return p;
}

void abiMemFree(void* ptr) {
  if (!ptr) return;
  AllocSlot* slot = findAllocSlot(ptr);
  if (!slot) return;  // Ignore double-free or unowned/foreign pointers safely.
  rawFree(slot->ptr);
  s_allocBytes -= slot->bytes;
  slot->ptr   = nullptr;
  slot->bytes = 0u;
  if (s_allocCount > 0u) --s_allocCount;
}

void* abiMemRealloc(void* ptr, size_t bytes, bool preferPsram) {
  if (!s_sessionActive) return nullptr;
  if (!ptr) return abiMemAlloc(bytes, preferPsram);
  if (bytes == 0u) {
    abiMemFree(ptr);
    return nullptr;
  }
  AllocSlot* slot = findAllocSlot(ptr);
  if (!slot) return nullptr;  // Reject unowned/foreign pointers cleanly.

  const size_t baseBytes = s_allocBytes - slot->bytes;
  if (bytes > s_heapCapBytes || baseBytes > s_heapCapBytes - bytes) {
    return nullptr;  // Over-cap: keep original allocation valid and tracked.
  }

  void* next = rawRealloc(ptr, bytes, preferPsram);
  if (!next) return nullptr;

  slot->ptr    = next;
  slot->bytes  = bytes;
  s_allocBytes = baseBytes + bytes;
  return next;
}

const KamiAppAbiV1 kAbiV1 = {
    KAMI_KAPP_ABI_VERSION,
    sizeof(KamiAppAbiV1),
    abiNavPop,
    abiNotifyActivity,
    abiWatchdogFeed,
    abiDisplayWidth,
    abiDisplayHeight,
    abiDisplayContentTop,
    abiDisplayCanvasPixels,
    abiDisplayClear,
    abiDisplayFillRect,
    abiDisplayDrawRect,
    abiDisplayFillRoundRect,
    abiDisplayDrawRoundRect,
    abiDisplayFillCircle,
    abiDisplayDrawCircle,
    abiDisplayDrawLine,
    abiDisplayFillTriangle,
    abiDisplayDrawText,
    abiDisplayDrawCenteredText,
    abiDisplayMarkDirty,
    abiDisplayMarkAllDirty,
    abiDisplaySetChromeBg,
    abiSfxTone,
    abiSfxCue,
    abiHapticPulse,
    abiHapticRelease,
    abiImuReady,
    abiImuReadAxes,
    abiImuReadAccel,
    abiKresAvailable,
    abiKresLoad,
    abiKresRelease,
    abiStoreGetU32,
    abiStorePutU32,
    abiTimeMillis,
    abiTimeMicros,
    abiRngU32,
    abiMemAlloc,
    abiMemCalloc,
    abiMemRealloc,
    abiMemFree,
    abiLogPrint,
    abiGyroFifoOpen,
    abiGyroFifoReset,
    abiGyroFifoClose,
    abiGyroFifoPoll,
    abiGyroFifoReadAccel,
    abiSportsMotionOpen,
    abiSportsMotionClose,
    abiSportsMotionIsOpen,
    abiSportsMotionPoll,
    abiSportsMotionCalBegin,
    abiSportsMotionCalStep,
    abiSportsMotionBias,
    abiSportsMotionUpMg,
    abiSportsMotionReadAccel,
    abiMicStreamOpen,
    abiMicStreamPollStats,
    abiMicStreamClose,
    abiSfxPlayDef,
    abiDoodleRollTuning,
    abiSetCoverResumeHooks,
};

}  // namespace

namespace services {
namespace kapp_abi {

void beginSession(const char* appId, size_t heapCapBytes) {
  if (s_sessionActive || s_allocCount > 0u) {
    endSession();
  }
  s_heapCapBytes       = heapCapBytes ? heapCapBytes : kDefaultHeapCapBytes;
  s_lastReclaimedBytes = 0u;
  s_lastReclaimedCount = 0u;
  s_activeAppId[0]     = '\0';
  s_expectedReqNs[0]   = '\0';
  s_scopedNvsNs[0]     = '\0';
  s_onCoverHook        = nullptr;
  s_onResumeHook       = nullptr;
  s_gyroOpenBeforeCover   = false;
  s_sportsOpenBeforeCover = false;
  s_micOpenBeforeCover    = false;

  if (isValidAppId(appId)) {
    snprintf(s_activeAppId, sizeof(s_activeAppId), "%s", appId);
    snprintf(s_expectedReqNs, sizeof(s_expectedReqNs), "kapp_%s", s_activeAppId);
    buildScopedNvsNamespace(s_activeAppId, s_scopedNvsNs);
  }
  s_sessionActive = true;
}

void endSession() {
  size_t reclaimedBytes = 0u;
  size_t reclaimedCount = 0u;
  for (size_t i = 0u; i < kMaxTrackedAllocs; ++i) {
    if (s_allocs[i].ptr != nullptr) {
      rawFree(s_allocs[i].ptr);
      reclaimedBytes += s_allocs[i].bytes;
      ++reclaimedCount;
      s_allocs[i].ptr   = nullptr;
      s_allocs[i].bytes = 0u;
    }
  }
  s_allocCount         = 0u;
  s_allocBytes         = 0u;
  s_lastReclaimedBytes = reclaimedBytes;
  s_lastReclaimedCount = reclaimedCount;
#ifdef ARDUINO
  if (reclaimedCount > 0u) {
    Serial.printf("[kapp_abi] reclaimed %u leaked alloc(s) (%u B) for '%s'\n",
                  static_cast<unsigned>(reclaimedCount),
                  static_cast<unsigned>(reclaimedBytes),
                  s_activeAppId[0] ? s_activeAppId : "?");
  }
#endif
  abiMicStreamClose();
  abiGyroFifoClose();
  abiSportsMotionClose();
  reclaimAllKresPins();
#if defined(ORIGAMI_DEV_SERIAL_INPUT) || defined(KAPP_ABI_HOST_TEST)
  simImuResetState(false);
#endif

  s_onCoverHook           = nullptr;
  s_onResumeHook          = nullptr;
  s_gyroOpenBeforeCover   = false;
  s_sportsOpenBeforeCover = false;
  s_micOpenBeforeCover    = false;

  s_activeAppId[0]   = '\0';
  s_expectedReqNs[0] = '\0';
  s_scopedNvsNs[0]   = '\0';
  s_sessionActive    = false;
#ifdef ARDUINO
  services::vibration::release(services::vibration::Owner::Widget);
#endif
}

void onCover() {
  if (!s_sessionActive) return;
#ifdef ARDUINO
  services::vibration::release(services::vibration::Owner::Widget);
#endif
  if (s_onCoverHook) s_onCoverHook();

  s_micOpenBeforeCover    = s_micOpen;
  s_gyroOpenBeforeCover   = s_gyroFifoOpen;
  s_sportsOpenBeforeCover = s_sportsMotionOpen;
  if (s_micOpen) abiMicStreamClose();
  if (s_gyroFifoOpen) abiGyroFifoClose();
  if (s_sportsMotionOpen) abiSportsMotionClose();
}

void onResume() {
  if (!s_sessionActive) return;
  if (s_micOpenBeforeCover) {
    s_micOpenBeforeCover = false;
    abiMicStreamOpen();
  }
  if (s_gyroOpenBeforeCover) {
    s_gyroOpenBeforeCover = false;
    abiGyroFifoOpen();
  }
  if (s_sportsOpenBeforeCover) {
    s_sportsOpenBeforeCover = false;
    abiSportsMotionOpen();
  }
  if (s_onResumeHook) s_onResumeHook();
}

bool sessionActive() { return s_sessionActive; }
const char* activeAppId() { return s_activeAppId; }
const char* scopedStoreNamespace() { return s_scopedNvsNs; }
size_t trackedAllocBytes() { return s_allocBytes; }
size_t trackedAllocCount() { return s_allocCount; }
size_t trackedKresPinCount() {
  size_t total = 0u;
  for (size_t i = 0u; i < kMaxTrackedKres; ++i) {
    total += s_kresPins[i].refCount;
  }
  return total;
}
size_t heapCapBytes() { return s_heapCapBytes; }
size_t lastReclaimedBytes() { return s_lastReclaimedBytes; }
size_t lastReclaimedCount() { return s_lastReclaimedCount; }
bool isMicStreamOpen() { return s_micOpen; }
bool isGyroFifoOpen() { return s_gyroFifoOpen; }
bool isSportsMotionOpen() { return s_sportsMotionOpen; }

#if defined(ORIGAMI_DEV_SERIAL_INPUT) || defined(KAPP_ABI_HOST_TEST)
void simImuSetMode(bool enabled) {
  s_simImuEnabled = enabled;
  s_simImuLastMs  = 0u;
  s_simImuAccumUs = 0u;
  if (!enabled) {
    s_simImuHead  = 0u;
    s_simImuCount = 0u;
  }
}

bool simImuEnabled() { return s_simImuEnabled; }

void simImuClear() {
  simImuResetState(true);
}

size_t simImuQueued() { return s_simImuCount; }

bool simImuEnqueueSwing(SimSwingKind kind, float peakDps, uint16_t durationMs) {
  if (peakDps < 50.0f) peakDps = 50.0f;
  if (peakDps > 1500.0f) peakDps = 1500.0f;
  if (durationMs < 40u) durationMs = 40u;
  if (durationMs > 500u) durationMs = 500u;

  const size_t pulseSamples = static_cast<size_t>((static_cast<uint32_t>(durationMs) * 104u + 500u) / 1000u);
  const size_t nPulse = pulseSamples < 4u ? 4u : (pulseSamples > 64u ? 64u : pulseSamples);
  constexpr size_t kTailQuiet = 6u;
  if (s_simImuCount + nPulse + kTailQuiet > kSimImuQueueCap) return false;

  constexpr float kPi = 3.14159265f;
  for (size_t i = 0u; i < nPulse; ++i) {
    const float phase = static_cast<float>(i + 1u) / static_cast<float>(nPulse + 1u);
    const float amp = sinf(phase * kPi) * peakDps;
    const int32_t mdps = static_cast<int32_t>(amp * 1000.0f);
    if (kind == SimSwingKind::Forehand) {
      simImuPush(0, 0, mdps);
    } else if (kind == SimSwingKind::Backhand) {
      simImuPush(0, 0, -mdps);
    } else {
      // Overhead serve: strong pitch + yaw rotation so totalDps peaks well above serveDps.
      simImuPush(mdps, 0, mdps / 2);
    }
  }
  for (size_t i = 0u; i < kTailQuiet; ++i) {
    simImuPush(0, 0, 0);
  }
  return true;
}
#endif

}  // namespace kapp_abi
}  // namespace services

extern "C" const KamiAppAbiV1* kami_kapp_abi_v1(void) {
  return &kAbiV1;
}

#endif  // defined(ARDUINO) || defined(KAPP_ABI_HOST_TEST)
