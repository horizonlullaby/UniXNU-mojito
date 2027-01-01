// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mojito GOP display lifecycle, adapted from UniXNU-sheng LegacyDisplayProbe.cpp
// and the Elden display glue. Only the firmware GOP framebuffer is used; no
// vendor display/GPU register writes are performed here.
#include "OriginalLegacyFramebufferABI.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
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
#include <sys/systm.h>
#include <stdarg.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
IOService *native_legacy_display_allocate(void);
kern_return_t OSKextLoadKextWithIdentifier(const char *);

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
bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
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
        if (!data || data->getLength() != sizeof(word)) return false;
        memcpy(&word, data->getBytesNoCopy(), sizeof(word));
        return word == value;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    bool result = data && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    added = result;
    return result;
}

static bool videoQualified(PE_Video &video) {
    int status = PE_current_console(&video);
    report("MOJITO_DISPLAY video status=%d base=%llx width=%llu height=%llu stride=%llu depth=%llu rotate=%u display=%llu offset=%llu length=%llu\n",
           status, (unsigned long long)video.v_baseAddr,
           (unsigned long long)video.v_width, (unsigned long long)video.v_height,
           (unsigned long long)video.v_rowBytes, (unsigned long long)video.v_depth,
           (unsigned)video.v_rotate, (unsigned long long)video.v_display,
           (unsigned long long)video.v_offset, (unsigned long long)video.v_length);
    return status == 0 && video.v_baseAddr != 0 && video.v_width != 0 &&
           video.v_height != 0 && video.v_depth == 32 && video.v_rotate == 0 &&
           video.v_width <= 16384 && video.v_height <= 16384 &&
           (uint64_t)video.v_rowBytes >= (uint64_t)video.v_width * 4 &&
           (uint64_t)video.v_rowBytes <= (~0ULL / (uint64_t)video.v_height);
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
    if (!videoOK) return;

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
    report("MOJITO_DISPLAY IOSurface status=%d found=%u\n",
           (int)surfaceStatus, surfaceFound);
    OSSafeReleaseNULL(surface);
    OSSafeReleaseNULL(matching);
    if (!surfaceFound) {
        pendingLegacyDisplay = nullptr;
        display->release();
        return;
    }

    IOService *nub = new IOService;
    IOService *parent = IOService::getResourceService();
    IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    IOMemoryDescriptor *memory = IODeviceMemory::withRange(
        video.v_baseAddr,
        (uint64_t)video.v_rowBytes * (uint64_t)video.v_height);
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
        if (nubStarted && dtParent && data &&
            nub->setProperty("device_type", data)) {
            nub->setName("gop-display", gIODTPlane);
            dtAttached = nub->attachToParent(dtParent, gIODTPlane);
        }
        OSSafeReleaseNULL(data);

        // Require the real /arm-io node when the DT is present, as on sheng.
        // If this platform does not publish /arm-io, still let the provider
        // probe the already-started memory resource.
        bool dtReady = dtAttached || !dtParent;
        if (nubStarted && dtReady &&
            display->probe(nub, &score) == display) {
            attached = display->attach(nub);
        }
        report("MOJITO_DISPLAY nub=%p parent=%p dt=%p nubAttach=%u nubStart=%u dtAttach=%u score=%d attached=%u\n",
               (void *)nub, (void *)parent, (void *)dtParent,
               nubAttached, nubStarted, dtAttached, (int)score, attached);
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
}

extern "C" {

bool native_legacy_gop_mapping_observed(IOService *display,
                                        IOMemoryMap *mapping,
                                        uint32_t width, uint32_t height) {
    PE_Video video = {};
    bool good = display == activeDisplay && mapping && videoQualified(video) &&
        width == video.v_width && height == video.v_height &&
        mapping->getVirtualAddress() != 0 &&
        mapping->getPhysicalAddress() == video.v_baseAddr &&
        mapping->getLength() >=
            (uint64_t)video.v_rowBytes * (uint64_t)video.v_height;

    if (good) {
        unsigned enabled = 0;
        PE_parse_boot_argn("offline-legacy-unit-scale", &enabled,
                           sizeof(enabled));
        if (enabled) {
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
                if (!unitScaleChosen ||
                    !publishOrMatchWord(unitScaleChosen, "display-scale",
                                        enabled, unitScaleAdded) ||
                    !publishOrMatchWord(unitScaleChosen, "display-rotation",
                                        video.v_rotate, unitRotationAdded)) {
                    finishUnitScalePolicy(false);
                    // The UI scale is a convenience policy, not a prerequisite
                    // for presenting the firmware framebuffer. Mojito's minimal
                    // DT may not publish /chosen; keep the GOP path working.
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
                        report("MOJITO_DISPLAY unit-scale=%u actual=%u rotation=%u\n",
                               enabled, actualScale, actualRotation);
                        if (actualScale != enabled ||
                            actualRotation != video.v_rotate) {
                            finishUnitScalePolicy(false);
                            report("MOJITO_DISPLAY unit-scale mismatch; continuing\n");
                        }
                    }
                }
            }
        }
    }
    if (good) qualifiedMapping = mapping;
    report("MOJITO_DISPLAY mapping=%u pa=%llx bytes=%llu width=%u height=%u\n",
           good, mapping ? (unsigned long long)mapping->getPhysicalAddress() : 0ULL,
           mapping ? (unsigned long long)mapping->getLength() : 0ULL,
           width, height);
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
    if (++clients <= 20) {
        report("MOJITO_DISPLAY client enter type=%u\n", type);
    }
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    if (clients <= 20) {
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
    if (++reports <= 32) {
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
    if (++validations <= 32 || (!accepted && rejections <= 16)) {
        report("MOJITO_DISPLAY swap=%u accepted=%u reason=%u rej=%u\n",
               validations, accepted, reason, rejections);
    }
}

void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t format,
                                    uint32_t planes, uint64_t stride,
                                    uint64_t allocation, uint64_t bytes) {
    if (validations <= 32) {
        report("MOJITO_DISPLAY rejected surface=%llux%llu format=%x planes=%u stride=%llu allocation=%llu bytes=%llu\n",
               (unsigned long long)w, (unsigned long long)h, format, planes,
               (unsigned long long)stride, (unsigned long long)allocation,
               (unsigned long long)bytes);
    }
}

void native_legacy_frame_observed(unsigned kind, uint64_t count,
                                  uint64_t minx, uint64_t miny,
                                  uint64_t maxx, uint64_t maxy) {
    if (++frames <= 32) {
        report("MOJITO_DISPLAY frame=%u kind=%u pixels=%llu bounds=%llu,%llu-%llu,%llu\n",
               frames, kind, (unsigned long long)count,
               (unsigned long long)minx, (unsigned long long)miny,
               (unsigned long long)maxx, (unsigned long long)maxy);
    }
}

void native_legacy_frame_colors_observed(const uint32_t *colors,
                                         const uint64_t *counts,
                                         uint64_t other) {
    if (frames <= 8 && colors && counts) {
        report("MOJITO_DISPLAY colors=%x/%llu,%x/%llu other=%llu\n",
               colors[0], (unsigned long long)counts[0],
               colors[1], (unsigned long long)counts[1],
               (unsigned long long)other);
    }
}

void native_legacy_transfer_observed(IOReturn status, const void *,
                                     uint64_t bytes) {
    if (++transfers <= 32 || status) {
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
    if (transfers <= 32) {
        report("MOJITO_DISPLAY CPU copy bytes=%llu ticks=%llu\n",
               (unsigned long long)bytes, (unsigned long long)ticks);
    }
}

void native_legacy_retirement_observed(IOService *) {
    if (++retirements <= 32) {
        report("MOJITO_DISPLAY retired=%u\n", retirements);
    }
}

bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t,
                             uint32_t, uint32_t, uint32_t) {
    return false;
}

void native_legacy_gpu_fallback_observed(int status) {
    static unsigned fallbacks;
    if (++fallbacks <= 8) {
        report("MOJITO_DISPLAY unexpected GPU fallback=%d\n", status);
    }
}

void native_legacy_vsync_observed(unsigned event, unsigned hz) {
    static unsigned counts[6];
    if (event < 6 && ++counts[event] <= 3) {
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
