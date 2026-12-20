"""Flow 7b: the phone's POSIX timezone is validated, applied and kept (actual board_time code)."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
s = (ROOT / 'src/core/board_time.cpp').read_text()
def fn(sig):
    a = s.index(sig); i = s.index('{', a) + 1; d = 1
    while d: d += (s[i] == '{') - (s[i] == '}'); i += 1
    return s[a:i]
code = r'''
#include <cassert>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
struct { template<class... T> void printf(const char*, T...) {} } Serial;
std::string g_saved; int g_puts = 0;
namespace core { namespace store {
bool putString(const char*, const char* key, const char* v) { assert(!strcmp(key, "tz_posix")); g_saved = v; ++g_puts; return true; }
} }
namespace core { namespace time {
static constexpr const char* kStoreTzKey = "tz_posix";
static constexpr size_t kTzCap = 64;
static char s_tz[kTzCap] = "PST8PDT,M3.2.0,M11.1.0";
static bool s_tz_configured = false;
''' + fn('static bool validPosixTz(const char* tz)') + '\n' + fn('bool setTimezoneFromPhone(const char* posixTz)') + '\n' + \
    fn('const char* timezonePosix()') + r'''
}}
using namespace core::time;
int main() {
  assert(!strcmp(timezonePosix(), "PST8PDT,M3.2.0,M11.1.0"));            // Pacific fallback
  for (const char* bad : {"", "PST", "America/Los_Angeles", "PST8PDT;rm", "8PST",
                          "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA1"})
    assert(!setTimezoneFromPhone(bad));
  assert(!setTimezoneFromPhone(nullptr));
  assert(!strcmp(timezonePosix(), "PST8PDT,M3.2.0,M11.1.0") && g_puts == 0);
  assert(setTimezoneFromPhone("<+0530>-5:30") && g_saved == "<+0530>-5:30");
  time_t t = 0; struct tm lt; localtime_r(&t, &lt); assert(lt.tm_hour == 5 && lt.tm_min == 30);
  assert(setTimezoneFromPhone("<+0530>-5:30") && g_puts == 1);       // unchanged: no NVS write
  assert(setTimezoneFromPhone("EST5EDT,M3.2.0,M11.1.0") && !strcmp(timezonePosix(), "EST5EDT,M3.2.0,M11.1.0"));
  localtime_r(&t, &lt); assert(lt.tm_hour == 19);                     // 1970-01-01 00:00 UTC = 19:00 EST
  puts("PASS phone timezone: POSIX TZ validated, applied to localtime, saved once; Pacific fallback");
}
'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / 't.cpp').write_text(code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(p / 't.cpp'), '-o', str(p / 't')], check=True)
    subprocess.run([str(p / 't')], check=True)
