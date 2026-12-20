#!/usr/bin/env python3
"""Static architecture cleanliness guard for KamiOS firmware.

Zero external dependencies (Python 3 stdlib only). Checks repository hygiene,
release lockdown invariants, diagnostic preservation, and SPI bus guarding.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

LITERAL = (
    r'R"(?P<delimiter>[^ ()\\\t\r\n]{0,16})\(.*?\)(?P=delimiter)"'
    r'|"(?:\\.|[^"\\])*"'
    r"|\'(?:\\.|[^\'\\])*\'"
)
COMMENT_OR_LITERAL = re.compile(LITERAL + r"|/\*.*?\*/|//[^\n]*", re.DOTALL)
SD_CALL_RE = re.compile(r"\bSD\.(?:exists|mkdir|open|remove|rename)\b")
RAW_SD_INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*[<"]SD\.h[>"]', re.MULTILINE)
RAW_SD_CALL_RE = re.compile(
    r"\bSD\.(?:exists|mkdir|open|remove|rename|rmdir|begin|end|cardType|cardSize|totalBytes|usedBytes)\b"
)
LOCK_SPI_RE = re.compile(r"\blockSpi\b")
VAR_REF_RE = re.compile(r"\$\{([^}]+)\}")
SOURCE_SUFFIXES = {".c", ".cpp", ".h", ".hpp", ".inc", ".tpp"}

TASK_CREATE_ANY_RE = re.compile(
    r"\bxTaskCreate(?:PinnedToCore|StaticPinnedToCore|Static|Restricted)?\b"
)
TASK_CREATE_STATIC_RE = re.compile(r"\bxTaskCreateStatic(?:PinnedToCore)?\b")
RESTART_CALL_RE = re.compile(r"\b(?:esp_restart|ESP\s*\.\s*restart)\s*\(")
RAW_ESP_RESTART_RE = re.compile(r"\besp_restart\s*\(")
HARDWARE_TEST_REF_RE = re.compile(
    r'hardware_test_app\.h|\bapps::hardware_test\b|\bSENSOR_HARDWARE_TEST\b|"Hardware Test"'
)

# Boot-lifetime static .bss actors created via kernel::tasks::StaticActorStorage.
BOOT_STATIC_ACTORS: frozenset[str] = frozenset({"Ui", "SysHw", "Storage", "Net"})

# Explicit, frozen dynamic-task allowlist in hal::tasks::Id.
# Any new Id enumerator must either be in BOOT_STATIC_ACTORS or bound in
# hal_tasks.cpp's retainedPoolBinding() static worker pool.
DYNAMIC_TASK_ALLOWLIST: frozenset[str] = frozenset({
    "WifiMgr",
    "VideoWrite",
    "VideoRead",
    "VideoPreview",
})

# Production source areas where raw <SD.h> / SD.* access is forbidden (must go via HAL/storage).
PRODUCTION_SD_AREAS = ("services", "apps", "ui", "core", "control", "widgets", "scene", "sfx")

# Step B3 locked (post-F06): strict 0-file allowlist for raw <SD.h> / SD.* outside HAL & tooling.
RAW_SD_TEMPORARY_ALLOWLIST: frozenset[str] = frozenset()


@dataclass(frozen=True)
class CheckResult:
    name: str
    passed: bool
    message: str
    details: tuple[str, ...] = ()


def mask_comments_and_strings(text: str, keep_strings: bool = False) -> str:
    """Replace comments (and optionally string literals) with spaces, preserving newlines."""
    def blank(value: str) -> str:
        return "".join("\n" if ch == "\n" else " " for ch in value)

    def repl(match: re.Match[str]) -> str:
        token = match.group(0)
        if token.startswith(("//", "/*")):
            return blank(token)
        return token if keep_strings else blank(token)

    return COMMENT_OR_LITERAL.sub(repl, text)


def parse_platformio_ini(ini_path: Path) -> dict[str, dict[str, list[str]]]:
    """Parse platformio.ini into {section: {option: [lines...]}} without interpolation."""
    sections: dict[str, dict[str, list[str]]] = {}
    current_section: str | None = None
    current_key: str | None = None

    for raw_line in ini_path.read_text(encoding="utf-8").splitlines():
        stripped = raw_line.strip()
        if not stripped or stripped.startswith((";", "#")):
            continue
        if stripped.startswith("[") and stripped.endswith("]"):
            current_section = stripped[1:-1].strip()
            sections.setdefault(current_section, {})
            current_key = None
            continue
        if current_section is None:
            continue
        if raw_line[0].isspace() and current_key is not None:
            sections[current_section][current_key].append(stripped)
            continue
        if "=" in raw_line:
            key, value = raw_line.split("=", 1)
            current_key = key.strip()
            val = value.strip()
            sections[current_section][current_key] = [val] if val else []
    return sections


def resolve_ini_option(
    sections: dict[str, dict[str, list[str]]],
    section: str,
    option: str,
    seen: frozenset[tuple[str, str]] = frozenset(),
) -> list[str]:
    """Resolve an option's lines across `extends` and `${section.option}` references."""
    key = (section, option)
    if key in seen or section not in sections:
        return []
    seen = seen | {key}
    sec = sections[section]
    raw_lines: list[str]
    if option in sec:
        raw_lines = sec[option]
    elif "extends" in sec:
        raw_lines = []
        for parent_line in sec["extends"]:
            for parent in [p.strip() for p in parent_line.split(",") if p.strip()]:
                raw_lines.extend(resolve_ini_option(sections, parent, option, seen))
    else:
        return []

    resolved: list[str] = []
    for line in raw_lines:
        # Strip inline semicolon comments outside quotes.
        if ";" in line and "'" not in line and '"' not in line:
            line = line.split(";", 1)[0].strip()
        if not line:
            continue
        refs = VAR_REF_RE.findall(line)
        if refs and line.strip() == f"${{{refs[0]}}}":
            ref_sec, _, ref_opt = refs[0].rpartition(".")
            if ref_sec and ref_opt:
                resolved.extend(resolve_ini_option(sections, ref_sec, ref_opt, seen))
                continue
        resolved.append(line)
    return resolved


def normalize_flag(flag: str) -> str:
    """Normalize '-D FOO=1' and '-DFOO=1' to '-DFOO=1' for comparison."""
    text = " ".join(flag.split())
    if text.startswith("-D "):
        return "-D" + text[3:]
    return text


def effective_build_flags(
    sections: dict[str, dict[str, list[str]]], env_section: str
) -> set[str]:
    flags = {
        normalize_flag(f)
        for f in resolve_ini_option(sections, env_section, "build_flags")
    }
    unflags = {
        normalize_flag(f)
        for f in resolve_ini_option(sections, env_section, "build_unflags")
    }
    return flags - unflags


def check_no_swap_files(root: Path) -> CheckResult:
    try:
        proc = subprocess.run(
            ["git", "-C", str(root), "ls-files", "-z"],
            capture_output=True,
            check=True,
        )
        tracked = [
            entry.decode("utf-8", errors="replace")
            for entry in proc.stdout.split(b"\x00")
            if entry
        ]
    except (OSError, subprocess.CalledProcessError):
        tracked = [
            str(p.relative_to(root))
            for p in root.rglob("*")
            if p.is_file() and ".git" not in p.parts
        ]

    bad = sorted(
        path
        for path in tracked
        if path.endswith((".swp", ".swo", "~"))
    )
    if bad:
        return CheckResult(
            "no-swap-files",
            False,
            f"found {len(bad)} tracked editor swap/backup file(s)",
            tuple(bad),
        )
    return CheckResult("no-swap-files", True, "no tracked .swp/.swo/~ files")


def check_no_duplicate_minimp3(root: Path) -> CheckResult:
    dup = root / "include" / "minimp3.h"
    canonical = root / "lib" / "minimp3" / "src" / "minimp3.h"
    if dup.exists() and canonical.exists():
        return CheckResult(
            "no-duplicate-minimp3",
            False,
            "duplicate include/minimp3.h exists alongside lib/minimp3/src/minimp3.h",
        )
    if not canonical.exists():
        return CheckResult(
            "no-duplicate-minimp3",
            False,
            "canonical lib/minimp3/src/minimp3.h is missing",
        )
    return CheckResult(
        "no-duplicate-minimp3",
        True,
        "only canonical lib/minimp3/src/minimp3.h exists",
    )


def check_no_trial_envs(root: Path) -> CheckResult:
    ini_path = root / "platformio.ini"
    if not ini_path.is_file():
        return CheckResult("no-trial-envs", False, "platformio.ini not found")
    sections = parse_platformio_ini(ini_path)
    trials = sorted(
        name[4:]
        for name in sections
        if name.startswith("env:") and name[4:].endswith("-trial")
    )
    if trials:
        return CheckResult(
            "no-trial-envs",
            False,
            f"found {len(trials)} *-trial environment(s) in platformio.ini",
            tuple(trials),
        )
    return CheckResult("no-trial-envs", True, "no *-trial environments in platformio.ini")


def check_morning_diagnostics_preserved(root: Path) -> CheckResult:
    diag = root / "src" / "tooling" / "morning_diagnostics.cpp"
    dev_cli = root / "src" / "tooling" / "dev_serial_input.cpp"
    issues: list[str] = []
    if not diag.is_file() or diag.stat().st_size == 0:
        issues.append("missing or empty src/tooling/morning_diagnostics.cpp")
    if not dev_cli.is_file():
        issues.append("missing src/tooling/dev_serial_input.cpp")
    else:
        text = mask_comments_and_strings(
            dev_cli.read_text(encoding="utf-8"), keep_strings=True
        )
        if not re.search(r'strcmp\s*\(\s*line\s*,\s*"morning frame"\s*\)\s*==\s*0', text):
            issues.append('"morning frame" command handler missing in src/tooling/dev_serial_input.cpp')
    if issues:
        return CheckResult(
            "morning-diagnostics-preserved",
            False,
            "morning diagnostics invariant violated",
            tuple(issues),
        )
    return CheckResult(
        "morning-diagnostics-preserved",
        True,
        '"morning frame" handler and src/tooling/morning_diagnostics.cpp preserved',
    )


def check_release_lockdown(root: Path) -> CheckResult:
    ini_path = root / "platformio.ini"
    main_menu = root / "src" / "main_menu.cpp"
    dev_cli = root / "src" / "tooling" / "dev_serial_input.cpp"
    issues: list[str] = []

    if not ini_path.is_file():
        return CheckResult("release-lockdown", False, "platformio.ini not found")
    sections = parse_platformio_ini(ini_path)

    target_envs = [
        "env:esp32-s3-menu-n16r8-release",
        "env:esp32-s3-menu-n16r8-production",
        "env:esp32-s3-menu-n16r8-integration",
    ]
    checked_envs = 0
    for env_sec in target_envs:
        if env_sec not in sections:
            if env_sec != "env:esp32-s3-menu-n16r8-integration":
                issues.append(f"missing required environment [{env_sec}] in platformio.ini")
            continue
        checked_envs += 1
        flags = effective_build_flags(sections, env_sec)
        if any(f == "-DLUA_PROBE" or f.startswith("-DLUA_PROBE=") for f in flags):
            issues.append(f"[{env_sec}] still enables -DLUA_PROBE")
        if "-DKAMI_RELEASE_LOCKDOWN=1" not in flags and "-DKAMI_RELEASE_LOCKDOWN" not in flags:
            issues.append(f"[{env_sec}] missing -DKAMI_RELEASE_LOCKDOWN=1")

    if not main_menu.is_file():
        issues.append("missing src/main_menu.cpp")
    else:
        mm_text = main_menu.read_text(encoding="utf-8")
        # Check phoneDevReset definition and configure() wiring are guarded by KAMI_RELEASE_LOCKDOWN.
        def_match = re.search(
            r"#if[^\n]*KAMI_RELEASE_LOCKDOWN[^\n]*\n(?:(?!#endif).)*?static\s+bool\s+phoneDevReset\s*\(",
            mm_text,
            re.DOTALL,
        )
        if not def_match:
            issues.append("src/main_menu.cpp does not guard phoneDevReset() behind KAMI_RELEASE_LOCKDOWN")
        wire_match = re.search(
            r"#if[^\n]*KAMI_RELEASE_LOCKDOWN[^\n]*\n\s*phoneDevReset\b[^\n]*\n#else\s*\n\s*nullptr\b",
            mm_text,
        )
        if not wire_match:
            issues.append("src/main_menu.cpp does not pass nullptr for devReset when KAMI_RELEASE_LOCKDOWN is active")
        lua_match = re.search(
            r"#if[^\n]*LUA_PROBE[^\n]*KAMI_RELEASE_LOCKDOWN[^\n]*\n\s*widgets::probeRun\s*\(\s*\)\s*;",
            mm_text,
        )
        if not lua_match:
            issues.append("src/main_menu.cpp does not guard widgets::probeRun() against KAMI_RELEASE_LOCKDOWN")

    if not dev_cli.is_file():
        issues.append("missing src/tooling/dev_serial_input.cpp")
    else:
        cli_text = dev_cli.read_text(encoding="utf-8")
        qrfail_match = re.search(
            r"#if[^\n]*KAMI_RELEASE_LOCKDOWN[^\n]*\n(?:(?!#endif).)*?\"qrfail\"",
            cli_text,
            re.DOTALL,
        )
        if not qrfail_match:
            issues.append("src/tooling/dev_serial_input.cpp does not guard qrfail fault injector behind KAMI_RELEASE_LOCKDOWN")

    if issues:
        return CheckResult(
            "release-lockdown",
            False,
            f"{len(issues)} release lockdown violation(s)",
            tuple(issues),
        )
    return CheckResult(
        "release-lockdown",
        True,
        f"{checked_envs} release/production env(s) locked down (-DKAMI_RELEASE_LOCKDOWN=1, no -DLUA_PROBE, phoneDevReset & fault injectors guarded)",
    )


def check_no_eyes_asset(root: Path) -> CheckResult:
    target = root / "src" / "services" / "eyes_asset.cpp"
    if target.exists():
        return CheckResult(
            "no-eyes-asset",
            False,
            "src/services/eyes_asset.cpp exists (dead service must not be present)",
        )
    return CheckResult("no-eyes-asset", True, "src/services/eyes_asset.cpp is absent")


def _extract_top_level_blocks(masked: str) -> list[tuple[str, int, str]]:
    """Extract top-level braced definitions (header_before_brace, line_no, body)."""
    blocks: list[tuple[str, int, str]] = []
    depth = 0
    stmt_start = 0
    body_start = -1
    header = ""
    header_line = 1

    for idx, ch in enumerate(masked):
        if ch == "{":
            if depth == 0:
                header = masked[stmt_start:idx].strip()
                header_line = masked.count("\n", 0, idx) + 1
                body_start = idx + 1
            depth += 1
        elif ch == "}":
            if depth > 0:
                depth -= 1
                if depth == 0 and body_start >= 0:
                    body = masked[body_start:idx]
                    blocks.append((header, header_line, body))
                    stmt_start = idx + 1
                    body_start = -1
        elif ch == ";" and depth == 0:
            stmt_start = idx + 1
    return blocks


def _function_name_from_header(header: str) -> str | None:
    if "(" not in header:
        return None
    before_paren = header.split("(", 1)[0].strip()
    if not before_paren:
        return None
    # Reject struct/class/namespace/enum declarations.
    if re.search(r"\b(?:struct|class|namespace|enum)\b", before_paren):
        return None
    match = re.search(r"([A-Za-z_~][A-Za-z0-9_:~]*)\s*$", before_paren)
    return match.group(1) if match else None


def check_upload_queue_spi_guard(root: Path) -> CheckResult:
    uq_path = root / "src" / "upload_queue.cpp"
    if not uq_path.is_file():
        return CheckResult("upload-queue-spi-guard", False, "src/upload_queue.cpp not found")

    raw = uq_path.read_text(encoding="utf-8")
    masked = mask_comments_and_strings(raw, keep_strings=False)
    sd_matches = list(SD_CALL_RE.finditer(masked))

    if not sd_matches:
        if LOCK_SPI_RE.search(masked) or "hal::sd::" in masked:
            return CheckResult(
                "upload-queue-spi-guard",
                True,
                "src/upload_queue.cpp routes SD access through SPI-guarded HAL helpers",
            )
        return CheckResult(
            "upload-queue-spi-guard",
            False,
            "src/upload_queue.cpp has neither hal::bus::lockSpi nor hal::sd:: references",
        )

    if not LOCK_SPI_RE.search(masked):
        return CheckResult(
            "upload-queue-spi-guard",
            False,
            "src/upload_queue.cpp calls SD.* without hal::bus::lockSpi",
        )

    # Detect local RAII SPI guard types whose definition invokes lockSpi.
    guard_types: set[str] = set()
    blocks = _extract_top_level_blocks(masked)
    # Also scan nested anonymous namespace blocks one level deep.
    expanded_blocks: list[tuple[str, int, str]] = []
    for header, line_no, body in blocks:
        if re.match(r"^namespace\b", header):
            for sub_h, sub_l, sub_b in _extract_top_level_blocks(body):
                expanded_blocks.append((sub_h, line_no + sub_l - 1, sub_b))
        else:
            expanded_blocks.append((header, line_no, body))

    for header, _line_no, body in expanded_blocks:
        m = re.search(r"\b(?:struct|class)\s+([A-Za-z_][A-Za-z0-9_]*)", header)
        if m and LOCK_SPI_RE.search(body):
            guard_types.add(m.group(1))

    guard_patterns = [LOCK_SPI_RE] + [
        re.compile(rf"\b{re.escape(gt)}\b") for gt in sorted(guard_types)
    ]

    def has_spi_guard(body: str) -> bool:
        return any(p.search(body) for p in guard_patterns)

    functions: dict[str, tuple[int, str]] = {}
    for header, line_no, body in expanded_blocks:
        name = _function_name_from_header(header)
        if name:
            functions[name] = (line_no, body)

    directly_guarded = {
        name for name, (_line, body) in functions.items() if has_spi_guard(body)
    }

    # Allow private helper methods whose every in-file caller holds the SPI lock.
    def caller_guarded(fn_name: str, visiting: frozenset[str] = frozenset()) -> bool:
        if fn_name in directly_guarded:
            return True
        if fn_name in visiting:
            return False
        short = fn_name.rsplit("::", 1)[-1]
        call_re = re.compile(rf"\b{re.escape(short)}\s*\(")
        callers = [
            other
            for other, (_l, body) in functions.items()
            if other != fn_name and call_re.search(body)
        ]
        if not callers:
            return False
        return all(caller_guarded(c, visiting | {fn_name}) for c in callers)

    unguarded: list[str] = []
    for fn_name, (line_no, body) in sorted(functions.items(), key=lambda kv: kv[1][0]):
        if not SD_CALL_RE.search(body):
            continue
        if not caller_guarded(fn_name):
            unguarded.append(f"{fn_name} (line {line_no})")

    if unguarded:
        return CheckResult(
            "upload-queue-spi-guard",
            False,
            f"{len(unguarded)} function(s) in src/upload_queue.cpp access SD.* without SPI lock",
            tuple(unguarded),
        )
    return CheckResult(
        "upload-queue-spi-guard",
        True,
        "all SD access paths in src/upload_queue.cpp hold hal::bus::lockSpi / SPI guard",
    )


def _strip_preprocessor_lines(text: str) -> str:
    return "\n".join(
        line for line in text.splitlines() if not line.lstrip().startswith("#")
    ).strip()


def _expand_namespace_blocks(masked: str, base_line: int = 1) -> list[tuple[str, int, str]]:
    """Recursively expand namespace blocks into (header, line_no, body) tuples."""
    expanded: list[tuple[str, int, str]] = []
    for header, line_no, body in _extract_top_level_blocks(masked):
        abs_line = base_line + line_no - 1
        clean_header = _strip_preprocessor_lines(header)
        if re.match(r"^namespace\b", clean_header):
            expanded.extend(_expand_namespace_blocks(body, abs_line))
        else:
            expanded.append((clean_header, abs_line, body))
    return expanded


def check_no_new_dynamic_tasks(root: Path) -> CheckResult:
    issues: list[str] = []

    # 1. Forbid xTaskCreate* outside src/hal/hal_tasks.cpp (except static template in include/kernel/static_tasks.h).
    for base in ("src", "include"):
        base_dir = root / base
        if not base_dir.is_dir():
            continue
        for path in sorted(base_dir.rglob("*")):
            if not path.is_file() or path.suffix not in SOURCE_SUFFIXES:
                continue
            rel = path.relative_to(root).as_posix()
            if rel.startswith("src/peripheral_test/"):
                continue
            raw = path.read_text(encoding="utf-8", errors="replace")
            masked = mask_comments_and_strings(raw, keep_strings=False)
            for m in TASK_CREATE_ANY_RE.finditer(masked):
                sym = m.group(0)
                if rel == "src/hal/hal_tasks.cpp":
                    continue
                if rel == "include/kernel/static_tasks.h" and TASK_CREATE_STATIC_RE.fullmatch(sym):
                    continue
                line_no = masked.count("\n", 0, m.start()) + 1
                issues.append(f"{rel}:{line_no}: forbidden {sym} outside src/hal/hal_tasks.cpp")

    # 2. Enforce that every hal::tasks::Id enumerator is boot-static, in retainedPoolBinding(),
    #    or in the explicit DYNAMIC_TASK_ALLOWLIST.
    hal_tasks_h = root / "include" / "hal" / "hal_tasks.h"
    hal_tasks_cpp = root / "src" / "hal" / "hal_tasks.cpp"
    if not hal_tasks_h.is_file():
        issues.append("missing include/hal/hal_tasks.h")
    if not hal_tasks_cpp.is_file():
        issues.append("missing src/hal/hal_tasks.cpp")

    enum_ids: list[str] = []
    retained_pool_ids: set[str] = set()
    if hal_tasks_h.is_file() and hal_tasks_cpp.is_file():
        h_masked = mask_comments_and_strings(hal_tasks_h.read_text(encoding="utf-8"), keep_strings=False)
        enum_match = re.search(r"\benum\s+class\s+Id\b[^{]*\{([^}]*)\}", h_masked, re.DOTALL)
        if not enum_match:
            issues.append("could not locate enum class Id in include/hal/hal_tasks.h")
        else:
            for item in enum_match.group(1).split(","):
                tok = item.split("=", 1)[0].strip()
                if not tok or tok == "_Count":
                    continue
                if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", tok):
                    enum_ids.append(tok)

        cpp_masked = mask_comments_and_strings(hal_tasks_cpp.read_text(encoding="utf-8"), keep_strings=False)
        blocks = _expand_namespace_blocks(cpp_masked)
        retained_body: str | None = None
        kspecs_body: str | None = None
        for header, _line_no, body in blocks:
            fn = _function_name_from_header(header)
            if fn and fn.rsplit("::", 1)[-1] == "retainedPoolBinding":
                retained_body = body
            if re.search(r"\bkSpecs\s*\[\s*\]\s*=", header):
                kspecs_body = body

        if retained_body is None:
            issues.append("could not locate retainedPoolBinding() in src/hal/hal_tasks.cpp")
        else:
            retained_pool_ids = set(re.findall(r"\bId::([A-Za-z_][A-Za-z0-9_]*)\b", retained_body))

        if kspecs_body is None:
            issues.append("could not locate kSpecs[] table in src/hal/hal_tasks.cpp")
        elif enum_ids:
            kspec_rows = _extract_top_level_blocks(kspecs_body)
            if len(kspec_rows) != len(enum_ids):
                issues.append(
                    f"kSpecs[] has {len(kspec_rows)} row(s) but enum class Id has {len(enum_ids)} task(s)"
                )

        for task_id in enum_ids:
            if (
                task_id in BOOT_STATIC_ACTORS
                or task_id in retained_pool_ids
                or task_id in DYNAMIC_TASK_ALLOWLIST
            ):
                continue
            issues.append(
                f"hal::tasks::Id::{task_id} is a new dynamic task outside DYNAMIC_TASK_ALLOWLIST "
                f"({', '.join(sorted(DYNAMIC_TASK_ALLOWLIST))})"
            )

    if issues:
        return CheckResult(
            "no-new-dynamic-tasks",
            False,
            f"{len(issues)} task creation / dynamic-task allowlist violation(s)",
            tuple(issues),
        )
    dynamic_in_use = sorted(t for t in enum_ids if t in DYNAMIC_TASK_ALLOWLIST)
    return CheckResult(
        "no-new-dynamic-tasks",
        True,
        f"0 stray xTaskCreate* calls; {len(enum_ids)} registered tasks "
        f"({len(BOOT_STATIC_ACTORS & set(enum_ids))} boot-static, "
        f"{len(retained_pool_ids & set(enum_ids))} static-pool, "
        f"{len(dynamic_in_use)} allowlisted dynamic: {', '.join(dynamic_in_use)})",
    )


def check_no_ble_restart(root: Path) -> CheckResult:
    issues: list[str] = []

    # 1. Zero restart calls anywhere in hal_ble.{h,cpp}.
    for rel in ("src/hal/hal_ble.cpp", "include/hal/hal_ble.h"):
        path = root / rel
        if not path.is_file():
            if rel.endswith(".cpp"):
                issues.append(f"missing {rel}")
            continue
        masked = mask_comments_and_strings(path.read_text(encoding="utf-8"), keep_strings=False)
        for m in RESTART_CALL_RE.finditer(masked):
            line_no = masked.count("\n", 0, m.start()) + 1
            issues.append(f"{rel}:{line_no}: forbidden BLE restart call ({m.group(0).strip()})")

    # 2. Zero restart calls in phone_link.h, zero esp_restart() in phone_link.cpp,
    #    zero restarts in BLE visit paths, and at most one dev-only setup.reset ESP.restart().
    pl_h = root / "include" / "services" / "phone_link.h"
    if pl_h.is_file():
        masked_h = mask_comments_and_strings(pl_h.read_text(encoding="utf-8"), keep_strings=False)
        for m in RESTART_CALL_RE.finditer(masked_h):
            line_no = masked_h.count("\n", 0, m.start()) + 1
            issues.append(f"include/services/phone_link.h:{line_no}: forbidden restart call")

    pl_cpp = root / "src" / "services" / "phone_link.cpp"
    if not pl_cpp.is_file():
        issues.append("missing src/services/phone_link.cpp")
    else:
        raw_pl = pl_cpp.read_text(encoding="utf-8")
        masked_pl = mask_comments_and_strings(raw_pl, keep_strings=False)
        masked_pl_str = mask_comments_and_strings(raw_pl, keep_strings=True)

        for m in RAW_ESP_RESTART_RE.finditer(masked_pl):
            line_no = masked_pl.count("\n", 0, m.start()) + 1
            issues.append(f"src/services/phone_link.cpp:{line_no}: forbidden esp_restart() in phone_link")

        visit_fns = {"serviceVisit", "serviceSetupBle", "openVisit", "closeVisit"}
        blocks = _expand_namespace_blocks(masked_pl)
        for header, line_no, body in blocks:
            fn = _function_name_from_header(header)
            short = fn.rsplit("::", 1)[-1] if fn else None
            if short in visit_fns:
                for m in RESTART_CALL_RE.finditer(body):
                    rel_line = line_no + body.count("\n", 0, m.start())
                    issues.append(
                        f"src/services/phone_link.cpp:{rel_line}: forbidden restart inside BLE visit path {short}()"
                    )
                if re.search(r"\bs_rebootAt\s*=", body):
                    issues.append(
                        f"src/services/phone_link.cpp:{line_no}: forbidden s_rebootAt schedule inside BLE visit path {short}()"
                    )

        # Verify any remaining ESP.restart() in phone_link.cpp is ONLY the dev-only s_rebootAt path.
        all_restarts = list(RESTART_CALL_RE.finditer(masked_pl))
        lines_no_str = masked_pl.splitlines()
        lines_with_str = masked_pl_str.splitlines()
        if len(all_restarts) > 1:
            issues.append(
                f"src/services/phone_link.cpp has {len(all_restarts)} restart calls (at most 1 dev setup.reset ESP.restart() allowed)"
            )
        for m in all_restarts:
            line_no = masked_pl.count("\n", 0, m.start()) + 1
            window = "\n".join(lines_no_str[max(0, line_no - 6):line_no])
            if not re.search(r"\bif\s*\(\s*s_rebootAt\b", window):
                issues.append(
                    f"src/services/phone_link.cpp:{line_no}: restart call outside dev setup.reset s_rebootAt guard"
                )

        # Every non-zero assignment to s_rebootAt must come from the dev-gated "setup.reset" handler.
        for m in re.finditer(r"\bs_rebootAt\s*=\s*([^;]+);", masked_pl):
            rhs = m.group(1).strip()
            if rhs == "0":
                continue
            line_no = masked_pl.count("\n", 0, m.start()) + 1
            window = "\n".join(lines_with_str[max(0, line_no - 10):line_no])
            if '"setup.reset"' not in window or "s_hooks.devReset" not in window:
                issues.append(
                    f"src/services/phone_link.cpp:{line_no}: s_rebootAt assigned outside dev-gated setup.reset handler"
                )

    if issues:
        return CheckResult(
            "no-ble-restart",
            False,
            f"{len(issues)} BLE restart violation(s)",
            tuple(issues),
        )
    return CheckResult(
        "no-ble-restart",
        True,
        "0 restart calls in hal_ble.{h,cpp} and BLE visit paths (only dev-gated setup.reset preserved)",
    )


def _classify_lockdown_cond(cond: str) -> tuple[bool, bool]:
    """Return (is_negated_lockdown, is_positive_lockdown) for a preprocessor condition."""
    if "KAMI_RELEASE_LOCKDOWN" not in cond:
        return (False, False)
    compact = re.sub(r"\s+", "", cond)
    if re.search(
        r"!\s*\(?defined\(KAMI_RELEASE_LOCKDOWN\)|!\s*KAMI_RELEASE_LOCKDOWN\b|KAMI_RELEASE_LOCKDOWN\s*==\s*0",
        compact,
    ):
        return (True, False)
    return (False, True)


def check_hardware_test_lockdown(root: Path) -> CheckResult:
    settings_path = root / "src" / "apps" / "settings_menu_app.cpp"
    if not settings_path.is_file():
        return CheckResult(
            "hardware-test-lockdown",
            False,
            "missing src/apps/settings_menu_app.cpp",
        )

    raw = settings_path.read_text(encoding="utf-8")
    masked = mask_comments_and_strings(raw, keep_strings=True)

    # Stack entries: (is_negated_lockdown, is_positive_lockdown)
    stack: list[tuple[bool, bool]] = []
    unguarded: list[str] = []
    guarded_count = 0

    for line_no, line in enumerate(masked.splitlines(), start=1):
        stripped = line.strip()
        if stripped.startswith("#"):
            m_ifndef = re.match(r"^#\s*ifndef\s+([A-Za-z_][A-Za-z0-9_]*)", stripped)
            m_ifdef = re.match(r"^#\s*ifdef\s+([A-Za-z_][A-Za-z0-9_]*)", stripped)
            m_if = re.match(r"^#\s*if\b(.*)$", stripped)
            m_elif = re.match(r"^#\s*elif\b(.*)$", stripped)
            m_else = re.match(r"^#\s*else\b", stripped)
            m_endif = re.match(r"^#\s*endif\b", stripped)
            if m_ifndef:
                stack.append((m_ifndef.group(1) == "KAMI_RELEASE_LOCKDOWN", False))
                continue
            if m_ifdef:
                stack.append((False, m_ifdef.group(1) == "KAMI_RELEASE_LOCKDOWN"))
                continue
            if m_if:
                stack.append(_classify_lockdown_cond(m_if.group(1)))
                continue
            if m_elif:
                if stack:
                    stack[-1] = _classify_lockdown_cond(m_elif.group(1))
                continue
            if m_else:
                if stack:
                    neg, pos = stack[-1]
                    stack[-1] = (pos, neg)
                continue
            if m_endif:
                if stack:
                    stack.pop()
                continue

        if HARDWARE_TEST_REF_RE.search(line):
            if any(neg for neg, _pos in stack):
                guarded_count += 1
            else:
                unguarded.append(f"src/apps/settings_menu_app.cpp:{line_no}: {stripped}")

    if unguarded:
        return CheckResult(
            "hardware-test-lockdown",
            False,
            f"{len(unguarded)} unguarded hardware_test_app reference(s) in src/apps/settings_menu_app.cpp",
            tuple(unguarded),
        )
    return CheckResult(
        "hardware-test-lockdown",
        True,
        f"all {guarded_count} hardware_test_app reference(s) in src/apps/settings_menu_app.cpp guarded by !KAMI_RELEASE_LOCKDOWN",
    )


def check_no_raw_sd_outside_hal(root: Path, *, strict_no_sd: bool = False) -> CheckResult:
    allowlist = frozenset() if strict_no_sd else RAW_SD_TEMPORARY_ALLOWLIST
    files: list[Path] = []
    for base in ("src", "include"):
        base_dir = root / base
        if not base_dir.is_dir():
            continue
        for p in sorted(base_dir.iterdir()):
            if p.is_file() and p.suffix in SOURCE_SUFFIXES:
                files.append(p)
        for area_name in PRODUCTION_SD_AREAS:
            area_dir = base_dir / area_name
            if not area_dir.is_dir():
                continue
            for p in sorted(area_dir.rglob("*")):
                if p.is_file() and p.suffix in SOURCE_SUFFIXES:
                    files.append(p)

    violations: list[str] = []
    allowlisted_hits: list[str] = []
    for path in files:
        rel = path.relative_to(root).as_posix()
        raw = path.read_text(encoding="utf-8", errors="replace")
        masked_keep = mask_comments_and_strings(raw, keep_strings=True)
        masked_strip = mask_comments_and_strings(raw, keep_strings=False)
        inc_match = RAW_SD_INCLUDE_RE.search(masked_keep)
        call_match = RAW_SD_CALL_RE.search(masked_strip)
        if not inc_match and not call_match:
            continue
        if rel in allowlist:
            allowlisted_hits.append(rel)
            continue
        if inc_match:
            line_no = masked_keep.count("\n", 0, inc_match.start()) + 1
            violations.append(f"{rel}:{line_no}: forbidden #include <SD.h> outside HAL/tooling")
        if call_match:
            line_no = masked_strip.count("\n", 0, call_match.start()) + 1
            violations.append(f"{rel}:{line_no}: forbidden raw {call_match.group(0)} outside HAL/tooling")

    if violations:
        return CheckResult(
            "no-raw-sd-outside-hal",
            False,
            f"{len(violations)} raw <SD.h>/SD.* violation(s) outside HAL/tooling",
            tuple(violations),
        )
    note = (
        f" (Step-B3 temporary allowlist: {', '.join(allowlisted_hits)})"
        if allowlisted_hits
        else " (strict 0-allowlist)"
    )
    return CheckResult(
        "no-raw-sd-outside-hal",
        True,
        f"0 unauthorized raw <SD.h>/SD.* uses across {len(files)} production file(s){note}",
    )


def run_all_checks(root: Path, *, strict_no_sd: bool = False) -> list[CheckResult]:
    return [
        check_no_swap_files(root),
        check_no_duplicate_minimp3(root),
        check_no_trial_envs(root),
        check_morning_diagnostics_preserved(root),
        check_release_lockdown(root),
        check_no_eyes_asset(root),
        check_upload_queue_spi_guard(root),
        check_no_new_dynamic_tasks(root),
        check_no_ble_restart(root),
        check_hardware_test_lockdown(root),
        check_no_raw_sd_outside_hal(root, strict_no_sd=strict_no_sd),
    ]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT, help="Repository root path")
    parser.add_argument(
        "--strict-no-sd",
        action="store_true",
        default=False,
        help="Enforce strict 0-allowlist ban on raw <SD.h>/SD.* (Step B3 readiness)",
    )
    parser.add_argument(
        "--strict",
        action="store_true",
        default=True,
        help="Exit non-zero if any check fails (default)",
    )
    parser.add_argument(
        "--no-strict",
        action="store_false",
        dest="strict",
        help="Always exit 0 after printing per-check status",
    )
    args = parser.parse_args(argv)
    root = args.root.resolve()
    results = run_all_checks(root, strict_no_sd=args.strict_no_sd)

    passed = 0
    failed = 0
    for idx, res in enumerate(results, start=1):
        tag = "PASS" if res.passed else "FAIL"
        if res.passed:
            passed += 1
        else:
            failed += 1
        print(f"[{tag}] {idx}. {res.name}: {res.message}")
        for detail in res.details:
            print(f"         - {detail}")

    print(f"Summary: {passed}/{len(results)} passed, {failed} failed")
    return 1 if (failed and args.strict) else 0


if __name__ == "__main__":
    raise SystemExit(main())
