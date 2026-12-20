#!/usr/bin/env python3
"""Verify IDF 5.4+ native mbedTLS 3.x TLS Finished safety and absence of legacy 2.x shims.

Step 4.1 migrated the firmware to Hybrid ESP-IDF 5.4.2 + Arduino 3.2.1 (pioarduino),
which ships native Mbed TLS 3.6.x where ssl_calc_verify_tls_* and
ssl_calc_finished_tls_* propagate hash/PRF errors natively. The legacy IDF 4.4 /
mbedTLS 2.x backport (third_party/mbedtls-finished/ + src/hal/mbedtls_finished.c +
--wrap linker overrides) must stay deleted.
"""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]

# 1. Legacy IDF 4.4 / mbedTLS 2.x backport shim must not be reintroduced.
assert not (ROOT / 'third_party/mbedtls-finished').exists(), (
    'legacy third_party/mbedtls-finished/ shim must stay removed on IDF 5.4+ mbedTLS 3.x')
assert not (ROOT / 'src/hal/mbedtls_finished.c').exists(), (
    'legacy src/hal/mbedtls_finished.c shim must stay removed on IDF 5.4+ mbedTLS 3.x')

# 2. platformio.ini must target Hybrid ESP-IDF 5.4+ / Arduino 3.2+ without --wrap=mbedtls_* hacks.
pio_ini = (ROOT / 'platformio.ini').read_text(encoding='utf-8')
assert re.search(r'platform-espressif32/releases/download/5[4-9]\.', pio_ini), (
    'platformio.ini must pin pioarduino ESP-IDF 5.4+ platform')
assert re.search(r'^\s*framework\s*=\s*arduino\s*,\s*espidf\b', pio_ini, flags=re.M), (
    'platformio.ini must build with hybrid arduino, espidf framework')
assert '--wrap=mbedtls_' not in pio_ini, (
    'platformio.ini must not use legacy --wrap=mbedtls_* linker overrides')

# 3. Production code must use mbedTLS 3.x SHA-256 APIs (no removed *_ret suffixes).
legacy_ret = re.compile(r'\bmbedtls_sha(?:1|256|512)_(?:starts|update|finish)_ret\s*\(')
for area in ('src', 'include'):
    for path in (ROOT / area).rglob('*'):
        if path.suffix in ('.c', '.cc', '.cpp', '.h', '.hpp') and path.is_file():
            text = path.read_text(encoding='utf-8', errors='replace')
            assert not legacy_ret.search(text), f'legacy mbedTLS 2.x *_ret API found in {path}'

# 4. If local ESP-IDF mbedTLS headers/sources are installed, confirm Mbed TLS 3.x native checks.
pio_packages = Path.home() / '.platformio/packages'
version_candidates = (
    pio_packages / 'framework-espidf/components/mbedtls/mbedtls/include/mbedtls/build_info.h',
    pio_packages / 'framework-arduinoespressif32-libs/esp32s3/include/mbedtls/mbedtls/include/mbedtls/build_info.h',
)
for header in version_candidates:
    if header.is_file():
        hdr = header.read_text(encoding='utf-8', errors='replace')
        match = re.search(r'#define\s+MBEDTLS_VERSION_MAJOR\s+(\d+)', hdr)
        assert match and int(match.group(1)) >= 3, f'expected Mbed TLS >= 3.x in {header}'

ssl_tls = pio_packages / 'framework-espidf/components/mbedtls/mbedtls/library/ssl_tls.c'
if ssl_tls.is_file():
    tls_src = ssl_tls.read_text(encoding='utf-8', errors='replace')
    assert re.search(r'static\s+int\s+ssl_calc_finished_tls_sha256\s*\(', tls_src), (
        'expected mbedTLS 3.x int-returning ssl_calc_finished_tls_sha256')
    assert re.search(r'static\s+int\s+ssl_calc_verify_tls_sha256\s*\(', tls_src), (
        'expected mbedTLS 3.x int-returning ssl_calc_verify_tls_sha256')

print('PASS: IDF 5.4 native mbedTLS 3.x verified; legacy TLS Finished shim and --wrap hacks absent')
