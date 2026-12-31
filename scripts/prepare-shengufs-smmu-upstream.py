#!/usr/bin/env python3
"""Adapt the pinned ShengUfs SMMU planner to the Y900 13 (TB522FU) handoff, in place.

Background (Y900 macOS v0.5.7 BOOT.BIN, com.unixnu.driver.NativeUfs, __text at
0xfffffff00b83c000-series kext entry fileoff 0xb1acb0): the macOS driver takes
the apps-SMMU lock, requires SCTLR.M=0 on the UFS bank (planner rejects any
active bank), then builds a 0x2000-byte identity page table, sets
TCR=0x0080351c, MAIR=0x000444ff, SCTLR=0x67, TLBIALLNSNH+sTLBGSYNC, and logs
"NativeUfs: stage-1 active". It never rewrites SMR/S2CR when stream 0x60's
exclusive entry already points at bank 82.

The UniXNU iPadOS UEFI hands off with bank 82 already translating
(SMR[0]=0x80000060, S2CR[0]=0x52, CBAR[82]=0x10000, CBA2R[82]=1, SCTLR[82]=0x67).
The pinned ShengUfs SmmuTakeover.h is the newer SM8750 variant: it has
planUfsSmmu(..., startFromTop) / planUfsSmmuBank(..., movable) and a `move`
plan, but it only resets a leftover bank when `movable` is non-zero (the root
bring-up passes startFromTop=1; adoptAndRead / probe=4 does not). Its geometry
check and NativeUfs.cpp maps are still sized for 0xd0000, which cannot hold
Y900's 128 global pages + 83 context banks (0xd3000).

What this script does, WITHOUT replacing the pinned header (the old
vendor/SmmuTakeover-sm8750.h had an incompatible planUfsSmmu signature and is
no longer installed):
  * SmmuTakeover.h: widen the geometry budget to 0x200000; treat our own
    exclusive active-stage-1 bank as a "movable leftover" so configureUfsSmmu()
    writes SCTLR=0, CBA2R=1, CBAR=0x10000 and re-points S2CR to the same bank,
    leaving SMR untouched (p.move). This works for startFromTop=0 as well.
  * NativeUfs.cpp: widen every 0x15000000 mapPhys window and the two geometry
    guards from 0xd0000 to 0x200000.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import argparse
import pathlib
import sys

GEOM_OLD = "(p.pages + banks) * 4096 > 0xd0000)"
GEOM_NEW = "(p.pages + banks) * 4096 > 0x200000)"

LEFT_OLD = """  const bool leftover = p.reuse && (sctlr || read(0x1000 + 4 * p.bank) != 0x10000 || (read(0x1800 + 4 * p.bank) & ~1U));
  if (leftover && movable) {
    // Stage 1 of an earlier run on a bank that only our stream uses (checked above): reset it.
    p.reuse = false; p.move = true;
  } else if ((sctlr & 1) || leftover) {
    p.error = "reserved context bank not bypass"; return p;
  }
"""

LEFT_NEW = """  const bool cbarOk = read(0x1000 + 4 * p.bank) == 0x10000;
  const bool cba2rOk = (read(0x1800 + 4 * p.bank) & ~1U) == 0;
  const bool leftover = p.reuse && (sctlr || !cbarOk || !cba2rOk);
  // Y900 UEFI handoff: our own exclusive bank arrives already translating (SCTLR=0x67,
  // CBAR=0x10000, CBA2R=1). Treat it like a movable leftover: configureUfsSmmu() writes
  // SCTLR=0, CBA2R=1, CBAR=0x10000 and re-points S2CR; SMR stays in place because p.move.
  // This must also work for adoptAndRead (probe=4), which does not pass startFromTop.
  const bool activeOwn = p.reuse && (sctlr & 1) && cbarOk && cba2rOk;
  if (leftover && (movable || activeOwn)) {
    // Stage 1 of an earlier run on a bank that only our stream uses (checked above): reset it.
    p.reuse = false; p.move = true;
  } else if ((sctlr & 1) || leftover) {
    p.error = "reserved context bank not bypass"; return p;
  }
"""

CPP_PATCHES = [
    ("mapPhys (0x15000000ULL, 0xd0000", "mapPhys (0x15000000ULL, 0x200000"),
    ("(globalPages + numCb) * 0x1000 > 0xd0000", "(globalPages + numCb) * 0x1000 > 0x200000"),
    ("(pages + banks) * 4096 <= 0xd0000", "(pages + banks) * 4096 <= 0x200000"),
]


def patch_header(text: str) -> str:
    if "const bool activeOwn = p.reuse" in text:
        return text  # already patched (rerun on the same tree)
    if GEOM_OLD not in text or LEFT_OLD not in text:
        raise SystemExit("pinned SmmuTakeover.h drifted: expected geometry / leftover anchors not found")
    return text.replace(GEOM_OLD, GEOM_NEW, 1).replace(LEFT_OLD, LEFT_NEW, 1)


def patch_cpp(text: str) -> str:
    for old, new in CPP_PATCHES:
        if old in text:
            text = text.replace(old, new)
    if "mapPhys (0x15000000ULL, 0xd0000" in text or "* 4096 > 0xd0000" in text:
        raise SystemExit("NativeUfs.cpp still contains a 0xd0000 SMMU window after patching")
    return text


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("root", help="build output directory holding the fetched tree")
    args = parser.parse_args()
    root = pathlib.Path(args.root)

    headers = 0
    for path in root.rglob("SmmuTakeover.h"):
        if "ShengUfs" not in str(path):
            continue
        original = path.read_text()
        text = patch_header(original)
        if text != original:
            path.write_text(text)
            print(f"  {path}: pinned SM8750 planner widened (0x200000) + active-bank move handling")
        else:
            print(f"  {path}: already patched")
        headers += 1

    sources = 0
    for path in root.rglob("NativeUfs.cpp"):
        if "ShengUfs" not in str(path):
            continue
        original = path.read_text()
        text = patch_cpp(original)
        if text != original:
            path.write_text(text)
            print(f"  {path}: SMMU map window 0x200000, geometry guards widened")
        else:
            print(f"  {path}: already patched (or no anchors; still verified no 0xd0000 left)")
        sources += 1

    if headers == 0 or sources == 0:
        print("  !! ShengUfs headers or sources not found", file=sys.stderr)
        return 1
    print(f"smmu upstream (in-place): {headers} header(s), {sources} source(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
