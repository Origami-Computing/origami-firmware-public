#pragma once
// Kami's location owner (flow 7b, user revision Dec 11): the only way Kami
// code gets a location. Kami asks the phone linked over Kami Link (BLE), so
// only a phone that is with Kami can answer. Used by the agent socket's
// location.request and meant for Lua's kami.location.get().
//
// Owns: one phone query at a time (concurrent asks share it), its 9.5 s
// timeout, and the answer. No task: the phone_link UI pass sends the event
// (nextOutgoing) and delivers the phone's answer (onPhoneResult); callers on
// any task poll take(). RAM only; coordinates are never logged or stored.
#include <stddef.h>
#include <stdint.h>

namespace services { namespace kami_location {

enum class Precision : uint8_t { Area, Exact };

struct Fix {
    bool     known = false;
    char     reason[24] = "";      // when !known: phone_not_connected, timeout, denied, ...
    double   lat = 0, lon = 0;
    float    accuracy = 0;         // metres
    bool     precise = false;      // false: iOS Precise Location off (reduced fix)
    bool     exact = false;        // the phone answered at exact precision
    uint64_t atMs = 0;             // fix time, unix ms (0 unknown)
};

constexpr uint32_t kTimeoutMs = 9500;    // the server gives up at 10 s

// Any task. Starts a phone query, or joins the running one (an exact ask
// upgrades a pending area query that has not been sent yet). With no phone
// linked the answer is ready at once: known=false, "phone_not_connected".
// Returns a ticket (never 0).
uint32_t request(Precision precision, const char* purpose);
// Any task. True once the ticket's answer is ready (copied to out; the ticket
// is then spent). A ticket older than the last two queries reads "timeout".
bool take(uint32_t ticket, Fix& out);

// phone_link (UI task) wiring.
void setPhoneConnected(bool connected);
// Fills the ev:location.get JSON to send now; false when nothing is due.
bool nextOutgoing(char* json, size_t capacity);
// The phone's location.result for query `id`; false for an unknown/late id.
bool onPhoneResult(uint32_t id, const Fix& fix);

#ifdef KAMI_HOST_TEST
void resetForTest();
void setClockForTest(uint32_t (*nowMs)());
#endif

}}
