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
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include "services/tls_trust.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdio.h>
#include <atomic>
#include <mbedtls/sha256.h>

#include "apps/agent/agent_flow.h"
#include "services/eyes_asset.h"
#include "services/muni_transit.h"
#include "services/agent_coordination.h"
#include "services/background_network.h"
#include "core/secrets.h"
#include "hal/hal_sd.h"
#include "hal/hal_tasks.h"
#include "hal/hal_wifi.h"

namespace widgets {
namespace sync {

namespace {

constexpr char kManifestPath[] = "/api/device-widgets";
constexpr size_t kMaxScriptBytes = 32u * 1024u;  // matches lua_app load cap
constexpr size_t kMaxDataBytes   = 8u * 1024u;   // matches lua_app data cap

// How often the poll task wakes up to check for new/updated widgets.
constexpr uint32_t kPollIntervalMs = 30000u;

// Cross-core notification: written by widget_poll (Core 0), read by ui_task.
// Atomic publication/consumption; no lock is held across I/O or task waits.
static std::atomic<bool> s_syncNotify{false};
// Accessed only by widget_poll, including its cancellation checkpoints.
static services::background_network::PeriodicWork s_periodicWork;
static std::atomic<TaskHandle_t> s_pollTask{nullptr};
static std::atomic<bool> s_pollStarting{false};
static std::atomic<bool> s_pauseRequested{false};
static std::atomic<bool> s_pauseAcknowledged{false};
static std::atomic<bool> s_retireOnPause{false},s_restartRequested{false};
static portMUX_TYPE s_notificationMux=portMUX_INITIALIZER_UNLOCKED;
static unsigned s_notifications=0;

void notifyPoller() {
    portENTER_CRITICAL(&s_notificationMux);
    const TaskHandle_t task=s_pollTask;
    if(task)++s_notifications;
    portEXIT_CRITICAL(&s_notificationMux);
    if(task) {
        xTaskNotifyGive(task);
        portENTER_CRITICAL(&s_notificationMux);--s_notifications;portEXIT_CRITICAL(&s_notificationMux);
    }
}
void retirePoller() {
    portENTER_CRITICAL(&s_notificationMux);s_pollTask=nullptr;portEXIT_CRITICAL(&s_notificationMux);
    for(;;) {
        portENTER_CRITICAL(&s_notificationMux);const bool borrowed=s_notifications!=0;portEXIT_CRITICAL(&s_notificationMux);
        if(!borrowed)break;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    hal::tasks::recordCurrentStack(hal::tasks::Id::WidgetPoll);
    s_pauseAcknowledged=false;
    s_pollStarting=false;
    hal::tasks::deleteCurrent(hal::tasks::Id::WidgetPoll);
}

bool pollPausePending() {
    return (s_pauseRequested || widgets::storage::cancelRequested()) && xTaskGetCurrentTaskHandle() == s_pollTask;
}

// Called only by widget_poll after it has released all HTTP/TLS and SD state.
// Returning true tells the caller to abandon the current poll cycle after the
// pause is released, rather than resuming a half-completed synchronization.
bool pauseAtIdleCheckpoint() {
    if (!s_pauseRequested || xTaskGetCurrentTaskHandle() != s_pollTask) return false;
    s_periodicWork.release();
    s_pauseAcknowledged = true;
    while (s_pauseRequested) {
        if(s_retireOnPause) {retirePoller();return true;}
        // Re-acknowledge if resume and the next PTT arrive before this task
        // wakes: resume clears the old acknowledgement to avoid stale state.
        s_pauseAcknowledged = true;
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    s_pauseAcknowledged = false;
    return true;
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
// Fetch the raw manifest payload and return its hash, or 0 on failure.
static uint32_t fetchManifestHash() {
    if (WiFi.status() != WL_CONNECTED) return 0;
    const auto config = core::secrets::backendConfig();
    WiFiClient plain;
    WiFiClientSecure secure;
    services::tls::useRootBundle(secure);
    secure.setHandshakeTimeout(8);
    WiFiClient& transport = strncmp(config.url, "https://", 8) == 0
                                ? static_cast<WiFiClient&>(secure) : plain;
    HTTPClient http;
    http.setConnectTimeout(4000);
    http.begin(transport, String(config.url) + kManifestPath);
    http.addHeader("X-Api-Key", config.apiKey);
    const int code = http.GET();
    if (code != 200) { http.end(); return 0; }
    Body payload(64u*1024u);const bool ok=payload.receive(http);http.end();
    if(!ok)return 0;
    return djb2(payload.data(),payload.size());
}

// Certificate verification is CPU-bound (seconds for a P-384 chain such as
// staging's) and this worker shares core 0 with net_poll and the idle task.
// Block briefly between requests so neither misses its task-watchdog deadline.
static void yieldBetweenRequests() { vTaskDelay(pdMS_TO_TICKS(50)); }

// Both code resolution and package retrieval use the same bounded public GET.
// Retry one transient transport/server failure, before any persistent publication.
// Release TLS objects before yielding; never retry malformed or oversized data.
static services::custom_apps::Result publicGet(const char* url,Body& body,
        services::custom_apps::Cancel cancel){
    namespace apps=services::custom_apps;
    if(!body.ready())return apps::Result::NoMemory;
    for(unsigned attempt=0;attempt<2;++attempt){
        if(cancel&&cancel())return apps::Result::Cancelled;
        if(WiFi.status()!=WL_CONNECTED)return apps::Result::Network;
        body.reset();int code=0;bool ok=false;
        Serial.printf("[app-store] GET attempt=%u internal=%u largest=%u\n",attempt+1,
            unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)),
            unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)));
        {
            WiFiClientSecure secure;services::tls::useRootBundle(secure);secure.setHandshakeTimeout(8);
            HTTPClient http;http.setConnectTimeout(4000);http.setTimeout(5000);
            http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
            if(!http.begin(secure,url))return apps::Result::Network;
            http.addHeader("X-Kami-App-Protocol","2");
#ifdef ORIGAMI_NATIVE_APPS
            http.addHeader("X-Kami-Native-HTTP","1");
            http.addHeader("X-Kami-Local-Play","1");
            http.addHeader("X-Kami-Catalog-Services","1");
#endif
            code=http.GET();ok=code==200&&body.receive(http);http.end();secure.stop();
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
    Body source(kMaxScriptBytes);const int sourceCode=http.GET();const bool sourceOk=sourceCode==200 && source.receive(http);http.end();
#ifdef ORIGAMI_DEV_SERIAL_INPUT
    Serial.printf("[widget-sync] main.lua code=%d ok=%u bytes=%u ms=%lu\n",sourceCode,sourceOk,(unsigned)source.size(),(unsigned long)(millis()-t0));
#endif
    yieldBetweenRequests();if(!sourceOk||pollPausePending())return false;
    http.begin(transport,base+kManifestPath+"/"+id+"/data.json");http.addHeader("X-Api-Key",config.apiKey);
    Body data(kMaxDataBytes);const int code=http.GET();
    const bool dataOk=code==404 || (code==200&&data.receive(http));http.end();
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

static void pollTask(void*) {
    s_pollTask = xTaskGetCurrentTaskHandle();
    if(widgets::storage::pending())xTaskNotifyGive(s_pollTask);
    // Survives poller retirement (upload admission reclaims this task's stack).
    // A local reset re-downloaded every widget (~9 s each) on each restart,
    // holding periodic admission ahead of net_poll's heartbeat.
    static uint32_t lastHash = 0;
    bool loggedAgentWait = false;
    bool retryAdmission = false;
    for (;;) {
        s_periodicWork.release();
        if (pauseAtIdleCheckpoint()) continue;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((retryAdmission || widgets::storage::pending() || services::muni::isActive() || services::app_http::hasOwner()) ? 500u : kPollIntervalMs));
        retryAdmission = false;
        // During phone setup this worker only serves on-demand installs, and its
        // internal stack is what BLE needs to return. Exit once idle; storage
        // requests restart it. Clear handles before the final pending check so
        // a racing request either sees this task or starts a new one.
        if (hal::wifi::phoneBleWanted() && !widgets::storage::pending() &&
            !services::muni::isActive() && !services::app_http::hasOwner()) {
            s_pollTask = nullptr;
            s_pollStarting = false;
            bool idle = false;
            if (widgets::storage::pending() && s_pollStarting.compare_exchange_strong(idle, true)) {
                s_pollTask = xTaskGetCurrentTaskHandle();
                continue;
            }
            s_periodicWork.release();
            Serial.println("[widget-poll] idle during phone setup; exiting");
            hal::tasks::deleteCurrent(hal::tasks::Id::WidgetPoll);
        }
        if (pauseAtIdleCheckpoint()) continue;
        if (widgets::storage::pending()) {
            if (!core::health::backgroundPolicy().allowUploads) { retryAdmission=true; continue; }
            services::agent_coordination::TransportPause reconnectPause;
            // Foreground packages need DMA-capable TLS headroom even when the
            // Agent is connected. Hold its acknowledged transport pause through
            // the complete download; never interrupt an active Agent session.
            if ((widgets::storage::networkPending() || !services::background_network::PeriodicWork::hasMemoryReserve()) && WiFi.status() == WL_CONNECTED) {
                if (services::agent_coordination::isSessionActive() || !reconnectPause.acquire(1000)) {
                    retryAdmission=true;continue;
                }
                if (pollPausePending() || services::agent_coordination::isSessionActive()) continue;
            }
            const bool network = widgets::storage::networkPending();
            if (!s_periodicWork.tryEnter(network, network)) {
                static uint32_t logged=0;
                if(uint32_t(millis()-logged)>10000){logged=millis();core::memory::logSnapshot("widget-storage-admission");}
                retryAdmission=true; continue;
            }
            widgets::storage::process(pollPausePending);
            reconnectPause.release();
            s_periodicWork.release();
            if (pauseAtIdleCheckpoint()) continue;
            // Jobs are bounded foreground work; revisit transit on next wake.
            retryAdmission=true;continue;
        }
        if (!core::health::backgroundPolicy().allowUploads || WiFi.status() != WL_CONNECTED) continue;
        const bool liveHttp = services::app_http::hasOwner();
        const bool liveTransit = services::muni::isActive();
        if ((liveTransit || liveHttp) && !services::muni::pollDue() && !services::app_http::pollDue()) continue;
        const bool agentReady = apps::agent::flow::isTransportReady();
        // Bulk backend sync waits for the primary socket. Public transit must
        // also work when that backend is unavailable, but cannot race its TLS
        // reconnect. Borrow the existing acknowledged pause only while offline.
        if (!agentReady && !liveTransit && !liveHttp) {
            if (!loggedAgentWait) {
                Serial.println("[widget-poll] waiting for agent transport before HTTPS sync");
                loggedAgentWait = true;
            }
            continue;
        }
        loggedAgentWait = false;
        services::agent_coordination::TransportPause reconnectPause;
        if (!agentReady || liveHttp) {
            if (services::agent_coordination::isSessionActive() ||
                !reconnectPause.acquire(1000)) { retryAdmission = true; continue; }
            if (pollPausePending() || services::agent_coordination::isSessionActive()) continue;
        }
        if (!s_periodicWork.tryEnter()) { retryAdmission = true; continue; }
        services::app_http::poll(pollPausePending);
        if (!pollPausePending()) services::muni::poll(pollPausePending);
        reconnectPause.release();
        if (pauseAtIdleCheckpoint()) continue;
        // Foreground live data takes this worker's slot. Defer bulk automatic
        // script downloads until that subscription closes; targeted launches
        // retain their existing foreground sync path.
        if (services::muni::isActive() || services::app_http::hasOwner()) continue;

        // Net polling is disabled in some hardware-diagnostic builds. Offer
        // the same one-shot recovery opportunity from this existing TLS-sized
        // worker once the primary agent transport has settled.
        services::eyes_asset::service();
        if (pauseAtIdleCheckpoint()) continue;
        const uint32_t h = fetchManifestHash();
        if (pauseAtIdleCheckpoint()) continue;
        if (h == 0 || h == lastHash) continue;
        Serial.printf("[widget-poll] manifest changed (hash %08lx → %08lx), syncing\n",
                      (unsigned long)lastHash, (unsigned long)h);
        char err[48] = "";
        const int n = syncFromBackend(err, sizeof(err));
        if (pauseAtIdleCheckpoint()) continue;
        if (n < 0) {
            Serial.printf("[widget-poll] sync failed: %s\n", err);
        } else {
            Serial.printf("[widget-poll] synced %d widget(s)\n", n);
            lastHash = h;
            s_syncNotify = true;
        }
    }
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
        if(WiFi.status()!=WL_CONNECTED)return apps::Result::Network;
        core::app_store::Download package;
        {
            char url[192];snprintf(url,sizeof(url),
                KAMI_APP_STORE_URL "/api/app-store/code/%s",code.code);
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
#if !ORIGAMI_STAGING_BUILD
        if(result==apps::Result::Ok && code.code[0]!='0'){
            // Production catalog codes install signed native apps. Test codes
            // (leading 0) and the separate Talk to App workflow keep their own
            // contracts; staging's store also serves other packages.
            apps::View view;
            result=apps::inspect(out.bytes,out.size,view);
            if(result==apps::Result::Ok && !view.native)result=apps::Result::Incompatible;
            if(result!=apps::Result::Ok)out.reset();
        }
#endif
        if(result==apps::Result::Ok)request=package; // Preserve URL-scoped install identity.
        return result;
    }
    if(strnlen(request.url,sizeof(request.url))==sizeof(request.url)||
       strnlen(request.sha256,sizeof(request.sha256))!=64)return apps::Result::Invalid;
    char qr[280];snprintf(qr,sizeof(qr),"origami-app:%s#sha256=%s",request.url,request.sha256);
    core::app_store::Download checked;if(!core::app_store::parse(qr,checked))return apps::Result::Invalid;
    if(cancel&&cancel())return apps::Result::Cancelled;
    if(WiFi.status()!=WL_CONNECTED)return apps::Result::Network;
    // No credentials or redirects; the QR's hash still pins the final bytes.
    Body body(apps::kPackageBytes,cancel,true);
    const auto fetched=publicGet(request.url,body,cancel);
    if(fetched!=apps::Result::Ok)return fetched;
    uint8_t hash[32];char hex[65];
    if(mbedtls_sha256_ret(reinterpret_cast<const uint8_t*>(body.data()),body.size(),hash,0))return apps::Result::Io;
    for(size_t i=0;i<32;++i)snprintf(hex+i*2,3,"%02x",hash[i]);
    if(strcmp(hex,request.sha256))return apps::Result::Corrupt;
    apps::View view;auto result=apps::inspect(reinterpret_cast<const uint8_t*>(body.data()),body.size(),view);
    if(result!=apps::Result::Ok)return result;
    auto* bytes=static_cast<uint8_t*>(heap_caps_malloc(body.size(),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(!bytes)return apps::Result::NoMemory;
    memcpy(bytes,body.data(),body.size());out.reset();out.bytes=bytes;out.size=body.size();return apps::Result::Ok;
}

int syncFromBackend(char* errOut, size_t errLen) {
    if (WiFi.status() != WL_CONNECTED) {
        setErr(errOut, errLen, "wifi not connected");
        return -1;
    }

    const auto config = core::secrets::backendConfig();
    WiFiClient plain;
    WiFiClientSecure secure;
    services::tls::useRootBundle(secure);
    secure.setHandshakeTimeout(8);
    WiFiClient& transport = strncmp(config.url, "https://", 8) == 0
                                ? static_cast<WiFiClient&>(secure) : plain;
    HTTPClient http;
    http.setReuse(true);
    http.setConnectTimeout(4000);
    String base = String(config.url);
    http.begin(transport, base + kManifestPath);
    http.addHeader("X-Api-Key", config.apiKey);
    int code = http.GET();
    if (code != 200) {
        http.end();
        if (errOut) snprintf(errOut, errLen, "manifest HTTP %d", code);
        return -1;
    }
    Body payload(64u*1024u);const bool bodyOk=payload.receive(http);http.end();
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
        if (xTaskGetCurrentTaskHandle() == s_pollTask && services::muni::isActive()) {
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
        if (fetchAndWriteWidget(config, http, transport, id, slug)) written++;
        else { setErr(errOut,errLen,"installation failed"); return -1; }
    }
    return written;
}

int syncOne(const char* id, const char* slug, char* errOut, size_t errLen, services::custom_apps::Identity* installed) {
    if (!id || !slug || !slug[0]) { setErr(errOut, errLen, "bad id/slug"); return -1; }
    if (WiFi.status() != WL_CONNECTED) { setErr(errOut, errLen, "wifi not connected"); return -1; }
    const auto config = core::secrets::backendConfig();
    WiFiClient plain;
    WiFiClientSecure secure;
    services::tls::useRootBundle(secure);
    secure.setHandshakeTimeout(8);
    WiFiClient& transport = strncmp(config.url, "https://", 8) == 0
                                ? static_cast<WiFiClient&>(secure) : plain;
    HTTPClient http;
    if (!fetchAndWriteWidget(config, http, transport, id, slug, installed)) { setErr(errOut, errLen, "fetch/write failed"); return -1; }
    return 0;
}

bool startPolling() {
    if(s_pollTask || s_pollStarting)return true;
    // A retired poller still has a guaranteed deferred restart request. Keep
    // accepting storage intents as when the existing worker was merely paused.
    if(s_pauseRequested)return s_restartRequested.load();
    bool idle=false;
    if (s_pollTask || !s_pollStarting.compare_exchange_strong(idle,true)) return true;
    if (!hal::tasks::spawn(hal::tasks::Id::WidgetPoll, pollTask)) { s_pollStarting=false; return false; }
    return true;
}

void requestPoll() {
    notifyPoller();
}

void requestPollingPause() {
    if (s_pauseRequested) return;
    s_pauseRequested = true;

    notifyPoller();
}

bool pollTaskRunning() { return s_pollTask.load() != nullptr || s_pollStarting.load(); }

bool pollingPaused() { return !s_pollTask || (s_pauseRequested && s_pauseAcknowledged); }

bool suspendPolling(uint32_t timeoutMs) {
    requestPollingPause();
    TaskHandle_t task = s_pollTask;
    if (!task) return true;
    notifyPoller();

    const uint32_t startedMs = millis();
    while (!s_pauseAcknowledged && (uint32_t)(millis() - startedMs) < timeoutMs) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_pauseAcknowledged) {
        Serial.printf("[widget-poll] paused in %lu ms\n",
                      (unsigned long)(millis() - startedMs));
        return true;
    }

    s_pauseRequested = false;
    notifyPoller();
    Serial.printf("[widget-poll] pause timed out after %lu ms\n",
                  (unsigned long)(millis() - startedMs));
    return false;
}

void resumePolling() {
    if (!s_pauseRequested) return;
    s_retireOnPause=false;
    s_pauseRequested = false;
    notifyPoller();
    Serial.println("[widget-poll] resumed");
}

bool reclaimPollingStack(uint32_t timeoutMs) {
    s_restartRequested=bool(s_pollTask)||s_pollStarting.load()||s_restartRequested.load();
    s_retireOnPause=true;
    requestPollingPause();notifyPoller();
    const uint32_t start=millis();
    while(pollTaskRunning() && uint32_t(millis()-start)<timeoutMs)vTaskDelay(pdMS_TO_TICKS(10));
    if(pollTaskRunning())return false;
    // Quiescence precedes RTOS idle cleanup. Let same-core idle reclaim the
    // dynamic stack before the caller measures its unchanged memory reserve.
    vTaskDelay(pdMS_TO_TICKS(10));
    return true;
}
size_t reclaimablePollingStackBytes() {
    return pollTaskRunning() ? hal::tasks::spec(hal::tasks::Id::WidgetPoll).stackBytes : 0;
}
void restartPollingIfRequested() {
    if(!s_restartRequested || s_pauseRequested)return;
    if(startPolling())s_restartRequested=false;
}

bool takeSyncNotification() {
    return s_syncNotify.exchange(false);
}

}  // namespace sync
}  // namespace widgets
