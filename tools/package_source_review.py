"""Package tracked source and resolved library sources for private release review.

The linked SDK archive set is classified in third_party/linked-library-licenses.json.
No Git metadata, device data or private production build outputs are included.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import subprocess
import tarfile
import urllib.request
from check_public_distribution import check_paths, check_tracked

root = Path(__file__).resolve().parents[1]
check_tracked()
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--environment', required=True)
p.add_argument('--framework', type=Path, required=True)
p.add_argument('--output', type=Path, required=True)
a = p.parse_args()
framework = a.framework.resolve()
deps = root / '.pio/libdeps' / a.environment
if not deps.is_dir() or not (framework / 'package.json').is_file():
    raise SystemExit('Build the environment first and supply its framework package')
entries = []
allowed_sdk_archives = {
    row['archive']
    for row in json.loads((root / 'third_party/linked-library-licenses.json').read_text(encoding='utf-8'))['libraries']
}
tracked = subprocess.check_output(['git', 'ls-files', '-z'], cwd=root).decode().split('\0')
for name in filter(None, tracked):
    entries.append((root / name, 'application/' + name))

def add_tree(base, prefix):
    if not base.is_dir():
        return
    for f in sorted(base.rglob('*')):
        rel = f.relative_to(base)
        if any(x.startswith('.') or x in ('__pycache__', 'examples') for x in rel.parts):
            continue
        if f.is_symlink():
            raise SystemExit('Refusing symlink in source archive: ' + str(rel))
        if f.is_file():
            entries.append((f, prefix + '/' + rel.as_posix()))

for base, prefix in [(deps, 'dependencies')] + [
    (framework / n, 'framework/' + n) for n in ('cores', 'libraries', 'variants')
]:
    add_tree(base, prefix)
entries.append((framework / 'package.json', 'framework/package.json'))

# Include managed IDF components resolved by the hybrid build (excluding tests/examples).
managed = root / 'managed_components'
if managed.is_dir():
    add_tree(managed, 'managed_components')

# Include the exact S3 SDK headers/objects needed to relink the LGPL libraries.
# Support both legacy framework-arduinoespressif32/tools/sdk/esp32s3 and
# pioarduino's sibling framework-arduinoespressif32-libs/esp32s3 package.
sdk_roots = []
legacy_sdk = framework / 'tools/sdk/esp32s3'
if legacy_sdk.is_dir():
    sdk_roots.append((legacy_sdk, framework, 'framework'))
sibling_libs = framework.parent / 'framework-arduinoespressif32-libs/esp32s3'
if sibling_libs.is_dir():
    sdk_roots.append((sibling_libs, framework.parent / 'framework-arduinoespressif32-libs', 'framework-libs'))
    libs_pkg = framework.parent / 'framework-arduinoespressif32-libs/package.json'
    if libs_pkg.is_file():
        entries.append((libs_pkg, 'framework-libs/package.json'))
espidf_pkg = framework.parent / 'framework-espidf/package.json'
if espidf_pkg.is_file():
    entries.append((espidf_pkg, 'framework-espidf/package.json'))

sdk = []
for sdk_dir, rel_root, archive_prefix in sdk_roots:
    for f in sorted(sdk_dir.rglob('*')):
        if f.is_symlink():
            raise SystemExit('Refusing symlink in SDK: ' + str(f))
        if f.is_file():
            norm_name = re.sub(
                r'^libframework-arduinoespressif32-src-[0-9a-f]+\.a$',
                'libframework-arduinoespressif32-src.a',
                f.name,
            )
            if f.suffix == '.a' and norm_name not in allowed_sdk_archives:
                continue
            rel_path = f.relative_to(rel_root).as_posix()
            entries.append((f, f'{archive_prefix}/{rel_path}'))
            sdk.append({'path': f'{archive_prefix}/{rel_path}', 'sha256': hashlib.sha256(f.read_bytes()).hexdigest()})

for f in sorted((framework / 'tools').glob('platformio-build*.py')):
    entries.append((f, 'framework/tools/' + f.name))

# The optional GNU FreeFont bitmap headers retain their own font license.
# Supply the upstream editable font sources with those generated headers.
font_url = 'https://ftp.gnu.org/gnu/freefont/freefont-src-20120503.tar.gz'
with urllib.request.urlopen(font_url, timeout=60) as response:
    font_source = response.read(16 * 1024 * 1024 + 1)
if hashlib.sha256(font_source).hexdigest() != '0d62e2e22655f841c3ac5fb8c8059a52fe2c09c695d9e8eda9903406e942657a':
    raise SystemExit('GNU FreeFont source checksum mismatch')

manifest = []
check_paths(name for _, name in entries)
a.output.parent.mkdir(parents=True, exist_ok=True)
with tarfile.open(a.output, 'w:gz') as archive:
    def put(name, data):
        info = tarfile.TarInfo(name)
        info.size = len(data)
        info.mode = 0o644
        info.mtime = 0
        archive.addfile(info, io.BytesIO(data))

    for f, n in entries:
        if f.is_symlink():
            raise SystemExit('Refusing tracked symlink: ' + n)
        b = f.read_bytes()
        put(n, b)
        manifest.append({'path': n, 'sha256': hashlib.sha256(b).hexdigest()})
    name = 'font-source/freefont-src-20120503.tar.gz'
    put(name, font_source)
    manifest.append({'path': name, 'sha256': hashlib.sha256(font_source).hexdigest()})
    put('SOURCE-MANIFEST.json', (json.dumps(manifest, indent=2) + '\n').encode())
    put('SDK-INVENTORY.json', (json.dumps(sdk, indent=2) + '\n').encode())
    put(
        'REVIEW-STATUS.txt',
        b'Source/relink companion for the identified candidate.\n'
        b'Includes exact locally resolved application and library source.\n'
        b'SDK binary libraries are limited to the reviewed link-map archive set. '
        b'Vendor radio sources are not supplied; retained licenses permit binary redistribution.\n'
        b'No assertion of byte-identical reproduction of the original official release.\n',
    )
print('Packaged', len(manifest), 'source files; SDK manifest entries:', len(sdk))
