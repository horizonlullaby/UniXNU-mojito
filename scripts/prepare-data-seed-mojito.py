#!/usr/bin/env python3
"""Build the Y900 (mojito) first-install APFS Data seed on a macOS host.

Derived from UniXNU-instantnoodlep's scripts/prepare-data-seed-ci.py. Unlike
UniXNU's make-data-seed.py this keeps the OS volume's uid/gid values on the
new seed (attach owners=on), disables com.apple.watchdogd plus the two
wallpaper poster extensions that abort-loop without a Metal/GPU backend in the
seed's launchd disabled database, and keeps the container at 1 GiB so
NativeRamBlock keeps every page writable in RAM (a disk above 2 GiB routes
writes through the optional persistent store).

Run as root:
  sudo python3 scripts/prepare-data-seed-mojito.py --unixnu ../UniXNU --gib 1 \
      --output data.dbr --skip-setup
"""
import argparse
import hashlib
import json
import os
import plistlib
import shutil
import stat
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

GIB = 1024 ** 3
BUILD = '21H461'
# These two Poster extensions ask for Metal at launch and abort-loop when the
# board has no GPU/Metal driver; that takes the lock screen down after a few
# seconds.  They are the same two labels sheng-lite=1 disables in other ports.
LAUNCHD_DISABLED = (
    'com.apple.watchdogd',
    'com.apple.NanoUniverse.AegirProxyApp.AegirPoster',
    'com.apple.WatchFacesWallpaperSupport.KaleidoscopePoster',
)
PREF_VALUES = dict(CAEnableDeepFramebuffer=False, CAEnableFramebufferCompression=False,
                   CAEnableIOSurfaceCompression=False)
# Directories every installation Data volume carries. Owners follow the device's
# own /private/var; the ones the OS image does not ship get the values below.
RUNTIME_DIRS = [
    ('keybags', 0o755, 501, 20),
    ('mobile/tmp', 0o755, 501, 501),
    ('tmp', 0o1777, 0, 0),
    ('run', 0o755, 0, 1),
    ('containers/Bundle', 0o755, 0, 0),
    ('containers/Data/System', 0o755, 0, 0),
    ('containers/Shared/SystemGroup', 0o755, 0, 0),
    ('containers/Temp', 0o755, 0, 0),
]


def attach(image, mount, *, owners='on', readonly=False):
    mount.mkdir(parents=True, exist_ok=True)
    command = ['hdiutil', 'attach', str(image), '-nobrowse', '-owners', owners,
               '-mountpoint', str(mount), '-plist']
    if readonly:
        command.insert(2, '-readonly')
    return plistlib.loads(subprocess.check_output(command))


def detach(mount):
    subprocess.run(['hdiutil', 'detach', str(mount)], check=False,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def copy_var(source, target):
    """Copy the OS volume's private/var keeping uid/gid, mode, times and symlinks."""
    counts = dict(regular_files=0, directories=0, symlinks=0)
    for dirpath, dirnames, filenames in os.walk(source, followlinks=False):
        relative = os.path.relpath(dirpath, source)
        if relative == '.':
            dirnames[:] = [name for name in dirnames if name != 'staged_system_apps']
        destination = target if relative == '.' else target / relative
        destination.mkdir(parents=True, exist_ok=True)
        current = Path(dirpath).lstat()
        os.chmod(destination, stat.S_IMODE(current.st_mode))
        os.lchown(destination, current.st_uid, current.st_gid)
        counts['directories'] += 1
        for name in list(dirnames) + list(filenames):
            src = Path(dirpath) / name
            dst = destination / name
            info = src.lstat()
            if stat.S_ISLNK(info.st_mode):
                if os.path.lexists(dst):
                    dst.unlink()
                os.symlink(os.readlink(src), dst)
                os.lchown(dst, info.st_uid, info.st_gid)
                counts['symlinks'] += 1
                if name in dirnames:
                    dirnames.remove(name)
            elif stat.S_ISREG(info.st_mode):
                shutil.copy2(src, dst)
                os.lchown(dst, info.st_uid, info.st_gid)
                counts['regular_files'] += 1
    return counts


def sha256_file(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as handle:
        while chunk := handle.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def merge_pref(root, home, name, values):
    path = root / home / 'Library/Preferences' / (name + '.plist')
    path.parent.mkdir(parents=True, exist_ok=True)
    existed = path.exists()
    content = plistlib.loads(path.read_bytes()) if existed else {}
    content.update(values)
    path.write_bytes(plistlib.dumps(content, fmt=plistlib.FMT_BINARY))
    path.chmod(0o644)
    if not existed:
        owner = 0 if home == 'root' else 501
        os.lchown(path, owner, 0 if owner == 0 else 20)


def skip_setup_prefs(root):
    merge_pref(root, 'mobile', 'com.apple.purplebuddy', dict(
        SetupDone=True, SetupFinishedAllSteps=True, SetupVersion=11, daemonizeNeedsToRun=False))
    merge_pref(root, 'mobile', 'com.apple.purplebuddy.notbackedup', {name: False for name in (
        'ShouldRunDiagnosticsMiniBuddy', 'ShouldRunHSA2MiniBuddy', 'ShouldRunKeychainSyncMiniBuddy',
        'ShouldRunMesaMiniBuddy', 'ShouldRunPaymentMiniBuddy', 'ShouldRunStandardMiniBuddy', 'SilentICDPUpgrade')})
    merge_pref(root, 'mobile', 'com.apple.managedconfiguration.notbackedup',
               dict(LockdownActivationIndicatesCloudConfigurationAvailable=False))
    merge_pref(root, 'mobile', 'com.apple.springboard', dict(
        BKNoWatchdogs=True, FBLaunchWatchdogExceptions={'com.apple.purplebuddy': 100.0},
        MCForceShowCloudConfigurationUI=False,
        SBDisableAutoDim=True, SBDisableIdleSleep=True, SBDontDimOrLockOnAC=True))
    merge_pref(root, 'mobile', 'com.apple.migration', dict(
        LastSystemVersion=BUILD, DMUserDataDisposition=dict(SyntheticDidUpgrade=False, buildVersion=BUILD)))


def watchdog_policy(root):
    launchd = root / 'db/com.apple.xpc.launchd'
    launchd.mkdir(parents=True, exist_ok=True)
    disabled = plistlib.dumps({label: True for label in LAUNCHD_DISABLED}, fmt=plistlib.FMT_XML)
    for name in ('disabled.plist', 'disabled.501.plist'):
        path = launchd / name
        path.write_bytes(disabled)
        path.chmod(0o644)
        os.lchown(path, 0, 0)
    marker = launchd / 'disabled.migrated'
    marker.write_bytes(b'')
    marker.chmod(0o644)
    os.lchown(marker, 0, 0)
    os.chown(launchd, 0, 0)
    os.chmod(launchd, 0o755)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--unixnu', type=Path, required=True, help='UniXNU checkout')
    parser.add_argument('--gib', type=int, default=1, help='Data container size in GiB (1 keeps all writes in RAM)')
    parser.add_argument('--output', type=Path, required=True, help='packed Data seed (.dbr)')
    parser.add_argument('--skip-setup', action='store_true', help='mark Setup (Hello) as done in the preferences')
    args = parser.parse_args()

    if os.geteuid() != 0:
        raise SystemExit('run as root: the ownership copy and APFS attach need it')
    unixnu = args.unixnu.resolve()
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        raise SystemExit(f'refuse to overwrite an existing seed: {output}')
    candidates = sorted((unixnu / 'out/ipsw').glob('*/*.dmg'), key=lambda path: path.stat().st_size)
    if not candidates:
        raise SystemExit('no extracted IPSW disk image; run "unixnu ipsw fetch OS" first')
    os_image = candidates[-1]
    print(f'os image: {os_image} ({os_image.stat().st_size} bytes)', flush=True)

    with tempfile.TemporaryDirectory(prefix='mojito-data-', dir=str(output.parent)) as td:
        work = Path(td)
        os_mount = work / 'os-mount'
        seed_mount = work / 'seed-mount'
        # hdiutil appends .cdr when the requested path has no .cdr suffix; name it
        # so from the start, then attach exactly this file.
        raw = work / 'seed.cdr'
        attached_seed = False
        try:
            attach(os_image, os_mount, owners='on', readonly=True)
            try:
                source = os_mount / 'private/var'
                if not (os_mount / 'sbin/launchd').is_file() or not source.is_dir():
                    raise SystemExit('not an IPSW OS volume')
                subprocess.run(['hdiutil', 'create', '-size', f'{args.gib}g', '-layout', 'NONE', '-fs', 'APFS',
                                '-volname', 'Data', '-type', 'UDTO', str(raw)], check=True)
                attach(raw, seed_mount, owners='on')
                attached_seed = True
                counts = copy_var(source, seed_mount)
                print('copied: ' + json.dumps(counts), flush=True)
                for name, mode, uid, gid in RUNTIME_DIRS:
                    path = seed_mount / name
                    path.mkdir(parents=True, exist_ok=True)
                    os.chmod(path, mode)
                    os.lchown(path, uid, gid)
                for home in ('root', 'mobile'):
                    for name in ('backboardd', '.GlobalPreferences'):
                        merge_pref(seed_mount, home, name, PREF_VALUES)
                if args.skip_setup:
                    skip_setup_prefs(seed_mount)
                watchdog_policy(seed_mount)
                policy = seed_mount / 'db/com.apple.xpc.launchd/disabled.plist'
                info = policy.lstat()
                assert info.st_uid == 0 and info.st_gid == 0 and (info.st_mode & 0o777) == 0o644, \
                    f'disabled.plist ownership/mode wrong: {info.st_uid}:{info.st_gid} {oct(info.st_mode)}'
            finally:
                if attached_seed:
                    detach(seed_mount)
                    attached_seed = False
                detach(os_mount)
            sys.path.insert(0, str(unixnu / 'drivers/DarwinBoot/Test'))
            import packed_ramdisk  # noqa: E402
            metadata = packed_ramdisk.pack(raw, output)
        finally:
            if attached_seed:
                detach(seed_mount)

    logical, extents = packed_ramdisk.regions(output.read_bytes())
    identities = set()
    for _, data in extents:
        for at in range(0, len(data), 4096):
            block = data[at:at + 4096]
            if block[32:36] == b'APSB':
                identities.add(str(uuid.UUID(bytes=bytes(block[240:256]))).upper())
    if len(identities) != 1:
        raise SystemExit(f'Data seed volume UUIDs: {identities}')
    report = dict(seed=str(output), bytes=output.stat().st_size, sha256=sha256_file(output),
                  volume_uuid=identities.pop(), logical_bytes=logical, data_gib=args.gib,
                  os_image=str(os_image), os_image_sha256=sha256_file(os_image),
                  first_install=True, preserve_for_future_builds=True,
                  launchd_disabled=list(LAUNCHD_DISABLED), skip_setup=args.skip_setup)
    output.with_suffix(output.suffix + '.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2), flush=True)


if __name__ == '__main__':
    main()
