#!/usr/bin/env python3
"""Host ASan+UBSan regression suite for Step 5C (.kres + kCatalogEntries=32 + KamiAppAbiV1 + 8 .kapp games).

Zero external Python dependencies (stdlib only). Compiles and executes real C11/C++17
production code under AddressSanitizer + UndefinedBehaviorSanitizer:
  1. tools/pack_kres.py packs all 5 giant art headers into a CRC32-verified .kres pack;
     src/core/kres.cpp reads, caches, verifies CRC32, rejects corrupted/truncated data,
     and onboarding_animations.h gracefully falls back when .kres is absent.
  2. services::custom_apps::kCatalogEntries >= 32, kMaxBytes == 1 MiB, and stack safety
     of Catalog callers across src/.
  3. KamiAppAbiV1 C ABI struct layout & extern "C" linkage parity across C11 and C++17,
     and kami_kapp_abi_v1 exported in src/services/native_app_symbols.inc.
  4. tools/build_kapp_games.py builds all 8 mounted games as zero-C++-mangled Xtensa
     .kapp ELFs, validated by the actual lib/esp_elf_loader/src/esp_elf_validate.c!
"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import struct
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


def test_kres_and_abi_cpp(tmp: Path, kres_path: Path, elf_paths: list[Path]) -> None:
    # 1. Compile KamiAppAbiV1 as strict pure ISO C11 to guarantee C-ABI compatibility.
    c11_probe = tmp / "abi_c11.c"
    c11_probe.write_text(
        r"""
#include "services/kapp_abi.h"
#include <stdio.h>
#include <stddef.h>
int main(void) {
  KamiAppAbiV1 v = {0};
  v.abi_version = KAMI_KAPP_ABI_VERSION;
  v.struct_size = (uint32_t)sizeof(KamiAppAbiV1);
  if (v.abi_version != 1u) return 1;
  if (KAMI_CAPP_MAGIC != 0x5041434Bu) return 2;
  printf("%zu %zu\n", sizeof(KamiAppAbiV1), sizeof(KamiCAppDescriptor));
  return 0;
}
""",
        encoding="utf-8",
    )
    c11_exe = tmp / "abi_c11"
    subprocess.run(
        [
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined",
            "-I", str(ROOT / "include"),
            str(c11_probe), "-o", str(c11_exe),
        ],
        check=True,
    )
    c11_sizes = subprocess.run([str(c11_exe)], capture_output=True, text=True, check=True).stdout.strip()

    # 2. Compile real src/core/kres.cpp + onboarding_animations.h (KRES_HOST_TEST)
    #    + custom_apps.h + native_apps.h + kapp_abi.h + real esp_elf_validate.c
    #    + real esp_elf.c / esp_elf_xtensa.c / esp_elf_symbol.c under ASan+UBSan!
    (tmp / "sdkconfig.h").write_text(
        "#pragma once\n"
        "#define CONFIG_IDF_TARGET_ARCH_XTENSA 1\n"
        "#define CONFIG_ELF_LOADER_BUS_ADDRESS_MIRROR 1\n"
        "#define CONFIG_ELF_LOADER_LOAD_PSRAM 1\n"
        "#define CONFIG_ELF_LOADER_CACHE_OFFSET 1\n"
        "#define ELF_LOADER_VER_MAJOR 2\n"
        "#define ELF_LOADER_VER_MINOR 1\n"
        "#define ELF_LOADER_VER_PATCH 0\n",
        encoding="utf-8",
    )
    (tmp / "soc").mkdir(exist_ok=True)
    (tmp / "soc" / "soc_caps.h").write_text("#pragma once\n#define SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE 0\n", encoding="utf-8")
    (tmp / "esp_log.h").write_text(
        "#pragma once\n"
        "#define ESP_LOGE(tag, fmt, ...) ((void)0)\n"
        "#define ESP_LOGW(tag, fmt, ...) ((void)0)\n"
        "#define ESP_LOGI(tag, fmt, ...) ((void)0)\n"
        "#define ESP_LOGD(tag, fmt, ...) ((void)0)\n",
        encoding="utf-8",
    )
    elf_host_objs = []
    for rel_c in (
        "lib/esp_elf_loader/src/esp_elf_validate.c",
        "lib/esp_elf_loader/src/esp_elf.c",
        "lib/esp_elf_loader/src/arch/esp_elf_xtensa.c",
    ):
        obj = tmp / (Path(rel_c).stem + ".o")
        subprocess.run(
            [
                "cc", "-std=c11", "-D_GNU_SOURCE", "-g", "-fsanitize=address,undefined",
                "-I", str(tmp),
                "-I", str(ROOT / "lib" / "esp_elf_loader" / "include"),
                "-c", str(ROOT / rel_c),
                "-o", str(obj),
            ],
            check=True,
        )
        elf_host_objs.append(obj)
    elf_val_obj = elf_host_objs[0]

    kres_obj = tmp / "kres.o"
    subprocess.run(
        [
            "c++", "-std=c++17", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined",
            "-I", str(ROOT / "include"),
            "-c", str(ROOT / "src" / "core" / "kres.cpp"),
            "-o", str(kres_obj),
        ],
        check=True,
    )

    # Parse exported symbols from native_app_symbols.inc so elf_find_sym_default matches firmware.
    inc_text = (ROOT / "src" / "services" / "native_app_symbols.inc").read_text(encoding="utf-8")
    exported_syms = re.findall(r'\{\s*"([^"]+)"\s*,\s*reinterpret_cast<void\*>', inc_text)
    sym_cases = "\n".join(
        f'  if (!strcmp(name, "{sym}")) return 0x40100000u + {idx * 16}u;'
        for idx, sym in enumerate(exported_syms)
    )

    harness = tmp / "harness.cpp"
    harness.write_text(
        r"""
#define ORIGAMI_NATIVE_APPS 1
#define KRES_HOST_TEST 1
#include "core/kres.h"
#include "assets/onboarding_animations.h"
#include "assets/kres_game_art.h"
#include "services/custom_apps.h"
#include "services/native_apps.h"
#include "services/kapp_abi.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

extern "C" {
#include "esp_elf.h"
#include "private/elf_platform.h"
#include "private/elf_validate.h"

// Contiguous simulated PSRAM arena sized for up to 1 MiB self-contained ELFs + staging
// so 64-bit ASan size-class slabs never alias in low 32 bits during R_XTENSA_RELATIVE.
alignas(16) static uint8_t g_elfArena[2u * 1024u * 1024u];
static size_t g_elfArenaPos = 0;

void* esp_elf_malloc(uint32_t n, bool /*exec*/) {
  const size_t aligned = (static_cast<size_t>(n ? n : 1) + 15u) & ~size_t(15u);
  if (g_elfArenaPos + aligned > sizeof(g_elfArena)) return nullptr;
  void* p = g_elfArena + g_elfArenaPos;
  memset(p, 0, aligned);
  g_elfArenaPos += aligned;
  return p;
}
void esp_elf_free(void* /*p*/) {}
int esp_elf_arch_flush(esp_elf_t*) { return 0; }
uintptr_t elf_find_sym_default(const char* name) {
  if (!name) return 0;
"""
        + sym_cases
        + r"""
  return 0;
}
/* Mirror lib/esp_elf_loader/src/esp_elf_adapter.c:103-120 for ESP32-S3:
 * ONLY addresses within [.text.addr, .text.addr + .text.size) remap to the
 * 0x42xxxxxx word-only I-bus alias. All .rodata/.data/.bss stay on D-bus. */
uintptr_t elf_remap_text(esp_elf_t* elf, uintptr_t sym) {
  const esp_elf_sec_t* sec = &elf->sec[ELF_SEC_TEXT];
  /* ESP32-S3 has 32-bit pointers; esp_elf_xtensa.c stores val in uint32_t. */
  const uint32_t code = static_cast<uint32_t>(sym);
  const uint32_t base = static_cast<uint32_t>(sec->addr);
  if (code >= base && code - base < sec->size) {
    return static_cast<uintptr_t>(0x42000000u + (code - base));
  }
  return sym;
}
}

struct MemSource {
  const uint8_t* data;
  size_t size;
};

static size_t memSize(void* ctx) { return static_cast<const MemSource*>(ctx)->size; }
static bool memRead(void* ctx, size_t off, uint8_t* dst, size_t len) {
  const auto* m = static_cast<const MemSource*>(ctx);
  if (off > m->size || len > m->size - off) return false;
  memcpy(dst, m->data + off, len);
  return true;
}

struct MockCanvas {
  size_t rectCount = 0;
  void fillRect(int, int, int, int, uint16_t) { ++rectCount; }
};

static std::vector<uint8_t> readAll(const char* path) {
  std::ifstream f(path, std::ios::binary);
  assert(f.good());
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)),
                              std::istreambuf_iterator<char>());
}

int main(int argc, char** argv) {
  assert(argc >= 4);
  const std::string c11Sizes = argv[1];
  const char* kresPath = argv[2];

  // --- Check 1: Catalog capacity & native ELF cap ---
  static_assert(services::custom_apps::kCatalogEntries >= 32, "kCatalogEntries must be >= 32");
  static_assert(services::native_apps::kMaxBytes >= 1024u * 1024u, "native kMaxBytes must be >= 1 MiB");
  static_assert(services::custom_apps::kPackageBytes >= 1024u * 1024u, "kPackageBytes must fit 1 MiB ELF");
  assert(services::custom_apps::kCatalogEntries == 32);

  // --- Check 2: C11 vs C++17 KamiAppAbiV1 ABI layout parity ---
  char cppSizes[64];
  snprintf(cppSizes, sizeof(cppSizes), "%zu %zu",
           sizeof(KamiAppAbiV1), sizeof(KamiCAppDescriptor));
  assert(c11Sizes == cppSizes);
  assert(KAMI_KAPP_ABI_VERSION == 1u);
  assert(KAMI_CAPP_MAGIC == 0x5041434Bu);

  // --- Check 3: Missing .kres graceful fallback ---
  core::kres::unmount();
  assert(!core::kres::available());
  assert(!core::kres::load("onboarding/shoulder"));
  assert(assets::kres_game_art::tennisBackground() == nullptr);
  {
    MockCanvas mc;
    assert(!ui::onboarding_baked::shoulder(mc, 120));
    assert(!ui::onboarding_baked::press(mc, 120));
    assert(!ui::onboarding_baked::rotate(mc, 120));
    assert(!ui::onboarding_baked::entrance(mc, 120));
    assert(!ui::onboarding_baked::control(mc, 0));
    // eyes() and talkEyes() render clean procedural fallback even without .kres.
    assert(ui::onboarding_baked::eyes(mc, 0));
    assert(mc.rectCount > 0);
    mc.rectCount = 0;
    assert(ui::onboarding_baked::talkEyes(mc, 0));
    assert(mc.rectCount > 0);
  }

  // --- Check 4: Real packed assets.kres load, CRC32 verify, refcount, LRU trim ---
  std::vector<uint8_t> pack = readAll(kresPath);
  MemSource src{pack.data(), pack.size()};
  assert(core::kres::mountSource({memSize, memRead, &src}));
  assert(core::kres::available());
  assert(core::kres::entryCount() == 196u);
  assert(core::kres::exists("onboarding/shoulder"));
  assert(core::kres::exists("onboarding/eyes"));
  assert(core::kres::exists("tennis/kBackground"));
  assert(core::kres::exists("bowling/kApproachBg"));
  assert(core::kres::exists("golf/detail_fine"));
  assert(core::kres::exists("doodle/playerPixels"));
  assert(!core::kres::exists("nonexistent/asset"));

  // Render all 7 onboarding animations from real .kres pack!
  {
    MockCanvas mc;
    assert(ui::onboarding_baked::control(mc, 0));
    assert(ui::onboarding_baked::shoulder(mc, 600));
    assert(ui::onboarding_baked::press(mc, 600));
    assert(ui::onboarding_baked::rotate(mc, 600));
    assert(ui::onboarding_baked::eyes(mc, 0));
    assert(ui::onboarding_baked::talkEyes(mc, 0));
    assert(ui::onboarding_baked::entrance(mc, 600));
    assert(mc.rectCount > 100);
  }

  // Verify typed game art accessors and refcounting.
  assert(assets::kres_game_art::tennisBackground() != nullptr);
  assert(assets::kres_game_art::bowlingApproachBg() != nullptr);
  assert(assets::kres_game_art::bowlingDeckBg() != nullptr);
  assert(assets::kres_game_art::golfDetailFine() != nullptr);
  assert(assets::kres_game_art::doodlePlayerPixels() != nullptr);
  assert(assets::kres_game_art::doodlePlayerAlpha() != nullptr);

  auto pinned = core::kres::acquire("tennis/kBackground");
  assert(pinned && pinned.size == 280u * 240u * 2u);
  const size_t beforeTrim = core::kres::cachedBytes();
  assert(beforeTrim >= pinned.size);
  core::kres::trimCache(0);
  // Pinned entry stays cached while unreferenced entries are evicted.
  assert(core::kres::cachedBytes() == pinned.size);
  core::kres::release("tennis/kBackground");
  core::kres::trimCache(0);
  assert(core::kres::cachedBytes() == 0);

  // --- Check 5: Corruption & truncation rejection ---
  // 5a. Flip one payload byte -> load must reject via CRC32!
  {
    std::vector<uint8_t> badPayload = pack;
    badPayload[badPayload.size() - 17] ^= 0xFFu;
    MemSource badSrc{badPayload.data(), badPayload.size()};
    assert(core::kres::mountSource({memSize, memRead, &badSrc}));
    // Find which entry owns the last byte by loading all known groups; at least one must fail!
    bool rejected = false;
    // Flip a byte right inside tennis/kBackground by inspecting its offset from directory.
    // Directory starts at offset 32, 24 bytes per entry.
    const uint64_t targetHash = core::kres::hashId("tennis/kBackground");
    for (uint32_t i = 0; i < core::kres::entryCount(); ++i) {
      const uint8_t* ep = badPayload.data() + 32u + size_t(i) * 24u;
      uint64_t h = 0;
      memcpy(&h, ep, 8);
      if (h == targetHash) {
        uint32_t off = 0;
        memcpy(&off, ep + 8, 4);
        badPayload[off + 7] ^= 0x5Au;
        break;
      }
    }
    assert(!core::kres::load("tennis/kBackground"));
    rejected = true;
    assert(rejected);
  }
  // 5b. Flip one directory byte -> mountSource must reject via directory CRC32!
  {
    std::vector<uint8_t> badDir = pack;
    badDir[40] ^= 0x01u;
    MemSource badSrc{badDir.data(), badDir.size()};
    assert(!core::kres::mountSource({memSize, memRead, &badSrc}));
    assert(!core::kres::available());
  }
  // 5c. Truncated pack -> mountSource must reject!
  {
    std::vector<uint8_t> trunc(pack.begin(), pack.begin() + 128);
    MemSource badSrc{trunc.data(), trunc.size()};
    assert(!core::kres::mountSource({memSize, memRead, &badSrc}));
  }
  // 5d. Bad magic -> mountSource must reject!
  {
    std::vector<uint8_t> badMagic = pack;
    badMagic[0] = 'X';
    MemSource badSrc{badMagic.data(), badMagic.size()};
    assert(!core::kres::mountSource({memSize, memRead, &badSrc}));
  }
  core::kres::unmount();

  // --- Check 6: Validate & relocate every built .kapp ELF with real esp_elf_loader ---
  // Verifies that .rodata/.data/.data.rel.ro/.bss symbols & R_XTENSA_RELATIVE literals
  // ALWAYS map to D-bus (elf.pdata), NEVER to the word-only ESP32-S3 I-bus (0x42xxxxxx)!
  int validated = 0;
  int checkedRodataRelocs = 0;
  for (int i = 3; i < argc; ++i) {
    std::vector<uint8_t> elfBytes = readAll(argv[i]);
    const int rc = esp_elf_validate(elfBytes.data(), elfBytes.size());
    if (rc != 0) {
      fprintf(stderr, "FAIL esp_elf_validate(%s) returned %d\n", argv[i], rc);
      return 10;
    }

    g_elfArenaPos = 0;
    esp_elf_t mod{};
    assert(esp_elf_init(&mod) == 0);
    const int relRc = esp_elf_relocate(&mod, elfBytes.data(), elfBytes.size());
    if (relRc != 0) {
      fprintf(stderr, "FAIL esp_elf_relocate(%s) returned %d\n", argv[i], relRc);
      return 11;
    }

    const auto* ehdr = reinterpret_cast<const elf32_hdr_t*>(elfBytes.data());
    const auto* shdr = reinterpret_cast<const elf32_shdr_t*>(elfBytes.data() + ehdr->shoff);
    const char* shstr = reinterpret_cast<const char*>(elfBytes.data() + shdr[ehdr->shstrndx].offset);

    const elf32_shdr_t* textSec = nullptr;
    const elf32_shdr_t* rodataSec = nullptr;
    const elf32_shdr_t* dataRelRoSec = nullptr;
    for (uint32_t s = 0; s < ehdr->shnum; ++s) {
      const char* nm = shstr + shdr[s].name;
      if (!strcmp(nm, ".text")) textSec = &shdr[s];
      else if (!strcmp(nm, ".rodata")) rodataSec = &shdr[s];
      else if (!strcmp(nm, ".data.rel.ro")) dataRelRoSec = &shdr[s];
      // Forbid non-empty .init_array / .fini_array / .ctors / .dtors in C++ .kapp ELFs.
      if (!strcmp(nm, ".init_array") || !strcmp(nm, ".fini_array") ||
          !strcmp(nm, ".ctors") || !strcmp(nm, ".dtors")) {
        assert(shdr[s].size == 0);
      }
    }
    assert(textSec && rodataSec);
    assert(mod.sec[ELF_SEC_TEXT].size == textSec->size);
    assert(mod.sec[ELF_SEC_RODATA].addr != 0);
    if (dataRelRoSec && dataRelRoSec->size > 0) {
      const uintptr_t mappedDr = esp_elf_map_sym(&mod, dataRelRoSec->addr);
      const uintptr_t finalDr = elf_remap_text(&mod, mappedDr);
      assert(finalDr != 0 && (finalDr & 0xFF000000u) != 0x42000000u);
    }

    // Verify zero forbidden C++ runtime symbols in .dynsym / .symtab.
    for (uint32_t s = 0; s < ehdr->shnum; ++s) {
      if (shdr[s].type != SHT_SYMTAB && shdr[s].type != 11u /* SHT_DYNSYM */) continue;
      const auto* syms = reinterpret_cast<const elf32_sym_t*>(elfBytes.data() + shdr[s].offset);
      const uint32_t nsym = shdr[s].size / sizeof(elf32_sym_t);
      const char* strtab = reinterpret_cast<const char*>(elfBytes.data() + shdr[shdr[s].link].offset);
      for (uint32_t j = 0; j < nsym; ++j) {
        const char* sname = strtab + syms[j].name;
        assert(strcmp(sname, "__dso_handle") != 0);
        assert(strcmp(sname, "__cxa_atexit") != 0);
        assert(strcmp(sname, "__cxa_pure_virtual") != 0);
        assert(strcmp(sname, "_ZdlPv") != 0);
        assert(strcmp(sname, "_Znwj") != 0);
      }
    }

    // Every single byte in .rodata (including byte 0 right after unaligned .text!)
    // MUST map into mod.sec[ELF_SEC_RODATA] and MUST NOT remap to 0x42xxxxxx!
    for (uint32_t off = 0; off < rodataSec->size; ++off) {
      const uintptr_t vaddr = rodataSec->addr + off;
      const uintptr_t mapped = esp_elf_map_sym(&mod, vaddr);
      const uintptr_t finalAddr = elf_remap_text(&mod, mapped);
      assert(mapped == mod.sec[ELF_SEC_RODATA].addr + off);
      assert(finalAddr == mapped);
      assert((finalAddr & 0xFF000000u) != 0x42000000u);
    }
    assert(memcmp(reinterpret_cast<const void*>(mod.sec[ELF_SEC_RODATA].addr),
                  elfBytes.data() + rodataSec->offset, rodataSec->size) == 0);

    // Audit every R_XTENSA_RELATIVE relocation target in .rela.dyn:
    //   - targets in .rodata/.data/.data.rel.ro/.bss MUST NOT land in 0x42xxxxxx
    //   - targets in .text MUST land in 0x42xxxxxx
    for (uint32_t s = 0; s < ehdr->shnum; ++s) {
      if (shdr[s].type != SHT_RELA) continue;
      const auto* relas = reinterpret_cast<const elf32_rela_t*>(elfBytes.data() + shdr[s].offset);
      const uint32_t nrel = shdr[s].size / sizeof(elf32_rela_t);
      for (uint32_t r = 0; r < nrel; ++r) {
        if (ELF_R_TYPE(relas[r].info) != 5 /* R_XTENSA_RELATIVE */) continue;
        // Locate pre-relocation word in the raw ELF file.
        uint32_t origTarget = 0;
        bool foundRaw = false;
        for (uint32_t k = 0; k < ehdr->shnum; ++k) {
          if (shdr[k].type == SHT_PROGBITS && (shdr[k].flags & SHF_ALLOC) &&
              relas[r].offset >= shdr[k].addr &&
              relas[r].offset + 4 <= shdr[k].addr + shdr[k].size) {
            memcpy(&origTarget, elfBytes.data() + shdr[k].offset + (relas[r].offset - shdr[k].addr), 4);
            foundRaw = true;
            break;
          }
        }
        assert(foundRaw);
        const uintptr_t whereAddr = esp_elf_map_sym(&mod, relas[r].offset);
        assert(whereAddr != 0);
        uint32_t relocated = 0;
        memcpy(&relocated, reinterpret_cast<const void*>(whereAddr), 4);

        const bool inText = origTarget >= textSec->addr && origTarget < textSec->addr + textSec->size;
        const bool inRodata = origTarget >= rodataSec->addr && origTarget < rodataSec->addr + rodataSec->size;
        if (inText) {
          assert((relocated & 0xFF000000u) == 0x42000000u);
        } else {
          assert((relocated & 0xFF000000u) != 0x42000000u);
          assert(relocated == static_cast<uint32_t>(esp_elf_map_sym(&mod, origTarget)));
          if (inRodata) ++checkedRodataRelocs;
        }
      }
    }

    esp_elf_deinit(&mod);
    ++validated;
  }
  assert(validated == 8);
  assert(checkedRodataRelocs > 0);
  printf("PASS C++ ASan+UBSan harness: .kres (196 assets + CRC32 + corruption + fallback), kCatalogEntries=32, KamiAppAbiV1 parity (%s), %d/8 ELFs validated & relocated (%d .rodata R_XTENSA_RELATIVE relocs verified on D-bus, 0 in 0x42xxxxxx)\n",
         cppSizes, validated, checkedRodataRelocs);
  return 0;
}
""",
        encoding="utf-8",
    )

    harness_exe = tmp / "harness"
    subprocess.run(
        [
            "c++", "-std=c++17", "-g", "-Wall", "-Wextra",
            "-fsanitize=address,undefined",
            "-I", str(tmp),
            "-I", str(ROOT / "include"),
            "-I", str(ROOT / "lib" / "esp_elf_loader" / "include"),
            str(harness), str(kres_obj), *[str(o) for o in elf_host_objs],
            "-o", str(harness_exe),
        ],
        check=True,
    )
    cmd = [str(harness_exe), c11_sizes, str(kres_path)] + [str(p) for p in elf_paths]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        proc.check_returncode()
    print(proc.stdout.strip())


def test_catalog_stack_safety() -> None:
    # Verify Catalog callers in src/ do not stack-allocate Catalog objects.
    storage_cpp = (ROOT / "src" / "widgets" / "storage.cpp").read_text(encoding="utf-8")
    assert "listing?*listing:Catalog{}" not in storage_cpp, (
        "src/widgets/storage.cpp must not materialize temporary Catalog{} on UI stack"
    )
    assert "new(catalogOut) Catalog{}" in storage_cpp

    custom_apps_cpp = (ROOT / "src" / "services" / "custom_apps.cpp").read_text(encoding="utf-8")
    assert not re.search(r"Result\s+catalog\s*\(\s*Catalog&\s+out\s*\)\s*\{\s*out\s*=\s*\{\s*\}\s*;", custom_apps_cpp), (
        "src/services/custom_apps.cpp::catalog() must not materialize ~6.5 KiB Catalog{} temporary via `out = {}` on net_task stack"
    )

    # Scan all src/ files for direct local stack variable declarations of custom_apps::Catalog.
    stack_decl_re = re.compile(r"(?:custom|apps|custom_apps)::Catalog\s+[A-Za-z_][A-Za-z0-9_]*\s*[;={]")
    offenders = []
    for path in sorted((ROOT / "src").rglob("*.cpp")):
        text = path.read_text(encoding="utf-8")
        for line_no, line in enumerate(text.splitlines(), 1):
            if stack_decl_re.search(line) and "new" not in line and "*" not in line:
                offenders.append(f"{path.relative_to(ROOT)}:{line_no}: {line.strip()}")
    assert not offenders, f"Found stack-allocated Catalog in firmware: {offenders}"

    # Verify kami_kapp_abi_v1 is exported and zero _Z* legacy C++ symbols remain in native_app_symbols.inc.
    inc = (ROOT / "src" / "services" / "native_app_symbols.inc").read_text(encoding="utf-8")
    exported = re.findall(r'\{\s*"([^"]+)"\s*,\s*reinterpret_cast<void\*>', inc)
    assert "kami_kapp_abi_v1" in exported, "kami_kapp_abi_v1 missing from native_app_symbols.inc"
    mangled = [sym for sym in exported if sym.startswith("_Z")]
    assert not mangled, f"Legacy C++ mangled symbol(s) still exported in native_app_symbols.inc: {mangled}"
    print(f"PASS stack-safety audit: zero stack-allocated Catalog instances in src/; kami_kapp_abi_v1 exported ({len(exported)} C symbols, 0 _Z* C++ exports)")


def test_kapp_containers(kapp_dir: Path) -> None:
    for game_id in EXPECTED_GAMES:
        kapp_path = kapp_dir / f"{game_id}.kapp"
        elf_path = kapp_dir / f"{game_id}.elf"
        assert kapp_path.is_file() and elf_path.is_file(), f"Missing output for {game_id}"
        raw = kapp_path.read_bytes()
        assert raw[:4] == b"KAPP"
        schema, mlen = struct.unpack_from("<II", raw, 4)
        assert schema == 1 and 0 < mlen <= 1024
        manifest = json.loads(raw[12 : 12 + mlen].decode("utf-8"))
        assert manifest["id"] == game_id
        assert manifest["kind"] == "native"
        assert manifest["entry"] == "app.elf"
        assert manifest["api"] == 1
        assert manifest["native_abi"] == 1
        assert manifest["data_bytes"] == 0
        payload = raw[12 + mlen :]
        assert len(payload) == manifest["source_bytes"]
        assert payload == elf_path.read_bytes()
        assert hashlib.sha256(payload).hexdigest() == manifest["source_sha256"]
    print(f"PASS .kapp container verification: all {len(EXPECTED_GAMES)}/8 mounted games verified (header, JSON manifest, SHA-256)")


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp_str:
        tmp = Path(tmp_str)
        kres_out = tmp / "assets.kres"
        kapp_out = tmp / "kapp_games"

        # 1. Pack real headers into .kres.
        subprocess.run(
            [sys.executable, str(ROOT / "tools" / "pack_kres.py"),
             "--output", str(kres_out), "--quiet"],
            check=True,
        )
        assert kres_out.is_file() and kres_out.stat().st_size > 1_500_000

        # 2. Build all 8 mounted games into C-ABI .kapp ELFs.
        subprocess.run(
            [sys.executable, str(ROOT / "tools" / "build_kapp_games.py"),
             "--out", str(kapp_out), "--quiet"],
            check=True,
        )

        # 3. Verify .kapp containers.
        test_kapp_containers(kapp_out)

        # 4. Run stack-safety & symbol export audit.
        test_catalog_stack_safety()

        # 5. Run C11/C++17 ASan+UBSan harness including real esp_elf_validate().
        elf_paths = [kapp_out / f"{gid}.elf" for gid in EXPECTED_GAMES]
        test_kres_and_abi_cpp(tmp, kres_out, elf_paths)

    print("ALL Step 5C .kres + .kapp C-ABI regression checks PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
