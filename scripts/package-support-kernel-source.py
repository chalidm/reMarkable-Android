#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Package cached upstream source and the exact tested per-model instrumentation."""
import hashlib
import json
from pathlib import Path
import sys
import zipfile

import os

root = Path(__file__).resolve().parents[1]
output = Path(sys.argv[1])
def settings(path):
    """One flat KEY=VALUE configuration file; shell quotes are stripped."""
    values = {}
    for line in path.read_text().splitlines():
        if line and not line.startswith('#') and '=' in line:
            key, value = line.split('=', 1)
            values[key] = value[1:-1] if len(value) >= 2 and value[0] == value[-1] == "'" else value
    return values
bases = settings(root / 'config/stock-bases.env')
stock_base = os.environ.get('RM_STOCK_BASE') or bases['RM_STOCK_BASE_DEFAULT']
assert stock_base in bases['RM_STOCK_BASES'].split(), f'unsupported stock base {stock_base}'
stock = {family: settings(root / f'config/stock/{family}-{stock_base}.env') for family in ('ferrari', 'chiappa')}
assert stock['ferrari']['RM_KERNEL_SOURCE_ARCHIVE'] == stock['chiappa']['RM_KERNEL_SOURCE_ARCHIVE']
upstream = root / stock['ferrari']['RM_KERNEL_SOURCE_ARCHIVE']
def digest(path):
    with path.open('rb') as handle:
        return hashlib.file_digest(handle, 'sha256').hexdigest()
pins = dict(reversed(line.split('  ', 1)) for line in (root / 'manifests/downloads.sha256').read_text().splitlines())
assert digest(upstream) == pins[stock['ferrari']['RM_KERNEL_SOURCE_ARCHIVE']]
files = [(upstream, 'upstream/' + upstream.name)]
files.append((root / 'config/stock-bases.env', 'config/stock-bases.env'))
files.append((root / 'manifests/downloads.sha256', 'manifests/downloads.sha256'))
for directory in ['kernel/patches', 'kernel/support', 'config/targets', 'config/stock']:
    files += [(p, str(p.relative_to(root))) for p in sorted((root / directory).iterdir()) if p.is_file()]
for name in ['build-support-kernel.sh', 'build-support-report.sh', 'support-rust-linker.sh',
             'apply-kernel-patches.sh', 'package-support-kernel-source.py',
             'derive-support-module-symbols.py']:
    files.append((root / 'scripts' / name, 'scripts/' + name))
files.append((root / 'config/target.env', 'config/target.env'))
files.append((root / 'docs/SUPPORT_KERNEL_RETENTION.md', 'SUPPORT_KERNEL_RETENTION.md'))
for name in ['test_kernel_capsule.py', 'test_support_runtime_trace.py']:
    files.append((root / 'deployment/tests' / name, 'deployment/tests/' + name))
images = {}
for family, image in [('ferrari', 'fitImage'), ('chiappa', 'fitImage.ahab')]:
    build = root / f'build/stock-{stock_base}' / family / 'support-kernel'
    images[family] = digest(build / 'artifacts' / image)
    # Include the exact diagnostic build snapshots for BOTH image hashes.
    for name in ['rm_support_recorder.c', 'rm_support_format.h', 'main.c', 'Makefile']:
        files.append((build / 'source/init' / name, f'tested/{family}/init/{name}'))
    files.append((build / 'artifacts/kernel.config', f'tested/{family}/kernel.config'))
    files.append((build / 'artifacts/initcall-symbols.txt', f'tested/{family}/initcall-symbols.txt'))
    files.append((build / 'artifacts/stack-symbols.txt', f'tested/{family}/stack-symbols.txt'))
    files.append((build / 'artifacts/module-symbol-provenance.json', f'tested/{family}/module-symbol-provenance.json'))
    files.append((build / 'kernel/certs/signing_key.x509', f'tested/{family}/signing_key.x509'))
    for name in ['kernel/printk/printk.c', 'include/linux/printk.h']:
        files.append((build / 'source' / name, f'tested/{family}/{name}'))
    assert digest(build / 'source/init/rm_support_recorder.c') == digest(root / 'kernel/support/recorder.c')
# Bundle checksum-verified cached Rust dependency archives for the static
# observer/reader as well. No source download and no private tablet corpus.
import tomllib
lock = tomllib.loads((root/'kernel/support/Cargo.lock').read_text())
cache = Path.home()/'.cargo/registry/cache'
for package in lock['package']:
    if 'checksum' not in package: continue
    name = f"{package['name']}-{package['version']}.crate"
    candidates = list(cache.glob('*/'+name))
    archive = next((p for p in candidates if digest(p) == package['checksum']), None)
    assert archive is not None, f'Verified cached dependency missing: {name}'
    files.append((archive, 'rust-dependencies/'+name))
readme = '''Diagnostic kernel corresponding source, r13

No source was downloaded for this archive. The complete verified upstream
kernel tarball, its licenses, all six Android port patches, diagnostic source,
model configuration and exact tested init/ snapshots are included.

To reconstruct tested source, extract the upstream tarball, apply the six
kernel/patches patches in order, then replace init/main.c, init/Makefile,
init/rm_support_recorder.c and init/rm_support_format.h with tested/MODEL/init/.
Also replace kernel/printk/printk.c and include/linux/printk.h with the matching
tested/MODEL snapshots (the equivalent change is kernel/support/printk.patch).
Use tested/MODEL/kernel.config with the model SDK specified in config/targets/
and the stock base in config/stock/ (this archive was built for stock ''' + stock_base + ''').
Build Image and dtbs out-of-tree. FIT/AHAB construction commands are in
scripts/build-support-kernel.sh and the upstream model .its files.
The included signing_key.x509 files are PUBLIC certificates only; no private
signing key is supplied. Build signing keys locally as needed. The configuration
keeps the normal Android module ABI. No proprietary toolchain is included.

The shared current recorder source supports both models. Build snapshots bind
each binary; physical validation coverage is stated separately in TEST-RESULTS.
Do not claim a rebuilt image was physically tested solely because its source
is in this archive. SHA256SUMS.json binds the tested binary hashes and files.

For the static capsule helper and native Rust privacy reader, use the model
SDK commands in build-support-kernel.sh/build-support-report.sh. Supply the
matching public initcall-symbols.txt through RM_SUPPORT_INITCALL_SYMBOLS.
Supply stack-symbols.txt through RM_SUPPORT_STACK_SYMBOLS. These public lists
come from the tested kernel builds; never generate them from device logs.
The final lists also include named module init aliases and stack symbols from
the existing matching-ABI module builds, bound by module-symbol-provenance.json.
For reader-only builds from this source archive, the included lists suffice;
there is no need to rebuild the modules or run the allowlist-generation step.
Cargo.lock and checksum-verified .crate archives are included for all Rust
reader/observer dependencies. Extract their sources and use Cargo source
replacement/vendor configuration to build offline. Their license texts are
inside each .crate archive. No private logs or device identifiers are included.
'''
with zipfile.ZipFile(output, 'x', compression=zipfile.ZIP_DEFLATED) as archive:
    hashes = {}
    for path, name in files:
        assert path.is_file() and not path.is_symlink()
        assert path.suffix != '.pem'
        archive.write(path, name, compress_type=zipfile.ZIP_STORED if path == upstream else zipfile.ZIP_DEFLATED)
        hashes[name] = digest(path)
    archive.writestr('README.txt', readme)
    archive.writestr('SHA256SUMS.json', json.dumps({'built_images':images,'source_files':hashes}, indent=2)+'\n')
print(output, digest(output))
