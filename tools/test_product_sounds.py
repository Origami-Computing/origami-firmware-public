"""Compare the firmware product-sound renderer with a port of the Swift reference.

The reference (ProductSound.samples, desk-sounds.ts) is transcribed below in
Python with double precision. Firmware stores recipe fields as float, so the
comparison allows a small tolerance; noise voices use the same seeded LCG.
"""
from pathlib import Path
import math, struct, subprocess, tempfile

ROOT = Path(__file__).resolve().parents[1]
RATE = 22050
SEED = 12345
NAMES = ['WaterDrop','AddMenu','Typing','TalkStart','Send','Cancel','Lock','LibraryOpen','LibraryClose']

def V(**k):
    v = dict(frequency=0, end=None, delay=0.0, attack=0.006, decay=0.12, gain=0.1, cutoff=1000, quality=0.5, noise=False)
    v.update(k); return v

def recipe(name, j):
    if name == 'WaterDrop': return [V(frequency=700*j, end=1100*j, attack=.003, decay=.04, gain=.15, cutoff=None)]
    if name == 'AddMenu': return [V(frequency=420*j, end=760*j, attack=.003, decay=.07, gain=.13, cutoff=None)]
    if name == 'Typing': return [V(frequency=900*j, attack=.001, decay=.006, gain=.05, quality=.8, noise=True), V(frequency=220*j, attack=.003, decay=.035, gain=.05, cutoff=700)]
    if name == 'TalkStart': return [V(frequency=392*j, decay=.08, gain=.07), V(frequency=523*j, delay=.06, gain=.06)]
    if name in ('Send','Cancel'): return [V(frequency=300*j, end=480*j, attack=.003, decay=.03, gain=.05, cutoff=1200), V(frequency=700*j, end=900*j, delay=.015, attack=.01, decay=.2, gain=.016, quality=.6, noise=True)]
    if name == 'Lock': return [V(frequency=150*j, end=300*j, attack=.004, decay=.06, gain=.14, cutoff=900), V(frequency=75*j, attack=.004, decay=.05, gain=.06, cutoff=400)]
    if name == 'LibraryOpen': return [V(frequency=140*j, end=112*j, delay=.06, decay=.13, gain=.15, cutoff=600), V(frequency=70*j, delay=.06, gain=.07, cutoff=300)]
    if name == 'LibraryClose': return [V(frequency=125*j, end=100*j, decay=.1, gain=.11, cutoff=550), V(frequency=62*j, decay=.09, gain=.05, cutoff=300)]

M64 = (1 << 64) - 1
def reference(voices, rate, seed):
    duration = max(v['delay'] + v['attack'] + v['decay'] + .05 for v in voices)
    out = [0.0] * math.ceil(duration * rate)
    rnd = seed
    for v in voices:
        phase = x1 = x2 = y1 = y2 = 0.0
        start = int(v['delay'] * rate); length = int((v['attack'] + v['decay'] + .05) * rate)
        end = v['end'] if v['end'] is not None else v['frequency']
        for i in range(length):
            if start + i >= len(out): break
            t = i / rate
            ramp = v['decay'] if v['cutoff'] is None else v['attack'] + v['decay']
            f = v['frequency'] * (end / v['frequency']) ** min(1, t / ramp)
            rnd = (rnd * 6364136223846793005 + 1) & M64
            s = (rnd >> 11) / (M64 >> 11) * 2 - 1 if v['noise'] else math.sin(phase)
            phase += 2 * math.pi * f / rate
            if v['cutoff'] is not None:
                w = 2 * math.pi * (f if v['noise'] else v['cutoff']) / rate
                c = math.cos(w); a = math.sin(w) / (2 * 10 ** (v['quality'] / 20))
                b0 = (1 - c) / 2; b1 = 1 - c; a0 = 1 + a
                y = (b0 * s + b1 * x1 + b0 * x2 + 2 * c * y1 - (1 - a) * y2) / a0
                x2 = x1; x1 = s; y2 = y1; y1 = y; s = y
            env = v['gain'] * t / v['attack'] if t < v['attack'] else v['gain'] * (0.0001 / v['gain']) ** min(1, (t - v['attack']) / v['decay'])
            out[start + i] += s * env * 0.6
    return out

code = r'''
#include "sfx/product_sounds.h"
#include <cstdio>
#include <vector>
using namespace sfx::product;
int main(){
  for(int s=0;s<9;++s){
    Recipe r=recipe((Sound)s,1.0f);
    size_t n=frames(r,%d.f);
    std::vector<float> out(n);
    render(r,%d.f,%dULL,out.data(),n);
    fwrite(&n,sizeof(n),1,stdout);fwrite(out.data(),sizeof(float),n,stdout);
    size_t shortN=frames(r,%d.f,false);
    if(shortN>n) return 2;
  }
}
''' % (RATE, RATE, SEED, RATE)

with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p/'t.cpp').write_text(code)
    subprocess.run(['c++','-std=c++17','-fsanitize=address,undefined','-I'+str(ROOT/'include'),str(p/'t.cpp'),'-o',str(p/'t')],check=True)
    data = subprocess.run([str(p/'t')],check=True,capture_output=True).stdout

at = 0
for name in NAMES:
    (n,) = struct.unpack_from('Q', data, at); at += 8
    got = struct.unpack_from('%df' % n, data, at); at += 4 * n
    ref = reference(recipe(name, 1.0), RATE, SEED)
    assert len(ref) == n, (name, len(ref), n)
    peak = max(abs(x) for x in ref)
    err = max(abs(a - b) for a, b in zip(got, ref))
    assert peak > 0.005, (name, peak)
    assert err <= peak * 0.02 + 1e-5, (name, err, peak)

# Also exercise production src/sfx/product_sounds.cpp for 0% mute (no TX/session open)
# and normalized kTargetPeak (0.50f, never 0.90f) under ASan/UBSan.
play_test = r'''
#include "sfx/product_sounds.h"
#include "hal/hal_audio.h"
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>
SerialLog Serial;
uint32_t millis() { return 1000; }
uint32_t esp_random() { return 3000; }
int g_volBp = 0;
hal::audio::OutputRoute g_route = hal::audio::OutputRoute::SpeakerOnly;
unsigned g_sessions = 0, g_writes = 0, g_finishes = 0;
std::vector<int16_t> g_out;
namespace core { namespace memory { void* allocPsram(const char*, size_t n) { return malloc(n); } } }
namespace hal { namespace audio {
OutputRoute getEffectiveOutputRoute() { return g_route; }
bool micReady() { return false; }
int txWrite(const int16_t* p, size_t n, size_t* w, unsigned) { ++g_writes; g_out.insert(g_out.end(), p, p + n); *w = n * 2; return 0; }
bool txFinishBuffer(unsigned) { ++g_finishes; return true; }
}}
namespace sfx {
int scaledVolumeBasisPoints() { return g_volBp; }
bool beginPlaybackSession() { ++g_sessions; return true; }
void notePlaybackActivity(uint32_t) {}
}
int main() {
  // 0% mute: returns true immediately without opening playback session or writing I2S TX.
  g_volBp = 0;
  assert(sfx::product::play(sfx::product::Sound::TalkStart));
  assert(g_sessions == 0 && g_writes == 0 && g_out.empty());
  // Speaker 100% (2000 bp) -> normalized to kSpeakerTargetPeak = 0.50f -> peak ~0.10 * 32767 = 3276.
  g_route = hal::audio::OutputRoute::SpeakerOnly;
  g_volBp = 2000;
  assert(sfx::product::play(sfx::product::Sound::TalkStart));
  assert(g_sessions == 1 && g_writes > 0 && g_finishes == 1);
  int peak = 0;
  for (int16_t s : g_out) { int a = s < 0 ? -s : s; if (a > peak) peak = a; }
  assert(peak >= 3100 && peak <= 3400); // 0.50 * 0.20 * 32767 = 3276 (never 0.90 -> 5898!)
  // Headphone 100% (3000 bp) -> normalized to kHeadphoneTargetPeak = 0.28f -> peak ~2752 (matches UI tick, never blasts).
  g_out.clear();
  g_route = hal::audio::OutputRoute::HeadphonesOnly;
  g_volBp = 3000;
  assert(sfx::product::play(sfx::product::Sound::WaterDrop));
  int hpPeak = 0;
  for (int16_t s : g_out) { int a = s < 0 ? -s : s; if (a > hpPeak) hpPeak = a; }
  assert(hpPeak >= 2600 && hpPeak <= 2900); // 0.28 * 0.30 * 32767 = 2752
  return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    (p / 'hal').mkdir(); (p / 'core').mkdir()
    (p / 'Arduino.h').write_text('#pragma once\n#include <stdint.h>\n#include <stddef.h>\n#define ESP_OK 0\n#define pdMS_TO_TICKS(x) (x)\nstruct SerialLog { template<class...A> void printf(const char*, A...) {} }; extern SerialLog Serial;\nuint32_t millis();\n')
    (p / 'esp_random.h').write_text('#pragma once\n#include <stdint.h>\nuint32_t esp_random();\n')
    (p / 'core/memory.h').write_text('#pragma once\n#include <stddef.h>\nnamespace core { namespace memory { void* allocPsram(const char*, size_t); } }\n')
    (p / 'hal/hal_audio.h').write_text('#pragma once\n#include <Arduino.h>\nnamespace hal { namespace audio { enum class OutputRoute { Both, SpeakerOnly, HeadphonesOnly, Auto }; OutputRoute getEffectiveOutputRoute(); bool micReady(); int txWrite(const int16_t*, size_t, size_t*, unsigned); bool txFinishBuffer(unsigned); } }\n')
    (p / 't.cpp').write_text(play_test)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined', '-I' + str(p), '-I' + str(ROOT / 'include'),
                    str(ROOT / 'src/sfx/product_sounds.cpp'), str(p / 't.cpp'), '-o', str(p / 't')], check=True)
    subprocess.run([str(p / 't')], check=True)
print('PASS product sounds: all nine recipes match reference within 2% of peak, 0% mute skips TX, normalized kTargetPeak=0.50')
