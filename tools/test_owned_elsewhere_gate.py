"""Exercise net_poll's owned-by-another-account revision gate (actual code).

A 409 device_owned_by_another_account blocks registration and the agent socket
for that backend revision only; the next revision (a new key, including the
owner's key again) must clear it, for even and odd revisions alike.
"""
from pathlib import Path
import re, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
s = (ROOT / 'src/services/net_poll.cpp').read_text()
def fn(signature):
    a = s.index(signature); i = s.index('{', a) + 1; depth = 1
    while depth: depth += (s[i] == '{') - (s[i] == '}'); i += 1
    return s[a:i]
store = re.search(r's_ownedElsewhereRevision\.store\(([^;]*)\);', s).group(1)
code = '''#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
std::atomic<uint32_t> s_ownedElsewhereRevision{0};
''' + fn('bool ownedElsewhere(uint32_t revision)') + '''
struct Request { uint32_t revision; };
void answered409(Request request) { s_ownedElsewhereRevision.store(''' + store + '''); }
int main() {
  for (uint32_t rev : {0u, 1u, 4u, 5u, 0xFFFFFFFEu}) {
    s_ownedElsewhereRevision.store(0);
    assert(!ownedElsewhere(rev));
    answered409(Request{rev});
    assert(ownedElsewhere(rev));           // same key: stays blocked, no retry loop
    assert(!ownedElsewhere(rev + 1u));      // next key (e.g. back to the owner): cleared
    assert(!ownedElsewhere(rev + 2u));
  }
  puts("PASS owned-elsewhere gate: blocks only the revision that got 409, cleared by the next one (even/odd/wrap)");
}
'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / 'test.cpp').write_text(code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(p / 'test.cpp'), '-o', str(p / 'check')], check=True)
    subprocess.run([str(p / 'check')], check=True)
