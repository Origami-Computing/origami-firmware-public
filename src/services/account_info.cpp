#include "services/account_info.h"
#include "services/video_upload_accounts.h"
#include "services/agent_coordination.h"
#include "services/background_network.h"
#include "services/net_poll.h"
#include "core/device_id.h"
#include "core/memory.h"
#include "core/secrets.h"
#include "core/watchdog.h"
#include "services/tls_trust.h"
#include "services/watchdog_client.h"
#include "hal/hal_ble.h"
#include "hal/hal_wifi.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <new>
namespace services { namespace account_info {
SignOutResult signOut() {
 background_network::RadioPause pause;
 if (pause.acquire() != background_network::RadioPause::Result::Acquired)
   return SignOutResult::Busy;
 if (!core::secrets::signOut()) return SignOutResult::SaveFailed;
 (void)hal::ble::clearBonds();
 return SignOutResult::SignedOut;
}
#ifdef ORIGAMI_DEV_SERIAL_INPUT
SignOutResult signOutForDevelopment() {
 background_network::RadioPause pause;
 if (pause.acquire() != background_network::RadioPause::Result::Acquired)
   return SignOutResult::Busy;
 return core::secrets::suspendAccountForDevelopment() ? SignOutResult::SignedOut : SignOutResult::SaveFailed;
}
#endif
namespace {
portMUX_TYPE s_mux=portMUX_INITIALIZER_UNLOCKED;
Snapshot s_value{};
uint32_t s_revision=0, s_lastAttempt=0, s_attemptRevision=0, s_lastSkipLog=0;
bool s_valid=false, s_attempted=false, s_onboardingCompleted=false;
uint8_t s_unknownAttempts=0;  // attempts for this credential while its identity is unknown
// Uploads and media discovery wait for the identity, so retry soon while it is
// unknown: 5, 10, 20, 40 s, then every 60 s (the display-name refresh interval).
uint32_t retryMs(bool known) {
 if(known || !s_unknownAttempts) return 60000u;
 return s_unknownAttempts>=5 ? 60000u : 5000u<<(s_unknownAttempts-1);
}
void skipped(const char* why) {
 if(s_lastSkipLog && uint32_t(millis()-s_lastSkipLog)<10000u)return;
 s_lastSkipLog=millis()|1u;
 Serial.printf("[account] profile check skipped: %s\n",why);
}
// HTTPClient decodes chunked transfers into this sink. Bound actual bytes as
// well as Content-Length; reverse proxies may omit that header.
class ProfileBody : public Stream {
public:
 String text;
 size_t write(uint8_t byte) override { return write(&byte,1); }
 size_t write(const uint8_t* bytes,size_t size) override {
  if(size>8192u-text.length() || !text.concat(reinterpret_cast<const char*>(bytes),size))return 0;
  return size;
 }
 int available() override {return 0;}
 int read() override {return -1;}
 int peek() override {return -1;}
 void flush() override {}
};
}
Snapshot snapshot() {
 const auto request=core::secrets::backendRequest();
 Snapshot value{};
 portENTER_CRITICAL(&s_mux);
 if(s_valid && request.revision==s_revision)value=s_value;
 portEXIT_CRITICAL(&s_mux);
 if(!request.backend.apiKey[0])strlcpy(value.name,"Not linked",sizeof(value.name));
 else if(!value.name[0])strlcpy(value.name,hal::wifi::connected()?"Checking...":"Offline",sizeof(value.name));
 return value;
}
bool onboardingCompleted() {
 const auto request=core::secrets::backendRequest();
 if(!request.backend.apiKey[0]) return false;
 portENTER_CRITICAL(&s_mux);
 const bool completed=s_valid && request.revision==s_revision && s_onboardingCompleted;
 portEXIT_CRITICAL(&s_mux);
 return completed;
}
void poll() {
 (void)pollWithStatus(false);
}
PollStatus pollWithStatus(bool bypassCooldown) {
 const auto request=core::secrets::backendRequest();
 if(!request.backend.apiKey[0]) return {PollOutcome::AuthError, 0};
 const bool known=video_upload_accounts::identityKnown();
 if(!bypassCooldown && s_attempted && s_attemptRevision==request.revision && uint32_t(millis()-s_lastAttempt)<retryMs(known))
  return {PollOutcome::Skipped, 0};
 // Routine profile refreshes share the network worker with the voice socket.
 // Closing that socket every minute costs a fresh TLS handshake on the next hold.
 // Keep exclusive access for identity discovery, explicit verification and low
 // DMA headroom. The HTTP client still honours foreground stop requests.
 agent_coordination::TransportPause transportPause;
 if(agent_coordination::isSessionActive()){skipped("agent session active");return {PollOutcome::Skipped, 0};}
 const auto memory=core::memory::snapshot();
 const bool exclusive=bypassCooldown || !known || memory.dmaFree<24u*1024u || memory.dmaLargest<8u*1024u;
 if(exclusive && !transportPause.acquire(500)){skipped("transport busy");return {PollOutcome::Skipped, 0};}
 if(!s_attempted || s_attemptRevision!=request.revision)s_unknownAttempts=0;
 if(!known && s_unknownAttempts<5)++s_unknownAttempts;
 s_attempted=true;s_attemptRevision=request.revision;s_lastAttempt=millis();
 struct ProfileIo {
  WatchdogClient<WiFiClientSecure> secure{8000u,25000u,net_poll::stopRequested};
  WatchdogClient<WiFiClient> plain{8000u,25000u,net_poll::stopRequested};
  HTTPClient http;
 };
 void* ioMem = heap_caps_malloc(sizeof(ProfileIo), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
 if (!ioMem) ioMem = malloc(sizeof(ProfileIo));
 if (!ioMem) return {PollOutcome::NetworkError, -1};
 struct IoGuard {
  ProfileIo* p;
  ~IoGuard() { p->~ProfileIo(); heap_caps_free(p); }
 } ioGuard{new (ioMem) ProfileIo()};
 ProfileIo& io = *ioGuard.p;
 String url=String(request.backend.url)+"/api/profile";
 const bool https=url.startsWith("https://");
 if(https){io.secure.useRootBundle();io.secure.setHandshakeTimeout(8);}
 io.http.setConnectTimeout(8000);io.http.setTimeout(8000);
 if(!io.http.begin(https?static_cast<WiFiClient&>(io.secure):static_cast<WiFiClient&>(io.plain),url)){
  Serial.printf("[account] profile check failed: begin\n");
  return {PollOutcome::NetworkError, -1};
 }
 io.http.addHeader("X-Api-Key",request.backend.apiKey);
 io.http.addHeader("X-Device-Id",core::device::id());
 core::watchdog::feed();
 const int code=io.http.GET();
 core::watchdog::feed();
 Serial.printf("[account] refresh HTTP %d content_length=%d\n",code,io.http.getSize());
 Snapshot next{};char userId[37]{};
 bool parsedOk=false, nextOnboardingCompleted=false, timedOut=false;
 if(code==200 && io.http.getSize()<=8192){
  JsonDocument filter,doc;
  filter["id"]=true;filter["email"]=true;filter["name"]=true;filter["is_anonymous"]=true;filter["phone"]=true;
  filter["onboarding_status"]=true;
  ProfileBody body;
  const int received=io.http.writeToStream(&body);
  timedOut=io.secure.timedOut()||io.plain.timedOut();
  core::watchdog::feed();
  if(!timedOut && received>=0 && !deserializeJson(doc,body.text.c_str(),DeserializationOption::Filter(filter)) && doc.is<JsonObject>()){
   parsedOk=true;
   const char* id=doc["id"]|"";
   if(strlen(id)==36)strlcpy(userId,id,sizeof(userId));
   const char* name=doc["name"]|"";
   const char* email=doc["email"]|"";
   const char* phone=doc["phone"]|"";
   const char* onboardingStatus=doc["onboarding_status"]|"";
   nextOnboardingCompleted=(strcmp(onboardingStatus,"completed")==0);
   strlcpy(next.name,doc["is_anonymous"].as<bool>()?"Guest account":name[0]?name:email[0]?email:phone[0]?phone:"Linked (unnamed)",sizeof(next.name));
  }
 } else if(code==401 || code==404)strlcpy(next.name,"Not linked",sizeof(next.name));
 io.http.end();
 bool observed=false;
 if(userId[0])observed=video_upload_accounts::observe(request,userId,next.name);
 if(!next.name[0])strlcpy(next.name,"Unavailable",sizeof(next.name));
 portENTER_CRITICAL(&s_mux);
 // A temporary transport error should not replace a known identity for this account.
 if(!s_valid || s_revision!=request.revision || strcmp(next.name,"Unavailable")!=0){
  s_value=next;s_revision=request.revision;s_valid=true;
  s_onboardingCompleted=parsedOk?nextOnboardingCompleted:false;
 } else if(parsedOk || code==401 || code==403 || code==404) {
  s_onboardingCompleted=parsedOk?nextOnboardingCompleted:false;
 }
 portEXIT_CRITICAL(&s_mux);
 if(code==200 && parsedOk){
  if(observed || video_upload_accounts::identityKnown()) return {PollOutcome::Verified, code};
  if(request.revision!=core::secrets::backendRequest().revision) return {PollOutcome::Skipped, code};
  return {PollOutcome::Unverified, code};
 }
 if(code==401) return {PollOutcome::AuthError, code};
 if(code==403 || code==404) return {PollOutcome::Unverified, code};
 return {PollOutcome::NetworkError, timedOut ? -1 : code};
}
}}
