#!/usr/bin/env python3
"""Build all 8 mounted KamiOS games as standalone C-ABI .kapp packages.

Targets:
  - Xtensa ESP32-S3 ELF32 via ESP-IDF 5.4 GCC 14 (`toolchain-xtensa-esp-elf`)
  - Stable C ABI vtable (`include/services/kapp_abi.h`, symbol `kami_kapp_abi_v1`)
  - Zero C++-mangled (`_Z*`) symbol imports
  - Deployable to SD `/kami/apps/<id>.kapp` or `customapps` flash partition (0xC30000)

Zero external Python dependencies (stdlib only).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

KAPP_MAGIC = b"KAPP"
KAPP_SCHEMA_VERSION = 1
KAPP_API_VERSION = 1
KAPP_NATIVE_ABI = 1
KAPP_MAX_ELF_BYTES = 1024 * 1024
EM_XTENSA = 94
ET_DYN = 3
ET_EXEC = 2

MOUNTED_GAMES = [
    ("tennis",           "Tennis",           "1.0.0"),
    ("bowling",          "Bowling",          "1.0.0"),
    ("golf",             "Golf",             "1.0.0"),
    ("dumb_flappy_bird", "Dumb Flappy Bird", "1.0.0"),
    ("doodle_jump",      "Doodle Jump",      "1.0.0"),
    ("pong",             "Pong",             "1.0.0"),
    ("tetris",           "Tetris",           "1.0.0"),
    ("trex",             "T-Rex Game",       "1.0.0"),
]

# Additional shared firmware sources compiled when a game uses a C++ main.cpp entrypoint.
EXTRA_CPP_SOURCES: dict[str, list[str]] = {
    "bowling": [
        "src/core/bowling.cpp",
        "src/core/swing_track.cpp",
        "src/games/bowling_view.cpp",
    ],
    "tennis": [
        "src/core/tennis.cpp",
        "src/games/tennis_view.cpp",
    ],
    "golf": [
        "src/core/golf.cpp",
        "src/core/golf_course.cpp",
        "src/core/swing_track.cpp",
        "src/ui/golf_render.cpp",
        "src/ui/golf_draw.cpp",
        "src/ui/golf_help.cpp",
    ],
}

# Per-game compile flags. Art-heavy games embed their canonical art and doodle
# fonts directly in the .kapp ELF .rodata (relocated to PSRAM) so every game
# works standalone with zero SD card or external assets.kres dependency.
EXTRA_GAME_FLAGS: dict[str, list[str]] = {
    "tennis": ["-DKAMI_KAPP_EMBED_ART=1"],
    "bowling": ["-DKAMI_KAPP_EMBED_ART=1"],
    "golf": ["-DKAMI_KAPP_EMBED_ART=1"],
    "doodle_jump": ["-DKAMI_KAPP_EMBED_ART=1"],
}

FORBIDDEN_CPP_RUNTIME_SYMS = {
    "__cxa_pure_virtual",
    "__cxa_atexit",
    "__dso_handle",
    "__aeabi_atexit",
}


def find_xtensa_tool(tool_name: str) -> Path:
    env_dir = os.environ.get("XTENSA_TOOLCHAIN_BIN")
    candidates = []
    if env_dir:
        candidates.append(Path(env_dir) / tool_name)
    home = Path.home()
    candidates.extend([
        home / ".platformio" / "packages" / "toolchain-xtensa-esp-elf" / "bin" / tool_name,
        home / ".platformio" / "packages" / "toolchain-xtensa-esp32s3" / "bin" / tool_name,
    ])
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    found = shutil.which(tool_name)
    if found:
        return Path(found)
    raise RuntimeError(f"Could not locate {tool_name} (install PlatformIO toolchain-xtensa-esp-elf)")


def load_exported_symbols(root: Path) -> set[str]:
    inc = root / "src" / "services" / "native_app_symbols.inc"
    text = inc.read_text(encoding="utf-8")
    return set(re.findall(r'\{\s*"([^"]+)"\s*,\s*reinterpret_cast<void\*>', text))


def parse_elf32_header(elf_bytes: bytes) -> tuple[int, int, int]:
    if len(elf_bytes) < 52 or elf_bytes[:4] != b"\x7fELF":
        raise RuntimeError("Not an ELF binary")
    e_type, e_machine, e_version, e_entry = struct.unpack_from("<HHII", elf_bytes, 16)
    if e_version != 1:
        raise RuntimeError(f"Unsupported ELF version {e_version}")
    return e_type, e_machine, e_entry


def pack_kapp(game_id: str, name: str, version: str, elf_bytes: bytes) -> tuple[bytes, str]:
    elf_sha = hashlib.sha256(elf_bytes).hexdigest()
    empty_sha = hashlib.sha256(b"").hexdigest()
    manifest = {
        "id": game_id,
        "name": name,
        "version": version,
        "kind": "native",
        "category": "game",
        "entry": "app.elf",
        "api": KAPP_API_VERSION,
        "native_abi": KAPP_NATIVE_ABI,
        "source_bytes": len(elf_bytes),
        "data_bytes": 0,
        "source_sha256": elf_sha,
        "data_sha256": empty_sha,
    }
    manifest_bytes = json.dumps(manifest, separators=(",", ":")).encode("utf-8")
    if len(manifest_bytes) > 1024:
        raise RuntimeError(f"Manifest exceeds 1024 bytes for {game_id}")
    header = KAPP_MAGIC + struct.pack("<II", KAPP_SCHEMA_VERSION, len(manifest_bytes))
    return header + manifest_bytes + elf_bytes, elf_sha


def build_game(
    root: Path,
    out_dir: Path,
    gcc: Path,
    gxx: Path,
    nm: Path,
    exported_syms: set[str],
    game_id: str,
    name: str,
    version: str,
) -> dict:
    cpp_src = root / "kapp_games" / game_id / "main.cpp"
    c_src = root / "kapp_games" / game_id / "main.c"
    if cpp_src.is_file():
        main_src = cpp_src
        is_cpp = True
    elif c_src.is_file():
        main_src = c_src
        is_cpp = False
    else:
        raise RuntimeError(f"Missing game source: {cpp_src} or {c_src}")

    obj_dir = out_dir / "obj" / game_id
    obj_dir.mkdir(parents=True, exist_ok=True)
    elf_path = out_dir / f"{game_id}.elf"
    kapp_path = out_dir / f"{game_id}.kapp"

    common_inc = [
        "-I", str(root / "include"),
        "-I", str(root / "kapp_games" / "common"),
    ]
    base_xtensa_flags = [
        "-mlongcalls",
        "-mtext-section-literals",
        "-fno-common",
        "-fPIC",
        "-Os",
        "-ffunction-sections",
        "-fdata-sections",
    ]
    cpp_abi_flags = [
        "-std=c++17",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-threadsafe-statics",
        "-fno-use-cxa-atexit",
        "-DKAMI_KAPP_MODULE=1",
    ]

    game_flags = EXTRA_GAME_FLAGS.get(game_id, [])

    obj_paths: list[Path] = []
    main_obj = obj_dir / f"{main_src.stem}.o"
    if is_cpp:
        cmd = [
            str(gxx),
            *base_xtensa_flags,
            *cpp_abi_flags,
            *game_flags,
            "-Wall",
            "-Wextra",
            "-Werror",
            *common_inc,
            "-c", str(main_src),
            "-o", str(main_obj),
        ]
    else:
        cmd = [
            str(gcc),
            *base_xtensa_flags,
            *game_flags,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            *common_inc,
            "-c", str(main_src),
            "-o", str(main_obj),
        ]
    subprocess.run(cmd, check=True)
    obj_paths.append(main_obj)

    if is_cpp:
        for idx, rel_src in enumerate(EXTRA_CPP_SOURCES.get(game_id, [])):
            extra_src = root / rel_src
            if not extra_src.is_file():
                raise RuntimeError(f"Missing extra source for {game_id}: {extra_src}")
            extra_obj = obj_dir / f"{idx:02d}_{extra_src.stem}.o"
            extra_cmd = [
                str(gxx),
                *base_xtensa_flags,
                *cpp_abi_flags,
                *game_flags,
                "-Wall",
                "-Wextra",
                "-Wno-unused-parameter",
                "-Wno-missing-field-initializers",
                *common_inc,
                "-c", str(extra_src),
                "-o", str(extra_obj),
            ]
            subprocess.run(extra_cmd, check=True)
            obj_paths.append(extra_obj)

    linker = gxx if is_cpp else gcc
    ldflags = [
        str(linker),
        "-shared",
        "-nostdlib",
        "-Wl,-e,app_main",
        "-Wl,--gc-sections",
        "-Wl,--unresolved-symbols=ignore-all",
        *[str(p) for p in obj_paths],
        "-o", str(elf_path),
    ]
    subprocess.run(ldflags, check=True)

    elf_bytes = elf_path.read_bytes()
    if len(elf_bytes) == 0 or len(elf_bytes) > KAPP_MAX_ELF_BYTES:
        raise RuntimeError(f"{game_id}.elf size out of range: {len(elf_bytes)}")

    e_type, e_machine, e_entry = parse_elf32_header(elf_bytes)
    if e_machine != EM_XTENSA:
        raise RuntimeError(f"{game_id}.elf wrong machine {e_machine} (expected {EM_XTENSA})")
    if e_type not in (ET_DYN, ET_EXEC):
        raise RuntimeError(f"{game_id}.elf wrong type {e_type}")
    if e_entry == 0:
        raise RuntimeError(f"{game_id}.elf missing app_main entry point")

    # Audit undefined symbols: zero C++ mangled names, 100% covered by firmware exports.
    nm_proc = subprocess.run(
        [str(nm), "-u", "--format=just-symbols", str(elf_path)],
        capture_output=True,
        text=True,
        check=True,
    )
    undef = sorted({line.strip() for line in nm_proc.stdout.splitlines() if line.strip()})
    mangled = [s for s in undef if s.startswith("_Z")]
    if mangled:
        raise RuntimeError(f"{game_id}.elf imports C++-mangled symbol(s): {mangled}")
    forbidden_rt = [s for s in undef if s in FORBIDDEN_CPP_RUNTIME_SYMS]
    if forbidden_rt:
        raise RuntimeError(f"{game_id}.elf imports forbidden C++ runtime symbol(s): {forbidden_rt}")
    if "kami_kapp_abi_v1" not in undef:
        raise RuntimeError(f"{game_id}.elf does not import kami_kapp_abi_v1")
    missing = [s for s in undef if s not in exported_syms]
    if missing:
        raise RuntimeError(f"{game_id}.elf imports unexported symbol(s): {missing}")

    kapp_bytes, elf_sha = pack_kapp(game_id, name, version, elf_bytes)
    kapp_path.write_bytes(kapp_bytes)

    return {
        "id": game_id,
        "name": name,
        "version": version,
        "lang": "c++17" if is_cpp else "c11",
        "elf_bytes": len(elf_bytes),
        "kapp_bytes": len(kapp_bytes),
        "entry_addr": f"0x{e_entry:x}",
        "elf_sha256": elf_sha,
        "imports": undef,
        "elf_path": str(elf_path),
        "kapp_path": str(kapp_path),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--out", type=Path, default=None, help="Output directory (default: build/kapp_games)")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    out_dir = (args.out or (root / "build" / "kapp_games")).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    gcc = find_xtensa_tool("xtensa-esp32s3-elf-gcc")
    gxx = find_xtensa_tool("xtensa-esp32s3-elf-g++")
    nm = find_xtensa_tool("xtensa-esp32s3-elf-gcc-nm")
    exported_syms = load_exported_symbols(root)
    if "kami_kapp_abi_v1" not in exported_syms:
        raise RuntimeError("kami_kapp_abi_v1 not exported in src/services/native_app_symbols.inc")

    results = []
    for game_id, name, version in MOUNTED_GAMES:
        results.append(build_game(root, out_dir, gcc, gxx, nm, exported_syms, game_id, name, version))

    manifest_out = out_dir / "manifest.json"
    manifest_out.write_text(
        json.dumps(
            {
                "abi_version": KAPP_NATIVE_ABI,
                "target_partition": "customapps@0xC30000",
                "sd_dir": "/kami/apps",
                "games": results,
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )

    if not args.quiet:
        print(f"Built {len(results)} C-ABI .kapp game packages using {gcc.name} -> {out_dir}")
        for r in results:
            print(
                f"  {r['id']:18s} ELF={r['elf_bytes']:5d} B  KAPP={r['kapp_bytes']:5d} B  "
                f"imports={r['imports']}"
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
