#!/usr/bin/env python3
"""Host ASan+UBSan positive & adversarial regression suite for F04 (KamiAppAbiV1 Sandbox + Symbol Strip).

Zero external Python dependencies (stdlib only). Compiles and executes the REAL
production `src/control/kapp_abi.cpp` and `src/control/native_apps.cpp` under
AddressSanitizer + UndefinedBehaviorSanitizer:

  1. Positive Proof:
     - `tools/build_kapp_games.py` builds all 8/8 mounted `.kapp` ELFs with 0 `_Z*` symbols.
     - `src/services/native_app_symbols.inc` exports `kami_kapp_abi_v1` + minimal C runtime,
       with 0 `_Z*` legacy C++ exports and 0 raw heap/OS bypasses (`malloc`, `heap_caps_*`, `Serial`, `delay`).
     - `src/control/kapp_abi.cpp` contains 0 `hal::imu::read*` / `hal/hal_imu.h` references and
       reads IMU exclusively via `services::sys_hw::imuSnapshot()`.
     - Valid `"kapp_<app_id>"` store reads/writes succeed for short IDs (`trex`) and long IDs
       (`doodle_jump`, `dumb_flappy_bird` mapped collision-free within ESP-IDF's 15-char NVS cap).
     - Bounded `mem_alloc`/`mem_calloc`/`mem_realloc`/`mem_free` succeed and track exact bytes.
     - Real `.kapp` game sources (`trex`, `doodle_jump`, `dumb_flappy_bird`, `tennis`) run end-to-end
       against the hardened ABI session with store + IMU snapshot reads passing cleanly.

  2. Negative / Adversarial Proof:
     - Adversarial `.kapp` calling `store_put_u32` / `store_get_u32` on `"secrets"`, `"ota"`,
       `"onboarding"`, `"wifi"`, `"shipping"`, `"account"`, `""`, `nullptr`, `"kapp_"`, or
       cross-app `"kapp_other"` is HARD DENIED (returns `false`/fallback; underlying store untouched).
     - Spoofed `app_id = "secrets"` still cannot access firmware `"secrets"`; invalid `app_id = "../secrets"`
       fails closed on all store ops.
     - `abiImuReadAxes` / `abiImuReadAccel` prove 0 direct `Wire1` / `hal::imu` reads and return
       `false` cleanly when `sys_hw::imuSnapshot()` is not ready/valid.
     - Over-cap allocations, calloc multiplication overflow, over-cap reallocs, unowned/foreign
       `mem_free`/`mem_realloc`, and double-free are safely rejected without crashing.
     - Intentional leaked allocations from an adversarial `.kapp` are 100% reclaimed on `cappExit()`
       teardown (`0 B` leaked under ASan/LeakSanitizer).
"""
from __future__ import annotations

import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

EXPECTED_GAMES = [
    "tennis",
    "bowling",
    "golf",
    "dumb_flappy_bird",
    "doodle_jump",
    "pong",
    "tetris",
    "trex",
]

FORBIDDEN_BYPASS_SYMBOLS = {
    "malloc",
    "calloc",
    "realloc",
    "free",
    "heap_caps_malloc",
    "heap_caps_calloc",
    "heap_caps_realloc",
    "heap_caps_free",
    "heap_caps_get_free_size",
    "heap_caps_get_largest_free_block",
    "Serial",
    "HWCDCSerial",
    "delay",
    "millis",
    "micros",
    "esp_random",
    "time",
}


def audit_symbol_surface_and_sources() -> None:
    inc_path = ROOT / "src" / "services" / "native_app_symbols.inc"
    inc_text = inc_path.read_text(encoding="utf-8")
    exported = re.findall(r'\{\s*"([^"]+)"\s*,\s*reinterpret_cast<void\*>', inc_text)
    assert exported, "native_app_symbols.inc has no exported symbols"
    assert len(exported) == len(set(exported)), "duplicate symbol in native_app_symbols.inc"

    sym_set = set(exported)
    assert "kami_kapp_abi_v1" in sym_set, "kami_kapp_abi_v1 must be exported"

    mangled = [s for s in exported if s.startswith("_Z")]
    assert not mangled, f"Found {len(mangled)} forbidden _Z* C++ export(s): {mangled[:10]}"

    bypasses = sorted(sym_set & FORBIDDEN_BYPASS_SYMBOLS)
    assert not bypasses, f"Found forbidden sandbox-bypass export(s): {bypasses}"

    abi_cpp = (ROOT / "src" / "control" / "kapp_abi.cpp").read_text(encoding="utf-8")
    assert "hal/hal_imu.h" not in abi_cpp, "kapp_abi.cpp must not include hal/hal_imu.h"
    assert "hal::imu::" not in abi_cpp, "kapp_abi.cpp must not call hal::imu:: directly"
    assert "services::sys_hw::imuSnapshot()" in abi_cpp, "kapp_abi.cpp must read services::sys_hw::imuSnapshot()"

    # Verify every store_* call in kapp_games/* uses "kapp_<game_id>".
    store_call_re = re.compile(r'store_(?:get|put)_u32\s*\(\s*"([^"]+)"')
    for game_id in EXPECTED_GAMES:
        cpp_path = ROOT / "kapp_games" / game_id / "main.cpp"
        c_path = ROOT / "kapp_games" / game_id / "main.c"
        src_path = cpp_path if cpp_path.is_file() else c_path
        src = src_path.read_text(encoding="utf-8")
        for ns in store_call_re.findall(src):
            expected_ns = f"kapp_{game_id}"
            assert ns == expected_ns, (
                f"{src_path.relative_to(ROOT)} uses store namespace '{ns}', expected '{expected_ns}'"
            )

    print(
        f"PASS static audit: native_app_symbols.inc has {len(exported)} clean C exports "
        f"(0 _Z*, 0 heap/OS bypasses); kapp_abi.cpp uses sys_hw::imuSnapshot() with 0 hal::imu calls"
    )


def verify_all_eight_kapp_builds(tmp: Path) -> None:
    out_dir = tmp / "kapp_games"
    subprocess.run(
        [sys.executable, str(ROOT / "tools" / "build_kapp_games.py"), "--out", str(out_dir), "--quiet"],
        check=True,
    )
    manifest = json.loads((out_dir / "manifest.json").read_text(encoding="utf-8"))
    games = manifest["games"]
    assert len(games) == 8, f"Expected 8 games, got {len(games)}"
    built_ids = [g["id"] for g in games]
    assert built_ids == EXPECTED_GAMES, f"Unexpected game list: {built_ids}"

    inc_text = (ROOT / "src" / "services" / "native_app_symbols.inc").read_text(encoding="utf-8")
    exported = set(re.findall(r'\{\s*"([^"]+)"\s*,\s*reinterpret_cast<void\*>', inc_text))
    for g in games:
        imports = g["imports"]
        assert "kami_kapp_abi_v1" in imports, f"{g['id']} missing kami_kapp_abi_v1 import"
        assert not any(s.startswith("_Z") for s in imports), f"{g['id']} imports _Z*: {imports}"
        missing = [s for s in imports if s not in exported]
        assert not missing, f"{g['id']} imports unexported symbol(s): {missing}"

    print("PASS 8/8 .kapp ELF build audit: 0 _Z* imports, 100% resolved by hardened native_app_symbols.inc")


def write_stub_headers(inc_dir: Path) -> None:
    for sub in ("core", "services", "hal", "ui", "scene"):
        (inc_dir / sub).mkdir(parents=True, exist_ok=True)

    (inc_dir / "Arduino.h").write_text(
        "#pragma once\n#include <stddef.h>\n#include <stdint.h>\n",
        encoding="utf-8",
    )
    (inc_dir / "TB_TFT_eSPI.h").write_text(
        "#pragma once\nclass TFT_eSprite;\n",
        encoding="utf-8",
    )
    (inc_dir / "hal" / "hal_display.h").write_text(
        """#pragma once
#include <stdint.h>
class TFT_eSprite {
 public:
  uint16_t buf[280 * 240]{};
  void* getPointer() { return buf; }
  int width() const { return 280; }
  int height() const { return 240; }
};
namespace hal { namespace display { inline int dirtyCalls = 0; inline void markAllDirty() { ++dirtyCalls; } } }
""",
        encoding="utf-8",
    )
    (inc_dir / "ui" / "nav_controls.h").write_text("#pragma once\n", encoding="utf-8")
    (inc_dir / "nav_handler.h").write_text(
        """#pragma once
#include "app.h"
struct NavHandler {
  static NavHandler& instance();
  bool open(App* app);
};
""",
        encoding="utf-8",
    )
    (inc_dir / "services" / "sys_hw.h").write_text(
        """#pragma once
#include <cstdint>
namespace services {
namespace sys_hw {
struct ImuSnapshot {
  bool     ready          = false;
  bool     valid          = false;
  bool     gyroValid      = false;
  int32_t  accelMg[3]     = {0, 0, 0};
  int32_t  gyroMdps[3]    = {0, 0, 0};
  uint32_t tapSeq         = 0;
  uint32_t lastTapMs      = 0;
  uint32_t sampledMs      = 0;
  uint32_t readDurationUs = 0;
  uint32_t readCount      = 0;
  uint32_t failCount      = 0;
  uint32_t seq            = 0;
};
ImuSnapshot imuSnapshot();
}  // namespace sys_hw
}  // namespace services
""",
        encoding="utf-8",
    )


def run_sandbox_asan_harness(tmp: Path) -> None:
    stubs = tmp / "stubs"
    write_stub_headers(stubs)

    harness_cpp = tmp / "sandbox_harness.cpp"
    harness_cpp.write_text(
        r"""
#include "app.h"
#include "control/native_apps.h"
#include "core/kres.h"
#include "core/store.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "services/kapp_abi.h"
#include "services/native_apps.h"
#include "services/sys_hw.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

// ── Mock underlying NVS store + telemetry counters ──────────────────────────
namespace {
std::map<std::pair<std::string, std::string>, uint32_t> g_store;
size_t g_storeGetCalls = 0;
size_t g_storePutCalls = 0;
std::string g_lastStoreNs;

services::sys_hw::ImuSnapshot g_imuSnap{};
size_t g_sysHwSnapshotCalls = 0;
size_t g_directWire1ImuReads = 0;  // Must remain strictly 0!

// Mock NavHandler & native_apps loader state for end-to-end lifecycle tests.
bool g_navDeny = false;
App* g_lastOpenedApp = nullptr;
bool g_nativeReady = false;
bool g_nativeActive = false;
bool g_nativeRetired = false;
void* g_nextDescriptor = nullptr;
}  // namespace

namespace core {
namespace store {
uint32_t getU32Ro(const char* ns, const char* key, uint32_t def) {
  ++g_storeGetCalls;
  assert(ns && ns[0] && strlen(ns) < 16u);  // Enforce real ESP-IDF NVS 15-char cap!
  assert(key && key[0] && strlen(key) < 16u);
  g_lastStoreNs = ns;
  auto it = g_store.find({ns, key});
  return it != g_store.end() ? it->second : def;
}

bool putU32(const char* ns, const char* key, uint32_t val) {
  ++g_storePutCalls;
  assert(ns && ns[0] && strlen(ns) < 16u);  // Enforce real ESP-IDF NVS 15-char cap!
  assert(key && key[0] && strlen(key) < 16u);
  g_lastStoreNs = ns;
  g_store[{ns, key}] = val;
  return true;
}
}  // namespace store
}  // namespace core

namespace services {
namespace sys_hw {
ImuSnapshot imuSnapshot() {
  ++g_sysHwSnapshotCalls;
  return g_imuSnap;
}
}  // namespace sys_hw

namespace native_apps {
bool activate(void*& out) {
  if (!g_nativeReady) return false;
  g_nativeReady = false;
  g_nativeActive = true;
  g_nativeRetired = false;
  out = g_nextDescriptor;
  return true;
}
void retire() {
  assert(g_nativeActive);
  g_nativeRetired = true;
}
void collect() {
  if (g_nativeRetired) {
    g_nativeActive = false;
    g_nativeRetired = false;
  }
}
}  // namespace native_apps
}  // namespace services

// Sentinel direct-IMU functions: if anything in kapp_abi.cpp ever linked/called them,
// this counter would increment and fail the test.
namespace hal {
namespace imu {
bool readAxes(int32_t[3], int32_t[3]) { ++g_directWire1ImuReads; return false; }
bool readAcceleration(int32_t[3]) { ++g_directWire1ImuReads; return false; }
}  // namespace imu
}  // namespace hal

NavHandler& NavHandler::instance() {
  static NavHandler nh;
  return nh;
}

bool NavHandler::open(App* app) {
  g_lastOpenedApp = app;
  if (g_navDeny) return false;
  if (app && app->initialScreen && app->initialScreen->onEnter) {
    app->initialScreen->onEnter();
  }
  return true;
}

// ── Adversarial .kapp module (leaks heap + attacks store + probes IMU) ──────
namespace {
const KamiAppAbiV1* g_evilAbi = nullptr;
bool g_evilSecretsPutDenied = false;
bool g_evilOtaPutDenied = false;
bool g_evilOnboardingPutDenied = false;
bool g_evilWifiPutDenied = false;
bool g_evilCrossAppPutDenied = false;
bool g_evilOverCapDenied = false;
bool g_evilImuReadOk = false;

void evilEnter(const KamiAppAbiV1* abi) {
  g_evilAbi = abi;
  // Leak 3 allocations deliberately via alloc, calloc, realloc and never free them!
  void* a = abi->mem_alloc(1024u, true);
  assert(a != nullptr);
  memset(a, 0xAA, 1024u);

  void* b = abi->mem_calloc(64u, 8u, false);
  assert(b != nullptr);
  for (size_t i = 0; i < 512u; ++i) assert(static_cast<uint8_t*>(b)[i] == 0u);

  void* c = abi->mem_alloc(256u, true);
  assert(c != nullptr);
  memset(c, 0x55, 256u);
  void* c2 = abi->mem_realloc(c, 2048u, true);
  assert(c2 != nullptr);
  assert(static_cast<uint8_t*>(c2)[0] == 0x55u);
  assert(static_cast<uint8_t*>(c2)[255] == 0x55u);

  // Over-cap allocation (> 768 KiB default cap) MUST be denied.
  g_evilOverCapDenied = (abi->mem_alloc(800u * 1024u, true) == nullptr);
}

void evilTick(uint32_t) {
  assert(g_evilAbi != nullptr);
  // Attack privileged firmware namespaces + another app's namespace.
  g_evilSecretsPutDenied    = !g_evilAbi->store_put_u32("secrets", "token", 0xBADu);
  g_evilOtaPutDenied        = !g_evilAbi->store_put_u32("ota", "channel", 0xBADu);
  g_evilOnboardingPutDenied = !g_evilAbi->store_put_u32("onboarding", "offered", 0u);
  g_evilWifiPutDenied       = !g_evilAbi->store_put_u32("wifi", "pass", 0xBADu);
  g_evilCrossAppPutDenied   = !g_evilAbi->store_put_u32("kapp_trex", "best", 999999u);

  int32_t acc[3] = {0, 0, 0};
  int32_t gyr[3] = {0, 0, 0};
  g_evilImuReadOk = g_evilAbi->imu_read_axes(acc, gyr) &&
                    acc[0] == 110 && acc[1] == -220 && acc[2] == 980 &&
                    gyr[0] == 1500 && gyr[1] == -3200 && gyr[2] == 400;
}

void evilDraw(uint16_t*, int16_t, int16_t) {}
void evilExit() {
  // Deliberately DO NOT free any of the 3 allocations (1024 + 512 + 2048 = 3584 B)!
}

KamiCAppDescriptor g_evilDesc = {
    KAMI_CAPP_MAGIC, KAMI_KAPP_ABI_VERSION,
    "evil_app", "Evil App",
    evilEnter, evilExit, evilTick, nullptr, nullptr, evilDraw,
};
}  // namespace

static void testStoreSandboxing(const KamiAppAbiV1* abi) {
  // Pre-seed sensitive firmware namespaces + another app's namespace.
  g_store.clear();
  g_store[{"secrets", "token"}]       = 0xCAFEBABEu;
  g_store[{"ota", "channel"}]         = 42u;
  g_store[{"onboarding", "offered"}]  = 1u;
  g_store[{"wifi", "ssid"}]           = 7u;
  g_store[{"shipping", "locked"}]     = 1u;
  g_store[{"account", "uid"}]         = 9001u;
  g_store[{"kapp_other", "best"}]     = 321u;
  g_store[{"kapp_trex", "best"}]      = 777u;

  // 1. Inactive session MUST fail closed on all store ops.
  services::kapp_abi::endSession();
  const size_t baseGets = g_storeGetCalls;
  const size_t basePuts = g_storePutCalls;
  assert(!abi->store_put_u32("kapp_trex", "best", 1u));
  assert(abi->store_get_u32("kapp_trex", "best", 55u) == 55u);
  assert(g_storeGetCalls == baseGets && g_storePutCalls == basePuts);

  // 2. Positive: short app_id ("trex") -> exact NVS namespace "kapp_trex".
  services::kapp_abi::beginSession("trex");
  assert(strcmp(services::kapp_abi::activeAppId(), "trex") == 0);
  assert(strcmp(services::kapp_abi::scopedStoreNamespace(), "kapp_trex") == 0);
  assert(abi->store_get_u32("kapp_trex", "best", 0u) == 777u);
  assert(abi->store_put_u32("kapp_trex", "best", 1234u));
  assert(abi->store_get_u32("kapp_trex", "best", 0u) == 1234u);
  assert((g_store[{"kapp_trex", "best"}] == 1234u));

  // 3. Adversarial: denied namespaces MUST NOT touch core::store!
  const char* const forbiddenNs[] = {
      "secrets", "ota", "onboarding", "wifi", "shipping", "account",
      "trex", "", "kapp_", "kapp_other", "kapp_trex_extra", "kapp_doodle_jump",
      "kapp_TREX", "../secrets",
  };
  const size_t beforeAttackGets = g_storeGetCalls;
  const size_t beforeAttackPuts = g_storePutCalls;
  for (const char* badNs : forbiddenNs) {
    assert(!abi->store_put_u32(badNs, "token", 0xDEADu));
    assert(abi->store_get_u32(badNs, "token", 0x1357u) == 0x1357u);
  }
  assert(!abi->store_put_u32(nullptr, "token", 1u));
  assert(abi->store_get_u32(nullptr, "token", 99u) == 99u);
  assert(!abi->store_put_u32("kapp_trex", nullptr, 1u));
  assert(!abi->store_put_u32("kapp_trex", "", 1u));
  assert(!abi->store_put_u32("kapp_trex", "key_longer_than_15_chars", 1u));
  assert(abi->store_get_u32("kapp_trex", "key_longer_than_15_chars", 88u) == 88u);
  assert(g_storeGetCalls == beforeAttackGets);
  assert(g_storePutCalls == beforeAttackPuts);

  // Verify sensitive firmware values are 100% untouched.
  assert((g_store[{"secrets", "token"}] == 0xCAFEBABEu));
  assert((g_store[{"ota", "channel"}] == 42u));
  assert((g_store[{"onboarding", "offered"}] == 1u));
  assert((g_store[{"wifi", "ssid"}] == 7u));
  assert((g_store[{"shipping", "locked"}] == 1u));
  assert((g_store[{"account", "uid"}] == 9001u));
  assert((g_store[{"kapp_other", "best"}] == 321u));

  // 4. Positive: long app_ids (> 10 chars -> > 15 chars with "kapp_") map collision-free into 15-char NVS.
  services::kapp_abi::beginSession("doodle_jump");
  const std::string doodleNvs = services::kapp_abi::scopedStoreNamespace();
  assert(doodleNvs.size() == 15u && doodleNvs.rfind("kapp_", 0) == 0);
  assert(abi->store_put_u32("kapp_doodle_jump", "best", 5678u));
  assert(abi->store_get_u32("kapp_doodle_jump", "best", 0u) == 5678u);
  assert(!abi->store_put_u32("doodle", "best", 1u));
  assert(!abi->store_put_u32("kapp_trex", "best", 1u));

  services::kapp_abi::beginSession("dumb_flappy_bird");
  const std::string flappyNvs = services::kapp_abi::scopedStoreNamespace();
  assert(flappyNvs.size() == 15u && flappyNvs.rfind("kapp_", 0) == 0);
  assert(flappyNvs != doodleNvs);
  assert(abi->store_put_u32("kapp_dumb_flappy_bird", "best", 99u));
  assert(abi->store_get_u32("kapp_dumb_flappy_bird", "best", 0u) == 99u);
  assert(!abi->store_put_u32("kapp_doodle_jump", "best", 1u));

  // 5. Adversarial: spoofed app_id = "secrets" can NEVER touch firmware "secrets"!
  services::kapp_abi::beginSession("secrets");
  assert(strcmp(services::kapp_abi::scopedStoreNamespace(), "kapp_secrets") == 0);
  assert(!abi->store_put_u32("secrets", "token", 0u));
  assert(abi->store_get_u32("secrets", "token", 77u) == 77u);
  assert((g_store[{"secrets", "token"}] == 0xCAFEBABEu));
  assert(abi->store_put_u32("kapp_secrets", "score", 5u));
  assert(abi->store_get_u32("kapp_secrets", "score", 0u) == 5u);

  // 6. Adversarial: invalid app_id ("../secrets", "", nullptr) fails closed completely.
  for (const char* badId : {"../secrets", "", "has space", "a/b", "a.b"}) {
    services::kapp_abi::beginSession(badId);
    assert(services::kapp_abi::activeAppId()[0] == '\0');
    assert(!abi->store_put_u32("kapp_secrets", "score", 1u));
    assert(!abi->store_put_u32("secrets", "token", 1u));
  }
  services::kapp_abi::beginSession(nullptr);
  assert(services::kapp_abi::activeAppId()[0] == '\0');
  assert(!abi->store_put_u32("kapp_trex", "best", 1u));
  services::kapp_abi::endSession();
}

static void testImuViaSysHwSnapshot(const KamiAppAbiV1* abi) {
  g_sysHwSnapshotCalls = 0;
  g_directWire1ImuReads = 0;

  // Not ready -> returns false cleanly.
  g_imuSnap = {};
  int32_t acc[3] = {1, 2, 3};
  int32_t gyr[3] = {4, 5, 6};
  assert(!abi->imu_ready());
  assert(!abi->imu_read_accel(acc));
  assert(!abi->imu_read_axes(acc, gyr));

  // Ready + valid + gyroValid -> returns exact snapshot values.
  g_imuSnap.ready       = true;
  g_imuSnap.valid       = true;
  g_imuSnap.gyroValid   = true;
  g_imuSnap.accelMg[0]  = 110;
  g_imuSnap.accelMg[1]  = -220;
  g_imuSnap.accelMg[2]  = 980;
  g_imuSnap.gyroMdps[0] = 1500;
  g_imuSnap.gyroMdps[1] = -3200;
  g_imuSnap.gyroMdps[2] = 400;

  assert(abi->imu_ready());
  assert(abi->imu_read_accel(acc));
  assert(acc[0] == 110 && acc[1] == -220 && acc[2] == 980);

  acc[0] = acc[1] = acc[2] = 0;
  gyr[0] = gyr[1] = gyr[2] = 0;
  assert(abi->imu_read_axes(acc, gyr));
  assert(acc[0] == 110 && acc[1] == -220 && acc[2] == 980);
  assert(gyr[0] == 1500 && gyr[1] == -3200 && gyr[2] == 400);

  // Ready + valid, gyro disabled -> gyro cleanly zeroed (no uninitialized garbage).
  g_imuSnap.gyroValid = false;
  gyr[0] = 999; gyr[1] = 888; gyr[2] = 777;
  assert(abi->imu_read_axes(acc, gyr));
  assert(acc[0] == 110 && acc[1] == -220 && acc[2] == 980);
  assert(gyr[0] == 0 && gyr[1] == 0 && gyr[2] == 0);

  // Null pointers rejected cleanly.
  assert(!abi->imu_read_accel(nullptr));
  assert(!abi->imu_read_axes(nullptr, gyr));
  assert(!abi->imu_read_axes(acc, nullptr));

  // Restore gyroValid for adversarial app lifecycle test.
  g_imuSnap.gyroValid = true;
  assert(g_sysHwSnapshotCalls >= 7u);
  assert(g_directWire1ImuReads == 0u);
}

static void testHeapCapAndTeardownCleanup(const KamiAppAbiV1* abi) {
  // Inactive session rejects allocations cleanly.
  services::kapp_abi::endSession();
  assert(abi->mem_alloc(64u, true) == nullptr);
  assert(abi->mem_calloc(8u, 8u, false) == nullptr);

  // Bounded session with 4096 B cap.
  services::kapp_abi::beginSession("heap_test", 4096u);
  assert(services::kapp_abi::heapCapBytes() == 4096u);
  assert(services::kapp_abi::trackedAllocBytes() == 0u);
  assert(services::kapp_abi::trackedAllocCount() == 0u);

  // Positive alloc/calloc/realloc/free.
  void* p1 = abi->mem_alloc(1024u, true);
  assert(p1 != nullptr);
  memset(p1, 0x11, 1024u);
  assert(services::kapp_abi::trackedAllocBytes() == 1024u);
  assert(services::kapp_abi::trackedAllocCount() == 1u);

  void* p2 = abi->mem_calloc(128u, 8u, false);
  assert(p2 != nullptr);
  assert(services::kapp_abi::trackedAllocBytes() == 2048u);
  assert(services::kapp_abi::trackedAllocCount() == 2u);

  // Over-cap alloc (2048 + 2049 > 4096) denied cleanly.
  assert(abi->mem_alloc(2049u, true) == nullptr);
  assert(services::kapp_abi::trackedAllocBytes() == 2048u);
  assert(services::kapp_abi::trackedAllocCount() == 2u);

  // Exact cap boundary (2048 + 2048 == 4096) allowed.
  void* p3 = abi->mem_alloc(2048u, true);
  assert(p3 != nullptr);
  assert(services::kapp_abi::trackedAllocBytes() == 4096u);
  assert(services::kapp_abi::trackedAllocCount() == 3u);

  // Even 1 more byte denied.
  assert(abi->mem_alloc(1u, false) == nullptr);

  // calloc overflow denied cleanly.
  assert(abi->mem_calloc(SIZE_MAX / 2u + 1u, 2u, true) == nullptr);
  assert(abi->mem_alloc(0u, false) == nullptr);

  // Over-cap realloc denied cleanly, keeping p1 intact and readable!
  assert(abi->mem_realloc(p1, 2048u, true) == nullptr);
  assert(static_cast<uint8_t*>(p1)[0] == 0x11u);
  assert(static_cast<uint8_t*>(p1)[1023] == 0x11u);
  assert(services::kapp_abi::trackedAllocBytes() == 4096u);

  // Shrink realloc succeeds, freeing headroom.
  p1 = abi->mem_realloc(p1, 512u, true);
  assert(p1 != nullptr);
  assert(static_cast<uint8_t*>(p1)[0] == 0x11u);
  assert(services::kapp_abi::trackedAllocBytes() == 3584u);

  // Foreign / stack pointer free and realloc MUST be ignored safely (no crash/UB).
  int stackVar = 42;
  abi->mem_free(&stackVar);
  assert(abi->mem_realloc(&stackVar, 64u, false) == nullptr);
  assert(services::kapp_abi::trackedAllocBytes() == 3584u);
  assert(services::kapp_abi::trackedAllocCount() == 3u);

  // Free p2, then double-free p2 (must be safe no-op!).
  abi->mem_free(p2);
  assert(services::kapp_abi::trackedAllocBytes() == 2560u);
  assert(services::kapp_abi::trackedAllocCount() == 2u);
  abi->mem_free(p2);
  assert(services::kapp_abi::trackedAllocBytes() == 2560u);
  assert(services::kapp_abi::trackedAllocCount() == 2u);

  // Realloc with bytes==0 frees p3 cleanly.
  assert(abi->mem_realloc(p3, 0u, false) == nullptr);
  assert(services::kapp_abi::trackedAllocBytes() == 512u);
  assert(services::kapp_abi::trackedAllocCount() == 1u);

  // Leave p1 (512 B) leaked and verify endSession() reclaims 100%!
  services::kapp_abi::endSession();
  assert(!services::kapp_abi::sessionActive());
  assert(services::kapp_abi::trackedAllocBytes() == 0u);
  assert(services::kapp_abi::trackedAllocCount() == 0u);
  assert(services::kapp_abi::lastReclaimedBytes() == 512u);
  assert(services::kapp_abi::lastReclaimedCount() == 1u);

  // Slot exhaustion test: allocate kMaxTrackedAllocs + 1 small blocks, verify cap & full reclamation.
  services::kapp_abi::beginSession("slot_flood", 256u * 1024u);
  for (size_t i = 0; i < services::kapp_abi::kMaxTrackedAllocs; ++i) {
    void* p = abi->mem_alloc(16u, false);
    assert(p != nullptr);
  }
  assert(abi->mem_alloc(16u, false) == nullptr);  // Table full!
  services::kapp_abi::endSession();
  assert(services::kapp_abi::trackedAllocCount() == 0u);
  assert(services::kapp_abi::trackedAllocBytes() == 0u);
  assert(services::kapp_abi::lastReclaimedCount() == services::kapp_abi::kMaxTrackedAllocs);
  assert(services::kapp_abi::lastReclaimedBytes() == services::kapp_abi::kMaxTrackedAllocs * 16u);
}

static void testEndToEndControlLifecycleWithAdversarialApp() {
  g_navDeny = false;
  g_nextDescriptor = &g_evilDesc;
  g_nativeReady = true;

  assert(control::native_apps::openPrepared());
  assert(g_nativeActive && g_lastOpenedApp != nullptr);
  assert(services::kapp_abi::sessionActive());
  assert(strcmp(services::kapp_abi::activeAppId(), "evil_app") == 0);
  assert(services::kapp_abi::trackedAllocCount() == 3u);
  assert(services::kapp_abi::trackedAllocBytes() == 3584u);
  assert(g_evilOverCapDenied);

  // Tick the adversarial app (attacks store + reads IMU).
  g_lastOpenedApp->initialScreen->onTick(1000u);
  assert(g_evilSecretsPutDenied);
  assert(g_evilOtaPutDenied);
  assert(g_evilOnboardingPutDenied);
  assert(g_evilWifiPutDenied);
  assert(g_evilCrossAppPutDenied);
  assert(g_evilImuReadOk);
  assert(g_directWire1ImuReads == 0u);

  // Exit via NavHandler callback -> cappExit() MUST reclaim all 3 leaked allocations (3584 B)!
  g_lastOpenedApp->onExit();
  assert(!services::kapp_abi::sessionActive());
  assert(services::kapp_abi::trackedAllocCount() == 0u);
  assert(services::kapp_abi::trackedAllocBytes() == 0u);
  assert(services::kapp_abi::lastReclaimedCount() == 3u);
  assert(services::kapp_abi::lastReclaimedBytes() == 3584u);
  control::native_apps::collect();
  assert(!g_nativeActive);

  // NavHandler::open failure MUST also endSession cleanly without leaking.
  g_navDeny = true;
  g_nextDescriptor = &g_evilDesc;
  g_nativeReady = true;
  assert(!control::native_apps::openPrepared());
  assert(!services::kapp_abi::sessionActive());
  assert(services::kapp_abi::trackedAllocCount() == 0u);
  control::native_apps::collect();
  g_navDeny = false;
}

static int g_hookEnterCount = 0;
static int g_hookCoverCount = 0;
static int g_hookResumeCount = 0;
static void hookCoverFn() { ++g_hookCoverCount; }
static void hookResumeFn() { ++g_hookResumeCount; }
static void hookEnterFn(const KamiAppAbiV1* abi) {
  ++g_hookEnterCount;
  abi->set_cover_resume_hooks(hookCoverFn, hookResumeFn);
  assert(abi->mic_stream_open());
  assert(abi->gyro_fifo_open());
  assert(abi->sports_motion_open());
  abi->sfx_play_def(0, 600.f, 900.f, 0.04f, 0.4f, 0.05f, 0.3f, 0.f, 0.f);
  float tuning[6]{};
  abi->doodle_roll_tuning(tuning);
  assert(tuning[0] > 0.f && tuning[3] > 0.f);
}
static void hookDrawFn(uint16_t*, int16_t, int16_t) {}
static KamiCAppDescriptor g_hookDesc = {
    KAMI_CAPP_MAGIC, KAMI_KAPP_ABI_VERSION,
    "hook_app", "Hook App",
    hookEnterFn, nullptr, nullptr, nullptr, nullptr, hookDrawFn,
};

struct KresMemSrc { const uint8_t* data; size_t size; };
static size_t kresMemSize(void* ctx) { return static_cast<const KresMemSrc*>(ctx)->size; }
static bool kresMemRead(void* ctx, size_t off, uint8_t* dst, size_t len) {
  const auto* m = static_cast<const KresMemSrc*>(ctx);
  if (off > m->size || len > m->size - off) return false;
  memcpy(dst, m->data + off, len);
  return true;
}

static void testAutoTeardownAndCoverResume(const KamiAppAbiV1* abi, const char* kresPath) {
  static_assert(services::kapp_abi::kDefaultHeapCapBytes == 768u * 1024u, "768 KiB default heap cap");

  // 1. Mount real assets.kres and verify deduplicated .kres pin tracking + auto-reclamation.
  std::ifstream f(kresPath, std::ios::binary);
  assert(f.good());
  std::vector<uint8_t> pack((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  KresMemSrc src{pack.data(), pack.size()};
  assert(core::kres::mountSource({kresMemSize, kresMemRead, &src}));
  assert(abi->kres_available());

  services::kapp_abi::beginSession("kres_leak_test");
  for (int i = 0; i < 300; ++i) {
    size_t sz = 0;
    const uint8_t* p = abi->kres_load("tennis/kBackground", &sz);
    assert(p != nullptr && sz == 280u * 240u * 2u);
  }
  assert(services::kapp_abi::trackedKresPinCount() == 300u);
  abi->kres_release("tennis/kBackground");
  assert(services::kapp_abi::trackedKresPinCount() == 299u);
  // While pinned, trimCache(0) cannot evict tennis/kBackground.
  core::kres::trimCache(0);
  assert(core::kres::cachedBytes() == 280u * 240u * 2u);

  // Leak mic, gyro FIFO, and sports motion too — endSession() MUST close all of them!
  assert(abi->mic_stream_open());
  assert(abi->gyro_fifo_open());
  assert(abi->sports_motion_open());
  assert(services::kapp_abi::isMicStreamOpen());
  assert(services::kapp_abi::isGyroFifoOpen());
  assert(services::kapp_abi::isSportsMotionOpen());

  services::kapp_abi::endSession();
  assert(services::kapp_abi::trackedKresPinCount() == 0u);
  assert(!services::kapp_abi::isMicStreamOpen());
  assert(!services::kapp_abi::isGyroFifoOpen());
  assert(!services::kapp_abi::isSportsMotionOpen());
  core::kres::trimCache(0);
  assert(core::kres::cachedBytes() == 0u);
  core::kres::unmount();

  // 2. Cover / Resume lifecycle + single on_enter across re-entry.
  g_hookEnterCount = 0;
  g_hookCoverCount = 0;
  g_hookResumeCount = 0;
  g_navDeny = false;
  g_nextDescriptor = &g_hookDesc;
  g_nativeReady = true;
  assert(control::native_apps::openPrepared());
  // Simulate NavHandler calling app->onEnter then screen->onEnter: on_enter runs only ONCE!
  if (g_lastOpenedApp->onEnter) g_lastOpenedApp->onEnter();
  if (g_lastOpenedApp->initialScreen->onEnter) g_lastOpenedApp->initialScreen->onEnter();
  assert(g_hookEnterCount == 1);
  assert(services::kapp_abi::isMicStreamOpen());
  assert(services::kapp_abi::isGyroFifoOpen());
  assert(services::kapp_abi::isSportsMotionOpen());

  // Cover closes streams & invokes on_cover.
  g_lastOpenedApp->onCover();
  assert(g_hookCoverCount == 1);
  assert(!services::kapp_abi::isMicStreamOpen());
  assert(!services::kapp_abi::isGyroFifoOpen());
  assert(!services::kapp_abi::isSportsMotionOpen());

  // Resume re-opens streams, invokes on_resume, and re-entering screen does NOT re-call on_enter!
  g_lastOpenedApp->onResume();
  if (g_lastOpenedApp->initialScreen->onEnter) g_lastOpenedApp->initialScreen->onEnter();
  assert(g_hookResumeCount == 1);
  assert(g_hookEnterCount == 1);
  assert(services::kapp_abi::isMicStreamOpen());
  assert(services::kapp_abi::isGyroFifoOpen());
  assert(services::kapp_abi::isSportsMotionOpen());

  g_lastOpenedApp->onExit();
  assert(!services::kapp_abi::isMicStreamOpen());
  assert(!services::kapp_abi::isGyroFifoOpen());
  assert(!services::kapp_abi::isSportsMotionOpen());
  control::native_apps::collect();
}

int main(int argc, char** argv) {
  assert(argc >= 2);
  const KamiAppAbiV1* abi = kami_kapp_abi_v1();
  assert(abi != nullptr);
  assert(abi->abi_version == KAMI_KAPP_ABI_VERSION);
  assert(abi->struct_size == sizeof(KamiAppAbiV1));

  testStoreSandboxing(abi);
  testImuViaSysHwSnapshot(abi);
  testHeapCapAndTeardownCleanup(abi);
  testEndToEndControlLifecycleWithAdversarialApp();
  testAutoTeardownAndCoverResume(abi, argv[1]);

  printf(
      "PASS C++ ASan+UBSan sandbox harness: store prefix-scoping ('kapp_<app_id>' + 15-char NVS), "
      "sensitive/cross-app denial, IMU via sys_hw::imuSnapshot() (0 Wire1 reads), "
      "heap cap (768 KiB) + 100%% leak reclamation (heap/mic/gyro/sports/dedup kres) + cover/resume\n");
  return 0;
}
""",
        encoding="utf-8",
    )

    kres_out = tmp / "sandbox_assets.kres"
    subprocess.run(
        [sys.executable, str(ROOT / "tools" / "pack_kres.py"), "--output", str(kres_out), "--quiet"],
        check=True,
    )

    exe = tmp / "sandbox_harness"
    subprocess.run(
        [
            "c++", "-std=c++17", "-g", "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
            "-fsanitize=address,undefined",
            "-DORIGAMI_NATIVE_APPS=1",
            "-DKAPP_ABI_HOST_TEST=1",
            "-DKAPP_ABI_HOST_KRES=1",
            "-I", str(stubs),
            "-I", str(ROOT / "include"),
            str(ROOT / "src" / "core" / "kres.cpp"),
            str(ROOT / "src" / "control" / "kapp_abi.cpp"),
            str(ROOT / "src" / "control" / "native_apps.cpp"),
            str(harness_cpp),
            "-o", str(exe),
        ],
        check=True,
    )
    proc = subprocess.run([str(exe), str(kres_out)], capture_output=True, text=True)
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        proc.check_returncode()
    print(proc.stdout.strip())


def run_real_kapp_games_against_hardened_abi(tmp: Path) -> None:
    """Compile real kapp_games/*/main.c against production kapp_abi.cpp + native_apps.cpp."""
    stubs = tmp / "stubs"
    driver_cpp = tmp / "game_driver.cpp"
    driver_cpp.write_text(
        r"""
#include "app.h"
#include "control/native_apps.h"
#include "core/store.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "nav_handler.h"
#include "scene/screen.h"
#include "services/kapp_abi.h"
#include "services/native_apps.h"
#include "services/sys_hw.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>

extern "C" int app_main(int argc, char** argv);

namespace {
std::map<std::pair<std::string, std::string>, uint32_t> g_store;
services::sys_hw::ImuSnapshot g_imu{};
App* g_opened = nullptr;
bool g_ready = false;
void* g_desc = nullptr;
}  // namespace

namespace core {
namespace store {
uint32_t getU32Ro(const char* ns, const char* key, uint32_t def) {
  assert(ns && strlen(ns) < 16u && strncmp(ns, "kapp_", 5) == 0);
  auto it = g_store.find({ns, key});
  return it != g_store.end() ? it->second : def;
}
bool putU32(const char* ns, const char* key, uint32_t val) {
  assert(ns && strlen(ns) < 16u && strncmp(ns, "kapp_", 5) == 0);
  g_store[{ns, key}] = val;
  return true;
}
}  // namespace store
}  // namespace core

namespace services {
namespace sys_hw { ImuSnapshot imuSnapshot() { return g_imu; } }
namespace native_apps {
bool activate(void*& out) { if (!g_ready) return false; g_ready = false; out = g_desc; return true; }
void retire() {}
void collect() {}
}  // namespace native_apps
}  // namespace services

NavHandler& NavHandler::instance() { static NavHandler nh; return nh; }
bool NavHandler::open(App* app) {
  g_opened = app;
  if (app && app->initialScreen && app->initialScreen->onEnter) app->initialScreen->onEnter();
  return true;
}

int main(int argc, char** argv) {
  assert(argc == 2);
  g_imu.ready = true;
  g_imu.valid = true;
  g_imu.gyroValid = true;
  g_imu.accelMg[0] = 0; g_imu.accelMg[1] = 240; g_imu.accelMg[2] = 980;

  void* rawDesc = nullptr;
  assert(app_main(0, reinterpret_cast<char**>(&rawDesc)) == 0 && rawDesc != nullptr);
  g_desc = rawDesc;
  g_ready = true;
  assert(control::native_apps::openPrepared());
  assert(g_opened != nullptr);
  assert(strcmp(services::kapp_abi::activeAppId(), argv[1]) == 0);

  TFT_eSprite sprite;
  uint32_t now = 1000u;
  for (int i = 0; i < 40; ++i) {
    now += 32u;
    g_opened->initialScreen->onTick(now);
    g_opened->initialScreen->onDraw(sprite);
  }
  g_opened->initialScreen->onInput({hal::input::EventType::ButtonC_Tap, 0});
  g_opened->initialScreen->onInput({hal::input::EventType::Scroll, 1});
  g_opened->onExit();
  assert(!services::kapp_abi::sessionActive());
  assert(services::kapp_abi::trackedAllocCount() == 0u);
  assert(services::kapp_abi::trackedAllocBytes() == 0u);
  return 0;
}
""",
        encoding="utf-8",
    )

    kapp_abi_obj = tmp / "kapp_abi.o"
    native_apps_obj = tmp / "native_apps.o"
    driver_obj = tmp / "game_driver.o"
    for src, obj in (
        (ROOT / "src" / "control" / "kapp_abi.cpp", kapp_abi_obj),
        (ROOT / "src" / "control" / "native_apps.cpp", native_apps_obj),
        (driver_cpp, driver_obj),
    ):
        subprocess.run(
            [
                "c++", "-std=c++17", "-g", "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
                "-fsanitize=address,undefined",
                "-DORIGAMI_NATIVE_APPS=1",
                "-DKAPP_ABI_HOST_TEST=1",
                "-I", str(stubs),
                "-I", str(ROOT / "include"),
                "-c", str(src), "-o", str(obj),
            ],
            check=True,
        )

    sys.path.insert(0, str(ROOT / "tools"))
    import build_kapp_games

    for game_id in EXPECTED_GAMES:
        cpp_src = ROOT / "kapp_games" / game_id / "main.cpp"
        c_src = ROOT / "kapp_games" / game_id / "main.c"
        is_cpp = cpp_src.is_file()
        main_src = cpp_src if is_cpp else c_src
        game_objs = []
        main_obj = tmp / f"game_{game_id}.o"
        game_exe = tmp / f"game_{game_id}"
        if is_cpp:
            subprocess.run(
                [
                    "c++", "-std=c++17", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fno-exceptions", "-fno-rtti", "-DKAMI_KAPP_MODULE=1",
                    "-fsanitize=address,undefined",
                    "-I", str(ROOT / "include"),
                    "-I", str(ROOT / "kapp_games" / "common"),
                    "-c", str(main_src),
                    "-o", str(main_obj),
                ],
                check=True,
            )
            game_objs.append(main_obj)
            for idx, rel in enumerate(build_kapp_games.EXTRA_CPP_SOURCES.get(game_id, [])):
                ex_src = ROOT / rel
                ex_obj = tmp / f"game_{game_id}_ex_{idx}.o"
                subprocess.run(
                    [
                        "c++", "-std=c++17", "-g", "-Wall", "-Wextra", "-Wno-unused-parameter",
                        "-Wno-missing-field-initializers", "-fno-exceptions", "-fno-rtti",
                        "-DKAMI_KAPP_MODULE=1", "-fsanitize=address,undefined",
                        "-I", str(ROOT / "include"),
                        "-I", str(ROOT / "kapp_games" / "common"),
                        "-c", str(ex_src),
                        "-o", str(ex_obj),
                    ],
                    check=True,
                )
                game_objs.append(ex_obj)
        else:
            subprocess.run(
                [
                    "cc", "-std=c11", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-I", str(ROOT / "include"),
                    "-I", str(ROOT / "kapp_games" / "common"),
                    "-c", str(main_src),
                    "-o", str(main_obj),
                ],
                check=True,
            )
            game_objs.append(main_obj)

        subprocess.run(
            [
                "c++", "-std=c++17", "-g", "-fsanitize=address,undefined",
                *[str(o) for o in game_objs],
                str(kapp_abi_obj), str(native_apps_obj), str(driver_obj),
                "-o", str(game_exe),
            ],
            check=True,
        )
        subprocess.run([str(game_exe), game_id], check=True)

    print("PASS 8/8 real .kapp games executed against production kapp_abi.cpp + native_apps.cpp under ASan+UBSan (0 leaks)")


def main() -> int:
    audit_symbol_surface_and_sources()
    with tempfile.TemporaryDirectory(prefix="kami-kapp-sandbox-") as tmp_str:
        tmp = Path(tmp_str)
        verify_all_eight_kapp_builds(tmp)
        run_sandbox_asan_harness(tmp)
        run_real_kapp_games_against_hardened_abi(tmp)
    print("ALL F04 KamiAppAbiV1 Sandbox + Symbol Strip checks PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
