#include "services/app_http.h"
#include "core/memory.h"
/**
 * @file sync.cpp
 * @brief Install persistent Lua packages through the existing widget worker.
 *
 * Counterpart of the server's /api/device-widgets endpoints (kami2 branch
 * feature-device-widgets). v1 is deliberately simple: re-fetch every widget
 * on each sync rather than diffing updated_at. Unchanged packages are a no-op
 * in the persistent store. Bodies and work admission remain bounded.
 */

#include "widgets/sync.h"
#include "widgets/storage.h"
#include "services/custom_apps.h"
#include "core/health_policy.h"
#include "core/bounded_json_memory.h"
#include "config/backend_host.h"
#include <esp_heap_caps.h>

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include "hal/hal_wifi.h"
#include "services/tls_trust.h"
#include "services/watchdog_client.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdio.h>
#include <atomic>
#include <new>
#include <mbedtls/sha256.h>

#include "services/agent_transport.h"
#include "services/muni_transit.h"
#include "services/agent_coordination.h"
#include "services/background_network.h"
#include "services/net_actor.h"
#include "core/secrets.h"
#include "core/watchdog.h"
#include "hal/hal_sd.h"
#include "hal/hal_wifi.h"

namespace widgets {
namespace sync {

namespace {

constexpr char kManifestPath[] = "/api/device-widgets";
constexpr size_t kMaxScriptBytes = 32u * 1024u;  // matches lua_app load cap
constexpr size_t kMaxDataBytes   = 8u * 1024u;   // matches lua_app data cap

// How often the poll task wakes up to check for new/updated widgets.
constexpr uint32_t kPollIntervalMs = 30000u;

// Cross-core notification: written by net_task (Core 0), read by ui_task.
static std::atomic<bool> s_syncNotify{false};
static services::background_network::PeriodicWork s_periodicWork;
static std::atomic<bool> s_pollingEnabled{false};
static std::atomic<bool> s_pauseRequested{false};
static std::atomic<bool> s_inStep{false};
static uint32_t s_lastManifestCheckMs = 0;
static uint32_t s_lastHash = 0;
static bool s_loggedAgentWait = false;

template<typename T>
struct PsramScratch {
    T* ptr = nullptr;
    PsramScratch() {
        void* mem = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!mem) mem = malloc(sizeof(T));
        if (mem) ptr = new (mem) T();
    }
    ~PsramScratch() { if (ptr) { ptr->~T(); heap_caps_free(ptr); } }
    PsramScratch(const PsramScratch&) = delete;
    PsramScratch& operator=(const PsramScratch&) = delete;
    T* operator->() { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

bool pollPausePending() {
    return s_pauseRequested.load(std::memory_order_acquire) ||
           services::net_actor::backgroundPauseRequested() ||
           widgets::storage::cancelRequested();
}

void setErr(char* errOut, size_t errLen, const char* msg) {
    if (errOut && errLen > 0) snprintf(errOut, errLen, "%s", msg);
}

// djb2 hash over a byte buffer — fast and good enough to detect manifest changes.
static uint32_t djb2(const char* s, size_t len) {
    uint32_t h = 5381u;
    for (size_t i = 0; i < len; ++i) h = h * 33u ^ (uint8_t)s[i];
    return h;
}

// A bounded sink also handles chunked HTTP bodies through HTTPClient's decoder.
// Reject oversize responses while streaming, before allocating an unbounded String.
class Body : public Stream {
public:
    explicit Body(size_t limit,services::custom_apps::Cancel cancel=nullptr,bool progress=false):progress_(progress),cancel_(cancel),started_(millis()),limit_(limit),bytes_(static_cast<char*>(heap_caps_malloc(limit+1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT))){}
    ~Body(){heap_caps_free(bytes_);}
    size_t write(uint8_t c) override {return write(&c,1);}
    size_t write(const uint8_t* p,size_t n) override {
        core::watchdog::feed();
        if((cancel_&&cancel_())||uint32_t(millis()-started_)>30000u||!bytes_)return 0;
        if(n>limit_-size_){overflow_=true;return 0;}memcpy(bytes_+size_,p,n);size_+=n;bytes_[size_]=0;if(progress_)widgets::storage::reportDownloadProgress(size_,total_);return n;
    }
    int available() override{return 0;}int read() override{return -1;}int peek() override{return -1;}void flush() override{}
    bool receive(HTTPClient& http){const int expected=http.getSize();total_=expected>0?size_t(expected):0;if(progress_)widgets::storage::reportDownloadProgress(0,total_);if(expected>int(limit_)){overflow_=true;return false;}if(!bytes_)return false;const int received=http.writeToStream(this);return received>0&&size_t(received)==size_&&(expected<0||size_t(expected)==size_)&&!(cancel_&&cancel_());}
    void reset(){total_=0;if(progress_)widgets::storage::reportDownloadProgress(0,0);size_=0;started_=millis();overflow_=false;if(bytes_)bytes_[0]=0;}
    bool ready() const{return bytes_!=nullptr;}
    bool overflowed() const{return overflow_;}
    const char* data() const{return bytes_;}size_t size() const{return size_;}
private:bool progress_;size_t total_=0;services::custom_apps::Cancel cancel_;uint32_t started_;size_t limit_,size_=0;char* bytes_;bool overflow_=false;
};
static uint32_t fetchManifestHash() {
    if (!hal::wifi::connected()) return 0;
    const auto config = core::secrets::backendConfig();
    struct HashIo {
        services::WatchdogClient<WiFiClient> plain{5000u, 20000u, pollPausePending};
        services::WatchdogClient<WiFiClientSecure> secure{5000u, 20000u, pollPausePending};
        HTTPClient http;
    };
    PsramScratch<HashIo> io;
    if (!io) return 0;
    io->secure.useRootBundle();
    io->secure.setHandshakeTimeout(8);
    WiFiClient& transport = strncmp(config.url, "https://", 8) == 0
                                ? static_cast<WiFiClient&>(io->secure) : io->plain;
    io->http.setConnectTimeout(4000);
    io->http.setTimeout(5000);
    io->http.begin(transport, String(config.url) + kManifestPath);
    io->http.addHeader("X-Api-Key", config.apiKey);
    core::watchdog::feed();
    const int code = io->http.GET();
    core::watchdog::feed();
    if (code != 200) { io->http.end(); return 0; }
    Body payload(64u*1024u, pollPausePending);const bool ok=payload.receive(io->http);io->http.end();
    core::watchdog::feed();
    if(!ok)return 0;
    return djb2(payload.data(),payload.size());
}

static void yieldBetweenRequests() {
    core::watchdog::feed();
    vTaskDelay(pdMS_TO_TICKS(20));
    core::watchdog::feed();
}

static services::custom_apps::Result publicGet(const char* url,Body& body,
        services::custom_apps::Cancel cancel){
    namespace apps=services::custom_apps;
    if(!body.ready())return apps::Result::NoMemory;
    struct PubIo { WiFiClientSecure secure; HTTPClient http; };
    for(unsigned attempt=0;attempt<2;++attempt){
        if(cancel&&cancel())return apps::Result::Cancelled;
        if(!hal::wifi::connected())return apps::Result::Network;
        body.reset();int code=0;bool ok=false;
        Serial.printf("[app-store] GET attempt=%u internal=%u largest=%u\n",attempt+1,
            unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)),
            unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)));
        {
            PsramScratch<PubIo> io;
            if(!io)return apps::Result::NoMemory;
            services::tls::useRootBundle(io->secure);io->secure.setHandshakeTimeout(8);
            io->http.setConnectTimeout(4000);io->http.setTimeout(5000);
            io->http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
            if(!io->http.begin(io->secure,url))return apps::Result::Network;
            io->http.addHeader("X-Kami-App-Protocol","2");
#ifdef ORIGAMI_NATIVE_APPS
            io->http.addHeader("X-Kami-Native-HTTP","1");
            io->http.addHeader("X-Kami-Local-Play","1");
            io->http.addHeader("X-Kami-Catalog-Services","1");
#endif
            core::watchdog::feed();
            code=io->http.GET();
            core::watchdog::feed();
            ok=code==200&&body.receive(io->http);io->http.end();io->secure.stop();
            core::watchdog::feed();
        }
        if(cancel&&cancel())return apps::Result::Cancelled;
        if(ok)return apps::Result::Ok;
        if(code==426)return apps::Result::Incompatible;
        if(code==404 || code==410)return apps::Result::Missing;
        Serial.printf("[app-store] GET failed status=%d bytes=%u attempt=%u\n",code,unsigned(body.size()),attempt+1);
        const bool transient=code<0||code==408||code==429||code==500||code==502||code==503||code==504||code==200;
        if(body.overflowed())return apps::Result::Invalid;
        if(!transient||attempt==1)return apps::Result::Network;
        yieldBetweenRequests();
    }
    return apps::Result::Network;
}

static bool safeRemoteId(const char* id){if(!id||!id[0]||strlen(id)>79)return false;
    for(const char* p=id;*p;++p)if(!((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||*p=='-'||*p=='_'))return false;
    return true;
}
// Worker-only. Caller owns TLS lifetime and periodic admission. Account-bound
// cloud namespace cannot overwrite local or legacy files, regardless of slug.
// `http` is the caller's one HTTPClient for the whole batch: a fresh client has
// an empty host, and HTTPClient::begin treats that as a host switch and drops
// the kept-alive socket, so every request paid a full TLS handshake (~4 s of
// certificate verification against staging's P-384 chain).
static bool fetchAndWriteWidget(const core::secrets::BackendConfig& config, HTTPClient& http, WiFiClient& transport,
                                const char* id, const char* slug, services::custom_apps::Identity* installed=nullptr) {
    namespace apps=services::custom_apps;
    if(!safeRemoteId(id)||!slug||!slug[0]||strlen(slug)>48)return false;
    const auto request=core::secrets::backendRequest();
    if(strcmp(request.backend.url,config.url)||strcmp(request.backend.apiKey,config.apiKey))return false;
    apps::Identity identity;identity.medium=hal::sd::mounted()?apps::Medium::Sd:apps::Medium::Flash;
    char digest[65];
    if(!apps::accountOrigin(config.url,config.apiKey,identity.origin)||!apps::accountOrigin(id,"app-id",digest))return false;
    memcpy(identity.id,digest,31);identity.id[31]=0;
    const String base(config.url);
    http.setReuse(true);http.setConnectTimeout(4000);
    http.begin(transport,base+kManifestPath+"/"+id+"/main.lua");http.addHeader("X-Api-Key",config.apiKey);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    const uint32_t t0=millis();Serial.printf("[widget-sync] fetch %s slug=%s\n",id,slug);
#endif
    core::watchdog::feed();
    Body source(kMaxScriptBytes, pollPausePending);const int sourceCode=http.GET();const bool sourceOk=sourceCode==200 && source.receive(http);http.end();
    core::watchdog::feed();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    Serial.printf("[widget-sync] main.lua code=%d ok=%u bytes=%u ms=%lu\n",sourceCode,sourceOk,(unsigned)source.size(),(unsigned long)(millis()-t0));
#endif
    yieldBetweenRequests();if(!sourceOk||pollPausePending())return false;
    http.begin(transport,base+kManifestPath+"/"+id+"/data.json");http.addHeader("X-Api-Key",config.apiKey);
    Body data(kMaxDataBytes, pollPausePending);const int code=http.GET();
    const bool dataOk=code==404 || (code==200&&data.receive(http));http.end();
    core::watchdog::feed();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    Serial.printf("[widget-sync] data.json code=%d ok=%u ms=%lu\n",code,dataOk,(unsigned long)(millis()-t0));
#endif
    yieldBetweenRequests();if(!dataOk||pollPausePending())return false;
    apps::Package package;
    auto result=apps::pack(identity.id,slug,"cloud",source.data(),source.size(),code==200?data.data():nullptr,code==200?data.size():0,package);
    if(result==apps::Result::Ok)result=widgets::storage::validateLua(package.bytes,package.size);
    // Revision and account checks guard stale response publication. Identity is
    // account-bound even if a setter races immediately after this comparison.
    if(core::secrets::backendRequest().revision!=request.revision)return false;
    if(result==apps::Result::Ok)result=apps::install(identity,package.bytes,package.size,pollPausePending);
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    Serial.printf("[widget-sync] install %s result=%s ms=%lu\n",slug,apps::resultName(result),(unsigned long)(millis()-t0));
#endif
    if(result!=apps::Result::Ok){Serial.printf("[widget-sync] install %s\n",apps::resultName(result));return false;}
    if(installed)*installed=identity;return true;
}

// Single-actor step driven exclusively by net_task (retires standalone widget_poll task).
static bool stepImpl(uint32_t now) {
    if (s_pauseRequested.load(std::memory_order_acquire) ||
        services::net_actor::backgroundPauseRequested()) {
        return false;
    }

    struct StepGuard {
        StepGuard() { s_inStep.store(true, std::memory_order_seq_cst); }
        ~StepGuard() {
            s_periodicWork.release();
            s_inStep.store(false, std::memory_order_seq_cst);
        }
    } stepGuard;
    // Dekker fence: ordered against suspendPolling()'s s_pauseRequested=true + s_inStep load.
    if (s_pauseRequested.load(std::memory_order_seq_cst) ||
        services::net_actor::backgroundPauseRequested()) {
        return false;
    }
    services::agent_coordination::BackgroundIoScope bgIoScope;

    // 1. Foreground app store / phone-link storage installs (highest widget priority).
    if (widgets::storage::pending()) {
        if (!core::health::backgroundPolicy().allowUploads) return false;
        services::agent_coordination::TransportPause reconnectPause;
        if ((widgets::storage::networkPending() || !services::background_network::PeriodicWork::hasTlsDmaFloor()) &&
            hal::wifi::connected()) {
            if (services::agent_coordination::isSessionActive() || !reconnectPause.acquire(1000)) {
                return false;
            }
            if (pollPausePending() || services::agent_coordination::isSessionActive()) return false;
        }
        const bool network = widgets::storage::networkPending();
        if (!s_periodicWork.tryEnter(network, network)) {
            static uint32_t logged=0;
            if(uint32_t(millis()-logged)>10000){logged=millis();core::memory::logSnapshot("widget-storage-admission");}
            return false;
        }
        widgets::storage::process(pollPausePending);
        reconnectPause.release();
        s_periodicWork.release();
        core::watchdog::feed();
        return true;
    }

    if (!core::health::backgroundPolicy().allowUploads || !hal::wifi::connected()) return false;
    // A development test backend must not install its account's widgets onto
    // the user's device (like uploads). Local storage jobs above still run.
    if (core::secrets::testBackendOverrideOn()) return false;

    const bool liveHttp = services::app_http::hasOwner();
    const bool liveTransit = services::muni::isActive();
    const bool liveDue = (liveTransit && services::muni::pollDue()) || (liveHttp && services::app_http::pollDue());
    const bool manifestDue = s_pollingEnabled.load(std::memory_order_acquire) &&
        !hal::wifi::phoneBleWanted() && !liveTransit && !liveHttp &&
        (s_lastManifestCheckMs == 0u || (uint32_t)(now - s_lastManifestCheckMs) >= kPollIntervalMs);
    if (!liveDue && !manifestDue) return false;

    const bool agentReady = services::agent_transport::status().ready;
    if (!agentReady && !liveTransit && !liveHttp) {
        if (!s_loggedAgentWait) {
            Serial.println("[widget-poll] waiting for agent transport before HTTPS sync");
            s_loggedAgentWait = true;
        }
        return false;
    }
    s_loggedAgentWait = false;

    services::agent_coordination::TransportPause reconnectPause;
    if (!agentReady || liveHttp) {
        if (services::agent_coordination::isSessionActive() ||
            !reconnectPause.acquire(1000)) return false;
        if (pollPausePending() || services::agent_coordination::isSessionActive()) return false;
    }
    if (!s_periodicWork.tryEnter()) return false;

    if (liveDue) {
        services::app_http::poll(pollPausePending);
        if (!pollPausePending()) services::muni::poll(pollPausePending);
        reconnectPause.release();
        s_periodicWork.release();
        core::watchdog::feed();
        return true;
    }

    reconnectPause.release();
    if (pollPausePending()) return false;

    s_lastManifestCheckMs = now ? now : 1u;
    const uint32_t h = fetchManifestHash();
    if (pollPausePending()) return true;
    if (h == 0 || h == s_lastHash) return true;
    Serial.printf("[widget-poll] manifest changed (hash %08lx → %08lx), syncing\n",
                  (unsigned long)s_lastHash, (unsigned long)h);
    char err[48] = "";
    const int n = syncFromBackend(err, sizeof(err));
    if (pollPausePending()) return true;
    if (n < 0) {
        Serial.printf("[widget-poll] sync failed: %s\n", err);
    } else {
        Serial.printf("[widget-poll] synced %d widget(s)\n", n);
        s_lastHash = h;
        s_syncNotify = true;
    }
    return true;
}

}  // namespace

services::custom_apps::Result download(core::app_store::Download& request,
        services::custom_apps::Package& out,services::custom_apps::Cancel cancel) {
    namespace apps=services::custom_apps;
    if(request.code[0]) {
        core::app_store::Download code;
        if(strnlen(request.code,sizeof(request.code))!=6 ||
           !core::app_store::parse(request.code,code))return apps::Result::Invalid;
        if(cancel&&cancel())return apps::Result::Cancelled;
        if(!hal::wifi::connected())return apps::Result::Network;
        core::app_store::Download package;
        {
            char url[192];snprintf(url,sizeof(url),
                "%s/api/app-store/code/%s",core::secrets::appStoreUrl(),code.code);
            Body body(255,cancel);
            const auto fetched=publicGet(url,body,cancel);
            if(fetched!=apps::Result::Ok)return fetched;
            char resolved[256]={};memcpy(resolved,body.data(),body.size());
            // Resolve once only; embedded NUL and another code are invalid responses.
            if(strlen(resolved)!=body.size()||!core::app_store::parse(resolved,package)||
               package.code[0])return apps::Result::Invalid;
        } // Release all resolver transport objects before the next TLS handshake.
        yieldBetweenRequests();
        auto result=download(package,out,cancel);
        if(!core::secrets::isStagingServerActive() && result==apps::Result::Ok && code.code[0]!='0'){
            // Production catalog codes install signed native apps. Test codes
            // (leading 0) and the separate Talk to App workflow keep their own
            // contracts; staging's store also serves other packages.
            apps::View view;
            result=apps::inspect(out.bytes,out.size,view);
            if(result==apps::Result::Ok && !view.native)result=apps::Result::Incompatible;
            if(result!=apps::Result::Ok)out.reset();
        }
        if(result==apps::Result::Ok)request=package; // Preserve URL-scoped install identity.
        return result;
    }
    if(strnlen(request.url,sizeof(request.url))==sizeof(request.url)||
       strnlen(request.sha256,sizeof(request.sha256))!=64)return apps::Result::Invalid;
    char qr[280];snprintf(qr,sizeof(qr),"origami-app:%s#sha256=%s",request.url,request.sha256);
    core::app_store::Download checked;if(!core::app_store::parse(qr,checked))return apps::Result::Invalid;
    if(cancel&&cancel())return apps::Result::Cancelled;
    if(!hal::wifi::connected())return apps::Result::Network;
    // No credentials or redirects; the QR's hash still pins the final bytes.
    Body body(apps::kPackageBytes,cancel,true);
    const auto fetched=publicGet(request.url,body,cancel);
    if(fetched!=apps::Result::Ok)return fetched;
    uint8_t hash[32];char hex[65];
    if(mbedtls_sha256(reinterpret_cast<const uint8_t*>(body.data()),body.size(),hash,0))return apps::Result::Io;
    for(size_t i=0;i<32;++i)snprintf(hex+i*2,3,"%02x",hash[i]);
    if(strcmp(hex,request.sha256))return apps::Result::Corrupt;
    apps::View view;auto result=apps::inspect(reinterpret_cast<const uint8_t*>(body.data()),body.size(),view);
    if(result!=apps::Result::Ok)return result;
    auto* bytes=static_cast<uint8_t*>(heap_caps_malloc(body.size(),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(!bytes)return apps::Result::NoMemory;
    memcpy(bytes,body.data(),body.size());out.reset();out.bytes=bytes;out.size=body.size();return apps::Result::Ok;
}

int syncFromBackend(char* errOut, size_t errLen) {
    if (!hal::wifi::connected()) {
        setErr(errOut, errLen, "wifi not connected");
        return -1;
    }

    const auto config = core::secrets::backendConfig();
    struct SyncIo {
        services::WatchdogClient<WiFiClient> plain{5000u, 30000u, pollPausePending};
        services::WatchdogClient<WiFiClientSecure> secure{5000u, 30000u, pollPausePending};
        HTTPClient http;
    };
    PsramScratch<SyncIo> io;
    if (!io) { setErr(errOut, errLen, "out of memory"); return -1; }
    io->secure.useRootBundle();
    io->secure.setHandshakeTimeout(8);
    WiFiClient& transport = strncmp(config.url, "https://", 8) == 0
                                ? static_cast<WiFiClient&>(io->secure) : io->plain;
    io->http.setReuse(true);
    io->http.setConnectTimeout(4000);
    io->http.setTimeout(5000);
    String base = String(config.url);
    io->http.begin(transport, base + kManifestPath);
    io->http.addHeader("X-Api-Key", config.apiKey);
    core::watchdog::feed();
    int code = io->http.GET();
    core::watchdog::feed();
    if (code != 200) {
        io->http.end();
        if (errOut) snprintf(errOut, errLen, "manifest HTTP %d", code);
        return -1;
    }
    Body payload(64u*1024u, pollPausePending);const bool bodyOk=payload.receive(io->http);io->http.end();
    core::watchdog::feed();
    if(!bodyOk){setErr(errOut,errLen,"manifest too large or unreadable");return -1;}
    if (pollPausePending()) {
        setErr(errOut, errLen, "paused");
        return -1;
    }

    core::BoundedJsonMemory memory(64u*1024u);
    JsonDocument doc(&memory);
    if (deserializeJson(doc, payload.data(),payload.size()) || !doc.is<JsonArray>()) {
        setErr(errOut, errLen, "bad manifest JSON");
        return -1;
    }

    int written = 0;
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    Serial.printf("[widget-sync] manifest widgets=%u\n",(unsigned)doc.as<JsonArray>().size());
#endif
    for (JsonObject w : doc.as<JsonArray>()) {
        if (services::net_actor::isActorTask() && services::muni::isActive()) {
            setErr(errOut, errLen, "deferred for live data");
            return -1; // Retry the manifest later; do not accept a partially synced hash.
        }
        if (pollPausePending()) {
            setErr(errOut, errLen, "paused");
            return -1;
        }
        const char* id = w["id"];
        const char* slug = w["slug"];
        if (!id || !slug || !slug[0]) continue;
        io->secure.resetWindow();
        io->plain.resetWindow();
        if (fetchAndWriteWidget(config, io->http, transport, id, slug)) written++;
        else { setErr(errOut,errLen,"installation failed"); return -1; }
    }
    return written;
}

int syncOne(const char* id, const char* slug, char* errOut, size_t errLen, services::custom_apps::Identity* installed) {
    if (!id || !slug || !slug[0]) { setErr(errOut, errLen, "bad id/slug"); return -1; }
    if (!hal::wifi::connected()) { setErr(errOut, errLen, "wifi not connected"); return -1; }
    const auto config = core::secrets::backendConfig();
    struct OneIo {
        services::WatchdogClient<WiFiClient> plain{5000u, 30000u, pollPausePending};
        services::WatchdogClient<WiFiClientSecure> secure{5000u, 30000u, pollPausePending};
        HTTPClient http;
    };
    PsramScratch<OneIo> io;
    if (!io) { setErr(errOut, errLen, "out of memory"); return -1; }
    io->secure.useRootBundle();
    io->secure.setHandshakeTimeout(8);
    WiFiClient& transport = strncmp(config.url, "https://", 8) == 0
                                ? static_cast<WiFiClient&>(io->secure) : io->plain;
    if (!fetchAndWriteWidget(config, io->http, transport, id, slug, installed)) { setErr(errOut, errLen, "fetch/write failed"); return -1; }
    return 0;
}

bool startPolling() {
    s_pollingEnabled.store(true, std::memory_order_release);
    services::net_actor::wake();
    return true;
}

void requestPoll() {
    services::net_actor::wake();
}

void requestPollingPause() {
    s_pauseRequested.store(true, std::memory_order_seq_cst);
    services::net_actor::wake();
}

bool pollTaskRunning() { return false; }

bool pollingPaused() { return !s_inStep.load(std::memory_order_seq_cst); }

bool suspendPolling(uint32_t timeoutMs) {
    requestPollingPause();
    const bool inStep = s_inStep.load(std::memory_order_seq_cst);
    if (!inStep || services::net_actor::isActorTask()) {
        return !inStep;
    }
    const uint32_t startedMs = millis();
    while (s_inStep.load(std::memory_order_seq_cst) && (uint32_t)(millis() - startedMs) < timeoutMs) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_inStep.load(std::memory_order_seq_cst)) {
        Serial.printf("[widget-poll] paused in %lu ms\n",
                      (unsigned long)(millis() - startedMs));
        return true;
    }
    s_pauseRequested.store(false, std::memory_order_release);
    services::net_actor::wake();
    Serial.printf("[widget-poll] pause timed out after %lu ms\n",
                  (unsigned long)(millis() - startedMs));
    return false;
}

void resumePolling() {
    if (!s_pauseRequested.exchange(false, std::memory_order_acq_rel)) return;
    services::net_actor::wake();
}

bool takeSyncNotification() {
    return s_syncNotify.exchange(false);
}

bool hasForegroundWork() {
    if (s_pauseRequested.load(std::memory_order_acquire)) return false;
    if (widgets::storage::pending()) return true;
    if (!hal::wifi::connected()) return false;
    if (services::muni::isActive() && services::muni::pollDue()) return true;
    if (services::app_http::hasOwner() && services::app_http::pollDue()) return true;
    return false;
}

bool hasWorkDue(uint32_t nowMs) {
    if (s_pauseRequested.load(std::memory_order_acquire)) return false;
    if (hasForegroundWork()) return true;
    if (core::secrets::testBackendOverrideOn()) return false;
    if (!s_pollingEnabled.load(std::memory_order_acquire)) return false;
    if (hal::wifi::phoneBleWanted() || !hal::wifi::connected()) return false;
    if (services::muni::isActive() || services::app_http::hasOwner()) return false;
    if (!services::agent_transport::status().ready) return false;
    return s_lastManifestCheckMs == 0u || (uint32_t)(nowMs - s_lastManifestCheckMs) >= kPollIntervalMs;
}

bool step(uint32_t nowMs) {
    return stepImpl(nowMs);
}

}  // namespace sync
}  // namespace widgets
