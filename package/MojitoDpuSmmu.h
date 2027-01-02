#pragma once
// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 APPS_SMMU (0x15000000) SID 0x800 Context Bank Stage-1 4 KiB LPAE
// engine for Lenovo Legion Y900 13 (TB522FU / mojito, Native 4K 3840x2560).
//
// Adapted from UNIXNU_elden EldenDpuSmmu.h with:
//   - 4 x 64 MiB IOVA surface windows (16,384 pages / 32 L3 tables per slot,
//     131 total LPAE pages = 536 KiB) to accommodate 3840x2560 BGRA (39.32 MiB
//     to 41.94 MiB with stride alignment) with 16 KiB guard tail.
//   - Read-only auto-discovery of SMR/S2CR group and context bank covering
//     display SID 0x800 (Global Space 0/1 mapped strictly kIOMapReadOnly).
//   - Dynamic 1 GiB identity mapping covering UEFI boot splash physical address
//     (0x80000000..0xFFFFFFFF + optional high splash GiB).
//   - Automatic in-place rollback to saved found registers (M=0) on any
//     mismatch, TLB sync timeout, or 50 ms watch FSR fault.

#include <stdint.h>
#include <stddef.h>

#ifndef MOJITO_DPU_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/OSBase.h>
#endif

namespace mojito_dpu_smmu {

static constexpr uint64_t kSmmuPhys          = 0x15000000ull;
static constexpr uint32_t kSmmuGlobalBytes   = 0x00002000u;
static constexpr uint32_t kSmmuMaxBytes      = 0x00100000u;
static constexpr uint32_t kDisplaySid        = 0x0800u;

// Global Space 0 / 1 read-only offsets (NEVER written)
static constexpr uint32_t kRegIdr0           = 0x0020u;
static constexpr uint32_t kRegIdr1           = 0x0024u;
static constexpr uint32_t kRegIdr2           = 0x0028u;
static constexpr uint32_t kRegSmrBase        = 0x0800u;
static constexpr uint32_t kRegS2crBase       = 0x0C00u;
static constexpr uint32_t kRegCbarBase       = 0x1000u;
static constexpr uint32_t kRegCba2rBase      = 0x1800u;

static constexpr uint32_t kIdr0S1ts          = 1u << 30;
static constexpr uint32_t kIdr2Ptfs4k        = 1u << 12;
static constexpr uint32_t kPaBits[6]         = {32u, 36u, 40u, 42u, 44u, 48u};

// Context Bank page offsets (whitelisted for discovered display bank only)
static constexpr uint32_t kCbSctlr           = 0x000u;
static constexpr uint32_t kCbResume          = 0x008u;
static constexpr uint32_t kCbTcr2            = 0x010u;
static constexpr uint32_t kCbTtbr0Lo         = 0x020u;
static constexpr uint32_t kCbTtbr0Hi         = 0x024u;
static constexpr uint32_t kCbTcr             = 0x030u;
static constexpr uint32_t kCbMair0           = 0x038u;
static constexpr uint32_t kCbMair1           = 0x03Cu;
static constexpr uint32_t kCbFsr             = 0x058u;
static constexpr uint32_t kCbFarLo           = 0x060u;
static constexpr uint32_t kCbFarHi           = 0x064u;
static constexpr uint32_t kCbFsynr0          = 0x068u;
static constexpr uint32_t kCbTlbiAll         = 0x618u;
static constexpr uint32_t kCbTlbival         = 0x620u;
static constexpr uint32_t kCbTlbSync         = 0x7F0u;
static constexpr uint32_t kCbTlbStatus       = 0x7F4u;

static constexpr uint32_t kSctlrM            = 1u << 0;
static constexpr uint32_t kSctlrCfre         = 1u << 5;
static constexpr uint32_t kSctlrCfie         = 1u << 6;
static constexpr uint32_t kSctlrCfcfg        = 1u << 7; // MUST stay 0 (terminate, never stall)
static constexpr uint32_t kFsrFaults         = 0xC00001FEu;
static constexpr uint32_t kFsrSs             = 1u << 30;
static constexpr uint32_t kT0sz              = 32u;
static constexpr uint32_t kTcrS1             = kT0sz | (1u << 23); // 4K, NC walks, EPD1=1
static constexpr uint32_t kMair0Nc           = 0x44u;              // Attr0 = Normal NC

// 131-page 4 KiB LPAE table layout for 4 x 64 MiB Native 4K surface windows:
//   Page  0       : L1 (L1[0]->L2, L1[2..3]=1 GiB RW identity 0x80000000..0xFFFFFFFF)
//   Page  1       : L2 (L2[128..255]->L3 pages 2..129, L2[256]->aux page 130)
//   Pages 2..129  : 4 x 32 L3 tables = 4 x 64 MiB windows (0x10000000..0x1FFFFFFF)
//   Page  130     : 1 auxiliary L3 page (total = 131 pages = 536,576 B)
static constexpr uint32_t kWindowBase        = 0x10000000u;
static constexpr uint32_t kSlotBytes         = 64u << 20;          // 64 MiB per window
static constexpr uint32_t kSlots             = 4u;
static constexpr uint32_t kSlotPages         = kSlotBytes / 4096u; // 16384 PTEs
static constexpr uint32_t kL3PerSlot         = kSlotBytes >> 21;   // 32 L3 pages/slot
static constexpr uint32_t kGuardPages        = 4u;                 // 16 KiB zero guard
static constexpr uint32_t kGuardBytes        = kGuardPages * 4096u;
static constexpr uint32_t kMaxSurfacePages   = kSlotPages - kGuardPages; // 16380 pages (~67 MiB)
static constexpr uint32_t kL1Page            = 0u;
static constexpr uint32_t kL2Page            = 1u;
static constexpr uint32_t kL3FirstPage       = 2u;
static constexpr uint32_t kAuxL3Page         = kL3FirstPage + kSlots * kL3PerSlot; // 130
static constexpr uint32_t kTablePages        = kAuxL3Page + 1u;                    // 131
static constexpr uint64_t kTableBytes        = static_cast<uint64_t>(kTablePages) * 4096ull;
static constexpr uint64_t kIdentityBase      = 0x80000000ull;

// Y900 13 (16 GiB LPDDR5X) physical DRAM sanity bounds
static constexpr uint64_t kDramBase          = 0x80000000ull;
static constexpr uint64_t kDramEnd           = 0x1000000000ull;

// VMSAv8-64 Stage-1 descriptors
static constexpr uint64_t kOutMask           = 0x0000FFFFFFFFF000ull;
static constexpr uint64_t kDescTable         = 3ull;
static constexpr uint64_t kDescBlock         = 1ull;
static constexpr uint64_t kDescPage          = 3ull;
static constexpr uint64_t kDescAf            = 1ull << 10;
static constexpr uint64_t kDescPxn           = 1ull << 53;
static constexpr uint64_t kDescXn            = 1ull << 54;

static_assert(kTablePages == 131u, "LPAE table must be exactly 131 pages");
static_assert((kWindowBase >> 30) == 0u && (((kWindowBase + kSlots * kSlotBytes) - 1u) >> 30) == 0u,
              "IOVA windows must stay inside L1[0]");

static inline uint32_t slotIova(uint32_t slot) {
    return kWindowBase + kSlotBytes * slot;
}

static inline uint32_t tcr2S1(uint32_t pasize) {
    return (pasize & 7u) | (7u << 15); // SEP=7 mandatory on SM8750
}

static inline uint64_t s1LeafAttrs(bool writable) {
    return kDescAf | (2ull << 8) | (writable ? (1ull << 6) : (3ull << 6)) | kDescXn | kDescPxn;
}

static inline uint64_t s1BlockDesc(uint64_t pa, bool writable) {
    return (pa & kOutMask) | s1LeafAttrs(writable) | kDescBlock;
}

static inline uint64_t s1PageDesc(uint64_t pa, bool writable) {
    return (pa & kOutMask) | s1LeafAttrs(writable) | kDescPage;
}

static inline uint64_t s1TableDesc(uint64_t pa) {
    return (pa & kOutMask) | kDescTable;
}

static inline bool idrGeometryValid(uint32_t idr0, uint32_t idr1, uint32_t idr2,
                                    uint32_t *numSmrgOut, uint32_t *pagesOut,
                                    uint32_t *banksOut, uint32_t *oasOut) {
    uint32_t numSmrg = idr0 & 0xFFu;
    const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t banks = idr1 & 0xFFu;
    const uint32_t oas   = (idr2 >> 4) & 0xFu;
    // SM8750P APPS_SMMU (0x15000000): IDR0=0x4c017e84 reports 132 SMR groups
    // (qcom_smmu_cfg_probe clamps scan to 128), and Y900 IDR1=0x80000053 sets
    // bit 31 while keeping 4 KiB bank stride (pages=2, banks=83, verified by
    // UFS bank 82 takeover at (2+82)*4096).
    const bool ok = ((idr0 & kIdr0S1ts) != 0u) &&
                    (pages > 0u) && (pages <= 128u) &&
                    (banks > 0u) && (banks <= 128u) && (numSmrg > 0u) &&
                    (static_cast<uint64_t>(pages + banks) * 4096ull <= kSmmuMaxBytes) &&
                    ((idr2 & kIdr2Ptfs4k) != 0u) && (oas >= 1u);
    if (numSmrg > 128u) numSmrg = 128u;
    if (numSmrgOut) *numSmrgOut = numSmrg;
    if (pagesOut)   *pagesOut   = pages;
    if (banksOut)   *banksOut   = banks;
    if (oasOut)     *oasOut     = oas;
    return ok;
}

static inline bool smrCoversSid(uint32_t smr, uint32_t sid) {
    if ((smr & (1u << 31)) == 0u) return false;
    const uint32_t id = smr & 0x7FFFu;
    const uint32_t mask = (smr >> 16) & 0x7FFFu;
    return (sid & ~mask) == (id & ~mask);
}

static inline bool bankWriteOffsetAllowed(uint32_t off) {
    switch (off) {
        case kCbSctlr:
        case kCbResume:
        case kCbTcr2:
        case kCbTtbr0Lo:
        case kCbTtbr0Hi:
        case kCbTcr:
        case kCbMair0:
        case kCbFsr:
        case kCbTlbiAll:
        case kCbTlbival:
        case kCbTlbSync:
            return true;
        default:
            return false;
    }
}

static inline uint32_t smmuRd32(uintptr_t addr) {
    uint32_t val = 0u;
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
#else
    val = *reinterpret_cast<const volatile uint32_t *>(addr);
#endif
    return val;
}

static inline void smmuWr32NoWzr(uintptr_t addr, uint32_t val) {
#if defined(__aarch64__) || defined(__arm64__)
    uint32_t reg = val;
    __asm__ volatile("" : "+r"(reg));
    __asm__ volatile("str %w0, [%1]" : : "r"(reg), "r"(addr) : "memory");
#else
    *reinterpret_cast<volatile uint32_t *>(addr) = val;
#endif
}

static inline void smmuWr64NoXzr(uintptr_t addr, uint64_t val) {
#if defined(__aarch64__) || defined(__arm64__)
    uint64_t reg = val;
    __asm__ volatile("" : "+r"(reg));
    __asm__ volatile("str %x0, [%1]" : : "r"(reg), "r"(addr) : "memory");
#else
    *reinterpret_cast<volatile uint64_t *>(addr) = val;
#endif
}

static inline void dsbSy() {
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void cleanCacheRange(const void *ptr, size_t bytes) {
    if (!ptr || bytes == 0u) return;
#if defined(__aarch64__) || defined(__arm64__)
    uint64_t ctr = 0ull;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 15u);
    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + bytes;
    for (uintptr_t a = start; a < end; a += line) {
        __asm__ volatile("dc cvac, %0" : : "r"(a) : "memory");
    }
    dsbSy();
#else
    (void)ptr;
    (void)bytes;
#endif
}

struct BankRegs {
    uint32_t sctlr;
    uint32_t tcr2;
    uint32_t ttbr0lo;
    uint32_t ttbr0hi;
    uint32_t tcr;
    uint32_t mair0;
    uint32_t mair1;
};

struct SmmuState {
    bool      ready;
    bool      enabled;
    uint32_t  pages;
    uint32_t  banks;
    uint32_t  groupIndex;
    uint32_t  bankIndex;
    uint32_t  bankOffset;
    uint32_t  pasize;
    uint16_t  asid;
    uint64_t  paLimit;
    BankRegs  found;

#ifndef MOJITO_DPU_HOST_TEST
    IOMemoryDescriptor       *globalDesc;
    IOMemoryMap              *globalMap;
    IOMemoryDescriptor       *bankDesc;
    IOMemoryMap              *bankMap;
    IOBufferMemoryDescriptor *tableBuf;
    IOBufferMemoryDescriptor *guardBuf;
#endif
    uintptr_t globalVa;
    uintptr_t bankVa;
    uint64_t *tableCpu;
    uint64_t  tablePa;
    uint64_t  guardPa;

    uint64_t  bankStores;
    uint64_t  refusedStores;
};

static inline uint64_t *tablePage(const SmmuState &s, uint32_t pageIdx) {
    return s.tableCpu + static_cast<size_t>(pageIdx) * 512u;
}

static inline uint64_t tablePagePa(const SmmuState &s, uint32_t pageIdx) {
    return s.tablePa + static_cast<uint64_t>(pageIdx) * 4096ull;
}

static inline uint64_t *slotL3(const SmmuState &s, uint32_t slot) {
    return tablePage(s, kL3FirstPage + slot * kL3PerSlot);
}

static inline uint32_t rdGlobalRo(const SmmuState &s, uint32_t off) {
    if (!s.globalVa || (off & 3u) != 0u || off > kSmmuGlobalBytes - 4u) return 0xFFFFFFFFu;
    return smmuRd32(s.globalVa + off);
}

static inline uint32_t rdBank32(const SmmuState &s, uint32_t off) {
    if (!s.bankVa || (off & 3u) != 0u || off > 0xFFCu) return 0xFFFFFFFFu;
    return smmuRd32(s.bankVa + off);
}

static inline void wrBank32Guarded(SmmuState &s, uint32_t off, uint32_t val) {
    if (!s.bankVa || (off & 3u) != 0u || off > 0xFFCu || !bankWriteOffsetAllowed(off)) {
        __atomic_fetch_add(&s.refusedStores, 1ull, __ATOMIC_RELAXED);
        return;
    }
    smmuWr32NoWzr(s.bankVa + off, val);
    __atomic_fetch_add(&s.bankStores, 1ull, __ATOMIC_RELAXED);
}

static inline void wrBank64Guarded(SmmuState &s, uint32_t off, uint64_t val) {
    if (!s.bankVa || (off & 7u) != 0u || off != kCbTlbival) {
        __atomic_fetch_add(&s.refusedStores, 1ull, __ATOMIC_RELAXED);
        return;
    }
    smmuWr64NoXzr(s.bankVa + off, val);
    __atomic_fetch_add(&s.bankStores, 1ull, __ATOMIC_RELAXED);
}

static __attribute__((noinline)) void buildInitialTables(SmmuState &s, uint64_t splashPhys) {
    const size_t totalEntries = static_cast<size_t>(kTablePages) * 512u;
    for (size_t i = 0u; i < totalEntries; ++i) {
        s.tableCpu[i] = 0ull;
    }
    uint64_t *l1 = tablePage(s, kL1Page);
    uint64_t *l2 = tablePage(s, kL2Page);
    l1[0] = s1TableDesc(tablePagePa(s, kL2Page));
    l1[2] = s1BlockDesc(kIdentityBase, true);
    l1[3] = s1BlockDesc(kIdentityBase + 0x40000000ull, true);
    const uint64_t splashGib = splashPhys >> 30;
    if (splashGib >= 4ull && splashGib < 512ull) {
        l1[splashGib] = s1BlockDesc(splashGib << 30, true);
    }
    const uint32_t l2BaseIdx = kWindowBase >> 21; // 128
    for (uint32_t k = 0u; k <= kSlots * kL3PerSlot; ++k) {
        l2[l2BaseIdx + k] = s1TableDesc(tablePagePa(s, kL3FirstPage + k));
    }
    cleanCacheRange(s.tableCpu, static_cast<size_t>(kTableBytes));
}

#ifndef MOJITO_DPU_HOST_TEST

static inline bool waitTlbSync(SmmuState &s, uint32_t maxPolls) {
    wrBank32Guarded(s, kCbTlbSync, 0xFFFFFFFFu);
    dsbSy();
    for (uint32_t i = 0u; i < maxPolls; ++i) {
        if ((rdBank32(s, kCbTlbStatus) & 1u) == 0u) return true;
        IODelay(1);
    }
    return false;
}

static inline bool tlbInvalidateAll(SmmuState &s) {
    wrBank32Guarded(s, kCbTlbiAll, 0xFFFFFFFFu);
    dsbSy();
    return waitTlbSync(s, 100000u);
}

static inline void clearBankFault(SmmuState &s) {
    const uint32_t fsr = rdBank32(s, kCbFsr);
    if ((fsr & kFsrSs) != 0u) {
        wrBank32Guarded(s, kCbResume, 1u);
    }
    if ((fsr & kFsrFaults) != 0u) {
        wrBank32Guarded(s, kCbFsr, fsr & kFsrFaults);
    }
    dsbSy();
}

static inline uint32_t checkBankFault(const SmmuState &s, uint32_t *farLoOut, uint32_t *farHiOut, uint32_t *fsynr0Out) {
    const uint32_t fsr = rdBank32(s, kCbFsr);
    if ((fsr & kFsrFaults) != 0u) {
        if (farLoOut)  *farLoOut  = rdBank32(s, kCbFarLo);
        if (farHiOut)  *farHiOut  = rdBank32(s, kCbFarHi);
        if (fsynr0Out) *fsynr0Out = rdBank32(s, kCbFsynr0);
    }
    return fsr & kFsrFaults;
}

static __attribute__((noinline)) bool restoreBankInPlace(SmmuState &s) {
    if (!s.bankVa) return false;
    wrBank32Guarded(s, kCbSctlr, s.found.sctlr & ~kSctlrM);
    dsbSy();
    clearBankFault(s);
    wrBank32Guarded(s, kCbTtbr0Lo, s.found.ttbr0lo);
    wrBank32Guarded(s, kCbTtbr0Hi, s.found.ttbr0hi);
    wrBank32Guarded(s, kCbTcr2, s.found.tcr2);
    wrBank32Guarded(s, kCbMair0, s.found.mair0);
    wrBank32Guarded(s, kCbTcr, s.found.tcr);
    dsbSy();
    const bool synced = tlbInvalidateAll(s);
    if ((s.found.sctlr & kSctlrM) != 0u) {
        wrBank32Guarded(s, kCbSctlr, s.found.sctlr);
        dsbSy();
    }
    const uint32_t rbSctlr = rdBank32(s, kCbSctlr);
    const uint32_t rbTtbr0 = rdBank32(s, kCbTtbr0Lo);
    const uint32_t rbTcr   = rdBank32(s, kCbTcr);
    s.enabled = false;
    const bool ok = synced &&
                    ((rbSctlr & kSctlrM) == (s.found.sctlr & kSctlrM)) &&
                    (rbTtbr0 == s.found.ttbr0lo) &&
                    (rbTcr == s.found.tcr);
    IOLog("MOJITO_DPU_SMMU restore_bank=%u bank=%u sctlr=0x%08x synced=%u\n",
          ok ? 1u : 0u, s.bankIndex, rbSctlr, synced ? 1u : 0u);
    return ok;
}

static __attribute__((noinline)) bool allocContiguousBuf(IOBufferMemoryDescriptor *&bmd,
                                                         uint64_t bytes,
                                                         uint64_t *paOut) {
    if (!bmd) {
        bmd = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
                static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
                static_cast<IOOptionBits>(kIOMemoryMapperNone),
            bytes, 16384u);
    }
    if (!bmd) return false;
    IOByteCount segLen = 0;
    const addr64_t pa = bmd->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!pa || (pa & 0x3FFFull) != 0ull || segLen < bytes || !bmd->getBytesNoCopy()) {
        return false;
    }
    *paOut = static_cast<uint64_t>(pa);
    return true;
}

static __attribute__((noinline)) void teardown(SmmuState &s) {
    if (s.enabled) {
        (void)restoreBankInPlace(s);
    }
    s.ready = false;
    s.enabled = false;
    s.globalVa = 0;
    s.bankVa = 0;
    s.tableCpu = nullptr;
    s.tablePa = 0;
    s.guardPa = 0;
    if (s.bankMap)    { s.bankMap->release();    s.bankMap = nullptr; }
    if (s.bankDesc)   { s.bankDesc->release();   s.bankDesc = nullptr; }
    if (s.globalMap)  { s.globalMap->release();  s.globalMap = nullptr; }
    if (s.globalDesc) { s.globalDesc->release(); s.globalDesc = nullptr; }
    if (s.guardBuf)   { s.guardBuf->release();   s.guardBuf = nullptr; }
    if (s.tableBuf)   { s.tableBuf->release();   s.tableBuf = nullptr; }
}

// Auto-discover SID 0x800 SMR group -> S2CR bank strictly via RO global space,
// build 131-page LPAE table, enable bank in place, watch 50 ms for 0 FSR faults.
static __attribute__((noinline)) bool initAndEnableDisplayBank(SmmuState &s, uint64_t splashPhys,
                                                               const char **errOut) {
    if (errOut) *errOut = "ok";
    if (s.ready && s.enabled) return true;

    s.globalDesc = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kSmmuPhys), kSmmuGlobalBytes, kIODirectionIn);
    if (s.globalDesc) {
        s.globalMap = s.globalDesc->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapInhibitCache);
    }
    if (!s.globalMap || s.globalMap->getVirtualAddress() == 0 || s.globalMap->getLength() < kSmmuGlobalBytes) {
        if (errOut) *errOut = "gmap";
        teardown(s);
        return false;
    }
    s.globalVa = static_cast<uintptr_t>(s.globalMap->getVirtualAddress());

    const uint32_t idr0  = rdGlobalRo(s, kRegIdr0);
    const uint32_t idr1  = rdGlobalRo(s, kRegIdr1);
    const uint32_t idr2  = rdGlobalRo(s, kRegIdr2);
    uint32_t numSmrg = 0u, pages = 0u, banks = 0u, oas = 0u;
    const bool idrOk = idrGeometryValid(idr0, idr1, idr2, &numSmrg, &pages, &banks, &oas);
    if (!idrOk) {
        IOLog("MOJITO_DPU_SMMU idr_fail idr0=0x%08x idr1=0x%08x idr2=0x%08x\n", idr0, idr1, idr2);
        if (errOut) *errOut = "idr";
        teardown(s);
        return false;
    }

    int32_t foundGrp = -1;
    uint32_t foundSmr = 0u, foundS2cr = 0u;
    for (uint32_t g = 0u; g < numSmrg; ++g) {
        const uint32_t smr = rdGlobalRo(s, kRegSmrBase + 4u * g);
        if (smrCoversSid(smr, kDisplaySid)) {
            foundGrp = static_cast<int32_t>(g);
            foundSmr = smr;
            foundS2cr = rdGlobalRo(s, kRegS2crBase + 4u * g);
            break;
        }
    }
    if (foundGrp < 0) {
        if (errOut) *errOut = "nosid";
        teardown(s);
        return false;
    }
    const uint32_t s2crType = (foundS2cr >> 16) & 3u;
    const uint32_t bankIdx  = foundS2cr & 0xFFu;
    if (s2crType != 0u || bankIdx >= banks) {
        if (errOut) *errOut = "s2cr";
        teardown(s);
        return false;
    }
    const uint32_t cbar = rdGlobalRo(s, kRegCbarBase + 4u * bankIdx);
    const uint32_t cba2 = rdGlobalRo(s, kRegCba2rBase + 4u * bankIdx);
    const uint32_t cbarType = (cbar >> 16) & 3u;
    const uint32_t va64     = cba2 & 1u;
    IOLog("MOJITO_DPU_SMMU grp=%d bank=%u smr=0x%08x s2cr=0x%08x cbar=0x%08x cba2=0x%08x pages=%u banks=%u oas=%u\n",
          foundGrp, bankIdx, foundSmr, foundS2cr, cbar, cba2, pages, banks, oas);
    if (cbarType != 1u || va64 != 1u) {
        if (errOut) *errOut = "cbar";
        teardown(s);
        return false;
    }

    s.pages      = pages;
    s.banks      = banks;
    s.groupIndex = static_cast<uint32_t>(foundGrp);
    s.bankIndex  = bankIdx;
    s.bankOffset = (pages + bankIdx) * 4096u;
    s.pasize     = oas > 5u ? 5u : oas;
    s.paLimit    = (kPaBits[s.pasize] >= 48u) ? (1ull << 48) : (1ull << kPaBits[s.pasize]);

    s.bankDesc = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kSmmuPhys + s.bankOffset), 0x1000u, kIODirectionInOut);
    if (s.bankDesc) {
        s.bankMap = s.bankDesc->map(kIOMapAnywhere | kIOMapInhibitCache);
    }
    if (!s.bankMap || s.bankMap->getVirtualAddress() == 0 || s.bankMap->getLength() < 0x1000u) {
        if (errOut) *errOut = "bmap";
        teardown(s);
        return false;
    }
    s.bankVa = static_cast<uintptr_t>(s.bankMap->getVirtualAddress());

    s.found.sctlr   = rdBank32(s, kCbSctlr);
    s.found.tcr2    = rdBank32(s, kCbTcr2);
    s.found.ttbr0lo = rdBank32(s, kCbTtbr0Lo);
    s.found.ttbr0hi = rdBank32(s, kCbTtbr0Hi);
    s.found.tcr     = rdBank32(s, kCbTcr);
    s.found.mair0   = rdBank32(s, kCbMair0);
    s.found.mair1   = rdBank32(s, kCbMair1);
    s.asid          = static_cast<uint16_t>((s.found.ttbr0hi >> 16) & 0xFFFFu);

    if ((s.found.sctlr & kSctlrM) != 0u) {
        if (errOut) *errOut = "mon";
        teardown(s);
        return false;
    }

    if (!allocContiguousBuf(s.tableBuf, kTableBytes, &s.tablePa) ||
        !allocContiguousBuf(s.guardBuf, kGuardBytes, &s.guardPa) ||
        s.tablePa >= s.paLimit || s.guardPa >= s.paLimit) {
        if (errOut) *errOut = "alloc";
        teardown(s);
        return false;
    }
    s.tableCpu = static_cast<uint64_t *>(s.tableBuf->getBytesNoCopy());
    bzero(s.guardBuf->getBytesNoCopy(), kGuardBytes);
    cleanCacheRange(s.guardBuf->getBytesNoCopy(), kGuardBytes);
    buildInitialTables(s, splashPhys);

    const uint32_t wantTtbrLo = static_cast<uint32_t>(s.tablePa & 0xFFFFFFFFull);
    const uint32_t wantTtbrHi = static_cast<uint32_t>(s.tablePa >> 32) | (s.found.ttbr0hi & 0xFFFF0000u);
    const uint32_t wantTcr2   = tcr2S1(s.pasize);
    const uint32_t wantSctlr  = (s.found.sctlr & ~kSctlrCfcfg) | kSctlrM | kSctlrCfre | kSctlrCfie;

    wrBank32Guarded(s, kCbTtbr0Lo, wantTtbrLo);
    wrBank32Guarded(s, kCbTtbr0Hi, wantTtbrHi);
    wrBank32Guarded(s, kCbTcr2, wantTcr2);
    wrBank32Guarded(s, kCbMair0, kMair0Nc);
    wrBank32Guarded(s, kCbTcr, kTcrS1);
    dsbSy();

    if (rdBank32(s, kCbTtbr0Lo) != wantTtbrLo ||
        rdBank32(s, kCbTtbr0Hi) != wantTtbrHi ||
        rdBank32(s, kCbTcr) != kTcrS1) {
        if (errOut) *errOut = "rb";
        (void)restoreBankInPlace(s);
        teardown(s);
        return false;
    }

    clearBankFault(s);
    if (!tlbInvalidateAll(s)) {
        if (errOut) *errOut = "tlb";
        (void)restoreBankInPlace(s);
        teardown(s);
        return false;
    }

    wrBank32Guarded(s, kCbSctlr, wantSctlr);
    dsbSy();
    const uint32_t rbSctlr = rdBank32(s, kCbSctlr);
    if ((rbSctlr & kSctlrM) == 0u) {
        if (errOut) *errOut = "mrb";
        (void)restoreBankInPlace(s);
        teardown(s);
        return false;
    }

    // Watch 50 ms to verify UEFI splash scans fault-free through L1 identity block.
    uint32_t faultFsr = 0u, farLo = 0u, farHi = 0u, fsynr0 = 0u;
    for (uint32_t elapsedUs = 0u; elapsedUs < 50000u; elapsedUs += 500u) {
        faultFsr = checkBankFault(s, &farLo, &farHi, &fsynr0);
        if (faultFsr != 0u) break;
        IODelay(500);
    }
    if (faultFsr != 0u) {
        IOLog("MOJITO_DPU_SMMU watch_fault fsr=0x%08x far=0x%08x%08x fsynr0=0x%08x\n",
              faultFsr, farHi, farLo, fsynr0);
        if (errOut) *errOut = "wfault";
        (void)restoreBankInPlace(s);
        teardown(s);
        return false;
    }

    s.ready = true;
    s.enabled = true;
    IOLog("MOJITO_DPU_SMMU init=PASS grp=%u bank=%u sctlr=0x%08x table_pa=0x%llx\n",
          s.groupIndex, s.bankIndex, rbSctlr, static_cast<unsigned long long>(s.tablePa));
    return true;
}

static __attribute__((noinline)) bool mapSlotFromDescriptor(SmmuState &s,
                                                            uint32_t slot,
                                                            IOMemoryDescriptor *memory,
                                                            uint64_t frameBytes,
                                                            uint32_t *mappedPagesOut,
                                                            const char **whyOut) {
    if (whyOut) *whyOut = "ok";
    if (!s.ready || !s.enabled || !memory || slot >= kSlots || !s.tableCpu || !frameBytes) {
        if (whyOut) *whyOut = "bad_arg";
        return false;
    }
    const uint64_t needPages64 = (frameBytes + 4095ull) >> 12;
    if (needPages64 == 0ull || needPages64 > kMaxSurfacePages) {
        if (whyOut) *whyOut = "too_big";
        return false;
    }
    const uint32_t needPages = static_cast<uint32_t>(needPages64);
    uint64_t *l2 = tablePage(s, kL2Page);
    uint64_t *l3 = slotL3(s, slot);
    const uint32_t slotL2Base = (kWindowBase >> 21) + slot * kL3PerSlot;

    // Strict BBM: zero L2 entries -> clean+dsb -> TLBIALL before rewriting L3.
    for (uint32_t b = 0u; b < kL3PerSlot; ++b) {
        l2[slotL2Base + b] = 0ull;
    }
    cleanCacheRange(&l2[slotL2Base], static_cast<size_t>(kL3PerSlot) * 8u);
    dsbSy();
    if (!tlbInvalidateAll(s)) {
        if (whyOut) *whyOut = "bbm_tlb";
        return false;
    }

    uint32_t written = 0u;
    for (uint64_t off = 0ull; off < frameBytes; ) {
        IOByteCount seg = 0;
        const addr64_t pa = memory->getPhysicalSegment(static_cast<IOByteCount>(off), &seg, kIOMemoryMapperNone);
        const uint64_t remaining = frameBytes - off;
        if (!pa || !seg) {
            for (uint32_t i = 0u; i < kSlotPages; ++i) l3[i] = 0ull;
            cleanCacheRange(l3, static_cast<size_t>(kSlotPages) * 8u);
            dsbSy();
            if (whyOut) *whyOut = "no_seg";
            return false;
        }
        if ((pa & 0xFFFull) != 0ull || (seg < remaining && (seg & 0xFFFull) != 0ull)) {
            for (uint32_t i = 0u; i < kSlotPages; ++i) l3[i] = 0ull;
            cleanCacheRange(l3, static_cast<size_t>(kSlotPages) * 8u);
            dsbSy();
            if (whyOut) *whyOut = "unaligned";
            return false;
        }
        const uint64_t span = seg < remaining ? static_cast<uint64_t>(seg) : remaining;
        const uint64_t segPages = (span + 4095ull) >> 12;
        if (segPages > static_cast<uint64_t>(needPages - written)) {
            for (uint32_t i = 0u; i < kSlotPages; ++i) l3[i] = 0ull;
            cleanCacheRange(l3, static_cast<size_t>(kSlotPages) * 8u);
            dsbSy();
            if (whyOut) *whyOut = "overflow";
            return false;
        }
        for (uint64_t i = 0ull; i < segPages; ++i) {
            const uint64_t pagePa = static_cast<uint64_t>(pa) + i * 4096ull;
            if (pagePa < kDramBase || pagePa >= kDramEnd || pagePa >= s.paLimit) {
                for (uint32_t k = 0u; k < kSlotPages; ++k) l3[k] = 0ull;
                cleanCacheRange(l3, static_cast<size_t>(kSlotPages) * 8u);
                dsbSy();
                if (whyOut) *whyOut = "pa_range";
                return false;
            }
            l3[written++] = s1PageDesc(pagePa, false);
        }
        off += span;
    }

    for (uint32_t g = 0u; g < kGuardPages; ++g) {
        l3[written + g] = s1PageDesc(s.guardPa + static_cast<uint64_t>(g) * 4096ull, false);
    }
    for (uint32_t z = written + kGuardPages; z < kSlotPages; ++z) {
        l3[z] = 0ull;
    }
    cleanCacheRange(l3, static_cast<size_t>(kSlotPages) * 8u);
    dsbSy();

    // Publish L2 2 MiB block / L3 table descriptors after L3 is clean.
    for (uint32_t b = 0u; b < kL3PerSlot; ++b) {
        const uint32_t firstPage = b * 512u;
        bool promote2M = false;
        uint64_t basePa = 0ull;
        if (firstPage + 512u <= written) {
            basePa = l3[firstPage] & kOutMask;
            if ((basePa & 0x1FFFFFull) == 0ull && basePa >= kDramBase &&
                (basePa + 0x200000ull) <= kDramEnd && (basePa + 0x200000ull) <= s.paLimit) {
                promote2M = true;
                for (uint32_t p = 1u; p < 512u; ++p) {
                    if ((l3[firstPage + p] & kOutMask) != basePa + static_cast<uint64_t>(p) * 4096ull) {
                        promote2M = false;
                        break;
                    }
                }
            }
        }
        l2[slotL2Base + b] = promote2M
            ? s1BlockDesc(basePa, false)
            : s1TableDesc(tablePagePa(s, kL3FirstPage + slot * kL3PerSlot + b));
    }
    cleanCacheRange(&l2[slotL2Base], static_cast<size_t>(kL3PerSlot) * 8u);
    dsbSy();

    if (mappedPagesOut) *mappedPagesOut = written;
    return true;
}

static __attribute__((noinline)) bool unmapSlotAndInvalidate(SmmuState &s, uint32_t slot, uint32_t prevPages) {
    (void)prevPages;
    if (!s.ready || slot >= kSlots || !s.tableCpu) return false;
    uint64_t *l2 = tablePage(s, kL2Page);
    uint64_t *l3 = slotL3(s, slot);
    const uint32_t slotL2Base = (kWindowBase >> 21) + slot * kL3PerSlot;
    for (uint32_t b = 0u; b < kL3PerSlot; ++b) {
        l2[slotL2Base + b] = 0ull;
    }
    cleanCacheRange(&l2[slotL2Base], static_cast<size_t>(kL3PerSlot) * 8u);
    dsbSy();
    if (s.enabled && !tlbInvalidateAll(s)) {
        (void)restoreBankInPlace(s);
        return false;
    }
    for (uint32_t i = 0u; i < kSlotPages; ++i) {
        l3[i] = 0ull;
    }
    cleanCacheRange(l3, static_cast<size_t>(kSlotPages) * 8u);
    dsbSy();
    return true;
}

#endif // !MOJITO_DPU_HOST_TEST

} // namespace mojito_dpu_smmu
