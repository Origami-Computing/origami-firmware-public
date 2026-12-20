#include "services/tls_trust.h"
#include "services/agent_transport.h"
#include "services/kami_location.h"
#include "services/background_network.h"
#include "services/net_actor.h"
#include "services/agent_reply_mailbox.h"
#include "services/agent_inbox.h"
#include "services/agent_delivery.h"
#include "core/conversation_buffer.h"
#include "core/memory.h"
#include "core/watchdog.h"
#include "services/agent_transport_config.h"
#include "services/agent_coordination.h"
#include "services/phone_link.h"
#include "services/net_poll.h"
#include "core/ima_adpcm.h"
#include "hal/hal_sd.h"
#include <time.h>
#include "hal/hal_ble.h"
#include <esp_random.h>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebSocketsClient.h>
#include <atomic>
#include <cstring>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/task.h>
#include "core/device_agent_text.h"
#include "core/board_time.h"
#include "core/device_id.h"
#include "core/secrets.h"
#include "core/release_policy.h"
#include "core/telemetry.h"
#include "hal/hal_tasks.h"
#include "hal/hal_wifi.h"
#include "services.h"
namespace services { namespace agent_transport {
// ─── Persistent WebSocket transport ──────────────────────────────────────────
//
// The Core 0 worker stays connected between turns. During Recording it reads
// the monotonically growing PCM buffer and sends only the new tail as binary
// frames. On release, startSend() sends `commit`; agent events return as JSON
// text frames on the same socket.

namespace {
using SendOutcome = Outcome;
using SendResult = Result;
std::atomic<const VoiceCallbacks*> s_callbacks{nullptr};
int16_t* pcm() { const auto* c=s_callbacks.load(); return c ? c->pcm() : nullptr; }
uint32_t capacity() { const auto* c=s_callbacks.load(); return c ? c->capacity() : 0; }
ReplyMailbox s_replies;
bool s_uiCancelled=false, s_uiRejected=false;
uint8_t s_uiCancelTag=0;
static bool s_replyReceived=false;
static std::atomic<bool> s_prepared{false};
static bool   s_sendDone   = false;
static bool   s_replyReady = false;
static std::atomic<bool> s_continuous{false};
static std::atomic<bool> s_startHeld{false};
static std::atomic<int> s_documentWindow{-1};
static std::atomic<bool> s_closeDocument{false};
static bool   s_sendCancel = false;
static uint8_t s_sendCancelNav = 0;
static SendResult      s_sendResult;
static WebSocketsClient s_socket;
void socketEvent(WStype_t type, uint8_t* payload, size_t length);

// ─── Kami Link relay socket ──────────────────────────────────────────────────
// The same device-agent protocol carried by the phone (phone_link agent relay).
// The phone holds the upstream WebSocket and its own account authentication;
// this presents it to the worker like WebSocketsClient: CONNECTED when the
// phone reports its socket open, TEXT per inbound message, DISCONNECTED when
// the relay or link session closes. Worker (net task) only.
class RelaySocket {
public:
    void begin() {
        m_active = true;
        m_connected = false;
        m_beginEpoch = services::phone_link::agentRelayEpoch();
        m_staleOpen = services::phone_link::agentRelayOpen();  // need a fresh upstream session
        m_askedAt = millis();
        services::phone_link::agentRelayRequest(true);
        Serial.println("[agent] relay connect requested");
    }
    // Like WebSocketsClient::disconnect(): ends this session; the next loop()
    // asks the phone for a fresh upstream socket.
    void disconnect() {
        if (!m_active) return;
        drain();
        m_staleOpen = true;
        m_beginEpoch = services::phone_link::agentRelayEpoch();
        m_askedAt = millis();
        if (m_connected) {
            m_connected = false;
            services::phone_link::agentRelayRequest(false);
            socketEvent(WStype_DISCONNECTED, (uint8_t*)"relay closed", 12);
        }
    }
    // Stop using the relay (transport switched to Wi-Fi).
    void end() { disconnect(); m_active = false; }
    void loop() {
        if (!m_active) return;
        const bool open = services::phone_link::agentRelayOpen();
        const uint32_t epoch = services::phone_link::agentRelayEpoch();
        if (m_connected && (!open || epoch != m_epoch)) {
            m_connected = false;
            drain();
            socketEvent(WStype_DISCONNECTED, (uint8_t*)"relay lost", 10);
        }
        if (!m_connected) {
            if (open && (!m_staleOpen || epoch != m_beginEpoch)) {
                m_connected = true;
                m_epoch = epoch;
                socketEvent(WStype_CONNECTED, (uint8_t*)"ble-relay", 9);
            } else if (uint32_t(millis() - m_askedAt) > 4000) {
                m_askedAt = millis();
                if (!open) m_staleOpen = false;
                services::phone_link::agentRelayRequest(true);
            }
            if (!m_connected) return;
        }
        if (!m_buffer) m_buffer = static_cast<char*>(core::memory::allocPsram("agent.relay_rx", kInbound));
        if (!m_buffer) return;
        for (int n = 0; n < 16 && m_connected; ++n) {
            const size_t length = services::phone_link::agentRelayTake(m_buffer, kInbound);
            if (!length) break;
            socketEvent(WStype_TEXT, reinterpret_cast<uint8_t*>(m_buffer), length);
        }
    }
    bool sendTXT(const char* text) { return send(false, reinterpret_cast<const uint8_t*>(text), strlen(text)); }
    // Matches WebSocketsClient with headerToPayload: the first 14 bytes are reserved.
    bool sendBIN(uint8_t* payload, size_t length) { return send(true, payload + 14, length); }

private:
    static constexpr size_t kInbound = 32 * 1024 + 1;
    bool send(bool binary, const uint8_t* data, size_t length) {
        // Bounded wait for the UI task to drain the link; still full after that
        // is a write failure (normal socket recovery).
        for (int waited = 0; m_connected && waited < 150; ++waited) {
            if (services::phone_link::agentRelaySend(binary, data, length)) return true;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        return false;
    }
    void drain() {
        if (!m_buffer) return;
        while (services::phone_link::agentRelayTake(m_buffer, kInbound)) {}
    }
    bool m_active = false, m_connected = false, m_staleOpen = false;
    uint32_t m_epoch = 0, m_beginEpoch = 0, m_askedAt = 0;
    char* m_buffer = nullptr;
};
static RelaySocket s_relaySocket;
// Relay audio: IMA ADPCM frames (core/ima_adpcm.h), 4:1, so 16 kHz mic audio
// needs ~8 KB/s on the link. The phone decodes to PCM16 for the backend.
static core::ima_adpcm::Encoder s_relayEncoder;
static uint16_t s_relayAudioSeq = 0;       // worker; reset with each start frame
static uint8_t* s_relayAudioFrame = nullptr;
static bool s_socketRelay = false;         // worker: the configured socket is the relay
// Mic audio as kami2 takes it: raw PCM16 16 kHz on Wi-Fi; IMA ADPCM through
// the relay, which the phone decodes to PCM16. No codec field is sent.
struct AudioStats { uint32_t frames = 0, bytes = 0; };
static AudioStats s_audioStats;                     // worker; logged at commit
// Wi-Fi that joins but reaches nothing (DNS, TCP or TLS fails before the
// socket opens: a hotspot without data, a captive portal) is not usable. After
// two such attempts in a row the agent treats Wi-Fi as down for a minute, or
// until it rejoins, so a linked phone carries the agent and a turn with no
// phone fails as "No internet" instead of waiting out the connect grace.
constexpr uint8_t kWifiDeadAttempts = 2;
constexpr uint32_t kWifiNoInternetMs = 60000u;
constexpr uint32_t kNoInternetGraceMs = 6000u;   // committed turn, dead Wi-Fi, no phone
static uint8_t s_wifiFailedOpens = 0;         // worker: Wi-Fi sockets that never opened, in a row
static uint32_t s_wifiNoInternetUntil = 0;    // worker: 0 = Wi-Fi presumed usable
static bool wifiNoInternet() {
    if (!s_wifiNoInternetUntil) return false;
    if (!hal::wifi::connected() || int32_t(millis() - s_wifiNoInternetUntil) >= 0) {
        s_wifiNoInternetUntil = 0;
        s_wifiFailedOpens = 0;
        return false;
    }
    return true;
}
static bool wifiUsable() { return hal::wifi::connected() && !wifiNoInternet(); }
// Worker: one Wi-Fi socket attempt ended; `opened` = it reached CONNECTED.
static void noteWifiAttempt(bool opened) {
    if (opened) { s_wifiFailedOpens = 0; s_wifiNoInternetUntil = 0; return; }
    if (s_wifiFailedOpens < 255) ++s_wifiFailedOpens;
    if (s_wifiFailedOpens >= kWifiDeadAttempts && !s_wifiNoInternetUntil && hal::wifi::connected()) {
        s_wifiNoInternetUntil = (millis() + kWifiNoInternetMs) | 1u;
        Serial.printf("[agent] Wi-Fi reaches nothing (%u failed opens); no internet for %lu s\n",
                      (unsigned)s_wifiFailedOpens, (unsigned long)(kWifiNoInternetMs / 1000u));
    }
}

// Routing (5c): BLE is the default bearer. The phone's relay carries the
// agent when it is open, when a linked phone offers relaying, or when Kami has
// no usable Wi-Fi (none, or joined without internet) and a phone is linked.
// Wi-Fi carries it when the phone is gone or says it has no upstream.
// Switching happens between turns (see stepImpl).
// A relay the phone never opens, or keeps closing, is held unusable by
// phone_link (agentRelayHeld), which also brings parked Wi-Fi back.
static bool relayPreferred() {
    if (services::phone_link::phoneNoUpstream() || services::phone_link::agentRelayHeld()) return false;
    return services::phone_link::agentRelayOpen() || services::phone_link::agentRelayCapable() ||
           (!wifiUsable() && hal::ble::linkStatus().connected);
}
static bool sockSendTXT(const char* text) {
    return s_socketRelay ? s_relaySocket.sendTXT(text) : s_socket.sendTXT(text);
}
static bool sockSendBIN(uint8_t* payload, size_t length) {
    return s_socketRelay ? s_relaySocket.sendBIN(payload, length) : s_socket.sendBIN(payload, length, true);
}
static void sockDisconnect() { if (s_socketRelay) s_relaySocket.disconnect(); else s_socket.disconnect(); }
static void sockLoop() { if (s_socketRelay) s_relaySocket.loop(); else s_socket.loop(); }

// ─── Durable turns (server capability turn_resume_v1) ────────────────────────
// A push-to-talk turn gets a UUIDv7 id (unix ms + random), unique across
// reboots without persistence. After commit, a dropped socket does not fail
// the turn: the next socket (either bearer) re-sends start {turnId,
// afterEventId} and the server replays from there without re-running it.
// Frames carry turnEventId; anything at or below the last processed id is a
// duplicate and is ignored, so a resumed reply is shown exactly once.
static bool s_serverTurnResume = false;   // worker: current socket's ready advertised it
static char s_turnId[37] = {};            // s_audioMux
static bool s_turnDurable = false;        // s_audioMux: start was sent with the durable id
static bool s_resumePending = false;      // s_audioMux: committed turn awaits re-attach
static uint32_t s_lastTurnEventId = 0;    // worker
// Superseded (close 4409): a newer socket for this device owns delivery. Do
// not reconnect the same bearer for kSupersedeHoldMs unless the bearer changes.
static constexpr uint32_t kSupersedeHoldMs = 30000;
static uint32_t s_supersededAt = 0;       // worker; 0 = none
static bool s_supersedePending = false;   // worker
static bool s_supersededRelay = false;    // worker

// UUIDv7: 48-bit unix ms, version 7, 74 random bits. Before the clock is set
// the time field is millis() since boot; the random bits keep ids distinct.
static void newTurnId(char out[37]) {
    uint8_t b[16];
    const uint64_t ms = core::time::isSynced()
        ? uint64_t(::time(nullptr)) * 1000ull + (millis() % 1000u) : uint64_t(millis());
    for (int i = 0; i < 6; ++i) b[i] = uint8_t(ms >> (40 - 8 * i));
    for (int i = 6; i < 16; i += 4) { const uint32_t r = esp_random(); memcpy(b + i, &r, 16 - i < 4 ? 16 - i : 4); }
    b[6] = uint8_t(0x70 | (b[6] & 0x0F));
    b[8] = uint8_t(0x80 | (b[8] & 0x3F));
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}
static bool    s_socketConnected = false;
static bool    s_serverReady = false; // Authenticated ready frame, under s_audioMux.
static bool    s_listening = false; // Server acknowledged this turn's start.
// WS lifecycle: configured once when WiFi first comes up, then auto-reconnects
// to that host. `s_reconfigureRequest` lets another task (the dev/prod toggle)
// ask kamiSendTask to drop the socket and take a new backendConfig() snapshot — see
// reconfigure(). File-scope (was task-local) so it survives across the
// task loop and can be reset externally.
static bool    s_socketConfigured  = false;
static std::atomic<bool> s_reconfigureRequest{false};
static std::atomic<bool> s_abandonCancelPending{false};
// Replies are text only on every link (flow 7, D2): start always sends
// replyAudio:false and hello no longer offers speech_v1. Kept for callers.
static std::atomic<bool> s_replyAudio{false};
static uint32_t         s_apiKeyRevision = 0; // Worker-owned observed revision.
static bool    s_commitRequested = false;
static bool    s_startSent       = false;
static bool    s_commitSent      = false;
static uint32_t s_sentSamples    = 0;
static uint32_t s_commitAtMs     = 0;
static uint32_t s_startAtMs      = 0; // Audio lock: last successful start frame.
static bool    s_transportLost   = false;
static uint32_t         s_lastTransportWaitLogMs = 0;
// millis() when the socket last became connected — used to require a stable link
// before streaming audio (see pumpAudio / kWsStableMs).
static uint32_t s_wsConnectedSinceMs = 0;
static portMUX_TYPE     s_audioMux        = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_turnEpoch = 0; // Audio lock: identity, ring and all shared turn progress.
static char s_documentId[37] = {}; // protected by s_audioMux
static bool s_audioAttached = false; // Protected by s_audioMux, including pointer lookup.
static uint32_t s_ringRead       = 0;
static uint32_t s_ringWrite      = 0;
static uint32_t s_ringUsed       = 0;
static uint32_t s_streamDropped  = 0;
static bool    s_streamOverflow  = false;
// The pinned WebSockets API reserves 14 bytes for its in-place frame header.
// One TLS write avoids a header-only record and delayed-ACK stalls per frame.
// Worker-owned and retained in PSRAM after the first audio pump: TLS copies the
// payload into its own record buffer, and internal RAM is the scarcer budget.
static int16_t* s_wsFrame = nullptr;
static int16_t* wsFrame() {
    if (!s_wsFrame) s_wsFrame = static_cast<int16_t*>(core::memory::allocPsram(
        "agent.ws_frame", ((cfg::agent::kAudioFrameBytes + 14) / sizeof(int16_t)) * sizeof(int16_t)));
    return s_wsFrame;
}
// Protocol extensions the server advertised in `ready`; `hello` opts in.
static bool s_helloPending = false;
// Bounded window after a TCP/TLS connect so net_task finishes reading the
// HTTP 101 Switching Protocols + ready frame before launching blocking background HTTP.
static uint32_t s_upgradeWindowUntilMs = 0;

// stream_v1 drafts (worker task only). A draft is one message the server
// streams as tokens before committing it; the committed `message` carries the
// same draftId and a withdrawn draft is removed. Segment indexes mirror the
// UI ConversationBuffer: every Message pushed this epoch is one segment.
struct DraftSlot { char id[64]; int segment; };
static constexpr int kMaxDrafts = 8;
static DraftSlot s_drafts[kMaxDrafts];
static int s_draftCount = 0;
static int s_replySegments = 0;
static uint32_t s_draftEpoch = 0;
static char s_wsHost[160]    = {};
static char s_wsPath[224]    = {};
static char s_wsHeaders[256] = {};
static uint16_t s_wsPort     = 0;
static bool s_wsSecure       = false;
static uint32_t s_rxTextCount = 0;


void syncDraftEpoch(uint32_t epoch) {
    if (epoch == s_draftEpoch) return;
    s_draftEpoch = epoch;
    s_draftCount = 0;
    s_replySegments = 0;
}

int findDraft(const char* id) {
    for (int i = 0; i < s_draftCount; ++i) if (!strcmp(s_drafts[i].id, id)) return i;
    return -1;
}

void dropDraft(int index) {
    for (int i = index; i + 1 < s_draftCount; ++i) s_drafts[i] = s_drafts[i + 1];
    s_draftCount--;
}

bool receiveMessage(uint32_t epoch, const char* text, bool append) {
    const auto result=s_replies.push(epoch, append ? ReplyMailbox::Type::Token : ReplyMailbox::Type::Message, text);
    if (result==ReplyMailbox::Push::Queued && text && text[0]) {
        portENTER_CRITICAL(&s_audioMux);
        if (epoch == s_turnEpoch && services::agent_coordination::isSessionActive()) s_replyReceived=true;
        portEXIT_CRITICAL(&s_audioMux);
    }
    return result!=ReplyMailbox::Push::Full;
}

// Caller holds s_audioMux; shared terminal and abandon cleanup.
void resetSessionFlags() {
    services::agent_coordination::setSessionActive(false);
    s_commitRequested = false;
    s_startSent       = false;
    s_listening       = false;
    s_commitSent      = false;
    s_sentSamples     = 0;
    s_commitAtMs      = 0;
    s_transportLost   = false;
    s_sendCancel      = false;
    s_turnDurable     = false;
    s_resumePending   = false;
}

// Caller holds s_audioMux, which publishes link time and connected state together.
bool socketReadyForAudioLocked(uint32_t nowMs) {
    return s_socketConnected && s_serverReady &&
           (uint32_t)(nowMs - s_wsConnectedSinceMs) >= cfg::agent::kWsStableMs;
}

// Caller holds s_audioMux. Activation/reset cannot expose an old epoch with a new ring.
void resetAudioRingLocked() {
    s_ringRead = 0;
    s_ringWrite = 0;
    s_ringUsed = 0;
    s_streamDropped = 0;
    s_streamOverflow = false;
}

bool streamMicSamples(const int16_t* samples, uint32_t count, void*) {
    if (!samples || count == 0) return true;

    bool acceptedAll = true;
    bool overflowStarted = false;
    portENTER_CRITICAL(&s_audioMux);
    int16_t* ring = s_audioAttached ? pcm() : nullptr;
    const uint32_t cap = s_audioAttached ? capacity() : 0;
    if (!ring || cap == 0) {
        s_streamOverflow = true;
        portEXIT_CRITICAL(&s_audioMux);
        return false;
    }
    uint32_t freeSamples = cap - s_ringUsed;
    if (count > freeSamples) {
        overflowStarted = !s_streamOverflow;
        s_streamOverflow = true;
        s_streamDropped += (count - freeSamples);
        count = freeSamples;
        acceptedAll = false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        ring[s_ringWrite] = samples[i];
        s_ringWrite = (s_ringWrite + 1) % cap;
    }
    s_ringUsed += count;
    const uint32_t used = s_ringUsed;
    portEXIT_CRITICAL(&s_audioMux);
    if (overflowStarted) {
        LOGD("agent", "audio buffer overflow: ring full at %lu/%lu samples; network is not draining\n",
                      (unsigned long)used, (unsigned long)cap);
    }
    return acceptedAll;
}

uint32_t peekAudioFrame(uint32_t epoch, int16_t* out, uint32_t maxSamples) {
    if (!out || maxSamples == 0) return 0;
    portENTER_CRITICAL(&s_audioMux);
    if (epoch != s_turnEpoch || !services::agent_coordination::isSessionActive()) {
        portEXIT_CRITICAL(&s_audioMux);
        return 0;
    }
    int16_t* ring = s_audioAttached ? pcm() : nullptr;
    const uint32_t cap = s_audioAttached ? capacity() : 0;
    if (!ring || cap == 0) {
        portEXIT_CRITICAL(&s_audioMux);
        return 0;
    }
    const uint32_t count = s_ringUsed < maxSamples ? s_ringUsed : maxSamples;
    for (uint32_t i = 0; i < count; ++i) {
        out[i] = ring[(s_ringRead + i) % cap];
    }
    portEXIT_CRITICAL(&s_audioMux);
    return count;
}

bool dropAudioFrame(uint32_t epoch, uint32_t count) {
    portENTER_CRITICAL(&s_audioMux);
    const bool current = epoch == s_turnEpoch && services::agent_coordination::isSessionActive();
    const uint32_t cap = current && s_audioAttached ? capacity() : 0;
    if (cap == 0) {
        portEXIT_CRITICAL(&s_audioMux);
        return false;
    }
    if (count > s_ringUsed) count = s_ringUsed;
    s_ringRead = (s_ringRead + count) % cap;
    s_ringUsed -= count;
    s_sentSamples += count;
    portEXIT_CRITICAL(&s_audioMux);
    return true;
}

// Try to rewind the ring so a session can re-stream from the start after the
// socket dropped mid-send. The whole take is recoverable only if it still fits in
// the ring (short clip, never overflowed): the bytes we already "sent" are still
// physically present at [0, total) because the writer hasn't wrapped over them.
// Returns true if the rewind succeeded (caller should re-send), false if the
// audio is unrecoverable (overflowed / wrapped) and the turn must fail.
// Caller holds s_audioMux through the disconnect decision and rewind.
bool rewindRingForResendLocked() {
    bool ok = false;
    const uint32_t cap   = s_audioAttached ? capacity() : 0;
    const uint32_t total = s_sentSamples + s_ringUsed;  // captured this session
    if (!s_streamOverflow && cap > 0 && total <= cap) {
        s_ringRead    = 0;
        s_ringUsed    = total;
        s_sentSamples = 0;
        ok = true;
    }
    return ok;
}

// Decide what happens to the active session when the socket goes away (explicit
// disconnect, WiFi down, camera suspend). Recoverable → rewind so it re-streams on
// reconnect; otherwise mark the turn lost. Fatal only when the reply is already in
// flight (commit reached the server / tokens arriving) or the take overflowed the
// ring. Safe to call repeatedly; both callers run on the transport task.
void handleSessionDrop() {
    portENTER_CRITICAL(&s_audioMux);
    s_socketConnected = false;
    s_serverReady = false;
    s_listening = false;
    s_startSent = false;
    const bool resumable = s_turnDurable && s_commitSent && !s_continuous.load();
    if (services::agent_coordination::isSessionActive() && resumable) {
        // turn_resume_v1: the server keeps running a committed turn; the next
        // socket re-attaches with start {turnId, afterEventId}.
        s_resumePending = true;
    } else {
        if (services::agent_coordination::isSessionActive() &&
            (s_continuous.load() || s_commitSent || s_replyReceived || !rewindRingForResendLocked())) s_transportLost = true;
        s_commitSent = false;
    }
    portEXIT_CRITICAL(&s_audioMux);
}

void finishSession(SendOutcome outcome, const char* error, uint32_t eventEpoch, uint8_t pendingTasks = 0) {
    ReplyMailbox::Completion completion;
    completion.outcome=outcome;
    completion.pendingTasks=pendingTasks;
    snprintf(completion.error,sizeof(completion.error),"%s",error ? error : "");
    // Activation and cleanup share one identity check. Never hold this lock
    // across mailbox allocation/free, callbacks, socket work or publication.
    portENTER_CRITICAL(&s_audioMux);
    if (eventEpoch != s_turnEpoch || !services::agent_coordination::isSessionActive()) {
        portEXIT_CRITICAL(&s_audioMux);
        return;
    }
    completion.cancelTag=outcome==SendOutcome::Cancelled ? s_sendCancelNav : 0;
    completion.sentSamples=s_sentSamples;
    resetSessionFlags();
    portEXIT_CRITICAL(&s_audioMux);
    // Publish after cleanup; a concurrent UI reset still rejects this epoch.
    LOGI("agent-turn", "e=%lu up=%lu end=%u sent=%lu", (unsigned long)eventEpoch,
         (unsigned long)millis(), (unsigned)outcome, (unsigned long)completion.sentSamples);
    // Error text only, in bounded chunks; never log audio, prompts or credentials.
    for (size_t offset=0; offset<strlen(completion.error); offset+=48)
        LOGI("agent-error", "e=%lu part=%u %.48s", (unsigned long)eventEpoch,
             (unsigned)(offset/48), completion.error+offset);
    s_replies.finish(eventEpoch,completion);
}

struct TurnSnapshot {
    uint32_t epoch, commitAt, sent, queued;
    bool active, cancel, commitRequested, commitSent, startSent, lost;
};
TurnSnapshot turnSnapshot() {
    portENTER_CRITICAL(&s_audioMux);
    const TurnSnapshot result{s_turnEpoch, s_commitAtMs, s_sentSamples, s_ringUsed,
        services::agent_coordination::isSessionActive(), s_sendCancel,
        s_commitRequested, s_commitSent, s_startSent, s_transportLost};
    portEXIT_CRITICAL(&s_audioMux);
    return result;
}

bool parseBackendUrl(const core::secrets::BackendConfig& config) {
    const char* raw = config.url;
    if (!raw || !raw[0]) return false;

    const char* host = raw;
    if (!strncmp(raw, "https://", 8)) {
        s_wsSecure = true;
        s_wsPort = 443;
        host = raw + 8;
    } else if (!strncmp(raw, "http://", 7)) {
        s_wsSecure = false;
        s_wsPort = 80;
        host = raw + 7;
    } else {
        return false;
    }

    const char* slash = strchr(host, '/');
    const char* hostEnd = slash ? slash : host + strlen(host);
    const char* colon = nullptr;
    for (const char* p = host; p < hostEnd; ++p) {
        if (*p == ':') colon = p;
    }
    const char* nameEnd = colon ? colon : hostEnd;
    const size_t hostLen = (size_t)(nameEnd - host);
    if (hostLen == 0 || hostLen >= sizeof(s_wsHost)) return false;
    memcpy(s_wsHost, host, hostLen);
    s_wsHost[hostLen] = '\0';
    if (colon) s_wsPort = (uint16_t)atoi(colon + 1);

    if (slash && slash[1]) {
        const size_t baseLen = strlen(slash);
        const bool trailingSlash = baseLen > 0 && slash[baseLen - 1] == '/';
        snprintf(s_wsPath, sizeof(s_wsPath), "%s%s%s", slash,
                 trailingSlash ? "" : "/", cfg::agent::kWebSocketPath + 1);
    } else {
        snprintf(s_wsPath, sizeof(s_wsPath), "%s", cfg::agent::kWebSocketPath);
    }
    snprintf(s_wsHeaders, sizeof(s_wsHeaders),
             "X-Device-Id: %s\r\nX-Api-Key: %s",
             core::device::id(), config.apiKey);
    return s_wsPort != 0;
}

// A failed send may have written a frame prefix. Never append a fresh frame to
// that byte stream: close it and let the existing ring rewind recover the take.
void disconnectAfterWriteFailure(const char* frame) {
    LOGW("agent", "WS write failed frame=%s", frame);
    sockDisconnect();
    // Also invalidate state if the library had already cleaned up the socket
    // and therefore emitted no new disconnect callback.
    handleSessionDrop();
}

// Both authenticated ready and this turn's listening acknowledgment gate audio.
// Missing either must not strand a take until the full pre-commit deadline.
// Called only by the socket worker after pumping incoming frames.
void expireUnreadySocket(uint32_t nowMs) {
    portENTER_CRITICAL(&s_audioMux);
    const bool awaitingReady = !s_serverReady &&
        uint32_t(nowMs - s_wsConnectedSinceMs) >= cfg::agent::kReadyTimeoutMs;
    const bool awaitingStart = services::agent_coordination::isSessionActive() &&
        s_startSent && !s_listening && !s_commitSent &&
        uint32_t(nowMs - s_startAtMs) >= cfg::agent::kReadyTimeoutMs;
    const bool expired = s_socketConnected && (awaitingReady || awaitingStart);
    portEXIT_CRITICAL(&s_audioMux);
    if (!expired) return;
    LOGW("agent", "WS acknowledgment timeout");
    sockDisconnect();
    handleSessionDrop();
}

void sendStartFrame(uint32_t epoch) {
    char json[560], documentId[37], turnId[37];
    portENTER_CRITICAL(&s_audioMux);
    if (epoch != s_turnEpoch || !services::agent_coordination::isSessionActive()) {
        portEXIT_CRITICAL(&s_audioMux);
        return;
    }
    memcpy(documentId,s_documentId,sizeof(documentId));
    // Durable ids only for servers that advertise turn_resume_v1, and only for
    // push-to-talk; a turn keeps the form it started with.
    const bool resume = s_resumePending;
    if (!resume) s_turnDurable = s_serverTurnResume && !s_continuous.load() && s_turnId[0];
    const bool durable = s_turnDurable;
    memcpy(turnId, s_turnId, sizeof(turnId));
    if (!resume) s_lastTurnEventId = 0;   // worker-owned; a new turn's events start at 1
    // Mark start dispatched before writing so a concurrent abandon() sees the
    // in-flight frame and queues {"type":"cancel"} if it tears down mid-send.
    s_startSent = true;
    s_startAtMs = millis();
    portEXIT_CRITICAL(&s_audioMux);
    // Text-only replies (D2): never ask for reply audio, on any link.
    const bool replyAudio = false;
    if (durable) snprintf(json, sizeof(json),
             "{\"type\":\"start\",\"sessionId\":\"%s\",\"platform\":\"%s\",\"sampleRate\":16000,\"turnId\":\"%s\",\"afterEventId\":%lu,\"replyAudio\":%s,\"continuous\":false,\"documentId\":\"%s\"}",
             cfg::agent::kSessionId, cfg::agent::kPlatform, turnId, (unsigned long)s_lastTurnEventId,
             replyAudio?"true":"false", documentId);
    else snprintf(json, sizeof(json),
             "{\"type\":\"start\",\"sessionId\":\"%s\",\"platform\":\"%s\",\"sampleRate\":16000,\"turnId\":%lu,\"replyAudio\":%s,\"continuous\":%s,\"documentId\":\"%s\"}",
             cfg::agent::kSessionId, cfg::agent::kPlatform, (unsigned long)epoch, replyAudio?"true":"false", s_continuous.load()?"true":"false", documentId);
    s_relayAudioSeq = 0;
    s_relayEncoder = {};
    s_audioStats = AudioStats{};
    if (sockSendTXT(json)) {
        Serial.printf("[agent] WS start bearer=%s turn=%s%s after=%lu codec=%s reply=text\n", s_socketRelay ? "ble_relay" : "wifi",
                      durable ? turnId : "epoch", resume ? " (resume)" : "", (unsigned long)s_lastTurnEventId,
                      s_socketRelay ? "ima_adpcm(phone-decoded)" : "pcm16");
    } else {
        portENTER_CRITICAL(&s_audioMux);
        if (epoch == s_turnEpoch) s_startSent = false;
        portEXIT_CRITICAL(&s_audioMux);
        disconnectAfterWriteFailure("start");
    }
}

// A frame's turnId names this turn: the durable string id, or the epoch number.
bool turnMatches(const JsonDocument& doc, uint32_t epoch) {
    if (doc["turnId"].is<const char*>()) {
        portENTER_CRITICAL(&s_audioMux);
        const bool same = s_turnId[0] && !strcmp(doc["turnId"].as<const char*>(), s_turnId);
        portEXIT_CRITICAL(&s_audioMux);
        return same;
    }
    return doc["turnId"].is<uint32_t>() && doc["turnId"].as<uint32_t>() == epoch;
}

// ─── Location requests (flow 7b): answered by services::kami_location ────────
// The server's get_location tool on a Kami turn arrives here on whichever link
// carries the session. Each request gets exactly one location.result on the
// socket that is current when the answer is ready. Worker task only.
struct LocationAsk { char requestId[48]; uint32_t ticket; };
static LocationAsk s_locationAsks[2];
void acceptLocationRequest(const JsonDocument& doc) {
    char requestId[48];
    if (doc["requestId"].is<const char*>()) snprintf(requestId, sizeof(requestId), "%s", doc["requestId"].as<const char*>());
    else snprintf(requestId, sizeof(requestId), "%llu", (unsigned long long)(doc["requestId"] | 0ull));
    const bool exact = !strcmp(doc["precision"] | "area", "exact");
    const uint32_t ticket = services::kami_location::request(
        exact ? services::kami_location::Precision::Exact : services::kami_location::Precision::Area, doc["purpose"] | "");
    for (LocationAsk& ask : s_locationAsks) {
        if (ask.ticket) continue;
        snprintf(ask.requestId, sizeof(ask.requestId), "%s", requestId);
        ask.ticket = ticket;
        Serial.printf("[location] request %s precision=%s ticket=%lu\n", requestId, exact ? "exact" : "area", (unsigned long)ticket);
        return;
    }
    char wire[160];
    snprintf(wire, sizeof(wire), "{\"type\":\"location.result\",\"requestId\":\"%s\",\"known\":false,\"reason\":\"busy\"}", requestId);
    (void)sockSendTXT(wire);
}
void serviceLocationAsks() {
    for (LocationAsk& ask : s_locationAsks) {
        if (!ask.ticket || !s_socketConnected) continue;   // an answer waits for a socket
        services::kami_location::Fix fix;
        if (!services::kami_location::take(ask.ticket, fix)) continue;
        char wire[320];
        if (fix.known) {
            const uint64_t now = core::time::isSynced() ? uint64_t(time(nullptr)) * 1000ull : 0ull;
            const uint32_t age = (now && fix.atMs && now > fix.atMs) ? uint32_t(now - fix.atMs) : 0u;
            snprintf(wire, sizeof(wire),
                     "{\"type\":\"location.result\",\"requestId\":\"%s\",\"known\":true,\"lat\":%.6f,\"lon\":%.6f,"
                     "\"accuracy\":%.0f,\"precise\":%s,\"precision\":\"%s\",\"age_ms\":%lu}",
                     ask.requestId, fix.lat, fix.lon, fix.accuracy, fix.precise ? "true" : "false",
                     fix.exact ? "exact" : "area", (unsigned long)age);
        } else {
            snprintf(wire, sizeof(wire), "{\"type\":\"location.result\",\"requestId\":\"%s\",\"known\":false,\"reason\":\"%s\"}",
                     ask.requestId, fix.reason);
        }
        ask.ticket = 0;   // one answer per request, even if this write fails
        if (!sockSendTXT(wire)) { disconnectAfterWriteFailure("location.result"); return; }
        Serial.printf("[location] result %s known=%u%s%s\n", ask.requestId, fix.known ? 1u : 0u,
                      fix.known ? "" : " reason=", fix.known ? "" : fix.reason);
    }
}

void handleSocketText(uint8_t* payload, size_t length) {
    ++s_rxTextCount;
    const auto replyEpoch=s_replies.epoch();
    JsonDocument doc;
    if (deserializeJson(doc, payload, length)) {
        LOGD("agent", "WS text parse failed len=%u", (unsigned)length);
        return;
    }

    const char* receipt = doc["receiptId"] | "";
    const char* incomingType = doc["type"] | "";
    if (!strcmp(incomingType,"delivery_ack_recorded")) {
        agent_delivery::confirmed(receipt, doc["stage"] | ""); return;
    }
    if (receipt[0]) agent_delivery::received(receipt);
    if (!strcmp(incomingType,"committed")) {
        agent_delivery::bind(receipt,-2); // Commit is a receipt, never screen content.
        Serial.printf("[agent-delivery] commit_accepted bytes=%lu id=%s\n",(unsigned long)(doc["bytes"] | 0u),receipt);
        return;
    }
    // Before the text-request correlator: it consumes every frame that carries
    // a requestId, and location.request carries one too.
    if (!strcmp(incomingType, "location.request")) { acceptLocationRequest(doc); return; }
    if (core::device_agent_text::receive(doc)) return;
    const char* type = doc["type"] | "";
    if (!strcmp(type,"ready")) {
        portENTER_CRITICAL(&s_audioMux);
        s_serverReady = s_socketConnected;
        portEXIT_CRITICAL(&s_audioMux);
        LOGD("agent", "WS ready");
        bool supported=false;
        bool resume=false;
        for (JsonVariantConst capability : doc["capabilities"].as<JsonArrayConst>()) {
            const char* name = capability.as<const char*>() ? capability.as<const char*>() : "";
            if (!strcmp(name, "text_v1")) supported=true;
            if (!strcmp(name, "turn_resume_v1")) resume=true;
        }
        s_serverTurnResume = resume;
        Serial.printf("[agent] WS ready turn_resume=%u epoch=%lu\n", resume ? 1u : 0u, (unsigned long)(doc["epoch"] | 0u));
        core::device_agent_text::ready(supported);
        // Opt into pushes, streaming and widget frames; servers that do not
        // advertise them ignore the unknown `hello` harmlessly.
        s_helloPending = !doc["capabilities"].isNull();
        Serial.printf("[agent-text] capability=%u\n",supported);
        return;
    }
    // Server-initiated frames: valid with or without an active voice turn.
    if (!strcmp(type,"superseded")) {
        // A newer socket for this device (other bearer) owns delivery now.
        Serial.printf("[agent] WS superseded bearer=%s code=%d reason=%.60s\n", s_socketRelay ? "ble_relay" : "wifi",
                      doc["code"] | 0, doc["reason"] | "");
        s_supersededAt = millis() ? millis() : 1u;
        s_supersededRelay = s_socketRelay;
        s_supersedePending = true;   // closed by stepImpl, outside this socket callback
        return;
    }
    if (!strcmp(type,"push")) {
        (void)services::agent_inbox::offerReply(doc["eventId"] | (uint64_t)0, doc["text"] | "", receipt);
        return;
    }
    if (!strcmp(type,"widget")) {
        const char* action = doc["action"] | "";
        const bool ready = !strcmp(action, "widget_ready");
        (void)services::agent_inbox::offerWidget(action,
            ready ? (doc["id"] | "") : !strcmp(action, "widget_error") ? (doc["message"] | "") : (doc["title"] | ""),
            ready ? (doc["slug"] | "") : "");
        return;
    }
    if (!services::agent_coordination::isSessionActive() && strcmp(type,"document_page")) {
        if (!strcmp(type, "error")) {
            Serial.printf("[agent] WS error (idle): %s\n", doc["message"] | "Server error");
        }
        agent_delivery::reject(receipt,"not_waiting");
        return;
    }
    if (!strcmp(type, "listening")) {
        portENTER_CRITICAL(&s_audioMux);
        if (replyEpoch == s_turnEpoch && s_startSent) s_listening = true;
        portEXIT_CRITICAL(&s_audioMux);
        return;
    }
    if (!strcmp(type, "resumed") || !strcmp(type, "turn_unavailable")) {
        if (!turnMatches(doc, replyEpoch)) return;
        if (!strcmp(type, "turn_unavailable")) {
            Serial.printf("[agent] turn unavailable: %s\n", doc["reason"] | "");
            finishSession(SendOutcome::NetworkError, "Turn unavailable", replyEpoch);
            return;
        }
        portENTER_CRITICAL(&s_audioMux);
        s_resumePending = false;
        s_commitSent = true;       // audio and commit were accepted before the drop
        s_listening = true;
        portEXIT_CRITICAL(&s_audioMux);
        Serial.printf("[agent] turn resumed state=%s after=%lu bearer=%s\n", doc["state"] | "",
                      (unsigned long)s_lastTurnEventId, s_socketRelay ? "ble_relay" : "wifi");
        return;
    }
    // Replay after a resume repeats nothing: per-turn event ids only increase.
    if (doc["turnEventId"].is<uint32_t>()) {
        const uint32_t eventId = doc["turnEventId"].as<uint32_t>();
        if (eventId <= s_lastTurnEventId) {
            Serial.printf("[agent] duplicate turn event %lu ignored\n", (unsigned long)eventId);
            return;
        }
        s_lastTurnEventId = eventId;
    }
    if (!strcmp(type, "execution_start"))
        LOGI("agent-exec", "e=%lu up=%lu id=%.36s", (unsigned long)replyEpoch,
             (unsigned long)millis(), doc["executionId"] | "");
    syncDraftEpoch(replyEpoch);
    LOGD("agent-event", "e=%lu up=%lu rx=%.24s n=%u", (unsigned long)replyEpoch,
         (unsigned long)millis(), type, (unsigned)length);

    const bool inputEvent=!strcmp(type,"input_begin") || !strcmp(type,"input_done") || !strcmp(type,"input_state") || !strcmp(type,"document_closed");
    if(inputEvent && (!turnMatches(doc,replyEpoch))) return;
    if(!strcmp(type,"input_begin")) { s_draftCount=0; s_replySegments=0; }
    const bool endpoint=!strcmp(type,"endpoint");
    const bool speech=!strncmp(type,"speech_",7);
    const bool document=!strcmp(type,"document");
    const bool documentPage=!strcmp(type,"document_page");
    const bool documentPreview=!strcmp(type,"document_preview") || !strcmp(type,"document_preview_discard");
    if(documentPreview && (!turnMatches(doc,replyEpoch)))return;
    if((endpoint||speech||document) && (!turnMatches(doc,replyEpoch))) return;
    if(speech) {
        if(!strcmp(type,"speech_data")) {
            if(!doc["pcm"].is<const char*>() || strlen(doc["pcm"].as<const char*>())>2732 || !doc["sequence"].is<uint32_t>())return;
        } else if(!strcmp(type,"speech_start")) { if((doc["rate"]|0)!=24000)return; }
        else if(strcmp(type,"speech_end") && strcmp(type,"speech_error"))return;
    }
    if((document || documentPage) && (!doc["text"].is<const char*>() || strlen(doc["text"].as<const char*>())>4095 ||
        !doc["id"].is<const char*>() || strlen(doc["id"].as<const char*>())!=36 ||
        !doc["title"].is<const char*>() || strlen(doc["title"].as<const char*>())>63))return;
    const bool conversationState=!strcmp(type,"conversation_state");
    if(conversationState) {
        const char* view=doc["view"] | "";
        if(!turnMatches(doc,replyEpoch) ||
           (strcmp(view,"listening") && strcmp(view,"user") && strcmp(view,"thinking") && strcmp(view,"reply")))return;
    }
    const bool reaction=!strcmp(type,"reaction");
    if (reaction && (!doc["turnId"].is<uint32_t>() || doc["turnId"].as<uint32_t>()!=replyEpoch ||
        !doc["emoji"].is<const char*>() || strlen(doc["emoji"].as<const char*>())>16)) return;
    const bool transcript=!strcmp(type,"transcript");
    if(transcript && (!turnMatches(doc,replyEpoch) ||
       !doc["revision"].is<uint32_t>() || !doc["final"].is<bool>() ||
       !doc["text"].is<const char*>() || strlen(doc["text"].as<const char*>())>=1536u)) return;
    if (conversationState || inputEvent || documentPreview || endpoint || speech || document || documentPage || transcript || reaction || !strcmp(type,"emotion") || !strcmp(type,"tool_start") || !strcmp(type,"tool_end")) {
        if (!doc["requestId"].isNull()) return;
        // Re-serialize a bounded document: incoming payload need not be NUL-terminated.
        const size_t size=measureJson(doc)+1;
        if (size>((document||documentPage||documentPreview)?30000u:speech?4096u:transcript?10000u:2048u)) return;
        void* storage=core::memory::allocPsram("agent.metadata",size);
        if(!storage) { finishSession(SendOutcome::NetworkError,"Reply buffer full",replyEpoch);return; }
        serializeJson(doc,static_cast<char*>(storage),size);
        const auto queued=s_replies.push(replyEpoch,ReplyMailbox::Type::Metadata,static_cast<char*>(storage));
        core::memory::freePsram(storage);
        if (queued == ReplyMailbox::Push::Full) finishSession(SendOutcome::NetworkError,"Reply buffer full",replyEpoch);
    } else if (!strcmp(type, "message")) {
        // Internal messages are the agent's notes, never part of the reply.
        if (doc["is_internal"] | false) return;
        const char* text = doc["text"] | "";
        const char* draftId = doc["draftId"] | "";
        LOGD("agent", "WS message chars=%u draft=%s\n", (unsigned)strlen(text), draftId);
        Serial.printf("[agent] reply message turnEvent=%lu chars=%u bearer=%s\n",
                      (unsigned long)(doc["turnEventId"] | 0u), (unsigned)strlen(text), s_socketRelay ? "ble_relay" : "wifi");
        const int draft = draftId[0] ? findDraft(draftId) : -1;
        if (receipt[0]) {
            char metadata[160];
            const int segment = draft >= 0 ? s_drafts[draft].segment : s_replySegments;
            snprintf(metadata,sizeof(metadata),"{\"type\":\"delivery\",\"receiptId\":\"%s\",\"segment\":%d}",receipt,segment);
            if(s_replies.push(replyEpoch,ReplyMailbox::Type::Metadata,metadata)!=ReplyMailbox::Push::Queued)
                agent_delivery::reject(receipt,"buffer_full");
        }
        if (draft >= 0) { dropDraft(draft); return; } // Already on screen as streamed.
        if (!receiveMessage(replyEpoch,text,false)) {
            agent_delivery::reject(receipt,"buffer_full");
            finishSession(SendOutcome::NetworkError, "Reply buffer full", replyEpoch);
            return;
        }
        if (s_replySegments < core::ConversationBuffer::maxSegments()) s_replySegments++;
    } else if (!strcmp(type, "token")) {
        const char* text = doc["text"] | "";
        const char* draftId = doc["draftId"] | "";
        LOGD("agent", "WS token chars=%u\n", (unsigned)strlen(text));
        bool append = true;
        if (draftId[0] && findDraft(draftId) < 0) {
            // A new draft becomes its own segment. With no room to track it,
            // skip its tokens; the committed message still arrives in full.
            if (s_draftCount >= kMaxDrafts || s_replySegments >= core::ConversationBuffer::maxSegments()) return;
            strlcpy(s_drafts[s_draftCount].id, draftId, sizeof(s_drafts[s_draftCount].id));
            s_drafts[s_draftCount].segment = s_replySegments++;
            s_draftCount++;
            append = false;
        }
        if (!receiveMessage(replyEpoch,text,append)) {
            finishSession(SendOutcome::NetworkError, "Reply buffer full", replyEpoch);
        }
    } else if (!strcmp(type, "draft_discard")) {
        const int draft = findDraft(doc["draftId"] | "");
        if (draft < 0) return;
        const int segment = s_drafts[draft].segment;
        dropDraft(draft);
        for (int i = 0; i < s_draftCount; ++i) if (s_drafts[i].segment > segment) s_drafts[i].segment--;
        s_replySegments--;
        char index[12];
        snprintf(index, sizeof(index), "%d", segment);
        if (s_replies.push(replyEpoch, ReplyMailbox::Type::Discard, index) == ReplyMailbox::Push::Full)
            finishSession(SendOutcome::NetworkError, "Reply buffer full", replyEpoch);
    } else if (!strcmp(type, "status")) {
        Serial.printf("[agent] WS status: %s\n", doc["text"] | "Working");
        if (s_replies.push(replyEpoch, ReplyMailbox::Type::Status,
                           doc["text"] | "Working") == ReplyMailbox::Push::Full)
            finishSession(SendOutcome::NetworkError, "Reply buffer full", replyEpoch);
    } else if (!strcmp(type, "done")) {
        const uint8_t pending = (uint8_t)(doc["pendingTasks"] | 0);
        Serial.printf("[agent] reply done turnEvent=%lu bearer=%s\n", (unsigned long)(doc["turnEventId"] | 0u),
                      s_socketRelay ? "ble_relay" : "wifi");
        LOGD("agent", "WS done pendingTasks=%u\n", (unsigned)pending);
        finishSession(SendOutcome::Ok, nullptr, replyEpoch, pending);
    } else if (!strcmp(type, "error")) {
        const char* message = doc["message"] | "Server error";
        Serial.printf("[agent] WS error: %s\n", message);
        finishSession(SendOutcome::NetworkError, message, replyEpoch);
    } else if (!strcmp(type, "cancelled")) {
        LOGD("agent", "WS cancelled");
        finishSession(SendOutcome::Cancelled, nullptr, replyEpoch);
    } else {
        Serial.printf("[agent] WS ignored type=%s\n", type);
    }
}

void socketEvent(WStype_t type, uint8_t* payload, size_t length) {
    switch (type) {
        case WStype_CONNECTED: {
            const uint32_t connectedAt = millis();
            hal::wifi::logCoexHeap("agent wss connected");
            portENTER_CRITICAL(&s_audioMux);
            s_socketConnected = true;
            s_serverReady = false;
            s_listening = false;
            s_wsConnectedSinceMs = connectedAt;
            s_startSent = false;
            if (!s_resumePending) s_commitSent = false;   // a committed durable turn re-attaches
            portEXIT_CRITICAL(&s_audioMux);
            s_serverTurnResume = false;   // until this socket's ready says otherwise
            Serial.printf("[agent] WS connected: %s bearer=%s\n", payload ? (char*)payload : "",
                          s_socketRelay ? "ble_relay" : "wifi");
            break;
        }
        case WStype_DISCONNECTED:
            if (!s_socketRelay) noteWifiAttempt(s_wsConnectedSinceMs != 0);
            agent_delivery::disconnected();
            core::device_agent_text::disconnected();
            s_helloPending = false;
            s_upgradeWindowUntilMs = 0;
            // Recover a dropped session instead of failing it: the whole take is
            // still in the local PCM ring, so rewind and re-stream on reconnect.
            // This is what makes the first recording after boot work (the link
            // often drops right at commit). Only fatal once the reply is in flight
            // or the take overflowed the ring. (See handleSessionDrop.)
            handleSessionDrop();
            // Each record fits telemetry's 95-character payload. The old long
            // line truncated PSRAM; the close reason was never recorded.
            LOGW("agent", "WS drop reason=%.*s wifi=%d rssi=%d", (int)(length > 40 ? 40 : length),
                 payload ? (const char*)payload : "", hal::wifi::connected() ? 1 : 0,
                 hal::wifi::connected() ? hal::wifi::rssi() : 0);
            LOGD("agent", "WS heap free=%u largest=%u psram=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            break;
        case WStype_TEXT:
            handleSocketText(payload, length);
            break;
        case WStype_ERROR:
            LOGD("agent", "WS protocol error");
            break;
        default:
            break;
    }
}

void configureSocket(bool relay) {
    core::device_agent_text::disconnected();
    s_socketRelay = relay;
    if (relay) {
        // The phone authenticates upstream; no URL, key or TLS on Kami.
        portENTER_CRITICAL(&s_audioMux);
        s_socketConnected = false;
        s_wsConnectedSinceMs = 0;
        s_serverReady = false;
        s_listening = false;
        s_startSent = false;
        if (!s_resumePending) s_commitSent = false;
        portEXIT_CRITICAL(&s_audioMux);
        s_wsSecure = false;
        s_relaySocket.begin();
        Serial.printf("[agent] WS target ble-relay (Kami Link) device=%s\n", core::device::id());
        return;
    }
    const auto config = core::secrets::backendConfig();
    if (!parseBackendUrl(config)) {
        Serial.printf("[agent] invalid backend URL for WS: %s\n", config.url);
        return;
    }
    portENTER_CRITICAL(&s_audioMux);
    s_socketConnected = false;
    s_wsConnectedSinceMs = 0;
    s_serverReady = false;
    s_listening = false;
    s_startSent = false;
    if (!s_resumePending) s_commitSent = false;
    portEXIT_CRITICAL(&s_audioMux);
    s_socket.onEvent(socketEvent);
    s_socket.setExtraHeaders(s_wsHeaders);
    s_socket.setReconnectInterval(1200);
    // The deployed Node ws server automatically answers protocol pings. Retire
    // an unresponsive idle connection instead of carrying it into the next take.
    // Two missed replies tolerate one transient delay; active-take replay still
    // follows handleSessionDrop's pre/post-commit rules.
    s_socket.enableHeartbeat(8000, 3000, 2);
    hal::wifi::logCoexHeap("agent wss begin");
    if (s_wsSecure) s_socket.beginSslWithBundle(s_wsHost, s_wsPort, s_wsPath,
                                                services::tls::rootBundle(),
                                                services::tls::rootBundleSize());
    else s_socket.begin(s_wsHost, s_wsPort, s_wsPath);
    Serial.printf("[agent] WS target %s://%s:%u%s auth=api-key device=%s\n",
                  s_wsSecure ? "wss" : "ws", s_wsHost, (unsigned)s_wsPort, s_wsPath,
                  core::device::id());
}

void pumpAudio() {
    // One pump belongs to one turn, including across blocking socket calls.
    const uint32_t now = millis();
    portENTER_CRITICAL(&s_audioMux);
    const bool ready = socketReadyForAudioLocked(now);
    const uint32_t epoch = s_turnEpoch;
    const bool active = services::agent_coordination::isSessionActive();
    const bool startNeeded = !s_startSent;
    portEXIT_CRITICAL(&s_audioMux);
    if (!active || !ready) return;
    if (startNeeded && s_startHeld.load()) return;   // gesture still deciding; PCM keeps buffering
    if (startNeeded) sendStartFrame(epoch);
    portENTER_CRITICAL(&s_audioMux);
    const bool started = epoch == s_turnEpoch && services::agent_coordination::isSessionActive() && s_startSent;
    portEXIT_CRITICAL(&s_audioMux);
    if (!started) return;
    // Do not flood a just-opened connection before its start acknowledgment.
    portENTER_CRITICAL(&s_audioMux);
    const bool listening = epoch == s_turnEpoch && s_listening;
    portEXIT_CRITICAL(&s_audioMux);
    if (!listening) return;

    const uint32_t maxSamplesPerFrame = cfg::agent::kAudioFrameBytes / sizeof(int16_t);
    int16_t* const wsFrameBuffer = wsFrame();
    if (!wsFrameBuffer) {
        finishSession(SendOutcome::NetworkError, "Audio buffer unavailable", epoch);
        return;
    }
    // Bound each drain pass even when capture produces faster than the socket.
    // Return to socket.loop() for ready/error/ping frames, and to the worker's
    // cancellation/deadline checks. A single socket write may still block.
    for (uint32_t frame = 0; frame < cfg::agent::kAudioFramesPerPump; ++frame) {
        portENTER_CRITICAL(&s_audioMux);
        const bool stopped = epoch != s_turnEpoch || s_sendCancel || s_transportLost;
        // Small TLS records can saturate the send queue and block socket.loop()
        // for seconds. Leave short batches in the ring while the mic is live.
        const bool batching = s_sentSamples && !s_commitRequested &&
                              s_ringUsed < cfg::agent::kLiveBatchSamples;
        portEXIT_CRITICAL(&s_audioMux);
        if (stopped || services::agent_coordination::suspendRequested()) return;
        if (batching) break;
        // A reconnect can leave seconds of PCM to replay. Socket writes can
        // enqueue faster than Wi-Fi drains them, consuming the internal buffers
        // needed by hardware AES even though the PCM/TLS storage is in PSRAM.
        // Keep the take queued and service receive/cancel work until buffers
        // drain; another failed TLS write would rewind and repeat the flood.
        // (TLS only: the relay copies into PSRAM and never touches hardware AES.)
        const auto memory = core::memory::snapshot();
        if (!s_socketRelay && (memory.dramFree < 12u * 1024u ||
            heap_caps_get_largest_free_block(MALLOC_CAP_DMA) < 4u * 1024u)) return;
        // The relay is paced by the link: keep the take queued until it drains.
        if (s_socketRelay && services::phone_link::agentRelayWritable() <
            core::ima_adpcm::encodedBytes(maxSamplesPerFrame) + 1) break;
        const uint32_t count = peekAudioFrame(epoch, wsFrameBuffer + 7, maxSamplesPerFrame);
        if (count == 0) break;
        uint8_t* bytes = reinterpret_cast<uint8_t*>(wsFrameBuffer);
        if (s_socketRelay) {
            if (!s_relayAudioFrame) s_relayAudioFrame = static_cast<uint8_t*>(core::memory::allocPsram(
                "agent.relay_audio", core::ima_adpcm::encodedBytes(maxSamplesPerFrame) + 1));
            const size_t encoded = s_relayAudioFrame ? core::ima_adpcm::encode(s_relayEncoder, s_relayAudioSeq,
                wsFrameBuffer + 7, count, s_relayAudioFrame, core::ima_adpcm::encodedBytes(maxSamplesPerFrame) + 1) : 0;
            if (!encoded) { finishSession(SendOutcome::NetworkError, "Audio buffer unavailable", epoch); return; }
            if (!services::phone_link::agentRelaySend(true, s_relayAudioFrame, encoded)) break;  // backpressure
            ++s_relayAudioSeq;
            ++s_audioStats.frames; s_audioStats.bytes += uint32_t(encoded);
        } else if (!sockSendBIN(bytes, count * sizeof(int16_t))) {
            disconnectAfterWriteFailure("audio");
            return;
        } else {
            ++s_audioStats.frames; s_audioStats.bytes += count * sizeof(int16_t);
        }
        core::watchdog::feed();
        if (!dropAudioFrame(epoch, count)) return;
    }

    portENTER_CRITICAL(&s_audioMux);
    const bool commitNeeded = epoch == s_turnEpoch && services::agent_coordination::isSessionActive() &&
        s_commitRequested && !s_commitSent && !s_sendCancel && !s_transportLost && s_ringUsed == 0;
    portEXIT_CRITICAL(&s_audioMux);
    if (commitNeeded && !services::agent_coordination::suspendRequested()) {
        if (!sockSendTXT("{\"type\":\"commit\"}")) {
            // Delivery is ambiguous: do not replay a potentially executed query.
            finishSession(SendOutcome::NetworkError, "Could not confirm audio submission", epoch);
            disconnectAfterWriteFailure("commit");
            return;
        }
        portENTER_CRITICAL(&s_audioMux);
        const bool current = epoch == s_turnEpoch && services::agent_coordination::isSessionActive();
        if (current) s_commitSent = true;
        const uint32_t sent = s_sentSamples;
        portEXIT_CRITICAL(&s_audioMux);
        if (current) LOGD("agent", "WS committed %lu samples\n", (unsigned long)sent);
        if (current) {
            // Evidence: bytes on air for this take.
            const float audioS = sent / 16000.0f;
            Serial.printf("[agent-audio] format=%s bearer=%s frames=%lu bytes=%lu audio_s=%.2f kbps=%.1f\n",
                          s_socketRelay ? "ima_adpcm(phone-decoded)" : "pcm16", s_socketRelay ? "ble_relay" : "wifi",
                          (unsigned long)s_audioStats.frames, (unsigned long)s_audioStats.bytes, audioS,
                          audioS > 0 ? s_audioStats.bytes * 8.0f / 1000.0f / audioS : 0.0f);
        }
    }
}

bool sendTextRequest(const char* wire) {
    if (sockSendTXT(wire)) return true;
    disconnectAfterWriteFailure("text");
    return false;
}

void sendHelloIfPending() {
    if (!s_helloPending || !s_socketConnected) return;
    char json[480], documentId[37];
    portENTER_CRITICAL(&s_audioMux);
    memcpy(documentId,s_documentId,sizeof(documentId));
    portEXIT_CRITICAL(&s_audioMux);
    const uint64_t after = services::agent_inbox::lastReplyEventId();
    const char* bearer = s_socketRelay ? "ble_relay" : "wifi";
    // text_only_v1 (D2): no speech_v1, replies are text. reaction_v1: emoji reactions.
    int n = snprintf(json, sizeof(json),
        "{\"type\":\"hello\",\"capabilities\":[\"push_v1\",\"stream_v1\",\"widget_v1\",\"delivery_ack_v1\",\"transcript_v1\",\"text_only_v1\",\"document_v1\",\"turn_gate_v1\",\"continuous_v1\",\"turn_resume_v1\",\"reaction_v1\"],\"bearer\":\"%s\"",
        bearer);
    if (after) n += snprintf(json + n, sizeof(json) - n, ",\"afterEventId\":%llu", (unsigned long long)after);
    snprintf(json + n, sizeof(json) - n, "}");
    if (sockSendTXT(json)) {
        s_helloPending = false;
        Serial.printf("[agent] WS hello bearer=%s after=%llu\n", bearer, (unsigned long long)after);
    } else {
        disconnectAfterWriteFailure("hello");
    }
}

void suspendImmediateImpl() {
    using coordination = services::agent_coordination::WorkerPhase;
    services::agent_coordination::setWorkerPhase(coordination::PauseCleanup);
    s_upgradeWindowUntilMs = 0;
    // The pause frees Wi-Fi/TLS memory for background HTTPS. A relay socket
    // uses neither (it rides the BLE link), so it stays open and simply is not
    // serviced until the pause ends; its inbound messages wait in PSRAM.
    if (s_socketConfigured && !s_socketRelay) {
        sockDisconnect();
        s_socketConfigured = false;
        handleSessionDrop();
    }
    services::agent_coordination::acknowledgeSuspended();
    services::agent_coordination::setWorkerPhase(coordination::Waiting);
}

uint32_t stepImpl() {
    using coordination = services::agent_coordination::WorkerPhase;
    services::agent_coordination::setWorkerPhase(coordination::TextPump);
    // Transport: the phone relay when it carries the agent, else Wi-Fi. Switch
    // between turns, or mid-turn once the current bearer is down (a committed
    // durable turn then re-attaches on the other bearer).
    const bool relay = relayPreferred();
    if (s_socketConfigured && relay != s_socketRelay &&
        (!services::agent_coordination::isSessionActive() || !s_socketConnected)) {
        Serial.printf("[agent] transport -> %s\n", relay ? "ble_relay" : "wifi");
        sockDisconnect();
        if (s_socketRelay) s_relaySocket.end();
        s_socketConfigured = false;
        handleSessionDrop();
    }
    const bool useRelay = s_socketConfigured ? s_socketRelay : relay;
    core::device_agent_text::pump(millis(),
        s_socketConnected && !services::agent_coordination::suspendRequested() &&
            (useRelay || (!hal::wifi::suspended() && hal::wifi::connected())),
        services::agent_coordination::isSessionActive(),sendTextRequest);

    if (services::agent_coordination::suspendRequested()) {
        suspendImmediateImpl();
        return 50u;
    }

    // Registration said this device id belongs to another account: no agent
    // socket on any bearer until the account key changes.
    if (services::net_poll::ownedByAnotherAccount()) {
        if (s_socketConfigured) {
            sockDisconnect();
            if (s_socketRelay) s_relaySocket.end();
            s_socketConfigured = false;
            handleSessionDrop();
            Serial.println("[agent] socket closed: Kami belongs to another account");
        }
        const auto owned = turnSnapshot();
        if (owned.active) finishSession(SendOutcome::NetworkError, "This Kami belongs to another account", owned.epoch);
        services::agent_coordination::setWorkerPhase(services::agent_coordination::WorkerPhase::Waiting);
        return 500u;
    }

    if (!s_prepared.load()) {
        services::agent_coordination::setWorkerPhase(coordination::Waiting);
        return 200u;
    }

    // Honor a user cancel/quit EVERY iteration, before the WiFi-down branch
    // below can return early past it.
    auto turn = turnSnapshot();
    // Worker-owned, at most one progress sample per second per active turn.
    static uint32_t lastProgress=0, lastEpoch=0;
    const uint32_t progressNow=millis();
    if (turn.active && (lastEpoch!=turn.epoch || uint32_t(progressNow-lastProgress)>=1000)) {
        lastProgress=progressNow; lastEpoch=turn.epoch;
        LOGI("agent-progress", "e=%lu up=%lu q=%lu sent=%lu start=%u commit=%u",
             (unsigned long)turn.epoch, (unsigned long)progressNow,
             (unsigned long)turn.queued, (unsigned long)turn.sent,
             (unsigned)turn.startSent, (unsigned)turn.commitSent);
    }
    if (turn.cancel && turn.active) {
        if (s_socketConnected && !sockSendTXT("{\"type\":\"cancel\"}"))
            disconnectAfterWriteFailure("cancel");
        finishSession(SendOutcome::Cancelled, nullptr, turn.epoch);
    }

    // Fail a session that can't make progress — checked EVERY iteration,
    // including while WiFi is down.
    turn = turnSnapshot();
    // Wi-Fi without internet and no phone to carry the turn: nothing will
    // change within the connect grace, so say so after a short wait.
    const bool noInternet = !useRelay && wifiNoInternet();
    const uint32_t connectGrace = noInternet ? kNoInternetGraceMs : cfg::agent::kConnectGraceMs;
    if (turn.active && turn.commitRequested && turn.commitAt != 0 && !turn.commitSent &&
        (uint32_t)(millis() - turn.commitAt) > connectGrace) {
        Serial.printf("[agent] pre-commit timeout: age=%lu wifi=%d suspended=%d wl=%d wsConfigured=%d wsConnected=%d startSent=%d ringUsed=%lu sent=%lu\n",
                      (unsigned long)(millis() - turn.commitAt),
                      hal::wifi::connected() ? 1 : 0,
                      hal::wifi::suspended() ? 1 : 0,
                      hal::wifi::statusCode(),
                      s_socketConfigured ? 1 : 0,
                      s_socketConnected ? 1 : 0,
                      turn.startSent ? 1 : 0,
                      (unsigned long)turn.queued,
                      (unsigned long)turn.sent);
        finishSession(SendOutcome::NetworkError,
                      noInternet ? "No internet" : "Agent connection timed out", turn.epoch);
    }
    // While WiFi is unavailable — tear the socket down and STOP driving it.
    if (!useRelay && (hal::wifi::suspended() || !hal::wifi::connected() || !services::net_poll::networkAdmitted())) {
        static uint32_t lastNetLog = 0;
        if (turnSnapshot().active && uint32_t(millis() - lastNetLog) >= 2000u) {
            lastNetLog = millis();
            Serial.printf("[agent] waiting: wifi suspended=%u connected=%u admitted=%u\n", hal::wifi::suspended() ? 1u : 0u,
                          hal::wifi::connected() ? 1u : 0u, services::net_poll::networkAdmitted() ? 1u : 0u);
        }
        services::agent_coordination::setWorkerPhase(coordination::NetworkCleanup);
        if (s_socketConfigured) {
            sockDisconnect();
            s_socketConfigured = false;
            handleSessionDrop();
        }
        services::agent_coordination::setWorkerPhase(coordination::Waiting);
        return 200u;
    }

    // Wait for background network readiness before starting a fresh TLS handshake.
    if (!useRelay && !(s_socketConfigured && s_socketConnected) &&
        !services::background_network::kamiVoiceNetworkReady()) {
        static uint32_t lastGateLog = 0;
        if (turnSnapshot().active && uint32_t(millis() - lastGateLog) >= 2000u) {
            lastGateLog = millis();
            Serial.println("[agent] waiting: background network not ready for voice");
            services::background_network::printPeriodicBlockers();
        }
        services::agent_coordination::setWorkerPhase(coordination::Waiting);
        return 10u;
    }

    // Honor backend or API-key changes — never mid-session.
    const uint32_t apiKeyRevision = core::secrets::apiKeyRevision();
    if (!services::agent_coordination::isSessionActive() &&
        (s_reconfigureRequest.exchange(false) || apiKeyRevision != s_apiKeyRevision)) {
        s_apiKeyRevision = apiKeyRevision;
        services::agent_coordination::setWorkerPhase(coordination::NetworkCleanup);
        sockDisconnect();
        s_socketConfigured = false;
    }
    // When signed out (neither API key nor device token), do not open idle TLS
    // WebSocket connections that immediately fail auth and fragment internal DRAM.
    if (!services::agent_coordination::isSessionActive() &&
        !core::secrets::backendConfig().apiKey[0] &&
        !core::secrets::hasDeviceToken()) {
        if (s_socketConfigured) {
            services::agent_coordination::setWorkerPhase(coordination::NetworkCleanup);
            s_socket.disconnect();
            s_socketConfigured = false;
            handleSessionDrop();
        }
        services::agent_coordination::setWorkerPhase(coordination::Waiting);
        return 500u;
    }
    if (!s_socketConfigured) {
        // Superseded: a newer socket owns this device; do not take it back on
        // the same bearer for a while (the other bearer may connect at once).
        if (s_supersededAt && useRelay == s_supersededRelay &&
            uint32_t(millis() - s_supersededAt) < kSupersedeHoldMs) {
            static uint32_t lastHoldLog = 0;
            if (turnSnapshot().active && uint32_t(millis() - lastHoldLog) >= 2000u) {
                lastHoldLog = millis();
                Serial.printf("[agent] waiting: superseded hold on %s (%lu ms left)\n", useRelay ? "relay" : "wifi",
                              (unsigned long)(kSupersedeHoldMs - uint32_t(millis() - s_supersededAt)));
            }
            services::agent_coordination::setWorkerPhase(coordination::Waiting);
            return 200u;
        }
        s_supersededAt = 0;
        services::agent_coordination::setWorkerPhase(coordination::SocketConfigure);
        configureSocket(useRelay);
        s_socketConfigured = true;
    }
    if (s_wsSecure && !core::time::isSynced()) {
        services::agent_coordination::setWorkerPhase(coordination::Waiting);
        return 200u;
    }
    services::agent_coordination::setWorkerPhase(coordination::SocketLoop);
    const bool wasConnected = s_socketConnected;
    const uint32_t loopAt=millis();
    uint32_t loopAfter = loopAt;
    // WebSocketsClient::loop() handles at most one incoming frame per call.
    // Drain bursts (server reply frames + ping/pong) in one step so background
    // HTTP work on net_task cannot starve pong or reply delivery mid-burst.
    for (int pass = 0; pass < 16; ++pass) {
        const uint32_t rxBefore = s_rxTextCount;
        sockLoop();
        core::watchdog::feed();
        loopAfter = millis();
        if (!s_socketConnected || s_rxTextCount == rxBefore ||
            services::agent_coordination::suspendRequested() ||
            hal::wifi::suspended() || (uint32_t)(loopAfter - loopAt) >= 40u) {
            break;
        }
    }
    const uint32_t loopMs = loopAfter - loopAt;
    if (!wasConnected && !s_socketConnected && loopMs >= 50u) {
        // TCP/TLS connect just sent the HTTP Upgrade request; keep servicing
        // s_socket.loop() for up to WEBSOCKETS_TCP_TIMEOUT + 500 ms until 101 + ready arrive.
        s_upgradeWindowUntilMs = loopAfter + 5500u;
    } else if (s_serverReady) {
        s_upgradeWindowUntilMs = 0;
    }
    if(loopMs>=250) LOGI("agent-io", "up=%lu socket_ms=%lu", (unsigned long)loopAfter, (unsigned long)loopMs);
    if (s_supersedePending) {
        s_supersedePending = false;
        services::agent_coordination::setWorkerPhase(coordination::NetworkCleanup);
        sockDisconnect();
        if (s_socketRelay) s_relaySocket.end();
        s_socketConfigured = false;
        handleSessionDrop();
        services::agent_coordination::setWorkerPhase(coordination::Waiting);
        return 50u;
    }
    expireUnreadySocket(millis());
    sendHelloIfPending();
    if (s_abandonCancelPending.exchange(false) && s_socketConnected &&
        !services::agent_coordination::isSessionActive()) {
        if (!sockSendTXT("{\"type\":\"cancel\"}"))
            disconnectAfterWriteFailure("cancel");
    }
    if(s_socketConnected) {
        const int offset=s_documentWindow.exchange(-1);
        if(offset>=0) {
            char id[37],wire[160];
            portENTER_CRITICAL(&s_audioMux);memcpy(id,s_documentId,sizeof(id));portEXIT_CRITICAL(&s_audioMux);
            snprintf(wire,sizeof(wire),"{\"type\":\"document_window\",\"documentId\":\"%s\",\"offset\":%d}",id,offset);
            if(!sockSendTXT(wire))disconnectAfterWriteFailure("document_window");
        }
        if(s_closeDocument.exchange(false)) {
            char wire[100];snprintf(wire,sizeof(wire),"{\"type\":\"document_close\",\"turnId\":%lu}",(unsigned long)s_turnEpoch);
            if(!sockSendTXT(wire))disconnectAfterWriteFailure("document_close");
        }
    }
    if (s_socketConnected) agent_delivery::pump(sendTextRequest);
    serviceLocationAsks();
    turn = turnSnapshot();
    if (turn.active && turn.commitRequested && !turn.commitSent &&
        (uint32_t)(millis() - s_lastTransportWaitLogMs) >= 2500u) {
        s_lastTransportWaitLogMs = millis();
        Serial.printf("[agent] waiting to commit: age=%lu wifi=%d wl=%d wsConnected=%d startSent=%d ringUsed=%lu sent=%lu target=%s:%u\n",
                      (unsigned long)(millis() - turn.commitAt),
                      hal::wifi::connected() ? 1 : 0,
                      hal::wifi::statusCode(),
                      s_socketConnected ? 1 : 0,
                      turn.startSent ? 1 : 0,
                      (unsigned long)turn.queued,
                      (unsigned long)turn.sent,
                      s_wsHost,
                      (unsigned)s_wsPort);
    }
    if (turn.lost && turn.active) {
        finishSession(SendOutcome::NetworkError, "WebSocket disconnected during recording", turn.epoch);
    } else {
        services::agent_coordination::setWorkerPhase(coordination::AudioPump);
        const uint32_t pumpAt=millis();
        pumpAudio();
        const uint32_t pumpMs=millis()-pumpAt;
        if(pumpMs>=250) LOGI("agent-io", "up=%lu pump_ms=%lu", (unsigned long)millis(), (unsigned long)pumpMs);
        turn = turnSnapshot();
        if (turn.active && turn.commitRequested && turn.commitAt != 0 && turn.commitSent &&
            (uint32_t)(millis() - turn.commitAt) > cfg::agent::kResponseTimeoutMs) {
            finishSession(SendOutcome::NetworkError, "Agent timed out", turn.epoch);
        }
    }
    const bool activeTurn = services::agent_coordination::isSessionActive();
    if (activeTurn) services::notifyUserActivity();
    services::agent_coordination::setWorkerPhase(coordination::Waiting);
    if (activeTurn || core::device_agent_text::hasPendingRequest() ||
        !s_socketConnected || !s_serverReady || s_helloPending) return 2u;
    return 20u;
}

void beginStreamingRecording() {
    const auto epoch=s_replies.reset();
    char turnId[37];
    newTurnId(turnId);
    s_uiCancelled=s_uiRejected=false;
    s_uiCancelTag=0;
    s_sendResult = {};
    s_sendDone = false;
    s_replyReady = false;
    portENTER_CRITICAL(&s_audioMux);
    resetAudioRingLocked();
    s_turnEpoch=epoch;
    memcpy(s_turnId, turnId, sizeof(s_turnId));
    s_replyReceived=false;
    s_sendCancel = false;
    s_sendCancelNav = 0;
    s_sentSamples = 0;
    s_startSent = false;
    s_listening = false;
    s_commitSent = false;
    s_commitRequested = false;
    s_commitAtMs = 0;
    s_transportLost = false;
    s_turnDurable = false;
    s_resumePending = false;
    s_audioAttached = true;
    services::agent_coordination::setSessionActive(true);
    portEXIT_CRITICAL(&s_audioMux);
    LOGI("agent-turn", "e=%lu up=%lu begin", (unsigned long)epoch, (unsigned long)millis());
}

void abandonActiveSession() {
    portENTER_CRITICAL(&s_audioMux);
    resetSessionFlags();
    s_turnEpoch=0;
    resetAudioRingLocked();
    portEXIT_CRITICAL(&s_audioMux);
    s_replies.reset();
    s_replyReady=s_sendDone=false;
    s_uiCancelled=s_uiRejected=false;
}
}  // namespace

// ─── Public async-send API ───────────────────────────────────────────────────

bool prepare(const VoiceCallbacks& callbacks, bool reconnectIfOffline) {
    // A phone relay carries the socket; a Wi-Fi join would only contend with it.
    if (reconnectIfOffline && !hal::wifi::connected() && !relayPreferred()) {
        Serial.println("[agent] enter(): not connected -> hal::wifi::connect()");
        (void)hal::wifi::connect();
    }
    s_callbacks.store(&callbacks);
    services::agent_coordination::setInlineSuspendHook(suspendImmediate);
    if (s_prepared.exchange(true)) {
        services::net_actor::wake();
        return true;
    }
    services::agent_coordination::workerStarted();
    services::net_actor::wake();
    return true;
}

static void reconfigure() {
    // Just raise the flag — net_task owns s_socket and performs the actual
    // disconnect/reconnect on its own thread (WebSocketsClient isn't safe to
    // touch concurrently with its loop()).
    s_reconfigureRequest.store(true);
    services::net_actor::wake();
}

bool selectServerMode(core::secrets::ServerMode mode) {
    if (core::secrets::serverMode() == mode) return true;
    if (!core::secrets::setServerMode(mode)) return false;
    reconfigure();
    return true;
}

void selectBackendMode(bool dev) {
    selectServerMode(dev ? core::secrets::ServerMode::Dev :
        core::release_policy::stagingBuild ? core::secrets::ServerMode::Staging : core::secrets::ServerMode::Prod);
}

bool setBackendUrl(const char* url) {
    const bool saved = core::secrets::setBackendUrl(url);
    if (saved) reconfigure();
    return saved;
}

void setDocumentId(const char* id) {
    portENTER_CRITICAL(&s_audioMux);
    snprintf(s_documentId,sizeof(s_documentId),"%s",id?id:"");
    portEXIT_CRITICAL(&s_audioMux);
}
void requestDocumentWindow(int offset) { if(offset>=0){s_documentWindow.store(offset);services::net_actor::wake();} }
void closeDocument() { s_closeDocument.store(true); services::net_actor::wake(); }
void setContinuous(bool enabled) { s_continuous.store(enabled); }
void holdStart(bool held) { s_startHeld.store(held); if (!held) services::net_actor::wake(); }
void setReplyAudio(bool enabled) { (void)enabled; s_replyAudio.store(false); }   // D2: text only
void begin() {
    s_abandonCancelPending.store(false);
    beginStreamingRecording();
    services::net_actor::wake();
}
void detachAudio() {
    // Finish any in-flight ring copy before its owner frees the slab. Keep heap
    // release outside the critical section; subsequent copies see detached.
    portENTER_CRITICAL(&s_audioMux);
    s_audioAttached = false;
    s_ringRead = s_ringWrite = s_ringUsed = 0;
    portEXIT_CRITICAL(&s_audioMux);
}
void abandon() {
    s_startHeld.store(false);
    bool notifyServer = false;
    portENTER_CRITICAL(&s_audioMux);
    notifyServer = s_socketConnected && s_startSent && services::agent_coordination::isSessionActive();
    portEXIT_CRITICAL(&s_audioMux);
    abandonActiveSession();
    if (notifyServer) s_abandonCancelPending.store(true);
    services::net_actor::wake();
}
bool appendAudio(const int16_t* samples, uint32_t count, void* user) {
    return streamMicSamples(samples,count,user);
}
void commit() {
    s_startHeld.store(false);
    s_replyReady=false;
    const uint32_t now = millis();
    portENTER_CRITICAL(&s_audioMux);
    s_commitRequested=true;
    s_commitAtMs=now;
    portEXIT_CRITICAL(&s_audioMux);
    services::net_actor::wake();
}
void cancel(uint8_t tag) {
    s_uiCancelled=true;
    s_uiCancelTag=tag;
    portENTER_CRITICAL(&s_audioMux);
    const bool active = services::agent_coordination::isSessionActive();
    if (active) { s_sendCancelNav=tag; s_sendCancel=true; }
    portEXIT_CRITICAL(&s_audioMux);
    if (active) services::net_actor::wake();
    if (!active) {
        // A terminal result may already be queued but not consumed by the UI.
        // Discard it and run cleanup here; it must not resurrect the cancelled view.
        s_replies.reset();
        const auto* callbacks=s_callbacks.load();
        if (callbacks) callbacks->finish(Outcome::Cancelled,nullptr,0,0);
        s_sendResult.outcome=Outcome::Cancelled; s_sendResult.cancelTag=tag; s_sendResult.pendingTasks=0;
        s_replyReady=false; s_sendDone=true;
        return;
    }
}
void pollReplies() {
    const auto* callbacks=s_callbacks.load();
    if (!callbacks) return;
    ReplyMailbox::Event event;
    // Bound callback work per UI pass; queued completion waits behind all text.
    for (unsigned n=0; n<32 && s_replies.pop(event); ++n) {
        if (s_uiCancelled || s_uiRejected) continue;
        if (event.type()==ReplyMailbox::Type::Metadata) {
            if(callbacks->event) callbacks->event(event.text());
            // A saved document can be the whole reply. Show it immediately,
            // without waiting for a separate text message or turn completion.
            s_replyReady=callbacks->hasReply();
        }
        else if (event.type()==ReplyMailbox::Type::Discard) {
            if (callbacks->discard) callbacks->discard(atoi(event.text()));
            s_replyReady=callbacks->hasReply();
        }
        else if (event.type()==ReplyMailbox::Type::Status) callbacks->status(event.text());
        else if (!callbacks->message(event.text(),event.type()==ReplyMailbox::Type::Token)) {
            s_uiRejected=true;
            portENTER_CRITICAL(&s_audioMux);
            s_sendCancel=true;
            portEXIT_CRITICAL(&s_audioMux);
        } else s_replyReady=callbacks->hasReply();
    }
    ReplyMailbox::Completion completion;
    if (!s_replies.takeCompletion(completion)) return;
    if (s_uiCancelled) { completion.outcome=Outcome::Cancelled; completion.cancelTag=s_uiCancelTag; }
    else if (s_uiRejected) {
        completion.outcome=Outcome::NetworkError;
        snprintf(completion.error,sizeof(completion.error),"%s","Reply buffer full");
    }
    s_sendResult.outcome=callbacks->finish(completion.outcome,completion.error,completion.sentSamples,
                                           completion.outcome==Outcome::Ok ? completion.pendingTasks : 0);
    s_sendResult.cancelTag=completion.cancelTag;
    s_sendResult.pendingTasks=s_sendResult.outcome==Outcome::Ok ? completion.pendingTasks : 0;
    s_replyReady=false;
    s_sendDone=true;
    const auto stats=s_replies.stats();
    LOGI("agent-ui", "up=%lu end=%u peak=%u q=%u events=%u", (unsigned long)millis(),
         (unsigned)s_sendResult.outcome, (unsigned)stats.peakBytes, (unsigned)stats.bytes, (unsigned)stats.events);
    Serial.printf("[agent-reply] drained peak=%u queued=%u events=%u\n",
                  (unsigned)stats.peakBytes,(unsigned)stats.bytes,(unsigned)stats.events);
    core::memory::logSnapshot("agent.reply.drained");
}
Status status() {
    const uint32_t now = millis();
    portENTER_CRITICAL(&s_audioMux);
    const Status result{socketReadyForAudioLocked(now), s_sendDone, s_commitRequested,
        s_commitSent, s_replyReady, s_streamOverflow, s_streamDropped};
    portEXIT_CRITICAL(&s_audioMux);
    return result;
}
ReplyQueueStats replyQueueStats() {
    const auto stats=s_replies.stats();
    return {(uint32_t)stats.bytes,(uint32_t)stats.peakBytes,(uint32_t)stats.events};
}
Result result() { return s_sendResult; }
void clearDone() { s_sendDone=false; }
void clearReplyReady() { s_replyReady=false; }
const char* outcomeName(Outcome outcome) {
    switch (outcome) {
        case Outcome::Ok: return "ok";
        case Outcome::HttpError: return "http_error";
        case Outcome::NetworkError: return "network_error";
        case Outcome::Cancelled: return "cancelled";
    }
    return "unknown";
}

bool isPrepared() { return s_prepared.load(); }
bool relayAvailable() { return relayPreferred(); }
bool isSocketConnected() {
    portENTER_CRITICAL(&s_audioMux);
    const bool ok = s_socketConnected && s_serverReady;
    portEXIT_CRITICAL(&s_audioMux);
    return ok;
}
bool needsImmediateService() {
    if (!s_prepared.load() || services::agent_coordination::suspendRequested()) return false;
    if (services::agent_coordination::isSessionActive()) return true;
    const uint32_t now = millis();
    if (s_upgradeWindowUntilMs != 0u && (int32_t)(s_upgradeWindowUntilMs - now) > 0) return true;
    portENTER_CRITICAL(&s_audioMux);
    const bool finishingHandshake = s_socketConnected && !s_serverReady;
    portEXIT_CRITICAL(&s_audioMux);
    return finishingHandshake || s_helloPending;
}
uint32_t step() { return stepImpl(); }
void suspendImmediate() { suspendImmediateImpl(); }

} }
