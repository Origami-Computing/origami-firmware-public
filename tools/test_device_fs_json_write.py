"""Exercise the production HTTP JSON socket adapter with slow/partial writes."""
from pathlib import Path
import subprocess
import tempfile
import re
ROOT=Path(__file__).resolve().parents[1]
raw=(ROOT/'include/services/watchdog_client.h').read_text()
body=re.sub(r'^(?:#pragma once|#include\b[^\n]*)\n','',raw,flags=re.M)
stub=r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <algorithm>
#include <type_traits>
uint32_t clockMs=0,lastFeed=0,delayMs=0;
unsigned calls=0,stopAt=0,zeroAt=0;
size_t partial=1024;
bool stopping=false;
std::vector<uint8_t> output;
uint32_t millis(){return clockMs;}
namespace core {namespace watchdog {void feed(){assert(uint32_t(clockMs-lastFeed)<15000);lastFeed=clockMs;}}}
namespace services {namespace net_poll {bool stopRequested(){return stopping;}}}
struct Socket {
 bool stopped=false;
 int availBytes=0;
 virtual int connect(const char*,uint16_t,int32_t){return 1;}
 virtual size_t write(const uint8_t* data,size_t n){
  assert(n<=1024);++calls;clockMs+=delayMs;
  assert(uint32_t(clockMs-lastFeed)<15000);
  if(calls==stopAt)stopping=true;
  if(calls==zeroAt)return 0;
  n=std::min(n,partial);output.insert(output.end(),data,data+n);return n;
 }
 virtual int available(){return stopped?0:availBytes;}
 virtual uint8_t connected(){return stopped?0:1;}
 virtual void stop(){stopped=true;}
 virtual ~Socket()=default;
};
struct WiFiClient:Socket{};
struct WiFiClientSecure:WiFiClient{
 bool bundleAttached=false;
 unsigned long handshakeSec=120;
 int connectResult=1;
 int connect(const char*,uint16_t,int32_t) override {
  if(!connectResult){stop();return 0;}
  assert(bundleAttached && "CA bundle must be attached before TLS connect");
  return 1;
 }
 void stop() override {bundleAttached=false;WiFiClient::stop();}
 void setHandshakeTimeout(unsigned long s){handshakeSec=s;}
 void setCACert(const char*){}
};
namespace services {namespace tls {
void useRootBundle(WiFiClientSecure& c){c.bundleAttached=true;c.setHandshakeTimeout(8);}
}}
void reset(){clockMs=lastFeed=0;delayMs=calls=stopAt=zeroAt=0;partial=1024;stopping=false;output.clear();}
'''
checks=r'''
using services::WatchdogClient;
int main(){
 std::vector<uint8_t> payload(5713);for(size_t i=0;i<payload.size();++i)payload[i]=uint8_t(i*37);
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);Socket& base=client;delayMs=2000;assert(base.write(payload.data(),payload.size())==payload.size());assert(output==payload&&calls==6);}
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);partial=17;assert(client.write(payload.data(),payload.size())==payload.size());assert(output==payload);}
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);stopAt=2;assert(client.write(payload.data(),payload.size())==2048);assert(output.size()==2048&&calls==2);}
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);zeroAt=2;assert(client.write(payload.data(),payload.size())==1024);assert(output.size()==1024);}
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);stopping=true;assert(!client.write(payload.data(),payload.size())&&calls==0);}
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);delayMs=8000;assert(client.write(payload.data(),payload.size())==4096);assert(clockMs==32000&&calls==4);assert(!client.write(payload.data(),1));}
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);clockMs=lastFeed=0xfffffff0;delayMs=2000;assert(client.write(payload.data(),payload.size())==payload.size());assert(output==payload);}
 // 30-second blackholed body read: available() feeds TWDT and cleanly aborts at idle timeout (8 s).
 reset();{WatchdogClient<Socket> client(8000u,30000u,services::net_poll::stopRequested);assert(client.connect("blackhole.invalid",443,5000)==1);
  while(client.connected()){client.available();clockMs+=10;assert(uint32_t(clockMs-lastFeed)<15000);}
  assert(client.timedOut()&&client.stopped&&clockMs>=8000&&clockMs<8050);}
 // Bug 1 regression: stop() wipes bundleAttached; retry/reuse re-applies root bundle and preserves custom handshake timeout.
 reset();{WatchdogClient<WiFiClientSecure> tls(5000u,25000u);tls.useRootBundle();tls.setHandshakeTimeout(4);
  tls.connectResult=0;assert(tls.connect("retry.invalid",443,2500)==0);assert(!tls.bundleAttached);
  tls.connectResult=1;assert(tls.connect("retry.invalid",443,2500)==1);assert(tls.bundleAttached && tls.handshakeSec==4);
  tls.stop();assert(!tls.bundleAttached);assert(tls.connect("reuse.invalid",443,2500)==1);assert(tls.bundleAttached && tls.handshakeSec==4);}
}
'''
with tempfile.TemporaryDirectory() as directory:
 p=Path(directory);(p/'test.cpp').write_text(stub+body+checks)
 subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('PASS actual JSON socket adapter: byte-exact 5713-byte body, virtual dispatch, partial writes, stop/failure, watchdog cadence, cooperative deadline and clock wrap')
