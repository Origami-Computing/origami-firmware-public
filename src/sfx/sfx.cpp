#include "sfx/sfx.h"

#include <Arduino.h>

#include "services/media_volume.h"
#include "sfx/audio_group.h"
#include "sfx/sfx_voice.h"
#include "sfx/sfx_typewriter.h"

namespace sfx {

void loadVolume() {
    services::audio::media_volume::load();
}

void saveVolume() {
    services::audio::media_volume::saveVolume();
}

int volume() {
    return services::audio::media_volume::volume();
}

void setVolume(int vol0to100) {
    services::audio::media_volume::setVolume(vol0to100);
}

int scaledVolumeBasisPoints() {
    return services::audio::media_volume::scaledRouteVolumeBasisPoints(volume());
}

void play(const SfxDef& def) {
    if (scaledVolumeBasisPoints() <= 0) return;
    if (!beginPlaybackSession()) return;
    if (scaledVolumeBasisPoints() <= 0) {
        notePlaybackActivity(millis() + 8000u);
        return;
    }

    SfxVoice voice;
    voice.start(def);
    while (voice.pump()) {
    }

    notePlaybackActivity(millis() + (uint32_t)(def.duration * 1000.f) + 8000u);
}

void onPlaybackRestored() {
    if (sfx::AudioGroup* active = sfx::activeAudioGroup()) {
        active->clear();
    }
    resetPlaybackSessionState();
    typewriterTeardown();
}

void service() {
    const uint32_t now = millis();

    if (sfx::AudioGroup* active = sfx::activeAudioGroup()) {
        active->service(now);
    }

    endPlaybackSessionIfIdle(now);
}

}  // namespace sfx
