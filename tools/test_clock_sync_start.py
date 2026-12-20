"""Exercise production SNTP service admission without sockets or clock changes."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
s=(ROOT/'src/core/board_time.cpp').read_text();a=s.index('void service(');b=s.index('\nvoid prepareForDeepSleep()',a)
code='''#include <atomic>
#include <cstdint>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <sys/time.h>
bool connected=false; int calls=0, cbRegistrations=0, stepChecks=0;
std::atomic<bool> s_sntp_started{false};
static constexpr const char* kTimezone = "PST8PDT,M3.2.0,M11.1.0";
static char s_tz[64] = "PST8PDT,M3.2.0,M11.1.0";
namespace hal { namespace wifi { bool connected(){return ::connected;} } }
static void reportSyncSteps(){++stepChecks;}
static void onSntpSync(struct timeval*){}
using SntpCb = void (*)(struct timeval*);
SntpCb registeredCb = nullptr;
void sntp_set_time_sync_notification_cb(SntpCb cb){++cbRegistrations; registeredCb = cb;}
void configTzTime(const char* tz,const char*,const char*){assert(strcmp(tz,kTimezone)==0); ++calls;}
'''+s[a:b]+'''
int main(){
 service(0);service(100);assert(calls==0&&cbRegistrations==0&&!s_sntp_started&&stepChecks==2);
 connected=true;service(200);assert(calls==1&&cbRegistrations==1&&registeredCb==onSntpSync&&s_sntp_started);
 for(unsigned n=201;n<30000;++n)service(n);
 assert(calls==1&&cbRegistrations==1);connected=false;service(30000);connected=true;service(30001);assert(calls==1&&cbRegistrations==1);
 puts("PASS SNTP starts on first connected tick, registers sync callback and never restarts on reconnect");
}
'''
with tempfile.TemporaryDirectory() as d:
 p=Path(d);(p/'test.cpp').write_text(code)
 subprocess.run(['c++','-std=c++11',str(p/'test.cpp'),'-o',str(p/'check')],check=True)
 subprocess.run([str(p/'check')],check=True)
