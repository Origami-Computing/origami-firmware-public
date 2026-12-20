#!/usr/bin/env python3
"""Check the reviewed SDK archive inventory and native Mbed TLS 3.x linkage in a build link map."""
from pathlib import Path
import argparse, json, re

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument('--map', type=Path, required=True)
a = p.parse_args()
s = a.map.read_text(encoding='utf-8', errors='replace').replace('\\', '/')
inventory = json.loads((root / 'third_party/linked-library-licenses.json').read_text(encoding='utf-8'))
known = {i['archive'] for i in inventory['libraries']}
raw_actual = set(re.findall(r'/(lib[^/\s()]+\.a)\(', s))
# Normalize path-hashed Arduino-as-IDF-component archive name across build hosts.
actual = {
    re.sub(r'^libframework-arduinoespressif32-src-[0-9a-f]+\.a$', 'libframework-arduinoespressif32-src.a', name)
    for name in raw_actual
}
assert actual, 'No linked archives found'
assert actual <= known, 'Unreviewed SDK/library archives: ' + str(sorted(actual - known))
for i in inventory['libraries']:
    for n in [i['primary_notice']] + i['additional_notices']:
        assert (root / n).is_file(), n
assert 'esp-idf/mbedtls/mbedtls/library/libmbedtls.a(ssl_tls.c.o)' in s, (
    'Missing ESP-IDF 5.4+ source-built Mbed TLS 3.x ssl_tls translation unit'
)
assert 'libmbedtls_2.a' not in s, 'Legacy precompiled Mbed TLS 2.x archive was linked'
print('PASS reviewed archive inventory and native Mbed TLS 3.x linkage:', len(actual), 'archives')
