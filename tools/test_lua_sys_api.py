#!/usr/bin/env python3
"""Real vendored Lua + VM + api.cpp + api_sys.cpp under ASan/UBSan.

Verifies kami.millis(), kami.sys.millis() (monotonic integer uptime ms,
identical values, checkKamiExecution deadline enforcement) and kami.sys.time().
"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

CODE = r'''
#include <Arduino.h>
#include "core/board_time.h"
#include "ui/scene.h"
#include "widgets/api.h"
#include "widgets/api_registry.h"
#include "widgets/vm.h"

#include <cassert>
#include <cstdio>
#include <cstring>

namespace core {
namespace time {
bool g_synced = false;
bool isSynced() { return g_synced; }
bool timezoneConfigured() { return g_synced; }
void formatClockHHMM(char* buf, size_t buf_len) {
    if (!buf || !buf_len) return;
    if (!g_synced) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, buf_len, "12:34");
}
}  // namespace time
}  // namespace core

namespace ui {
namespace scene {
Scene::~Scene() = default;
}  // namespace scene
}  // namespace ui

namespace widgets {
void setKamiScene(lua_State*, ui::scene::Scene*) {}

static int l_advance(lua_State* L) {
    hostClock() += (uint32_t)luaL_checkinteger(L, 1);
    return 0;
}

const api::Namespace& drawNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"draw", fns, nullptr, nullptr};
    return ns;
}
const api::Namespace& deviceNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"device", fns, nullptr, nullptr};
    return ns;
}
const api::Namespace& timerNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"timer", fns, nullptr, nullptr};
    return ns;
}
const api::Namespace& capabilitiesNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"capabilities", fns, nullptr, nullptr};
    return ns;
}
const api::Namespace& transitNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"transit", fns, nullptr, nullptr};
    return ns;
}
const api::Namespace& httpNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"http", fns, nullptr, nullptr};
    return ns;
}
const api::Namespace& hapticsNamespace() {
    static const luaL_Reg fns[] = {{nullptr, nullptr}};
    static const api::Namespace ns{"haptics", fns, nullptr, nullptr};
    return ns;
}
const api::Namespace& soundNamespace() {
    static const luaL_Reg fns[] = {{"advance", l_advance}, {nullptr, nullptr}};
    static const api::Namespace ns{"sound", fns, nullptr, nullptr};
    return ns;
}
}  // namespace widgets

int main() {
    widgets::LuaVm vm;
    hostClock() = 1000;
    assert(vm.open(128 * 1024));

    const char* script = R"(
        assert(type(kami.millis) == 'function')
        assert(type(kami.sys.millis) == 'function')
        local m0 = kami.millis()
        local s0 = kami.sys.millis()
        assert(math.type(m0) == 'integer' and m0 == 1000)
        assert(math.type(s0) == 'integer' and s0 == 1000)

        local t0 = kami.sys.time()
        assert(type(t0) == 'table' and t0.synced == false and t0.hour == nil)

        local last = m0
        function widget.start()
            local a = kami.millis()
            local b = kami.sys.millis()
            assert(math.type(a) == 'integer' and math.type(b) == 'integer')
            assert(a == b and a >= last)
            last = a
        end

        function widget.tick(now)
            local a = kami.millis()
            local b = kami.sys.millis()
            assert(math.type(a) == 'integer' and math.type(b) == 'integer')
            assert(a == b and a == now and a > last)
            kami.sound.advance(15)
            local c = kami.sys.millis()
            local d = kami.millis()
            assert(c == a + 15 and d == c)
            last = c
        end

        function widget.draw(now)
            local a = kami.millis()
            local b = kami.sys.millis()
            assert(a == b and a == now and a >= last)
            local t = kami.sys.time()
            assert(t.synced == true and t.hhmm == '12:34' and math.type(t.epoch) == 'integer')
        end
    )";

    assert(vm.loadScript(script, strlen(script), "=sys-api"));

    hostClock() = 1250;
    assert(vm.callStart());

    hostClock() = 2000;
    assert(vm.callTick(2000));
    assert(hostClock() == 2015);

    core::time::g_synced = true;
    ui::scene::Scene scene;
    hostClock() = 2500;
    assert(vm.buildScene(scene, 2500, 280, 210));
    vm.close();
    assert(!vm.isOpen() && vm.liveBytes() == 0);

    // Both kami.millis() and kami.sys.millis() enforce checkKamiExecution(L).
    const char* deadlineScripts[] = {
        "function widget.tick() kami.sound.advance(101); return kami.millis() end",
        "function widget.tick() kami.sound.advance(101); return kami.sys.millis() end",
    };
    for (const char* s : deadlineScripts) {
        hostClock() = 5000;
        assert(vm.open(128 * 1024));
        assert(vm.loadScript(s, strlen(s), "=millis-deadline"));
        assert(!vm.callTick(5000) && vm.faulted() && strstr(vm.error(), "instruction budget"));
        vm.close();
        assert(!vm.isOpen() && vm.liveBytes() == 0);
    }

    puts("PASS real Lua kami.millis() and kami.sys.millis(): monotonic integer ms, deadline check, kami.sys.time()");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='kami-lua-sys-api-') as directory:
    r = Path(directory)
    (r / 'TB_TFT_eSPI.h').write_text('#pragma once\nclass TFT_eSPI;class TFT_eSprite;\n')
    (r / 'ui').mkdir()
    (r / 'ui/draw.h').write_text('#pragma once\n#include <stdint.h>\nnamespace ui {struct Rect {int16_t x,y,w,h;};}\n')
    (r / 'Arduino.h').write_text(
        '#pragma once\n'
        '#include <cstdio>\n'
        '#include <stdint.h>\n'
        'inline uint32_t& hostClock(){static uint32_t t=0;return t;}\n'
        'inline uint32_t millis(){return hostClock();}\n'
        'struct HostLog {template<class... T> void printf(const char*,T...){} void println(const char*){}};\n'
        'static HostLog Serial;\n'
    )
    (r / 'esp_heap_caps.h').write_text(
        '#pragma once\n'
        '#include <cstdlib>\n'
        '#define MALLOC_CAP_SPIRAM 0\n'
        'inline void heap_caps_free(void* p){free(p);}\n'
        'inline void* heap_caps_realloc(void* p,size_t n,int){return realloc(p,n);}\n'
    )
    (r / 'test.cpp').write_text(CODE)

    arduinojson = os.environ.get(
        'ARDUINOJSON_SRC',
        str(ROOT / '.pio/libdeps/esp32-s3-menu-n16r8/ArduinoJson/src'),
    )
    if not Path(arduinojson).exists():
        arduinojson = str(ROOT / '.pio/libdeps/esp32-s3-menu-n16r8-production/ArduinoJson/src')

    flags = [
        '-fsanitize=address,undefined',
        '-fno-sanitize-recover=all',
        '-g',
        '-I' + str(r),
        '-I' + str(ROOT / 'include'),
        '-I' + str(ROOT / 'lib/lua/src'),
        '-I' + arduinojson,
    ]
    objects = []
    for c in (ROOT / 'lib/lua/src').glob('*.c'):
        o = r / (c.stem + '.o')
        subprocess.run(['cc', '-std=c99', *flags, '-c', str(c), '-o', str(o)], check=True)
        objects.append(str(o))

    sources = [
        str(ROOT / 'src/widgets/vm.cpp'),
        str(ROOT / 'src/widgets/api.cpp'),
        str(ROOT / 'src/widgets/api_sys.cpp'),
    ]
    subprocess.run(
        ['c++', '-std=c++17', *flags, str(r / 'test.cpp'), *sources, *objects, '-o', str(r / 'test')],
        check=True,
    )
    subprocess.run([str(r / 'test')], check=True, timeout=15)
