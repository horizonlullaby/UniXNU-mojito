// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mojito GOP display lifecycle, adapted from UniXNU-sheng LegacyDisplayProbe.cpp
// and the Elden display glue. Only the firmware GOP framebuffer is used; no
// vendor display/GPU register writes are performed here.
#include "OriginalLegacyFramebufferABI.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <mach/kmod.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <sys/systm.h>
#include <stdarg.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
IOService *native_legacy_display_allocate(void);
void native_aes_static_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
IOService *native_keyevents_allocate(void);
unsigned native_legacy_fb_cache_mode(void);
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void mojito_touch_probe(void) __attribute__((weak_import));
void mojito_gpu_start(void);

// The generic GOP provider weak-links these board-specific GPU/display BPU
// hooks. Mojito has no Adreno or vendor DPU backend in this build, so give the
// weak imports deterministic "not present" strong definitions. ShengUfs
// already provides native_ufs_dpu_map/native_ufs_dpu_state; do not redefine
// those here.
void sheng_gpu_note_display_wait(void) {}
int sheng_dpu_vblank_register(void (*)(void *), void *) { return -1; }
void sheng_dpu_vblank_arm(bool) {}
uint64_t sheng_dpu_vblank_last_abs(void) { return 0; }
bool native_adreno_both_rings_fences(uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
// native_adreno_fences() is strongly defined by MojitoGpuBoard.cpp via A830Fence::instance().
bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, void *) { return false; }
void native_adreno_register_display_wake(void (*)(void *), void *) {}
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
void native_adreno_disarm_display_watch(void) {}
bool native_adreno_ring_done_lockfree(uint32_t *, uint32_t *) { return false; }
void sheng_display_standby_notify(bool) {}
void sheng_display_standby_wait_awake(void) {}
void native_adreno_scanout_released(void) {}

// NativeLegacyDisplay.cpp defines NATIVE_GPU_TRACE_OPTIONAL and weak-links
// these two GPU tracer hooks. The kernel linker still rejects an unresolved
// weak import, so provide deterministic disabled implementations.
int native_gpu_trace_enabled(void) { return 0; }
void native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t) {}
}

static IOService *activeDisplay;
static IOService *pendingLegacyDisplay;
static IOMemoryMap *qualifiedMapping;
static unsigned stage, frames, transfers, retirements, validations, clients;
static bool consoleReleased, hasPresented;

// Offline UI-scale policy: publish the chosen logical scale and rotation into
// /chosen. This changes only the published display scale; the GOP copy remains
// one actual pixel per pixel.
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded, unitRotationAdded;

// Diagnostics retained for the compact late-probe summary. The full boot log
// scrolls too quickly to photograph, so the summary is repeated while an
// optional mojito-display-hold=<seconds> pause is active.
static uint64_t observedVideoBase, observedVideoWidth, observedVideoHeight;
static uint64_t observedVideoRowBytes, observedVideoDepth, observedVideoRotate;
static uint64_t observedVideoDisplay, observedVideoOffset, observedVideoLength;
static uint64_t observedMappingPhysical, observedMappingBytes;
static uint32_t observedMappingWidth, observedMappingHeight;
static unsigned observedMappingResult, observedDtMode, observedUnitScaleState;
static unsigned observedUnitScaleActual, observedMapCache;
static bool observedVideoOk, observedIoSurfaceFound;
static bool observedDtPresent, observedDtAttached, observedNubStarted;
static bool observedAttached, observedChosenExisted, observedChosenCreated;
static bool cryptoWorkerStarted;
static volatile uint32_t mojitoAksOpens, mojitoAksCalls, mojitoAksRefused;

static void report(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    printf("%s", text);
}

static void finishUnitScalePolicy(bool keep) {
    if (unitScaleChosen && !keep) {
        if (unitScaleAdded) unitScaleChosen->removeProperty("display-scale");
        if (unitRotationAdded) unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);
    unitScaleAdded = false;
    unitRotationAdded = false;
}

static bool publishOrMatchWord(IORegistryEntry *entry, const char *key,
                               uint32_t value, bool &added) {
    OSObject *previous = entry->getProperty(key);
    if (previous) {
        OSData *data = OSDynamicCast(OSData, previous);
        uint32_t word = 0;
        if (data && data->getLength() == sizeof(word)) {
            memcpy(&word, data->getBytesNoCopy(), sizeof(word));
            if (word == value) return true;
        }
        OSData *replacement = OSData::withBytes(&value, sizeof(value));
        bool result = replacement && entry->setProperty(key, replacement);
        OSSafeReleaseNULL(replacement);
        return result;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    bool result = data && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    added = result;
    return result;
}

// Minimal strong hooks for the linked AppleKeyStoreState component. The
// component is state-only here: aks=1 makes it answer the unlock/no-passcode
// queries, and offline-key-events=1 asks the board glue to publish it.
extern "C" {
void native_keyevents_open_refused(void) {
    uint32_t n = __atomic_add_fetch(&mojitoAksRefused, 1u, __ATOMIC_RELAXED);
    if (n <= 3) report("MOJITO_AKS open refused count=%u\n", n);
}

bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}

uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) ||
            value > 7) value = 0;
        cached = (int)value;
    }
    return (uint32_t)cached;
}

size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    if (!out || capacity < 8) return 0;
    IORegistryEntry *chosen =
        IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen
        ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"))
        : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes =
            static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) {
            out[i] = bytes[i];
            nonzero |= bytes[i] != 0;
        }
        if (nonzero) n = id->getLength();
    }
    OSSafeReleaseNULL(chosen);
    return n;
}

void native_aks_opened(void) {
    uint32_t n = __atomic_add_fetch(&mojitoAksOpens, 1u, __ATOMIC_RELAXED);
    if (n <= 3) report("MOJITO_AKS opened=%u\n", n);
}

void native_aks_call(uint32_t selector, int32_t result) {
    __atomic_add_fetch(&mojitoAksCalls, 1u, __ATOMIC_RELAXED);
    if (result != 0) {
        static volatile int firstErrorLogged;
        if (!__atomic_exchange_n(&firstErrorLogged, 1, __ATOMIC_RELAXED)) {
            report("MOJITO_AKS first-error selector=%u result=%d\n",
                   selector, result);
        }
    }
}

void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}

int native_aks_per_user_not_found(void) {
    unsigned value = 0;
    if (PE_parse_boot_argn("aks-user-notfound", &value, sizeof(value))) {
        return value != 0;
    }
    return 0;
}

int native_aks_soft_screen_lock(void) {
    unsigned value = 0;
    if (PE_parse_boot_argn("aks-screen-lock", &value, sizeof(value))) {
        return value != 0;
    }
    return 0;
}
}

static void displaySummary(bool started) {
    report("MOJITO_DISPLAY SUMMARY A video_ok=%u base=%llx w=%llu h=%llu stride=%llu depth=%llu rot=%u vdisp=%llu off=%llu len=%llu\n",
           observedVideoOk,
           (unsigned long long)observedVideoBase,
           (unsigned long long)observedVideoWidth,
           (unsigned long long)observedVideoHeight,
           (unsigned long long)observedVideoRowBytes,
           (unsigned long long)observedVideoDepth,
           (unsigned long long)observedVideoRotate,
           (unsigned long long)observedVideoDisplay,
           (unsigned long long)observedVideoOffset,
           (unsigned long long)observedVideoLength);
    report("MOJITO_DISPLAY SUMMARY B isurf=%u dtmode=%u dtpresent=%u dtatt=%u nubstart=%u attach=%u start=%u map=%u mw=%u mh=%u mapbytes=%llu pa=%llx\n",
           observedIoSurfaceFound, observedDtMode, observedDtPresent, observedDtAttached,
           observedNubStarted, observedAttached, started,
           observedMappingResult, observedMappingWidth, observedMappingHeight,
           (unsigned long long)observedMappingBytes,
           (unsigned long long)observedMappingPhysical);
    report("MOJITO_DISPLAY SUMMARY C scale_state=%u scale=%u chosen_existed=%u chosen_created=%u cache=0x%x\n",
           observedUnitScaleState, observedUnitScaleActual,
           observedChosenExisted, observedChosenCreated, observedMapCache);
}

static void displaySummaryAndHold(bool started) {
    displaySummary(started);
    unsigned hold = 0;
    if (!PE_parse_boot_argn("mojito-display-hold", &hold, sizeof(hold)) ||
        hold == 0) return;
    if (hold > 60) hold = 60;
    for (unsigned i = 0; i < hold; ++i) {
        IOSleep(1000);
        report("MOJITO_DISPLAY HOLD %u/%u\n", i + 1, hold);
        displaySummary(started);
    }
}

static bool videoQualified(PE_Video &video) {
    int status = PE_current_console(&video);
    report("MOJITO_DISPLAY video status=%d base=%llx width=%llu height=%llu stride=%llu depth=%llu rotate=%u display=%llu offset=%llu length=%llu\n",
           status, (unsigned long long)video.v_baseAddr,
           (unsigned long long)video.v_width, (unsigned long long)video.v_height,
           (unsigned long long)video.v_rowBytes, (unsigned long long)video.v_depth,
           (unsigned)video.v_rotate, (unsigned long long)video.v_display,
           (unsigned long long)video.v_offset, (unsigned long long)video.v_length);
    observedVideoBase = video.v_baseAddr;
    observedVideoWidth = video.v_width;
    observedVideoHeight = video.v_height;
    observedVideoRowBytes = video.v_rowBytes;
    observedVideoDepth = video.v_depth;
    observedVideoRotate = video.v_rotate;
    observedVideoDisplay = video.v_display;
    observedVideoOffset = video.v_offset;
    observedVideoLength = video.v_length;
    observedVideoOk = status == 0 && video.v_baseAddr != 0 && video.v_width != 0 &&
           video.v_height != 0 && video.v_depth == 32 && video.v_rotate == 0 &&
           video.v_width <= 16384 && video.v_height <= 16384 &&
           (uint64_t)video.v_rowBytes >= (uint64_t)video.v_width * 4 &&
           (uint64_t)video.v_rowBytes <= (~0ULL / (uint64_t)video.v_height);
    return observedVideoOk;
}

extern "C" unsigned mojito_fb_scale_factor(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned v = 1;
        PE_parse_boot_argn("mojito-fb-scale", &v, sizeof(v));
        cached = (v == 2u) ? 2 : 1;
    }
    return (unsigned)cached;
}

extern "C" {
volatile uint32_t mojito_fb_frames = 0;
volatile uint32_t mojito_fb_last_us = 0;
volatile uint32_t mojito_fb_last_kb = 0;
volatile uint32_t mojito_fb_scale_active = 1;
}

extern "C" unsigned native_legacy_gop_console_reserve_rows(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned gopConsole = 0;
        cached = (PE_parse_boot_argn("elden-gop-console", &gopConsole,
                                     sizeof(gopConsole)) && gopConsole) ? 360 : 0;
    }
    return (unsigned)cached;
}

extern "C" unsigned native_legacy_fb_cache_mode(void) {
    unsigned requested = 0;
    PE_parse_boot_argn("fbwc", &requested, sizeof(requested));
    PE_Video video = {};
    bool videoOK = videoQualified(video);
    unsigned mode = (requested == 1 && videoOK) ? 2u : 1u;
    report("MOJITO_DISPLAY fb_cache_mode requested=%u video=%u mode=%u\n",
           requested, videoOK, mode);
    return mode;
}

static const OSMetaClass *metaClassNamed(const char *name) {
    const OSSymbol *symbol = OSSymbol::withCString(name);
    const OSMetaClass *meta =
        symbol ? OSMetaClass::getMetaClassWithName(symbol) : nullptr;
    OSSafeReleaseNULL(symbol);
    return meta;
}

static void softwareAesProbeBlocking(void) {
    kern_return_t loaded = OSKextLoadKextWithIdentifier(
        "com.apple.iokit.IOCryptoAcceleratorFamily");
    const OSMetaClass *parentMeta = metaClassNamed("IOAESAccelerator");
    report("MOJITO_AES load=%d parent=%p\n", (int)loaded,
           (const void *)parentMeta);
    if (!parentMeta) {
        report("MOJITO_AES parent IOAESAccelerator missing\n");
        return;
    }
    if (!metaClassNamed("NativeAES")) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {
            report("MOJITO_AES preModLoad failed\n");
            return;
        }
        native_aes_static_init();
        kern_return_t status = OSMetaClass::postModLoad(handle);
        report("MOJITO_AES postModLoad status=%d\n", (int)status);
        if (status) return;
        if (!metaClassNamed("NativeAES")) {
            report("MOJITO_AES metaclass missing after postModLoad\n");
            return;
        }
    }
    OSObject *object = OSMetaClass::allocClassWithName("NativeAES");
    IOService *aes = OSDynamicCast(IOService, object);
    IOService *parent = IOService::getResourceService();
    if (!aes || !parent) {
        OSSafeReleaseNULL(object);
        report("MOJITO_AES allocate/parent failed\n");
        return;
    }
    bool init = aes->init();
    bool attach = init && aes->attach(parent);
    bool started = attach && aes->start(parent);
    report("MOJITO_AES init=%u attach=%u started=%u\n",
           init, attach, started);
    if (!started && attach) aes->detach(parent);
    aes->release();
}

static void appleKeyStoreProbeBlocking(void) {
    unsigned events = 0, original = 0;
    if (!PE_parse_boot_argn("offline-key-events", &events, sizeof(events)) ||
        events != 1) {
        report("MOJITO_AKS offline-key-events not set\n");
        return;
    }
    if (!native_aks_state_enabled()) {
        report("MOJITO_AKS aks not enabled\n");
        return;
    }
    PE_parse_boot_argn("offline-keystore", &original, sizeof(original));
    if (original) {
        report("MOJITO_AKS original keystore requested; owned state service skipped\n");
        return;
    }
    if (metaClassNamed("AppleKeyStore")) {
        report("MOJITO_AKS AppleKeyStore class already present\n");
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        report("MOJITO_AKS preModLoad failed\n");
        return;
    }
    native_keyevents_static_init();
    kern_return_t status = OSMetaClass::postModLoad(handle);
    report("MOJITO_AKS postModLoad status=%d\n", (int)status);
    if (status) return;
    IOService *service = native_keyevents_allocate();
    IOService *parent = IOService::getResourceService();
    if (!service || !parent) {
        OSSafeReleaseNULL(service);
        report("MOJITO_AKS allocate/parent failed\n");
        return;
    }
    bool init = service->init();
    bool attach = init && service->attach(parent);
    bool started = attach && service->start(parent);
    report("MOJITO_AKS init=%u attach=%u started=%u\n",
           init, attach, started);
    if (!started && attach) service->detach(parent);
    service->release();
}

extern "C" {
char mojito_cpufreq_status[96] = "off";
char mojito_dpu_status[112] = "off";
volatile uint32_t mojito_dpu_flips = 0;
volatile uint32_t mojito_dpu_latch_us = 0;
volatile uint32_t mojito_dpu_clean_us = 0;
extern volatile uint32_t armcpu_smp_running;
}

// SM8750 (sun) ARM SCMI Performance Protocol (0x13) via CPUCP mailbox + FastChannels.
// Verified against Y900 live FDT and Y900 BOOT.BIN PianoThermal:
//   scmi-shmem@0 = 0x17b4e000 (polling channel, status @ +0x04, flags @ +0x10,
//                              len @ +0x14, hdr @ +0x18, payload @ +0x1c)
//   cpucp-v2 TX  = 0x17830000 (doorbell write 1 @ +0x104)
//   SCMI Perf v4.0 uses level_indexing_mode (domain attr bit 25 -> word[4] level_index)
//   and FastChannels (PERF_DESCRIBE_FASTCHANNEL msg 0x0b for LEVEL_SET=7 / LEVEL_GET=8).
// Gated by boot-arg mojito-cpufreq=<0|1|2|3>:
//   0 = disabled, 1 = read-only query, 2 = boost ~82% max, 3 = boost 100% max.
struct ScmiFastChannel {
    IOMemoryMap *chanMap;
    IOMemoryMap *dbMap;
    volatile uint32_t *chanReg;
    volatile uint8_t *dbReg;
    uint32_t dbWidth;
    uint64_t dbSet;
    uint64_t dbPreserve;
    bool hasDb;
};

static void scmiFcRelease(ScmiFastChannel &fc) {
    OSSafeReleaseNULL(fc.chanMap);
    OSSafeReleaseNULL(fc.dbMap);
    fc.chanReg = nullptr;
    fc.dbReg = nullptr;
    fc.hasDb = false;
}

static uintptr_t scmiMapMmioOffset(uint64_t phys, IOMemoryMap *&mapOut) {
    mapOut = nullptr;
    if (!phys) return 0;
    const uint64_t pageBase = phys & ~0xfffULL;
    const uint64_t pageOff = phys & 0xfffULL;
    IODeviceMemory *mem = IODeviceMemory::withRange(pageBase, 0x1000ULL);
    if (!mem) return 0;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    OSSafeReleaseNULL(mem);
    if (!m || !m->getVirtualAddress()) {
        OSSafeReleaseNULL(m);
        return 0;
    }
    mapOut = m;
    return (uintptr_t)m->getVirtualAddress() + (uintptr_t)pageOff;
}

static int scmiPerfCall(volatile uint32_t *shmem, volatile uint32_t *doorbell,
                        uint32_t &token, uint32_t msgId,
                        const uint32_t *txWords, uint32_t txCount,
                        uint32_t *rxWords, uint32_t rxCap, uint32_t &rxOut) {
    rxOut = 0;
    uint32_t waitUs = 0;
    while ((shmem[1] & 1u) == 0u) {
        if (waitUs >= 5000u) return -100;
        IODelay(10);
        waitUs += 10u;
    }
    const uint32_t seq = (token++) & 0x3ffu;
    const uint32_t hdr = (seq << 18) | (0x13u << 10) | (msgId & 0xffu);
    shmem[1] = 0u; /* channel busy */
    shmem[4] = 0u; /* flags = polling */
    shmem[5] = 4u + txCount * 4u;
    shmem[6] = hdr;
    for (uint32_t i = 0; i < txCount; ++i) shmem[7u + i] = txWords[i];
    __asm__ volatile("dsb sy" ::: "memory");
    doorbell[0x104u / 4u] = 1u;
    __asm__ volatile("dsb sy" ::: "memory");

    waitUs = 0;
    while ((shmem[1] & 1u) == 0u) {
        if (waitUs >= 10000u) return -101;
        IODelay(10);
        waitUs += 10u;
    }
    if (shmem[1] & 2u) return -102; /* channel error */
    if (shmem[6] != hdr) return -103;
    const uint32_t len = shmem[5];
    if (len < 8u) return -104;
    const int32_t status = static_cast<int32_t>(shmem[7]);
    uint32_t words = (len - 8u) / 4u;
    if (words > rxCap) words = rxCap;
    for (uint32_t i = 0; i < words; ++i) rxWords[i] = shmem[8u + i];
    rxOut = words;
    return status;
}

static bool scmiDescribeFastChannel(volatile uint32_t *shmem, volatile uint32_t *db,
                                    uint32_t &token, uint32_t domain, uint32_t msgId,
                                    ScmiFastChannel &fc) {
    fc = {};
    uint32_t rx[16], rxN = 0;
    if (scmiPerfCall(shmem, db, token, 2u, &msgId, 1u, rx, 4u, rxN) != 0 || rxN < 1u)
        return false;
    uint32_t tx[2] = {domain, msgId};
    if (scmiPerfCall(shmem, db, token, 0x0bu, tx, 2u, rx, 16u, rxN) != 0 || rxN < 5u)
        return false;
    if (rx[4] != 4u) return false;
    const uint64_t chanAddr = (uint64_t)rx[2] | ((uint64_t)rx[3] << 32);
    uintptr_t chanVa = scmiMapMmioOffset(chanAddr, fc.chanMap);
    if (!chanVa) return false;
    fc.chanReg = reinterpret_cast<volatile uint32_t *>(chanVa);
    if (rx[0] & 1u) {
        if (rxN < 11u) {
            scmiFcRelease(fc);
            return false;
        }
        const uint64_t dbAddr = (uint64_t)rx[5] | ((uint64_t)rx[6] << 32);
        uintptr_t dbVa = scmiMapMmioOffset(dbAddr, fc.dbMap);
        if (!dbVa) {
            scmiFcRelease(fc);
            return false;
        }
        fc.dbReg = reinterpret_cast<volatile uint8_t *>(dbVa);
        fc.dbWidth = 1u << ((rx[0] >> 1) & 3u);
        fc.dbSet = (uint64_t)rx[7] | ((uint64_t)rx[8] << 32);
        fc.dbPreserve = (uint64_t)rx[9] | ((uint64_t)rx[10] << 32);
        fc.hasDb = true;
    }
    return true;
}

static void scmiFcWrite(const ScmiFastChannel &fc, uint32_t value) {
    *fc.chanReg = value;
    __asm__ volatile("dsb sy" ::: "memory");
    if (!fc.hasDb || !fc.dbReg) return;
    if (fc.dbWidth == 1u) {
        uint8_t cur = fc.dbPreserve ? (*fc.dbReg & (uint8_t)fc.dbPreserve) : 0u;
        *fc.dbReg = (uint8_t)(cur | (uint8_t)fc.dbSet);
    } else if (fc.dbWidth == 2u) {
        volatile uint16_t *r = reinterpret_cast<volatile uint16_t *>(fc.dbReg);
        uint16_t cur = fc.dbPreserve ? (*r & (uint16_t)fc.dbPreserve) : 0u;
        *r = (uint16_t)(cur | (uint16_t)fc.dbSet);
    } else if (fc.dbWidth == 4u) {
        volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(fc.dbReg);
        uint32_t cur = fc.dbPreserve ? (*r & (uint32_t)fc.dbPreserve) : 0u;
        *r = (uint32_t)(cur | (uint32_t)fc.dbSet);
    } else if (fc.dbWidth == 8u) {
        volatile uint64_t *r = reinterpret_cast<volatile uint64_t *>(fc.dbReg);
        uint64_t cur = fc.dbPreserve ? (*r & fc.dbPreserve) : 0u;
        *r = cur | fc.dbSet;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct ScmiOpp {
    uint32_t freqKhz;
    uint32_t cmdVal;
};

static uint32_t scmiLookupKhz(const ScmiOpp *opps, uint32_t count, uint32_t raw) {
    for (uint32_t i = 0; i < count; ++i) {
        if (opps[i].cmdVal == raw) return opps[i].freqKhz;
    }
    return raw;
}

static void mojitoCpuFreqBoost(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("mojito-cpufreq", &mode, sizeof(mode)) || mode == 0u) return;

    IODeviceMemory *shmMem = IODeviceMemory::withRange(0x17b4e000ULL, 0x1000ULL);
    IODeviceMemory *dbMem = IODeviceMemory::withRange(0x17830000ULL, 0x1000ULL);
    IOMemoryMap *shmMap = shmMem ? shmMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(shmMem);
    OSSafeReleaseNULL(dbMem);
    if (!shmMap || !dbMap) {
        snprintf(mojito_cpufreq_status, sizeof(mojito_cpufreq_status), "map-err");
        OSSafeReleaseNULL(shmMap);
        OSSafeReleaseNULL(dbMap);
        return;
    }

    volatile uint32_t *shmem = reinterpret_cast<volatile uint32_t *>(shmMap->getVirtualAddress());
    volatile uint32_t *db = reinterpret_cast<volatile uint32_t *>(dbMap->getVirtualAddress());
    uint32_t token = 1, rx[120], rxN = 0;
    int rc = scmiPerfCall(shmem, db, token, 0u, nullptr, 0u, rx, 4u, rxN);
    if (rc != 0 || rxN < 1u) {
        snprintf(mojito_cpufreq_status, sizeof(mojito_cpufreq_status), "ver-err:%d", rc);
        report("MOJITO_CPUFREQ SCMI version failed rc=%d\n", rc);
        OSSafeReleaseNULL(shmMap);
        OSSafeReleaseNULL(dbMap);
        return;
    }
    const uint32_t ver = rx[0];
    const uint32_t stride = (ver >= 0x40000u) ? 5u : 3u;
    rc = scmiPerfCall(shmem, db, token, 1u, nullptr, 0u, rx, 4u, rxN);
    uint32_t domains = (rc == 0 && rxN >= 1u) ? (rx[0] & 0xffffu) : 0u;
    if (domains > 2u) domains = 2u;

    uint32_t beforeKhz[2] = {0, 0}, afterKhz[2] = {0, 0}, maxKhz[2] = {0, 0};
    uint32_t fcMask = 0;
    for (uint32_t d = 0; d < domains; ++d) {
        uint32_t domAttr = 0;
        if (scmiPerfCall(shmem, db, token, 3u, &d, 1u, rx, 8u, rxN) == 0 && rxN >= 1u)
            domAttr = rx[0];
        const bool levelIdxMode = (ver >= 0x40000u) && (((domAttr >> 25) & 1u) != 0u);
        const bool hasFcAttr = (((domAttr >> 27) & 1u) != 0u);
        if (levelIdxMode) fcMask |= (1u << (4u + d));

        ScmiOpp opps[64];
        uint32_t count = 0, idx = 0;
        for (unsigned page = 0; page < 16u && count < 64u; ++page) {
            uint32_t tx[2] = {d, idx};
            if (scmiPerfCall(shmem, db, token, 4u, tx, 2u, rx, 120u, rxN) != 0 || rxN < 1u) break;
            const uint32_t got = rx[0] & 0xfffu;
            const uint32_t rem = rx[0] >> 16;
            if (got == 0u) break;
            for (uint32_t k = 0; k < got && count < 64u; ++k) {
                const uint32_t off = 1u + k * stride;
                if (off >= rxN) break;
                const uint32_t perfVal = rx[off];
                const uint32_t indFreq = (ver >= 0x40000u && off + 3u < rxN && rx[off + 3u] != 0u)
                    ? rx[off + 3u] : perfVal;
                const uint32_t cmdVal = (levelIdxMode && off + 4u < rxN) ? rx[off + 4u] : perfVal;
                uint32_t pos = count++;
                while (pos > 0u && opps[pos - 1u].freqKhz > indFreq) {
                    opps[pos] = opps[pos - 1u];
                    --pos;
                }
                opps[pos].freqKhz = indFreq;
                opps[pos].cmdVal = cmdVal;
            }
            idx += got;
            if (rem == 0u) break;
        }

        ScmiFastChannel fcGet = {}, fcSet = {};
        const bool haveFcGet = hasFcAttr && scmiDescribeFastChannel(shmem, db, token, d, 8u, fcGet);
        const bool haveFcSet = hasFcAttr && scmiDescribeFastChannel(shmem, db, token, d, 7u, fcSet);
        if (haveFcSet) fcMask |= (1u << d);
        if (haveFcGet) fcMask |= (1u << (2u + d));

        uint32_t beforeRaw = 0;
        if (haveFcGet) {
            beforeRaw = *fcGet.chanReg;
        } else if (scmiPerfCall(shmem, db, token, 8u, &d, 1u, rx, 2u, rxN) == 0 && rxN >= 1u) {
            beforeRaw = rx[0];
        }
        beforeKhz[d] = scmiLookupKhz(opps, count, beforeRaw);
        afterKhz[d] = beforeKhz[d];

        if (count > 0u) {
            maxKhz[d] = opps[count - 1u].freqKhz;
            if (mode >= 2u) {
                uint32_t pick = (mode >= 3u) ? (count - 1u) : (((count - 1u) * 82u) / 100u);
                if (pick >= count) pick = count - 1u;
                uint32_t afterRaw = beforeRaw;
                int setRc = -1;
                uint32_t triedCmd = opps[pick].cmdVal;
                /* If the top turbo OPP is thermal/boost-gated by CPUCP (observed on
                 * SM8750 P-cluster d1), step down up to 5 OPPs until frequency rises. */
                for (uint32_t step = 0u; step < 6u && pick >= step; ++step) {
                    const uint32_t curPick = pick - step;
                    triedCmd = opps[curPick].cmdVal;
                    if (haveFcSet) {
                        scmiFcWrite(fcSet, triedCmd);
                        setRc = 0;
                    } else {
                        uint32_t tx[2] = {d, triedCmd};
                        setRc = scmiPerfCall(shmem, db, token, 7u, tx, 2u, rx, 2u, rxN);
                    }
                    IODelay(5000);
                    if (haveFcGet) {
                        afterRaw = *fcGet.chanReg;
                    } else if (scmiPerfCall(shmem, db, token, 8u, &d, 1u, rx, 2u, rxN) == 0 && rxN >= 1u) {
                        afterRaw = rx[0];
                    }
                    afterKhz[d] = scmiLookupKhz(opps, count, afterRaw);
                    if (afterKhz[d] > beforeKhz[d] || afterKhz[d] >= opps[curPick].freqKhz) break;
                }
                report("MOJITO_CPUFREQ d%u attr=%x lvl=%u fc=%u/%u idx=%u before=%u(%u) cmd=%u set=%d after=%u(%u) max=%u\n",
                       d, domAttr, count, haveFcSet, haveFcGet, levelIdxMode,
                       beforeRaw, beforeKhz[d], triedCmd,
                       setRc, afterRaw, afterKhz[d], maxKhz[d]);
            }
        }
        scmiFcRelease(fcGet);
        scmiFcRelease(fcSet);
    }
    snprintf(mojito_cpufreq_status, sizeof(mojito_cpufreq_status),
             "v%x f%x d0:%u->%u d1:%u->%u",
             ver, fcMask, beforeKhz[0] / 1000u, afterKhz[0] / 1000u,
             beforeKhz[1] / 1000u, afterKhz[1] / 1000u);
    report("MOJITO_CPUFREQ %s\n", mojito_cpufreq_status);
    OSSafeReleaseNULL(shmMap);
    OSSafeReleaseNULL(dbMap);
}

static void cryptoWorker(void *, wait_result_t) {
    softwareAesProbeBlocking();
    appleKeyStoreProbeBlocking();
    /* Wait up to 3 s for secondary Oryon P-cores (cpu6..7) to finish PSCI
     * bring-up before programming CPUCP FastChannels so d1 accepts boost. */
    for (unsigned i = 0u; i < 60u && armcpu_smp_running < 7u; ++i) {
        IOSleep(50);
    }
    IOSleep(100);
    mojitoCpuFreqBoost();
    thread_terminate(current_thread());
}

static void startCryptoWorkerOnce(void) {
    if (cryptoWorkerStarted) return;
    cryptoWorkerStarted = true;
    thread_t thread = nullptr;
    if (kernel_thread_start(cryptoWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        report("MOJITO_DISPLAY crypto worker creation failed\n");
    }
}

static bool originalClassQualified() {
    const OSSymbol *name = OSSymbol::withCString("IOMobileFramebufferLegacy");
    const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    report("MOJITO_DISPLAY metaclass found=%p bound=%p size=%u\n",
           (const void *)meta, (const void *)&IOMobileFramebufferLegacy::gMetaClass,
           meta ? (unsigned)meta->getClassSize() : 0u);
    if (!meta || meta != &IOMobileFramebufferLegacy::gMetaClass ||
        meta->getClassSize() != 0x18a0) return false;
    const char *chain[] = {
        "IOMobileFramebufferLegacy", "IOMobileFramebufferService",
        "IOMobileFramebuffer", "IOService"
    };
    for (const char *expected : chain) {
        const char *actual = meta ? meta->getClassName() : "none";
        if (!meta || !actual || strcmp(actual, expected) != 0) {
            report("MOJITO_DISPLAY metaclass mismatch expected=%s actual=%s\n",
                   expected, actual ? actual : "none");
            return false;
        }
        meta = meta->getSuperClass();
    }
    return true;
}

extern "C" void native_legacy_display_probe(void) {
    // The vfsinit load probe and the optional user-client probe both reach this
    // boot-thread entry. Run the class constructors only once.
    if (stage != 0) return;
    stage = 1;
    PE_Video video = {};
    bool videoOK = videoQualified(video);
    bool metaOK = originalClassQualified();
    report("MOJITO_DISPLAY probe video=%u original=%u stage=%u\n", videoOK, metaOK, stage);
    if (!videoOK || !metaOK) return;

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        report("MOJITO_DISPLAY preModLoad failed\n");
        return;
    }
    native_legacy_display_static_init();
    kern_return_t metaStatus = OSMetaClass::postModLoad(handle);
    report("MOJITO_DISPLAY postModLoad status=%d\n", (int)metaStatus);
    if (metaStatus) return;

    IOService *display = native_legacy_display_allocate();
    if (!display) {
        report("MOJITO_DISPLAY allocate failed\n");
        return;
    }
    bool castOK = display->metaCast("IOMobileFramebufferLegacy") &&
                  display->metaCast("IOMobileFramebuffer") &&
                  display->metaCast("IOService");
    bool initOK = castOK && display->init();
    report("MOJITO_DISPLAY allocated=%p cast=%u init=%u size=%u\n",
           (void *)display, castOK, initOK,
           (unsigned)display->getMetaClass()->getClassSize());
    if (!initOK) {
        display->release();
        return;
    }

    unsigned phase = 1;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    if (phase == 2 || phase == 3 || phase == 4) {
        // The actual IOSurface root matches the real IOBSD resource published
        // by bsd_autoconf. Retain this object until that lifecycle boundary.
        pendingLegacyDisplay = display;
        stage = 2;
        report("MOJITO_DISPLAY pending registration phase=%u\n", phase);
        return;
    }
    display->release();
    report("MOJITO_DISPLAY phase=%u not deferred; released\n", phase);
}

extern "C" void native_legacy_display_late_probe(void) {
    startCryptoWorkerOnce();
    IOService *display = pendingLegacyDisplay;
    if (!display) {
        unsigned legacyRegister = 0;
        if (stage == 0 &&
            PE_parse_boot_argn("offline-legacy-register", &legacyRegister,
                               sizeof(legacyRegister)) &&
            legacyRegister) {
            report("MOJITO_DISPLAY early probe did not run; retrying at late probe\n");
            native_legacy_display_probe();
        }
        display = pendingLegacyDisplay;
        if (!display) return;
    }
    PE_Video video = {};
    bool videoOK = videoQualified(video);
    report("MOJITO_DISPLAY late probe display=%p stage=%u video=%u\n",
           (void *)display, stage, videoOK);
    if (!videoOK) {
        displaySummaryAndHold(false);
        return;
    }

    kern_return_t surfaceStatus =
        OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching = OSDictionary::withCapacity(1);
    OSString *name1 = OSString::withCString("IOCoreSurfaceRoot");
    OSString *name2 = OSString::withCString("IOSurfaceRoot");
    const OSObject *names[2] = { name1, name2 };
    OSArray *list = (name1 && name2) ? OSArray::withObjects(names, 2) : nullptr;
    if (!matching || !list || !matching->setObject(gIONameMatchKey, list)) {
        OSSafeReleaseNULL(matching);
        report("MOJITO_DISPLAY IOSurface match dictionary failed\n");
    }
    OSSafeReleaseNULL(list);
    OSSafeReleaseNULL(name1);
    OSSafeReleaseNULL(name2);
    IOService *surface = matching
        ? IOService::waitForMatchingService(matching, 5000000000ULL)
        : nullptr;
    bool surfaceFound = surface != nullptr;
    observedIoSurfaceFound = surfaceFound;
    report("MOJITO_DISPLAY IOSurface status=%d found=%u\n",
           (int)surfaceStatus, surfaceFound);
    OSSafeReleaseNULL(surface);
    OSSafeReleaseNULL(matching);
    if (!surfaceFound) {
        pendingLegacyDisplay = nullptr;
        display->release();
        displaySummaryAndHold(false);
        return;
    }

    IOService *nub = new IOService;
    IOService *parent = IOService::getResourceService();
    IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    observedDtMode = dtParent ? 1u : 0u;
    if (!dtParent) {
        // Some minimal Mojito device trees do not publish /arm-io. Attach the
        // display nub to the IODT root instead, so it still has a real device
        // tree path and the display-subsystem property.
        dtParent = IORegistryEntry::fromPath("/", gIODTPlane);
        if (dtParent) observedDtMode = 2u;
    }
    observedDtPresent = dtParent != nullptr;
    IOMemoryDescriptor *memory = nullptr;
    unsigned fbCache = native_legacy_fb_cache_mode();
    if (fbCache == 2) {
        IOAddressRange range = {
            video.v_baseAddr,
            (uint64_t)video.v_rowBytes * (uint64_t)video.v_height
        };
        IOOptionBits options =
            (IOOptionBits)kIOMemoryTypePhysical64 |
            (IOOptionBits)kIODirectionInOut |
            ((IOOptionBits)kIOWriteCombineCache <<
                (unsigned)kIOMemoryBufferCacheShift);
        memory = IOMemoryDescriptor::withOptions(
            &range, 1, 0, nullptr, options);
    } else {
        memory = IODeviceMemory::withRange(
            video.v_baseAddr,
            (uint64_t)video.v_rowBytes * (uint64_t)video.v_height);
    }
    OSArray *ranges = OSArray::withCapacity(1);
    bool nubAttached = false, nubStarted = false, dtAttached = false;
    bool attached = false, started = false;
    SInt32 score = -1;

    if (nub && parent && memory && ranges && nub->init() &&
        ranges->setObject(memory)) {
        nub->setDeviceMemory(ranges);
        nub->setName("NativeGOPFramebuffer");
        nubAttached = nub->attach(parent);
        if (nubAttached) nubStarted = nub->start(parent);

        const char type[] = "display-subsystem";
        OSData *data = OSData::withBytes(type, sizeof(type));
        bool typeSet = false;
        if (nubStarted && data) {
            typeSet = nub->setProperty("device_type", data);
        }
        if (nubStarted && dtParent && typeSet) {
            nub->setName("gop-display", gIODTPlane);
            dtAttached = nub->attachToParent(dtParent, gIODTPlane);
        }
        OSSafeReleaseNULL(data);

        // Require the real /arm-io node when the DT is present, as on sheng.
        // If this platform does not publish /arm-io, still let the provider
        // probe the already-started memory resource even if a root attach
        // attempt fails.
        bool dtReady = dtAttached || observedDtMode != 1u;
        if (nubStarted && dtReady &&
            display->probe(nub, &score) == display) {
            attached = display->attach(nub);
        }
        report("MOJITO_DISPLAY nub=%p parent=%p dt=%p nubAttach=%u nubStart=%u dtAttach=%u score=%d attached=%u\n",
               (void *)nub, (void *)parent, (void *)dtParent,
               nubAttached, nubStarted, dtAttached, (int)score, attached);
        observedDtAttached = dtAttached;
        observedNubStarted = nubStarted;
        observedAttached = attached;
        if (attached) {
            activeDisplay = display;
            stage = 3;
            started = display->start(nub);
            report("MOJITO_DISPLAY start=%u stage=%u\n", started, stage);
            if (started) {
                finishUnitScalePolicy(true);
                pendingLegacyDisplay = nullptr;
                OSSafeReleaseNULL(ranges);
                OSSafeReleaseNULL(memory);
                OSSafeReleaseNULL(dtParent);
                report("MOJITO_DISPLAY READY display=%p stage=%u\n",
                       (void *)display, stage);
                if (&mojito_touch_probe) mojito_touch_probe();
                mojito_gpu_start();
                displaySummaryAndHold(true);
                return;
            }
            activeDisplay = nullptr;
        }
    } else {
        report("MOJITO_DISPLAY nub setup failed nub=%p parent=%p memory=%p ranges=%p\n",
               (void *)nub, (void *)parent, (void *)memory, (void *)ranges);
    }

    report("MOJITO_DISPLAY failed to start; cleaning up\n");
    finishUnitScalePolicy(false);
    if (attached) display->detach(nub);
    if (dtAttached && dtParent) nub->detachFromParent(dtParent, gIODTPlane);
    if (nubStarted && parent) nub->stop(parent);
    if (nubAttached && parent) nub->detach(parent);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(memory);
    OSSafeReleaseNULL(dtParent);
    OSSafeReleaseNULL(nub);
    pendingLegacyDisplay = nullptr;
    display->release();
    displaySummaryAndHold(false);
}

extern "C" {

bool native_legacy_gop_mapping_observed(IOService *display,
                                        IOMemoryMap *mapping,
                                        uint32_t width, uint32_t height) {
    PE_Video video = {};
    bool videoOk = videoQualified(video);
    unsigned reqScale = mojito_fb_scale_factor();
    unsigned effScale = (reqScale == 2u && (video.v_width & 1ULL) == 0ULL &&
                         (video.v_height & 1ULL) == 0ULL) ? 2u : 1u;
    mojito_fb_scale_active = effScale;
    bool good = display == activeDisplay && mapping && videoOk &&
        (uint64_t)width * effScale == video.v_width &&
        (uint64_t)height * effScale == video.v_height &&
        mapping->getVirtualAddress() != 0 &&
        mapping->getPhysicalAddress() == video.v_baseAddr &&
        mapping->getLength() >=
            (uint64_t)video.v_rowBytes * (uint64_t)video.v_height;
    observedMappingPhysical = mapping
        ? (uint64_t)mapping->getPhysicalAddress() : 0ULL;
    observedMappingBytes = mapping ? (uint64_t)mapping->getLength() : 0ULL;
    observedMapCache = mapping
        ? (unsigned)(mapping->getMapOptions() & kIOMapCacheMask) : 0u;
    observedMappingWidth = width;
    observedMappingHeight = height;
    observedMappingResult = good ? 1u : 0u;

    if (good) {
        unsigned enabled = 0;
        PE_parse_boot_argn("offline-legacy-unit-scale", &enabled,
                           sizeof(enabled));
        if (enabled) {
            if (observedUnitScaleState != 2u) observedUnitScaleState = 1u;
            unsigned phase = 0;
            PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
            report("MOJITO_DISPLAY unit-scale request=%u phase=%u\n",
                   enabled, phase);
            if (enabled < 1 || enabled > 3 || phase != 4 ||
                unitScaleChosen || video.v_rotate != 0) {
                report("MOJITO_DISPLAY unit-scale skipped (phase/rotation invalid)\n");
            } else {
                unitScaleChosen =
                    IORegistryEntry::fromPath("/chosen", gIODTPlane);
                if (unitScaleChosen) {
                    observedChosenExisted = true;
                } else {
                    // Mojito's minimal ODT may not publish /chosen. Create the
                    // standard node so the original display family can read
                    // display-scale/display-rotation.
                    IORegistryEntry *root =
                        IORegistryEntry::fromPath("/", gIODTPlane);
                    if (root) {
                        IORegistryEntry *created = new IORegistryEntry;
                        if (created && created->init()) {
                            created->setName("chosen", gIODTPlane);
                            if (created->attachToParent(root, gIODTPlane)) {
                                unitScaleChosen = created;
                                observedChosenCreated = true;
                            } else {
                                OSSafeReleaseNULL(created);
                            }
                        } else {
                            OSSafeReleaseNULL(created);
                        }
                        OSSafeReleaseNULL(root);
                    }
                }
                if (!unitScaleChosen ||
                    !publishOrMatchWord(unitScaleChosen, "display-scale",
                                        enabled, unitScaleAdded) ||
                    !publishOrMatchWord(unitScaleChosen, "display-rotation",
                                        video.v_rotate, unitRotationAdded)) {
                    finishUnitScalePolicy(false);
                    // The UI scale is a convenience policy, not a prerequisite
                    // for presenting the firmware framebuffer. Keep the GOP
                    // path working if the DT still refuses the node/properties.
                    report("MOJITO_DISPLAY unit-scale unavailable; continuing at native scale\n");
                } else {
                    OSData *scale = OSDynamicCast(
                        OSData, unitScaleChosen->getProperty("display-scale"));
                    OSData *rotation = OSDynamicCast(
                        OSData, unitScaleChosen->getProperty("display-rotation"));
                    uint32_t actualScale = 0, actualRotation = 0;
                    if (!scale || !rotation ||
                        scale->getLength() != sizeof(actualScale) ||
                        rotation->getLength() != sizeof(actualRotation)) {
                        finishUnitScalePolicy(false);
                        report("MOJITO_DISPLAY unit-scale properties malformed; continuing\n");
                    } else {
                        memcpy(&actualScale, scale->getBytesNoCopy(),
                               sizeof(actualScale));
                        memcpy(&actualRotation, rotation->getBytesNoCopy(),
                               sizeof(actualRotation));
                        observedUnitScaleActual = actualScale;
                        report("MOJITO_DISPLAY unit-scale=%u actual=%u rotation=%u\n",
                               enabled, actualScale, actualRotation);
                        if (actualScale != enabled ||
                            actualRotation != video.v_rotate) {
                            finishUnitScalePolicy(false);
                            observedUnitScaleState = 1u;
                            report("MOJITO_DISPLAY unit-scale mismatch; continuing\n");
                        } else {
                            observedUnitScaleState = 2u;
                        }
                    }
                }
            }
        }
    }
    if (good) qualifiedMapping = mapping;
    report("MOJITO_DISPLAY mapping=%u pa=%llx bytes=%llu width=%u height=%u cache=0x%x\n",
           good, mapping ? (unsigned long long)mapping->getPhysicalAddress() : 0ULL,
           mapping ? (unsigned long long)mapping->getLength() : 0ULL,
           width, height, observedMapCache);
    return good;
}

bool native_legacy_prepare_scanout(void) {
    if (!qualifiedMapping || ml_at_interrupt_context() ||
        !ml_get_interrupts_enabled()) return false;
    unsigned gopConsole = 0;
    if (PE_parse_boot_argn("elden-gop-console", &gopConsole,
                           sizeof(gopConsole)) && gopConsole) {
        // Keep the GOP text console for the diagnostic boot variant.
        return true;
    }
    if (!consoleReleased) {
        initialize_screen(nullptr, kPEReleaseScreen);
        consoleReleased = true;
        report("MOJITO_DISPLAY console released for graphics\n");
    }
    return true;
}

void native_legacy_registration_observed(IOService *display) {
    report("MOJITO_DISPLAY registered class=%s\n",
           display && display->getMetaClass()
               ? display->getMetaClass()->getClassName()
               : "none");
}

void native_legacy_client_enter(task_t, uint32_t type) {
    if (++clients <= 4) {
        report("MOJITO_DISPLAY client enter type=%u\n", type);
    }
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    if (clients <= 4) {
        report("MOJITO_DISPLAY client status=%x class=%s\n",
               (unsigned)status,
               client && client->getMetaClass()
                   ? client->getMetaClass()->getClassName()
                   : "none");
    }
}

void native_legacy_pm_observed(unsigned event, IOReturn status,
                               unsigned long ordinal) {
    static unsigned reports;
    if (++reports <= 8) {
        report("MOJITO_DISPLAY PM event=%u status=%x ordinal=%lu\n",
               event, (unsigned)status, ordinal);
    }
}

void native_legacy_swap_stage(unsigned) {
}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason,
                                            const void *, const void *) {
    static unsigned rejections;
    if (!accepted) ++rejections;
    if (++validations <= 3 || (!accepted && rejections <= 16)) {
        report("MOJITO_DISPLAY swap=%u accepted=%u reason=%u rej=%u\n",
               validations, accepted, reason, rejections);
    }
}

void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t format,
                                    uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t bytes) {
    static unsigned rejectedSurfaces;
    if (validations <= 3 || ++rejectedSurfaces <= 8) {
        report("MOJITO_DISPLAY rejected surface=%llux%llu format=%x planes=%u stride=%llu allocation=%llu bytes=%llu\n",
               (unsigned long long)w, (unsigned long long)h, format, planes,
               (unsigned long long)stride, (unsigned long long)allocation,
               (unsigned long long)bytes);
    }
}

void native_legacy_frame_observed(unsigned kind, uint64_t count,
                                  uint64_t minx, uint64_t miny,
                                  uint64_t maxx, uint64_t maxy) {
    if (++frames <= 3) {
        report("MOJITO_DISPLAY frame=%u kind=%u pixels=%llu bounds=%llu,%llu-%llu,%llu\n",
               frames, kind, (unsigned long long)count,
               (unsigned long long)minx, (unsigned long long)miny,
               (unsigned long long)maxx, (unsigned long long)maxy);
    }
}

void native_legacy_frame_colors_observed(const uint32_t *colors,
                                         const uint64_t *counts,
                                         uint64_t other) {
    if (frames <= 3 && colors && counts) {
        report("MOJITO_DISPLAY colors=%x/%llu,%x/%llu other=%llu\n",
               colors[0], (unsigned long long)counts[0],
               colors[1], (unsigned long long)counts[1],
               (unsigned long long)other);
    }
}

void native_legacy_transfer_observed(IOReturn status, const void *,
                                     uint64_t bytes) {
    if (++transfers <= 3 || status) {
        report("MOJITO_DISPLAY transfer=%u status=%x bytes=%llu\n",
               transfers, (unsigned)status, (unsigned long long)bytes);
    }
    if (status == kIOReturnSuccess) {
        hasPresented = true;
    } else if (consoleReleased && !hasPresented) {
        initialize_screen(nullptr, kPEAcquireScreen);
        consoleReleased = false;
        report("MOJITO_DISPLAY first transfer failed; text console restored\n");
    }
}

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    __atomic_add_fetch(&mojito_fb_frames, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&mojito_fb_last_us, (uint32_t)(ns / 1000ULL),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&mojito_fb_last_kb, (uint32_t)(bytes >> 10),
                     __ATOMIC_RELAXED);
    if (transfers < 3) {
        report("MOJITO_DISPLAY CPU copy bytes=%llu ticks=%llu us=%llu\n",
               (unsigned long long)bytes, (unsigned long long)ticks,
               (unsigned long long)(ns / 1000ULL));
    }
}

void native_legacy_retirement_observed(IOService *) {
    if (++retirements <= 3) {
        report("MOJITO_DISPLAY retired=%u\n", retirements);
    }
}

bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t,
                             uint32_t, uint32_t, uint32_t) {
    return false;
}

void native_legacy_gpu_fallback_observed(int status) {
    static unsigned fallbacks;
    if (++fallbacks <= 4) {
        report("MOJITO_DISPLAY unexpected GPU fallback=%d\n", status);
    }
}

void native_legacy_vsync_observed(unsigned event, unsigned hz) {
    static unsigned counts[6];
    if (event < 6 && ++counts[event] <= 1) {
        report("MOJITO_DISPLAY vsync event=%u hz=%u\n", event, hz);
    }
}

__attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot,
                                                           void *,
                                                           void *caller) {
    panic("MOJITO_DISPLAY unsupported backend slot=%u caller=%p stage=%u frames=%u transfers=%u",
          slot, caller, stage, frames, transfers);
}
}
