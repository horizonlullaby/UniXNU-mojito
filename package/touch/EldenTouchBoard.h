/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Mojito / Lenovo Legion Y900 13 (TB522FU) touch board facts.
 *
 * Transport facts are taken from the M0 FDT dump
 * (m0-y900-20261230-225739/y900-fdt.dts):
 *   spi@a90000, wrapper geniqup@ac0000, qupv3_se4_spi_pins gpio48..51,
 *   novatek@0 compatible "novatek,NVT-ts-spi",
 *   novatek,reset-gpio = <&tlmm 161 0>,
 *   novatek,irq-gpio   = <&tlmm 162 0x2001>,
 *   spi-max-frequency  = <0x124f800> (19.2 MHz),
 *   Linux input ABS_MT_POSITION_X max 25600, ABS_MT_POSITION_Y max 38400.
 *
 * The QUP/GCC register layout is the SM8750 shared-RCG layout already used
 * by the Elden SM8750P NT36536 driver. The TLMM base differs on this board:
 * pinctrl@f000000 (not 0xf100000).
 */
#pragma once
#include <stdint.h>

#define ELDEN_TOUCH_GCC_BASE 0x00100000ULL
#define ELDEN_TOUCH_GCC_VOTE 0x52008u
#define ELDEN_TOUCH_GCC_HALT_CORE_2X 0x2315cu
#define ELDEN_TOUCH_GCC_HALT_CORE 0x23148u
#define ELDEN_TOUCH_GCC_HALT_M_AHB 0x23140u
#define ELDEN_TOUCH_GCC_HALT_S_AHB 0x23144u
#define ELDEN_TOUCH_GCC_HALT_S4 0x183ccu
#define ELDEN_TOUCH_GCC_S4_RCG 0x183dcu
#define ELDEN_TOUCH_GCC_VOTE_MASK ((1u<<18)|(1u<<19)|(1u<<20)|(1u<<21)|(1u<<26))
#define ELDEN_TOUCH_GCC_CLK_OFF (1u<<31)
#define ELDEN_TOUCH_QUP_BASE 0x00ac0000ULL
#define ELDEN_TOUCH_QUP_SIZE 0x2000u
#define ELDEN_TOUCH_SE_BASE 0x00a90000ULL
#define ELDEN_TOUCH_SE_SIZE 0x4000u
/* The FDT node is pinctrl@f000000 with reg 0xf000000..0xf202000, but the
 * TLMM pin registers begin at REG_BASE 0x100000 inside that window:
 * 0x0f100000 + 0x1000*gpio. This is the same register base used by the
 * working SM8750P Elden driver; using the node window start here makes every
 * pin read/write drift into unrelated registers (and explains the earlier
 * GPIO162 read SError and the SPI pin-check -5 failure). */
#define ELDEN_TOUCH_TLMM_BASE 0x0f100000ULL
#define ELDEN_TOUCH_GPIO_STRIDE 0x1000u
#define ELDEN_TOUCH_SMMU_BASE 0x15000000ULL
#define ELDEN_TOUCH_SMMU_GLOBAL_BYTES 0x2000u
#define ELDEN_TOUCH_SE_DMA_SID 0x00a3u
#define ELDEN_TOUCH_GPI_DMA_SID 0x00b6u

#define ELDEN_TOUCH_GPIO_MISO 48u
#define ELDEN_TOUCH_GPIO_MOSI 49u
#define ELDEN_TOUCH_GPIO_CLK 50u
#define ELDEN_TOUCH_GPIO_CS 51u
#define ELDEN_TOUCH_GPIO_IRQ 162u
#define ELDEN_TOUCH_GPIO_RESET 161u
#define ELDEN_TOUCH_GPIO_FUNC 1u
#define ELDEN_TOUCH_SPI_DRIVE_MA 6u
#define ELDEN_TOUCH_IRQ_DRIVE_MA 8u
#define ELDEN_TOUCH_SPI_MAX_HZ 19200000u
#define ELDEN_TOUCH_RAW_MAX_X 25600u
#define ELDEN_TOUCH_RAW_MAX_Y 38400u
/* Y900 UI runs landscape while the digitiser is native portrait.
 * TB522FU Debian patch 0107: native upper-left is (maxX,0), upper-right is
 * (maxX,maxY); invert native X, then swap axes. That is rotate=3 in
 * elden_nvt_decode_rotated(). */
#define ELDEN_TOUCH_ROTATE 3u
#define ELDEN_TOUCH_FIRMWARE "novatek_ts_38_new_fw.bin"
