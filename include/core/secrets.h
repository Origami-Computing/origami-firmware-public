#pragma once

#include <stddef.h>
#include <stdint.h>

// Runtime-mutable configuration backed by NVS (Preferences namespace "secrets").
//
// What's in here:
//   - WiFi STA credentials (ssid + password)
//   - Backend base URL
//   - Backend API key / auth token
//
// Why a layer exists at all (instead of #define'd macros):
//   - Web UI can change them at runtime and have the change survive a reboot.
//   - Compile-time defaults from `include/core/menu_config.h` still work as the
//     first-boot fallback, so the device boots and connects without any
//     provisioning step.
//   - Single, clearly-named NVS namespace ("secrets") makes it possible to wipe
//     or back up provisioning state in one shot from the settings menu.
//
// Threading: init() runs before consumers start. Backend strings are available
// only as owned snapshots; setters cannot mutate a caller's connection inputs.
// Borrowed Wi-Fi getters remain legacy APIs: copying their result does not
// synchronize with a concurrent setter. NVS writes are not transactional.

namespace core {
namespace secrets {

/** Read every field from NVS, falling back to the WIFI_SSID / WIFI_PASS /
 *  BACKEND_URL / AUTH_TOKEN macros from `core/menu_config.h` when a key is
 *  empty or missing, except an explicitly stored empty API key remains signed out.
 * Call before consumers start, including on reinitialization. */
void init();

/** Convenience: remove every stored field. The next
 *  boot will fall back to the compile-time macros. Returns false on NVS error. */
bool factoryReset();

// ---- WiFi STA -------------------------------------------------------------

/** Maximum number of STA credentials we keep in NVS at once. Sized to match
 *  what `WiFiMulti` will iterate at boot — small enough that scanning all of
 *  them every reconnect costs <100 ms of RAM compares, big enough to cover
 *  "home + office + cafe + phone hotspot" the way a phone does. */
constexpr int kMaxWifiNetworks = 4;

/** Number of populated STA credentials (0..kMaxWifiNetworks). */
int wifiNetworkCount();

/** SSID at slot `i`. Returns "" if `i` is out of range or the slot is empty. */
const char* wifiNetworkSSID(int i);

/** Password at slot `i`. Returns "" if `i` is out of range or the slot is empty. */
const char* wifiNetworkPassword(int i);

/** Append (or update if SSID matches an existing slot) a STA network. Returns
 *  false if every slot is full (and the SSID is new) or NVS write fails. The
 *  HAL is NOT touched — call `hal::wifi::addSTACredential()` + `connect()` to
 *  apply to the live radio. */
bool addWifiNetwork(const char* ssid, const char* password);

/** Remove the network at slot `i` and shift the remaining ones down so there
 *  are no gaps. Returns false on NVS error or out-of-range index. */
bool removeWifiNetwork(int i);

/** Move `ssid` to slot 0 (primary) while keeping other networks in stable
 *  relative order. Call after the user picks a network in the portal so the
 *  next `connect()` tries it first. Returns false if `ssid` is not saved. */
bool promoteWifiNetworkToFront(const char* ssid);

/** SSID of the last STA association we persisted (NVS). Empty if unknown. */
const char* lastConnectedWifi();

/** Remember which SSID last reached full association (for next `connect()`).
 *  Pass "" to clear. */
bool setLastConnectedWifi(const char* ssid);

// --- Legacy single-credential accessors (slot 0 wrappers) -------------------

/** Slot-0 SSID, kept for backward compatibility. Empty string if no creds. */
const char* wifiSSID();

/** Slot-0 password, kept for backward compatibility. */
const char* wifiPassword();

/** Equivalent to `addWifiNetwork(ssid, password)` — kept for older callers
 *  (web UI / boot code) that only had a single credential to think about. */
bool setWifi(const char* ssid, const char* password);

// ---- Backend ---------------------------------------------------------------

// Owned connection inputs, copied together under the cache lock. No allocation,
// storage access or network work; valid after later setters run. Separate setters
// remain separate publications. Token/Wi-Fi state is outside this snapshot.
struct BackendConfig { char url[192]; char apiKey[192]; };
BackendConfig backendConfig();

// Immutable inputs for a backend request. Acquired after any active backend
// setter completes. Network I/O holds no configuration lock. Revision also
// changes when a token changes, so old responses cannot overwrite newer auth.
struct BackendRequest { BackendConfig backend; char token[192]; uint32_t revision; };
BackendRequest backendRequest();
// False if superseded or persistence fails. Comparison, persistence and cache
// publication serialize with backend setters; no spinlock is held across NVS.
bool setDeviceTokenFor(const BackendRequest& request, const char* token);
bool hasDeviceToken();
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
// Development builds: route backendConfig()/backendRequest() to a RAM-only
// backend (url + account key); the device token it issues stays in RAM too.
// Nothing is written to NVS and a reset restores the stored configuration.
// url == nullptr clears it. Bumps the backend and API-key revisions so
// workers reconnect. Any task; never logs the key.
bool setDevBackendOverride(const char* url, const char* apiKey);
bool devBackendOverrideActive();
#endif
// True while a development backend override is active; always false in builds
// without one. Owners that would write the test account's data into the
// user's device (uploads, widget sync) hold while it is true. Any task.
inline bool testBackendOverrideOn() {
#if defined(ORIGAMI_DEV_SERIAL_INPUT) && !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)
  return devBackendOverrideActive();
#else
  return false;
#endif
}

/** Set the active backend URL; persist it only when development mode is enabled.
 * In production mode a reboot restores the compile-time production origin.
 * Production images reject every URL except the canonical production origin
 * before touching credentials or storage.
 * Returns false on policy rejection or NVS error. */
bool setBackendUrl(const char* url);

/** RAM revision incremented after a successful changed API-key setter.
 * Consumers compare for inequality; it wraps and is not persisted. Initial
 * loading/factory reset retain their existing separate lifecycle semantics. */
uint32_t apiKeyRevision();

/** Persist a new API key. Returns false on NVS error. */
bool setApiKey(const char* key);
// Video hotspot WPA2 password, stable per pairing so iOS asks to join only
// once. NVS only; never logged. Owner of generation/rotation policy:
// services::video_hotspot. Cleared by an account change (setApiKey/signOut
// with a different key) and by factoryReset(). bondSet: fingerprint of the
// bonded peer set it was created for (hal::ble::bondSetFingerprint); empty if
// unknown or stored by an older firmware. A different set rotates it.
bool hotspotPassword(char* out, size_t cap, char (&bondSet)[17]);
bool setHotspotPassword(const char* password, const char* bondSet);
bool clearHotspotPassword();

// Provisioning never replaces an existing account (including token-only state).
// Serialized with backend setters. A different existing account is preserved;
// optional accepted reports false in that case. Same-key retries preserve tokens.
bool linkAccountIfUnlinked(const char* key, const char* token = nullptr, bool* accepted = nullptr);
// Persist explicit signed-out state, invalidate stale registration responses and
// clear both credentials. Caller must stop authenticated network work first.
bool signOut();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
// Bench only. Suspend parks the API key in NVS (never printed) and then signs
// out exactly as signOut() does; resume restores that same key into a
// signed-out device (never over another account) and drops the parked copy.
// Lets sign-out/sign-in be exercised live without anyone handling the key.
bool suspendAccountForDevelopment();
bool resumeAccountForDevelopment();
#endif

// ---- Per-device telemetry token --------------------------------------------

// Token bytes are available only through backendRequest(), never a borrowed
// pointer. Use hasDeviceToken() for readiness observations (not authorization).

/** Explicit provisioning write. Empty clears registration; there is no token
 * macro fallback. Network responses must use setDeviceTokenFor instead.
 * Returns false on NVS error. Backend APIs require init before first use. */
bool setDeviceToken(const char* token);

// ---- Server selection ------------------------------------------------------
enum class ServerMode : uint8_t { Prod, Staging, Dev };
ServerMode serverMode();
const char* serverModeName(ServerMode mode);
// Staging-capable builds permit Prod/Staging/Dev; production-locked builds
// permit only Prod. Custom builds without allowStagingServer retain Prod/Dev.
// Persists selection, clears both api_key and dev_token before a changed
// destination to prevent cross-environment credential leakage, and publishes a
// new request revision.
bool setServerMode(ServerMode mode);
// Legacy tooling: false selects the build's default hosted destination.
bool isDevMode();
bool setDevMode(bool dev);

// Active environment endpoints. Production-locked builds fold these to
// compile-time Production constants so Staging URLs are never reachable.
bool isStagingServerActive();
const char* onboardingWebUrl();
const char* onboardingHostLabel();
const char* phoneSetupUrl();
const char* appStoreUrl();

}  // namespace secrets
}  // namespace core
