"""Compile the real profile poller: authenticated ID parsing and transport ownership."""
from pathlib import Path
import subprocess,tempfile,os
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
 p=Path(directory)
 def write(name,text):
  target=p/name;target.parent.mkdir(parents=True,exist_ok=True);target.write_text(text)
 write('Arduino.h',r'''#pragma once
#include <string>
#include <cstring>
#include <cstdint>
#include <cassert>
using portMUX_TYPE=int;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)0)
#define portEXIT_CRITICAL(p) ((void)0)
uint32_t millis(){return 1000;}
size_t strlcpy(char*d,const char*s,size_t n){size_t z=strlen(s);if(n){size_t k=z<n-1?z:n-1;memcpy(d,s,k);d[k]=0;}return z;}
struct String {std::string s;String(const char*v=""):s(v){}String operator+(const char*v)const{return String((s+v).c_str());}bool startsWith(const char*v)const{return s.rfind(v,0)==0;}size_t length()const{return s.size();}bool concat(const char*v,size_t n){s.append(v,n);return true;}const char*c_str()const{return s.c_str();}};
struct Stream {virtual ~Stream()=default;virtual size_t write(uint8_t)=0;virtual size_t write(const uint8_t*,size_t)=0;virtual int available()=0;virtual int read()=0;virtual int peek()=0;virtual void flush()=0;};
struct Logger {template<class...T>void printf(const char*,T...) {}} Serial;
''')
 write('core/secrets.h',r'''#pragma once
#include <stdint.h>
namespace core {namespace secrets {struct BackendConfig {char url[192]="https://fixture.invalid",apiKey[96]="key";};struct BackendRequest{BackendConfig backend;uint32_t revision=1;};extern BackendRequest request;inline BackendRequest backendRequest(){return request;}inline bool signOut(){return true;}}}
''')
 # account_info::signOut quiesces the radio first; sign-out is covered by test_account_sign_out.py.
 write('services/background_network.h','#pragma once\nnamespace services {namespace background_network {struct RadioPause {enum class Result {Acquired,Busy};Result acquire(unsigned=3000){return Result::Acquired;}};}}\n')
 write('services/video_upload_accounts.h',r'''#pragma once
#include "core/secrets.h"
namespace services {namespace video_upload_accounts {bool observe(const core::secrets::BackendRequest&,const char*,const char*);bool identityKnown();}}
''')
 write('services/agent_coordination.h',r'''#pragma once
extern bool paused,canPause,active;extern int releases;
namespace services {namespace agent_coordination {inline bool isSessionActive(){return active;}struct TransportPause{bool own=false;bool acquire(unsigned){return own=paused=canPause;}~TransportPause(){if(own){paused=false;++releases;}}};}}
''')
 write('WiFiClientSecure.h','#pragma once\nstruct WiFiClient{};struct WiFiClientSecure:WiFiClient{};\n')
 write('services/tls_trust.h','#include "WiFiClientSecure.h"\nnamespace services {namespace tls {inline void useRootBundle(WiFiClientSecure&) {}}}\n')
 write('hal/hal_wifi.h','namespace hal {namespace wifi {inline bool connected(){return true;}}}\n')
 write('freertos/FreeRTOS.h','')
 write('HTTPClient.h',r'''#pragma once
#include "Arduino.h"
#include "WiFiClientSecure.h"
extern bool paused;extern int requestCount,code;extern std::string body;
struct HTTPClient {void setConnectTimeout(int){}void setTimeout(int){}bool begin(WiFiClient&,String){return true;}void addHeader(const char*,const char*){}int GET(){assert(paused);++requestCount;return code;}int getSize(){return -1;}int writeToStream(Stream*s){return s->write(reinterpret_cast<const uint8_t*>(body.data()),body.size());}void end(){assert(paused);}};
''')
 write('main.cpp',r'''
#include "Arduino.h"
#include "core/secrets.h"
bool paused=false,canPause=true,active=false;int requestCount=0,releases=0,code=200,observations=0;std::string body;
core::secrets::BackendRequest core::secrets::request;
namespace services {namespace video_upload_accounts {bool observe(const core::secrets::BackendRequest&r,const char*id,const char*name){assert(paused&&r.revision==core::secrets::request.revision);assert(!strcmp(id,"12345678-1234-4234-8234-123456789abc"));assert(!strcmp(name,"Account"));++observations;return true;}bool identityKnown(){return observations>0;}}}
#include "SOURCE"
int main(){
 auto poll=[](){++core::secrets::request.revision;services::account_info::poll();assert(!paused);};
 body=R"({"id":"12345678-1234-4234-8234-123456789abc","name":"Account"})";poll();assert(observations==1&&requestCount==1&&releases==1);
 // Older deployed profiles contain display fields but no stable identity.
 body=R"({"name":"Account","phone":"+10000000000"})";poll();assert(observations==1&&requestCount==2);
 body=R"({"id":"short","name":"Account"})";poll();assert(observations==1);
 body="truncated {";poll();assert(observations==1);
 int before=requestCount;active=true;poll();assert(requestCount==before);active=false;canPause=false;poll();assert(requestCount==before);canPause=true;
 code=503;poll();assert(observations==1&&requestCount==before+1);
 puts("PASS actual account poller: chunked-body identity contract, legacy/malformed profile, transport pause and busy/session guards");
}
'''.replace('SOURCE',str(ROOT/'src/services/account_info.cpp')))
 json=Path(os.environ.get('ARDUINOJSON_SRC',ROOT/'.pio/libdeps/esp32-s3-menu-n16r8/ArduinoJson/src'))
 subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(p),'-I'+str(ROOT/'include'),'-I'+str(json),str(p/'main.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
