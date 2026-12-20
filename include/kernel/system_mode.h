#pragma once

/**
 * @file system_mode.h
 * @brief Frozen kernel SystemMode contract and immutable mode snapshot.
 *
 * Pure kernel contract header: zero presentation, service, or HAL imports.
 * Safe to include from core, services, kernel actors, apps, and host C++ tests.
 */

#include <cstdint>
#include <type_traits>

namespace kernel {

/**
 * Top-level operational mode of the device, owned by the UI/coordinator actor
 * and published via an atomic snapshot for O(1) lock-free reads by all actors.
 */
enum class SystemMode : uint8_t {
    Boot = 0,
    Onboarding,
    Home,
    AppActive,
    VoicePtt,
    CameraActive,
    AudioPlayback,
    Ota,
    Sleep,
    Shipping
};

static constexpr uint8_t kSystemModeCount = 10;

namespace mode_flags {
static constexpr uint8_t kNone           = 0u;
static constexpr uint8_t kCoverActive    = 1u << 0;  // System overlay / alert covers active app
static constexpr uint8_t kHandsFree      = 1u << 1;  // Continuous agent voice session active
static constexpr uint8_t kRecordingVideo = 1u << 2;  // Camera recording with audio RX active
static constexpr uint8_t kUsbPower       = 1u << 3;  // External USB / adapter power present
static constexpr uint8_t kLowBattery     = 1u << 4;  // Low-battery deferral policy active
}  // namespace mode_flags

/**
 * Trivially copyable snapshot published whenever SystemMode or mode flags
 * change. Consumers compare `seq` to detect transitions without locking.
 */
struct ModeSnapshot {
    SystemMode mode        = SystemMode::Boot;
    uint8_t    flags       = mode_flags::kNone;
    uint16_t   activeAppId = 0;
    uint32_t   sinceMs     = 0;
    uint32_t   seq         = 0;
};

static_assert(std::is_trivially_copyable<ModeSnapshot>::value,
              "kernel::ModeSnapshot must be trivially copyable");

/** Stable human-readable name for logs and diagnostics. */
constexpr const char* modeName(SystemMode mode) {
    return mode == SystemMode::Boot          ? "Boot"
         : mode == SystemMode::Onboarding    ? "Onboarding"
         : mode == SystemMode::Home          ? "Home"
         : mode == SystemMode::AppActive     ? "AppActive"
         : mode == SystemMode::VoicePtt      ? "VoicePtt"
         : mode == SystemMode::CameraActive  ? "CameraActive"
         : mode == SystemMode::AudioPlayback ? "AudioPlayback"
         : mode == SystemMode::Ota           ? "Ota"
         : mode == SystemMode::Sleep         ? "Sleep"
         : mode == SystemMode::Shipping      ? "Shipping"
                                             : "Unknown";
}

/**
 * True when background network work (periodic polling, queued uploads, widget
 * sync) is eligible to run, subject to runtime policy and memory admission.
 */
constexpr bool allowsBackgroundNet(SystemMode mode) {
    return mode == SystemMode::Home || mode == SystemMode::AppActive;
}

/**
 * True when camera capture / SCCB access is permitted by the active system mode.
 * Onboarding retains camera access for QR Wi-Fi provisioning and first photo.
 */
constexpr bool allowsCamera(SystemMode mode) {
    return mode == SystemMode::CameraActive || mode == SystemMode::Onboarding;
}

/**
 * True when speaker / I2S TX audio output (SFX, speech, music, boot chime) is
 * permitted by the active system mode.
 */
constexpr bool allowsAudioTx(SystemMode mode) {
    return mode == SystemMode::Boot || mode == SystemMode::Onboarding ||
           mode == SystemMode::Home || mode == SystemMode::AppActive ||
           mode == SystemMode::VoicePtt || mode == SystemMode::AudioPlayback;
}

}  // namespace kernel
