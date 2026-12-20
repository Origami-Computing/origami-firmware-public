#include "services/media_volume.h"
#include "core/store.h"

#include <Arduino.h>
#include <math.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "hal/hal_audio.h"

namespace services {
namespace audio {
namespace media_volume {

namespace {
constexpr char kPrefsNs[] = "mp3vol2";
constexpr char kLegacySfxNs[] = "sfxvol";
constexpr char kVolumeKey[] = "ui";
constexpr char kMasterVersionKey[] = "master_v";
constexpr uint8_t kMasterVersion = 1;
constexpr char kSpeakerMinKey[] = "sp_min_bp";
constexpr char kSpeakerMaxKey[] = "sp_max_bp";
constexpr char kSpeakerStepsKey[] = "sp_steps";
constexpr char kHeadphoneMinKey[] = "hp_min_bp";
constexpr char kHeadphoneMaxKey[] = "hp_max_bp";
constexpr char kHeadphoneStepsKey[] = "hp_steps";

struct State {
    VolumeProfile speaker{100, kSpeakerMaxGainBasisPoints, 16};
    VolumeProfile headphone{100, 3000, 16};
    int volume = 80;
    int overrideGain = -1;
};
State s_state;
int s_savedVolume = 80;
bool s_masterMigrationPending = false;
std::atomic<unsigned> s_loadState{0}; // 0 uninitialized, 1 reading NVS, 2 published
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
struct StateGuard {
    StateGuard() { portENTER_CRITICAL(&s_mux); }
    ~StateGuard() { portEXIT_CRITICAL(&s_mux); }
};
State snapshot() {
    StateGuard guard;
    return s_state;
}

int clampVolume(int value) {
    if (value < 0) return 0;
    if (value > 100) return 100;
    return value;
}

uint16_t clampBasisPoints(int value, uint16_t fallback) {
    if (value < 0) return fallback;
    if (value > 10000) return 10000;
    return (uint16_t)value;
}

uint8_t clampSteps(int value, uint8_t fallback) {
    if (value < 1) return fallback;
    if (value > 100) return 100;
    return (uint8_t)value;
}

VolumeProfile normalizeProfile(VolumeProfile profile, uint16_t ceiling = 10000) {
    if (profile.maxGainBasisPoints > ceiling) profile.maxGainBasisPoints = ceiling;
    if (profile.maxGainBasisPoints > 0 && profile.minGainBasisPoints == 0) {
        profile.minGainBasisPoints = 1;
    }
    if (profile.minGainBasisPoints > profile.maxGainBasisPoints) {
        profile.minGainBasisPoints = profile.maxGainBasisPoints;
    }
    if (profile.steps < 1) profile.steps = 1;
    if (profile.steps > 100) profile.steps = 100;
    return profile;
}

int applyProfile(int uiVolume, VolumeProfile profile) {
    if (uiVolume <= 0 || profile.maxGainBasisPoints == 0) return 0;
    uiVolume = clampVolume(uiVolume);
    profile = normalizeProfile(profile);
    if (profile.steps <= 1) return profile.maxGainBasisPoints;

    const int stepIndex = ((uiVolume - 1) * (int)profile.steps) / 100;
    const float t = (float)stepIndex / (float)(profile.steps - 1);
    const float gain = (float)profile.minGainBasisPoints *
        powf((float)profile.maxGainBasisPoints /
                 (float)profile.minGainBasisPoints,
             t);
    int rounded = (int)(gain + 0.5f);
    if (rounded <= 0) rounded = 1;
    if (rounded > 10000) rounded = 10000;
    return rounded;
}
}  // namespace

void load() {
    if (s_loadState.load(std::memory_order_acquire) == 2) return;
    unsigned expected = 0;
    if (!s_loadState.compare_exchange_strong(expected, 1)) {
        while (s_loadState.load(std::memory_order_acquire) != 2)
            vTaskDelay(pdMS_TO_TICKS(1));
        return;
    }
    State loaded = snapshot();
    const bool hasMp3 = core::store::namespaceExists(kPrefsNs);
    bool migrated = false;
    bool hasMp3Ui = false;
    int mp3Ui = loaded.volume;

    auto readU8Present = [](const char* ns, const char* key, uint8_t* out) {
        const uint8_t a = core::store::getU8Ro(ns, key, 254);
        const uint8_t b = core::store::getU8Ro(ns, key, 255);
        if (a != b) return false;
        *out = a;
        return true;
    };

    if (hasMp3) {
        migrated = core::store::getU8Ro(kPrefsNs, kMasterVersionKey, 0) == kMasterVersion;
        uint8_t rawMp3 = 0;
        if (readU8Present(kPrefsNs, kVolumeKey, &rawMp3)) {
            hasMp3Ui = true;
            mp3Ui = clampVolume((int)rawMp3);
        }
        loaded.speaker.minGainBasisPoints = clampBasisPoints(
            core::store::getU16Ro(kPrefsNs, kSpeakerMinKey, loaded.speaker.minGainBasisPoints),
            loaded.speaker.minGainBasisPoints);
        loaded.speaker.maxGainBasisPoints = clampBasisPoints(
            core::store::getU16Ro(kPrefsNs, kSpeakerMaxKey, loaded.speaker.maxGainBasisPoints),
            loaded.speaker.maxGainBasisPoints);
        loaded.speaker.steps = clampSteps(
            core::store::getU8Ro(kPrefsNs, kSpeakerStepsKey, loaded.speaker.steps),
            loaded.speaker.steps);
        loaded.headphone.minGainBasisPoints = clampBasisPoints(
            core::store::getU16Ro(kPrefsNs, kHeadphoneMinKey, loaded.headphone.minGainBasisPoints),
            loaded.headphone.minGainBasisPoints);
        loaded.headphone.maxGainBasisPoints = clampBasisPoints(
            core::store::getU16Ro(kPrefsNs, kHeadphoneMaxKey, loaded.headphone.maxGainBasisPoints),
            loaded.headphone.maxGainBasisPoints);
        loaded.headphone.steps = clampSteps(
            core::store::getU8Ro(kPrefsNs, kHeadphoneStepsKey, loaded.headphone.steps),
            loaded.headphone.steps);
    }

    if (migrated) {
        loaded.volume = hasMp3Ui ? mp3Ui : 80;
    } else {
        const bool hasSfx = core::store::namespaceExists(kLegacySfxNs);
        bool hasSfxUi = false;
        int sfxUi = 100;
        if (hasSfx) {
            uint8_t rawSfx = 0;
            if (readU8Present(kLegacySfxNs, kVolumeKey, &rawSfx)) {
                hasSfxUi = true;
                sfxUi = clampVolume((int)rawSfx);
            }
        }
        if (hasMp3Ui && hasSfxUi) {
            loaded.volume = mp3Ui < sfxUi ? mp3Ui : sfxUi;
        } else if (hasMp3Ui) {
            loaded.volume = mp3Ui;
        } else if (hasSfxUi) {
            loaded.volume = sfxUi;
        } else {
            loaded.volume = 80;
        }
    }

    loaded.speaker = normalizeProfile(loaded.speaker, kSpeakerMaxGainBasisPoints);
    loaded.headphone = normalizeProfile(loaded.headphone);
    {
        StateGuard guard;
        s_state.speaker = loaded.speaker;
        s_state.headphone = loaded.headphone;
        s_state.volume = s_savedVolume = loaded.volume;
        s_masterMigrationPending = !migrated;
    }
    s_loadState.store(2, std::memory_order_release);
}

int volume() {
    load();
    return snapshot().volume;
}

void setVolume(int vol0to100) {
    load();
    {
        StateGuard guard;
        s_state.volume = clampVolume(vol0to100);
    }
#if defined(ARDUINO)
    hal::audio::syncSpeakerAttenuation();
#endif
}

void saveVolume() {
    load();
    int value;
    bool migrationPending;
    {
        StateGuard guard;
        value = s_state.volume;
        migrationPending = s_masterMigrationPending;
        if (value == s_savedVolume && !migrationPending) return;
    }

    if (!core::store::putU8(kPrefsNs, kVolumeKey, (uint8_t)value) ||
        !core::store::putU8(kPrefsNs, kMasterVersionKey, kMasterVersion) ||
        !core::store::putU8(kLegacySfxNs, kVolumeKey, (uint8_t)value)) {
        Serial.println("[media-vol] save failed: NVS write");
        return;
    }
    {
        StateGuard guard;
        s_savedVolume = value;
        s_masterMigrationPending = false;
    }
    Serial.printf("[media-vol] saved ui=%d\n", value);
}

VolumeProfile speakerProfile() {
    load();
    return snapshot().speaker;
}

VolumeProfile headphoneProfile() {
    load();
    return snapshot().headphone;
}

void setSpeakerProfile(VolumeProfile profile) {
    load();
    profile = normalizeProfile(profile, kSpeakerMaxGainBasisPoints);
    StateGuard guard;
    s_state.speaker = profile;
}

void setHeadphoneProfile(VolumeProfile profile) {
    load();
    profile = normalizeProfile(profile);
    StateGuard guard;
    s_state.headphone = profile;
}

void saveProfiles() {
    load();
    const State state = snapshot();
    if (!core::store::ensureNamespace(kPrefsNs)) {
        Serial.println("[media-vol] profile save failed: NVS open");
        return;
    }
    core::store::putU16(kPrefsNs, kSpeakerMinKey, state.speaker.minGainBasisPoints);
    core::store::putU16(kPrefsNs, kSpeakerMaxKey, state.speaker.maxGainBasisPoints);
    core::store::putU8(kPrefsNs, kSpeakerStepsKey, state.speaker.steps);
    core::store::putU16(kPrefsNs, kHeadphoneMinKey, state.headphone.minGainBasisPoints);
    core::store::putU16(kPrefsNs, kHeadphoneMaxKey, state.headphone.maxGainBasisPoints);
    core::store::putU8(kPrefsNs, kHeadphoneStepsKey, state.headphone.steps);
    Serial.println("[media-vol] profiles saved");
}

int scaledRouteVolumeBasisPoints(int vol0to100) {
    load();
    const State state = snapshot();
    const bool speaker = hal::audio::getEffectiveOutputRoute() != hal::audio::OutputRoute::HeadphonesOnly;
    int bp = applyProfile(vol0to100, speaker ? state.speaker : state.headphone);
    if (speaker && bp > kSpeakerMaxGainBasisPoints) bp = kSpeakerMaxGainBasisPoints;
    return bp;
}

int scaledVolumeBasisPoints() {
    load();
    const State state = snapshot();
    const bool speaker = hal::audio::getEffectiveOutputRoute() != hal::audio::OutputRoute::HeadphonesOnly;
    if (state.overrideGain >= 0) return speaker && state.overrideGain > kSpeakerMaxGainBasisPoints
        ? kSpeakerMaxGainBasisPoints : state.overrideGain;
    int bp = applyProfile(state.volume, speaker ? state.speaker : state.headphone);
    if (speaker && bp > kSpeakerMaxGainBasisPoints) bp = kSpeakerMaxGainBasisPoints;
    return bp;
}

void setGainOverrideBasisPoints(int gainBasisPoints) {
    if (gainBasisPoints < 0) gainBasisPoints = -1;
    if (gainBasisPoints > 10000) gainBasisPoints = 10000;
    {
        StateGuard guard;
        s_state.overrideGain = gainBasisPoints;
    }
#if defined(ARDUINO)
    hal::audio::syncSpeakerAttenuation();
#endif
}

int gainOverrideBasisPoints() {
    return snapshot().overrideGain;
}

}  // namespace media_volume
}  // namespace audio
}  // namespace services
