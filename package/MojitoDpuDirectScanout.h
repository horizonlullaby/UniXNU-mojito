#pragma once
// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 DPU 12.0 Zero-Copy Native 4K Direct Scanout for Lenovo Legion Y900 13
// (TB522FU / mojito, 3840x2560 Bonded Dual-DSI + DSC) over APPS_SMMU Stage-1
// 64 MiB LPAE windows + GIC SPI 83 VSync IRQ (with safe poll fallback).
//
// Boot-arg `mojito-dpu-direct=<0|1|2>`:
//   0 (default) = off (0 MMIO, 0 alloc, 0 IRQ; untouched GOP stnp copy).
//   1           = active zero-copy Native 4K direct scanout with auto-rollback.
//   2           = survey + SMMU bank enable/watch only (keeps GOP splash visible
//                 for Debug Console verification).

#include <stdint.h>
#include <stddef.h>
#include "MojitoDpuSmmu.h"

#ifndef MOJITO_DPU_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>

extern "C" {
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                           void *context, uint32_t *readback, uint64_t *router);
extern char mojito_dpu_status[112];
extern volatile uint32_t mojito_dpu_flips;
extern volatile uint32_t mojito_dpu_latch_us;
extern volatile uint32_t mojito_dpu_clean_us;
bool mojito_gpu_wait_for_display(uint64_t *submitsOut, uint32_t *waitUsOut);
extern volatile uint32_t native_adreno_io_coherent;
void pagani_display_vsync(uint64_t te_mach, uint64_t period_ticks);
}
#endif

namespace mojito_dpu_direct {

static constexpr uint64_t kGccDispAhbPage     = 0x00127000ull;
static constexpr uint32_t kGccDispAhbOff      = 0x00000004u;

static constexpr uint64_t kDispCcPhys         = 0x0AF00000ull;
static constexpr uint32_t kCcMdssGdsc         = 0x00009000u;
static constexpr uint32_t kCcAhb              = 0x000080B0u;
static constexpr uint32_t kCcMdp              = 0x00008010u;

static constexpr uint64_t kMdssPhys           = 0x0AE00000ull;
static constexpr uint32_t kMdssBytes          = 0x00001000u;
static constexpr uint32_t kMdssHwVersion      = 0x00000000u;
static constexpr uint32_t kMdssIntrStatus     = 0x00000010u;
static constexpr uint32_t kMdssIntrMdpBit     = 1u << 0;

static constexpr uint64_t kMdpPhys            = 0x0AE01000ull;
static constexpr uint32_t kMdpBytes           = 0x00093000u;

static constexpr uint32_t kTopIntrEn          = 0x00000010u;
static constexpr uint32_t kTopIntrStatus      = 0x00000014u;
static constexpr uint32_t kTopIntrClear       = 0x00000018u;
static constexpr uint32_t kVsyncIntf1Bit      = 1u << 27;
static constexpr uint32_t kUnderrunBits       = (1u << 26) | (1u << 28);

static constexpr uint32_t kSsppSrc0Addr       = 0x00000014u;
static constexpr uint32_t kSsppYStride0       = 0x00000024u;
static constexpr uint32_t kSsppSrcFormat      = 0x00000030u;
static constexpr uint32_t kSrcFormatRot90Bit  = 1u << 11;

static constexpr uint32_t kCtlBase0           = 0x00015000u;
static constexpr uint32_t kCtlStride          = 0x00001000u;
static constexpr uint32_t kCtlCount           = 6u;
static constexpr uint32_t kCtlTopOff          = 0x00000014u;
static constexpr uint32_t kCtlFlushOffRel     = 0x00000018u;
static constexpr uint32_t kCtlIntfActiveOff   = 0x000000F4u;
static constexpr uint32_t kCtlFetchActiveOff  = 0x000000FCu;
static constexpr uint32_t kCtlTopCmdModeBit   = 1u << 17;

static constexpr uint32_t kIntf1Base          = 0x00035000u;
static constexpr uint32_t kIntf2Base          = 0x00036000u;
static constexpr uint32_t kIntfTimingEn       = 0x00000000u;

static constexpr uint32_t kSpiMdss            = 83u;
static constexpr uint32_t kIntidMdss          = 32u + kSpiMdss; // 115

static constexpr uint32_t kMaxPipes           = 4u;
static constexpr uint64_t kMaxFrameBytes      = static_cast<uint64_t>(mojito_dpu_smmu::kMaxSurfacePages) * 4096ull;
static constexpr uint32_t kLatchTimeoutUs     = 50000u;
static constexpr uint32_t kIrqSliceUs         = 10000u;
static constexpr uint32_t kIrqMissLimit       = 3u;
static constexpr uint32_t kStormWindowMs      = 100u;
static constexpr uint32_t kStormStrayLimit    = 2000u;

struct PipeDesc {
    const char *name;
    uint32_t base;
    uint8_t  flushBit;
    uint8_t  activeBit;
};

static constexpr PipeDesc kPipes[10] = {
    {"V0", 0x04000u,  0u, 16u},
    {"V1", 0x06000u,  1u, 17u},
    {"V2", 0x08000u,  2u, 18u},
    {"V3", 0x0a000u, 18u, 19u},
    {"D0", 0x24000u, 11u,  0u},
    {"D1", 0x26000u, 12u,  1u},
    {"D2", 0x28000u, 24u,  2u},
    {"D3", 0x2a000u, 25u,  3u},
    {"D4", 0x2c000u, 13u,  4u},
    {"D5", 0x2e000u, 14u,  5u},
};

static inline uint32_t dpuRd32(uintptr_t addr) {
    uint32_t val = 0u;
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
#else
    val = *reinterpret_cast<const volatile uint32_t *>(addr);
#endif
    return val;
}

static inline void dpuWr32(uintptr_t addr, uint32_t val) {
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("str %w0, [%1]" : : "r"(val), "r"(addr) : "memory");
#else
    *reinterpret_cast<volatile uint32_t *>(addr) = val;
#endif
}

static inline bool cbcrOnOrHwGated(uint32_t v) {
    if (v == 0xFFFFFFFFu) return false;
    if ((v >> 31) == 0u) return true;
    return (v & 0x3u) == 0x3u;
}

static inline bool gdscPowered(uint32_t v) {
    return v != 0xFFFFFFFFu && ((v >> 31) & 1u) != 0u;
}

static inline bool cbcrRunning(uint32_t v) {
    return v != 0xFFFFFFFFu && ((v >> 31) == 0u);
}

enum PrepareMode : uint8_t {
    kPrepNone     = 0u,
    kPrepShared   = 1u,
    kPrepReadOnly = 2u,
};

struct SurfaceSlot {
#ifndef MOJITO_DPU_HOST_TEST
    OSObject           *surface;
    IOMemoryDescriptor *memory;
    IOMemoryMap        *cpuAlias;
#else
    void               *surface;
    void               *memory;
    void               *cpuAlias;
#endif
    uintptr_t           aliasVa;
    uint64_t            frameBytes;
    uint32_t            mappedPages;
    uint64_t            lastUsed;
    uint8_t             prepMode;
    bool                occupied;
};

struct DirectRuntime {
    volatile uint32_t started;
    volatile uint32_t active;
    volatile uint32_t faulted;
    volatile uint32_t paused;
    uint32_t          mode;

#ifndef MOJITO_DPU_HOST_TEST
    IOLock             *lock;
    IOMemoryDescriptor *mdssDesc;
    IOMemoryMap        *mdssMap;
    IOMemoryDescriptor *mdpDesc;
    IOMemoryMap        *mdpMap;
#endif
    uintptr_t           mdssVa;
    uintptr_t           mdpVa;

    // Auto-discovered Y900 13 geometry & DPU topology
    uint64_t            splashPhys;
    uint32_t            panelWidth;
    uint32_t            panelHeight;
    uint32_t            panelStride;
    uint32_t            maxPanelStride;
    uint32_t            ctlIndex;
    uint32_t            ctlFlushOff;
    uint32_t            flushMask;
    uint32_t            pipeCount;
    uint32_t            pipeSrc0Off[kMaxPipes];
    uint32_t            pipeStrideOff[kMaxPipes];
    uint32_t            pipeOrigAddr[kMaxPipes];
    uint32_t            pipeDelta[kMaxPipes];
    uint32_t            pipeOrigStrideReg[kMaxPipes];
    uint32_t            curStride;
    uint32_t            vsyncBit;
    uint64_t            mdpStores;
    uint64_t            refusedStores;

    // SPI 83 VSync IRQ state
    volatile uint32_t   irqAttached;
    volatile uint32_t   irqFallbackPoll;
    volatile uint32_t   irqStormTripped;
    volatile uint32_t   irqStickyBits;
    volatile uint32_t   waiterGen;
    volatile uint64_t   isrHits;
    volatile uint64_t   isrStrays;
    uint64_t            stormWindowStartTicks;
    uint64_t            stormWindowTicks;
    uint32_t            stormWindowStrays;
    uint32_t            irqMissRun;

    mojito_dpu_smmu::SmmuState smmu;
    SurfaceSlot         slots[mojito_dpu_smmu::kSlots];
    uint64_t            lruClock;
    int32_t             shownSlot;

    uint64_t            flipsShown;
    uint64_t            cacheHits;
    uint64_t            prevReleased;
    uint64_t            fallbacks;
    uint64_t            revertsToSplash;
    uint64_t            lastGpuSubmits;
    uint64_t            vsyncPeriodTicks;
    uint64_t            gpuWaits;
    uint64_t            cleanSkips;
};

#ifndef MOJITO_DPU_HOST_TEST
static DirectRuntime gDirect = {};
#endif

static inline bool storeAllowedMdpOff(const DirectRuntime &rt, uint32_t off) {
    if (off == kTopIntrEn || off == kTopIntrClear) return true;
    if (rt.ctlFlushOff && off == rt.ctlFlushOff) return true;
    const uint32_t n = rt.pipeCount <= kMaxPipes ? rt.pipeCount : kMaxPipes;
    for (uint32_t i = 0u; i < n; ++i) {
        if (rt.pipeSrc0Off[i] && (off == rt.pipeSrc0Off[i] || off == rt.pipeStrideOff[i])) return true;
    }
    return false;
}

static inline bool eligibleDirectSurface(const DirectRuntime &rt, uint32_t width, uint32_t height,
                                         uint64_t stride, uint64_t allocation) {
    if (!rt.panelWidth || !rt.panelHeight) return false;
    if (width != rt.panelWidth || height != rt.panelHeight) return false;
    if (stride < rt.panelStride || stride > rt.maxPanelStride || (stride & 0xFu) != 0ull) return false;
    const uint64_t frameBytes = static_cast<uint64_t>(height) * stride;
    return frameBytes <= kMaxFrameBytes && allocation >= frameBytes;
}

#ifndef MOJITO_DPU_HOST_TEST

static inline uint64_t nowUs() {
    uint64_t ns = 0ull;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ull;
}

static __attribute__((noinline)) uint32_t readOnePhysRo(uint64_t pagePhys, uint32_t off) {
    if (off > 0xFFCu || (off & 3u) != 0u) return 0xFFFFFFFFu;
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(pagePhys), 0x1000u, kIODirectionIn);
    if (!d) return 0xFFFFFFFFu;
    IOMemoryMap *m = d->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapInhibitCache);
    uint32_t v = 0xFFFFFFFFu;
    if (m && m->getVirtualAddress() != 0 && m->getLength() >= 0x1000u) {
        v = dpuRd32(static_cast<uintptr_t>(m->getVirtualAddress()) + off);
    }
    if (m) m->release();
    d->release();
    return v;
}

static __attribute__((noinline)) uint32_t voteGccDispAhbOnce() {
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kGccDispAhbPage), 0x1000u, kIODirectionInOut);
    if (!d) return 0xFFFFFFFFu;
    IOMemoryMap *m = d->map(kIOMapAnywhere | kIOMapInhibitCache);
    uint32_t v = 0xFFFFFFFFu;
    if (m && m->getVirtualAddress() != 0 && m->getLength() >= 0x1000u) {
        const uintptr_t reg = static_cast<uintptr_t>(m->getVirtualAddress()) + kGccDispAhbOff;
        v = dpuRd32(reg);
        if (!cbcrOnOrHwGated(v) && v != 0xFFFFFFFFu) {
            dpuWr32(reg, v | 1u);
            mojito_dpu_smmu::dsbSy();
            for (unsigned i = 0u; i < 200u; ++i) {
                v = dpuRd32(reg);
                if (cbcrOnOrHwGated(v)) break;
                IODelay(5);
            }
        }
    }
    if (m) m->release();
    d->release();
    return v;
}

static inline uint32_t rdMdss(const DirectRuntime &rt, uint32_t off) {
    if (!rt.mdssVa || (off & 3u) != 0u || off > kMdssBytes - 4u) return 0xFFFFFFFFu;
    return dpuRd32(rt.mdssVa + off);
}

static inline uint32_t rdMdp(const DirectRuntime &rt, uint32_t off) {
    if (!rt.mdpVa || (off & 3u) != 0u || off > kMdpBytes - 4u) return 0xFFFFFFFFu;
    return dpuRd32(rt.mdpVa + off);
}

static inline void wrMdpGuarded(DirectRuntime &rt, uint32_t off, uint32_t val) {
    if (!rt.mdpVa || (off & 3u) != 0u || off > kMdpBytes - 4u || !storeAllowedMdpOff(rt, off)) {
        __atomic_fetch_add(&rt.refusedStores, 1ull, __ATOMIC_RELAXED);
        return;
    }
    dpuWr32(rt.mdpVa + off, val);
    __atomic_fetch_add(&rt.mdpStores, 1ull, __ATOMIC_RELAXED);
}

static inline bool irqLive(const DirectRuntime &rt) {
    return __atomic_load_n(&rt.irqAttached, __ATOMIC_ACQUIRE) != 0u &&
           __atomic_load_n(&rt.irqFallbackPoll, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&rt.irqStormTripped, __ATOMIC_ACQUIRE) == 0u;
}

static __attribute__((noinline)) void fallbackToPoll(DirectRuntime &rt, const char *reason) {
    const uint32_t prev = __atomic_exchange_n(&rt.irqFallbackPoll, 1u, __ATOMIC_ACQ_REL);
    if (rt.mdpVa) {
        wrMdpGuarded(rt, kTopIntrEn, 0u);
        wrMdpGuarded(rt, kTopIntrClear, rt.vsyncBit | kUnderrunBits);
        mojito_dpu_smmu::dsbSy();
    }
    if (prev == 0u) {
        IOLog("MOJITO_DPU_DIRECT irq_fallback_poll=1 reason=%s hits=%llu strays=%llu\n",
              reason ? reason : "unknown",
              static_cast<unsigned long long>(__atomic_load_n(&rt.isrHits, __ATOMIC_RELAXED)),
              static_cast<unsigned long long>(__atomic_load_n(&rt.isrStrays, __ATOMIC_RELAXED)));
    }
}

static void directVsyncIsr(void *ctx) {
    DirectRuntime *rt = static_cast<DirectRuntime *>(ctx);
    if (!rt || !rt->mdssVa || !rt->mdpVa) return;

    const uint32_t mdssSt = dpuRd32(rt->mdssVa + kMdssIntrStatus);
    if ((mdssSt & kMdssIntrMdpBit) != 0u) {
        const uint32_t st = dpuRd32(rt->mdpVa + kTopIntrStatus);
        const uint32_t en = dpuRd32(rt->mdpVa + kTopIntrEn);
        const uint32_t mine = st & en;
        if (mine != 0u) {
            dpuWr32(rt->mdpVa + kTopIntrClear, mine);
            mojito_dpu_smmu::dsbSy();
            __atomic_fetch_or(&rt->irqStickyBits, mine, __ATOMIC_RELEASE);
            __atomic_fetch_add(&rt->isrHits, 1ull, __ATOMIC_RELAXED);
            __atomic_add_fetch(&rt->waiterGen, 1u, __ATOMIC_RELEASE);
            thread_wakeup_prim(reinterpret_cast<event_t>(const_cast<uint32_t *>(&rt->waiterGen)),
                               FALSE, THREAD_AWAKENED);
            return;
        }
    }

    __atomic_fetch_add(&rt->isrStrays, 1ull, __ATOMIC_RELAXED);
    if (__atomic_load_n(&rt->irqStormTripped, __ATOMIC_ACQUIRE) != 0u) return;
    const uint64_t now = mach_absolute_time();
    if (rt->stormWindowStartTicks == 0ull || (now - rt->stormWindowStartTicks) > rt->stormWindowTicks) {
        rt->stormWindowStartTicks = now;
        rt->stormWindowStrays = 1u;
    } else {
        rt->stormWindowStrays++;
        if (rt->stormWindowStrays > kStormStrayLimit) {
            __atomic_store_n(&rt->irqStormTripped, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&rt->irqFallbackPoll, 1u, __ATOMIC_RELEASE);
            dpuWr32(rt->mdpVa + kTopIntrEn, 0u);
            dpuWr32(rt->mdpVa + kTopIntrClear, 0xFFFFFFFFu);
            mojito_dpu_smmu::dsbSy();
            __atomic_add_fetch(&rt->waiterGen, 1u, __ATOMIC_RELEASE);
            thread_wakeup_prim(reinterpret_cast<event_t>(const_cast<uint32_t *>(&rt->waiterGen)),
                               FALSE, THREAD_AWAKENED);
        }
    }
}

static __attribute__((noinline)) bool waitIrqSlice(DirectRuntime &rt, uint32_t seenGen, uint32_t timeoutMs) {
    if (__atomic_load_n(&rt.waiterGen, __ATOMIC_ACQUIRE) != seenGen) return true;
    const event_t ev = reinterpret_cast<event_t>(const_cast<uint32_t *>(&rt.waiterGen));
    const uint32_t ms = timeoutMs ? timeoutMs : 1u;
    assert_wait_timeout_with_leeway(ev, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, ms, 0u, NSEC_PER_MSEC);
    if (__atomic_load_n(&rt.waiterGen, __ATOMIC_ACQUIRE) != seenGen) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return true;
    }
    const wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
    return wr == THREAD_AWAKENED || __atomic_load_n(&rt.waiterGen, __ATOMIC_ACQUIRE) != seenGen;
}

static inline uint32_t takeUnderruns(DirectRuntime &rt) {
    const uint32_t raw = rdMdp(rt, kTopIntrStatus);
    const uint32_t sticky = __atomic_exchange_n(&rt.irqStickyBits, 0u, __ATOMIC_ACQ_REL);
    const uint32_t bits = (raw | sticky) & kUnderrunBits;
    if (bits != 0u) {
        wrMdpGuarded(rt, kTopIntrClear, bits);
        mojito_dpu_smmu::dsbSy();
    }
    return bits;
}

static __attribute__((noinline)) bool flushAndWaitLatchLocked(DirectRuntime &rt, uint32_t *latchUsOut) {
    const bool useIrq = irqLive(rt);
    uint32_t seenGen = __atomic_load_n(&rt.waiterGen, __ATOMIC_ACQUIRE);

    if (useIrq) {
        wrMdpGuarded(rt, kTopIntrClear, rt.vsyncBit);
        wrMdpGuarded(rt, kTopIntrEn, rdMdp(rt, kTopIntrEn) | rt.vsyncBit);
        mojito_dpu_smmu::dsbSy();
    }

    mojito_dpu_smmu::dsbSy();
    wrMdpGuarded(rt, rt.ctlFlushOff, rt.flushMask);
    mojito_dpu_smmu::dsbSy();

    bool ok = false;
    const uint64_t t0 = nowUs();
    uint32_t elapsedUs = 0u;
    for (;;) {
        const uint32_t left = rdMdp(rt, rt.ctlFlushOff);
        const uint64_t dt = nowUs() - t0;
        elapsedUs = static_cast<uint32_t>(dt);
        if ((left & rt.flushMask) == 0u) {
            ok = true;
            break;
        }
        if (dt >= kLatchTimeoutUs) break;
        if (irqLive(rt)) {
            const uint64_t rem = kLatchTimeoutUs - dt;
            const uint32_t sliceUs = rem < kIrqSliceUs ? static_cast<uint32_t>(rem) : kIrqSliceUs;
            const uint32_t sliceMs = (sliceUs + 999u) / 1000u;
            const uint64_t w0 = nowUs();
            const bool woke = waitIrqSlice(rt, seenGen, sliceMs);
            seenGen = __atomic_load_n(&rt.waiterGen, __ATOMIC_ACQUIRE);
            if (woke) {
                rt.irqMissRun = 0u;
            } else if ((nowUs() - w0) >= kIrqSliceUs) {
                rt.irqMissRun++;
                if (rt.irqMissRun >= kIrqMissLimit) {
                    fallbackToPoll(rt, "irq_miss_3x");
                }
            }
        } else {
            IODelay(200);
        }
    }

    if (useIrq) {
        wrMdpGuarded(rt, kTopIntrEn, rdMdp(rt, kTopIntrEn) & ~rt.vsyncBit);
        wrMdpGuarded(rt, kTopIntrClear, rt.vsyncBit);
        mojito_dpu_smmu::dsbSy();
    }
    if (latchUsOut) *latchUsOut = elapsedUs;
    return ok;
}

static __attribute__((noinline)) void releaseSlotLocked(DirectRuntime &rt, uint32_t slot) {
    if (slot >= mojito_dpu_smmu::kSlots) return;
    SurfaceSlot &sl = rt.slots[slot];
    if (!sl.occupied) return;

    (void)mojito_dpu_smmu::unmapSlotAndInvalidate(rt.smmu, slot, sl.mappedPages);
    if (sl.cpuAlias) {
        sl.cpuAlias->release();
        sl.cpuAlias = nullptr;
    }
    if (sl.memory) {
        if (sl.prepMode == kPrepShared) sl.memory->complete(kIODirectionNone);
        else if (sl.prepMode == kPrepReadOnly) sl.memory->complete(kIODirectionOut);
        sl.memory->release();
        sl.memory = nullptr;
    }
    if (sl.surface) {
        sl.surface->release();
        sl.surface = nullptr;
    }
    sl.aliasVa = 0;
    sl.frameBytes = 0ull;
    sl.mappedPages = 0u;
    sl.lastUsed = 0ull;
    sl.prepMode = kPrepNone;
    sl.occupied = false;
    rt.prevReleased++;
}

static __attribute__((noinline)) void releaseAllSlotsLocked(DirectRuntime &rt) {
    for (uint32_t i = 0u; i < mojito_dpu_smmu::kSlots; ++i) {
        releaseSlotLocked(rt, i);
    }
    rt.shownSlot = -1;
}

static __attribute__((noinline)) bool revertToSplashLocked(DirectRuntime &rt, const char *reason) {
    if (rt.shownSlot < 0) return true;
    for (uint32_t i = 0u; i < rt.pipeCount && i < kMaxPipes; ++i) {
        wrMdpGuarded(rt, rt.pipeSrc0Off[i], rt.pipeOrigAddr[i]);
        if (rt.curStride != rt.panelStride) {
            wrMdpGuarded(rt, rt.pipeStrideOff[i], rt.pipeOrigStrideReg[i]);
        }
    }
    uint32_t latchUs = 0u;
    const bool latched = flushAndWaitLatchLocked(rt, &latchUs);
    rt.curStride = rt.panelStride;
    rt.shownSlot = -1;
    releaseAllSlotsLocked(rt);
    rt.revertsToSplash++;
    if (rt.revertsToSplash <= 8u) {
        IOLog("MOJITO_DPU_DIRECT revert_splash=1 reason=%s latched=%u us=%u\n",
              reason ? reason : "fb", latched ? 1u : 0u, latchUs);
    }
    return latched;
}

static __attribute__((noinline)) void emergencyRevertAndDisableLocked(DirectRuntime &rt, const char *reason) {
    __atomic_store_n(&rt.faulted, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&rt.active, 0u, __ATOMIC_RELEASE);
    if (rt.mdpVa) {
        for (uint32_t i = 0u; i < rt.pipeCount && i < kMaxPipes; ++i) {
            wrMdpGuarded(rt, rt.pipeSrc0Off[i], rt.pipeOrigAddr[i]);
            if (rt.pipeOrigStrideReg[i] != 0u) {
                wrMdpGuarded(rt, rt.pipeStrideOff[i], rt.pipeOrigStrideReg[i]);
            }
        }
        rt.curStride = rt.panelStride;
        (void)flushAndWaitLatchLocked(rt, nullptr);
        wrMdpGuarded(rt, kTopIntrEn, 0u);
        wrMdpGuarded(rt, kTopIntrClear, rt.vsyncBit | kUnderrunBits);
        mojito_dpu_smmu::dsbSy();
    }
    releaseAllSlotsLocked(rt);
    const bool smmuRestored = mojito_dpu_smmu::restoreBankInPlace(rt.smmu);
    snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "fault:%s rb=%u f=%llu",
             reason ? reason : "?", smmuRestored ? 1u : 0u,
             static_cast<unsigned long long>(rt.flipsShown));
    IOLog("MOJITO_DPU_DIRECT emergency_disable=1 %s\n", mojito_dpu_status);
}

static __attribute__((noinline)) uint8_t prepareSurfaceMemory(IOMemoryDescriptor *md) {
    if (md->prepare(kIODirectionNone) == kIOReturnSuccess) return kPrepShared;
    if (md->prepare(kIODirectionOut) == kIOReturnSuccess) return kPrepReadOnly;
    return kPrepNone;
}

static inline int32_t findSlotLocked(DirectRuntime &rt, OSObject *surface, IOMemoryDescriptor *memory, uint64_t frameBytes) {
    for (uint32_t i = 0u; i < mojito_dpu_smmu::kSlots; ++i) {
        SurfaceSlot &sl = rt.slots[i];
        if (sl.occupied && sl.surface == surface && sl.memory == memory && sl.frameBytes == frameBytes) {
            sl.lastUsed = ++rt.lruClock;
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

static inline int32_t pickVictimSlotLocked(const DirectRuntime &rt) {
    int32_t pick = -1;
    for (uint32_t i = 0u; i < mojito_dpu_smmu::kSlots; ++i) {
        if (static_cast<int32_t>(i) == rt.shownSlot) continue;
        if (!rt.slots[i].occupied) return static_cast<int32_t>(i);
        if (pick < 0 || (rt.lruClock - rt.slots[i].lastUsed) > (rt.lruClock - rt.slots[pick].lastUsed)) {
            pick = static_cast<int32_t>(i);
        }
    }
    return pick;
}

static __attribute__((noinline)) bool checkClockGate() {
    uint32_t gccAhb = readOnePhysRo(kGccDispAhbPage, kGccDispAhbOff);
    if (!cbcrOnOrHwGated(gccAhb)) {
        gccAhb = voteGccDispAhbOnce();
    }
    const uint32_t gdsc  = readOnePhysRo(kDispCcPhys + (kCcMdssGdsc & ~0xFFFu), kCcMdssGdsc & 0xFFFu);
    const uint32_t ccAhb = readOnePhysRo(kDispCcPhys + (kCcAhb & ~0xFFFu), kCcAhb & 0xFFFu);
    const uint32_t ccMdp = readOnePhysRo(kDispCcPhys + (kCcMdp & ~0xFFFu), kCcMdp & 0xFFFu);
    const bool ok = cbcrOnOrHwGated(gccAhb) && gdscPowered(gdsc) && cbcrRunning(ccAhb) && cbcrRunning(ccMdp);
    if (!ok) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "clk:%x/%x/%x/%x", gccAhb, gdsc, ccAhb, ccMdp);
    }
    IOLog("MOJITO_DPU_DIRECT clk_gate=%u gcc=%08x gdsc=%08x ahb=%08x mdp=%08x\n",
          ok ? 1u : 0u, gccAhb, gdsc, ccAhb, ccMdp);
    return ok;
}

static __attribute__((noinline)) bool mapMdssAndMdp(DirectRuntime &rt) {
    rt.mdssDesc = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kMdssPhys), kMdssBytes, kIODirectionIn);
    if (rt.mdssDesc) rt.mdssMap = rt.mdssDesc->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapInhibitCache);
    rt.mdpDesc = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kMdpPhys), kMdpBytes, kIODirectionInOut);
    if (rt.mdpDesc) rt.mdpMap = rt.mdpDesc->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!rt.mdssMap || !rt.mdpMap || !rt.mdssMap->getVirtualAddress() || !rt.mdpMap->getVirtualAddress() ||
        rt.mdssMap->getLength() < kMdssBytes || rt.mdpMap->getLength() < kMdpBytes) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "map-err");
        return false;
    }
    rt.mdssVa = static_cast<uintptr_t>(rt.mdssMap->getVirtualAddress());
    rt.mdpVa  = static_cast<uintptr_t>(rt.mdpMap->getVirtualAddress());
    return true;
}

static __attribute__((noinline)) bool discoverTopology(DirectRuntime &rt, char *topoTag, size_t topoCap) {
    PE_Video video = {};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
        video.v_depth != 32 || video.v_rotate != 0 || video.v_baseAddr > 0xFFFFFFFFull) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "video-err");
        return false;
    }
    rt.splashPhys     = video.v_baseAddr;
    rt.panelWidth     = static_cast<uint32_t>(video.v_width);
    rt.panelHeight    = static_cast<uint32_t>(video.v_height);
    rt.panelStride    = static_cast<uint32_t>(video.v_rowBytes);
    rt.maxPanelStride = rt.panelStride + 2048u;

    const uint32_t mdssVer = rdMdss(rt, kMdssHwVersion);
    if ((mdssVer >> 28) != 0xCu) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "ver:%08x", mdssVer);
        return false;
    }

    int32_t ctlIdx = -1;
    uint32_t ctlIntf = 0u, ctlFetch = 0u, ctlTop = 0u;
    for (uint32_t c = 0u; c < kCtlCount; ++c) {
        const uint32_t cb = kCtlBase0 + c * kCtlStride;
        const uint32_t intf = rdMdp(rt, cb + kCtlIntfActiveOff);
        const uint32_t fetch = rdMdp(rt, cb + kCtlFetchActiveOff);
        if ((intf & 0x6u) != 0u && fetch != 0u) {
            ctlIdx = static_cast<int32_t>(c);
            ctlIntf = intf;
            ctlFetch = fetch;
            ctlTop = rdMdp(rt, cb + kCtlTopOff);
            break;
        }
    }
    if (ctlIdx < 0) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "noctl v=%08x", mdssVer);
        return false;
    }
    const bool videoMode = ((ctlTop & kCtlTopCmdModeBit) == 0u);
    const uint32_t intf1En = rdMdp(rt, kIntf1Base + kIntfTimingEn);
    const uint32_t intf2En = rdMdp(rt, kIntf2Base + kIntfTimingEn);
    if (!videoMode || (((ctlIntf & 2u) != 0u) && (intf1En & 1u) == 0u) ||
        (((ctlIntf & 4u) != 0u) && (intf2En & 1u) == 0u)) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "mode:c%d top=%x i=%x/%u/%u",
                 ctlIdx, ctlTop, ctlIntf, intf1En & 1u, intf2En & 1u);
        return false;
    }

    const uint32_t splash32 = static_cast<uint32_t>(rt.splashPhys);
    int32_t matched[kMaxPipes] = {-1, -1, -1, -1};
    uint32_t mAddr[kMaxPipes] = {}, mStrideReg[kMaxPipes] = {};
    uint32_t mCount = 0u;
    for (uint32_t i = 0u; i < 10u; ++i) {
        if ((ctlFetch & (1u << kPipes[i].activeBit)) == 0u) continue;
        const uint32_t addr = rdMdp(rt, kPipes[i].base + kSsppSrc0Addr);
        const uint32_t sReg = rdMdp(rt, kPipes[i].base + kSsppYStride0);
        const uint32_t fmt  = rdMdp(rt, kPipes[i].base + kSsppSrcFormat);
        const uint32_t stride = sReg & 0xFFFFu;
        if ((fmt & kSrcFormatRot90Bit) != 0u) continue;
        if (stride != rt.panelStride) continue;
        if (addr >= splash32 && addr < splash32 + rt.panelStride) {
            if (mCount >= kMaxPipes) {
                snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "manypipes c%d f=%x", ctlIdx, ctlFetch);
                return false;
            }
            matched[mCount] = static_cast<int32_t>(i);
            mAddr[mCount] = addr;
            mStrideReg[mCount] = sReg;
            mCount++;
        }
    }
    if (mCount == 0u) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "nopipe c%d f=%x sp=%x",
                 ctlIdx, ctlFetch, splash32);
        return false;
    }
    for (uint32_t a = 0u; a < mCount; ++a) {
        for (uint32_t b = a + 1u; b < mCount; ++b) {
            if (mAddr[b] < mAddr[a]) {
                int32_t ti = matched[a]; matched[a] = matched[b]; matched[b] = ti;
                uint32_t ta = mAddr[a]; mAddr[a] = mAddr[b]; mAddr[b] = ta;
                uint32_t ts = mStrideReg[a]; mStrideReg[a] = mStrideReg[b]; mStrideReg[b] = ts;
            }
        }
    }
    if (mAddr[0] != splash32) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "addr0:%x!=%x", mAddr[0], splash32);
        return false;
    }

    rt.ctlIndex    = static_cast<uint32_t>(ctlIdx);
    rt.ctlFlushOff = kCtlBase0 + rt.ctlIndex * kCtlStride + kCtlFlushOffRel;
    rt.pipeCount   = mCount;
    rt.flushMask   = 0u;
    rt.curStride   = rt.panelStride;
    rt.vsyncBit    = kVsyncIntf1Bit;
    for (uint32_t i = 0u; i < mCount; ++i) {
        const PipeDesc &p = kPipes[matched[i]];
        rt.pipeSrc0Off[i]       = p.base + kSsppSrc0Addr;
        rt.pipeStrideOff[i]     = p.base + kSsppYStride0;
        rt.pipeOrigAddr[i]      = mAddr[i];
        rt.pipeDelta[i]         = mAddr[i] - mAddr[0];
        rt.pipeOrigStrideReg[i] = mStrideReg[i];
        rt.flushMask           |= (1u << p.flushBit);
    }
    if (mCount == 1u) {
        snprintf(topoTag, topoCap, "c%u:%s", rt.ctlIndex, kPipes[matched[0]].name);
    } else if (mCount == 2u) {
        snprintf(topoTag, topoCap, "c%u:%s+%s(+%x)", rt.ctlIndex,
                 kPipes[matched[0]].name, kPipes[matched[1]].name, rt.pipeDelta[1]);
    } else {
        snprintf(topoTag, topoCap, "c%u:%up(%s..%s)", rt.ctlIndex, mCount,
                 kPipes[matched[0]].name, kPipes[matched[mCount - 1u]].name);
    }
    IOLog("MOJITO_DPU_DIRECT topo=PASS %s ver=%08x stride=%u\n", topoTag, mdssVer, rt.panelStride);
    return true;
}

static __attribute__((noinline)) void attachVsyncIrq(DirectRuntime &rt) {
    wrMdpGuarded(rt, kTopIntrEn, 0u);
    wrMdpGuarded(rt, kTopIntrClear, 0xFFFFFFFFu);
    mojito_dpu_smmu::dsbSy();
    nanoseconds_to_absolutetime(static_cast<uint64_t>(kStormWindowMs) * 1000000ull, &rt.stormWindowTicks);

    const uint32_t mdssBefore = rdMdss(rt, kMdssIntrStatus);
    if (mdssBefore != 0u) {
        __atomic_store_n(&rt.irqFallbackPoll, 1u, __ATOMIC_RELEASE);
        return;
    }
    uint32_t rb = 0u;
    uint64_t router = 0ull;
    const IOReturn irc = armcpu_spi_attach(kIntidMdss, false, &directVsyncIsr, &rt, &rb, &router);
    if (irc == kIOReturnSuccess) {
        __atomic_store_n(&rt.irqAttached, 1u, __ATOMIC_RELEASE);
        IOLog("MOJITO_DPU_DIRECT irq_attach=1 intid=%u rb=0x%x\n", kIntidMdss, rb);
    } else {
        __atomic_store_n(&rt.irqFallbackPoll, 1u, __ATOMIC_RELEASE);
        IOLog("MOJITO_DPU_DIRECT irq_attach=0 rc=0x%x -> poll\n", static_cast<unsigned>(irc));
    }
}

static inline bool isActive() {
    return __atomic_load_n(&gDirect.active, __ATOMIC_ACQUIRE) != 0u &&
           __atomic_load_n(&gDirect.faulted, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&gDirect.paused, __ATOMIC_ACQUIRE) == 0u;
}

static __attribute__((noinline)) void startIfEnabled() {
    unsigned mode = 0u;
    PE_parse_boot_argn("mojito-dpu-direct", &mode, sizeof(mode));
    if (mode == 0u) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "off");
        return;
    }
    if (__atomic_exchange_n(&gDirect.started, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    DirectRuntime &rt = gDirect;
    rt.mode = mode;
    rt.shownSlot = -1;
    nanoseconds_to_absolutetime(8333333ull, &rt.vsyncPeriodTicks);
    rt.lock = IOLockAlloc();
    char topoTag[40] = {};
    if (!rt.lock || !checkClockGate() || !mapMdssAndMdp(rt) || !discoverTopology(rt, topoTag, sizeof(topoTag))) {
        IOLog("MOJITO_DPU_DIRECT start=FAIL %s\n", mojito_dpu_status);
        return;
    }
    const char *smmuErr = "ok";
    if (!mojito_dpu_smmu::initAndEnableDisplayBank(rt.smmu, rt.splashPhys, &smmuErr)) {
        snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "smmu:%s %s", smmuErr, topoTag);
        IOLog("MOJITO_DPU_DIRECT start=FAIL %s\n", mojito_dpu_status);
        return;
    }
    attachVsyncIrq(rt);
    if (mode == 1u) {
        __atomic_store_n(&rt.active, 1u, __ATOMIC_RELEASE);
    }
    snprintf(mojito_dpu_status, sizeof(mojito_dpu_status), "%s %s b%u irq%u",
             (mode == 1u) ? "on" : "probe", topoTag, rt.smmu.bankIndex,
             irqLive(rt) ? 1u : 0u);
    IOLog("MOJITO_DPU_DIRECT start=PASS %s\n", mojito_dpu_status);
}

static __attribute__((noinline)) void revertToSplash(const char *reason, bool pause = false) {
    if (__atomic_load_n(&gDirect.started, __ATOMIC_ACQUIRE) == 0u || !gDirect.lock) return;
    IOLockLock(gDirect.lock);
    if (pause) __atomic_store_n(&gDirect.paused, 1u, __ATOMIC_RELEASE);
    if (gDirect.shownSlot >= 0) (void)revertToSplashLocked(gDirect, reason);
    IOLockUnlock(gDirect.lock);
}

static __attribute__((noinline)) void stopIfRunning() {
    if (__atomic_load_n(&gDirect.started, __ATOMIC_ACQUIRE) == 0u) return;
    DirectRuntime &rt = gDirect;
    __atomic_store_n(&rt.active, 0u, __ATOMIC_RELEASE);
    if (rt.lock) {
        IOLockLock(rt.lock);
        if (rt.mdpVa && rt.shownSlot >= 0) (void)revertToSplashLocked(rt, "stop");
        releaseAllSlotsLocked(rt);
        if (rt.mdpVa) {
            wrMdpGuarded(rt, kTopIntrEn, 0u);
            wrMdpGuarded(rt, kTopIntrClear, rt.vsyncBit | kUnderrunBits);
            mojito_dpu_smmu::dsbSy();
        }
        mojito_dpu_smmu::teardown(rt.smmu);
        rt.mdssVa = 0;
        rt.mdpVa = 0;
        if (rt.mdpMap)   { rt.mdpMap->release();   rt.mdpMap = nullptr; }
        if (rt.mdpDesc)  { rt.mdpDesc->release();  rt.mdpDesc = nullptr; }
        if (rt.mdssMap)  { rt.mdssMap->release();  rt.mdssMap = nullptr; }
        if (rt.mdssDesc) { rt.mdssDesc->release(); rt.mdssDesc = nullptr; }
        IOLockUnlock(rt.lock);
    }
}

static __attribute__((noinline)) bool tryDirectScanout(OSObject *surface,
                                                       IOMemoryDescriptor *memory,
                                                       uint32_t width,
                                                       uint32_t height,
                                                       uint64_t stride,
                                                       uint64_t allocation) {
    if (!isActive() || !gDirect.lock) return false;
    // Wait for Adreno 830 to retire all in-flight rendering (with GPU UCHE/L2 cache
    // clean via CP_EVENT_WRITE7) BEFORE taking rt.lock and programming DPU VIG0..VIG3.
    uint64_t gpuSubs = 0ull;
    uint32_t gpuWaitUs = 0u;
    (void)mojito_gpu_wait_for_display(&gpuSubs, &gpuWaitUs);

    DirectRuntime &rt = gDirect;
    IOLockLock(rt.lock);
    if (!isActive()) {
        IOLockUnlock(rt.lock);
        return false;
    }

    if (!surface || !memory || !eligibleDirectSurface(rt, width, height, stride, allocation)) {
        if (rt.shownSlot >= 0) (void)revertToSplashLocked(rt, "inelig");
        rt.fallbacks++;
        IOLockUnlock(rt.lock);
        return false;
    }

    const uint64_t frameBytes = static_cast<uint64_t>(height) * stride;
    const uint32_t wantStride = static_cast<uint32_t>(stride);
    const bool gpuRendered = (gpuSubs > rt.lastGpuSubmits);
    const bool skipCpuClean = gpuRendered &&
        (__atomic_load_n(&native_adreno_io_coherent, __ATOMIC_ACQUIRE) < 2u);
    const uint64_t tClean0 = nowUs();

    int32_t slot = findSlotLocked(rt, surface, memory, frameBytes);
    if (slot >= 0) {
        rt.cacheHits++;
        SurfaceSlot &sl = rt.slots[slot];
        if (!skipCpuClean && sl.aliasVa) {
            mojito_dpu_smmu::cleanCacheRange(reinterpret_cast<const void *>(sl.aliasVa),
                                             static_cast<size_t>(sl.frameBytes));
        } else if (skipCpuClean) {
            rt.cleanSkips++;
        }
    } else {
        slot = pickVictimSlotLocked(rt);
        if (slot < 0) {
            if (rt.shownSlot >= 0) (void)revertToSplashLocked(rt, "noslot");
            rt.fallbacks++;
            IOLockUnlock(rt.lock);
            return false;
        }
        const uint32_t uSlot = static_cast<uint32_t>(slot);
        releaseSlotLocked(rt, uSlot);

        const uint8_t prep = prepareSurfaceMemory(memory);
        if (prep == kPrepNone) {
            if (rt.shownSlot >= 0) (void)revertToSplashLocked(rt, "prep");
            rt.fallbacks++;
            IOLockUnlock(rt.lock);
            return false;
        }

        IOMemoryMap *alias = memory->map(kIOMapAnywhere | kIOMapReadOnly);
        uint32_t mappedPages = 0u;
        const char *why = nullptr;
        if (!alias || !alias->getVirtualAddress() || alias->getLength() < frameBytes ||
            !mojito_dpu_smmu::mapSlotFromDescriptor(rt.smmu, uSlot, memory, frameBytes, &mappedPages, &why)) {
            if (alias) alias->release();
            if (prep == kPrepShared) memory->complete(kIODirectionNone);
            else memory->complete(kIODirectionOut);
            if (rt.shownSlot >= 0) (void)revertToSplashLocked(rt, why ? why : "map");
            rt.fallbacks++;
            IOLockUnlock(rt.lock);
            return false;
        }

        const uintptr_t aliasVa = static_cast<uintptr_t>(alias->getVirtualAddress());
        mojito_dpu_smmu::cleanCacheRange(reinterpret_cast<const void *>(aliasVa),
                                         static_cast<size_t>(frameBytes));

        surface->retain();
        memory->retain();
        SurfaceSlot &sl = rt.slots[uSlot];
        sl.surface     = surface;
        sl.memory      = memory;
        sl.cpuAlias    = alias;
        sl.aliasVa     = aliasVa;
        sl.frameBytes  = frameBytes;
        sl.mappedPages = mappedPages;
        sl.lastUsed    = ++rt.lruClock;
        sl.prepMode    = prep;
        sl.occupied    = true;
    }
    const uint32_t cleanUs = static_cast<uint32_t>(nowUs() - tClean0);

    const uint32_t iova0 = mojito_dpu_smmu::slotIova(static_cast<uint32_t>(slot));
    for (uint32_t i = 0u; i < rt.pipeCount && i < kMaxPipes; ++i) {
        wrMdpGuarded(rt, rt.pipeSrc0Off[i], iova0 + rt.pipeDelta[i]);
        if (wantStride != rt.curStride) {
            wrMdpGuarded(rt, rt.pipeStrideOff[i], (rt.pipeOrigStrideReg[i] & 0xFFFF0000u) | wantStride);
        }
    }

    uint32_t latchUs = 0u;
    const bool latched = flushAndWaitLatchLocked(rt, &latchUs);
    const uint32_t underrun = takeUnderruns(rt);
    uint32_t farLo = 0u, farHi = 0u, fsynr0 = 0u;
    const uint32_t smmuFault = mojito_dpu_smmu::checkBankFault(rt.smmu, &farLo, &farHi, &fsynr0);

    if (!latched || underrun != 0u || smmuFault != 0u) {
        IOLog("MOJITO_DPU_DIRECT fault latched=%u us=%u ur=0x%x fsr=0x%08x far=0x%08x%08x\n",
              latched ? 1u : 0u, latchUs, underrun, smmuFault, farHi, farLo);
        emergencyRevertAndDisableLocked(rt, !latched ? "latch" : (smmuFault ? "smmu" : "ur"));
        IOLockUnlock(rt.lock);
        return false;
    }

    rt.curStride = wantStride;
    rt.shownSlot = slot;
    rt.flipsShown++;
    rt.lastGpuSubmits = gpuSubs;
    if (gpuWaitUs > 0u) rt.gpuWaits++;
    __atomic_store_n(&mojito_dpu_flips, static_cast<uint32_t>(rt.flipsShown), __ATOMIC_RELAXED);
    __atomic_store_n(&mojito_dpu_latch_us, latchUs, __ATOMIC_RELAXED);
    __atomic_store_n(&mojito_dpu_clean_us, cleanUs, __ATOMIC_RELAXED);
    const uint64_t vsyncPeriod = rt.vsyncPeriodTicks;

    IOLockUnlock(rt.lock);
    pagani_display_vsync(mach_absolute_time(), vsyncPeriod);
    return true;
}

#endif // !MOJITO_DPU_HOST_TEST

} // namespace mojito_dpu_direct
