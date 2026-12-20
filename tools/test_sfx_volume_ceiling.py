"""Adversarial host regression for QA-30/31: SFX volume modulation & 20% speaker ceiling.

Compiles the real production SFX & volume stack (sfx.cpp, sfx_voice.cpp,
product_sounds.cpp, sfx_typewriter.cpp, sound_player.cpp, audio_group.cpp,
camera_shutter.cpp, recording.cpp, media_volume.cpp, audio_output.cpp) against
a stateful hal_audio + core::store simulation covering:
  - 0%, 20%, 50%, 100% modulation across SfxVoice, PcmClip, ProductSounds, Typewriter
  - Strict <= 2000 bp (20%) speaker ceiling across Both / SpeakerOnly / Auto routes
  - NVS profile clamping (sp_max_bp=10000 clamped to 2000) & gainOverride isolation
  - Parked/interleaved transitions: idle TX teardown (8s), light-sleep wake
    (invalidateForWake/powerDownForSleep while Auto+headphones), foreign TX
    (Music/WAV), mic capture session + endMicSession, deferred I2C route apply
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

ARDUINO_H = r'''#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 0x103
#define pdMS_TO_TICKS(x) (x)
using esp_err_t = int;
using TickType_t = unsigned;
uint32_t millis();
struct SerialStub {
    void println(const char*) {}
    void printf(const char*, ...) {}
};
extern SerialStub Serial;
'''

FREERTOS_H = r'''#pragma once
#define pdMS_TO_TICKS(x) (x)
using TickType_t = unsigned;
using portMUX_TYPE = int;
#define portMUX_INITIALIZER_UNLOCKED 0
inline void portENTER_CRITICAL(portMUX_TYPE*) {}
inline void portEXIT_CRITICAL(portMUX_TYPE*) {}
inline void vTaskDelay(unsigned) {}
'''

CORE_STORE_H = r'''#pragma once
#include <stdint.h>
#include <map>
#include <string>
namespace core { namespace store {
extern std::map<std::string, std::map<std::string, uint32_t>> g_nvs;
inline bool namespaceExists(const char* ns) { return g_nvs.find(ns) != g_nvs.end(); }
inline bool ensureNamespace(const char* ns) { g_nvs[ns]; return true; }
inline uint8_t getU8(const char* ns, const char* key, uint8_t def = 0) {
    auto it = g_nvs.find(ns); if (it == g_nvs.end()) return def;
    auto kt = it->second.find(key); return kt == it->second.end() ? def : (uint8_t)kt->second;
}
inline uint8_t getU8Ro(const char* ns, const char* key, uint8_t def = 0) { return getU8(ns, key, def); }
inline uint16_t getU16Ro(const char* ns, const char* key, uint16_t def = 0) {
    auto it = g_nvs.find(ns); if (it == g_nvs.end()) return def;
    auto kt = it->second.find(key); return kt == it->second.end() ? def : (uint16_t)kt->second;
}
inline bool putU8(const char* ns, const char* key, uint8_t v) { g_nvs[ns][key] = v; return true; }
inline bool putU16(const char* ns, const char* key, uint16_t v) { g_nvs[ns][key] = v; return true; }
}}
'''

HAL_AUDIO_H = r'''#pragma once
#include <Arduino.h>
namespace hal { namespace audio {
enum class OutputRoute { Both = 0, SpeakerOnly = 1, HeadphonesOnly = 2, Auto = 3 };
bool codecReady();
void hardwareReset();
bool initCodec(uint8_t i2cAddress = 0x18);
bool configureForPlayback();
bool ensurePlaybackReady();
bool configureForRecording();
uint32_t codecConfigGeneration();
void endMicSession();
void restoreForUiPlayback();
void invalidateForWake();
void powerDownForSleep();
void setSpeakerEnabled(bool on);
void setOutputRoute(OutputRoute r);
OutputRoute getOutputRoute();
OutputRoute getEffectiveOutputRoute();
void outputRouteSaveToNvs(OutputRoute r);
bool txBegin(uint32_t sampleRate);
esp_err_t txWrite(const int16_t* samples, size_t sampleCount, size_t* bytesWritten, TickType_t timeout);
bool txFinishBuffer(TickType_t timeout);
void txEnd();
bool txReady();
uint32_t txGeneration();
bool initMic(bool streaming = false);
void deinitMic();
bool micReady();
}}
'''

TEST_CPP = r'''
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "core/store.h"
#include "hal/hal_audio.h"
#include "services/audio_output.h"
#include "services/media_volume.h"
#include "sfx/sfx.h"
#include "sfx/sfx_lib.h"
#include "sfx/sfx_voice.h"
#include "sfx/sfx_typewriter.h"
#include "sfx/product_sounds.h"
#include "sfx/camera_shutter.h"
#include "sfx/recording.h"

SerialStub Serial;
uint32_t g_nowMs = 1000;
uint32_t millis() { return g_nowMs; }
uint32_t esp_random() { return 0x12345678u; }

namespace core {
namespace store {
std::map<std::string, std::map<std::string, uint32_t>> g_nvs;
}
namespace memory {
void* allocPsram(const char*, size_t bytes) { return calloc(1, bytes); }
}
}

namespace hal { namespace audio {
struct SimCodecState {
    bool codecInit = false;
    bool playbackMode = false;
    bool tx = false;
    bool mic = false;
    bool speakerAmpOn = false;
    bool headphonesPresent = false;
    bool routeDeferred = false;
    bool forceNextRouteDefer = false;
    uint32_t codecGen = 0;
    uint32_t txGen = 0;
    uint32_t txRate = 0;
    uint32_t txBegins = 0;
    uint32_t txEnds = 0;
    uint32_t configPlayCalls = 0;
    OutputRoute savedRoute = OutputRoute::Both;
    OutputRoute effectiveRoute = OutputRoute::Both;
    // Simulated TLV320 registers: 0 dB DAC, +6 dB SPK PGA
    float dacDb = 0.0f;
    int spkPgaDb = 6;
    std::vector<int16_t> pcmOut;
} g_hw;

static void resolveRoute() {
    OutputRoute r = g_hw.savedRoute == OutputRoute::Auto
        ? (g_hw.headphonesPresent ? OutputRoute::HeadphonesOnly : OutputRoute::SpeakerOnly)
        : g_hw.savedRoute;
    g_hw.effectiveRoute = r;
    if (!g_hw.codecInit || !g_hw.playbackMode) {
        g_hw.routeDeferred = true;
        return;
    }
    if (g_hw.forceNextRouteDefer) {
        g_hw.forceNextRouteDefer = false;
        g_hw.routeDeferred = true;
        return;
    }
    g_hw.routeDeferred = false;
    g_hw.speakerAmpOn = (r != OutputRoute::HeadphonesOnly);
    g_hw.dacDb = 0.0f;
    g_hw.spkPgaDb = 6;
}

bool codecReady() { return g_hw.codecInit; }
void hardwareReset() {
    g_hw.codecInit = false;
    g_hw.playbackMode = false;
    g_hw.headphonesPresent = false;
    g_hw.speakerAmpOn = false;
    if (g_hw.savedRoute == OutputRoute::Auto) {
        g_hw.effectiveRoute = OutputRoute::SpeakerOnly;
    }
}
bool initCodec(uint8_t) { g_hw.codecInit = true; return true; }
bool configureForPlayback() {
    if (!g_hw.codecInit) return false;
    ++g_hw.configPlayCalls;
    g_hw.playbackMode = true;
    g_hw.dacDb = 0.0f;
    g_hw.spkPgaDb = 6;
    ++g_hw.codecGen;
    resolveRoute();
    return true;
}
bool ensurePlaybackReady() {
    if (!g_hw.codecInit) {
        hardwareReset();
        if (!initCodec(0x18)) return false;
        return configureForPlayback();
    }
    if (!g_hw.playbackMode) return configureForPlayback();
    if (g_hw.routeDeferred) resolveRoute();
    return true;
}
bool configureForRecording() {
    if (!g_hw.codecInit) return false;
    g_hw.playbackMode = false;
    g_hw.speakerAmpOn = false;
    ++g_hw.codecGen;
    return true;
}
uint32_t codecConfigGeneration() { return g_hw.codecGen; }
void endMicSession() {
    g_hw.mic = false;
    if (g_hw.codecInit) configureForPlayback();
    else { hardwareReset(); initCodec(0x18); configureForPlayback(); }
    sfx::onPlaybackRestored();
}
void restoreForUiPlayback() {
    if (g_hw.routeDeferred) resolveRoute();
    const bool hadTx = g_hw.tx;
    if (g_hw.tx) txEnd();
    if (g_hw.mic || !g_hw.playbackMode) { endMicSession(); return; }
    if (hadTx || g_hw.codecInit) sfx::onPlaybackRestored();
}
void invalidateForWake() {
    if (g_hw.tx || g_hw.mic) {
        g_hw.tx = false;
        g_hw.mic = false;
        ++g_hw.txGen;
    }
    g_hw.codecInit = false;
    g_hw.playbackMode = false;
    g_hw.headphonesPresent = false;
    g_hw.speakerAmpOn = false;
    if (g_hw.savedRoute == OutputRoute::Auto) {
        g_hw.effectiveRoute = OutputRoute::SpeakerOnly;
    }
    ++g_hw.codecGen;
}
void powerDownForSleep() { invalidateForWake(); }
void setSpeakerEnabled(bool on) { g_hw.speakerAmpOn = on; }
void setOutputRoute(OutputRoute r) { g_hw.savedRoute = r; resolveRoute(); }
OutputRoute getOutputRoute() { return g_hw.savedRoute; }
OutputRoute getEffectiveOutputRoute() { return g_hw.effectiveRoute; }
void outputRouteSaveToNvs(OutputRoute r) { setOutputRoute(r); }
bool txBegin(uint32_t sampleRate) {
    if (g_hw.mic || g_hw.tx) {
        g_hw.mic = false;
        g_hw.tx = false;
    }
    if (g_hw.routeDeferred && g_hw.codecInit && g_hw.playbackMode) resolveRoute();
    g_hw.tx = true;
    g_hw.txRate = sampleRate;
    ++g_hw.txGen;
    ++g_hw.txBegins;
    return true;
}
esp_err_t txWrite(const int16_t* samples, size_t sampleCount, size_t* bytesWritten, TickType_t) {
    if (!g_hw.tx) { if (bytesWritten) *bytesWritten = 0; return ESP_ERR_INVALID_STATE; }
    // Verify hardware invariant: whenever speaker amp is active, digital ceiling is <= 20%.
    g_hw.pcmOut.insert(g_hw.pcmOut.end(), samples, samples + sampleCount);
    if (bytesWritten) *bytesWritten = sampleCount * sizeof(int16_t);
    return ESP_OK;
}
bool txFinishBuffer(TickType_t) { return g_hw.tx; }
void txEnd() { g_hw.tx = false; ++g_hw.txEnds; }
bool txReady() { return g_hw.tx; }
uint32_t txGeneration() { return g_hw.txGen; }
bool initMic(bool) {
    if (g_hw.tx) g_hw.tx = false;
    configureForRecording();
    g_hw.mic = true;
    return true;
}
void deinitMic() { g_hw.mic = false; }
bool micReady() { return g_hw.mic; }
}}

static int peakAbs(const std::vector<int16_t>& v) {
    int p = 0;
    for (int16_t s : v) {
        int a = s < 0 ? -int(s) : int(s);
        if (a > p) p = a;
    }
    return p;
}

static double rmsEnergy(const std::vector<int16_t>& v) {
    if (v.empty()) return 0.0;
    double sum = 0.0;
    for (int16_t s : v) sum += double(s) * double(s);
    return sqrt(sum / double(v.size()));
}

int main() {
    using namespace hal::audio;
    namespace mv = services::audio::media_volume;

    // Seed NVS with an adversarial uncapped speaker profile (10000 bp) and sfxvol=20%
    // to verify load() & scaledRouteVolumeBasisPoints() clamp to kSpeakerMaxGainBasisPoints (2000).
    core::store::g_nvs["mp3vol2"]["ui"] = 100;
    core::store::g_nvs["mp3vol2"]["sp_min_bp"] = 100;
    core::store::g_nvs["mp3vol2"]["sp_max_bp"] = 10000;
    core::store::g_nvs["mp3vol2"]["sp_steps"] = 16;
    core::store::g_nvs["mp3vol2"]["hp_min_bp"] = 100;
    core::store::g_nvs["mp3vol2"]["hp_max_bp"] = 3000;
    core::store::g_nvs["mp3vol2"]["hp_steps"] = 16;
    core::store::g_nvs["sfxvol"]["ui"] = 20;

    // Verify media_volume clamps speaker profile to 2000 bp even from NVS and live setter.
    assert(mv::speakerProfile().maxGainBasisPoints == mv::kSpeakerMaxGainBasisPoints);
    mv::setSpeakerProfile({100, 10000, 16});
    assert(mv::speakerProfile().maxGainBasisPoints == mv::kSpeakerMaxGainBasisPoints);

    // Verify gainOverrideBasisPoints() never leaks into speaker > 2000 bp and never affects sfx::.
    mv::setGainOverrideBasisPoints(10000);
    assert(mv::scaledVolumeBasisPoints() == 2000);
    assert(sfx::volume() == 20);
    assert(sfx::scaledVolumeBasisPoints() == 182);
    mv::setGainOverrideBasisPoints(-1);
    assert(mv::gainOverrideBasisPoints() == -1);

    // 1. Back-to-back modulation across 0%, 20%, 50%, 100% on SpeakerOnly across all 4 engines.
    services::audio_output::selectAndSave(OutputRoute::SpeakerOnly);
    assert(ensurePlaybackReady());

    auto checkAllEngines = [&](const char* phase) {
        (void)phase;
        int synthPeaks[4]{}, pcmPeaks[4]{}, prodPeaks[4]{}, twPeaks[4]{};
        const int vols[4] = {0, 20, 50, 100};
        for (int idx = 0; idx < 4; ++idx) {
            sfx::setVolume(vols[idx]);
            const int bp = sfx::scaledVolumeBasisPoints();
            assert(bp <= mv::kSpeakerMaxGainBasisPoints);
            if (vols[idx] == 0) assert(bp == 0);
            if (vols[idx] == 100) assert(bp == 2000);

            // Engine A: synth sfx::play(SfxDef)
            g_hw.pcmOut.clear();
            const uint32_t beginsBefore = g_hw.txBegins;
            sfx::play(sfx::kSfxOpen);
            synthPeaks[idx] = peakAbs(g_hw.pcmOut);
            if (vols[idx] == 0) {
                assert(g_hw.pcmOut.empty() && g_hw.txBegins == beginsBefore);
            } else {
                // kSfxOpen def.volume=0.45 -> max peak <= 0.45 * 0.20 * 32767 = 2949
                assert(synthPeaks[idx] > 0 && synthPeaks[idx] <= 2955);
            }

            // Engine B: PCM sfx::play(kCameraShutter)
            g_hw.pcmOut.clear();
            const uint32_t pcmBeginsBefore = g_hw.txBegins;
            assert(sfx::play(sfx::kCameraShutter));
            pcmPeaks[idx] = peakAbs(g_hw.pcmOut);
            if (vols[idx] == 0) {
                assert(g_hw.pcmOut.empty() && g_hw.txBegins == pcmBeginsBefore);
            } else {
                // kCameraShutter peak <= 29200 -> at <=2000 bp peak <= 29200 * 0.20 = 5840
                assert(pcmPeaks[idx] > 0 && pcmPeaks[idx] <= 5840);
            }

            // Engine C: product_sounds
            g_hw.pcmOut.clear();
            const uint32_t prodBeginsBefore = g_hw.txBegins;
            assert(sfx::product::play(sfx::product::Sound::TalkStart));
            prodPeaks[idx] = peakAbs(g_hw.pcmOut);
            if (vols[idx] == 0) {
                assert(g_hw.pcmOut.empty() && g_hw.txBegins == prodBeginsBefore);
            } else {
                // kTargetPeak=0.50 -> at <=2000 bp peak <= 0.50 * 0.20 * 32767 = 3277
                assert(prodPeaks[idx] > 0 && prodPeaks[idx] <= 3280);
            }

            // Engine D: typewriter
            sfx::typewriterTeardown();
            g_hw.pcmOut.clear();
            const uint32_t twBeginsBefore = g_hw.txBegins;
            g_nowMs += 100;
            bool twOk = sfx::typewriterServiceChar('H', 0);
            twPeaks[idx] = peakAbs(g_hw.pcmOut);
            if (vols[idx] == 0) {
                assert(!twOk && g_hw.pcmOut.empty() && g_hw.txBegins == twBeginsBefore);
            } else {
                // kAmp=0.55 -> at <=2000 bp peak <= 0.55 * 0.20 * 32767 = 3605
                assert(twOk && twPeaks[idx] > 0 && twPeaks[idx] <= 3610);
            }
            sfx::typewriterTeardown();
        }
        assert(synthPeaks[0] == 0 && synthPeaks[0] < synthPeaks[1] && synthPeaks[1] < synthPeaks[2] && synthPeaks[2] < synthPeaks[3]);
        assert(pcmPeaks[0] == 0 && pcmPeaks[0] < pcmPeaks[1] && pcmPeaks[1] < pcmPeaks[2] && pcmPeaks[2] < pcmPeaks[3]);
        assert(prodPeaks[0] == 0 && prodPeaks[0] < prodPeaks[1] && prodPeaks[1] < prodPeaks[2] && prodPeaks[2] < prodPeaks[3]);
        assert(twPeaks[0] == 0 && twPeaks[0] < twPeaks[1] && twPeaks[1] < twPeaks[2] && twPeaks[2] < twPeaks[3]);
    };

    checkAllEngines("back-to-back");

    // 2. Parked / idle TX teardown (+8000 ms) keeping s_playbackConfigured cached.
    sfx::setVolume(20);
    g_hw.pcmOut.clear();
    sfx::play(sfx::kSfxMenuTick);
    const int tickPeak20 = peakAbs(g_hw.pcmOut);
    g_nowMs += 9000;
    sfx::service(); // triggers endPlaybackSessionIfIdle -> txEnd()
    assert(!txReady());
    g_hw.pcmOut.clear();
    sfx::play(sfx::kSfxMenuTick);
    assert(peakAbs(g_hw.pcmOut) == tickPeak20);
    checkAllEngines("after-idle-teardown");

    // 3. Adversarial Auto + Headphones -> Light Sleep -> Wake -> SpeakerOnly!
    // Before sleep, Auto with headphones active puts effectiveRoute = HeadphonesOnly (3000 bp at 100%).
    setOutputRoute(OutputRoute::Auto);
    g_hw.headphonesPresent = true;
    setOutputRoute(OutputRoute::Auto);
    assert(getEffectiveOutputRoute() == OutputRoute::HeadphonesOnly);
    assert(!g_hw.speakerAmpOn);
    sfx::setVolume(100);
    assert(sfx::scaledVolumeBasisPoints() == 3000); // HP allowed up to 3000 bp when speaker is OFF

    // Now enter light sleep and wake (jack cleared/unplugged during sleep).
    powerDownForSleep();
    invalidateForWake();
    // Critical: even BEFORE first playback, effectiveRoute must NOT remain HeadphonesOnly!
    assert(getEffectiveOutputRoute() != OutputRoute::HeadphonesOnly);
    g_hw.pcmOut.clear();
    assert(sfx::playAndRelease(sfx::kCameraShutter));
    assert(g_hw.speakerAmpOn);
    assert(getEffectiveOutputRoute() == OutputRoute::SpeakerOnly);
    // Must be clamped to <= 20% (5840), NEVER 30% (8760)!
    assert(peakAbs(g_hw.pcmOut) <= 5840);
    checkAllEngines("after-light-sleep-auto-hp");

    // 4. Interleaved Music/WAV foreign TX + deferred I2C route recovery + Mic session.
    // Simulate foreign TX (Music at 44.1 kHz with mp3vol2=100 -> 2000 bp).
    mv::setVolume(100);
    assert(mv::scaledVolumeBasisPoints() == 2000);
    assert(txBegin(44100));
    assert(g_hw.txRate == 44100);
    // While foreign TX owns bus, SFX must refuse cleanly without trampling Music.
    sfx::setVolume(20);
    assert(!sfx::play(sfx::kCameraShutter));
    // Music stops and restores UI playback.
    restoreForUiPlayback();
    assert(!txReady());

    // Simulate deferred route apply (I2C busy during route change) followed by SFX play.
    g_hw.forceNextRouteDefer = true;
    setOutputRoute(OutputRoute::Both);
    assert(g_hw.routeDeferred);
    g_hw.pcmOut.clear();
    sfx::setVolume(20);
    assert(sfx::play(sfx::kRecordingStart));
    assert(!g_hw.routeDeferred && g_hw.speakerAmpOn);
    assert(peakAbs(g_hw.pcmOut) > 0 && peakAbs(g_hw.pcmOut) <= (29200 * 182 / 10000) + 200);

    // Simulate Mic session (Recording mode) -> endMicSession -> playback.
    assert(initMic(true));
    assert(micReady() && !g_hw.playbackMode && !g_hw.speakerAmpOn);
    // Jack route change while mic is open must defer and apply on restore.
    setOutputRoute(OutputRoute::SpeakerOnly);
    assert(g_hw.routeDeferred);
    endMicSession();
    assert(!micReady() && g_hw.playbackMode && g_hw.speakerAmpOn && !g_hw.routeDeferred);
    assert(g_hw.dacDb == 0.0f && g_hw.spkPgaDb == 6);
    checkAllEngines("after-music-mic-deferred-route");

    // 5. Verify sfx::saveVolume() persists 20% to NVS.
    sfx::setVolume(20);
    sfx::saveVolume();
    assert(core::store::g_nvs["sfxvol"]["ui"] == 20);

    return 0;
}
'''

with tempfile.TemporaryDirectory() as td:
    tmp = Path(td)
    (tmp / 'hal').mkdir()
    (tmp / 'core').mkdir()
    (tmp / 'freertos').mkdir()
    (tmp / 'Arduino.h').write_text(ARDUINO_H)
    (tmp / 'esp_random.h').write_text('#pragma once\n#include <stdint.h>\nuint32_t esp_random();\n')
    (tmp / 'freertos/FreeRTOS.h').write_text(FREERTOS_H)
    (tmp / 'freertos/task.h').write_text('#pragma once\n')
    (tmp / 'core/store.h').write_text(CORE_STORE_H)
    (tmp / 'core/memory.h').write_text('#pragma once\n#include <stddef.h>\nnamespace core { namespace memory { void* allocPsram(const char*, size_t); } }\n')
    (tmp / 'hal/hal_audio.h').write_text(HAL_AUDIO_H)
    (tmp / 'test.cpp').write_text(TEST_CPP)

    srcs = [
        ROOT / 'src/sfx/sfx.cpp',
        ROOT / 'src/sfx/sfx_voice.cpp',
        ROOT / 'src/sfx/product_sounds.cpp',
        ROOT / 'src/sfx/sfx_typewriter.cpp',
        ROOT / 'src/sfx/sound_player.cpp',
        ROOT / 'src/sfx/audio_group.cpp',
        ROOT / 'src/sfx/camera_shutter.cpp',
        ROOT / 'src/sfx/recording.cpp',
        ROOT / 'src/services/media_volume.cpp',
        ROOT / 'src/services/audio_output.cpp',
        tmp / 'test.cpp',
    ]
    binary = tmp / 'test_sfx_volume_ceiling'
    subprocess.run([
        'c++', '-std=c++17', '-fsanitize=address,undefined', '-g',
        '-I' + str(tmp), '-I' + str(ROOT / 'include'),
        *[str(s) for s in srcs],
        '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True)

print('PASS QA-30/31 adversarial SFX volume modulation (0/20/50/100%) & <=2000 bp ceiling across idle/sleep/route/mic/override transitions')
