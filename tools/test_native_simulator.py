"""Run production native games in the host simulator (C-ABI host harness + optional lua_simulator)."""
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
HAS_LUA_SIMULATOR = (ROOT / 'tools/lua_simulator/server.py').is_file()
if HAS_LUA_SIMULATOR:
    sys.path.insert(0, str(ROOT / 'tools/lua_simulator'))
    import server

HOST_HARNESS = r'''
#include "services/kapp_abi.h"
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int app_main(int argc, char** argv);

static uint16_t g_fb[280 * 240];
static uint32_t g_nowMs = 1000;
static uint32_t g_rng = 0x12345678u;
static int g_liveAllocs = 0;
static int g_hapticActive = 0;
static int g_kresHeld = 0;
static int g_popCalls = 0;
static int g_activityCalls = 0;
static uint32_t g_storeVal = 0;
static uint8_t g_fakeAsset[64 * 64 * 2];

static void abi_nav_pop(void) { ++g_popCalls; }
static void abi_notify_activity(void) { ++g_activityCalls; }
static void abi_watchdog_feed(void) {}
static int16_t abi_w(void) { return 280; }
static int16_t abi_h(void) { return 240; }
static int16_t abi_top(void) { return 38; }
static uint16_t* abi_pixels(void) { return g_fb; }
static void abi_clear(uint16_t c) { for (int i = 0; i < 280 * 240; ++i) g_fb[i] = c; }
static void abi_fill_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) {
    (void)x; (void)y; (void)w; (void)h; (void)c;
}
static void abi_draw_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) {
    (void)x; (void)y; (void)w; (void)h; (void)c;
}
static void abi_fill_rrect(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t c) {
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)c;
}
static void abi_draw_rrect(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t c) {
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)c;
}
static void abi_fill_circle(int16_t x, int16_t y, int16_t r, uint16_t c) { (void)x; (void)y; (void)r; (void)c; }
static void abi_draw_circle(int16_t x, int16_t y, int16_t r, uint16_t c) { (void)x; (void)y; (void)r; (void)c; }
static void abi_draw_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t c) {
    (void)x0; (void)y0; (void)x1; (void)y1; (void)c;
}
static void abi_fill_tri(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int16_t x2, int16_t y2, uint16_t c) {
    (void)x0; (void)y0; (void)x1; (void)y1; (void)x2; (void)y2; (void)c;
}
static void abi_text(const char* t, int16_t x, int16_t y, uint16_t fg, uint16_t bg, uint8_t sz) {
    (void)t; (void)x; (void)y; (void)fg; (void)bg; (void)sz;
}
static void abi_mark_dirty(int16_t y, int16_t h) { (void)y; (void)h; }
static void abi_mark_all(void) {}
static void abi_chrome_bg(uint16_t c, bool r) { (void)c; (void)r; }
static void abi_sfx_tone(uint16_t f0, uint16_t f1, uint16_t d, uint8_t v) { (void)f0; (void)f1; (void)d; (void)v; }
static void abi_sfx_cue(uint8_t c) { (void)c; }
static void abi_haptic_pulse(uint32_t ms) { if (ms > 0) g_hapticActive = 1; }
static void abi_haptic_release(void) { g_hapticActive = 0; }
static bool abi_imu_ready(void) { return true; }
static bool abi_imu_axes(int32_t a[3], int32_t g[3]) {
    a[0] = 0; a[1] = 200; a[2] = 1000;
    g[0] = 0; g[1] = 50000; g[2] = 0;
    return true;
}
static bool abi_imu_accel(int32_t a[3]) { a[0] = 0; a[1] = 200; a[2] = 1000; return true; }
static bool abi_kres_avail(void) { return true; }
static const uint8_t* abi_kres_load(const char* id, size_t* out_size) {
    (void)id;
    ++g_kresHeld;
    if (out_size) *out_size = sizeof(g_fakeAsset);
    return g_fakeAsset;
}
static void abi_kres_release(const char* id) { (void)id; if (g_kresHeld > 0) --g_kresHeld; }
static uint32_t abi_store_get(const char* ns, const char* k, uint32_t def) {
    (void)ns; (void)k; return g_storeVal ? g_storeVal : def;
}
static bool abi_store_put(const char* ns, const char* k, uint32_t v) {
    (void)ns; (void)k; g_storeVal = v; return true;
}
static uint32_t abi_millis(void) { return g_nowMs; }
static uint32_t abi_micros(void) { return g_nowMs * 1000u; }
static uint32_t abi_rng(void) { g_rng = g_rng * 1664525u + 1013904223u; return g_rng; }
static void* abi_alloc(size_t n, bool psram) {
    (void)psram; void* p = malloc(n); if (p) ++g_liveAllocs; return p;
}
static void* abi_calloc(size_t c, size_t s, bool psram) {
    (void)psram; void* p = calloc(c, s); if (p) ++g_liveAllocs; return p;
}
static void* abi_realloc(void* p, size_t n, bool psram) {
    (void)psram;
    if (!p) { void* q = malloc(n); if (q) ++g_liveAllocs; return q; }
    if (n == 0) { free(p); --g_liveAllocs; return NULL; }
    return realloc(p, n);
}
static void abi_free(void* p) { if (p) { --g_liveAllocs; free(p); } }
static void abi_log(const char* m) { (void)m; }

static KamiAppAbiV1 g_abi = {
    KAMI_KAPP_ABI_VERSION, (uint32_t)sizeof(KamiAppAbiV1),
    abi_nav_pop, abi_notify_activity, abi_watchdog_feed,
    abi_w, abi_h, abi_top, abi_pixels,
    abi_clear, abi_fill_rect, abi_draw_rect, abi_fill_rrect, abi_draw_rrect,
    abi_fill_circle, abi_draw_circle, abi_draw_line, abi_fill_tri,
    abi_text, abi_text, abi_mark_dirty, abi_mark_all, abi_chrome_bg,
    abi_sfx_tone, abi_sfx_cue, abi_haptic_pulse, abi_haptic_release,
    abi_imu_ready, abi_imu_axes, abi_imu_accel,
    abi_kres_avail, abi_kres_load, abi_kres_release,
    abi_store_get, abi_store_put,
    abi_millis, abi_micros, abi_rng,
    abi_alloc, abi_calloc, abi_realloc, abi_free, abi_log
};

const KamiAppAbiV1* kami_kapp_abi_v1(void) { return &g_abi; }

int main(int argc, char** argv) {
    assert(argc == 2);
    const char* expectedId = argv[1];

    // ABI version / size guards must reject mismatches cleanly.
    g_abi.abi_version = 99u;
    void* rawDesc = NULL;
    assert(app_main(0, (char**)&rawDesc) == -1);
    g_abi.abi_version = KAMI_KAPP_ABI_VERSION;
    g_abi.struct_size = 4u;
    assert(app_main(0, (char**)&rawDesc) == -1);
    g_abi.struct_size = (uint32_t)sizeof(KamiAppAbiV1);

    assert(app_main(0, (char**)&rawDesc) == 0 && rawDesc != NULL);
    const KamiCAppDescriptor* desc = (const KamiCAppDescriptor*)rawDesc;
    assert(desc->magic == KAMI_CAPP_MAGIC);
    assert(desc->abi_version == KAMI_KAPP_ABI_VERSION);
    assert(desc->id && strcmp(desc->id, expectedId) == 0);
    assert(desc->name && desc->name[0] != '\0');
    assert(desc->on_draw != NULL);

    // Exercise 2 full lifecycle cycles: enter, 75 frames, inputs, chord, exit, re-enter.
    for (int repeat = 0; repeat < 2; ++repeat) {
        if (desc->on_enter) desc->on_enter(&g_abi);
        for (int f = 0; f < 75; ++f) {
            g_nowMs += 34u;
            if (desc->on_tick) desc->on_tick(g_nowMs);
            desc->on_draw(g_fb, 280, 240);
        }
        if (desc->on_input) {
            desc->on_input(KAMI_INPUT_BTN_C_TAP, 0);
            desc->on_input(KAMI_INPUT_SCROLL, 1);
            desc->on_input(KAMI_INPUT_SCROLL, -1);
            desc->on_input(KAMI_INPUT_BTN_B_PRESS, 0);
            for (int f = 0; f < 5; ++f) {
                g_nowMs += 34u;
                if (desc->on_tick) desc->on_tick(g_nowMs);
                desc->on_draw(g_fb, 280, 240);
            }
            desc->on_input(KAMI_INPUT_BTN_B_RELEASE, 0);
            desc->on_input(KAMI_INPUT_BTN_B_TAP, 0);
            desc->on_input(KAMI_INPUT_BTN_A_TAP, 0);
        }
        if (desc->on_chord) (void)desc->on_chord();
        if (desc->on_exit) desc->on_exit();
        assert(g_liveAllocs == 0);
        assert(g_hapticActive == 0);
    }
    return 0;
}
'''


class NativeKappHostSimulatorTests(unittest.TestCase):
    def test_all_eight_kapp_games_simulate_start_input_draw_stop_and_reenter_cleanly(self):
        games = ['tennis', 'bowling', 'golf', 'dumb_flappy_bird', 'doodle_jump', 'pong', 'tetris', 'trex']
        with tempfile.TemporaryDirectory(prefix='kami-kapp-sim-') as td:
            root = Path(td)
            harness = root / 'harness.c'
            harness.write_text(HOST_HARNESS, encoding='utf-8')
            for game in games:
                with self.subTest(game=game):
                    binary = root / f'sim_{game}'
                    subprocess.run([
                        'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined',
                        '-I' + str(ROOT / 'include'),
                        '-I' + str(ROOT / 'kapp_games/common'),
                        str(ROOT / 'kapp_games' / game / 'main.c'),
                        str(harness),
                        '-o', str(binary),
                    ], check=True)
                    subprocess.run([str(binary), game], check=True, timeout=15)


if HAS_LUA_SIMULATOR:
    class NativeTests(unittest.TestCase):
        def setUp(self):
            self.runtime = server.Runtime(server.NATIVE_BINARY)
            self.now = 1000
            self.logs = ''

        def send(self, op='frame', **data):
            self.now += 34
            self.runtime.started = time.monotonic() - self.now / 1000
            result = self.runtime.request(dict(data, op=op))
            self.logs += result.get('logs', '')
            self.assertFalse(result.get('error'), result)
            return result

        def frames(self, n):
            for _ in range(n):
                result = self.send()
            return result

        def button(self, name, edge='tap'):
            return self.send('input', type=name, edge=edge)

        def tearDown(self):
            try:
                if self.runtime.error_file:
                    self.runtime.error_file.seek(0)
                    errors = self.runtime.error_file.read().decode(errors='replace')
                    self.assertNotIn('runtime error:', errors)
                    self.assertNotIn('ERROR: AddressSanitizer', errors)
            finally:
                self.runtime.close()

        def test_all_catalog_apps_start_input_stop_and_reenter_without_retained_resources(self):
            entries = [e for e in server.store.catalog(native_preview=True) if e.get('preview')]
            self.assertEqual(len(entries), 15)
            for entry in entries:
                for repeat in range(2):
                    self.send('environment', tilt=0, noise=35, failure=False)
                    loaded = self.send('load', id=entry['id'])
                    self.assertTrue(loaded['running'], entry['id'])
                    self.frames(75)
                    self.button('C')
                    self.send('input', type='scroll', delta=1)
                    self.button('B', 'down')
                    self.frames(5)
                    self.button('B', 'up')
                    self.frames(5)
                    stopped = self.send('stop')
                    self.assertFalse(stopped['running'])
                    self.assertEqual(stopped['resources'], {'gyro': 0, 'microphone': 0}, entry['id'])


if __name__ == '__main__':
    unittest.main()
