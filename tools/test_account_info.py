"""Exercise the real account cache/transport adapter and real JSON parser.
HTTP, TLS, clock and configuration boundaries are fixtures; no real credentials.
"""
from pathlib import Path
import os,re,subprocess,tempfile
root=Path(__file__).resolve().parents[1]
source=(root/'src/services/account_info.cpp').read_text()
source=re.sub(r'^#include.*\n','',source,flags=re.M)
code=r'''
#include "services/account_info.h"
#include "core/secrets.h"
#include <ArduinoJson.h>
#include <string>
#include <cstring>
#include <cstdlib>
#include <cassert>
#include <cstdint>
#include <new>
constexpr unsigned MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
inline void* heap_caps_malloc(size_t n,unsigned){return malloc(n);}
inline void heap_caps_free(void* p){free(p);}
struct String:std::string{using std::string::string;String(std::string s):std::string(s){}bool startsWith(const char* s){return find(s)==0;}bool concat(const char* s,size_t n){append(s,n);return true;}};
struct Stream {virtual size_t write(uint8_t)=0;virtual size_t write(const uint8_t*,size_t)=0;virtual int available()=0;virtual int read()=0;virtual int peek()=0;virtual void flush()=0;virtual ~Stream()=default;};
String operator+(const String& a,const char* b){return String(std::string(a)+b);}
size_t strlcpy(char* to,const char* from,size_t n){size_t size=strlen(from);if(n){memcpy(to,from,size<n?size:n-1);to[size<n?size:n-1]=0;}return size;}
uint32_t now=100;uint32_t millis(){return now;}
using portMUX_TYPE=int;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)0)
#define portEXIT_CRITICAL(x) ((void)0)
struct {template<class... T>void printf(const char*,T...){}}Serial;
core::secrets::BackendRequest request{};
namespace core{namespace secrets{BackendRequest backendRequest(){return request;}bool signOut(){return true;}}namespace device{const char* id(){return "fixture-device";}}namespace watchdog{void feed(){}}}
// Sign-out (account_info::signOut) quiesces the radio first; not exercised here.
namespace services{namespace background_network{struct RadioPause{enum class Result{Acquired,Busy};Result acquire(unsigned=3000){return Result::Acquired;}};}namespace net_poll{bool stopRequested(){return false;}}}
bool online=true;namespace hal{namespace ble{bool clearBonds(){return true;}}namespace wifi{bool connected(){return online;}}}
struct WiFiClient{virtual int connect(const char*,uint16_t,int32_t){return 1;}virtual size_t write(const uint8_t*,size_t n){return n;}virtual int available(){return 0;}virtual uint8_t connected(){return 1;}virtual void stop(){}virtual ~WiFiClient()=default;};
unsigned handshakeCalls=0;
struct WiFiClientSecure:WiFiClient{void setHandshakeTimeout(unsigned s){assert(s>0&&s<=8);++handshakeCalls;}};
unsigned tlsCalls=0,calls=0;namespace services{namespace tls{void useRootBundle(WiFiClientSecure&){++tlsCalls;}}
template<class Transport>
struct WatchdogClient:Transport{
 explicit WatchdogClient(uint32_t=0,uint32_t=0,bool(*)()=nullptr){}
 void useRootBundle(){services::tls::useRootBundle(*this);}
 bool timedOut()const{return false;}
};}
namespace core {namespace memory {
 struct Snapshot {unsigned dmaFree=32768,dmaLargest=16384;} available;
 Snapshot snapshot(){return available;}
}}
bool paused=false,expectPause=false;
namespace services {namespace agent_coordination {bool isSessionActive(){return false;}struct TransportPause{bool acquire(unsigned){paused=true;return true;}~TransportPause(){paused=false;}};}}
bool known=true;
namespace services {namespace video_upload_accounts {bool observe(const core::secrets::BackendRequest&,const char*,const char*){assert(paused==expectPause);return true;}bool identityKnown(){return known;}}}
int code=200,bodySize=-2;bool changeRevision=false;
String body="{\"name\":\"Test Account\",\"phone\":null,\"is_anonymous\":false}";
struct HTTPClient{
 void setConnectTimeout(int){}void setTimeout(int){}
 bool begin(WiFiClient&,String url){assert(url.find("/api/profile")!=std::string::npos);return true;}
 void addHeader(const char* key,const char* value){assert((!strcmp(key,"X-Api-Key")&&!strcmp(value,"fixture-key"))||(!strcmp(key,"X-Device-Id")&&!strcmp(value,"fixture-device")));}
 int GET(){assert(paused==expectPause);++calls;if(changeRevision)++request.revision;return code;}
 int getSize(){return bodySize==-2?int(body.size()):bodySize;}
 int writeToStream(Stream* sink){for(size_t pos=0;pos<body.size();){size_t n=std::min(size_t(317),body.size()-pos);if(sink->write(reinterpret_cast<const uint8_t*>(body.data()+pos),n)!=n)return -10;pos+=n;}return body.size();}void end(){}
};
'''+source+r'''
using services::account_info::snapshot;using services::account_info::poll;
void expect(const char* name){assert(!strcmp(snapshot().name,name));}
void refresh(){now+=60001;poll();}
int main(){
 strcpy(request.backend.url,"https://fixture.invalid");request.revision=1;
 expect("Not linked");poll();assert(calls==0);
 strcpy(request.backend.apiKey,"fixture-key");expect("Checking...");poll();expect("Test Account");assert(tlsCalls==1&&calls==1);
 poll();assert(calls==1); // Periodic worker cannot hammer the endpoint.
 body="{\"name\":null,\"phone\":\"+15555550123\",\"is_anonymous\":false}";refresh();expect("+15555550123");
 body="{\"name\":null,\"phone\":null,\"is_anonymous\":true}";refresh();expect("Guest account");
 body="{\"name\":null,\"phone\":null,\"is_anonymous\":false}";refresh();expect("Linked (unnamed)");
 code=401;refresh();expect("Not linked");
 code=500;refresh();expect("Not linked");
 code=200;body="invalid";refresh();expect("Not linked");
 body="[]";refresh();expect("Not linked");
 body="{\"name\":\"Old Account\"}";bodySize=9000;refresh();expect("Not linked");
 bodySize=-1;refresh();expect("Old Account"); // Chunked/unknown-length JSON is bounded while reading.
 body.append(8192-body.size(),' ');refresh();expect("Old Account");
 body.push_back(' ');refresh();expect("Old Account"); // Never parse a partial oversized response.
 bodySize=-2;changeRevision=true;refresh();expect("Checking..."); // In-flight old account cannot leak across config changes.
 changeRevision=false;body="{\"name\":\"New Account\"}";poll();expect("New Account");
 body="{\"email\":\"test@example.invalid\"}";refresh();expect("test@example.invalid");
 code=500;refresh();expect("test@example.invalid");
 ++request.revision;refresh();expect("Unavailable");
 ++request.revision;online=false;expect("Offline");
 request.backend.apiKey[0]=0;expect("Not linked");
 // Identity unknown (uploads wait for it): retry after 5, 10, 20, 40 s, then every 60 s.
 strcpy(request.backend.apiKey,"fixture-key");online=true;code=-1;expectPause=true;known=false;++request.revision;
 unsigned before=calls;poll();assert(calls==before+1);
 const unsigned waits[]={5000,10000,20000,40000,60000,60000};
 for(unsigned wait:waits){now+=wait-1;poll();assert(calls==before+1);now+=1;poll();assert(calls==before+2);++before;}
 // Once known, back to the 60 s display-name refresh.
 known=true;expectPause=false;before=calls;now+=59999;poll();assert(calls==before);now+=1;poll();assert(calls==before+1);
 // Preserve exclusive verification and low-memory fallback.
 expectPause=true;services::account_info::pollWithStatus(true);assert(calls==before+2);
 core::memory::available.dmaFree=10000;now+=60000;poll();assert(calls==before+3);
 core::memory::available.dmaFree=32768;
 core::memory::available.dmaLargest=4096;now+=60000;poll();assert(calls==before+4);
 core::memory::available.dmaLargest=16384;
 // A new credential starts the schedule again.
 known=false;++request.revision;before=calls;poll();now+=5000;poll();assert(calls==before+2);
}
'''
with tempfile.TemporaryDirectory() as directory:
    p=Path(directory);(p/'test.cpp').write_text(code)
    json_include=Path(os.environ.get('ARDUINOJSON_SRC',str(root/'.pio/libdeps/esp32-s3-menu-n16r8/ArduinoJson/src')))
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(root/'include'),'-I'+str(json_include),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True,timeout=10)
print('PASS account name/phone/guest/unlinked, HTTP/malformed/oversize failures, request throttling and stale-response isolation')
