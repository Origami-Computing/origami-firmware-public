#include "sfx/sound_player.h"
#include <Arduino.h>

namespace sfx {
void initSoundPlayer(SoundPlayer& n) {
    n.playing  = false;
    n.repeating = false;
    n.repeatGapMs = 0;
    n.repeatAtMs = 0;
    n.lastPumpMs = 0;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    n.startedCount = n.completedCount = n.renderedFrames = 0;
#endif
}

void SoundPlayer::playFromDef(const SfxDef& def, uint32_t now) {
    if (sfx::scaledVolumeBasisPoints() <= 0) {
        playing = false;
        voice.stop();
        if (repeating) repeatAtMs = now + repeatGapMs;
        return;
    }
    const uint16_t durMs = (uint16_t)(def.duration * 1000.f + 0.5f);
    playing = true;
    lastPumpMs = 0;
    voice.start(def);
    if (!sfx::beginPlaybackSession()) {
        playing = false;
        voice.stop();
        return;
    }
    sfx::notePlaybackActivity(now + durMs + 8000u);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    ++startedCount;
#endif
}

void SoundPlayer::repeatFromDef(const SfxDef& def, uint16_t gapMs, uint32_t now) {
    repeatDef = def;
    repeatGapMs = gapMs;
    repeating = true;
    playFromDef(def, now);
}

void SoundPlayer::stop() {
    playing = false;
    repeating = false;
    lastPumpMs = 0;
    voice.stop();
}

void SoundPlayer::service(uint32_t now) {
    if (!playing) {
        if (repeating && (int32_t)(now - repeatAtMs) >= 0) {
            playFromDef(repeatDef, now);
        }
        return;
    }
    // Prime two chunks (46.4 ms) on a new sound; on subsequent passes, catch up
    // when display flushes or I2C work delayed service past one 23.2 ms chunk
    // so the 4x256 low-rate I2S DMA ring never starves.
    uint8_t chunks = 1;
    if (voice.pos == 0) {
        chunks = 2;
    } else if (lastPumpMs != 0 && (int32_t)(now - lastPumpMs) >= 23) {
        const uint32_t behind = (uint32_t)(now - lastPumpMs) / 23u;
        chunks = behind >= 2u ? 3 : 2;
    }
    for (uint8_t chunk = 0; chunk < chunks; ++chunk) {
        const int previousPosition = voice.pos;
        const bool more = voice.pump();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
        if (voice.pos > previousPosition) renderedFrames += voice.pos - previousPosition;
        if (!more && voice.pos >= (int)(voice.def.duration * 22050.f)) ++completedCount;
#else
        (void)previousPosition;
#endif
        if (more) {
            lastPumpMs = now ? now : 1u;
            sfx::notePlaybackActivity(millis() + 8000u);
            continue;
        }
        playing = false;
        lastPumpMs = 0;
        if (repeating) repeatAtMs = now + repeatGapMs;
        return;
    }
}

} // namespace sfx
