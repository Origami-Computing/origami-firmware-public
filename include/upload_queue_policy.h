#pragma once

#include <stddef.h>
#include <stdint.h>

namespace upload_queue_policy {

static constexpr uint8_t kAttemptsPerTurn = 4;
static constexpr uint8_t kMaxLifetimeAttempts = 20;
static constexpr uint8_t kMaxSessionRetries = 4;
static constexpr uint8_t kMaxGeneration = 3;
// Connection or server failures in a row before the next item gets a turn.
static constexpr uint8_t kTransientsPerTurn = 4;

enum class ErrorClass : uint8_t {
    None = 0,
    ExternalTransient,
    Progress,
    SessionRetry,
    PermanentItemFailure,
    SignInRequired,  // Kami refused the account: pause everything, blame no item
};

inline const char* errorClassName(ErrorClass errorClass) {
    switch (errorClass) {
        case ErrorClass::None:                 return "none";
        case ErrorClass::ExternalTransient:    return "external_transient";
        case ErrorClass::Progress:             return "progress";
        case ErrorClass::SessionRetry:         return "session_retry";
        case ErrorClass::PermanentItemFailure: return "permanent_item";
        case ErrorClass::SignInRequired:       return "sign_in";
    }
    return "none";
}

enum class OutcomeKind : uint8_t {
    HttpResponse = 0,
    RetryableFailure,
    PermanentItemFailure,
    GlobalDeferral,
    Aborted,
    Progress,
    Withdrawn,
    SessionRetry,
    LocalFailure,  // receipt, media file or video record unreadable/unwritable
    SignInRequired,
};

struct AttributionInput {
    OutcomeKind kind;
    int httpCode;
    bool isVideo;
    bool madeProgress;
    bool itemErrorHint;
};

constexpr ErrorClass classifyHttpError(int httpCode, bool isVideo) {
    return (httpCode < 200 || (httpCode >= 300 && httpCode < 400) ||
            httpCode == 408 || httpCode == 429 || httpCode >= 500)
             ? ErrorClass::ExternalTransient
         : (httpCode == 401 || httpCode == 403) ? ErrorClass::SignInRequired
         : (isVideo && (httpCode == 404 || httpCode == 410)) ? ErrorClass::SessionRetry
         : (httpCode >= 400 && httpCode < 500) ? ErrorClass::PermanentItemFailure
         : ErrorClass::None;
}

constexpr ErrorClass classifyOutcome(const AttributionInput& in) {
    return in.kind == OutcomeKind::Aborted ? ErrorClass::None
         : in.kind == OutcomeKind::Withdrawn ? ErrorClass::None
         : in.kind == OutcomeKind::Progress ? ErrorClass::Progress
         : in.kind == OutcomeKind::PermanentItemFailure ? ErrorClass::PermanentItemFailure
         : in.kind == OutcomeKind::GlobalDeferral ? ErrorClass::ExternalTransient
         : in.kind == OutcomeKind::SessionRetry ? ErrorClass::SessionRetry
         : in.kind == OutcomeKind::SignInRequired ? ErrorClass::SignInRequired
         : in.kind == OutcomeKind::LocalFailure ? ErrorClass::PermanentItemFailure
         : (in.kind == OutcomeKind::HttpResponse && in.httpCode >= 200 && in.httpCode < 300)
               ? ErrorClass::None
         : (in.kind == OutcomeKind::HttpResponse)
               ? classifyHttpError(in.httpCode, in.isVideo)
         : in.itemErrorHint ? ErrorClass::PermanentItemFailure
         : (in.httpCode >= 200 && in.httpCode < 300) ? ErrorClass::PermanentItemFailure
         : classifyHttpError(in.httpCode, in.isVideo);
}

// Short bounded network backoff for external/environmental failures (Wi-Fi
// drop, DNS/TCP/TLS error, 408/429/5xx). Never triggers 5-60 min item cooldowns.
constexpr uint32_t externalTransientDelayMs(uint8_t consecutiveFailures, int httpCode = 0) {
    return httpCode == 429
         ? (consecutiveFailures >= 3 ? 30000u : ((5000u << consecutiveFailures) > 30000u ? 30000u : (5000u << consecutiveFailures)))
         : (consecutiveFailures >= 4 ? 30000u : ((2000u << consecutiveFailures) > 30000u ? 30000u : (2000u << consecutiveFailures)));
}

// Kami allows each account a few unfinished videos (4 in Dec 2026). When it
// refuses to open another, only new videos wait: 1, 2, 4, 8, then 15 minutes.
constexpr uint32_t videoStartDelayMs(uint8_t refusalsInARow) {
    return refusalsInARow >= 4 ? 15u * 60u * 1000u : (60u * 1000u) << refusalsInARow;
}

// Whole-queue pause while Kami refuses the account. The first is short: an expired
// device token is replaced within seconds. New credentials end it at once.
constexpr uint32_t signInDelayMs(uint8_t refusalsInARow) {
    return refusalsInARow == 0 ? 15000u : refusalsInARow == 1 ? 60000u : 300000u;
}

// Short delays keep one item's four-attempt turn together without hammering
// the backend. The caller may add up to 10 percent positive jitter.
constexpr uint32_t retryDelayMs(uint8_t attemptsThisTurn) {
    return attemptsThisTurn <= 1 ? 1000u
         : attemptsThisTurn == 2 ? 2000u
         : 4000u;
}

// Called only after a complete four-attempt turn. completedTurns is derived
// from the persisted lifetime attempt count.
constexpr uint32_t turnCooldownMs(uint8_t completedTurns) {
    return completedTurns <= 1 ? 5u * 60u * 1000u
         : completedTurns == 2 ? 15u * 60u * 1000u
         : completedTurns == 3 ? 60u * 60u * 1000u
                               : 6u * 60u * 60u * 1000u;
}

// Worker start after admission found internal RAM short (not a busy slot).
// Waiting rarely defragments the heap, so space retries out: 2, 4, 8, 16, 32,
// then 60 s. priorDeferrals counts consecutive low-memory deferrals; the
// caller resets it after any admission.
static constexpr uint8_t kLowMemoryDeferralSteps = 5;
constexpr uint32_t lowMemoryAdmissionDelayMs(uint8_t priorDeferrals) {
    return priorDeferrals >= kLowMemoryDeferralSteps ? 60000u : (2000u << priorDeferrals);
}

constexpr bool turnExhausted(uint8_t attemptsThisTurn) {
    return attemptsThisTurn >= kAttemptsPerTurn;
}

constexpr bool lifetimeExhausted(uint8_t attempts) {
    return attempts >= kMaxLifetimeAttempts;
}

inline bool deadlinePending(uint32_t now, uint32_t deadline) {
    return deadline != 0 && static_cast<int32_t>(now - deadline) < 0;
}

// Videos go up in pieces, and Kami keeps each started video open until its last
// piece arrives. Only one video is worked on at a time:
// - a video with an open upload goes before anything else, in queue order;
// - a video that is not open yet waits while any video is open, or while Kami
//   refused to open one (videoStartsBlocked);
// - after each piece (quickTurnDue), one waiting photo or recording goes first.
struct TurnState {
    bool quickTurnDue = false;
    bool videoStartsBlocked = false;
};

// Item must expose status, attemptsThisTurn, and nextEligibleAt fields. isVideo(i)
// and isOpen(i) describe items[i]. `held(item)` excludes items a published policy
// holds back (for example videos waiting for a charger); a held item never pins
// the current turn. Keeping this primitive hardware-independent lets the
// on-device unit test exercise the same selection code used by UploadQueue.
template <typename Item, typename Status, typename IsVideo, typename IsOpen, typename Held>
int findRunnableIndex(const Item* items, int count, uint32_t now, Status pendingStatus,
                      IsVideo isVideo, IsOpen isOpen, TurnState turn, Held held) {
    bool anyOpen = false;
    for (int i = 0; i < count; i++)
        if (items[i].status == pendingStatus && isVideo(i) && isOpen(i)) anyOpen = true;
    const auto allowed = [&](int i) {
        return !held(items[i]) && (!isVideo(i) || isOpen(i) || (!anyOpen && !turn.videoStartsBlocked));
    };
    const auto runnable = [&](int i) {
        return items[i].status == pendingStatus && allowed(i) &&
               !deadlinePending(now, items[i].nextEligibleAt);
    };
    // An item part-way through its four-attempt turn keeps it.
    for (int i = 0; i < count; i++) {
        const Item& item = items[i];
        if (item.status != pendingStatus || item.attemptsThisTurn == 0 || !allowed(i)) continue;
        return deadlinePending(now, item.nextEligibleAt) ? -1 : i;
    }
    if (turn.quickTurnDue)
        for (int i = 0; i < count; i++) if (!isVideo(i) && runnable(i)) return i;
    for (int i = 0; i < count; i++) if (isVideo(i) && isOpen(i) && runnable(i)) return i;
    for (int i = 0; i < count; i++) if (runnable(i)) return i;
    return -1;
}

template <typename Item, typename Status, typename IsVideo, typename IsOpen>
int findRunnableIndex(const Item* items, int count, uint32_t now, Status pendingStatus,
                      IsVideo isVideo, IsOpen isOpen, TurnState turn) {
    return findRunnableIndex(items, count, now, pendingStatus, isVideo, isOpen, turn,
                             [](const Item&) { return false; });
}

// Without videos: the item part-way through its turn, else the first ready one.
template <typename Item, typename Status, typename Held>
int findRunnableIndex(const Item* items, int count, uint32_t now,
                      Status pendingStatus, Held held) {
    return findRunnableIndex(items, count, now, pendingStatus,
                             [](int) { return false; }, [](int) { return false; }, TurnState{}, held);
}

template <typename Item, typename Status>
int findRunnableIndex(const Item* items, int count, uint32_t now,
                      Status pendingStatus) {
    return findRunnableIndex(items, count, now, pendingStatus, [](const Item&) { return false; });
}

template <typename Item>
void rotateToBack(Item* items, int count, int index) {
    if (!items || index < 0 || index >= count - 1) return;
    const Item moved = items[index];
    for (int i = index; i < count - 1; i++) {
        items[i] = items[i + 1];
    }
    items[count - 1] = moved;
}

static_assert(retryDelayMs(1) == 1000u, "first retry delay");
static_assert(retryDelayMs(2) == 2000u, "second retry delay");
static_assert(retryDelayMs(3) == 4000u, "third retry delay");
static_assert(turnCooldownMs(1) == 300000u, "first turn cooldown");
static_assert(turnCooldownMs(2) == 900000u, "second turn cooldown");
static_assert(turnCooldownMs(3) == 3600000u, "third turn cooldown");
static_assert(turnCooldownMs(4) == 21600000u, "fourth turn cooldown");
static_assert(classifyHttpError(0, true) == ErrorClass::ExternalTransient, "0 is external transient");
static_assert(classifyHttpError(-1, false) == ErrorClass::ExternalTransient, "-1 is external transient");
static_assert(classifyHttpError(100, false) == ErrorClass::ExternalTransient, "100 is external transient");
static_assert(classifyHttpError(302, false) == ErrorClass::ExternalTransient, "photo 302 is external transient");
static_assert(classifyHttpError(302, true) == ErrorClass::ExternalTransient, "video 302 is external transient");
static_assert(classifyHttpError(408, false) == ErrorClass::ExternalTransient, "408 is external transient");
static_assert(classifyHttpError(429, true) == ErrorClass::ExternalTransient, "429 is external transient");
static_assert(classifyHttpError(503, true) == ErrorClass::ExternalTransient, "503 is external transient");
static_assert(classifyHttpError(401, true) == ErrorClass::SignInRequired, "401 pauses the queue");
static_assert(classifyHttpError(403, false) == ErrorClass::SignInRequired, "403 pauses the queue");
static_assert(classifyHttpError(404, true) == ErrorClass::SessionRetry, "video 404 is session retry");
static_assert(classifyHttpError(410, true) == ErrorClass::SessionRetry, "video 410 is session retry");
static_assert(classifyHttpError(404, false) == ErrorClass::PermanentItemFailure, "photo 404 is permanent item failure");
static_assert(classifyHttpError(400, true) == ErrorClass::PermanentItemFailure, "400 is permanent item failure");
static_assert(classifyHttpError(413, true) == ErrorClass::PermanentItemFailure, "413 is permanent item failure");
static_assert(externalTransientDelayMs(0) == 2000u, "initial transient delay");
static_assert(externalTransientDelayMs(4) == 30000u, "capped transient delay");
static_assert(externalTransientDelayMs(0, 429) == 5000u, "initial 429 delay");
static_assert(videoStartDelayMs(0) == 60000u && videoStartDelayMs(3) == 480000u &&
              videoStartDelayMs(4) == 900000u && videoStartDelayMs(9) == 900000u, "video start delays");

}  // namespace upload_queue_policy
