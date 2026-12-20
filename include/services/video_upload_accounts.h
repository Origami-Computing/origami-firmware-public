#pragma once
#include "core/secrets.h"
#include <stdint.h>

namespace services { namespace video_upload_accounts {
enum class Access { Unavailable, SameAccount, UnknownAccount, Review, Send, Keep };
struct Review {
    bool pending=false;
    uint32_t revision=0, epoch=0;
    char account[96]{};
};
// NetPoll only, after an authenticated /api/profile reply. Persists the verified
// credential -> origin/user identity and the current account-switch epoch.
// Rejects stale responses; no network, navigation, or upload-session mutations.
bool observe(const core::secrets::BackendRequest&,const char* userId,const char* name);
// UI task (phone_link), right after the phone that is connected handed Kami
// these credentials (account.link) in the same link session. `owner` is the
// account tag that phone stated in its hello (same formula as observe:
// backend URL + stable user ID). The phone already holds the key it gave Kami,
// so its tag is as trustworthy as the key; it lets uploads start without
// Kami's own Wi-Fi (D3 parks it while the phone carries Kami). /api/profile
// later confirms or replaces it. Writes the SD mapping and NVS; no network.
bool adoptLinkedOwner(const core::secrets::BackendRequest&,const char* owner);
// Any task, no network. Verified owner tag (64 hex: backend URL + stable user ID)
// for the current credentials; false until /api/profile has been observed for them.
bool currentOwner(char (&owner)[65]);
// Any task; reads one SD record. Owner tag previously verified for a credential
// fingerprint on this backend (survives key rotation); false if unknown.
bool ownerOfBinding(const char* binding,char (&owner)[65]);
// Any task, no network. True once the signed-in credential's stable account is known:
// /api/profile observed this boot, or the key -> account record saved on SD earlier.
// Until then receipts naming other tags cannot be classified, so uploads and media
// discovery wait for it. Cached per credential/identity revision; while unknown the
// SD record is re-read at most every 5 s.
bool identityKnown();
// Migration only: the Send/Keep answer the previous video review stored for the
// current account (Undecided if none). Receipts replace that review.
enum class LegacyChoice : uint8_t { Undecided, Send, Keep };
LegacyChoice legacyChoice();
// UploadQ/index worker only. Reads identity metadata; no network. Unknown legacy
// bindings may be proved by an authenticated session Status before asking.
Access access(const core::secrets::BackendRequest&,const char* savedBinding);
// Only after the backend verified this exact legacy session's account/device and
// media identity under request. Never call following an error/missing session.
bool rememberVerifiedLegacy(const core::secrets::BackendRequest&,const char* savedBinding);
Access requestReview(const core::secrets::BackendRequest&);
// UI-task snapshot, no I/O; hides pending prompts as soon as credentials change.
Review review();
// Changes only when credentials/epoch/decision change; service task wakes held items.
uint32_t revision();
// UI action, bounded NVS write/readback. Stale prompts cannot authorize a new
// account. A durable Keep suppresses repeat prompts for this account-switch epoch.
bool decide(const Review&,bool send);
// Phone link hello only: one-way hashes so the phone can tell whether this Kami
// is on the phone's account. `key` is the credential binding of the current
// backend URL + account key (empty when no key is saved). `owner` is the
// verified account binding (backend URL + "user:<id>"), empty until it is known
// for these exact credentials: /api/profile, the linking phone
// (adoptLinkedOwner), or the SD record kept from either (the same sources as
// identityKnown). Reads at most one SD record. Never exposes the key or ID.
void phoneIdentity(char (&key)[65],char (&owner)[65]);
} }
