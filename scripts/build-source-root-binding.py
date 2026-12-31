#!/usr/bin/env python3
"""Compile package/SourceRootBinding.cpp into an archive the XNU owner hooks link.

The kernel's owner SystemOS/root checks (XNU_OWNER_ROOT_AUDIT/ROOT_TRUST and
XNU_OWNER_CACHE_MOUNT) call native_verified_block_root_authorized() and
native_verified_block_volume_device(). Those live in SourceRootBinding.cpp and
walk the IOMedia registry down to the UFS window's
native_ufs_block_authenticates(). Adapted from UniXNU-sheng (same ShengUfs).

Uses the C++ compile recipe of IOPlatformExpert.cpp, exactly as the other
package archive builders reuse an XNU compile record.
"""
import hashlib
import json
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/source-root-binding'
OUT.mkdir(parents=True, exist_ok=True)

candidates = [
    ROOT / 'kits' / 'mojito' / 'SourceRootBinding.cpp',
    ROOT / 'kits' / 'sheng' / 'SourceRootBinding.cpp',
    ROOT / 'package' / 'SourceRootBinding.cpp',
]
source = next((p for p in candidates if p.is_file()), None)
if source is None:
    raise SystemExit('SourceRootBinding.cpp not found under package/ or kits/')

recipe_path = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
if not recipe_path.is_file():
    raise SystemExit(f'compile recipe missing: {recipe_path}')
record = json.loads(recipe_path.read_text().strip().rstrip(','))
obj = OUT / 'SourceRootBinding.o'

command, i = [], 0
arguments = record['arguments']
while i < len(arguments):
    arg = arguments[i]
    if arg == record['file']:
        command.append(str(source))
    elif arg == '-o':
        command += ['-o', str(obj)]
        i += 1
    elif arg in ('-MF', '-MJ'):
        i += 1
    elif arg == '-Xclang' and i + 1 < len(arguments) and arguments[i + 1].startswith('-W'):
        i += 1
    elif not arg.startswith('-W') and arg not in ('-MD', '-MP'):
        command.append(arg)
    i += 1
command += ['-I', str(ROOT / '.cache/xnu-work/osfmk'),
            '-I', str(ROOT / 'kits/VerifiedRoot/include'),
            '-Wno-unused-parameter']
result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True)
(OUT / 'SourceRootBinding.log').write_text(result.stdout + result.stderr)
if result.returncode != 0:
    raise SystemExit((result.stdout + result.stderr)[-3500:])

raw = obj.read_bytes()
if len(raw) < 8 or struct.unpack_from('<II', raw) != (0xfeedfacf, 0x0100000c):
    raise SystemExit('SourceRootBinding.o is not an ordinary ARM64 Mach-O object')

archive = OUT / 'libSourceRootBinding.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', str(archive), str(obj)], check=True)
(OUT / 'build-report.json').write_text(json.dumps({
    'source': str(source),
    'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(),
    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    'link_variable': 'XNU_EXTRA_LD_ARCHIVES',
}, indent=2) + '\n')
print('PASS: SourceRootBinding.o (ARM64 Mach-O) ->', archive)
