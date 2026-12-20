#include "services/video_hotspot.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <fcntl.h>
#include <lwip/sockets.h>
#include <mbedtls/sha256.h>
#include <string.h>

#include "core/menu_config.h"
#include "core/phone_link_frame.h"
#include "core/secrets.h"
#include "hal/hal_ble.h"
#include "hal/hal_power.h"
#include "hal/hal_sd.h"
#include "hal/hal_wifi.h"
#include "services/outbox.h"

namespace services { namespace video_hotspot {
namespace {

// ---- session state ----------------------------------------------------------------
// UI task owns every transition; the net task only raises the HTTP/hash flags.
// Hashing runs on the net task during Serving (ap.ready does not wait for it).
enum class State : uint8_t { Idle, Starting, RadioUp, Serving, Stopping };
std::atomic<uint8_t> s_state{uint8_t(State::Idle)};
State state() { return State(s_state.load()); }
void setState(State next) { s_state.store(uint8_t(next)); }

struct Item {
  char name[24] = "";
  char path[40] = "";
  uint32_t size = 0;
  char sha[65] = "";          // valid once its bit is set in s_hashedMask
  bool verified = false;      // net task writes; UI reads after HTTP is closed
  bool reused = false;        // sha taken from the outbox journal
  char claimed[65] = "";      // net task: phone's sha from a /done that waits for ours
  bool donePending = false;   // net task
};
Item s_items[kMaxItems];
size_t s_count = 0;
char s_ssid[24] = "", s_pass[24] = "", s_token[33] = "";
char s_reason[24] = "";

// Timeouts (watchdogs), all UI task.
constexpr uint32_t kHttpUpMs = 8000;       // AP + HTTP must be ready within this
uint32_t s_joinMs = 45000;                 // no client associated after ap.ready (human join via iOS; dev: ap join N)
constexpr uint32_t kStallMs = 20000;       // associated, no bytes served
constexpr uint32_t kGoneMs = 20000;        // client left and did not come back
// Absolute safety cap, sized at start from the bytes offered: join window +
// 60 s + bytes at 100 KB/s, at most 20 min. Live sessions are otherwise kept
// alive by progress (bytes, requests, hashing); the stall timer ends dead ones.
constexpr uint32_t kSessionCapMaxMs = 20u * 60u * 1000u;
uint32_t s_capMs = 180000;
// During a session the battery may fall to 10 % (start needs 20 %) before it ends.
constexpr int kSessionBatteryFloor = 10;
constexpr uint32_t kBatteryCheckMs = 5000;
uint32_t s_batteryCheckedAt = 0;
constexpr uint32_t kNetCloseWaitMs = 1000; // net task acknowledges HTTP close
uint32_t s_startedAt = 0, s_radioAt = 0, s_readyAt = 0, s_clientAt = 0, s_goneAt = 0, s_stopAt = 0;
bool s_clientSeen = false, s_radioUp = false;
int s_batteryOverride = -1;
bool s_wpa3 = false;                   // production WPA2; dev 'ap auth mixed' adds WPA3
// Password policy: true (production) = one password per pairing, kept in NVS
// so iOS asks to join only once; false (dev 'ap pass rotate') = fresh per session.
bool s_passStable = true;

// Net task -> UI.
std::atomic<bool> s_httpOpen{false}, s_netClosed{true}, s_allDone{false}, s_hashFailed{false};
// Bit i: s_items[i].sha is final (release by the writer, acquire by readers).
std::atomic<uint32_t> s_hashedMask{0};
std::atomic<bool> s_donePending{false};   // some /done waits for its hash (no stall)
bool hashed(size_t i) { return (s_hashedMask.load(std::memory_order_acquire) >> i) & 1u; }
std::atomic<uint32_t> s_lastByteMs{0}, s_bytesServed{0};

// ---- event ring (UI and net write, UI reads) ----------------------------------------
constexpr size_t kEventSlots = 12, kEventBytes = 1100;
char (*s_events)[kEventBytes] = nullptr;   // PSRAM, retained once allocated
size_t s_eventHead = 0, s_eventCount = 0;
portMUX_TYPE s_eventMux = portMUX_INITIALIZER_UNLOCKED;
void pushEvent(const char* json) {
  if (!s_events || !json) return;
  const size_t n = strnlen(json, kEventBytes - 1);
  portENTER_CRITICAL(&s_eventMux);
  if (s_eventCount == kEventSlots) { s_eventHead = (s_eventHead + 1) % kEventSlots; --s_eventCount; }
  char* slot = s_events[(s_eventHead + s_eventCount) % kEventSlots];
  memcpy(slot, json, n); slot[n] = 0;
  ++s_eventCount;
  portEXIT_CRITICAL(&s_eventMux);
}
void pushDoc(const JsonDocument& doc) {
  char json[kEventBytes];
  if (serializeJson(doc, json, sizeof(json)) < sizeof(json)) pushEvent(json);
}

void randomText(char* out, size_t length, const char* alphabet) {
  const size_t n = strlen(alphabet);
  for (size_t i = 0; i < length; ++i) {
    uint32_t r;
    do { r = esp_random() & 0xFF; } while (r >= 256 - (256 % n));   // unbiased
    out[i] = alphabet[r % n];
  }
  out[length] = 0;
}

// ---- net task: hashing --------------------------------------------------------------
// Items are hashed one after another while the session serves; GET does not wait.
size_t s_hashIndex = 0;
bool s_hashOpen = false;
uint32_t s_hashStartedMs = 0, s_hashReadUs = 0;   // diagnostics: SD read rate
hal::sd::StreamReader s_hashReader;
mbedtls_sha256_context s_sha;
uint8_t* s_io = nullptr;           // PSRAM, kIoBytes; net task HTTP bodies
uint8_t* s_hashIo = nullptr;       // PSRAM, kIoBytes; net task hashing
constexpr size_t kIoBytes = 8192;
constexpr size_t kReqBytes = 1024;
char* s_req = nullptr;             // PSRAM; net task

void resolveDone(Item& item);      // HTTP section

bool hashPending() { return s_hashIndex < s_count; }
// Hashes up to `chunks` x 8 KB of the current item; publishes ev:ap.item when done.
void hashStep(int chunks) {
  while (s_hashIndex < s_count && hashed(s_hashIndex)) ++s_hashIndex;   // reused
  if (s_hashIndex >= s_count || s_hashFailed.load()) return;
  Item& item = s_items[s_hashIndex];
  if (!s_hashOpen) {
    s_hashReader = hal::sd::StreamReader{};
    if (!hal::sd::openStream(item.path, &s_hashReader)) { s_hashFailed.store(true); return; }
    mbedtls_sha256_init(&s_sha);
    mbedtls_sha256_starts(&s_sha, 0);
    s_hashOpen = true;
    s_hashStartedMs = millis(); s_hashReadUs = 0;
  }
  for (int chunk = 0; chunk < chunks; ++chunk) {
    const uint32_t readAt = micros();
    const size_t got = hal::sd::readStream(&s_hashReader, s_hashIo, kIoBytes);
    s_hashReadUs += micros() - readAt;
    s_lastByteMs.store(millis() | 1u);   // hashing progress keeps the session alive
    if (got) mbedtls_sha256_update(&s_sha, s_hashIo, got);
    if (got < kIoBytes) {
      uint8_t digest[32];
      mbedtls_sha256_finish(&s_sha, digest);
      mbedtls_sha256_free(&s_sha);
      hal::sd::closeStream(&s_hashReader);
      s_hashOpen = false;
      core::phone_link::digestHex(digest, item.sha);
      s_hashedMask.fetch_or(1u << s_hashIndex, std::memory_order_release);
      JsonDocument ev;
      ev["ev"] = "ap.item"; ev["id"] = item.name; ev["size"] = item.size; ev["sha256"] = item.sha;
      pushDoc(ev);
      Serial.printf("[hotspot] hashed %s bytes=%lu ms=%lu sd_read_ms=%lu\n", item.name, (unsigned long)item.size,
                    (unsigned long)(millis() - s_hashStartedMs), (unsigned long)(s_hashReadUs / 1000u));
      if (item.donePending) resolveDone(item);
      ++s_hashIndex;
      return;
    }
  }
}

// ---- net task: HTTP server (one client, Connection: close) ----------------------------
int s_listen = -1, s_client = -1;
size_t s_reqLen = 0;
uint32_t s_reqStarted = 0;
enum class Reply : uint8_t { None, Body };
Reply s_reply = Reply::None;
hal::sd::StreamReader s_file;
bool s_fileOpen = false;
size_t s_remaining = 0;            // file bytes still to send for this response
size_t s_pendingOff = 0, s_pendingLen = 0;   // unsent part of s_io
// Diagnostics for one response body: length, sent, start, time inside SD reads.
size_t s_bodyLen = 0, s_bodySent = 0;
uint32_t s_bodyStartedMs = 0, s_bodyReadUs = 0;
char s_bodyName[24] = "";

void closeClient() {
  if (s_reply == Reply::Body) {
    const uint32_t ms = millis() - s_bodyStartedMs;
    Serial.printf("[hotspot] sent %s %u/%u bytes in %lu ms (%lu KB/s) sd_read_ms=%lu\n", s_bodyName,
                  (unsigned)s_bodySent, (unsigned)s_bodyLen, (unsigned long)ms,
                  (unsigned long)(ms ? uint64_t(s_bodySent) * 1000u / 1024u / ms : 0u),
                  (unsigned long)(s_bodyReadUs / 1000u));
  }
  if (s_fileOpen) { hal::sd::closeStream(&s_file); s_fileOpen = false; }
  if (s_client >= 0) { lwip_close(s_client); s_client = -1; }
  s_reqLen = 0; s_reply = Reply::None; s_remaining = 0; s_pendingLen = 0;
}
void closeHttp() {
  closeClient();
  if (s_listen >= 0) { lwip_close(s_listen); s_listen = -1; }
  if (s_hashOpen) { hal::sd::closeStream(&s_hashReader); mbedtls_sha256_free(&s_sha); s_hashOpen = false; }
  s_httpOpen.store(false);
}
bool openHttp() {
  s_listen = lwip_socket(AF_INET, SOCK_STREAM, 0);
  if (s_listen < 0) return false;
  int yes = 1;
  lwip_setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(80);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (lwip_bind(s_listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || lwip_listen(s_listen, 1) != 0) {
    lwip_close(s_listen); s_listen = -1;
    return false;
  }
  lwip_fcntl(s_listen, F_SETFL, lwip_fcntl(s_listen, F_GETFL, 0) | O_NONBLOCK);
  s_httpOpen.store(true);
  return true;
}
bool sendAll(const char* text, size_t n) {
  size_t off = 0;
  const uint32_t started = millis();
  while (off < n) {
    const int w = lwip_send(s_client, text + off, n - off, 0);
    if (w > 0) { off += size_t(w); continue; }
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && millis() - started < 2000) { vTaskDelay(1); continue; }
    return false;
  }
  return true;
}
void simpleReply(int code, const char* status, const char* body) {
  char head[256];
  const int n = snprintf(head, sizeof(head),
      "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %u\r\nConnection: close\r\n\r\n%s",
      code, status, (unsigned)strlen(body), body);
  (void)sendAll(head, size_t(n));
  closeClient();
}
const char* header(const char* request, const char* name) {   // case-insensitive, value start
  const size_t n = strlen(name);
  for (const char* line = strstr(request, "\r\n"); line && line[2]; line = strstr(line + 2, "\r\n")) {
    if (!strncasecmp(line + 2, name, n) && line[2 + n] == ':') {
      const char* v = line + 3 + n;
      while (*v == ' ') ++v;
      return v;
    }
  }
  return nullptr;
}
bool authorized(const char* request, const char* query) {
  const char* q = query ? strstr(query, "token=") : nullptr;
  if (q && !strncmp(q + 6, s_token, 32) && (q[38] == 0 || q[38] == '&' || q[38] == ' ')) return true;
  const char* auth = header(request, "Authorization");
  return auth && !strncmp(auth, "Bearer ", 7) && !strncmp(auth + 7, s_token, 32) &&
         (auth[39] == '\r' || auth[39] == 0);
}
Item* findItem(const char* name, size_t len) {
  for (size_t i = 0; i < s_count; ++i)
    if (strlen(s_items[i].name) == len && !strncmp(s_items[i].name, name, len)) return &s_items[i];
  return nullptr;
}

void markActivity() { s_lastByteMs.store(millis() | 1u); }   // any request or byte

void finishDone(Item& item, bool match) {
  item.verified = item.verified || match;
  JsonDocument ev;
  ev["ev"] = "ap.done"; ev["id"] = item.name; ev["match"] = match;
  pushDoc(ev);
  Serial.printf("[hotspot] done %s match=%u\n", item.name, match ? 1u : 0u);
  bool all = true, pending = false;
  for (size_t i = 0; i < s_count; ++i) { all = all && s_items[i].verified; pending = pending || s_items[i].donePending; }
  s_donePending.store(pending);
  if (all) s_allDone.store(true);
}
void resolveDone(Item& item) {
  item.donePending = false;
  finishDone(item, !strcmp(item.claimed, item.sha));
}

void handleRequest() {
  markActivity();
  char* req = s_req;
  char* lineEnd = strstr(req, "\r\n");
  if (!lineEnd) { simpleReply(400, "Bad Request", "{\"error\":\"request\"}"); return; }
  *lineEnd = 0;
  char method[8] = "", target[160] = "";
  if (sscanf(req, "%7s %159s", method, target) != 2) { *lineEnd = '\r'; simpleReply(400, "Bad Request", "{\"error\":\"request\"}"); return; }
  *lineEnd = '\r';
  char* query = strchr(target, '?');
  if (query) *query++ = 0;
  if (!authorized(req, query)) { simpleReply(401, "Unauthorized", "{\"error\":\"token\"}"); return; }

  const bool get = !strcmp(method, "GET"), head = !strcmp(method, "HEAD");
  if (get && !strcmp(target, "/items")) {
    // The phone polls this over the hotspot: BLE is down while it is joined.
    JsonDocument doc;
    JsonArray items = doc["items"].to<JsonArray>();
    for (size_t i = 0; i < s_count; ++i) {
      JsonObject o = items.add<JsonObject>();
      o["id"] = s_items[i].name; o["size"] = s_items[i].size;
      if (hashed(i)) o["sha256"] = s_items[i].sha; else o["sha256"] = nullptr;
      o["verified"] = s_items[i].verified; o["pending"] = s_items[i].donePending;
    }
    char body[640];
    const size_t len = serializeJson(doc, body, sizeof(body));
    if (len >= sizeof(body)) { simpleReply(500, "Internal Server Error", "{\"error\":\"items\"}"); return; }
    char head[160];
    const int n = snprintf(head, sizeof(head),
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
        (unsigned)len);
    if (sendAll(head, size_t(n))) (void)sendAll(body, len);
    closeClient();
    return;
  }
  if ((get || head) && !strncmp(target, "/v/", 3)) {
    Item* item = findItem(target + 3, strlen(target + 3));
    if (!item) { simpleReply(404, "Not Found", "{\"error\":\"id\"}"); return; }
    size_t start = 0, end = item->size ? item->size - 1 : 0;
    bool partial = false;
    if (const char* range = header(req, "Range")) {
      unsigned long a = 0, b = 0;
      const int got = sscanf(range, "bytes=%lu-%lu", &a, &b);
      if (got >= 1) {
        if (a >= item->size) {
          char head416[160];
          const int n = snprintf(head416, sizeof(head416),
              "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%lu\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
              (unsigned long)item->size);
          (void)sendAll(head416, size_t(n)); closeClient(); return;
        }
        start = a; if (got == 2 && b < end) end = b;
        partial = true;
      }
    }
    const size_t length = item->size ? end - start + 1 : 0;
    char head200[384];
    int n = partial
        ? snprintf(head200, sizeof(head200), "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %u-%u/%lu\r\n",
                   (unsigned)start, (unsigned)end, (unsigned long)item->size)
        : snprintf(head200, sizeof(head200), "HTTP/1.1 200 OK\r\n");
    // ETag (the sha256) only once the hash is final; GET never waits for it.
    char etag[80] = "";
    if (hashed(size_t(item - s_items))) snprintf(etag, sizeof(etag), "ETag: \"%s\"\r\n", item->sha);
    n += snprintf(head200 + n, sizeof(head200) - n,
        "Content-Type: video/x-msvideo\r\nContent-Length: %u\r\nAccept-Ranges: bytes\r\n%sConnection: close\r\n\r\n",
        (unsigned)length, etag);
    if (!sendAll(head200, size_t(n)) || head || !length) { closeClient(); return; }
    s_file = hal::sd::StreamReader{};
    if (!hal::sd::openStream(item->path, &s_file) || !hal::sd::seekStream(&s_file, start)) { closeClient(); return; }
    s_fileOpen = true;
    s_remaining = length;
    s_reply = Reply::Body;
    s_bodyLen = length; s_bodySent = 0; s_bodyStartedMs = millis(); s_bodyReadUs = 0;
    snprintf(s_bodyName, sizeof(s_bodyName), "%s", item->name);
    Serial.printf("[hotspot] GET %s range=%u-%u\n", item->name, (unsigned)start, (unsigned)end);
    return;
  }
  if (!strcmp(method, "POST") && !strcmp(target, "/done")) {
    const char* body = strstr(req, "\r\n\r\n");
    JsonDocument doc;
    if (!body || deserializeJson(doc, body + 4) != DeserializationError::Ok || !doc["id"].is<const char*>()) {
      simpleReply(400, "Bad Request", "{\"error\":\"body\"}"); return;
    }
    Item* item = findItem(doc["id"].as<const char*>(), strlen(doc["id"].as<const char*>()));
    if (!item) { simpleReply(404, "Not Found", "{\"error\":\"id\"}"); return; }
    if (!hashed(size_t(item - s_items))) {
      // Ours is still being computed: keep the phone's and decide when it is final.
      snprintf(item->claimed, sizeof(item->claimed), "%s", doc["sha256"] | "");
      item->donePending = true;
      s_donePending.store(true);
      simpleReply(202, "Accepted", "{\"ok\":true,\"pending\":true}");
      Serial.printf("[hotspot] done %s pending hash\n", item->name);
      return;
    }
    const bool match = !strcmp(doc["sha256"] | "", item->sha);
    simpleReply(200, "OK", match ? "{\"ok\":true,\"match\":true}" : "{\"ok\":true,\"match\":false}");
    finishDone(*item, match);
    return;
  }
  simpleReply(404, "Not Found", "{\"error\":\"path\"}");
}

// Streams up to ~32 KB of the current body per call.
void pumpBody(uint32_t now) {
  for (int i = 0; i < 8 && s_reply == Reply::Body; ++i) {
    if (!s_pendingLen) {
      if (!s_remaining) { closeClient(); return; }
      const size_t want = s_remaining < kIoBytes ? s_remaining : kIoBytes;
      const uint32_t readAt = micros();
      const size_t got = hal::sd::readStream(&s_file, s_io, want);
      s_bodyReadUs += micros() - readAt;
      if (!got) { closeClient(); return; }
      s_pendingOff = 0; s_pendingLen = got; s_remaining -= got;
    }
    const int w = lwip_send(s_client, s_io + s_pendingOff, s_pendingLen, MSG_DONTWAIT);
    if (w > 0) {
      s_pendingOff += size_t(w); s_pendingLen -= size_t(w);
      s_bytesServed.fetch_add(uint32_t(w));
      s_bodySent += size_t(w);
      s_lastByteMs.store(now | 1u);   // activity
      continue;
    }
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    closeClient();   // peer gone; it resumes with Range
    return;
  }
}

void httpStep(uint32_t now) {
  if (s_listen < 0 && !openHttp()) return;
  if (s_client < 0) {
    sockaddr_in peer = {};
    socklen_t len = sizeof(peer);
    const int fd = lwip_accept(s_listen, reinterpret_cast<sockaddr*>(&peer), &len);
    if (fd < 0) return;
    lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    s_client = fd; s_reqLen = 0; s_reqStarted = now;
  }
  if (s_reply == Reply::Body) { pumpBody(now); return; }
  // Read the request head (and a small body for POST).
  const int r = lwip_recv(s_client, s_req + s_reqLen, kReqBytes - 1 - s_reqLen, MSG_DONTWAIT);
  if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) { closeClient(); return; }
  if (r > 0) { s_reqLen += size_t(r); s_req[s_reqLen] = 0; }
  const char* end = strstr(s_req, "\r\n\r\n");
  if (end) {
    size_t need = size_t(end - s_req) + 4;
    if (const char* cl = header(s_req, "Content-Length")) need += size_t(strtoul(cl, nullptr, 10));
    if (s_reqLen >= need || s_reqLen >= kReqBytes - 1) { handleRequest(); return; }
  }
  if (s_reqLen >= kReqBytes - 1 || now - s_reqStarted > 5000) simpleReply(400, "Bad Request", "{\"error\":\"request\"}");
}

// Internal RAM at the session's edges: the hotspot must hand back what it took.
size_t s_largestAtStart = 0, s_freeAtStart = 0;
void logInternal(const char* where) {
  Serial.printf("[hotspot] internal %s: free=%u largest=%u (start: free=%u largest=%u)\n", where,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)s_freeAtStart, (unsigned)s_largestAtStart);
}

// ---- UI task: rollback ------------------------------------------------------------
void finishRollback() {
  if (s_radioUp) {
    hal::wifi::stopHotspot();
    s_radioUp = false;
    hal::ble::setSuspended(false);
    if (!strcmp(s_reason, "sleep")) {
      // Sleep owns the radios from here: it parks BLE (reserving the controller
      // block) and restores BLE, then STA, on wake. Restarting them now would
      // let Wi-Fi take the block BLE needs after wake.
      Serial.println("[hotspot] rollback: AP off; BLE and STA left to the sleep/wake path");
    } else {
      const bool ble = hal::ble::init(BLE_DEVICE_NAME);
      hal::wifi::scheduleRestore();
      Serial.printf("[hotspot] rollback: AP off, BLE %s, STA restore scheduled\n", ble ? "advertising" : "unavailable");
    }
  } else {
    hal::ble::setSuspended(false);
  }
  JsonDocument ev;
  ev["ev"] = "ap.stopped"; ev["reason"] = s_reason; ev["bytes"] = s_bytesServed.load();
  JsonArray verified = ev["verified"].to<JsonArray>();
  for (size_t i = 0; i < s_count; ++i) if (s_items[i].verified) verified.add(s_items[i].name);
  pushDoc(ev);
  Serial.printf("[hotspot] stopped reason=%s bytes=%lu\n", s_reason, (unsigned long)s_bytesServed.load());
  logInternal("after teardown");
  memset(s_pass, 0, sizeof(s_pass));
  memset(s_token, 0, sizeof(s_token));
  setState(State::Idle);
}
void beginStop(const char* reason, uint32_t now) {
  const State st = state();
  if (st == State::Idle || st == State::Stopping) return;
  snprintf(s_reason, sizeof(s_reason), "%s", reason ? reason : "cancel");
  s_stopAt = now;
  setState(State::Stopping);   // net task closes HTTP and acknowledges
}

bool batteryOk(int floor = 20) {
  if (s_batteryOverride >= 0) return s_batteryOverride >= floor;
  const auto power = hal::power::read();
  return hal::power::charging(power) || (hal::power::batterySocKnown(power) && power.battery_percent >= floor);
}

// Per-pairing password (UI task, from ap.start over the encrypted link): reuse
// the stored one while the phone bond count is the one it was created with;
// otherwise (first session, unpair, a new pairing) create one from the
// hardware RNG and store it. Without a bonded phone there is nothing to pair
// with, so the caller falls back to a per-session password. Never logged.
bool pairingPassword(char* out, size_t cap, const char* alphabet) {
  char set[17] = "", storedSet[17] = "";
  const bool known = hal::ble::bondSetFingerprint(set);
  const int bonds = hal::ble::bondCount();
  const bool had = core::secrets::hotspotPassword(out, cap, storedSet);
  if (had && (!known || !strcmp(storedSet, set))) {
    Serial.println("[hotspot] password: per pairing (reused)");
    return true;
  }
  out[0] = 0;
  if (!known || bonds <= 0) {
    if (had && known) (void)core::secrets::clearHotspotPassword();   // unpaired: the next pairing gets a new one
    return false;
  }
  randomText(out, 20, alphabet);
  const bool saved = core::secrets::setHotspotPassword(out, set);
  Serial.printf("[hotspot] password: per pairing (new, bonds=%d, saved=%u)\n", bonds, saved ? 1u : 0u);
  return true;   // used for this session even if saving failed (next session makes a new one)
}

// A hash the Wi-Fi video upload already stored (its resume record) is reused
// only when the file still has that record's size and the queue's recorded
// size and mtime. A stale one can only make the phone's check fail, never pass.
bool reuseJournalHash(Item& item, uint32_t modified) {
  static services::outbox::VideoResumeData resume;   // UI task only
  static services::outbox::Entry entry;
  if (services::outbox::getVideoResume(item.name, resume) != services::outbox::ResumeRead::Ok) return false;
  if (resume.mediaBytes != item.size || strlen(resume.sha256) != 64) return false;
  if (!services::outbox::findByPath(item.path, entry)) return false;
  if (entry.fileSize != item.size || entry.fileModified != modified || !modified) return false;
  snprintf(item.sha, sizeof(item.sha), "%s", resume.sha256);
  item.reused = true;
  return true;
}

}  // namespace

const char* startResultName(StartResult r) {
  switch (r) {
    case StartResult::Accepted: return "accepted";
    case StartResult::Busy: return "busy";
    case StartResult::Invalid: return "invalid";
    case StartResult::NotFound: return "not_found";
    case StartResult::LowBattery: return "battery";
    case StartResult::Memory: return "memory";
    default: return "unavailable";
  }
}

StartResult start(const char* const* ids, size_t count, bool blocked, const char** reason,
                  bool testFixturesOnly) {
  if (reason) *reason = "";
  if (state() != State::Idle) return StartResult::Busy;
  if (blocked) { if (reason) *reason = "busy"; return StartResult::Busy; }
  if (count > kMaxItems) return StartResult::Invalid;
  if (!batteryOk()) return StartResult::LowBattery;
  if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 16 * 1024 ||
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 32 * 1024) return StartResult::Memory;
  if (!s_events) s_events = static_cast<char(*)[kEventBytes]>(heap_caps_calloc(kEventSlots, kEventBytes,
                                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!s_io) s_io = static_cast<uint8_t*>(heap_caps_malloc(kIoBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!s_hashIo) s_hashIo = static_cast<uint8_t*>(heap_caps_malloc(kIoBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!s_req) s_req = static_cast<char*>(heap_caps_malloc(kReqBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!s_events || !s_io || !s_hashIo || !s_req) return StartResult::Memory;

  // Items: the named files, or the newest videos.
  char names[kMaxItems][24] = {};
  size_t n = 0;
  if (count) {
    for (size_t i = 0; i < count; ++i) {
      if (!ids[i] || !ids[i][0] || strlen(ids[i]) >= sizeof(names[0]) || strchr(ids[i], '/') || strstr(ids[i], ".."))
        return StartResult::Invalid;
      if (testFixturesOnly && strncmp(ids[i], "test-", 5) != 0) {
        if (reason) *reason = "test_backend";
        return StartResult::Invalid;
      }
      snprintf(names[n++], sizeof(names[0]), "%s", ids[i]);
    }
  } else {
    // listFiles writes "/videos/<name>": 24 bytes truncated VID_xxxxxxxx.avi.
    static char listed[16][48];
    const int found = hal::sd::listFiles("/videos", ".avi", &listed[0][0], 16, 48);
    for (int i = found - 1; i >= 0 && n < kMaxItems; --i) {
      const char* base = strrchr(listed[i], '/');
      base = base ? base + 1 : listed[i];
      if (testFixturesOnly && strncmp(base, "test-", 5) != 0) continue;   // never user videos
      snprintf(names[n++], sizeof(names[0]), "%s", base);
    }
  }
  if (!n) return StartResult::NotFound;
  uint32_t reusedMask = 0;
  for (size_t i = 0; i < n; ++i) {
    Item& item = s_items[i];
    item = Item{};
    snprintf(item.name, sizeof(item.name), "%s", names[i]);
    snprintf(item.path, sizeof(item.path), "/videos/%s", names[i]);
    size_t bytes = 0; uint32_t modified = 0;
    if (!hal::sd::fileInfo(item.path, bytes, modified)) return StartResult::NotFound;
    item.size = uint32_t(bytes);
    if (reuseJournalHash(item, modified)) reusedMask |= 1u << i;
  }
  s_count = n;
  uint64_t totalBytes = 0;
  for (size_t i = 0; i < n; ++i) totalBytes += s_items[i].size;
  const uint64_t cap = uint64_t(s_joinMs) + 60000u + totalBytes / 100u;   // 100 KB/s ~ 100 B/ms
  s_capMs = cap > kSessionCapMaxMs ? kSessionCapMaxMs : uint32_t(cap);
  s_hashedMask.store(reusedMask, std::memory_order_release);
  s_donePending.store(false);
  snprintf(s_ssid, sizeof(s_ssid), "%s", hal::ble::advertisedName());
  // Alphanumeric without look-alikes (no I, O, l, 0, 1), 20 characters.
  static const char kPassAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
  if (!s_passStable || !pairingPassword(s_pass, sizeof(s_pass), kPassAlphabet)) randomText(s_pass, 20, kPassAlphabet);
  randomText(s_token, 32, "0123456789abcdef");
  s_reason[0] = 0;
  s_hashIndex = 0;
  if (s_hashOpen) { hal::sd::closeStream(&s_hashReader); mbedtls_sha256_free(&s_sha); s_hashOpen = false; }
  s_clientSeen = false; s_radioUp = false;
  s_startedAt = millis(); s_radioAt = s_readyAt = s_clientAt = s_goneAt = s_stopAt = 0;
  s_httpOpen.store(false); s_netClosed.store(false); s_allDone.store(false); s_hashFailed.store(false);
  s_lastByteMs.store(0); s_bytesServed.store(0);
  setState(State::Starting);
  s_batteryCheckedAt = millis();
  s_freeAtStart = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  s_largestAtStart = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  logInternal("before ap.start");
  Serial.printf("[hotspot] start items=%u bytes=%llu cap_s=%lu reused_hashes=%u\n", (unsigned)n,
                (unsigned long long)totalBytes, (unsigned long)(s_capMs / 1000u), (unsigned)__builtin_popcount(reusedMask));
  return StartResult::Accepted;
}

void cancel(const char* reason) { beginStop(reason ? reason : "cancel", millis()); }
bool active() { return state() != State::Idle; }
bool stopNow(const char* reason, uint32_t waitMs) {
  if (!active()) return true;
  beginStop(reason, millis());
  const uint32_t started = millis();
  while (active() && millis() - started < waitMs) {
    serviceUi(millis());
    vTaskDelay(pdMS_TO_TICKS(10));   // the net task closes HTTP meanwhile
  }
  return !active();
}
void setBatteryOverrideForTest(int percent) { s_batteryOverride = percent; }
void setWpa3ForTest(bool wpa3) { s_wpa3 = wpa3; }
void setJoinTimeoutForTest(uint32_t ms) { s_joinMs = ms; }
void setStablePasswordForTest(bool stable) { s_passStable = stable; }
bool stablePasswordForTest() { return s_passStable; }

void serviceUi(uint32_t now) {
  switch (state()) {
    case State::Idle:
      return;
    case State::Starting: {
      // STA off (BLE kept: the phone session flag is set while active()), AP up.
      hal::wifi::stop();
      if (!hal::wifi::startHotspot(s_ssid, s_pass, s_wpa3)) {
        s_radioUp = true;   // roll the driver back the same way
        beginStop("ap_failed", now);
        return;
      }
      s_radioUp = true;
      s_radioAt = now;
      setState(State::RadioUp);
      return;
    }
    case State::RadioUp: {
      if (!s_httpOpen.load()) {
        if (now - s_radioAt > kHttpUpMs) beginStop("http_timeout", now);
        return;
      }
      JsonDocument ev;
      ev["ev"] = "ap.ready";
      ev["ssid"] = s_ssid; ev["pass"] = s_pass;
      ev["ip"] = WiFi.softAPIP().toString(); ev["port"] = 80; ev["token"] = s_token;
      JsonArray items = ev["items"].to<JsonArray>();
      for (size_t i = 0; i < s_count; ++i) {
        JsonObject o = items.add<JsonObject>();
        o["id"] = s_items[i].name; o["name"] = s_items[i].name; o["size"] = s_items[i].size;
        if (hashed(i)) o["sha256"] = s_items[i].sha; else o["sha256"] = nullptr;   // ev:ap.item follows
        o["mime"] = "video/x-msvideo";
      }
      pushDoc(ev);
      for (size_t i = 0; i < s_count; ++i) {
        if (!hashed(i)) continue;   // journal hashes: announce like computed ones
        JsonDocument item;
        item["ev"] = "ap.item"; item["id"] = s_items[i].name; item["size"] = s_items[i].size;
        item["sha256"] = s_items[i].sha;
        pushDoc(item);
      }
      s_readyAt = now;
      setState(State::Serving);
      Serial.printf("[hotspot] ready ssid=%s items=%u after=%lu ms\n", s_ssid, (unsigned)s_count,
                    (unsigned long)(now - s_startedAt));
      logInternal("AP up");
      return;
    }
    case State::Serving: {
      const uint8_t clients = hal::wifi::getAPClientCount();
      if (clients && !s_clientSeen) {
        s_clientSeen = true;
        s_clientAt = now;
        // One radio at a time with a client: drop the BLE link and advertising.
        hal::ble::setSuspended(true);
        hal::ble::suspend();
        pushEvent("{\"ev\":\"ap.client\"}");
        Serial.printf("[hotspot] client joined after %lu ms; BLE suspended\n", (unsigned long)(now - s_readyAt));
      }
      if (s_allDone.load()) { beginStop("done", now); return; }
      if (s_hashFailed.load()) { beginStop("read_failed", now); return; }
      if (!s_clientSeen && now - s_readyAt > s_joinMs) { beginStop("join_timeout", now); return; }
      if (s_clientSeen) {
        if (!clients) {
          if (!s_goneAt) s_goneAt = now ? now : 1u;
          else if (now - s_goneAt > kGoneMs) { beginStop("client_gone", now); return; }
        } else {
          s_goneAt = 0;
        }
        const uint32_t last = s_lastByteMs.load();
        const uint32_t since = last && int32_t(last - s_clientAt) > 0 ? last : s_clientAt;
        // Requests count as activity (the phone polls /items); a /done that
        // waits for our hash is not a stall.
        if (!s_donePending.load() && int32_t(now - since) > int32_t(kStallMs)) { beginStop("stall", now); return; }
      }
      if (now - s_batteryCheckedAt >= kBatteryCheckMs) {
        s_batteryCheckedAt = now;
        if (!batteryOk(kSessionBatteryFloor)) { beginStop("battery", now); return; }
      }
      if (now - s_startedAt > s_capMs) beginStop("timeout", now);
      return;
    }
    case State::Stopping:
      if (s_netClosed.load() || now - s_stopAt > kNetCloseWaitMs) finishRollback();
      return;
  }
}

uint32_t serviceNet(uint32_t now) {
  const State st = state();
  if (st == State::Idle) return 200;
  if (st == State::Stopping) {
    if (!s_netClosed.load()) { closeHttp(); s_netClosed.store(true); }
    return 20;
  }
  if (st == State::RadioUp || st == State::Serving) {
    httpStep(now);
    // Hash only after ap.ready (Serving), so ev:ap.item never precedes it; a
    // body in flight gets most of the SD time.
    if (st == State::Serving && hashPending()) hashStep(s_reply == Reply::Body ? 1 : 4);
    return s_reply == Reply::Body || (st == State::Serving && hashPending()) ? 1 : 5;
  }
  return 20;
}

bool takeEvent(char* out, size_t capacity) {
  if (!s_events || !out || !capacity) return false;
  portENTER_CRITICAL(&s_eventMux);
  if (!s_eventCount) { portEXIT_CRITICAL(&s_eventMux); return false; }
  const char* slot = s_events[s_eventHead];
  const size_t n = strnlen(slot, kEventBytes);
  const bool fits = n < capacity;
  if (fits) { memcpy(out, slot, n); out[n] = 0; }
  s_eventHead = (s_eventHead + 1) % kEventSlots; --s_eventCount;
  portEXIT_CRITICAL(&s_eventMux);
  return fits;
}

}}  // namespace services::video_hotspot
