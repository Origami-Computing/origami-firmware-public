#include "services/kami_location.h"

#include <stdio.h>
#include <string.h>

#ifdef KAMI_HOST_TEST
#include <mutex>
static std::mutex s_lockImpl;
#define LOC_LOCK() std::lock_guard<std::mutex> guard_(s_lockImpl)
static uint32_t (*s_now)() = nullptr;
static uint32_t nowMs() { return s_now ? s_now() : 0u; }
#else
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
struct LocLock { LocLock() { portENTER_CRITICAL(&s_mux); } ~LocLock() { portEXIT_CRITICAL(&s_mux); } };
#define LOC_LOCK() LocLock guard_
static uint32_t nowMs() { return millis(); }
#endif

namespace services { namespace kami_location {
namespace {
enum class State : uint8_t { Idle, Due, Sent };
struct Query {
    uint32_t id = 0;
    State state = State::Idle;
    bool exact = false;
    char purpose[121] = "";
    uint32_t startedMs = 0;
};
struct Done { uint32_t id = 0; Fix fix; };

Query s_query;            // the one running query
Done s_done[2];           // last two answers, by query id
uint32_t s_nextId = 1;
bool s_phone = false;

void finishLocked(const Fix& fix) {
    Done& slot = s_done[s_query.id & 1u];
    slot.id = s_query.id;
    slot.fix = fix;
    s_query.state = State::Idle;
}
Fix unknown(const char* reason) {
    Fix f; f.known = false;
    snprintf(f.reason, sizeof(f.reason), "%s", reason);
    return f;
}
void expireLocked(uint32_t now) {
    if (s_query.state != State::Idle && uint32_t(now - s_query.startedMs) > kTimeoutMs) finishLocked(unknown("timeout"));
}
}  // namespace

uint32_t request(Precision precision, const char* purpose) {
    LOC_LOCK();
    const uint32_t now = nowMs();
    expireLocked(now);
    if (s_query.state != State::Idle) {
        if (precision == Precision::Exact && s_query.state == State::Due) s_query.exact = true;
        return s_query.id;
    }
    s_query = Query{};
    s_query.id = s_nextId++;
    if (!s_nextId) s_nextId = 1;
    s_query.exact = precision == Precision::Exact;
    snprintf(s_query.purpose, sizeof(s_query.purpose), "%s", purpose ? purpose : "");
    s_query.startedMs = now;
    s_query.state = State::Due;
    if (!s_phone) finishLocked(unknown("phone_not_connected"));
    return s_query.id;
}

bool take(uint32_t ticket, Fix& out) {
    LOC_LOCK();
    expireLocked(nowMs());
    for (Done& d : s_done) {
        if (d.id && d.id == ticket) { out = d.fix; d.id = 0; return true; }
    }
    if (ticket == s_query.id && s_query.state != State::Idle) return false;
    out = unknown("timeout");   // spent or too old
    return true;
}

void setPhoneConnected(bool connected) {
    LOC_LOCK();
    s_phone = connected;
    if (!connected && s_query.state != State::Idle) finishLocked(unknown("phone_not_connected"));
}

bool nextOutgoing(char* json, size_t capacity) {
    LOC_LOCK();
    expireLocked(nowMs());
    if (s_query.state != State::Due || !json || !capacity) return false;
    // purpose comes from the server: keep it to plain printable text in JSON.
    char purpose[121]; size_t n = 0;
    for (const char* p = s_query.purpose; *p && n + 1 < sizeof(purpose); ++p)
        if (*p >= 0x20 && *p != '"' && *p != '\\') purpose[n++] = *p;
    purpose[n] = 0;
    const int w = snprintf(json, capacity, "{\"ev\":\"location.get\",\"id\":%lu,\"precision\":\"%s\",\"purpose\":\"%s\"}",
                           (unsigned long)s_query.id, s_query.exact ? "exact" : "area", purpose);
    if (w <= 0 || size_t(w) >= capacity) return false;
    s_query.state = State::Sent;
    return true;
}

bool onPhoneResult(uint32_t id, const Fix& fix) {
    LOC_LOCK();
    expireLocked(nowMs());
    if (!id || id != s_query.id || s_query.state != State::Sent) return false;
    finishLocked(fix);
    return true;
}

#ifdef KAMI_HOST_TEST
void resetForTest() { LOC_LOCK(); s_query = Query{}; s_done[0] = Done{}; s_done[1] = Done{}; s_nextId = 1; s_phone = false; }
void setClockForTest(uint32_t (*fn)()) { s_now = fn; }
#endif

}}
