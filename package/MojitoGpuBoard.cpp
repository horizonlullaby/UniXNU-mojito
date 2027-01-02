// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Y900 13 (TB522FU / mojito) Adreno 830 board glue.
// Fills Adreno830Board from verified Y900 SunP v2 DT constants + embedded
// SHA-256-pinned firmware, parses pagani-gpu-* boot-args, and runs
// adreno830_start() when enabled via pagani-gpu=1 (or mojito-gpu=1).
#ifndef MOJITO_GPU_HOST_TEST
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#endif
#include "Adreno830Board.h"
#include "Adreno830Status.h"
#ifndef MOJITO_GPU_HOST_TEST
#include "A830Fence.h"
#endif
#include "MojitoGpuInputs.h"
#include "MojitoGpuFirmwarePins.h"

extern "C" const uint8_t native_adreno_firmware_image[], native_adreno_sqe_firmware_image[],
    native_adreno_aqe_firmware_image[], native_adreno_zap_image[];
extern "C" const uint64_t native_adreno_firmware_image_size, native_adreno_sqe_firmware_image_size,
    native_adreno_aqe_firmware_image_size, native_adreno_zap_image_size;

namespace {
#ifndef MOJITO_GPU_HOST_TEST
Adreno830Board gMojitoGpuBoard;
bool gMojitoGpuStarted;
#endif

static_assert(MOJITO_GPU_IRQ_SMMU_CB_COUNT == 4 && MOJITO_GPU_DDR_KBPS_COUNT <= 255 &&
              MOJITO_GPU_CNOC_LEVELS_COUNT == 2 && MOJITO_GPU_GMU_KHZ_COUNT == 2 &&
              MOJITO_GPU_GMU_VLVL_COUNT == 2 && MOJITO_GPU_BIN_COUNT == Adreno830BinCount &&
              MOJITO_GPU_WINDOW_LLCC_COUNT == Adreno830LlccWindows,
              "Mojito GPU table sizes match Adreno830Board");
static_assert(MOJITO_GPU_BIN0_COUNT <= Adreno830LevelMax && MOJITO_GPU_BIN1_COUNT <= Adreno830LevelMax &&
              MOJITO_GPU_BIN2_COUNT <= Adreno830LevelMax && MOJITO_GPU_BIN3_COUNT <= Adreno830LevelMax &&
              MOJITO_GPU_BIN4_COUNT <= Adreno830LevelMax && MOJITO_GPU_BIN5_COUNT <= Adreno830LevelMax &&
              MOJITO_GPU_COMMON_LEVEL_COUNT <= MOJITO_GPU_BIN0_COUNT,
              "Mojito GPU power-level bins fit Adreno830LevelMax");

const uint32_t kDdrKbps[] = MOJITO_GPU_DDR_KBPS;
const Adreno830Level kBin0[] = MOJITO_GPU_BIN0_LEVELS;
const Adreno830Level kBin1[] = MOJITO_GPU_BIN1_LEVELS;
const Adreno830Level kBin2[] = MOJITO_GPU_BIN2_LEVELS;
const Adreno830Level kBin3[] = MOJITO_GPU_BIN3_LEVELS;
const Adreno830Level kBin4[] = MOJITO_GPU_BIN4_LEVELS;
const Adreno830Level kBin5[] = MOJITO_GPU_BIN5_LEVELS;
const Adreno830Level *const kBinLevels[Adreno830BinCount] = {kBin0, kBin1, kBin2, kBin3, kBin4, kBin5};
const uint8_t kBinCounts[Adreno830BinCount] = {
    MOJITO_GPU_BIN0_COUNT, MOJITO_GPU_BIN1_COUNT, MOJITO_GPU_BIN2_COUNT,
    MOJITO_GPU_BIN3_COUNT, MOJITO_GPU_BIN4_COUNT, MOJITO_GPU_BIN5_COUNT,
};

Adreno830Firmware makeFirmware(const uint8_t *bytes, uint64_t length, const uint8_t (&pin)[32]) {
    Adreno830Firmware fw = {bytes, length, {}};
    for (unsigned i = 0; i < 32; ++i) fw.sha256[i] = pin[i];
    return fw;
}

void fillMojitoBoard(Adreno830Board *b) {
    *b = {};
    b->magic = Adreno830BoardMagic;
    b->version = Adreno830BoardVersion;
    b->gpu = MOJITO_GPU_WINDOW_GPU;
    b->rscc = MOJITO_GPU_WINDOW_RSCC;
    b->cx_dbgc = MOJITO_GPU_WINDOW_CX_DBGC;
    b->cx_misc = MOJITO_GPU_WINDOW_CX_MISC;
    b->gmu = MOJITO_GPU_WINDOW_GMU;
    b->gmu_ao = MOJITO_GPU_WINDOW_GMU_AO;
    b->gpucc = MOJITO_GPU_WINDOW_GPUCC;
    b->gcc = MOJITO_GPU_WINDOW_GCC;
    b->smmu = MOJITO_GPU_WINDOW_SMMU;
    b->cmd_db = MOJITO_GPU_WINDOW_CMD_DB;
    b->smem = MOJITO_GPU_WINDOW_SMEM;
    b->zap = MOJITO_GPU_WINDOW_ZAP;
    b->qfprom = MOJITO_GPU_WINDOW_QFPROM;
    b->rsc_drv2 = MOJITO_GPU_WINDOW_RSC_DRV2;
    b->aoss_msgram = MOJITO_GPU_WINDOW_AOSS_MSGRAM;
    b->ipcc = MOJITO_GPU_WINDOW_IPCC;
    b->tsens_tm = MOJITO_GPU_WINDOW_TSENS_TM;
    const Adreno830Window llcc[] = MOJITO_GPU_WINDOW_LLCC;
    for (unsigned i = 0; i < Adreno830LlccWindows; ++i) b->llcc[i] = llcc[i];

    b->chip_id = MOJITO_GPU_CHIP_ID;
    b->soc_id = MOJITO_GPU_SOC_ID;
    b->irq_gpu = MOJITO_GPU_IRQ_GPU;
    b->irq_cx_host = MOJITO_GPU_IRQ_CX_HOST;
    b->irq_hfi = MOJITO_GPU_IRQ_HFI;
    b->irq_gmu = MOJITO_GPU_IRQ_GMU;
    b->irq_smmu_global = MOJITO_GPU_IRQ_SMMU_GLOBAL;
    const uint32_t banks[] = MOJITO_GPU_IRQ_SMMU_CB;
    for (unsigned i = 0; i < 4; ++i) b->irq_smmu_cb[i] = banks[i];
    b->irq_scm_waitq = MOJITO_GPU_IRQ_SCM_WAITQ;

    b->sid_gpu = MOJITO_GPU_SID_GPU;
    b->sid_lpac = MOJITO_GPU_SID_LPAC;
    b->sid_gmu = MOJITO_GPU_SID_GMU;
    b->slot_gpu = 0;
    b->slot_lpac = 3;
    b->slot_gmu = 1;
    b->cb_gpu = 0;
    b->cb_gmu = 2;
    b->smmu_actlr = MOJITO_GPU_SMMU_ACTLR;
    b->pool_mib = 512;

    b->qfprom_speedbin_offset = MOJITO_GPU_QFPROM_SPEEDBIN_OFFSET;
    b->speedbin_bits = MOJITO_GPU_SPEEDBIN_BITS;
    const uint32_t binSpeed[Adreno830BinCount] = MOJITO_GPU_BIN_SPEED;
    const uint32_t binSkuCount[Adreno830BinCount] = MOJITO_GPU_BIN_SKU_COUNT;
    const uint32_t binSku[Adreno830BinCount][Adreno830BinSkus] = MOJITO_GPU_BIN_SKU;
    const uint8_t binInit[Adreno830BinCount] = MOJITO_GPU_BIN_INITIAL;
    for (unsigned i = 0; i < Adreno830BinCount; ++i) {
        b->levels[i] = kBinLevels[i];
        b->level_count[i] = kBinCounts[i];
        b->initial_level[i] = binInit[i];
        b->bin_speed[i] = binSpeed[i];
        b->bin_sku_count[i] = binSkuCount[i];
        for (unsigned j = 0; j < Adreno830BinSkus; ++j) b->bin_sku[i][j] = binSku[i][j];
    }
    b->common_level_count = MOJITO_GPU_COMMON_LEVEL_COUNT;
    b->ddr_kbps = kDdrKbps;
    b->ddr_levels = MOJITO_GPU_DDR_KBPS_COUNT;
    const uint32_t cnoc[] = MOJITO_GPU_CNOC_LEVELS;
    const uint32_t gmuKhz[] = MOJITO_GPU_GMU_KHZ;
    const uint32_t gmuVlvl[] = MOJITO_GPU_GMU_VLVL;
    for (unsigned i = 0; i < 2; ++i) {
        b->cnoc_levels[i] = cnoc[i];
        b->gmu_khz[i] = gmuKhz[i];
        b->gmu_vlvl[i] = gmuVlvl[i];
    }
    b->ubwc_mode = MOJITO_GPU_UBWC_MODE;
    b->min_access_length = MOJITO_GPU_MIN_ACCESS_LENGTH;
    b->highest_bank_bit = MOJITO_GPU_HIGHEST_BANK_BIT;

#ifndef MOJITO_GPU_HOST_TEST
    b->gmu_fw = makeFirmware(native_adreno_firmware_image, native_adreno_firmware_image_size, MOJITO_GPU_FW_GMU_SHA256);
    b->sqe_fw = makeFirmware(native_adreno_sqe_firmware_image, native_adreno_sqe_firmware_image_size, MOJITO_GPU_FW_SQE_SHA256);
    b->aqe_fw = makeFirmware(native_adreno_aqe_firmware_image, native_adreno_aqe_firmware_image_size, MOJITO_GPU_FW_AQE_SHA256);
    b->zap_fw = makeFirmware(native_adreno_zap_image, native_adreno_zap_image_size, MOJITO_GPU_FW_ZAP_SHA256);
#else
    (void)&makeFirmware;
#endif
}

#ifndef MOJITO_GPU_HOST_TEST
bool mojitoBootArg(void *, const char *name, uint32_t *value) {
    return PE_parse_boot_argn(name, value, sizeof(*value));
}

void mojitoGpuRunAsync(void *, wait_result_t) {
    const IOReturn rc = adreno830_start(&gMojitoGpuBoard);
    IOLog("MOJITO_GPU async start rc=0x%x row0=[%s]\n",
          static_cast<unsigned>(rc), adreno830_status.rows[0]);
}
#endif
} // namespace

#ifndef MOJITO_GPU_HOST_TEST
extern "C" void mojito_gpu_start(void) {
    unsigned enable = 0;
    if (!PE_parse_boot_argn("pagani-gpu", &enable, sizeof(enable)) || enable != 1u) {
        if (!PE_parse_boot_argn("mojito-gpu", &enable, sizeof(enable)) || enable != 1u) return;
    }
    if (__atomic_exchange_n(&gMojitoGpuStarted, true, __ATOMIC_ACQ_REL)) return;

    fillMojitoBoard(&gMojitoGpuBoard);
    Adreno830ParseKnobs(&gMojitoGpuBoard, mojitoBootArg, nullptr);
    if (!(gMojitoGpuBoard.flags & (1u << Adreno830KnobTrace))) gMojitoGpuBoard.knobs.trace = 0u;
    IOLog("MOJITO_GPU starting A830 soc=%u chip=0x%x zap=0x%llx/0x%llx profile=%u\n",
          gMojitoGpuBoard.soc_id, gMojitoGpuBoard.chip_id,
          static_cast<unsigned long long>(gMojitoGpuBoard.zap.phys),
          static_cast<unsigned long long>(gMojitoGpuBoard.zap.bytes),
          gMojitoGpuBoard.knobs.profile);
    if (gMojitoGpuBoard.knobs.async == 1u) {
        thread_t thread = nullptr;
        if (kernel_thread_start(mojitoGpuRunAsync, nullptr, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
            return;
        }
    }
    const IOReturn rc = adreno830_start(&gMojitoGpuBoard);
    IOLog("MOJITO_GPU start rc=0x%x stage=%u state=%u step=%u reason=%u row0=[%s]\n",
          static_cast<unsigned>(rc),
          adreno830_status.stage, adreno830_status.state,
          adreno830_status.step, adreno830_status.reason,
          adreno830_status.rows[0]);
}

extern "C" const char *mojito_gpu_status_row(void) {
    if (!__atomic_load_n(&gMojitoGpuStarted, __ATOMIC_ACQUIRE)) return "off";
    return adreno830_status.rows[0][0] ? adreno830_status.rows[0] : "init";
}

extern "C" bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) {
    A830Fence *f = A830Fence::instance();
    if (!f || !f->any() || f->lost()) return false;
    if (submitted) *submitted = f->lastSubmitted();
    if (retired) *retired = f->completed();
    return true;
}

extern "C" bool mojito_gpu_wait_for_display(uint64_t *submitsOut, uint32_t *waitUsOut) {
    const uint64_t subs = __atomic_load_n(&adreno830_status.submits, __ATOMIC_ACQUIRE);
    if (submitsOut) *submitsOut = subs;
    if (waitUsOut) *waitUsOut = 0u;
    A830Fence *f = A830Fence::instance();
    if (!f || !f->any() || f->lost()) return false;
    const uint32_t target = f->lastSubmitted();
    if (f->passed(target)) return true;
    const uint64_t t0 = a830Now();
    (void)f->waitNs(target, 50000000ull);
    if (waitUsOut) {
        *waitUsOut = static_cast<uint32_t>(a830AbsToNs(a830Now() - t0) / 1000ull);
    }
    return f->passed(target);
}
#endif
