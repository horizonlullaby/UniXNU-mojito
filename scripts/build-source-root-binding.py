#!/usr/bin/env python3
"""Compile the owner root/Data hooks into libSourceRootBinding.a for XNU_EXTRA_LD_ARCHIVES.

- SourceRootBinding.cpp: owner root/SystemOS authorization hooks (UniXNU-sheng, same ShengUfs).
- PaganiOverlayStubs.cpp: link targets for optional Pagani overlay weak imports.
- BootWatchdogPolicy.c: writes launchd's disabled.plist for com.apple.watchdogd when
  disable-watchdogd=1 is on the command line (called from load_init_program after the
  Data mount, injected by prepare-xnu-root-auth.py).
"""
import hashlib
import json
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/source-root-binding'
OUT.mkdir(parents=True, exist_ok=True)


def find_source(name):
    candidates = [
        ROOT / 'kits' / 'mojito' / name,
        ROOT / 'kits' / 'sheng' / name,
        ROOT / 'package' / name,
    ]
    found = next((p for p in candidates if p.is_file()), None)
    if found is None:
        raise SystemExit(f'{name} not found under package/ or kits/')
    return found


def load_recipe(*names):
    for name in names:
        path = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / name
        if path.is_file():
            return json.loads(path.read_text().strip().rstrip(','))
    raise SystemExit(f'compile recipe missing: tried {names}')


cpp_record = load_recipe('iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
c_record = load_recipe('bsd/DEVELOPMENT/kern_exec.o.json', 'bsd/DEVELOPMENT/bsd_init.o.json')


def compile_command(record, source, obj):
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
    return command


jobs = [
    ('SourceRootBinding.cpp', cpp_record),
    ('PaganiOverlayStubs.cpp', cpp_record),
    ('BootWatchdogPolicy.c', c_record),
]
objects = []
report_sources = []
for name, record in jobs:
    source = find_source(name)
    obj = OUT / (Path(name).stem + '.o')
    result = subprocess.run(compile_command(record, source, obj), cwd=record['directory'],
                            capture_output=True, text=True)
    (OUT / (Path(name).stem + '.log')).write_text(result.stdout + result.stderr)
    if result.returncode != 0:
        raise SystemExit((result.stdout + result.stderr)[-3500:])
    raw = obj.read_bytes()
    if len(raw) < 8 or struct.unpack_from('<II', raw) != (0xfeedfacf, 0x0100000c):
        raise SystemExit(f'{obj.name} is not an ordinary ARM64 Mach-O object')
    objects.append(obj)
    report_sources.append({'source': str(source),
                           'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(),
                           'object_sha256': hashlib.sha256(raw).hexdigest()})

archive = OUT / 'libSourceRootBinding.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *[str(o) for o in objects]], check=True)
(OUT / 'build-report.json').write_text(json.dumps({
    'sources': report_sources,
    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    'link_variable': 'XNU_EXTRA_LD_ARCHIVES',
}, indent=2) + '\n')
print('PASS: SourceRootBinding.o + PaganiOverlayStubs.o + BootWatchdogPolicy.o ->', archive)
