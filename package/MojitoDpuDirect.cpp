// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mojito SM8750 DPU 12.0 Zero-Copy Native 4K Direct Scanout translation unit.
// Compiled with XNU's IOPlatformExpert.cpo.json + osfmk include recipe so
// kernel-private scheduler/IRQ primitives stay decoupled from NativeLegacyDisplay.cpp.
#include <kern/task.h>
#include "MojitoDpuDirectScanout.h"

extern "C" {

void mojito_dpu_direct_start(void) {
    mojito_dpu_direct::startIfEnabled();
}

void mojito_dpu_direct_stop(void) {
    mojito_dpu_direct::stopIfRunning();
}

void mojito_dpu_direct_revert(const char *reason) {
    mojito_dpu_direct::revertToSplash(reason);
}

bool mojito_dpu_direct_is_active(void) {
    return mojito_dpu_direct::isActive();
}

bool mojito_dpu_direct_try_scanout(OSObject *surface,
                                   IOMemoryDescriptor *memory,
                                   uint32_t width,
                                   uint32_t height,
                                   uint64_t stride,
                                   uint64_t allocation) {
    return mojito_dpu_direct::tryDirectScanout(surface, memory, width, height, stride, allocation);
}

}
