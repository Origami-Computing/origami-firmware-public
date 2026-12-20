"""A relay the phone keeps closing right after opening is treated as unusable (actual phone_link code)."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
s = (ROOT / 'src/services/phone_link.cpp').read_text()
def fn(sig):
    a = s.index(sig); i = s.index('{', a) + 1; d = 1
    while d: d += (s[i] == '{') - (s[i] == '}'); i += 1
    return s[a:i]
consts = s[s.index('constexpr uint32_t kFlapWindowMs'):s.index('void noteRelayFlap')]
# The flap state feeds both the agent route and the D3 Wi-Fi decision.
assert '!relayFlapping(millis())' in fn('bool agentRelayCapable()')
assert '!relayFlapping(now)' in fn('void serviceRadioPolicy(uint32_t now, bool encrypted)')
# A relay asked for (agent.connect) and never opened within 10 s takes the same hold, also while Wi-Fi is parked.
assert 'serviceRelayAnswer(now);' in fn('void serviceRadioPolicy(uint32_t now, bool encrypted)')
# D3 parks Wi-Fi only once the phone has actually opened a relay this link session.
assert 's_relayProven &&' in fn('void serviceRadioPolicy(uint32_t now, bool encrypted)')
assert 'if (open) s_relayProven = true;' in fn('void setRelayOpen(bool open, const char* why)')
assert 's_relayProven = false;' in fn('void resetSession()')
assert 'holdRelay(now, "phone never opened the requested relay")' in fn('void serviceRelayAnswer(uint32_t now)')
code = '#include <atomic>\n#include <cassert>\n#include <cstdint>\n#include <cstdio>\nstruct{void print(const char*){} void println(const char*){}}Serial;\n' + consts + \
    fn('void noteRelayFlap(bool open, uint32_t now)') + fn('bool relayFlapping(uint32_t now)') + r'''
int main(){
 uint32_t t=1000;
 for(int i=0;i<2;++i){noteRelayFlap(true,t);t+=500;noteRelayFlap(false,t);t+=3000;}
 assert(!relayFlapping(t));
 noteRelayFlap(true,t);t+=500;noteRelayFlap(false,t);assert(relayFlapping(t));
 assert(relayFlapping(t+59000)&&!relayFlapping(t+60001));
 t+=70000;noteRelayFlap(true,t);t+=20000;noteRelayFlap(false,t);assert(!relayFlapping(t));
 puts("PASS relay flap: 3 quick closes in 60 s -> unusable 60 s (agent and D3 use Wi-Fi); a long-lived relay is not a flap");
}'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d) / 't.cpp'; p.write_text(code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', str(p), '-o', d + '/t'], check=True)
    subprocess.run([d + '/t'], check=True)
