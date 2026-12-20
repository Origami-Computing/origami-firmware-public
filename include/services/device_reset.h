#pragma once
// Factory reset of account and pairing state (F-D). This module owns the
// order and the list of owners, so callers no longer need to know which
// stores hold account data: the account key, device token, Wi-Fi networks and
// hotspot password (core::secrets), the phone bonds (hal::ble), the upload
// queue journal with its receipts / owner mappings / pending turns
// (services::outbox) and the verified account mapping (video_upload_accounts
// NVS). Media files (photos, videos, recordings) are kept. No UI calls it
// yet (factory-reset flow not built).
// UI task, idle device; blocks on SD/NVS (about a second). The caller restarts
// afterwards: RAM copies of the queue are not reloaded in place.
namespace services { namespace device_reset {
struct Result { bool secrets = false, bonds = false, outbox = false, accounts = false;
                bool ok() const { return secrets && bonds && outbox && accounts; } };
Result factoryReset();
}}
