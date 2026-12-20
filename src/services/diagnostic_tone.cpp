#include "services/diagnostic_tone.h"
#include "core/audio_dsp.h"
#include "hal/hal_audio.h"
#include "services/media_volume.h"
#include <Arduino.h>

namespace services { namespace diagnostics {
void Tone::start() {
    hal::audio::hardwareReset();
    delay(50);
    (void)hal::audio::initCodec(0x18);
    (void)hal::audio::configureForPlayback();
#ifdef ARDUINO
    const uint16_t probeBp = hal::audio::getEffectiveOutputRoute() == hal::audio::OutputRoute::HeadphonesOnly
        ? 5000u : audio::media_volume::kSpeakerMaxGainBasisPoints;
    hal::audio::setFixedProbeScaleBasisPoints(probeBp);
#endif
    (void)hal::audio::txBegin(44100);
    phase_ = 0.0f;
}
void Tone::writeBlock() {
    if (!hal::audio::txReady()) return;
    int16_t samples[256];
    const bool hpOnly = hal::audio::getEffectiveOutputRoute() == hal::audio::OutputRoute::HeadphonesOnly;
#ifdef ARDUINO
    hal::audio::setFixedProbeScaleBasisPoints(
        hpOnly ? 5000u : audio::media_volume::kSpeakerMaxGainBasisPoints);
#endif
    const float peakGain = hpOnly
        ? 0.5f : audio::media_volume::kSpeakerMaxGainBasisPoints / 10000.0f;
    core::dsp::generateSine(samples, 256, phase_, 440.0f, 44100.0f, peakGain);
    size_t written = 0;
    (void)hal::audio::txWrite(samples, 256, &written, portMAX_DELAY);
}
void Tone::stop() {
    hal::audio::txEnd();
#ifdef ARDUINO
    hal::audio::setFixedProbeScaleBasisPoints(0);
#endif
}
} }
