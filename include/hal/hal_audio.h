#pragma once

#include <Adafruit_TLV320DAC3100.h>
#include <driver/i2s.h>

// Audio HAL - manages TLV320DAC3100 codec via I2C and I2S for mic input
// This HAL is the single owner of ESP32 I2S driver state.
// App code must not call any i2s_* APIs directly.
// Pending worker retirement temporarily rejects codec/driver mutations and new
// reads/writes; readiness queries report unavailable. Existing in-flight calls can finish.
// Saved output-route preferences remain writable and apply when playback restores.

namespace hal {
namespace audio {

// Codec initialization
void hardwareReset();
bool initCodec(uint8_t i2cAddress = 0x18);
/** True after a successful initCodec() (or after configureForPlayback succeeded post-reset). */
bool codecReady();

// Codec configuration  
bool configureForPlayback();     // Configure codec for DAC output
bool ensurePlaybackReady();      // Ensure codec is initialized, in playback mode, with consistent gain/route
bool configureForRecording();    // Configure codec for ADC input (mic)

/** Enable the TLV320 jack detector and route its event to codec GPIO1/INT1. */
bool configureHeadsetDetection();
/** Raw TLV320 headset status: 0=none, 1=headphones, 3=headset with microphone. */
uint8_t headsetStatus();
/** Read codec IRQ flags; clearSticky=true clears latched flags after reading. */
uint8_t headsetIrqFlags(bool clearSticky = true);
/** Diagnostic raw codec register read. */
bool readRegister(uint8_t page, uint8_t reg, uint8_t* value);

/** Monotonic counter bumped on every configureForPlayback/Recording(). */
uint32_t codecConfigGeneration();
// Headphone-amp diagnostics: whether the amp is off (HP drivers muted and powered
// down) as last written, and how many times it was turned on / off since boot.
struct HeadphoneMuteStats { bool muted; uint32_t unmutes; uint32_t mutes; };
HeadphoneMuteStats headphoneMuteStats();


/**
 * End of a mic capture session: uninstall I2S RX and reconfigure the TLV320 for
 * speaker/headphone playback (DAC path). Call after every finished mic use.
 */
void endMicSession();

/** Full UI playback restore: endMicSession() + tear down any I2S TX + SFX cache reset. */
void restoreForUiPlayback();

/** Invalidate all cached codec/I2S state after waking from light sleep. The codec
 *  PLL is derived from I2S BCLK, which stops during sleep, so the codec config is
 *  dead on wake even though s_codecInitialized survived in RAM. Forces the next
 *  playback to fully re-init the codec (hardwareReset + initCodec + reconfigure),
 *  so the wake chime / alarm actually produce sound. */
void invalidateForWake();
/** UI task, before shallow sleep. invalidateForWake() plus ~RESET held low so the
 *  codec sits in hardware power-down. No-op while a playback worker retires.
 *  Playback after wake re-initializes through the normal hardwareReset() path. */
void powerDownForSleep();
void setSpeakerEnabled(bool on); // Force speaker amp on/off
void setHeadphoneEnabled(bool on); // Force HPL/HPR driver on/off (independent of speaker)

/** Selected output mode. Numeric values are persisted in NVS; do not reorder. */
enum class OutputRoute {
  Both = 0,           ///< Speaker amp + HP driver both on (default).
  SpeakerOnly = 1,    ///< Speaker on, HP driver powered down.
  HeadphonesOnly = 2, ///< HP driver on, speaker amp off.
  Auto = 3,          ///< Speaker unless a headphone/headset plug is detected.
};
void setOutputRoute(OutputRoute r);
OutputRoute getOutputRoute();
/** Resolved physical route (never Auto); also selects the media volume profile. */
OutputRoute getEffectiveOutputRoute();
/** Poll jack detection on the UI task (O(1) snapshot when sys_hw_task polls Wire1). */
void serviceOutputRoute(uint32_t nowMs);
/** Enable/disable background Wire1 headset status polling from sys_hw_task. */
void setBackgroundHeadsetPolling(bool enabled);
/** sys_hw_task only (while Wire1 is not paused for camera/sleep): sample TLV320 jack status. */
void pollHeadsetFromBus();

/** Persist route and apply immediately. */
void outputRouteSaveToNvs(OutputRoute r);

// -----------------------------------------------------------------------------
// I2S TX (DAC playback)
// -----------------------------------------------------------------------------
// Uses I2S_NUM_0 in TX mode with external I2S pins defined in Pins.h.
// This is intentionally minimal: apps can implement decoding/ring buffers,
// but the HAL owns install/uninstall and write calls.
bool txBegin(uint32_t sampleRate);
esp_err_t txWrite(const int16_t* samples, size_t sampleCount, size_t* bytesWritten, TickType_t timeout);
/** Pad the current DMA buffer with zeros so the next finite sound starts cleanly. */
bool txFinishBuffer(TickType_t timeout);
void txEnd();
bool txReady();
/** Monotonic counter incremented on every successful txBegin(). Use to detect TX ownership changes. */
uint32_t txGeneration();

/** Hardware-safety unconditional digital PCM ceiling whenever the speaker path is active:
 *  ceil(32767 * 2000 / 10000) = 6554. */
constexpr uint16_t kSpeakerMaxPcm = 6554;
/** Base analog SPK_VOL attenuation code (Page 1 Reg 38 bits 6:0): 6 = -3.0 dB. */
constexpr uint8_t kSpeakerAnalogAttenCode = 6;
/** Max extra 0.5 dB attenuation steps moved into TLV320 silicon (66 = 33.0 dB).
 *  Keeps P1R38 in [34..72] (-17..-36 dB) and HPL/HPR (Both) in [32..70], strictly
 *  inside TI SLAS894's exact 0.5 dB/step linear region (0..72). */
constexpr uint8_t kSpeakerAnalogAttenMaxExtraSteps = 66;

/** Compute extra analog attenuation in 0.5 dB steps (0..66) for target gain bp (0..10000).
 *  When targetBp <= 0, sets *outDisconnected = true (if provided) and returns 0. */
uint8_t computeSpeakerExtraAttenSteps(int targetBp, bool* outDisconnected = nullptr);

/** Reconcile TLV320 P1R38 speaker attenuation, P1R42 mute bit, and (in Both mode)
 *  HPL/HPR analog trim with the current master volume, probe override, and TX state. */
void syncSpeakerAttenuation();

/** Called right before Camera pauses Wire1 so the Class-D speaker amp (P1R42) is
 *  unmuted for shutter SFX when speaker is active and volume > 0 (P1R38 remains
 *  attenuated in silicon). */
void prepareForCameraWire1Pause();

/** TLV320DAC3100 PLL/divider configuration for a given I2S sample rate (BCLK = 32*fs). */
struct PllConfig {
  uint8_t p = 1;
  uint8_t r = 4;
  uint8_t j = 16;
  uint16_t d = 0;
  uint8_t ndac = 2;
  uint8_t mdac = 8;
  uint16_t dosr = 128;
};
PllConfig computePllConfigForRate(uint32_t sampleRate);

/** Scoped fixed-level probe override for hardware diagnostic tones (e.g. DiagnosticTone).
 *  0 disables override (normal master volume). Non-zero is clamped to <= 2000 bp whenever
 *  speaker is active, and <= 5000 bp only on verified HeadphonesOnly. */
void setFixedProbeScaleBasisPoints(uint16_t bp);
uint16_t fixedProbeScaleBasisPoints();

// -----------------------------------------------------------------------------
// [audio-tx-guard] Diagnostics & Telemetry Ring Buffer
// -----------------------------------------------------------------------------
enum class GuardEventType : uint8_t {
  InitCodec = 0,
  ConfigurePlayback = 1,
  EnsurePlaybackReady = 2,
  ApplyOutputRoute = 3,
  EndMicSession = 4,
  InvalidateForWake = 5,
  PowerDownForSleep = 6,
  TxBegin = 7,
  TxEnd = 8,
  TxPcmAnomaly = 9,
  RegAnomaly = 10,
  HeadphoneMute = 11,
  AuditDeferred = 12,
  ManualSnapshot = 13,
  TxPcmAttenuated = 14,
};

struct GuardEntry {
  uint32_t ms = 0;
  uint32_t sampleRate = 0;
  GuardEventType event = GuardEventType::ManualSnapshot;
  OutputRoute route = OutputRoute::Both;
  OutputRoute effectiveRoute = OutputRoute::Both;
  uint8_t speakerEnabled = 0;
  uint8_t hpMuted = 0;
  uint8_t deferred = 0;
  uint8_t i2cOk = 0;
  uint8_t sfxVol = 0;
  uint8_t mediaVol = 0;
  uint16_t expectedMaxPcm = 0;
  uint16_t actualPeakPcm = 0;
  uint16_t actualRmsPcm = 0;
  uint8_t regP0R65 = 0;
  uint8_t regP0R66 = 0;
  uint8_t regP1R38 = 0;
  uint8_t regP1R42 = 0;
  uint8_t regP1R31 = 0;
  uint8_t regP1R40 = 0;
  uint8_t regP1R41 = 0;
};

struct GuardSnapshot {
  static constexpr size_t kRingSize = 16;
  GuardEntry entries[kRingSize] = {};
  size_t count = 0;
  uint32_t totalAnomalies = 0;
  uint32_t pcmAnomalies = 0;
  uint32_t regAnomalies = 0;
  uint32_t txAttenuations = 0;
  uint16_t lastExpectedMaxPcm = 0;
  uint16_t lastBurstPeakPcm = 0;
  uint16_t lastBurstRmsPcm = 0;
  uint16_t maxObservedPeakPcm = 0;
  uint32_t currentSampleRate = 0;
  OutputRoute outputRoute = OutputRoute::Both;
  OutputRoute effectiveRoute = OutputRoute::Both;
  bool codecInitialized = false;
  bool speakerEnabled = false;
  bool hpMuted = false;
  bool routeDeferred = false;
  uint8_t sfxVol = 0;
  uint8_t mediaVol = 0;
  bool liveRegsOk = false;
  uint8_t regP0R65 = 0;
  uint8_t regP0R66 = 0;
  uint8_t regP1R38 = 0;
  uint8_t regP1R42 = 0;
  uint8_t regP1R31 = 0;
  uint8_t regP1R40 = 0;
  uint8_t regP1R41 = 0;
  bool clockRegsOk = false;
  bool pllMismatch = false;
  uint8_t regP0R04 = 0;
  uint8_t regP0R05 = 0;
  uint8_t regP0R06 = 0;
  uint8_t regP0R11 = 0;
  uint8_t regP0R12 = 0;
  uint8_t regP0R63 = 0;
  uint8_t regP1R33 = 0;
};

const char* guardEventName(GuardEventType ev);
GuardSnapshot guardSnapshot(bool readLiveRegs = false);
void guardReset();
void guardDumpSerial(const char* reason = nullptr);

// Microphone (I2S RX) — I2S_NUM_0 is shared with DAC TX; only one mode at a time.
bool initMic(bool streaming = false);   // Codec → recording, then install I2S RX
/** Uninstall I2S RX only (no codec change). For transient pause inside one recording app. */
void deinitMic();
bool micReady();
esp_err_t readMic(void* data, size_t bytes, size_t* bytesRead, TickType_t timeout);

}  // namespace audio
}  // namespace hal
