#!/usr/bin/env python3
"""Pack giant KamiOS static art headers into a CRC32-verified .kres binary pack.

Zero external dependencies (Python 3 stdlib only).

Parses:
  - include/assets/onboarding_animations.h  -> onboarding/<anim> (packed RLE blobs)
  - include/assets/bowling_art.h            -> bowling/<array>
  - include/assets/tennis_art.h             -> tennis/<array>
  - include/assets/golf_art.h               -> golf/<array>
  - include/assets/doodle_notebook.h        -> doodle/<array>

Output (default): build/assets.kres + build/assets.kres.json
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import struct
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]

KRES_MAGIC = b"KRES"
KRES_VERSION = 1
KRES_HEADER_FMT = "<4sIIIIIII"  # 32 bytes
KRES_ENTRY_FMT = "<QIIII"       # 24 bytes

ARRAY_HEADER_RE = re.compile(
    r"static\s+const\s+(uint8_t|int8_t|uint16_t|int16_t|uint32_t)\s+"
    r"([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])+\s*=\s*\{"
)

TYPE_STRUCT = {
    "uint8_t": "B",
    "int8_t": "b",
    "uint16_t": "H",
    "int16_t": "h",
    "uint32_t": "I",
}

ONBOARDING_SPECS = [
    # (kres_id, prefix, width, originX, originY, periodMs, frameStepMs)
    ("onboarding/control",   "control",  37,  30, 146,   40, 40),
    ("onboarding/shoulder",  "shoulder", 100, 20,   8, 2600, 40),
    ("onboarding/press",     "press",    96, 184,  24, 2600, 40),
    ("onboarding/rotate",    "rotate",   96, 184,  24, 6400, 40),
    ("onboarding/eyes",      "eyes",     190, 45,  36, 3600, 40),
    ("onboarding/talk_eyes", "talkEyes", 140, 70,  38, 3600, 40),
    ("onboarding/entrance",  "entrance", 280,  0,   0, 3400, 40),
]


def fnv1a_64(text: str) -> int:
    h = 14695981039346656037
    for b in text.encode("utf-8"):
        h ^= b
        h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def crc32_u32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def parse_int_tokens(body: str) -> list[int]:
    # Strip C/C++ comments and inner braces (for 2D arrays like uint16_t a[N][M]).
    body = re.sub(r"//[^\n]*|/\*.*?\*/", "", body, flags=re.DOTALL)
    body = body.replace("{", " ").replace("}", " ")
    tokens = [tok.strip() for tok in body.split(",") if tok.strip()]
    out: list[int] = []
    for tok in tokens:
        tok = tok.rstrip("uUlL")
        out.append(int(tok, 0))
    return out


def parse_header_arrays(path: Path) -> dict[str, tuple[str, list[int]]]:
    text = path.read_text(encoding="utf-8")
    result: dict[str, tuple[str, list[int]]] = {}
    for m in ARRAY_HEADER_RE.finditer(text):
        ctype, name = m.groups()
        pos = m.end()
        depth = 1
        while pos < len(text) and depth > 0:
            ch = text[pos]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
            pos += 1
        body = text[m.end() : pos - 1]
        result[name] = (ctype, parse_int_tokens(body))
    return result


def pack_typed_array(ctype: str, values: list[int]) -> bytes:
    fmt = "<" + str(len(values)) + TYPE_STRUCT[ctype]
    return struct.pack(fmt, *values)


def pack_onboarding_rle(
    arrays: dict[str, tuple[str, list[int]]],
    prefix: str,
    width: int,
    origin_x: int,
    origin_y: int,
    period_ms: int,
    frame_step_ms: int,
) -> bytes:
    _, frames = arrays[f"{prefix}Frames"]
    _, offsets = arrays[f"{prefix}Offsets"]
    _, runs = arrays[f"{prefix}Runs"]
    # RleAnimHeader (20 bytes):
    #   uint16_t width, int16_t originX, int16_t originY,
    #   uint16_t periodMs, uint16_t frameStepMs, uint16_t frameCount,
    #   uint32_t offsetCount, uint32_t runCount
    hdr = struct.pack(
        "<HhhHHHII",
        width,
        origin_x,
        origin_y,
        period_ms,
        frame_step_ms,
        len(frames),
        len(offsets),
        len(runs),
    )
    frame_bytes = struct.pack(f"<{len(frames)}B", *frames)
    pad_len = (-len(frame_bytes)) & 3
    offset_bytes = struct.pack(f"<{len(offsets)}I", *offsets)
    run_bytes = struct.pack(f"<{len(runs)}I", *runs)
    return hdr + frame_bytes + (b"\x00" * pad_len) + offset_bytes + run_bytes


def collect_assets(root: Path) -> list[tuple[str, bytes, str]]:
    assets: list[tuple[str, bytes, str]] = []

    # 1. Onboarding animations (7 packed RLE blobs).
    ob_path = root / "include" / "assets" / "onboarding_animations.h"
    ob_arrays = parse_header_arrays(ob_path)
    for kres_id, prefix, width, ox, oy, period_ms, step_ms in ONBOARDING_SPECS:
        blob = pack_onboarding_rle(ob_arrays, prefix, width, ox, oy, period_ms, step_ms)
        assets.append((kres_id, blob, "onboarding"))

    # 2. Raw typed arrays from game art headers.
    raw_headers = [
        ("bowling", root / "include" / "assets" / "bowling_art.h"),
        ("tennis",  root / "include" / "assets" / "tennis_art.h"),
        ("golf",    root / "include" / "assets" / "golf_art.h"),
        ("doodle",  root / "include" / "assets" / "doodle_notebook.h"),
    ]
    for group, path in raw_headers:
        arrays = parse_header_arrays(path)
        if not arrays:
            raise RuntimeError(f"No static const arrays found in {path}")
        for name, (ctype, values) in arrays.items():
            blob = pack_typed_array(ctype, values)
            assets.append((f"{group}/{name}", blob, group))

    return assets


def build_kres_bytes(assets: list[tuple[str, bytes, str]]) -> tuple[bytes, list[dict]]:
    # Sort strictly ascending by FNV-1a 64-bit hash and check for collisions.
    keyed = []
    seen_hashes: dict[int, str] = {}
    for asset_id, payload, group in assets:
        h = fnv1a_64(asset_id)
        if h in seen_hashes:
            raise RuntimeError(f"FNV-1a hash collision: {asset_id} vs {seen_hashes[h]}")
        seen_hashes[h] = asset_id
        keyed.append((h, asset_id, payload, group))
    keyed.sort(key=lambda item: item[0])

    header_size = struct.calcsize(KRES_HEADER_FMT)
    entry_size = struct.calcsize(KRES_ENTRY_FMT)
    dir_size = len(keyed) * entry_size
    data_start = header_size + dir_size

    dir_buf = bytearray()
    payload_buf = bytearray()
    manifest: list[dict] = []

    for h, asset_id, payload, group in keyed:
        # 4-byte align every payload start.
        pad = (-len(payload_buf)) & 3
        if pad:
            payload_buf.extend(b"\x00" * pad)
        offset = data_start + len(payload_buf)
        crc = crc32_u32(payload)
        flags = 0
        dir_buf.extend(struct.pack(KRES_ENTRY_FMT, h, offset, len(payload), flags, crc))
        payload_buf.extend(payload)
        manifest.append({
            "id": asset_id,
            "group": group,
            "id_hash": f"0x{h:016x}",
            "offset": offset,
            "raw_size": len(payload),
            "flags": flags,
            "crc32": f"0x{crc:08x}",
        })

    total_size = data_start + len(payload_buf)
    dir_crc = crc32_u32(bytes(dir_buf))
    hdr = struct.pack(
        KRES_HEADER_FMT,
        KRES_MAGIC,
        KRES_VERSION,
        len(keyed),
        0,
        dir_crc,
        total_size,
        0,
        0,
    )
    return hdr + bytes(dir_buf) + bytes(payload_buf), manifest


def verify_kres_bytes(blob: bytes) -> int:
    header_size = struct.calcsize(KRES_HEADER_FMT)
    entry_size = struct.calcsize(KRES_ENTRY_FMT)
    if len(blob) < header_size:
        raise RuntimeError("KRES pack truncated before header")
    magic, version, count, flags, dir_crc, total_size, r0, r1 = struct.unpack_from(
        KRES_HEADER_FMT, blob, 0
    )
    if magic != KRES_MAGIC or version != KRES_VERSION:
        raise RuntimeError(f"Bad KRES header: magic={magic!r} version={version}")
    if total_size != len(blob):
        raise RuntimeError(f"KRES total_size mismatch: header={total_size} actual={len(blob)}")
    dir_bytes = blob[header_size : header_size + count * entry_size]
    if crc32_u32(dir_bytes) != dir_crc:
        raise RuntimeError("KRES directory CRC32 mismatch")

    prev_hash = -1
    data_start = header_size + count * entry_size
    for i in range(count):
        h, offset, raw_size, eflags, expected_crc = struct.unpack_from(
            KRES_ENTRY_FMT, dir_bytes, i * entry_size
        )
        if h <= prev_hash:
            raise RuntimeError(f"KRES directory unsorted at index {i}")
        prev_hash = h
        if offset < data_start or offset + raw_size > len(blob):
            raise RuntimeError(f"KRES entry {i} out of bounds")
        actual_crc = crc32_u32(blob[offset : offset + raw_size])
        if actual_crc != expected_crc:
            raise RuntimeError(
                f"KRES entry {i} payload CRC mismatch: 0x{actual_crc:08x} != 0x{expected_crc:08x}"
            )
    return count


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--output", type=Path, default=None, help="Output .kres path (default: build/assets.kres)")
    parser.add_argument("--manifest", type=Path, default=None, help="Optional JSON manifest path")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    output = (args.output or (root / "build" / "assets.kres")).resolve()
    manifest_path = args.manifest.resolve() if args.manifest else output.with_suffix(".kres.json")

    assets = collect_assets(root)
    blob, manifest = build_kres_bytes(assets)
    verified_count = verify_kres_bytes(blob)

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(blob)
    manifest_path.write_text(
        json.dumps(
            {
                "version": KRES_VERSION,
                "entry_count": verified_count,
                "total_bytes": len(blob),
                "entries": manifest,
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )

    if not args.quiet:
        by_group: dict[str, int] = {}
        for item in manifest:
            by_group[item["group"]] = by_group.get(item["group"], 0) + item["raw_size"]
        print(f"Packed {verified_count} assets into {output} ({len(blob):,} bytes, {len(blob)/1024:.1f} KiB) [CRC32 verified]")
        for grp, sz in sorted(by_group.items()):
            print(f"  {grp:12s}: {sz:9,d} bytes ({sz/1024:.1f} KiB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
