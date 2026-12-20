#!/usr/bin/env python3
"""Positive and negative/adversarial unit tests for KamiOS architecture CI guards.

Verifies both:
- `tools/check_architecture_dependencies.py`
- `tools/check_architecture_cleanliness.py`

Positive proof:
  - Both scripts exit 0 on the real repository.
  - `src/nav_handler.cpp` has zero `apps/agent/agent_motion.h` include.
  - `src/services/net_actor.cpp` has zero `widgets/sync.h` include.

Negative / adversarial proof (isolated temp sandboxes; baseline passes -> single mutation fails):
  1. New dynamic task added to `hal_tasks.{h,cpp}` (not in allowlist / static pool) -> FAIL
     (plus removing a static-pool task from `retainedPoolBinding()` -> FAIL)
  2. Stray `xTaskCreatePinnedToCore` added outside `hal_tasks.cpp` -> FAIL
  3. `services -> widgets` direct & transitive include injected into `src/services/` -> FAIL
  4. `nav -> apps` direct & transitive include injected into `src/nav_handler.cpp` -> FAIL
  5. BLE `esp_restart()` in `src/hal/hal_ble.cpp` & `ESP.restart()` in `phone_link.cpp` visit path -> FAIL
  6. Unguarded `hardware_test_app` reference in `src/apps/settings_menu_app.cpp` -> FAIL
  7. Raw `#include <SD.h>` / `SD.open()` in production `src/services/*.cpp` (plus `--strict-no-sd`) -> FAIL
"""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEP_SCRIPT = ROOT / "tools" / "check_architecture_dependencies.py"
CLEAN_SCRIPT = ROOT / "tools" / "check_architecture_cleanliness.py"

# Minimal real-file mirror for cleanliness checks so baseline passes 11/11 in <100 ms.
CLEANLINESS_MIRROR_FILES = (
    "platformio.ini",
    "lib/minimp3/src/minimp3.h",
    "src/tooling/morning_diagnostics.cpp",
    "src/tooling/dev_serial_input.cpp",
    "src/main_menu.cpp",
    "src/upload_queue.cpp",
    "include/kernel/static_tasks.h",
    "include/hal/hal_tasks.h",
    "src/hal/hal_tasks.cpp",
    "include/hal/hal_ble.h",
    "src/hal/hal_ble.cpp",
    "include/services/phone_link.h",
    "src/services/phone_link.cpp",
    "src/apps/settings_menu_app.cpp",
    "include/services/net_actor.h",
    "src/services/net_actor.cpp",
)

# Minimal real-file mirror for dependency checks.
DEPENDENCY_MIRROR_FILES = (
    "include/nav_handler.h",
    "src/nav_handler.cpp",
    "include/apps/agent/agent_motion.h",
    "include/apps/agent/agent_state.h",
    "include/services/net_actor.h",
    "src/services/net_actor.cpp",
    "include/widgets/sync.h",
    "include/core/health_policy.h",
)


def run_script(script: Path, *extra_args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(script), *extra_args],
        capture_output=True,
        text=True,
        check=False,
    )


def mirror_files(dst_root: Path, rel_paths: tuple[str, ...]) -> None:
    for rel in rel_paths:
        src = ROOT / rel
        dst = dst_root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)


def assert_cleanliness_baseline_passes(sandbox: Path) -> None:
    proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
    assert proc.returncode == 0, (
        f"Expected cleanliness sandbox baseline to PASS, got rc={proc.returncode}\n"
        f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
    )


def assert_dependency_baseline_passes(sandbox: Path) -> None:
    proc = run_script(DEP_SCRIPT, "--root", str(sandbox))
    assert proc.returncode == 0, (
        f"Expected dependency sandbox baseline to PASS, got rc={proc.returncode}\n"
        f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
    )


def test_positive_real_repo() -> None:
    nav_text = (ROOT / "src" / "nav_handler.cpp").read_text(encoding="utf-8")
    assert 'agent_motion.h' not in nav_text, "src/nav_handler.cpp still includes agent_motion.h"

    net_actor_text = (ROOT / "src" / "services" / "net_actor.cpp").read_text(encoding="utf-8")
    assert 'widgets/sync.h' not in net_actor_text, "src/services/net_actor.cpp still includes widgets/sync.h"

    dep_proc = run_script(DEP_SCRIPT, "--root", str(ROOT))
    assert dep_proc.returncode == 0, f"check_architecture_dependencies.py FAILED:\n{dep_proc.stdout}\n{dep_proc.stderr}"

    clean_proc = run_script(CLEAN_SCRIPT, "--root", str(ROOT))
    assert clean_proc.returncode == 0, f"check_architecture_cleanliness.py FAILED:\n{clean_proc.stdout}\n{clean_proc.stderr}"
    print("[PASS] Positive: live repo passes dependency & cleanliness CI guards (and both inversions removed)")


def test_neg_1_new_dynamic_task() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)

        # Case 1a: Add a brand-new dynamic task to Id enum + kSpecs[] outside allowlist.
        h_path = sandbox / "include" / "hal" / "hal_tasks.h"
        cpp_path = sandbox / "src" / "hal" / "hal_tasks.cpp"
        h_text = h_path.read_text(encoding="utf-8")
        cpp_text = cpp_path.read_text(encoding="utf-8")
        assert "_Count" in h_text
        h_path.write_text(
            h_text.replace("_Count", "RogueWorker,\n    _Count", 1),
            encoding="utf-8",
        )
        cpp_path.write_text(
            cpp_text.replace(
                '{ "video_preview",',
                '{ "rogue_worker", CORE_SVC,   PRIO_BACKGROUND,   4096 },\n    { "video_preview",',
                1,
            ),
            encoding="utf-8",
        )
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected new dynamic task RogueWorker to FAIL cleanliness guard"
        assert "no-new-dynamic-tasks" in proc.stdout and "RogueWorker" in proc.stdout, proc.stdout

    # Case 1b: Demote a static-pool task (QrScan) out of retainedPoolBinding() -> dynamic regression.
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)

        cpp_path = sandbox / "src" / "hal" / "hal_tasks.cpp"
        cpp_text = cpp_path.read_text(encoding="utf-8")
        mutated = cpp_text.replace("id == Id::OtaDownload || id == Id::QrScan || id == Id::GgWave",
                                   "id == Id::OtaDownload || id == Id::GgWave", 1)
        assert mutated != cpp_text
        cpp_path.write_text(mutated, encoding="utf-8")
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected demoted static-pool task QrScan to FAIL cleanliness guard"
        assert "no-new-dynamic-tasks" in proc.stdout and "QrScan" in proc.stdout, proc.stdout
    print("[PASS] Negative 1: new dynamic task & static-pool demotion caught by no-new-dynamic-tasks")


def test_neg_2_stray_xtaskcreate() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)

        target = sandbox / "src" / "services" / "net_actor.cpp"
        target.write_text(
            target.read_text(encoding="utf-8")
            + "\nvoid rogueSpawn() { xTaskCreatePinnedToCore(nullptr, \"rogue\", 4096, nullptr, 1, nullptr, 0); }\n",
            encoding="utf-8",
        )
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected stray xTaskCreatePinnedToCore outside hal_tasks.cpp to FAIL"
        assert "no-new-dynamic-tasks" in proc.stdout and "xTaskCreatePinnedToCore" in proc.stdout, proc.stdout
    print("[PASS] Negative 2: stray xTaskCreatePinnedToCore outside hal_tasks.cpp caught")


def test_neg_3_services_to_widgets() -> None:
    # Case 3a: Direct include in src/services/net_actor.cpp
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, DEPENDENCY_MIRROR_FILES)
        assert_dependency_baseline_passes(sandbox)

        target = sandbox / "src" / "services" / "net_actor.cpp"
        target.write_text('#include "widgets/sync.h"\n' + target.read_text(encoding="utf-8"), encoding="utf-8")
        proc = run_script(DEP_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected direct services -> widgets include to FAIL"
        assert "src/services/net_actor.cpp" in proc.stdout and "include/widgets/sync.h" in proc.stdout, proc.stdout

    # Case 3b: Transitive include src/services/foo.cpp -> include/services/foo.h -> include/widgets/sync.h
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, DEPENDENCY_MIRROR_FILES)
        assert_dependency_baseline_passes(sandbox)

        (sandbox / "include" / "services" / "bridge.h").write_text('#pragma once\n#include "widgets/sync.h"\n', encoding="utf-8")
        (sandbox / "src" / "services" / "caller.cpp").write_text('#include "services/bridge.h"\n', encoding="utf-8")
        proc = run_script(DEP_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected transitive services -> widgets include to FAIL"
        assert "include/widgets/sync.h" in proc.stdout, proc.stdout
    print("[PASS] Negative 3: direct & transitive services -> widgets includes caught")


def test_neg_4_nav_to_apps() -> None:
    # Case 4a: Direct include in src/nav_handler.cpp
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, DEPENDENCY_MIRROR_FILES)
        assert_dependency_baseline_passes(sandbox)

        nav = sandbox / "src" / "nav_handler.cpp"
        nav.write_text('#include "apps/agent/agent_motion.h"\n' + nav.read_text(encoding="utf-8"), encoding="utf-8")
        proc = run_script(DEP_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected direct nav -> apps include to FAIL"
        assert "src/nav_handler.cpp" in proc.stdout and "include/apps/agent/agent_motion.h" in proc.stdout, proc.stdout

    # Case 4b: Transitive include src/nav_handler.cpp -> include/ui/bridge.h -> include/apps/agent/agent_motion.h
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, DEPENDENCY_MIRROR_FILES)
        assert_dependency_baseline_passes(sandbox)

        bridge = sandbox / "include" / "ui" / "nav_bridge.h"
        bridge.parent.mkdir(parents=True, exist_ok=True)
        bridge.write_text('#pragma once\n#include "apps/agent/agent_motion.h"\n', encoding="utf-8")
        nav = sandbox / "src" / "nav_handler.cpp"
        nav.write_text('#include "ui/nav_bridge.h"\n' + nav.read_text(encoding="utf-8"), encoding="utf-8")
        proc = run_script(DEP_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected transitive nav -> apps include to FAIL"
        assert "src/nav_handler.cpp" in proc.stdout and "include/apps/agent/agent_motion.h" in proc.stdout, proc.stdout
    print("[PASS] Negative 4: direct & transitive nav -> apps includes caught")


def test_neg_5_ble_restart() -> None:
    # Case 5a: esp_restart() injected into src/hal/hal_ble.cpp
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)

        ble = sandbox / "src" / "hal" / "hal_ble.cpp"
        ble.write_text(ble.read_text(encoding="utf-8") + "\nvoid badBleReset() { esp_restart(); }\n", encoding="utf-8")
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected esp_restart() in hal_ble.cpp to FAIL"
        assert "no-ble-restart" in proc.stdout and "hal_ble.cpp" in proc.stdout, proc.stdout

    # Case 5b: ESP.restart() injected into serviceVisit() in src/services/phone_link.cpp
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)

        pl = sandbox / "src" / "services" / "phone_link.cpp"
        pl_text = pl.read_text(encoding="utf-8")
        needle = 'Serial.println("[phone-link] visit: BLE unavailable");'
        assert needle in pl_text
        pl.write_text(pl_text.replace(needle, needle + "\n  ESP.restart();", 1), encoding="utf-8")
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected ESP.restart() in phone_link::serviceVisit() to FAIL"
        assert "no-ble-restart" in proc.stdout and "serviceVisit" in proc.stdout, proc.stdout
    print("[PASS] Negative 5: BLE esp_restart() in hal_ble.cpp & visit restart in phone_link.cpp caught")


def test_neg_6_unguarded_hardware_test() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)

        settings = sandbox / "src" / "apps" / "settings_menu_app.cpp"
        text = settings.read_text(encoding="utf-8")
        guarded_include = '#if !(defined(KAMI_RELEASE_LOCKDOWN) && KAMI_RELEASE_LOCKDOWN)\n#include "apps/hardware_test_app.h"\n#endif'
        assert guarded_include in text
        settings.write_text(
            text.replace(guarded_include, '#include "apps/hardware_test_app.h"', 1),
            encoding="utf-8",
        )
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected unguarded hardware_test_app.h in settings_menu_app.cpp to FAIL"
        assert "hardware-test-lockdown" in proc.stdout and "hardware_test_app.h" in proc.stdout, proc.stdout
    print("[PASS] Negative 6: unguarded hardware_test_app in settings_menu_app.cpp caught")


def test_neg_7_raw_sd_outside_hal() -> None:
    # Case 7a: Raw #include <SD.h> + SD.open() injected into src/services/net_actor.cpp
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)

        svc = sandbox / "src" / "services" / "net_actor.cpp"
        svc.write_text(
            '#include <SD.h>\n'
            + svc.read_text(encoding="utf-8")
            + '\nvoid rogueSd() { auto f = SD.open("/bad"); (void)f; }\n',
            encoding="utf-8",
        )
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected raw <SD.h>/SD.open() in src/services/net_actor.cpp to FAIL"
        assert "no-raw-sd-outside-hal" in proc.stdout and "net_actor.cpp" in proc.stdout, proc.stdout

    # Case 7b: Step B3 strict 0-allowlist rejects raw <SD.h>/SD.open() injected into src/upload_queue.cpp
    with tempfile.TemporaryDirectory() as tmp:
        sandbox = Path(tmp)
        mirror_files(sandbox, CLEANLINESS_MIRROR_FILES)
        assert_cleanliness_baseline_passes(sandbox)
        uq = sandbox / "src" / "upload_queue.cpp"
        uq.write_text(
            '#include <SD.h>\n'
            + uq.read_text(encoding="utf-8")
            + '\nvoid rogueUploadSd() { auto f = SD.open("/bad"); (void)f; }\n',
            encoding="utf-8",
        )
        proc = run_script(CLEAN_SCRIPT, "--root", str(sandbox))
        assert proc.returncode != 0, "Expected Step B3 strict 0-allowlist to reject raw SD.* in src/upload_queue.cpp"
        assert "no-raw-sd-outside-hal" in proc.stdout and "upload_queue.cpp" in proc.stdout, proc.stdout
    print("[PASS] Negative 7: raw <SD.h>/SD.open() outside HAL (services & upload_queue.cpp Step-B3 lock) caught")


def main() -> int:
    test_positive_real_repo()
    test_neg_1_new_dynamic_task()
    test_neg_2_stray_xtaskcreate()
    test_neg_3_services_to_widgets()
    test_neg_4_nav_to_apps()
    test_neg_5_ble_restart()
    test_neg_6_unguarded_hardware_test()
    test_neg_7_raw_sd_outside_hal()
    print("ALL ARCHITECTURE GUARD TESTS PASSED (1 positive + 7/7 adversarial negative proofs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
