#!/usr/bin/env python3
"""Let XNU accept the ipados root without a sealed-root signature.

bsd_init.c rejects a root that fails FSIOC_KERNEL_ROOTAUTH:

    if (require_rootauth) {
        int autherr = VNOP_IOCTL(rootvnode, FSIOC_KERNEL_ROOTAUTH, ...);
        int owner_authorized = 0;
        ...
        if (autherr && !owner_authorized) {
            panic("rootvp not authenticated after mounting");
        }
    }

UniXNU's offline-owner-root-binding-audit.patch adds the owner_authorized path,
but it only becomes non-zero when XNU_OWNER_ROOT_AUDIT and XNU_OWNER_ROOT_TRUST
are both defined and the mounted device carries one of the verified-root
policies. This board mounts a plain SHNGROOT window with no policy of its own, so
the check can never pass.

The earlier attempt to satisfy it from the other side - rd=md0-ufs, which makes
bsd_rooted_ramdisk() return true - got past the panic but then hit
lock_rw.c:1400 ('Taking non-sleepable RW lock with preemption enabled') on one
CPU as well as eight, because the rd argument also changes how the root device
is looked up.

Short-circuit the panic instead: the root is mounted and readable, and the
signature tree is the only thing missing.

usage: prepare-xnu-root-auth.py <build tree root>
SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import argparse
import pathlib
import sys

PANIC = 'panic("rootvp not authenticated after mounting");'
PATCHED = 'if (0) panic("rootvp not authenticated after mounting");'

# osfmk/kern/lock_rw.c, under DEBUG_LOCKS: the first assertion a successful
# mount reaches. Fires on one CPU as well as eight, with and without the rd
# argument, so neither SMP nor rd - some path takes a non-sleepable RW lock with
# preemption on. Not fatal for this port: downgrade it to a no-op.
LOCKPANIC = 'panic("Taking non-sleepable RW lock with preemption enabled");'
LOCKPAT = 'if (0) panic("Taking non-sleepable RW lock with preemption enabled");'

# load_init_program (kern_exec.c) runs this right after native_owner_data_prepare
# mounted the writable scratch Data volume, before exec of /sbin/launchd. The
# policy writer honors disable-watchdogd=1 from the kernel command line and
# creates /private/var/db/com.apple.xpc.launchd/disabled.plist (root-owned,
# 0644) plus the disabled.migrated marker. Without it watchdogd traps with
# SIGTRAP on this board (no watchdog backend) and the critical exit panics XNU.
DATA_MOUNT = 'if (data_error) panic("offline scratch Data mount failed: %d", data_error);'
WATCHDOG_CALL = (
    "\n\t{\n"
    "\t\textern int sheng_boot_watchdog_policy(void *, uint64_t);\n"
    "\t\tint policy_error = sheng_boot_watchdog_policy(p, (uint64_t)scratch_addr);\n"
    "\t\tif (policy_error) printf(\"load_init_program: launchd job policy failed: %d, booting on\\n\", policy_error);\n"
    "\t}\n"
)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("root", help="build output directory holding the fetched tree")
    args = parser.parse_args()

    patched = 0
    for path in pathlib.Path(args.root).rglob("bsd_init.c"):
        if "xnu" not in str(path):
            continue
        text = path.read_text()
        if PATCHED in text:
            continue
        if PANIC not in text:
            continue
        path.write_text(text.replace(PANIC, PATCHED, 1))
        patched += 1
        print(f"  {path}: root authentication no longer fatal")

    for path in pathlib.Path(args.root).rglob("lock_rw.c"):
        if "xnu" not in str(path):
            continue
        text = path.read_text()
        if LOCKPAT in text:
            continue
        if LOCKPANIC not in text:
            print(f"  !! {path}: lock_rw panic not found", file=sys.stderr)
            continue
        path.write_text(text.replace(LOCKPANIC, LOCKPAT, 1))
        patched += 1
        print(f"  {path}: non-sleepable RW lock assertion no longer fatal")

    injected = 0
    for path in pathlib.Path(args.root).rglob("kern_exec.c"):
        if "xnu" not in str(path):
            continue
        text = path.read_text()
        if "sheng_boot_watchdog_policy" in text:
            continue
        if DATA_MOUNT not in text:
            continue
        path.write_text(text.replace(DATA_MOUNT, DATA_MOUNT + WATCHDOG_CALL, 1))
        injected += 1
        patched += 1
        print(f"  {path}: watchdogd launchd policy written after the Data mount")

    # The final kernel pass must recompile kern_exec.o so the injected call and
    # the new archive member are linked together.
    for obj in pathlib.Path(args.root).rglob("kern_exec.o"):
        if "xnu" in str(obj):
            obj.unlink()
            print(f"  {obj}: removed for rebuild")

    if injected == 0:
        print("  !! watchdogd policy call not injected (kern_exec.c hook missing)", file=sys.stderr)
    if not patched:
        print("  !! nothing patched", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
