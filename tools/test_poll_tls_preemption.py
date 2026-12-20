"""Test foreground stops at TCP, TLS I/O and verification boundaries."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = (root / 'include/services/watchdog_client.h').read_text()
start = header.index('  int connectPollTls(')
method = header[start:header.index('\n#endif', start)]
source = r'''
#include <cassert>
#include <cstdint>
#include <memory>
enum Failure { None, Tcp, BeforeSend, BeforeReceive, Certificate, AfterVerify };
Failure failure;
namespace net_poll { bool cancel; bool stopRequested() {return cancel;} }
constexpr int MBEDTLS_ERR_NET_SEND_FAILED=-1, MBEDTLS_ERR_NET_RECV_FAILED=-2;
int sent,received;
int mbedtls_net_send(void*,const unsigned char*,size_t) {++sent;return 1;}
int mbedtls_net_recv(void*,unsigned char*,size_t) {++received;return 1;}
struct Bio {
  decltype(&mbedtls_net_send) send;
  decltype(&mbedtls_net_recv) recv;
};
void mbedtls_ssl_set_bio(Bio* bio,int*,decltype(Bio::send) send,decltype(Bio::recv) recv,void*) {
  *bio={send,recv};
}
struct Socket { int socket; Bio ssl_ctx; };
struct Transport {
  std::unique_ptr<Socket> sslclient{new Socket{}};
  bool _stillinPlainStart=false,open=false,verified=false;
  void setPlainStart(){_stillinPlainStart=true;}
  void stop(){open=false;}
  bool connect(const char*,uint16_t,int32_t){
    assert(_stillinPlainStart);
    verified=false;
    return open=failure!=Tcp;
  }
  int startTLS(){
    assert(open && _stillinPlainStart);
    auto& bio=sslclient->ssl_ctx;
    net_poll::cancel=failure==BeforeSend;
    if(bio.send(nullptr,nullptr,0)<0){stop();return 0;}
    net_poll::cancel=failure==BeforeReceive;
    if(bio.recv(nullptr,nullptr,0)<0 || failure==Certificate){stop();return 0;}
    verified=true;
    net_poll::cancel=failure==AfterVerify;
    _stillinPlainStart=false;
    return 1;
  }
};
struct Client:Transport {
''' + method + r'''
};
int main(){
  Client c;
  for(auto f:{Tcp,BeforeSend,BeforeReceive,Certificate,AfterVerify}){
    failure=f;sent=received=0;
    assert(!c.connectPollTls("fixture",443,3000));
    assert(!c.open && !c._stillinPlainStart);
    if(f==BeforeSend)assert(!sent);
    if(f==BeforeReceive)assert(!received);
    failure=None;net_poll::cancel=false;
    assert(c.connectPollTls("fixture",443,3000));
    assert(c.open && c.verified && !c._stillinPlainStart);
    assert(c.sslclient->ssl_ctx.recv==mbedtls_net_recv);
    assert(c.sslclient->ssl_ctx.send==mbedtls_net_send);
    c.stop();
  }
}
'''
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'poll.cpp'
    path.write_text(source)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined',
                    str(path), '-o', str(path.with_suffix(''))], check=True)
    subprocess.run([str(path.with_suffix(''))], check=True)
print('PASS poll cancellation, certificate failure, verified retry and I/O restoration')
