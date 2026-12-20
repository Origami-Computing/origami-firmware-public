#include "hal/hal_audio.h"
#include "hal/audio_retirement.h"
#include <Arduino.h>
#include <atomic>
#include <math.h>
#include <string.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#ifndef ARDUINO
#include <thread>
#endif
#include "Pins.h"
#include "core/store.h"
#include "hal/hal_bus.h"
#include "hal/hal_io.h"
#include "services/media_volume.h"
#include "sfx/sfx.h"

#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#endif

// Sample rate for microphone
#define MIC_SAMPLE_RATE 48000

namespace hal {
namespace audio {

namespace {
constexpr char kAudioPrefsNs[] = "halaud";
constexpr char kAudioPrefsRouteKey[] = "out";

static OutputRoute outputRouteClampU8(uint8_t v) {
  if (v > static_cast<uint8_t>(OutputRoute::Auto)) return OutputRoute::Both;
  return static_cast<OutputRoute>(v);
}
}  // namespace

static Adafruit_TLV320DAC3100 s_codec;
static std::atomic<bool> s_codecInitialized{false};
static bool s_micInstalled = false;
static std::atomic<bool> s_txInstalled{false};
static std::atomic<uint32_t> s_txGeneration{0};
static size_t s_txDmaBytes = 0;
static size_t s_txDmaOffset = 0;
static uint8_t s_txUpsampleFactor = 1u;
static int16_t s_txPrevL = 0;
static int16_t s_txPrevR = 0;
static std::atomic<uint32_t> s_codecConfigGeneration{0};

// Codec mode tracker — avoids redundant `configureForPlayback()` calls (each one
// does ~30 ms of I2C register writes; running it
// when the codec is already in playback mode is a pure UI-latency hit).
enum class CodecMode : uint8_t { Unknown, Playback, Recording };
static std::atomic<CodecMode> s_codecMode{CodecMode::Unknown};

static bool s_outputRouteLoaded = false;
static std::atomic<bool> s_routeApplyDeferred{false};
static std::atomic<OutputRoute> s_outputRoute{OutputRoute::Both};
static std::atomic<OutputRoute> s_effectiveOutputRoute{OutputRoute::Both};
static std::atomic<bool> s_headsetDetectionReady{false};
static std::atomic<bool> s_bgHeadsetPolling{false};
static std::atomic<uint8_t> s_cachedHeadsetStatus{0xFF};
static bool s_headphonesPresent = false;
static uint8_t s_headsetCandidate = 0xFF;
static uint32_t s_headsetPollMs = 0;
static uint32_t s_headsetCandidateMs = 0;
static constexpr uint32_t kHeadsetPollMs = 50;
static constexpr uint32_t kHeadsetDebounceMs = 100;

// Headphone amp state, as last written: "muted" means the HPL/HPR drivers are
// muted (page 1 regs 40/41 bit 2) AND powered down (page 1 reg 31 bits 7/6),
// the codec's reset default. The amp is only on while the route includes
// headphones and I2S TX is running. Listening tests on rev-4 (2026-12-03) showed
// a powered-but-muted HP driver is itself audible as static in headphones; only
// powering it down removes it. Power-up/down use the codec's pop-removal timing
// programmed in configureForPlayback().
static std::atomic<bool> s_hpMuted{true};
static std::atomic<bool> s_hpDriverPowered{false};
// The resolved output route includes headphones (set by enableHeadphonePath).
static bool s_hpRouteWanted = false;
// True while a jack insertion/removal is being debounced; keeps the HP amp off
// so contact chatter during playback isn't amplified.
static bool s_jackSettling = false;
static std::atomic<uint32_t> s_hpUnmutes{0};
static std::atomic<uint32_t> s_hpMutes{0};

static std::atomic<uint32_t> s_guardSampleRate{0};
static std::atomic<bool> s_guardSpeakerEnabled{false};
static std::atomic<bool> s_spkMuted{true};
static std::atomic<bool> s_spkRouteWanted{false};
static std::atomic<uint8_t> s_hwAttenAppliedSteps{0};
static std::atomic<uint8_t> s_pllNdac{0};
static std::atomic<bool> s_pllPowered{false};
static std::atomic<uint16_t> s_fixedProbeScaleBp{0};
static std::atomic<uint32_t> s_txWriteInFlight{0};

static uint8_t txWireUpsampleFactor(uint32_t sampleRate) {
  // TLV320DAC3100 derives its PLL from I2S BCLK (32 * fs). At 22.05 kHz (705.6 kHz)
  // and 16 kHz (512 kHz) BCLK sits near TI's 512 kHz floor and can intermittently
  // fail PLL lock (~10-20% after rate switches). Integer upsampling low-rate TX
  // onto 44.1/48 kHz keeps BCLK in 1.41-1.54 MHz (P=1, R=4, J=16, NDAC=2) for
  // every SFX and HD stream with zero API changes to callers.
  if (sampleRate > 0u && sampleRate <= 16000u) return 3u;  // 16000 -> 48000 Hz
  if (sampleRate > 0u && sampleRate <= 24000u) return 2u;  // 22050 -> 44100 Hz, 24000 -> 48000 Hz
  return 1u;
}

PllConfig computePllConfigForRate(uint32_t sampleRate) {
  PllConfig cfg{};
  if (sampleRate == 0u) return cfg;
  // BCLK = 32 * fs; with P=1, R=4, D=0, MDAC=8, DOSR=128 and J = 8 * NDAC:
  //   PLL_CLK = 128 * J * fs = 1024 * NDAC * fs  (target ~94 MHz in [80, 110] MHz).
  //   fs_out  = PLL_CLK / (NDAC * MDAC * DOSR) = fs (exact).
  uint32_t ndac = (94000000u + (512u * sampleRate)) / (1024u * sampleRate);
  if (ndac < 1u) ndac = 1u;
  if (ndac > 8u) ndac = 8u;  // J = 8*ndac <= 64, R*J <= 256 <= 259 (TI SLAS894)
  cfg.p = 1u;
  cfg.r = 4u;
  cfg.ndac = (uint8_t)ndac;
  cfg.j = (uint8_t)(8u * ndac);
  cfg.d = 0u;
  cfg.mdac = 8u;
  cfg.dosr = 128u;
  return cfg;
}

uint8_t computeSpeakerExtraAttenSteps(int targetBp, bool* outDisconnected) {
  if (targetBp <= 0) {
    if (outDisconnected) *outDisconnected = true;
    return 0u;
  }
  if (outDisconnected) *outDisconnected = false;
  if (targetBp >= 10000) return 0u;
  const float ratio = (float)targetBp / 10000.0f;
  const float attenDb = -20.0f * log10f(ratio);
  // Floor minus 2 half-dB steps (1.0 dB digital headroom) so txWriteGuarded()'s
  // inverse makeup gain can never overshoot and hard-clip at the 32,767 rail.
  int steps = (int)floorf(attenDb * 2.0f) - 2;
  if (steps < 0) steps = 0;
  if (steps > (int)kSpeakerAnalogAttenMaxExtraSteps) {
    steps = (int)kSpeakerAnalogAttenMaxExtraSteps;
  }
  return (uint8_t)steps;
}

static int speakerTargetGainBp() {
#if !defined(EE_PERIPHERAL_TEST)
  const uint16_t probeBp = s_fixedProbeScaleBp.load(std::memory_order_acquire);
  int bp = probeBp > 0 ? (int)probeBp : services::audio::media_volume::scaledVolumeBasisPoints();
  if (bp > (int)services::audio::media_volume::kSpeakerMaxGainBasisPoints) {
    bp = (int)services::audio::media_volume::kSpeakerMaxGainBasisPoints;
  }
  return bp < 0 ? 0 : bp;
#else
  return 2000;
#endif
}

static bool spkShouldMute() {
  return !s_spkRouteWanted.load(std::memory_order_acquire) ||
         !s_txInstalled.load(std::memory_order_acquire) ||
         (speakerTargetGainBp() <= 0);
}

struct GuardRegs {
  uint8_t p0r65 = 0;
  uint8_t p0r66 = 0;
  uint8_t p1r38 = 0;
  uint8_t p1r42 = 0;
  uint8_t p1r31 = 0;
  uint8_t p1r40 = 0;
  uint8_t p1r41 = 0;
  bool ok = false;
};

struct ClockRegs {
  uint8_t p0r04 = 0;
  uint8_t p0r05 = 0;
  uint8_t p0r06 = 0;
  uint8_t p0r11 = 0;
  uint8_t p0r12 = 0;
  uint8_t p0r63 = 0;
  uint8_t p1r33 = 0;
  bool ok = false;
};

static portMUX_TYPE s_guardMux = portMUX_INITIALIZER_UNLOCKED;
// PSRAM-backed 16-entry ring buffer (zero internal DRAM / Flash .data; accessed under
// s_guardRingMutex in task context only, never inside portENTER_CRITICAL).
alignas(GuardEntry) EXT_RAM_BSS_ATTR static uint8_t s_guardRingStorage[GuardSnapshot::kRingSize][sizeof(GuardEntry)];
static bool s_guardRingCleared = false;
static SemaphoreHandle_t s_guardRingMutex = nullptr;
static size_t s_guardHead = 0;
static size_t s_guardCount = 0;
static uint32_t s_guardTotalAnomalies = 0;
static uint32_t s_guardPcmAnomalies = 0;
static uint32_t s_guardRegAnomalies = 0;
static uint32_t s_guardTxAttenuations = 0;
static uint16_t s_guardLastExpectedMaxPcm = 0;
static uint16_t s_guardLastBurstPeakPcm = 0;
static uint16_t s_guardLastBurstRmsPcm = 0;
static uint16_t s_guardMaxObservedPeakPcm = 0;
static uint32_t s_guardLastDumpMs = 0;
static uint32_t s_guardLastDumpTxGen = 0;
static GuardRegs s_guardLastRegs{};

static SemaphoreHandle_t s_audioStateMutex = nullptr;
static portMUX_TYPE s_audioStateInitMux = portMUX_INITIALIZER_UNLOCKED;
static bool s_applyingOutputRoute = false;

static void ensureAudioStateMutex() {
  if (s_audioStateMutex) return;
  portENTER_CRITICAL(&s_audioStateInitMux);
  if (!s_audioStateMutex) {
    s_audioStateMutex = xSemaphoreCreateRecursiveMutex();
  }
  portEXIT_CRITICAL(&s_audioStateInitMux);
}

static bool lockGuardRing() {
  if (!s_guardRingMutex) {
    portENTER_CRITICAL(&s_audioStateInitMux);
    if (!s_guardRingMutex) {
      s_guardRingMutex = xSemaphoreCreateMutex();
    }
    portEXIT_CRITICAL(&s_audioStateInitMux);
  }
  return s_guardRingMutex && xSemaphoreTake(s_guardRingMutex, portMAX_DELAY) == pdTRUE;
}

static void unlockGuardRing() {
  if (s_guardRingMutex) xSemaphoreGive(s_guardRingMutex);
}

static GuardEntry* guardRingPtr() {
  if (!s_guardRingCleared) {
    memset(s_guardRingStorage, 0, sizeof(s_guardRingStorage));
    s_guardRingCleared = true;
  }
  return reinterpret_cast<GuardEntry*>(s_guardRingStorage);
}

static void guardPushRing(const GuardEntry& e) {
  if (!lockGuardRing()) return;
  GuardEntry* ring = guardRingPtr();
  ring[s_guardHead] = e;
  s_guardHead = (s_guardHead + 1u) % GuardSnapshot::kRingSize;
  if (s_guardCount < GuardSnapshot::kRingSize) ++s_guardCount;
  unlockGuardRing();
}

struct AudioStateGuard {
  bool locked = false;
  AudioStateGuard() {
    if (retirementPending()) return;
    ensureAudioStateMutex();
    if (s_audioStateMutex) {
      locked = xSemaphoreTakeRecursive(s_audioStateMutex, portMAX_DELAY) == pdTRUE;
    }
  }
  ~AudioStateGuard() {
    if (locked && s_audioStateMutex) {
      xSemaphoreGiveRecursive(s_audioStateMutex);
    }
  }
};

static const char* guardRouteName(OutputRoute r) {
  switch (r) {
    case OutputRoute::Both: return "both";
    case OutputRoute::SpeakerOnly: return "spk";
    case OutputRoute::HeadphonesOnly: return "hp";
    case OutputRoute::Auto: return "auto";
  }
  return "?";
}

const char* guardEventName(GuardEventType ev) {
  static const char* const kNames[] = {
      "init", "cfg", "rdy", "rt", "micE", "wake", "slp",
      "txB", "txE", "pcmA", "regA", "hpM", "def",
      "man", "att"};
  const size_t idx = static_cast<size_t>(ev);
  return idx < (sizeof(kNames) / sizeof(kNames[0])) ? kNames[idx] : "?";
}

static uint16_t guardRms16(float sumSq, size_t count) {
  if (count == 0u) return 0u;
  const float rms = sqrtf(sumSq / (float)count);
  return rms >= 65535.0f ? 65535u : (uint16_t)rms;
}

static void guardComputeVolumes(bool regsValid, uint8_t regP1R38,
                                uint8_t* outSfxVol, uint8_t* outMediaVol,
                                uint16_t* outExpectedMaxPcm) {
#if !defined(EE_PERIPHERAL_TEST)
  const int mediaV = services::audio::media_volume::volume();
  const int sfxV = sfx::volume();
  const int mediaBp = services::audio::media_volume::scaledVolumeBasisPoints();
  const int overrideBp = services::audio::media_volume::gainOverrideBasisPoints();
  const uint16_t probeBp = s_fixedProbeScaleBp.load(std::memory_order_acquire);
  const OutputRoute eff = s_effectiveOutputRoute.load(std::memory_order_seq_cst);
  const bool spkActive = (eff != OutputRoute::HeadphonesOnly) ||
                         s_routeApplyDeferred.load(std::memory_order_acquire) ||
                         s_guardSpeakerEnabled.load(std::memory_order_acquire) ||
                         (regsValid && ((regP1R38 & 0x80u) != 0u));
  const int hwCeilingBp = spkActive
      ? (int)services::audio::media_volume::kSpeakerMaxGainBasisPoints
      : (probeBp > 0 ? 5000 : (overrideBp >= 0 ? overrideBp : 3000));
  int expectedBp = probeBp > 0 ? (int)probeBp : mediaBp;
  if (expectedBp > hwCeilingBp) expectedBp = hwCeilingBp;
  if (expectedBp < 0) expectedBp = 0;
  if (outSfxVol) *outSfxVol = (uint8_t)(sfxV < 0 ? 0 : (sfxV > 100 ? 100 : sfxV));
  if (outMediaVol) *outMediaVol = (uint8_t)(mediaV < 0 ? 0 : (mediaV > 100 ? 100 : mediaV));
  if (outExpectedMaxPcm) {
    uint16_t maxPcm = (uint16_t)(((uint32_t)32767u * (uint32_t)expectedBp + 9999u) / 10000u);
    if (spkActive && maxPcm > kSpeakerMaxPcm) maxPcm = kSpeakerMaxPcm;
    *outExpectedMaxPcm = maxPcm;
  }
#else
  (void)regsValid;
  (void)regP1R38;
  if (outSfxVol) *outSfxVol = 0;
  if (outMediaVol) *outMediaVol = 0;
  if (outExpectedMaxPcm) *outExpectedMaxPcm = kSpeakerMaxPcm;
#endif
}

static bool guardIsRegisterAnomaly(const GuardRegs& regs) {
  if (!regs.ok || !s_codecInitialized.load(std::memory_order_acquire) ||
      s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    return false;
  }
  if (regs.p0r65 != 0x00u || regs.p0r66 != 0x00u) return true;
  // Speaker PGA gain bits 4:3 MUST stay at 6 dB (0x00); mute bit 2 MUST match s_spkMuted.
  if ((regs.p1r42 & 0x18u) != 0x00u) return true;
  const bool spkUnmuted = !s_spkMuted.load(std::memory_order_acquire);
  if ((regs.p1r42 & 0x04u) != (spkUnmuted ? 0x04u : 0x00u)) return true;
  const OutputRoute eff = s_effectiveOutputRoute.load(std::memory_order_acquire);
  if (eff == OutputRoute::HeadphonesOnly) {
    // Speaker routing bit 7 MUST be cleared on HeadphonesOnly (accepts 0x00 or POR 0x7F).
    if ((regs.p1r38 & 0x80u) != 0u) return true;
  } else {
    bool disconnected = false;
    const uint8_t extraSteps = computeSpeakerExtraAttenSteps(speakerTargetGainBp(), &disconnected);
    if (disconnected) {
      if ((regs.p1r38 & 0x80u) != 0u) return true;
    } else {
      const uint8_t expectedP1R38 = (uint8_t)(0x80u | (kSpeakerAnalogAttenCode + extraSteps));
      if (regs.p1r38 != expectedP1R38) return true;
    }
  }
  const bool hpOn = !s_hpMuted.load(std::memory_order_acquire);
  const bool hpDriverOn = hpOn || s_hpDriverPowered.load(std::memory_order_acquire);
  if ((regs.p1r31 & 0xC0u) != (hpDriverOn ? 0xC0u : 0x00u)) return true;
  if ((regs.p1r40 & 0x7Cu) != (hpOn ? 0x04u : 0x00u)) return true;
  if ((regs.p1r41 & 0x7Cu) != (hpOn ? 0x04u : 0x00u)) return true;
  return false;
}

static GuardRegs readGuardRegs(bool* outMutexTimedOut = nullptr, bool* outWire1Paused = nullptr);

static void guardRecordEvent(GuardEventType ev, bool readRegsNow,
                             uint16_t peakPcm, uint16_t rmsPcm,
                             bool forceDump,
                             const GuardRegs* preReadRegs) {
  GuardRegs regs{};
  if (preReadRegs) {
    regs = *preReadRegs;
  } else if (readRegsNow) {
    regs = readGuardRegs();
  } else {
    portENTER_CRITICAL(&s_guardMux);
    regs = s_guardLastRegs;
    portEXIT_CRITICAL(&s_guardMux);
  }
  uint8_t sfxV = 0;
  uint8_t mediaV = 0;
  uint16_t expectedMax = 0;
  guardComputeVolumes(regs.ok, regs.p1r38, &sfxV, &mediaV, &expectedMax);

  const bool regAnom = (ev == GuardEventType::RegAnomaly) ||
                       ((readRegsNow || preReadRegs != nullptr) && guardIsRegisterAnomaly(regs));
  const bool pcmAnom = (ev == GuardEventType::TxPcmAnomaly) ||
                       (ev != GuardEventType::TxPcmAttenuated && peakPcm > expectedMax);

  GuardEntry entry{};
  entry.ms = millis();
  entry.sampleRate = s_guardSampleRate.load(std::memory_order_acquire);
  entry.event = ev;
  entry.route = s_outputRoute.load(std::memory_order_acquire);
  entry.effectiveRoute = s_effectiveOutputRoute.load(std::memory_order_acquire);
  entry.speakerEnabled = regs.ok ? ((regs.p1r38 & 0x80u) != 0u ? 1u : 0u)
                                 : (s_guardSpeakerEnabled.load(std::memory_order_acquire) ? 1u : 0u);
  entry.hpMuted = s_hpMuted.load(std::memory_order_acquire) ? 1u : 0u;
  entry.deferred = s_routeApplyDeferred.load(std::memory_order_acquire) ? 1u : 0u;
  entry.i2cOk = regs.ok ? 1u : 0u;
  entry.sfxVol = sfxV;
  entry.mediaVol = mediaV;
  entry.expectedMaxPcm = expectedMax;
  entry.actualPeakPcm = peakPcm;
  entry.actualRmsPcm = rmsPcm;
  entry.regP0R65 = regs.p0r65;
  entry.regP0R66 = regs.p0r66;
  entry.regP1R38 = regs.p1r38;
  entry.regP1R42 = regs.p1r42;
  entry.regP1R31 = regs.p1r31;
  entry.regP1R40 = regs.p1r40;
  entry.regP1R41 = regs.p1r41;

  bool shouldDump = forceDump;
  portENTER_CRITICAL(&s_guardMux);
  s_guardLastExpectedMaxPcm = expectedMax;
  if (ev != GuardEventType::TxPcmAttenuated && peakPcm > s_guardMaxObservedPeakPcm) {
    s_guardMaxObservedPeakPcm = peakPcm;
  }
  if (ev == GuardEventType::TxPcmAttenuated) {
    ++s_guardTxAttenuations;
  }
  if (pcmAnom) {
    ++s_guardPcmAnomalies;
    ++s_guardTotalAnomalies;
  }
  if (regAnom) {
    ++s_guardRegAnomalies;
    ++s_guardTotalAnomalies;
  }
  if (pcmAnom || regAnom) {
    const uint32_t now = entry.ms;
    const uint32_t curGen = s_txGeneration.load(std::memory_order_acquire);
    if ((uint32_t)(now - s_guardLastDumpMs) >= 500u ||
        s_guardLastDumpTxGen != curGen) {
      s_guardLastDumpMs = now;
      s_guardLastDumpTxGen = curGen;
      shouldDump = true;
    }
  }
  portEXIT_CRITICAL(&s_guardMux);

  guardPushRing(entry);
  if (regAnom && ev != GuardEventType::RegAnomaly && ev != GuardEventType::TxPcmAnomaly) {
    entry.event = GuardEventType::RegAnomaly;
    guardPushRing(entry);
  }

  if (shouldDump) {
    guardDumpSerial(pcmAnom ? (regAnom ? "pcm+reg_anomaly" : "pcm_anomaly")
                            : "reg_anomaly");
  }
}

static void guardEvent(GuardEventType ev, bool readRegsNow = false) {
  guardRecordEvent(ev, readRegsNow, 0, 0, false, nullptr);
}

static void outputRouteApplyFromNvs();  // defined below, called from configureForPlayback()
static void applyOutputRoute();

static bool hpShouldMute() {
  return !s_hpRouteWanted || !s_txInstalled || s_jackSettling;
}

struct CodecI2cGuard {
  bool locked = false;
  explicit CodecI2cGuard(uint32_t timeoutMs = 150u) {
    locked = hal::bus::lockI2c(pdMS_TO_TICKS(timeoutMs));
  }
  ~CodecI2cGuard() {
    if (locked) hal::bus::unlockI2c();
  }
  explicit operator bool() const { return locked; }
};

// Raw amp write, caller holds hal::bus::lockI2c(). Mute before power-down; power-up before unmute.
static bool writeHeadphoneAmpUnlocked(bool off) {
  if (off) {
    return s_codec.configureHPL_PGA(0, false) && s_codec.configureHPR_PGA(0, false) &&
           s_codec.configureHeadphoneDriver(false, false, TLV320_HP_COMMON_1_35V, false);
  }
  return s_codec.configureHeadphoneDriver(true, true, TLV320_HP_COMMON_1_35V, false) &&
         s_codec.configureHPL_PGA(0, true) && s_codec.configureHPR_PGA(0, true);
}

static bool writeHeadphoneAmp(bool off) {
  CodecI2cGuard guard;
  if (!guard) return false;
  return writeHeadphoneAmpUnlocked(off);
}

static bool writeSpeakerAmpMute(bool mute) {
  AudioStateGuard stateGuard;
  if (!s_codecInitialized || s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    return true;
  }
  mute = mute || !s_spkRouteWanted.load(std::memory_order_acquire) || (speakerTargetGainBp() <= 0);
  if (mute == s_spkMuted.load(std::memory_order_acquire)) return true;
  CodecI2cGuard guard(150u);
  if (!guard || !s_codec.configureSPK_PGA(TLV320_SPK_GAIN_6DB, !mute)) {
    s_routeApplyDeferred.store(true, std::memory_order_release);
    return false;
  }
  s_spkMuted.store(mute, std::memory_order_release);
  return true;
}

static bool powerDownClocksUnlocked() {
  // TI SLAS894 Section 7.3.12: mute and power down the DAC digital path BEFORE
  // disabling NDAC/MDAC/PLL so the sigma-delta modulator never latches into
  // limit-cycle oscillation when clocks stop or change sample-rate family.
  bool ok = s_codec.setDACVolumeControl(true, true, TLV320_VOL_INDEPENDENT);
  ok &= s_codec.setDACDataPath(false, false, TLV320_DAC_PATH_MIXED,
                               TLV320_DAC_PATH_NORMAL, TLV320_VOLUME_STEP_1SAMPLE);
  ok &= s_codec.setNDAC(false, 2);
  ok &= s_codec.setMDAC(false, 8);
  ok &= s_codec.powerPLL(false);
  if (ok) {
    s_pllNdac.store(0u, std::memory_order_release);
    s_pllPowered.store(false, std::memory_order_release);
  }
  return ok;
}

static bool powerDownClocks() {
  if (retirementPending() || !s_codecInitialized ||
      s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    s_pllNdac.store(0u, std::memory_order_release);
    s_pllPowered.store(false, std::memory_order_release);
    return true;
  }
  CodecI2cGuard guard(150u);
  if (!guard) return false;
  return powerDownClocksUnlocked();
}

static uint8_t desiredHeadphoneVolCode();

// Start PLL onto an ALREADY-CLOCKING I2S BCLK (per TI SLAS894 Section 7.3.10),
// optionally ramping the HP driver's common-mode DC bias in parallel while
// HPL/HPR PGAs remain muted, wait for both PLL lock (>=10 ms) and HP pop-removal
// ramp (~19 ms), and only then enable NDAC/MDAC.
static bool startPllOnLiveBclk(uint32_t sampleRate, bool prePowerHpDriver) {
  if (retirementPending() || !s_codecInitialized ||
      s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    return true;
  }
  const PllConfig pll = computePllConfigForRate(sampleRate);
  bool pllStartOk = false;
  {
    CodecI2cGuard guard(150u);
    if (!guard) return false;
    bool ok = powerDownClocksUnlocked();
    ok &= s_codec.setPLLValues(pll.p, pll.r, pll.j, pll.d);
    ok &= s_codec.setDOSR(pll.dosr);
    ok &= s_codec.powerPLL(true);
    pllStartOk = ok;
    if (prePowerHpDriver && !s_hpDriverPowered.load(std::memory_order_acquire)) {
      const uint8_t hpCode = desiredHeadphoneVolCode();
      if (s_codec.setHPLVolume(true, hpCode) && s_codec.setHPRVolume(true, hpCode) &&
          s_codec.configureHPL_PGA(0, false) && s_codec.configureHPR_PGA(0, false) &&
          s_codec.configureHeadphoneDriver(true, true, TLV320_HP_COMMON_1_35V, false)) {
        s_hpDriverPowered.store(true, std::memory_order_release);
      }
    }
  }
  if (!pllStartOk) return false;
  // Wait 25 ms while I2S clocks digital silence and amps remain muted:
  // covers both TI SLAS894's 10 ms PLL lock time on live BCLK AND TLV320's
  // 15.3 ms + 3.9 ms headphone pop-removal DC bias ramp.
  vTaskDelay(pdMS_TO_TICKS(25));
  bool clkOk = false;
  {
    CodecI2cGuard guard(150u);
    if (!guard) return false;
    clkOk = s_codec.setNDAC(true, pll.ndac) && s_codec.setMDAC(true, pll.mdac);
    if (clkOk) {
      // Power up and soft-unmute DAC cleanly AFTER NDAC/MDAC clocks are live so
      // the sigma-delta modulator resets cleanly on every sample-rate change.
      clkOk &= s_codec.setDACDataPath(true, true, TLV320_DAC_PATH_MIXED,
                                      TLV320_DAC_PATH_NORMAL, TLV320_VOLUME_STEP_1SAMPLE);
      clkOk &= s_codec.setDACVolumeControl(false, false, TLV320_VOL_INDEPENDENT);
    }
    if (clkOk) {
      s_pllNdac.store(pll.ndac, std::memory_order_release);
      s_pllPowered.store(true, std::memory_order_release);
    }
  }
  if (clkOk) {
    // Allow DAC interpolator + 1-sample/step soft-unmute ramp (~5.8 ms @ 22.05 kHz,
    // ~7.9 ms @ 16 kHz) to complete at digital zero BEFORE unmuting output PGAs.
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return clkOk;
}

static uint8_t desiredHeadphoneVolCode() {
  const OutputRoute eff = s_effectiveOutputRoute.load(std::memory_order_acquire);
  const uint8_t extraSteps = (eff != OutputRoute::HeadphonesOnly)
      ? s_hwAttenAppliedSteps.load(std::memory_order_acquire) : 0u;
  return (uint8_t)(4u + extraSteps);
}

static void writeHeadphoneMute(bool mute) {
  AudioStateGuard stateGuard;
  if (!s_codecInitialized || s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) return;
  mute = mute || !s_hpRouteWanted;
  if (mute == s_hpMuted.load(std::memory_order_acquire) &&
      (!mute || !s_hpDriverPowered.load(std::memory_order_acquire))) {
    return;
  }
  // When unmuting headphones, write the route-matched HPL/HPR analog attenuation
  // BEFORE powering on and unmuting the HP drivers so earbuds can never receive
  // unattenuated (-2 dB) audio while makeup gain is active. If the HP driver was
  // powered down, ramp its common-mode bias while muted before unmuting the PGAs
  // (skipped when startPllOnLiveBclk already completed the ramp in parallel).
  bool ok = false;
  if (!mute) {
    if (!s_hpDriverPowered.load(std::memory_order_acquire)) {
      bool rampStarted = false;
      {
        CodecI2cGuard guard(150u);
        if (guard) {
          const uint8_t hpCode = desiredHeadphoneVolCode();
          rampStarted = s_codec.setHPLVolume(true, hpCode) && s_codec.setHPRVolume(true, hpCode) &&
                        s_codec.configureHPL_PGA(0, false) && s_codec.configureHPR_PGA(0, false) &&
                        s_codec.configureHeadphoneDriver(true, true, TLV320_HP_COMMON_1_35V, false);
        }
      }
      if (!rampStarted) {
        s_routeApplyDeferred.store(true, std::memory_order_release);
        return;
      }
      s_hpDriverPowered.store(true, std::memory_order_release);
      vTaskDelay(pdMS_TO_TICKS(22));
    }
    CodecI2cGuard guard(150u);
    if (guard) {
      const uint8_t hpCode = desiredHeadphoneVolCode();
      ok = s_codec.setHPLVolume(true, hpCode) && s_codec.setHPRVolume(true, hpCode) &&
           s_codec.configureHeadphoneDriver(true, true, TLV320_HP_COMMON_1_35V, false) &&
           s_codec.configureHPL_PGA(0, true) && s_codec.configureHPR_PGA(0, true);
    }
  } else {
    CodecI2cGuard guard(150u);
    if (guard) {
      ok = writeHeadphoneAmpUnlocked(true);
    }
  }
  // On a failed write leave s_hpMuted unchanged so the next sync retries.
  if (ok) {
    s_hpDriverPowered.store(!mute, std::memory_order_release);
    const bool prevMuted = s_hpMuted.exchange(mute, std::memory_order_acq_rel);
    if (prevMuted != mute) {
      if (mute) s_hpMutes.fetch_add(1u, std::memory_order_relaxed);
      else s_hpUnmutes.fetch_add(1u, std::memory_order_relaxed);
    }
  } else {
    s_routeApplyDeferred.store(true, std::memory_order_release);
  }
}

static void syncHeadphoneMute() {
  AudioStateGuard stateGuard;
  if (s_routeApplyDeferred.load(std::memory_order_acquire) && !retirementPending() &&
      s_codecInitialized && s_codecMode.load(std::memory_order_acquire) == CodecMode::Playback &&
      !hal::bus::isWire1PausedForCamera()) {
    applyOutputRoute();
  }
  writeHeadphoneMute(hpShouldMute());
}

static void setJackSettling(bool settling) {
  if (settling == s_jackSettling) return;
  s_jackSettling = settling;
  syncHeadphoneMute();
}

static SemaphoreHandle_t s_i2sMutex = nullptr;
static void ensureI2sMutex() {
  if (!s_i2sMutex) {
    s_i2sMutex = xSemaphoreCreateMutex();
  }
}

static bool lockI2s(TickType_t timeout = portMAX_DELAY) {
  ensureI2sMutex();
  if (!s_i2sMutex) return false;
  return xSemaphoreTake(s_i2sMutex, timeout) == pdTRUE;
}

static void unlockI2s() {
  if (s_i2sMutex) xSemaphoreGive(s_i2sMutex);
}

bool codecReady() {
  return !retirementPending() && s_codecInitialized;
}

void hardwareReset() {
  if (retirementPending()) return;
  s_codecInitialized = false;
  s_headsetDetectionReady = false;
  s_headphonesPresent = false;
  if (s_outputRouteLoaded &&
      s_outputRoute.load(std::memory_order_acquire) == OutputRoute::Auto) {
    s_effectiveOutputRoute.store(OutputRoute::SpeakerOnly, std::memory_order_release);
  }
  s_headsetCandidate = 0xFF;
  s_jackSettling = false;
  s_hpMuted.store(true, std::memory_order_release);  // reset default
  s_hpDriverPowered.store(false, std::memory_order_release);
  s_hpRouteWanted = false;
  // rev4: TLV320 ~RESET is on expander P12 (AUDIO_RESET_PIN is -1; GPIO21 is now
  // camera Y7 and must NOT be driven here). Pulse ~RESET low then release.
  hal::io::setAudioReset(true);   // assert (LOW)
  delay(10);
  hal::io::setAudioReset(false);  // deassert (HIGH)
  delay(100);
  s_codecMode.store(CodecMode::Unknown, std::memory_order_release);
  s_guardSpeakerEnabled.store(false, std::memory_order_release);
  s_spkMuted.store(true, std::memory_order_release);
  s_spkRouteWanted.store(false, std::memory_order_release);
  s_hwAttenAppliedSteps.store(0u, std::memory_order_seq_cst);
  s_pllNdac.store(0u, std::memory_order_release);
  s_pllPowered.store(false, std::memory_order_release);
}

bool initCodec(uint8_t i2cAddress) {
  if (retirementPending()) return false;
  bool ok = false;
  {
    CodecI2cGuard guard(250u);
    if (!guard) return false;
    // Rev 4 routes the codec over accessory I2C (Wire1, GPIO4/5).
    ok = s_codec.begin(i2cAddress, &Wire1);
  }
  if (!ok) {
    guardEvent(GuardEventType::InitCodec, false);
    return false;
  }
  s_codecInitialized = true;
  guardEvent(GuardEventType::InitCodec, false);
  return true;
}

void setFixedProbeScaleBasisPoints(uint16_t bp) {
  if (bp > 5000u) bp = 5000u;
  s_fixedProbeScaleBp.store(bp, std::memory_order_release);
  syncSpeakerAttenuation();
}

uint16_t fixedProbeScaleBasisPoints() {
  return s_fixedProbeScaleBp.load(std::memory_order_acquire);
}

bool configureForPlayback() {
  AudioStateGuard stateGuard;
  if (retirementPending()) return false;
  if (!s_codecInitialized) return false;
  
  bool ok = true;
  {
    CodecI2cGuard guard(250u);
    if (!guard) return false;
    // Clock configuration - codec derives clock from BCLK. Keep PLL, NDAC, and
    // MDAC powered OFF until txBegin() starts a live BCLK so the PLL never
    // powers up against a 0 Hz clock input (TI SLAS894 Section 7.3.10).
    ok &= s_codec.setCodecInterface(TLV320DAC3100_FORMAT_I2S, TLV320DAC3100_DATA_LEN_16);
    ok &= s_codec.setCodecClockInput(TLV320DAC3100_CODEC_CLKIN_PLL);
    ok &= s_codec.setPLLClockInput(TLV320DAC3100_PLL_CLKIN_BCLK);
    ok &= s_codec.powerPLL(false);
    ok &= s_codec.setPLLValues(1, 4, 16, 0);
    ok &= s_codec.setNDAC(false, 2);
    ok &= s_codec.setMDAC(false, 8);
    ok &= s_codec.setDOSR(128);
    
    // DAC path: keep DAC powered OFF and soft-muted until txBegin() brings up
    // live BCLK + PLL + NDAC/MDAC so the sigma-delta modulator never powers up
    // without clocks. Keep channel volume registers at 0 dB unity.
    ok &= s_codec.setDACVolumeControl(true, true, TLV320_VOL_INDEPENDENT);
    ok &= s_codec.setDACDataPath(false, false, TLV320_DAC_PATH_MIXED,
                                 TLV320_DAC_PATH_NORMAL, TLV320_VOLUME_STEP_1SAMPLE);
    ok &= s_codec.configureAnalogInputs(TLV320_DAC_ROUTE_MIXER, TLV320_DAC_ROUTE_MIXER,
                                        false, false, false, false);
    ok &= s_codec.setChannelVolume(false, 0.0f);  // Left — unity; mixer amp already adds +6 dB
    ok &= s_codec.setChannelVolume(true, 0.0f);   // Right
    
    // Headphone output: keep muted and disconnected until outputRouteApplyFromNvs()
    // resolves the exact route and analog attenuation so earbuds can never briefly
    // unmute at full (-2 dB) analog gain during playback reconfiguration.
    ok &= s_codec.configureHeadphonePop(true, TLV320_HP_TIME_15MS, TLV320_RAMP_4MS);
    const bool hpOk = writeHeadphoneAmpUnlocked(true);
    if (hpOk) {
      s_hpMuted.store(true, std::memory_order_release);
      s_hpDriverPowered.store(false, std::memory_order_release);
    }
    ok &= hpOk;
    ok &= s_codec.setHPLVolume(false, 0x7F);
    ok &= s_codec.setHPRVolume(false, 0x7F);
    
    // Keep both outputs off and muted until the selected route and TX state are applied below.
    ok &= s_codec.enableSpeaker(false);
    ok &= s_codec.configureSPK_PGA(TLV320_SPK_GAIN_6DB, false);
    ok &= s_codec.setSPKVolume(false, 0);
    if (ok) {
      s_spkMuted.store(true, std::memory_order_release);
      s_hwAttenAppliedSteps.store(0u, std::memory_order_seq_cst);
    }
  }

  if (ok) {
    s_pllNdac.store(0u, std::memory_order_release);
    s_pllPowered.store(false, std::memory_order_release);
    s_codecMode.store(CodecMode::Playback, std::memory_order_release);
    if (!s_headsetDetectionReady) configureHeadsetDetection();
    outputRouteApplyFromNvs();
    s_codecConfigGeneration.fetch_add(1u, std::memory_order_relaxed);
    guardEvent(GuardEventType::ConfigurePlayback, !hal::bus::isWire1PausedForCamera());
  } else {
    s_codecMode.store(CodecMode::Unknown, std::memory_order_release);
    guardEvent(GuardEventType::ConfigurePlayback, false);
  }
  return ok;
}

bool ensurePlaybackReady() {
  AudioStateGuard stateGuard;
  if (retirementPending()) return false;
  if (!codecReady()) {
    hardwareReset();
    if (!initCodec(0x18)) return false;
    return configureForPlayback();
  }
  if (s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    return configureForPlayback();
  }
  if (hal::bus::isWire1PausedForCamera()) {
  defer_audit:
    guardEvent(GuardEventType::AuditDeferred, false);
    return true;
  }
  if (s_routeApplyDeferred.load(std::memory_order_acquire)) {
    applyOutputRoute();
    if (hal::bus::isWire1PausedForCamera()) {
      s_routeApplyDeferred.store(true, std::memory_order_release);
      goto defer_audit;
    }
  }
  {
    bool mutexTimedOut = false;
    bool wire1Paused = false;
    const GuardRegs regs = readGuardRegs(&mutexTimedOut, &wire1Paused);
    if (wire1Paused || hal::bus::isWire1PausedForCamera()) {
      goto defer_audit;
    }
    if (mutexTimedOut) {
      // Never trigger hardwareReset() solely on I2C mutex timeout; defer and let
      // txWrite()'s unconditional software ceiling protect the speaker.
      s_routeApplyDeferred.store(true, std::memory_order_release);
      goto defer_audit;
    }
    if (!regs.ok || guardIsRegisterAnomaly(regs)) {
      guardRecordEvent(GuardEventType::RegAnomaly, false, 0, 0, true, &regs);
      if (hal::bus::isWire1PausedForCamera()) goto defer_audit;
      if (configureForPlayback()) return true;
      if (hal::bus::isWire1PausedForCamera()) goto defer_audit;
      hardwareReset();
      if (!initCodec(0x18)) return false;
      return configureForPlayback();
    }
    guardRecordEvent(GuardEventType::EnsurePlaybackReady, false, 0, 0, false, &regs);
  }
  return true;
}

bool configureHeadsetDetection() {
  if (retirementPending()) return false;
  s_headsetDetectionReady = false;
  if (!s_codecInitialized) return false;
  // MCLK is unconnected on rev4. TI SLAA540B requires selecting/enabling the
  // internal oscillator before headset detection when MCLK is unavailable.
  // Page 3 / register 16 bit 7 = 0 selects that oscillator.
  {
    CodecI2cGuard guard(200u);
    if (!guard) return false;
    if (!s_codec.configDelayDivider(false, 0)) return false;
    // The detector uses MICBIAS to distinguish a 3-pole headphone plug from a
    // 4-pole headset. GPIO1 carries the insertion/removal interrupt to AUDIO.INT.
    s_headsetDetectionReady = s_codec.configMicBias(false, true, TLV320_MICBIAS_AVDD) &&
           s_codec.setHeadsetDetect(true) &&
           s_codec.setInt1Source(true, true, false, false, false, false) &&
           s_codec.setGPIO1Mode(TLV320_GPIO1_INT1);
  }
  s_headsetPollMs = millis();
  s_headsetCandidate = 0xFF;
  if (s_headsetDetectionReady && !hal::bus::isWire1PausedForCamera()) {
    // Allow TLV320's internal RC-clocked jack detector debounce (16-32 ms) to
    // settle so boot/wake Auto routing picks headphones BEFORE the first chime.
    delay(35);
    const uint8_t st = headsetStatus();
    if (st == 0u || st == 1u || st == 3u) {
      s_headphonesPresent = (st != 0u);
      s_headsetCandidate = s_headphonesPresent ? 1u : 0u;
      s_headsetCandidateMs = millis();
      s_cachedHeadsetStatus.store(st, std::memory_order_release);
    }
  }
  setJackSettling(false);
  return s_headsetDetectionReady;
}

uint8_t headsetStatus() {
  // The library returns NONE on an I2C error. Preserve the previous route on
  // failed reads instead of treating a bus failure as an unplug event.
  uint8_t value = 0;
  if (!readRegister(0, 67, &value)) return 0xFF;
  return (value >> 5) & 0x03;
}

uint8_t headsetIrqFlags(bool clearSticky) {
  if (!s_codecInitialized) return 0;
  CodecI2cGuard guard(100u);
  if (!guard) return 0;
  return s_codec.readIRQflags(clearSticky);
}

static bool readRegisterUnlocked(uint8_t page, uint8_t reg, uint8_t* value) {
  if (!value) return false;
  Wire1.beginTransmission(0x18);
  Wire1.write((uint8_t)0x00);  // page-select register
  Wire1.write(page);
  if (Wire1.endTransmission(true) != 0) return false;
  Wire1.beginTransmission(0x18);
  Wire1.write(reg);
  if (Wire1.endTransmission(false) != 0) return false;
  if (Wire1.requestFrom((int)0x18, (int)1, (int)true) != 1) return false;
  *value = (uint8_t)Wire1.read();
  return true;
}

static GuardRegs readGuardRegs(bool* outMutexTimedOut, bool* outWire1Paused) {
  if (outMutexTimedOut) *outMutexTimedOut = false;
  if (outWire1Paused) *outWire1Paused = false;
  GuardRegs regs;
  if (hal::bus::isWire1PausedForCamera()) {
    if (outWire1Paused) *outWire1Paused = true;
    return regs;
  }
  if (!s_codecInitialized.load(std::memory_order_acquire)) {
    return regs;
  }
  CodecI2cGuard guard(50u);
  if (hal::bus::isWire1PausedForCamera()) {
    if (outWire1Paused) *outWire1Paused = true;
    return regs;
  }
  if (!guard) {
    if (outMutexTimedOut) *outMutexTimedOut = true;
    return regs;
  }
  static constexpr uint8_t kPages[7] = {0, 0, 1, 1, 1, 1, 1};
  static constexpr uint8_t kRegs[7] = {65, 66, 38, 42, 31, 40, 41};
  uint8_t vals[7] = {};
  bool ok = true;
  for (size_t i = 0; i < 7 && ok; ++i) {
    ok = readRegisterUnlocked(kPages[i], kRegs[i], &vals[i]);
  }
  if (!ok && hal::bus::isWire1PausedForCamera()) {
    if (outWire1Paused) *outWire1Paused = true;
    return regs;
  }
  regs.ok = ok;
  if (ok) {
    regs.p0r65 = vals[0];
    regs.p0r66 = vals[1];
    regs.p1r38 = vals[2];
    regs.p1r42 = vals[3];
    regs.p1r31 = vals[4];
    regs.p1r40 = vals[5];
    regs.p1r41 = vals[6];
    s_guardSpeakerEnabled.store((regs.p1r38 & 0x80u) != 0u, std::memory_order_release);
    portENTER_CRITICAL(&s_guardMux);
    s_guardLastRegs = regs;
    portEXIT_CRITICAL(&s_guardMux);
  }
  return regs;
}

bool readRegister(uint8_t page, uint8_t reg, uint8_t* value) {
  if (!s_codecInitialized || !value) return false;
  CodecI2cGuard guard(100u);
  if (!guard) return false;
  return readRegisterUnlocked(page, reg, value);
}

static ClockRegs readClockRegs() {
  ClockRegs clk;
  if (hal::bus::isWire1PausedForCamera() ||
      !s_codecInitialized.load(std::memory_order_acquire)) {
    return clk;
  }
  CodecI2cGuard guard(50u);
  if (!guard || hal::bus::isWire1PausedForCamera()) return clk;
  static constexpr uint8_t kPages[7] = {0, 0, 0, 0, 0, 0, 1};
  static constexpr uint8_t kRegs[7]  = {4, 5, 6, 11, 12, 63, 33};
  uint8_t vals[7] = {};
  bool ok = true;
  for (size_t i = 0; i < 7 && ok; ++i) {
    ok = readRegisterUnlocked(kPages[i], kRegs[i], &vals[i]);
  }
  clk.ok = ok;
  if (ok) {
    clk.p0r04 = vals[0];
    clk.p0r05 = vals[1];
    clk.p0r06 = vals[2];
    clk.p0r11 = vals[3];
    clk.p0r12 = vals[4];
    clk.p0r63 = vals[5];
    clk.p1r33 = vals[6];
  }
  return clk;
}

static bool clockRegsHavePllMismatch(const ClockRegs& clk, uint32_t sampleRate) {
  if (!clk.ok || sampleRate == 0u || !s_txInstalled.load(std::memory_order_acquire) ||
      s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    return false;
  }
  const PllConfig exp = computePllConfigForRate(sampleRate);
  const bool pllOn = (clk.p0r05 & 0x80u) != 0u;
  const uint8_t jVal = clk.p0r06 & 0x3Fu;
  const bool ndacOn = (clk.p0r11 & 0x80u) != 0u;
  const uint8_t ndacVal = clk.p0r11 & 0x7Fu;
  const bool mdacOn = (clk.p0r12 & 0x80u) != 0u;
  const uint8_t mdacVal = clk.p0r12 & 0x7Fu;
  return !pllOn || jVal != exp.j || !ndacOn || ndacVal != exp.ndac || !mdacOn || mdacVal != exp.mdac;
}

GuardSnapshot guardSnapshot(bool readLiveRegs) {
  GuardRegs liveRegs{};
  ClockRegs clkRegs{};
  if (readLiveRegs && !hal::bus::isWire1PausedForCamera()) {
    liveRegs = readGuardRegs();
    clkRegs = readClockRegs();
  }
  uint8_t sfxV = 0;
  uint8_t mediaV = 0;
  uint16_t expectedMax = 0;
  GuardRegs refRegs{};
  portENTER_CRITICAL(&s_guardMux);
  refRegs = liveRegs.ok ? liveRegs : s_guardLastRegs;
  portEXIT_CRITICAL(&s_guardMux);
  guardComputeVolumes(refRegs.ok, refRegs.p1r38, &sfxV, &mediaV, &expectedMax);

  GuardSnapshot snap;
  if (lockGuardRing()) {
    const GuardEntry* ring = guardRingPtr();
    snap.count = s_guardCount;
    const size_t start = (s_guardCount == GuardSnapshot::kRingSize) ? s_guardHead : 0u;
    for (size_t i = 0; i < s_guardCount; ++i) {
      snap.entries[i] = ring[(start + i) % GuardSnapshot::kRingSize];
    }
    unlockGuardRing();
  }
  portENTER_CRITICAL(&s_guardMux);
  snap.totalAnomalies = s_guardTotalAnomalies;
  snap.pcmAnomalies = s_guardPcmAnomalies;
  snap.regAnomalies = s_guardRegAnomalies;
  snap.txAttenuations = s_guardTxAttenuations;
  snap.lastExpectedMaxPcm = expectedMax;
  snap.lastBurstPeakPcm = s_guardLastBurstPeakPcm;
  snap.lastBurstRmsPcm = s_guardLastBurstRmsPcm;
  snap.maxObservedPeakPcm = s_guardMaxObservedPeakPcm;
  snap.currentSampleRate = s_guardSampleRate.load(std::memory_order_acquire);
  snap.outputRoute = s_outputRoute.load(std::memory_order_acquire);
  snap.effectiveRoute = s_effectiveOutputRoute.load(std::memory_order_acquire);
  snap.codecInitialized = s_codecInitialized.load(std::memory_order_acquire);
  snap.speakerEnabled = refRegs.ok ? ((refRegs.p1r38 & 0x80u) != 0u)
                                   : s_guardSpeakerEnabled.load(std::memory_order_acquire);
  snap.hpMuted = s_hpMuted.load(std::memory_order_acquire);
  snap.routeDeferred = s_routeApplyDeferred.load(std::memory_order_acquire);
  snap.sfxVol = sfxV;
  snap.mediaVol = mediaV;
  snap.liveRegsOk = liveRegs.ok;
  snap.regP0R65 = refRegs.p0r65;
  snap.regP0R66 = refRegs.p0r66;
  snap.regP1R38 = refRegs.p1r38;
  snap.regP1R42 = refRegs.p1r42;
  snap.regP1R31 = refRegs.p1r31;
  snap.regP1R40 = refRegs.p1r40;
  snap.regP1R41 = refRegs.p1r41;
  snap.clockRegsOk = clkRegs.ok;
  snap.pllMismatch = clockRegsHavePllMismatch(clkRegs, snap.currentSampleRate);
  snap.regP0R04 = clkRegs.p0r04;
  snap.regP0R05 = clkRegs.p0r05;
  snap.regP0R06 = clkRegs.p0r06;
  snap.regP0R11 = clkRegs.p0r11;
  snap.regP0R12 = clkRegs.p0r12;
  snap.regP0R63 = clkRegs.p0r63;
  snap.regP1R33 = clkRegs.p1r33;
  portEXIT_CRITICAL(&s_guardMux);
  return snap;
}

void guardReset() {
  if (lockGuardRing()) {
    memset(guardRingPtr(), 0, GuardSnapshot::kRingSize * sizeof(GuardEntry));
    s_guardHead = 0;
    s_guardCount = 0;
    unlockGuardRing();
  }
  portENTER_CRITICAL(&s_guardMux);
  s_guardTotalAnomalies = 0;
  s_guardPcmAnomalies = 0;
  s_guardRegAnomalies = 0;
  s_guardTxAttenuations = 0;
  s_guardLastExpectedMaxPcm = 0;
  s_guardLastBurstPeakPcm = 0;
  s_guardLastBurstRmsPcm = 0;
  s_guardMaxObservedPeakPcm = 0;
  s_guardLastDumpMs = 0;
  s_guardLastDumpTxGen = 0;
  portEXIT_CRITICAL(&s_guardMux);
}

void guardDumpSerial(const char* reason) {
  const bool isManual = reason && strcmp(reason, "manual") == 0;
  const GuardSnapshot snap = guardSnapshot(isManual);
  Serial.printf(
      "[audio-tx-guard] reason=%s anomalies=%lu (pcm=%lu reg=%lu) atten=%lu "
      "sfxVol=%u mediaVol=%u route=%s effective=%s spk=%u hpMuted=%u deferred=%u "
      "codec=%u sr=%lu expMax=%u lastPeak=%u lastRms=%u maxPeak=%u "
      "regsOk=%u P0R65=0x%02X P0R66=0x%02X P1R38=0x%02X P1R42=0x%02X P1R31=0x%02X P1R40=0x%02X P1R41=0x%02X "
      "clkOk=%u pllMis=%u P0R04=0x%02X P0R05=0x%02X P0R06=0x%02X P0R11=0x%02X P0R12=0x%02X P0R63=0x%02X P1R33=0x%02X\n",
      reason ? reason : "dump",
      (unsigned long)snap.totalAnomalies,
      (unsigned long)snap.pcmAnomalies,
      (unsigned long)snap.regAnomalies,
      (unsigned long)snap.txAttenuations,
      (unsigned)snap.sfxVol,
      (unsigned)snap.mediaVol,
      guardRouteName(snap.outputRoute),
      guardRouteName(snap.effectiveRoute),
      snap.speakerEnabled ? 1u : 0u,
      snap.hpMuted ? 1u : 0u,
      snap.routeDeferred ? 1u : 0u,
      snap.codecInitialized ? 1u : 0u,
      (unsigned long)snap.currentSampleRate,
      (unsigned)snap.lastExpectedMaxPcm,
      (unsigned)snap.lastBurstPeakPcm,
      (unsigned)snap.lastBurstRmsPcm,
      (unsigned)snap.maxObservedPeakPcm,
      snap.liveRegsOk ? 1u : 0u,
      snap.regP0R65, snap.regP0R66, snap.regP1R38, snap.regP1R42,
      snap.regP1R31, snap.regP1R40, snap.regP1R41,
      snap.clockRegsOk ? 1u : 0u,
      snap.pllMismatch ? 1u : 0u,
      snap.regP0R04, snap.regP0R05, snap.regP0R06,
      snap.regP0R11, snap.regP0R12, snap.regP0R63, snap.regP1R33);
  for (size_t i = 0; i < snap.count; ++i) {
    const GuardEntry& e = snap.entries[i];
    Serial.printf(
        "[audio-tx-guard] #%02u %lu %s %lu %s->%s %u/%u/%u/%u v=%u/%u e=%u p=%u r=%u [%02X%02X%02X%02X%02X%02X%02X]\n",
        (unsigned)i, (unsigned long)e.ms, guardEventName(e.event),
        (unsigned long)e.sampleRate,
        guardRouteName(e.route), guardRouteName(e.effectiveRoute),
        (unsigned)e.speakerEnabled, (unsigned)e.hpMuted, (unsigned)e.deferred,
        (unsigned)e.i2cOk, (unsigned)e.sfxVol, (unsigned)e.mediaVol,
        (unsigned)e.expectedMaxPcm, (unsigned)e.actualPeakPcm, (unsigned)e.actualRmsPcm,
        e.regP0R65, e.regP0R66, e.regP1R38, e.regP1R42,
        e.regP1R31, e.regP1R40, e.regP1R41);
  }
}

uint32_t codecConfigGeneration() {
  return s_codecConfigGeneration.load(std::memory_order_acquire);
}

HeadphoneMuteStats headphoneMuteStats() {
  return {s_hpMuted.load(std::memory_order_acquire),
          s_hpUnmutes.load(std::memory_order_relaxed),
          s_hpMutes.load(std::memory_order_relaxed)};
}


static void applyPlaybackAfterMic() {
  if (s_codecInitialized) {
    configureForPlayback();
  } else {
    hardwareReset();
    if (initCodec(0x18)) configureForPlayback();
  }
  sfx::onPlaybackRestored();
}

void endMicSession() {
  if (retirementPending()) return;
  // Fast path: no mic session was actually open and the codec is already in
  // playback mode. The previous unconditional reconfigure cost ~240 ms of
  // blocking I2C on the UI thread for every `restoreForUiPlayback()` call
  // (MP3 stop, agent exit, voice-recorder exit), which is the dominant cause
  // of the "first SFX after navigating feels laggy" symptom in menu use.
  if (!s_micInstalled && s_codecMode.load(std::memory_order_acquire) == CodecMode::Playback) {
    return;
  }
  deinitMic();
  applyPlaybackAfterMic();
  guardEvent(GuardEventType::EndMicSession, !hal::bus::isWire1PausedForCamera());
  Serial.println("[hal_audio] endMicSession -> playback (I2S RX off, codec DAC)");
}

void restoreForUiPlayback() {
  if (retirementPending()) return;
  // Mute and tear down any active TX stream FIRST, then restore playback from
  // mic/recording mode, and finally flush any deferred output route while amps
  // are safely muted.
  const bool hadTx = s_txInstalled.load(std::memory_order_acquire);
  if (hadTx) txEnd();
  if (s_micInstalled || s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    endMicSession();
    return;
  }
  if (s_routeApplyDeferred.load(std::memory_order_acquire) &&
      !hal::bus::isWire1PausedForCamera()) {
    applyOutputRoute();
  }
  if (hadTx || s_codecInitialized) {
    sfx::onPlaybackRestored();
  }
}

void invalidateForWake() {
  if (retirementPending()) return;
  // Light sleep stopped I2S BCLK, so the BCLK-derived codec PLL lost lock and the
  // DAC config is dead — but the cache (s_codecInitialized / s_codecMode) survived
  // in RAM, so the next playback would skip reconfiguration and be silent. Drop the
  // I2S driver and clear every cache flag so the next sound does a full re-init:
  //   ensurePlaybackCodec(): !codecReady() -> hardwareReset() + initCodec();
  //   bumped codecConfigGeneration -> sfx_voice re-runs configureForPlayback().
  // Mute the HP amp first: until the next sound re-inits the codec it would
  // otherwise sit powered and unmuted on a clockless DAC.
  writeHeadphoneMute(true);
  writeSpeakerAmpMute(true);
  if (s_txInstalled || s_micInstalled) {
    i2s_stop(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
    s_txInstalled = false;
    s_micInstalled = false;
    ++s_txGeneration;
  }
  s_codecInitialized = false;
  s_headsetDetectionReady = false;
  s_headphonesPresent = false;
  if (s_outputRouteLoaded &&
      s_outputRoute.load(std::memory_order_acquire) == OutputRoute::Auto) {
    s_effectiveOutputRoute.store(OutputRoute::SpeakerOnly, std::memory_order_release);
  }
  s_headsetCandidate = 0xFF;
  s_jackSettling = false;
  s_hpMuted.store(true, std::memory_order_release);
  s_hpDriverPowered.store(false, std::memory_order_release);
  s_hpRouteWanted = false;
  s_spkMuted.store(true, std::memory_order_release);
  s_spkRouteWanted.store(false, std::memory_order_release);
  s_hwAttenAppliedSteps.store(0u, std::memory_order_seq_cst);
  s_pllNdac.store(0u, std::memory_order_release);
  s_pllPowered.store(false, std::memory_order_release);
  s_codecMode.store(CodecMode::Unknown, std::memory_order_release);
  s_codecConfigGeneration.fetch_add(1u, std::memory_order_relaxed);
  s_guardSpeakerEnabled.store(false, std::memory_order_release);
  s_fixedProbeScaleBp.store(0, std::memory_order_release);
  guardEvent(GuardEventType::InvalidateForWake, false);
}

void powerDownForSleep() {
  if (retirementPending()) return;
  // Same cache invalidation as a wake, then hold ~RESET low: the TLV320 drops to
  // its hardware power-down floor with the speaker amp and HP drivers off. The
  // next playback's ensurePlaybackCodec() runs hardwareReset(), which releases it.
  invalidateForWake();
  hal::io::setAudioReset(true);
  guardEvent(GuardEventType::PowerDownForSleep, false);
}

static void waitTxWriteDrain() {
  while (s_txWriteInFlight.load(std::memory_order_seq_cst) != 0u) {
#ifdef ARDUINO
    vTaskDelay(1);
#else
    std::this_thread::yield();
#endif
  }
}

static bool applySpeakerEnabled(bool on) {
  if (retirementPending() || !s_codecInitialized) return false;
  s_spkRouteWanted.store(on, std::memory_order_release);
  if (on) {
    bool disconnected = false;
    const uint8_t extraSteps = computeSpeakerExtraAttenSteps(speakerTargetGainBp(), &disconnected);
    const bool muteAmp = spkShouldMute() || disconnected;
    const uint8_t prevSteps = s_hwAttenAppliedSteps.load(std::memory_order_acquire);
    // If hardware attenuation is decreasing (getting louder) or disconnecting, lower
    // digital makeup gain first and drain in-flight TX writes so high makeup gain
    // can never overlap with lower hardware attenuation.
    if (disconnected || extraSteps < prevSteps) {
      s_hwAttenAppliedSteps.store(disconnected ? 0u : extraSteps, std::memory_order_seq_cst);
      waitTxWriteDrain();
    }
    CodecI2cGuard guard(150u);
    if (!guard) return false;
    if (disconnected) {
      const bool ok = s_codec.configureSPK_PGA(TLV320_SPK_GAIN_6DB, false) &&
                      s_codec.enableSpeaker(false) &&
                      s_codec.setSPKVolume(false, 0);
      if (ok) {
        s_hwAttenAppliedSteps.store(0u, std::memory_order_seq_cst);
        s_spkMuted.store(true, std::memory_order_release);
        s_guardSpeakerEnabled.store(false, std::memory_order_release);
      }
      return ok;
    }
    const uint8_t spkCode = (uint8_t)(kSpeakerAnalogAttenCode + extraSteps);
    bool ok = s_codec.setSPKVolume(true, spkCode) &&
              s_codec.enableSpeaker(true) &&
              s_codec.configureSPK_PGA(TLV320_SPK_GAIN_6DB, !muteAmp);
    if (ok && s_hpRouteWanted) {
      const uint8_t hpCode = (uint8_t)(4u + extraSteps);
      ok &= s_codec.setHPLVolume(true, hpCode) && s_codec.setHPRVolume(true, hpCode);
    }
    if (ok) {
      s_hwAttenAppliedSteps.store(extraSteps, std::memory_order_seq_cst);
      s_spkMuted.store(muteAmp, std::memory_order_release);
      s_guardSpeakerEnabled.store(true, std::memory_order_release);
    }
    return ok;
  }
  s_hwAttenAppliedSteps.store(0u, std::memory_order_seq_cst);
  waitTxWriteDrain();
  CodecI2cGuard guard(150u);
  if (!guard) return false;
  const bool ok = s_codec.configureSPK_PGA(TLV320_SPK_GAIN_6DB, false) &&
                  s_codec.enableSpeaker(false) &&
                  s_codec.setSPKVolume(false, 0);  // disconnect SPK from Left Mixer — removes extra load that made HPL quieter than HPR
  if (ok) {
    s_spkMuted.store(true, std::memory_order_release);
    s_guardSpeakerEnabled.store(false, std::memory_order_release);
  }
  return ok;
}

void syncSpeakerAttenuation() {
  AudioStateGuard stateGuard;
  if (retirementPending() || !s_codecInitialized ||
      s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    return;
  }
  if (hal::bus::isWire1PausedForCamera()) {
    s_routeApplyDeferred.store(true, std::memory_order_release);
    return;
  }
  if (s_routeApplyDeferred.load(std::memory_order_acquire)) {
    applyOutputRoute();
    return;
  }
  const OutputRoute eff = s_effectiveOutputRoute.load(std::memory_order_acquire);
  if (eff == OutputRoute::HeadphonesOnly) {
    s_hwAttenAppliedSteps.store(0u, std::memory_order_seq_cst);
    return;
  }
  if (!applySpeakerEnabled(true)) {
    s_routeApplyDeferred.store(true, std::memory_order_release);
  }
}

void prepareForCameraWire1Pause() {
  AudioStateGuard stateGuard;
  if (retirementPending() || !s_codecInitialized ||
      s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    return;
  }
  if (hal::bus::isWire1PausedForCamera()) return;
  const OutputRoute eff = s_effectiveOutputRoute.load(std::memory_order_acquire);
  if (eff == OutputRoute::HeadphonesOnly) return;
  bool disconnected = false;
  const uint8_t extraSteps = computeSpeakerExtraAttenSteps(speakerTargetGainBp(), &disconnected);
  if (disconnected) return;
  const uint8_t prevSteps = s_hwAttenAppliedSteps.load(std::memory_order_acquire);
  if (extraSteps < prevSteps) {
    s_hwAttenAppliedSteps.store(extraSteps, std::memory_order_seq_cst);
    waitTxWriteDrain();
  }
  CodecI2cGuard guard(150u);
  if (!guard) return;
  const uint8_t spkCode = (uint8_t)(kSpeakerAnalogAttenCode + extraSteps);
  bool ok = s_codec.setSPKVolume(true, spkCode) &&
            s_codec.enableSpeaker(true) &&
            s_codec.configureSPK_PGA(TLV320_SPK_GAIN_6DB, true);
  if (ok && s_hpRouteWanted) {
    const uint8_t hpCode = (uint8_t)(4u + extraSteps);
    ok &= s_codec.setHPLVolume(true, hpCode) && s_codec.setHPRVolume(true, hpCode);
  }
  if (ok) {
    s_hwAttenAppliedSteps.store(extraSteps, std::memory_order_seq_cst);
    s_spkMuted.store(false, std::memory_order_release);
    s_guardSpeakerEnabled.store(true, std::memory_order_release);
  }
}

void setSpeakerEnabled(bool on) {
  if (retirementPending()) return;
  AudioStateGuard stateGuard;
  if (on) {
    if (s_effectiveOutputRoute.load(std::memory_order_acquire) == OutputRoute::HeadphonesOnly) {
      s_effectiveOutputRoute.store(OutputRoute::SpeakerOnly, std::memory_order_seq_cst);
    }
    waitTxWriteDrain();
  }
  if (!applySpeakerEnabled(on)) s_routeApplyDeferred.store(true, std::memory_order_release);
}

// Selects whether the route includes headphones. The amp itself is powered only
// while TX runs (see hpShouldMute); this just records intent and resyncs.
static bool enableHeadphonePath(bool on) {
  if (retirementPending() || !s_codecInitialized) return false;
  s_hpRouteWanted = on;
  bool ok = true;
  if (on) {
    const uint8_t hpCode = desiredHeadphoneVolCode();
    CodecI2cGuard guard(150u);
    ok = guard && s_codec.setHPLVolume(true, hpCode) && s_codec.setHPRVolume(true, hpCode);
    if (!ok) {
      s_routeApplyDeferred.store(true, std::memory_order_release);
      // Do not unmute headphones if writing their analog attenuation failed.
      return false;
    }
  }
  syncHeadphoneMute();
  return ok && !s_routeApplyDeferred.load(std::memory_order_acquire);
}

static void guardOnApplyOutputRoute() {
  guardEvent(GuardEventType::ApplyOutputRoute, !hal::bus::isWire1PausedForCamera());
}

static void guardOnTxBegin(uint32_t sampleRate) {
  s_guardSampleRate.store(sampleRate, std::memory_order_release);
  if (s_routeApplyDeferred.load(std::memory_order_acquire) &&
      !hal::bus::isWire1PausedForCamera()) {
    AudioStateGuard stateGuard;
    if (s_codecInitialized && s_codecMode.load(std::memory_order_acquire) == CodecMode::Playback) {
      applyOutputRoute();
    }
  }
  guardEvent(GuardEventType::TxBegin, !hal::bus::isWire1PausedForCamera());
  if (!hal::bus::isWire1PausedForCamera()) {
    const ClockRegs clk = readClockRegs();
    if (clockRegsHavePllMismatch(clk, sampleRate)) {
      guardDumpSerial("pll_mismatch");
    }
  }
}

static esp_err_t txWriteGuarded(const int16_t* samples, size_t sampleCount, size_t* bytesWritten, TickType_t timeout) {
  if (!samples || sampleCount == 0) {
    size_t accepted = 0;
    const esp_err_t err = i2s_write(I2S_NUM_0, samples, 0, &accepted, timeout);
    if (bytesWritten) *bytesWritten = accepted;
    return err;
  }

  uint16_t peak = 0;
  float sumSq = 0.0f;
  for (size_t i = 0; i < sampleCount; ++i) {
    const int32_t s = samples[i];
    const uint32_t a = (uint32_t)(s < 0 ? -s : s);
    if (a > peak) peak = (uint16_t)(a > 65535u ? 65535u : a);
    sumSq += (float)(s * s);
  }
  const uint16_t rms = guardRms16(sumSq, sampleCount);

  struct TxWriteFlightGuard {
    TxWriteFlightGuard() { s_txWriteInFlight.fetch_add(1u, std::memory_order_seq_cst); }
    ~TxWriteFlightGuard() { s_txWriteInFlight.fetch_sub(1u, std::memory_order_seq_cst); }
  } flightGuard;

  GuardRegs cachedRegs{};
  portENTER_CRITICAL(&s_guardMux);
  cachedRegs = s_guardLastRegs;
  portEXIT_CRITICAL(&s_guardMux);

  uint16_t maxPcm = 0;
  guardComputeVolumes(cachedRegs.ok, cachedRegs.p1r38, nullptr, nullptr, &maxPcm);

  const uint8_t hwSteps = s_hwAttenAppliedSteps.load(std::memory_order_acquire);
  const bool applyMakeup = (hwSteps > 0u) && (maxPcm > 0u);
  const uint32_t makeupQ12 = applyMakeup
      ? (uint32_t)(4096.0f * powf(10.0f, (float)hwSteps * 0.5f / 20.0f) + 0.5f)
      : 4096u;

  size_t totalInputBytesAccepted = 0;
  esp_err_t err = ESP_OK;
  uint16_t deliveredPeak = peak;
  uint16_t deliveredRms = rms;
  bool attenuated = false;
  const uint8_t upFactor = s_txUpsampleFactor;

  if (peak <= maxPcm && !applyMakeup && upFactor <= 1u) {
    err = i2s_write(I2S_NUM_0, samples, sampleCount * sizeof(int16_t), &totalInputBytesAccepted, timeout);
    if (s_txDmaBytes) s_txDmaOffset = (s_txDmaOffset + totalInputBytesAccepted) % s_txDmaBytes;
  } else {
    attenuated = (peak > maxPcm);
    int16_t scratch[256];
    uint16_t scaledPeak = 0;
    float scaledSumSq = 0.0f;
    size_t scaledCount = 0;
    if (upFactor <= 1u) {
      size_t pos = 0;
      while (pos < sampleCount) {
        const size_t n = (sampleCount - pos < 256u) ? (sampleCount - pos) : 256u;
        if (maxPcm == 0u) {
          memset(scratch, 0, n * sizeof(int16_t));
        } else {
          for (size_t k = 0; k < n; ++k) {
            int32_t lim = (int32_t)samples[pos + k];
            if (attenuated) {
              lim = (lim * (int32_t)maxPcm) / (int32_t)peak;
            }
            const int16_t lim16 = (int16_t)lim;
            const uint32_t a = (uint32_t)(lim16 < 0 ? -lim16 : lim16);
            if (a > scaledPeak) scaledPeak = (uint16_t)a;
            scaledSumSq += (float)(lim16 * lim16);

            int32_t wire = lim;
            if (applyMakeup) {
              wire = (int32_t)(((int64_t)lim * (int64_t)makeupQ12) >> 12);
              if (wire > 32767) wire = 32767;
              else if (wire < -32767) wire = -32767;
            }
            scratch[k] = (int16_t)wire;
          }
        }
        scaledCount += n;
        size_t chunkAccepted = 0;
        err = i2s_write(I2S_NUM_0, scratch, n * sizeof(int16_t), &chunkAccepted, timeout);
        totalInputBytesAccepted += chunkAccepted;
        if (s_txDmaBytes) s_txDmaOffset = (s_txDmaOffset + chunkAccepted) % s_txDmaBytes;
        if (err != ESP_OK || chunkAccepted < n * sizeof(int16_t)) break;
        pos += n;
      }
    } else {
      // Stereo integer upsampling (2x or 3x) with linear interpolation into scratch[256].
      const size_t totalFrames = sampleCount / 2u;
      const size_t maxInFrames = (upFactor == 3u) ? 42u : 64u;  // 42*3*2=252, 64*2*2=256 <= 256
      auto processSample = [&](int32_t s) -> int16_t {
        if (maxPcm == 0u) return 0;
        int32_t lim = s;
        if (attenuated) {
          lim = (lim * (int32_t)maxPcm) / (int32_t)peak;
        }
        const int16_t lim16 = (int16_t)lim;
        const uint32_t a = (uint32_t)(lim16 < 0 ? -lim16 : lim16);
        if (a > scaledPeak) scaledPeak = (uint16_t)a;
        scaledSumSq += (float)(lim16 * lim16);
        ++scaledCount;
        int32_t wire = lim;
        if (applyMakeup) {
          wire = (int32_t)(((int64_t)lim * (int64_t)makeupQ12) >> 12);
          if (wire > 32767) wire = 32767;
          else if (wire < -32767) wire = -32767;
        }
        return (int16_t)wire;
      };
      size_t framePos = 0;
      while (framePos < totalFrames) {
        const size_t inFrames = (totalFrames - framePos < maxInFrames)
            ? (totalFrames - framePos) : maxInFrames;
        size_t outIdx = 0;
        for (size_t f = 0; f < inFrames; ++f) {
          const int16_t curL = processSample((int32_t)samples[(framePos + f) * 2u]);
          const int16_t curR = processSample((int32_t)samples[(framePos + f) * 2u + 1u]);
          if (upFactor == 2u) {
            scratch[outIdx++] = (int16_t)(((int32_t)s_txPrevL + (int32_t)curL) >> 1);
            scratch[outIdx++] = (int16_t)(((int32_t)s_txPrevR + (int32_t)curR) >> 1);
            scratch[outIdx++] = curL;
            scratch[outIdx++] = curR;
          } else {
            scratch[outIdx++] = (int16_t)((2 * (int32_t)s_txPrevL + (int32_t)curL) / 3);
            scratch[outIdx++] = (int16_t)((2 * (int32_t)s_txPrevR + (int32_t)curR) / 3);
            scratch[outIdx++] = (int16_t)(((int32_t)s_txPrevL + 2 * (int32_t)curL) / 3);
            scratch[outIdx++] = (int16_t)(((int32_t)s_txPrevR + 2 * (int32_t)curR) / 3);
            scratch[outIdx++] = curL;
            scratch[outIdx++] = curR;
          }
          s_txPrevL = curL;
          s_txPrevR = curR;
        }
        const size_t wireBytes = outIdx * sizeof(int16_t);
        size_t wireAccepted = 0;
        err = i2s_write(I2S_NUM_0, scratch, wireBytes, &wireAccepted, timeout);
        if (s_txDmaBytes) s_txDmaOffset = (s_txDmaOffset + wireAccepted) % s_txDmaBytes;
        totalInputBytesAccepted += (wireAccepted == wireBytes)
            ? (inFrames * 2u * sizeof(int16_t))
            : (wireAccepted / upFactor);
        if (err != ESP_OK || wireAccepted < wireBytes) break;
        framePos += inFrames;
      }
    }
    deliveredPeak = scaledPeak;
    deliveredRms = guardRms16(scaledSumSq, scaledCount);
  }

  if (bytesWritten) *bytesWritten = totalInputBytesAccepted;

  portENTER_CRITICAL(&s_guardMux);
  s_guardLastBurstPeakPcm = deliveredPeak;
  s_guardLastBurstRmsPcm = deliveredRms;
  if (deliveredPeak > s_guardMaxObservedPeakPcm) s_guardMaxObservedPeakPcm = deliveredPeak;
  portEXIT_CRITICAL(&s_guardMux);

  if (attenuated) {
    guardRecordEvent(GuardEventType::TxPcmAttenuated, false, peak, rms, false, nullptr);
  }
  if (deliveredPeak > maxPcm) {
    guardRecordEvent(GuardEventType::TxPcmAnomaly, !hal::bus::isWire1PausedForCamera(),
                     deliveredPeak, deliveredRms, false, nullptr);
  }
  return err;
}

static void applyOutputRoute() {
  AudioStateGuard stateGuard;
  if (s_applyingOutputRoute) return;
  s_applyingOutputRoute = true;
  const OutputRoute routeWanted = s_outputRoute.load(std::memory_order_acquire);
  const OutputRoute r = routeWanted == OutputRoute::Auto
      ? (s_headphonesPresent ? OutputRoute::HeadphonesOnly : OutputRoute::SpeakerOnly)
      : routeWanted;
  // Fail-safe: never publish HeadphonesOnly before codec is in Playback AND
  // the Class-D speaker amp is verified disabled over I2C.
  if (retirementPending() || !s_codecInitialized ||
      s_codecMode.load(std::memory_order_acquire) != CodecMode::Playback) {
    s_routeApplyDeferred.store(true, std::memory_order_release);
    const OutputRoute safeEffective = (r == OutputRoute::HeadphonesOnly)
        ? OutputRoute::SpeakerOnly : r;
    s_effectiveOutputRoute.store(safeEffective, std::memory_order_seq_cst);
#ifdef ARDUINO
    guardOnApplyOutputRoute();
#endif
    s_applyingOutputRoute = false;
    return;
  }
  bool ok = true;
  s_routeApplyDeferred.store(false, std::memory_order_release);
  switch (r) {
    case OutputRoute::Both:
      s_effectiveOutputRoute.store(OutputRoute::Both, std::memory_order_seq_cst);
      waitTxWriteDrain();
      ok &= applySpeakerEnabled(true);
      ok &= enableHeadphonePath(true);
      break;
    case OutputRoute::SpeakerOnly:
      s_effectiveOutputRoute.store(OutputRoute::SpeakerOnly, std::memory_order_seq_cst);
      waitTxWriteDrain();
      ok &= enableHeadphonePath(false);
      ok &= applySpeakerEnabled(true);
      break;
    case OutputRoute::HeadphonesOnly:
      if (!applySpeakerEnabled(false)) {
        // Speaker may still be physically ON: keep speaker-safe ceiling!
        ok = false;
        s_effectiveOutputRoute.store(OutputRoute::SpeakerOnly, std::memory_order_seq_cst);
        enableHeadphonePath(true);
      } else {
        s_effectiveOutputRoute.store(OutputRoute::HeadphonesOnly, std::memory_order_seq_cst);
        ok &= enableHeadphonePath(true);
      }
      break;
    case OutputRoute::Auto:
      break;  // Resolved above.
  }
  if (!ok) s_routeApplyDeferred.store(true, std::memory_order_release);
#ifdef ARDUINO
  guardOnApplyOutputRoute();
#endif
  s_applyingOutputRoute = false;
}

void setOutputRoute(OutputRoute r) {
  AudioStateGuard stateGuard;
  // Load once before accepting a session override, including before codec init.
  if (!s_outputRouteLoaded) outputRouteApplyFromNvs();
  s_outputRoute.store(outputRouteClampU8(static_cast<uint8_t>(r)), std::memory_order_release);
  applyOutputRoute();
}

OutputRoute getOutputRoute() { return s_outputRoute.load(std::memory_order_acquire); }
OutputRoute getEffectiveOutputRoute() { return s_effectiveOutputRoute.load(std::memory_order_acquire); }

void setBackgroundHeadsetPolling(bool enabled) {
  s_bgHeadsetPolling.store(enabled, std::memory_order_release);
}

void pollHeadsetFromBus() {
  if (retirementPending() || hal::bus::isWire1PausedForCamera()) return;
  if (!s_codecInitialized.load(std::memory_order_acquire) ||
      !s_headsetDetectionReady.load(std::memory_order_acquire)) {
    return;
  }
  s_cachedHeadsetStatus.store(headsetStatus(), std::memory_order_release);
}

void serviceOutputRoute(uint32_t nowMs) {
  if (retirementPending() || hal::bus::isWire1PausedForCamera()) return;
  if (!s_codecInitialized.load(std::memory_order_acquire) ||
      (uint32_t)(nowMs - s_headsetPollMs) < kHeadsetPollMs) return;
  s_headsetPollMs = nowMs;
  if (!s_headsetDetectionReady.load(std::memory_order_acquire)) {
    configureHeadsetDetection();
    return;
  }
  if (s_routeApplyDeferred.load(std::memory_order_acquire) &&
      s_codecMode.load(std::memory_order_acquire) == CodecMode::Playback) {
    applyOutputRoute();
  }
  // Steady-state O(1) path: consume the Wire1 headset status sampled by sys_hw_task
  // so ui_task performs zero periodic I2C transactions. Falls back to inline read
  // only before sys_hw_task starts (or while paused for sleep).
  const uint8_t status = s_bgHeadsetPolling.load(std::memory_order_acquire)
      ? s_cachedHeadsetStatus.load(std::memory_order_acquire)
      : headsetStatus();
  if (status != 0 && status != 1 && status != 3) {
    s_headsetCandidate = 0xFF;
    setJackSettling(false);
    return;
  }
  // Both 3-pole headphones and 4-pole headsets select Aux. Require a stable
  // presence reading so insertion chatter cannot repeatedly switch amplifiers.
  const uint8_t present = status != 0;
  if (present != s_headsetCandidate) {
    s_headsetCandidate = present;
    s_headsetCandidateMs = nowMs;
    // Mute while a change from the current state is being debounced.
    setJackSettling((present != 0) != s_headphonesPresent);
    return;
  }
  if ((uint32_t)(nowMs - s_headsetCandidateMs) < kHeadsetDebounceMs ||
      s_headphonesPresent == (present != 0)) return;
  s_headphonesPresent = present != 0;
  s_jackSettling = false;  // re-synced by applyOutputRoute() or below
  if (s_outputRoute.load(std::memory_order_acquire) == OutputRoute::Auto) {
    applyOutputRoute();
    Serial.printf("[hal_audio] auto -> %s (jack=%u)\n",
                  s_headphonesPresent ? "aux" : "speaker", status);
  }
  syncHeadphoneMute();
  Serial.printf("[hal_audio] jack %s (status=%u) hp=%s\n",
                s_headphonesPresent ? "in" : "out", status,
                s_hpMuted.load(std::memory_order_acquire) ? "muted" : "live");
}

static void outputRouteApplyFromNvs() {
  if (s_outputRouteLoaded) {
    applyOutputRoute();
    return;
  }
  // RW so the namespace is created on first boot; read-only fails NOT_FOUND
  // until something has been written and produces noisy boot-log errors.
  if (!core::store::ensureNamespace(kAudioPrefsNs)) {
    applyOutputRoute();
    return;
  }
  uint8_t v = core::store::getU8(kAudioPrefsNs, kAudioPrefsRouteKey, static_cast<uint8_t>(OutputRoute::Both));
  s_outputRouteLoaded = true;
  s_outputRoute.store(outputRouteClampU8(v), std::memory_order_release);
  applyOutputRoute();
}

void outputRouteSaveToNvs(OutputRoute r) {
  r = outputRouteClampU8(static_cast<uint8_t>(r));
  core::store::putU8(kAudioPrefsNs, kAudioPrefsRouteKey, static_cast<uint8_t>(r));
  s_outputRouteLoaded = true;
  setOutputRoute(r);
}

bool configureForRecording() {
  AudioStateGuard stateGuard;
  if (retirementPending()) return false;
  if (!s_codecInitialized) return false;
  CodecI2cGuard guard(200u);
  if (!guard) return false;
  
  // Mute output PGAs before powering down drivers/DAC for recording.
  s_codec.setDACVolumeControl(true, true, TLV320_VOL_INDEPENDENT);
  s_codec.configureSPK_PGA(TLV320_SPK_GAIN_6DB, false);
  s_codec.enableSpeaker(false);
  s_codec.configureHPL_PGA(0, false);
  s_codec.configureHPR_PGA(0, false);
  s_codec.configureHeadphoneDriver(false, false, TLV320_HP_COMMON_1_35V, false);
  s_hpMuted.store(true, std::memory_order_release);
  s_hpDriverPowered.store(false, std::memory_order_release);
  s_spkMuted.store(true, std::memory_order_release);
  s_hwAttenAppliedSteps.store(0u, std::memory_order_seq_cst);
  s_pllNdac.store(0u, std::memory_order_release);
  s_pllPowered.store(false, std::memory_order_release);
  s_codec.setDACDataPath(false, false, TLV320_DAC_PATH_NORMAL,
                         TLV320_DAC_PATH_NORMAL, TLV320_VOLUME_STEP_1SAMPLE);
  s_codec.setNDAC(false, 2);
  s_codec.setMDAC(false, 8);
  s_codec.setDOSR(0);
  s_codec.powerPLL(false);

  s_codecMode.store(CodecMode::Recording, std::memory_order_release);
  s_guardSpeakerEnabled.store(false, std::memory_order_release);
  if (s_effectiveOutputRoute.load(std::memory_order_acquire) == OutputRoute::HeadphonesOnly) {
    s_effectiveOutputRoute.store(OutputRoute::SpeakerOnly, std::memory_order_release);
    s_routeApplyDeferred.store(true, std::memory_order_release);
  }
  s_codecConfigGeneration.fetch_add(1u, std::memory_order_relaxed);
  return true;
}

bool initMic(bool streaming) {
  if (retirementPending()) return false;
  if (!lockI2s(pdMS_TO_TICKS(500))) {
    Serial.println("[hal_audio] initMic: lock timeout");
    return false;
  }

  if (s_codecInitialized) configureForRecording();

  // Always reinstall I2S in RX mode: MP3/agent playback may have left it in TX on I2S_NUM_0.
  if (s_micInstalled) {
    i2s_stop(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
    s_micInstalled = false;
  }
  if (s_txInstalled) {
    i2s_stop(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
    s_txInstalled = false;
  }

  // I2S config for microphone (ICS-43434)
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = MIC_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,  // ICS-43434 outputs 24-bit in 32-bit frame
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 0,
    .dma_buf_len = 0,
    .use_apll = true,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pin_config = {
    .mck_io_num = I2S_PIN_NO_CHANGE,
    .bck_io_num = I2S_BCLK_PIN,
    .ws_io_num = I2S_WS_PIN,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_DIN_PIN
  };

  struct MicDmaPlan {
    int count;
    int len;
  };
  static const MicDmaPlan kPlans[] = {
    {8, 512},
    {6, 256},
    {4, 256},
    {4, 128},
  };

  esp_err_t err = ESP_FAIL;
  MicDmaPlan chosen = {0, 0};
  for (const MicDmaPlan& plan : kPlans) {
    // Live voice also needs DMA-capable RAM for TLS. Its early capture service
    // drains every UI tick; use the existing 32 ms profile without first
    // attempting a 16 KB allocation that can starve concurrent encryption.
    if (streaming && plan.count == 8) continue;
    i2s_config.dma_buf_count = plan.count;
    i2s_config.dma_buf_len = plan.len;
    err = i2s_driver_install(I2S_NUM_0, &i2s_config, 0, nullptr);
    if (err == ESP_OK) {
      chosen = plan;
      break;
    }
    Serial.printf("[hal_audio] I2S mic install failed: err=%d dma=%dx%d intFree=%u intLargest=%u dmaLargest=%u\n",
                  err, plan.count, plan.len,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
  }
  if (err != ESP_OK) {
    unlockI2s();
    return false;
  }

  err = i2s_set_pin(I2S_NUM_0, &pin_config);
  if (err != ESP_OK) {
    Serial.printf("[hal_audio] I2S mic pin config failed: %d\n", err);
    i2s_driver_uninstall(I2S_NUM_0);
    unlockI2s();
    return false;
  }

  i2s_start(I2S_NUM_0);
  s_micInstalled = true;
  Serial.printf("[hal_audio] Mic initialized dma=%dx%d\n", chosen.count, chosen.len);
  unlockI2s();
  return true;
}

void deinitMic() {
  if (retirementPending()) return;
  if (!lockI2s(pdMS_TO_TICKS(500))) {
    Serial.println("[hal_audio] deinitMic: lock timeout");
    return;
  }
  if (s_micInstalled) {
    i2s_stop(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
    s_micInstalled = false;
    Serial.println("[hal_audio] Mic deinitialized");
  }
  unlockI2s();
}

bool micReady() {
  return !retirementPending() && s_micInstalled;
}

esp_err_t readMic(void* data, size_t bytes, size_t* bytesRead, TickType_t timeout) {
  if (retirementPending() || !s_micInstalled) {
    *bytesRead = 0;
    return ESP_ERR_INVALID_STATE;
  }
  return i2s_read(I2S_NUM_0, data, bytes, bytesRead, timeout);
}

// -----------------------------------------------------------------------------
// I2S TX (DAC playback)
// -----------------------------------------------------------------------------
static void logI2sHeap(const char* phase) {
  Serial.printf("[hal_audio] %s heap: intFree=%u intLargest=%u dmaLargest=%u\n",
                phase,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}

bool txBegin(uint32_t sampleRate) {
  if (retirementPending()) return false;
  if (!lockI2s(pdMS_TO_TICKS(500))) {
    Serial.println("[hal_audio] txBegin: lock timeout");
    return false;
  }

  // Ensure RX/TX are not installed from any prior mode.
  if (s_micInstalled || s_txInstalled) {
    const bool hpWasOn = !s_hpMuted.load(std::memory_order_acquire) ||
                         s_hpDriverPowered.load(std::memory_order_acquire);
    writeHeadphoneMute(true);   // Mute PGAs & start HP pop-removal power-down
    writeSpeakerAmpMute(true);  // Mute Class-D speaker amp before BCLK stops
    if (hpWasOn && s_txInstalled) {
      vTaskDelay(pdMS_TO_TICKS(22));
    }
    powerDownClocks();          // Power down NDAC/MDAC/PLL before stopping BCLK
    i2s_stop(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
    s_micInstalled = false;
    s_txInstalled = false;
  }

  // Reconcile speaker attenuation while SPK PGA is still muted (s_txInstalled == false)
  // so s_hwAttenAppliedSteps is up to date before Both-mode headphone pre-power below.
  if (!hal::bus::isWire1PausedForCamera()) {
    syncSpeakerAttenuation();
  }

  const uint8_t upFactor = txWireUpsampleFactor(sampleRate);
  const uint32_t wireRate = sampleRate * (uint32_t)upFactor;

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  cfg.sample_rate = (int)wireRate;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 256;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;

  i2s_pin_config_t pins = {};
  pins.bck_io_num = I2S_BCLK_PIN;
  pins.ws_io_num = I2S_WS_PIN;
  pins.data_out_num = I2S_DOUT_PIN;
  pins.data_in_num = -1;

  struct TxDmaProfile {
    int dmaBufCount;
    int dmaBufLen;
    bool useApll;
  };
  static constexpr TxDmaProfile kHighRateProfiles[] = {
#if defined(CONFIG_IDF_TARGET_ESP32S3)
      {8, 256, false},
      {4, 192, false},
      {4, 128, false},
#else
      {8, 256, true},
      {4, 192, true},
      {4, 128, false},
#endif
  };
  static constexpr TxDmaProfile kLowRateProfiles[] = {
      // Synth SFX are fed by the UI task. Give them 23-46 ms of queued audio
      // so a display flush cannot drain I2S between generator calls.
      {4, 256, false},
      {4, 192, false},
      {4, 128, false},
      {2, 128, false},
  };

  const TxDmaProfile* profiles = kHighRateProfiles;
  size_t profileCount = sizeof(kHighRateProfiles) / sizeof(kHighRateProfiles[0]);
  if (wireRate <= 24000u) {
    profiles = kLowRateProfiles;
    profileCount = sizeof(kLowRateProfiles) / sizeof(kLowRateProfiles[0]);
  }

  esp_err_t lastErr = ESP_OK;
  for (size_t i = 0; i < profileCount; ++i) {
    cfg.dma_buf_count = profiles[i].dmaBufCount;
    cfg.dma_buf_len = profiles[i].dmaBufLen;
    cfg.use_apll = profiles[i].useApll;

    esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, nullptr);
    if (err != ESP_OK) {
      lastErr = err;
      Serial.printf("[hal_audio] I2S TX install failed: err=%d sr=%u dma=%dx%d apll=%d\n",
                    (int)err, (unsigned)sampleRate, cfg.dma_buf_count, cfg.dma_buf_len,
                    cfg.use_apll ? 1 : 0);
      logI2sHeap("txBegin");
      continue;
    }

    err = i2s_set_pin(I2S_NUM_0, &pins);
    if (err != ESP_OK) {
      lastErr = err;
      Serial.printf("[hal_audio] I2S TX pin config failed: err=%d\n", (int)err);
      i2s_driver_uninstall(I2S_NUM_0);
      continue;
    }

    err = i2s_start(I2S_NUM_0);
    if (err != ESP_OK) {
      lastErr = err;
      Serial.printf("[hal_audio] I2S TX start failed: err=%d\n", (int)err);
      i2s_driver_uninstall(I2S_NUM_0);
      continue;
    }

    if (i > 0) {
      Serial.printf("[hal_audio] I2S TX using fallback dma=%dx%d apll=%d\n",
                    cfg.dma_buf_count, cfg.dma_buf_len, cfg.use_apll ? 1 : 0);
    }
    s_txInstalled = true;
    s_txDmaBytes = (size_t)cfg.dma_buf_len * 2u * sizeof(int16_t);
    s_txDmaOffset = 0;
    s_txUpsampleFactor = upFactor;
    s_txPrevL = 0;
    s_txPrevR = 0;
    ++s_txGeneration;
    unlockI2s();
    // I2S TX is now actively clocking digital silence on BCLK at wireRate (44.1/48 kHz).
    // Program and power the TLV320 PLL onto live BCLK, ramp the HP driver DC bias
    // in parallel while PGAs stay muted, then enable NDAC/MDAC & DAC before unmuting.
    startPllOnLiveBclk(wireRate, s_hpRouteWanted && !s_jackSettling);
    // Unmute speaker amp (or reconcile attenuation if Wire1 is live) and unmute
    // HP PGAs (driver already ramped, so short SFX like 18 ms ticks play in full).
    if (hal::bus::isWire1PausedForCamera()) {
      writeSpeakerAmpMute(spkShouldMute());
    } else {
      syncSpeakerAttenuation();
    }
    syncHeadphoneMute();
#ifdef ARDUINO
    guardOnTxBegin(wireRate);
#endif
    return true;
  }

  Serial.printf("[hal_audio] I2S TX unavailable after fallbacks: lastErr=%d\n", (int)lastErr);
  unlockI2s();
  return false;
}

uint32_t txGeneration() { return s_txGeneration; }

esp_err_t txWrite(const int16_t* samples, size_t sampleCount, size_t* bytesWritten, TickType_t timeout) {
  if (retirementPending() || !s_txInstalled) {
    if (bytesWritten) *bytesWritten = 0;
    return ESP_ERR_INVALID_STATE;
  }
#ifdef ARDUINO
  return txWriteGuarded(samples, sampleCount, bytesWritten, timeout);
#else
  size_t accepted = 0;
  const esp_err_t err =
      i2s_write(I2S_NUM_0, samples, sampleCount * sizeof(int16_t), &accepted, timeout);
  if (bytesWritten) *bytesWritten = accepted;
  if (s_txDmaBytes) s_txDmaOffset = (s_txDmaOffset + accepted) % s_txDmaBytes;
  return err;
#endif
}

bool txFinishBuffer(TickType_t timeout) {
  if (retirementPending()) return false;
  if (!s_txInstalled || !s_txDmaBytes) return false;
  if (!s_txDmaOffset) return true;
  // Every TX profile uses at most 256 stereo frames per DMA buffer.
  // Pad wire silence directly so s_txDmaOffset aligns cleanly regardless of upsampling.
  size_t remaining = s_txDmaBytes - s_txDmaOffset;
  if (remaining > 512u * sizeof(int16_t) || (remaining % sizeof(int16_t)) != 0) return false;
  int16_t silence[64] = {};
  while (remaining > 0) {
    const size_t chunk = (remaining < sizeof(silence)) ? remaining : sizeof(silence);
    size_t accepted = 0;
    const esp_err_t err = i2s_write(I2S_NUM_0, silence, chunk, &accepted, timeout);
    if (s_txDmaBytes) s_txDmaOffset = (s_txDmaOffset + accepted) % s_txDmaBytes;
    if (err != ESP_OK || accepted < chunk) return false;
    remaining -= accepted;
  }
  s_txPrevL = 0;
  s_txPrevR = 0;
  return s_txDmaOffset == 0;
}

void txEnd() {
  if (retirementPending()) return;
  if (!lockI2s(pdMS_TO_TICKS(500))) {
    Serial.println("[hal_audio] txEnd: lock timeout");
    return;
  }
  if (s_txInstalled) {
    const bool hpWasOn = !s_hpMuted.load(std::memory_order_acquire) ||
                         s_hpDriverPowered.load(std::memory_order_acquire);
    writeHeadphoneMute(true);   // Mute PGAs & start HP pop-removal power-down
    writeSpeakerAmpMute(true);  // Mute Class-D speaker amp before BCLK stops
    if (hpWasOn) {
      // Wait for TLV320's pop-removal ramp-down while clocks remain stable.
      vTaskDelay(pdMS_TO_TICKS(22));
    }
    powerDownClocks();          // Power down NDAC/MDAC/PLL before stopping BCLK
    i2s_stop(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
    s_txInstalled = false;
  }
  s_txDmaBytes = 0;
  s_txDmaOffset = 0;
  s_txUpsampleFactor = 1u;
  s_txPrevL = 0;
  s_txPrevR = 0;
  s_fixedProbeScaleBp.store(0, std::memory_order_release);
  unlockI2s();
  guardEvent(GuardEventType::TxEnd, false);
}

bool txReady() {
  return !retirementPending() && s_txInstalled;
}

}  // namespace audio
}  // namespace hal
