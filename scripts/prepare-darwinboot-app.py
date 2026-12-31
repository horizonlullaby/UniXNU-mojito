#!/usr/bin/env python3
"""Patch UniXNU/drivers/DarwinBoot into a standalone UEFI application (DarwinBootApp.efi)
for non-destructive dual-boot testing on Lenovo Legion Y900 13 (TB522FU / mojito).

When invoked as a `type = "efi"` entry from Y900's existing UniXNU.efi menu:
- Does not touch or collide with gUniXNULoaderProtocolGuid
- Supports both EL1 and EL2 firmware (clean EL2->EL1 drop in Entry.S)
- Walks all GOP handles to find a linear framebuffer (BGR/RGB/BitMask), with a
  verified Y900 13 fallback (0xfc800000, 3840x2560, stride 15360) if only BltOnly exists
- Boots \\EFI\\IPADOS\\kernel.macho (+ sidecar kernel.macho.adt) with LoadOptions args
- On any pre-ExitBootServices error, prints status on screen for 5s and returns to menu
"""
from pathlib import Path
import re
import sys


def replace_once(text: str, old: str, new: str, label: str) -> str:
    count = text.count(old)
    if count != 1:
        raise SystemExit(f"prepare-darwinboot-app: expected 1 match for {label}, found {count}")
    return text.replace(old, new, 1)


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} <path-to-drivers/DarwinBoot>")
    root = Path(sys.argv[1])

    # 1. DarwinBoot.dsc: add UefiApplicationEntryPoint, use ConOut DebugLib, drop Validation test
    dsc_path = root / "DarwinBootPkg/DarwinBoot.dsc"
    dsc = dsc_path.read_text(encoding="utf-8")
    dsc = replace_once(
        dsc,
        "  UefiDriverEntryPoint|MdePkg/Library/UefiDriverEntryPoint/UefiDriverEntryPoint.inf\n",
        "  UefiDriverEntryPoint|MdePkg/Library/UefiDriverEntryPoint/UefiDriverEntryPoint.inf\n"
        "  UefiApplicationEntryPoint|MdePkg/Library/UefiApplicationEntryPoint/UefiApplicationEntryPoint.inf\n",
        "DarwinBoot.dsc UefiApplicationEntryPoint",
    )
    dsc = replace_once(
        dsc,
        "  DebugLib|MdePkg/Library/UefiDebugLibStdErr/UefiDebugLibStdErr.inf\n",
        "  DebugLib|MdePkg/Library/UefiDebugLibConOut/UefiDebugLibConOut.inf\n",
        "DarwinBoot.dsc DebugLib",
    )
    dsc = dsc.replace("  Test/Validation.inf\n", "")
    dsc_path.write_text(dsc, encoding="utf-8")

    # 2. DarwinBoot.inf: convert UEFI_DRIVER -> UEFI_APPLICATION
    inf_path = root / "DarwinBootPkg/Driver/DarwinBoot.inf"
    inf = inf_path.read_text(encoding="utf-8")
    inf = replace_once(inf, "  MODULE_TYPE = UEFI_DRIVER\n", "  MODULE_TYPE = UEFI_APPLICATION\n", "MODULE_TYPE")
    inf = replace_once(inf, "  UefiDriverEntryPoint\n", "  UefiApplicationEntryPoint\n", "UefiApplicationEntryPoint")
    inf_path.write_text(inf, encoding="utf-8")

    # 3. BootVideo.h: accept BGR, RGB, and BitMask linear framebuffers
    bv_path = root / "DarwinBootPkg/Driver/BootVideo.h"
    bv = bv_path.read_text(encoding="utf-8")
    bv = replace_once(
        bv,
        "  if (Info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor) { return EFI_UNSUPPORTED; }",
        "  if ((Info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor) &&\n"
        "      (Info->PixelFormat != PixelRedGreenBlueReserved8BitPerColor) &&\n"
        "      (Info->PixelFormat != PixelBitMask)) { return EFI_UNSUPPORTED; }",
        "BootVideo.h PixelFormat",
    )
    bv_path.write_text(bv, encoding="utf-8")

    # 4. Entry.S: paint 2nd CYAN square right after MMU off (proves cache flush + MMU off
    # succeeded and we are branching straight into XNU), plus clean EL2 -> EL1 switch.
    es_path = root / "DarwinBootPkg/Driver/Entry.S"
    es = es_path.read_text(encoding="utf-8")
    es = replace_once(
        es,
        "  tlbi vmalle1\n  dsb sy\n  isb\n  br x1\n",
        "  tlbi vmalle1\n  dsb sy\n  isb\n"
        "  // Paint 24x24 CYAN square (slot 1: x=width-84, y=height-48) with MMU off right before br x1\n"
        "  ldr x4, [x0, #0x28]\n"
        "  cbz x4, 7f\n"
        "  ldr x9, [x0, #0x38]\n"
        "  cbz x9, 7f\n"
        "  ldr x10, [x0, #0x40]\n"
        "  ldr x11, [x0, #0x48]\n"
        "  subs x10, x10, #84\n"
        "  b.lo 7f\n"
        "  subs x11, x11, #48\n"
        "  b.lo 7f\n"
        "  madd x11, x11, x9, x4\n"
        "  add x11, x11, x10, lsl #2\n"
        "  mov w12, #0xFFFF\n"
        "  movk w12, #0xFF00, lsl #16\n"
        "  mov x10, #24\n"
        "8:\n"
        "  mov x13, #96\n"
        "9:\n"
        "  subs x13, x13, #4\n"
        "  str w12, [x11, x13]\n"
        "  b.ne 9b\n"
        "  add x11, x11, x9\n"
        "  subs x10, x10, #1\n"
        "  b.ne 8b\n"
        "  dsb sy\n"
        "7:\n"
        "  mrs x9, CurrentEL\n"
        "  cmp x9, #8\n"
        "  b.ne 4f\n"
        "  mov x9, #(1 << 31)\n"
        "  msr hcr_el2, x9\n"
        "  mov x9, #0x3c5\n"
        "  msr spsr_el2, x9\n"
        "  msr elr_el2, x1\n"
        "  eret\n"
        "4:\n"
        "  br x1\n",
        "Entry.S CYAN + EL2->EL1",
    )
    es_path.write_text(es, encoding="utf-8")

    # 5. DarwinBoot.c: multi-GOP scan (+ Y900 fallback), accept EL1/EL2, standalone app entrypoint
    c_path = root / "DarwinBootPkg/Driver/DarwinBoot.c"
    c = c_path.read_text(encoding="utf-8")

    old_video = (
        "STATIC\nEFI_STATUS\nReadBootVideo (UINT64 Video[6])\n{\n"
        "  EFI_GRAPHICS_OUTPUT_PROTOCOL           *Gop;\n"
        "  EFI_STATUS                            Status;\n\n"
        "  ZeroMem (Video, 6 * sizeof (*Video));\n"
        "  Status = gBS->HandleProtocol (gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop);\n"
        "  if (EFI_ERROR (Status)) {\n"
        "    Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);\n"
        "  }\n"
        "  if (Status == EFI_NOT_FOUND) { return EFI_SUCCESS; }\n"
        "  if (EFI_ERROR (Status)) { return Status; }\n"
        "  return DarwinBootVideoFromGop (Gop, Video);\n"
        "}"
    )
    new_video = (
        "STATIC\nEFI_STATUS\nReadBootVideo (UINT64 Video[6])\n{\n"
        "  EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop;\n"
        "  EFI_STATUS                    Status;\n"
        "  EFI_HANDLE                   *Handles;\n"
        "  UINTN                         Count;\n"
        "  UINTN                         Index;\n\n"
        "  ZeroMem (Video, 6 * sizeof (*Video));\n"
        "  Handles = NULL;\n"
        "  Count   = 0;\n"
        "  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles);\n"
        "  if (!EFI_ERROR (Status)) {\n"
        "    for (Index = 0; Index < Count; Index++) {\n"
        "      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop))) {\n"
        "        continue;\n"
        "      }\n"
        "      if (!EFI_ERROR (DarwinBootVideoFromGop (Gop, Video))) {\n"
        "        Print (L\"DARWINBOOT-APP: GOP[%u/%u] base=0x%lx %lux%lu stride=%lu\\n\",\n"
        "               (UINT32)Index, (UINT32)Count, Video[0], Video[3], Video[4], Video[2]);\n"
        "        FreePool (Handles);\n"
        "        return EFI_SUCCESS;\n"
        "      }\n"
        "    }\n"
        "    FreePool (Handles);\n"
        "  }\n"
        "  // Verified Y900 13 (TB522FU) linear framebuffer fallback when UEFI exposes only BltOnly GOP\n"
        "  Video[0] = 0xfc800000ULL;\n"
        "  Video[1] = 1;\n"
        "  Video[2] = 3840ULL * 4ULL;\n"
        "  Video[3] = 3840ULL;\n"
        "  Video[4] = 2560ULL;\n"
        "  Video[5] = 32ULL;\n"
        "  Print (L\"DARWINBOOT-APP: using Y900 linear FB fallback 0x%lx %lux%lu\\n\", Video[0], Video[3], Video[4]);\n"
        "  return EFI_SUCCESS;\n"
        "}"
    )
    c = replace_once(c, old_video, new_video, "ReadBootVideo")

    # Allow EL1 (4) and EL2 (8)
    c = replace_once(
        c,
        "(DarwinCurrentEl () != 4)",
        "((DarwinCurrentEl () != 4) && (DarwinCurrentEl () != 8))",
        "EL1/EL2 check",
    )

    # Fallback to Y900 13 pre-mapped XNU_RAM2 (0x0a00000000..0x0c00000000, 8 GiB clean contiguous RAM)
    # when UEFI DXE only exposes low conventional RAM (~181 MiB) in GetMemoryMap().
    c = replace_once(
        c,
        "STATIC EFI_HANDLE  mImage;\n",
        "STATIC EFI_HANDLE  mImage;\n"
        "STATIC BOOLEAN     mUsingReservedWindow = FALSE;\n"
        "STATIC VOID DiagDraw (CONST CHAR16 *Text, UINTN Row);\n\n"
        "STATIC VOID Y900Smc4 (UINT64 *X0, UINT64 *X1, UINT64 *X2, UINT64 *X3)\n"
        "{\n"
        "  register UINT64 r0 __asm__ (\"x0\") = *X0;\n"
        "  register UINT64 r1 __asm__ (\"x1\") = *X1;\n"
        "  register UINT64 r2 __asm__ (\"x2\") = *X2;\n"
        "  register UINT64 r3 __asm__ (\"x3\") = *X3;\n"
        "  __asm__ volatile (\n"
        "    \"smc #0\"\n"
        "    : \"+r\" (r0), \"+r\" (r1), \"+r\" (r2), \"+r\" (r3)\n"
        "    :\n"
        "    : \"x4\", \"x5\", \"x6\", \"x7\", \"x8\", \"x9\", \"x10\", \"x11\",\n"
        "      \"x12\", \"x13\", \"x14\", \"x15\", \"x16\", \"x17\", \"cc\", \"memory\"\n"
        "  );\n"
        "  *X0 = r0; *X1 = r1; *X2 = r2; *X3 = r3;\n"
        "}\n\n"
        "STATIC VOID Y900RelaxGunyahWdog (BOOLEAN Draw)\n"
        "{\n"
        "  UINT64 x0, x1, x2, x3;\n"
        "  UINT64 st0, st1;\n"
        "  CHAR16 Line[96];\n"
        "  // 1. Read Gunyah Virtual WDT status (0x86000006)\n"
        "  x0 = 0x86000006ULL; x1 = 0; x2 = 0; x3 = 0;\n"
        "  Y900Smc4 (&x0, &x1, &x2, &x3);\n"
        "  st0 = x1;\n"
        "  // 2. Pet WDT (0x86000007, matches Y900 UniXNU.efi 'DarwinBoot final ping')\n"
        "  x0 = 0x86000007ULL; x1 = 0; x2 = 0; x3 = 0;\n"
        "  Y900Smc4 (&x0, &x1, &x2, &x3);\n"
        "  // 3. Disarm WDT (0x86000005, x1=2) so early XNU boot/panic screen is never cut off\n"
        "  x0 = 0x86000005ULL; x1 = 2ULL; x2 = 0; x3 = 0;\n"
        "  Y900Smc4 (&x0, &x1, &x2, &x3);\n"
        "  // 4. Also extend bark/bite to 60s/120s (0x86000008) + pet again in case disarm is ignored\n"
        "  x0 = 0x86000008ULL; x1 = 60000ULL; x2 = 120000ULL; x3 = 0;\n"
        "  Y900Smc4 (&x0, &x1, &x2, &x3);\n"
        "  x0 = 0x86000007ULL; x1 = 0; x2 = 0; x3 = 0;\n"
        "  Y900Smc4 (&x0, &x1, &x2, &x3);\n"
        "  x0 = 0x86000006ULL; x1 = 0; x2 = 0; x3 = 0;\n"
        "  Y900Smc4 (&x0, &x1, &x2, &x3);\n"
        "  st1 = x1;\n"
        "  if (Draw) {\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"WDOG ST %lx -> %lx\", st0, st1);\n"
        "    DiagDraw (Line, 1);\n"
        "  }\n"
        "}\n\n"
        "STATIC BOOLEAN Y900PageMapped (UINT64 Addr)\n"
        "{\n"
        "  UINT64 Saved, Par;\n"
        "  __asm__ volatile (\"mrs %0, par_el1\" : \"=r\" (Saved));\n"
        "  __asm__ volatile (\"at s1e1r, %1\\n\\tisb\\n\\tmrs %0, par_el1\" : \"=r\" (Par) : \"r\" (Addr & ~4095ULL) : \"memory\");\n"
        "  __asm__ volatile (\"msr par_el1, %0\\n\\tisb\" :: \"r\" (Saved) : \"memory\");\n"
        "  return (Par & 1ULL) == 0ULL;\n"
        "}\n\n"
        "STATIC UINT32 Y900Rd32 (UINT64 Addr)\n"
        "{\n"
        "  UINT32 v;\n"
        "  __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "  v = *(CONST volatile UINT32 *)(UINTN)Addr;\n"
        "  __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "  return v;\n"
        "}\n\n"
        "STATIC VOID Y900ProbeUfsSmmu (VOID)\n"
        "{\n"
        "  CHAR16 Line[112];\n"
        "  // Line 2: UFS HC @ 0x01d84000 (read-only)\n"
        "  if (Y900PageMapped (0x01d84000ULL)) {\n"
        "    UINT32 ver  = Y900Rd32 (0x01d84008ULL);\n"
        "    UINT32 hcs  = Y900Rd32 (0x01d84030ULL);\n"
        "    UINT32 hce  = Y900Rd32 (0x01d84034ULL);\n"
        "    UINT32 utrl = Y900Rd32 (0x01d84050ULL);\n"
        "    UINT32 utrh = Y900Rd32 (0x01d84054ULL);\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"UFS VER=%x HCE=%x HCS=%x UTRL=%x:%x\", ver, hce, hcs, utrh, utrl);\n"
        "  } else {\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"UFS 01D84000 UNMAPPED\");\n"
        "  }\n"
        "  DiagDraw (Line, 2);\n\n"
        "  // Line 3: GCC UFS @ 0x00177000 + PHY @ 0x0019e000 (read-only)\n"
        "  if (Y900PageMapped (0x00177000ULL)) {\n"
        "    UINT32 gdsc = Y900Rd32 (0x00177004ULL);\n"
        "    UINT32 axi  = Y900Rd32 (0x00177018ULL);\n"
        "    UINT32 ahb  = Y900Rd32 (0x00177028ULL);\n"
        "    UINT32 agg  = Y900Rd32 (0x001770f0ULL);\n"
        "    UINT32 phyg = Y900PageMapped (0x0019e000ULL) ? Y900Rd32 (0x0019e000ULL) : 0xdeadbeefU;\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"GCC GDSC=%x AXI=%x AHB=%x AGG=%x PHY=%x\", gdsc, axi, ahb, agg, phyg);\n"
        "  } else {\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"GCC 00177000 UNMAPPED\");\n"
        "  }\n"
        "  DiagDraw (Line, 3);\n\n"
        "  // Line 4: APPS SMMU @ 0x15000000 SID 0x60 (read-only)\n"
        "  if (Y900PageMapped (0x15000000ULL) && Y900PageMapped (0x15001000ULL)) {\n"
        "    UINT32 idr0 = Y900Rd32 (0x15000020ULL);\n"
        "    UINT32 idr1 = Y900Rd32 (0x15000024ULL);\n"
        "    UINT32 cnt  = idr0 & 0xffU;\n"
        "    UINT32 banks = idr1 & 0xffU;\n"
        "    UINT32 pages = 1U << (((idr1 >> 28) & 7U) + 1U);\n"
        "    UINT32 i, slot = 0xffffU, smr = 0, s2cr = 0, cbar = 0, sctlr = 0;\n"
        "    if (cnt > 128U) cnt = 128U;\n"
        "    for (i = 0; i < cnt; i++) {\n"
        "      UINT32 v = Y900Rd32 (0x15000800ULL + 4ULL * i);\n"
        "      UINT32 mask = (v >> 16) & 0x7fffU;\n"
        "      if ((v & 0x80000000U) && (((v ^ 0x60U) & 0xffffU & ~mask) == 0U)) {\n"
        "        slot = i; smr = v; s2cr = Y900Rd32 (0x15000c00ULL + 4ULL * i);\n"
        "        break;\n"
        "      }\n"
        "    }\n"
        "    if (slot != 0xffffU) {\n"
        "      UINT32 bank = s2cr & 0xffU;\n"
        "      if (bank < banks && Y900PageMapped (0x15000000ULL + ((UINT64)(pages + bank) << 12))) {\n"
        "        cbar  = Y900Rd32 (0x15001000ULL + 4ULL * bank);\n"
        "        sctlr = Y900Rd32 (0x15000000ULL + ((UINT64)(pages + bank) << 12));\n"
        "      }\n"
        "      UnicodeSPrint (Line, sizeof (Line), L\"SMMU S=%u SMR=%x S2CR=%x CB=%x SCTLR=%x\", slot, smr, s2cr, cbar, sctlr);\n"
        "    } else {\n"
        "      UnicodeSPrint (Line, sizeof (Line), L\"SMMU SID60 NOT FOUND CNT=%u B=%u P=%u\", cnt, banks, pages);\n"
        "    }\n"
        "  } else {\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"SMMU 15000000 UNMAPPED\");\n"
        "  }\n"
        "  DiagDraw (Line, 4);\n"
        "  gBS->Stall (4000000);\n"
        "}\n",
        "mUsingReservedWindow global",
    )
    old_alloc_fail = (
        "  if (EFI_ERROR (Status)) {\n"
        "    CHAR16 Line[96];\n"
        "    UINTN  Row = 1;\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"NO WINDOW %lx BIG RUN %lx @ %lx\", WindowSize, BestBytes, BestStart);\n"
        "    DiagDraw (Line, 0);"
    )
    new_alloc_fail = (
        "  if (EFI_ERROR (Status) && (WindowSize <= 0x1e0000000ULL)) {\n"
        "    // Y900 13 (boot-compat.img) maps XNU_RAM2 0x08c0000000..0x0c00000000 as WB cacheable\n"
        "    // reserved RAM outside DXE EfiConventionalMemory. Place the window at 0x0a00000000.\n"
        "    Candidate = ALIGN_VALUE (0x0a00000000ULL, BLOCK_SIZE) + (Kernel->Base & (BLOCK_SIZE - 1));\n"
        "    if (Candidate + WindowSize <= 0x0c00000000ULL) {\n"
        "      CHAR16 Line[96];\n"
        "      *Address = Candidate;\n"
        "      mUsingReservedWindow = TRUE;\n"
        "      Status = EFI_SUCCESS;\n"
        "      UnicodeSPrint (Line, sizeof (Line), L\"Y900 XNU_RAM2 @ %lx SIZE %lx\", Candidate, WindowSize);\n"
        "      DiagDraw (Line, 0);\n"
        "      Y900RelaxGunyahWdog (TRUE);\n"
        "      Y900ProbeUfsSmmu ();\n"
        "    }\n"
        "  }\n"
        "  if (EFI_ERROR (Status)) {\n"
        "    CHAR16 Line[96];\n"
        "    UINTN  Row = 1;\n"
        "    UnicodeSPrint (Line, sizeof (Line), L\"NO WINDOW %lx BIG RUN %lx @ %lx\", WindowSize, BestBytes, BestStart);\n"
        "    DiagDraw (Line, 0);"
    )
    c = replace_once(c, old_alloc_fail, new_alloc_fail, "AllocateWindow XNU_RAM2 fallback")
    c, n_free = re.subn(
        r"if \(Address != 0\) \{ gBS->FreePages \(Address, EFI_SIZE_TO_PAGES \(([^)]+)\)\); \}",
        r"if ((Address != 0) && !mUsingReservedWindow) { gBS->FreePages (Address, EFI_SIZE_TO_PAGES (\1)); }",
        c,
        count=1,
    )
    if n_free != 1:
        raise SystemExit(f"prepare-darwinboot-app: expected 1 FreePages guard match, found {n_free}")

    # Also relax Gunyah virtual watchdog right after ExitBootServices (pure SMC, no gBS)
    # and flush only SIZE_256MB before entering XNU.
    c, n_enter = re.subn(
        r"DarwinEnter \(ArgsAddress, Address \+ Kernel\.Entry - Kernel\.Base, Address, WindowSize, Video\[0\], Video\[2\] \* Video\[4\]\);",
        "Y900RelaxGunyahWdog (FALSE);\n        DarwinEnter (ArgsAddress, Address + Kernel.Entry - Kernel.Base, Address, SIZE_256MB, Video[0], Video[2] * Video[4]);",
        c,
        count=1,
    )
    if n_enter != 1:
        raise SystemExit(f"prepare-darwinboot-app: expected 1 DarwinEnter WindowSize match, found {n_enter}")

    # Replace DarwinBootEntry with standalone UEFI_APPLICATION entrypoint
    entry_pat = re.compile(
        r"EFI_STATUS\s+EFIAPI\s+DarwinBootEntry\s*\(EFI_HANDLE ImageHandle,\s*EFI_SYSTEM_TABLE \*SystemTable\)\s*\{.*?\}\s*$",
        re.DOTALL,
    )
    new_entry = (
        "EFI_STATUS\n"
        "EFIAPI\n"
        "DarwinBootEntry (EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)\n"
        "{\n"
        "  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;\n"
        "  UNIXNU_LOADER_BOOT_REQUEST  Request;\n"
        "  EFI_STATUS                  Status;\n"
        "  CONST CHAR16               *DefaultArgs =\n"
        "    L\"-v serial=0 debug=0x14e cpus=1 kt_fixed_zones=240 sheng-pmgr=2 -no_corpses \"\n"
        "    L\"offline-legacy-gop=1 native-ufs-probe=4 disable-watchdogd=1 log=1\";\n\n"
        "  (VOID)SystemTable;\n"
        "  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);\n"
        "  if (EFI_ERROR (Status)) {\n"
        "    Print (L\"DARWINBOOT-APP: LoadedImage failed: %r\\n\", Status);\n"
        "    gBS->Stall (5000000);\n"
        "    return Status;\n"
        "  }\n"
        "  mImage = ImageHandle;\n"
        "  Print (L\"DARWINBOOT-APP: Y900 13 iPadOS 17.7.11 M2 starting at EL%u\\n\",\n"
        "         (UINT32)(DarwinCurrentEl () >> 2));\n"
        "  ZeroMem (&Request, sizeof (Request));\n"
        "  Request.Volume     = Loaded->DeviceHandle;\n"
        "  Request.KernelPath = L\"\\\\EFI\\\\IPADOS\\\\kernel.macho\";\n"
        "  {\n"
        "    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;\n"
        "    EFI_FILE_PROTOCOL                *RootFs;\n"
        "    Fs = NULL;\n"
        "    Status = gBS->HandleProtocol (Request.Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);\n"
        "    if (!EFI_ERROR (Status) && (Fs != NULL)) {\n"
        "      RootFs = NULL;\n"
        "      Status = Fs->OpenVolume (Fs, &RootFs);\n"
        "      if (!EFI_ERROR (Status) && (RootFs != NULL)) {\n"
        "        Status = ReadFile (RootFs, L\"\\\\EFI\\\\IPADOS\\\\scratch-data.img\",\n"
        "                           (UINTN)(512ULL * 1024 * 1024), &Request.Ramdisk, &Request.RamdiskSize);\n"
        "        RootFs->Close (RootFs);\n"
        "        if (Status == EFI_NOT_FOUND) {\n"
        "          Request.Ramdisk = NULL;\n"
        "          Request.RamdiskSize = 0;\n"
        "          Status = EFI_SUCCESS;\n"
        "        } else if (EFI_ERROR (Status)) {\n"
        "          Print (L\"DARWINBOOT-APP: scratch-data.img rejected: %r\\n\", Status);\n"
        "          gBS->Stall (5000000);\n"
        "          return Status;\n"
        "        } else {\n"
        "          Print (L\"DARWINBOOT-APP: ramdisk=%lu bytes\\n\", (UINT64)Request.RamdiskSize);\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "  }\n"
        "  if ((Loaded->LoadOptions != NULL) && (Loaded->LoadOptionsSize >= sizeof (CHAR16)) &&\n"
        "      (((CONST CHAR16 *)Loaded->LoadOptions)[0] != L'\\0')) {\n"
        "    Request.BootArgs = (CONST CHAR16 *)Loaded->LoadOptions;\n"
        "  } else {\n"
        "    Request.BootArgs = DefaultArgs;\n"
        "  }\n"
        "  Print (L\"DARWINBOOT-APP: kernel=%s\\n\", Request.KernelPath);\n"
        "  Print (L\"DARWINBOOT-APP: args=%s\\n\", Request.BootArgs);\n"
        "  Status = Boot (&mLoader, &Request);\n"
        "  Print (L\"DARWINBOOT-APP: Boot() returned %r; returning to menu in 5s...\\n\", Status);\n"
        "  gBS->Stall (5000000);\n"
        "  return Status;\n"
        "}\n"
    )
    if not entry_pat.search(c):
        raise SystemExit("prepare-darwinboot-app: DarwinBootEntry not found")
    c = entry_pat.sub(lambda _: new_entry, c, count=1)
    # Remove unused Unload warning if compiler treats warnings as errors
    c = c.replace("STATIC\nEFI_STATUS\nEFIAPI\nUnload (EFI_HANDLE ImageHandle)\n{\n  return gBS->UninstallMultipleProtocolInterfaces (ImageHandle, &gUniXNULoaderProtocolGuid, &mLoader, NULL);\n}\n", "")
    c_path.write_text(c, encoding="utf-8")
    print("prepare-darwinboot-app: patched DarwinBoot into standalone UEFI_APPLICATION successfully")


if __name__ == "__main__":
    main()
