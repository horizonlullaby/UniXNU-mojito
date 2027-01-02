/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Mojito / Lenovo Legion Y900 13 NT36536 touch probe.
 *
 * Reuses the SM8750P NT36536 platform/protocol/point-report code from
 * UNIXNU_elden (the Y700 works on the same NT36536 controller and the same
 * shared SM8750 GENI QUPs) and publishes contacts through the existing
 * ShengHidInput IOHIDDevice. ShengNovatekTouch's NT36532E THP matrix parser
 * is deliberately not used: the Y900 controller emits the 109-byte NT36536
 * point report (M0 / Linux input ABS max 25600 x 38400).
 *
 * Enable with touch=4, touch-hid=1, offline-hid-input=1.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "GeniSpi.h"
#include "Platform.h"
#include "Protocol.h"
#include "PointReport.h"
#include "EldenTouchBoard.h"
}

extern "C" {
extern const uint8_t mojito_touch_firmware[];
extern const uint32_t mojito_touch_firmware_size;
extern void native_hid_input_probe(void);
extern volatile uint32_t native_hid_stage;
extern volatile int native_hid_input_results[8];
}

extern "C" {
volatile uint32_t native_legacy_transfer_calls;
volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    (void)sink;
    (void)context;
}
}

static void mojitoReport(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    printf("%s", text);
}

struct TouchMapping {
    IOMemoryMap *map;
    uintptr_t va;
};

static bool mapPhysical(uint64_t phys, uint64_t length, TouchMapping &out) {
    out.map = nullptr;
    out.va = 0;
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
    if (!memory) return false;
    out.map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (!out.map) return false;
    out.va = (uintptr_t)out.map->getVirtualAddress();
    return out.va != 0;
}

struct MojitoTouchContext {
    TouchMapping gcc, pins, irq, se, qup;
    EldenTouchPlatform platform;
    EldenNvtDevice device;
    uint8_t tx[ELDEN_NVT_FW_CHUNK + 8];
    uint8_t rx[256];
};

static MojitoTouchContext gTouch;
static bool gTouchStarted;
static void (*gTouchSink)(void *);
static void *gTouchSinkContext;
static volatile unsigned gTouchStage, gTouchPoll, gTouchPts, gTouchIrq, gTouchEsd, gTouchChip;
static volatile int gTouchError, gTouchX = -1, gTouchY = -1, gTouchGpio = -1;
static volatile bool gTouchSpiOk, gTouchFwOk;
static volatile uint8_t gLastPkt[8], gLastCksum, gLastSum;
static bool gTouchStatPeriodic;

static const char *mojitoHidState(void) {
    if (__atomic_load_n(&native_touch_hid_reports, __ATOMIC_RELAXED) > 0u) return "open";
    if (native_hid_input_results[2] == 0) return "reg";
    return "err";
}

static void mojitoTouchPrintStat(void) {
    mojitoReport("MOJITO_TOUCH stat: st=%u err=%d spi=%s chip=0x%04x fw=%s(v%02x/f%02x/d%u) hid=%s(drv=%d,hr=%u/%d) io=%d irq=%u esd=%u poll=%u pts=%u xy=%d,%d pkt=%02x%02x%02x%02x%02x%02x%02x%02x ck=%02x sum=%02x\n",
                 gTouchStage, gTouchError, gTouchSpiOk ? "ok" : "err",
                 gTouchChip, gTouchFwOk ? "ok" : "err",
                 gTouch.device.firmware_version, gTouch.device.reset_state, gTouch.device.stage,
                 mojitoHidState(), native_hid_input_results[3],
                 native_touch_hid_reports, native_hid_input_results[6],
                 gTouchGpio, gTouchIrq, gTouchEsd, gTouchPoll, gTouchPts, gTouchX, gTouchY,
                 gLastPkt[0], gLastPkt[1], gLastPkt[2], gLastPkt[3],
                 gLastPkt[4], gLastPkt[5], gLastPkt[6], gLastPkt[7],
                 gLastCksum, gLastSum);
}

static void mojitoTouchStay(unsigned stage, int error) {
    gTouchStage = stage;
    gTouchError = error;
    mojitoTouchPrintStat();
    if (!gTouchStatPeriodic) return;
    for (;;) {
        IOSleep(5000);
        mojitoTouchPrintStat();
    }
}

static void mojitoHidWorker(void *argument, wait_result_t) {
    (void)argument;
    mojitoReport("MOJITO_HID thread-enter\n");
    if (&native_hid_input_probe) native_hid_input_probe();
    mojitoReport("MOJITO_HID thread-done stage=%u\n", native_hid_stage);
}

extern "C" void native_touch_set_sink(void (*sink)(void *), void *context) {
    gTouchSinkContext = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

static uint32_t touchRead(void *context, enum EldenTouchSpace space, uint32_t reg) {
    MojitoTouchContext *c = static_cast<MojitoTouchContext *>(context);
    uintptr_t base = 0;
    switch (space) {
        case EldenTouchGcc: base = c->gcc.va; break;
        case EldenTouchPins: base = c->pins.va; break;
        case EldenTouchIrq: base = c->irq.va; break;
        case EldenTouchSe: base = c->se.va; break;
        case EldenTouchQup: base = c->qup.va; break;
        default: return 0;
    }
    if (!base) return 0;
    return *reinterpret_cast<volatile uint32_t *>(base + reg);
}

static void touchWrite(void *context, enum EldenTouchSpace space, uint32_t reg, uint32_t value) {
    MojitoTouchContext *c = static_cast<MojitoTouchContext *>(context);
    uintptr_t base = 0;
    switch (space) {
        case EldenTouchGcc: base = c->gcc.va; break;
        case EldenTouchPins: base = c->pins.va; break;
        case EldenTouchIrq: base = c->irq.va; break;
        case EldenTouchSe: base = c->se.va; break;
        case EldenTouchQup: base = c->qup.va; break;
        default: return;
    }
    if (!base) return;
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void touchDelay(void *context, unsigned microseconds) {
    (void)context;
    IODelay(microseconds);
}

static int touchProtocolTransfer(void *context, const uint8_t *tx, uint8_t *rx, size_t bytes) {
    MojitoTouchContext *c = static_cast<MojitoTouchContext *>(context);
    return elden_touch_platform_transfer(&c->platform, tx, rx, bytes);
}

static void touchProtocolDelay(void *context, unsigned microseconds) {
    (void)context;
    IODelay(microseconds);
}

static bool sameFrame(const elden_nvt_frame &a, const elden_nvt_frame &b) {
    if (a.count != b.count) return false;
    for (unsigned i = 0; i < a.count && i < ELDEN_NVT_CONTACTS; ++i) {
        const elden_nvt_contact &x = a.contacts[i];
        const elden_nvt_contact &y = b.contacts[i];
        if (x.id != y.id || x.x != y.x || x.y != y.y || x.width != y.width) return false;
    }
    return true;
}

static void publishFrame(const elden_nvt_frame &frame) {
    const unsigned count = frame.count > 10u ? 10u : frame.count;
    native_touch_seq = native_touch_seq + 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    for (unsigned i = 0; i < count; ++i) {
        /* PointReport normalizes x,y to 0..32767, while NativeHidInput scales
         * xs from 0..30479 and ys from 0..20319 back into 0..32767. Map into
         * NativeHidInput's exact input domain so the full screen (including
         * the bottom home-indicator edge) reaches 0..32767 without clamping. */
        native_touch_xs[i] = static_cast<int>(((uint32_t)frame.contacts[i].x * 30479u + 16383u) / 32767u);
        native_touch_ys[i] = static_cast<int>(((uint32_t)frame.contacts[i].y * 20319u + 16383u) / 32767u);
        native_touch_ids[i] = frame.contacts[i].id;
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = native_touch_seq + 1u;
    if (void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE))
        sink(gTouchSinkContext);
}

static void mojitoTouchWorker(void *argument, wait_result_t) {
    (void)argument;
    if (gTouchStarted) return;
    gTouchStarted = true;
    MojitoTouchContext &c = gTouch;
    mojitoReport("MOJITO_TOUCH enter\n");

    gTouchStage = 1;
    if (!mapPhysical(ELDEN_TOUCH_TLMM_BASE + ELDEN_TOUCH_GPIO_MISO * ELDEN_TOUCH_GPIO_STRIDE,
                     4u * ELDEN_TOUCH_GPIO_STRIDE, c.pins) ||
        !mapPhysical(ELDEN_TOUCH_TLMM_BASE + ELDEN_TOUCH_GPIO_IRQ * ELDEN_TOUCH_GPIO_STRIDE,
                     ELDEN_TOUCH_GPIO_STRIDE, c.irq)) {
        mojitoReport("MOJITO_TOUCH map-failed\n");
        mojitoTouchStay(1, -1);
        return;
    }
    mojitoReport("MOJITO_TOUCH map-ok\n");

    gTouchStage = 2;
    mojitoReport("MOJITO_TOUCH spi-enter\n");
    c.platform.io = { &c, touchRead, touchWrite, touchDelay };
    int error = elden_touch_platform_acquire(&c.platform);
    mojitoReport("MOJITO_TOUCH platform=%d stage=%u fifo-disabled=%u width=%u depth=%u max-hz=%u\n",
                 error, c.platform.stage, c.platform.spi.info.fifo_disabled,
                 c.platform.spi.info.fifo_width_bits, c.platform.spi.info.tx_fifo_depth,
                 ELDEN_TOUCH_SPI_MAX_HZ);
    if (error) {
        mojitoReport("MOJITO_TOUCH plat-fail pstage=%u err=%d proto=%u status=%08x fifo=%u width=%u depth=%u pins=%08x,%08x,%08x,%08x irq=%08x\n",
                     c.platform.stage, error, c.platform.spi.info.protocol,
                     c.platform.spi.info.geni_status, c.platform.spi.info.fifo_disabled,
                     c.platform.spi.info.fifo_width_bits, c.platform.spi.info.tx_fifo_depth,
                     c.platform.pin[0], c.platform.pin[1], c.platform.pin[2], c.platform.pin[3],
                     c.platform.irq_pin);
        mojitoTouchStay(2, error);
        return;
    }
    mojitoReport("MOJITO_TOUCH spi-ok\n");
    gTouchSpiOk = true;
    gTouchError = 0;
    gTouchGpio = static_cast<int>(touchRead(&c, EldenTouchIrq, 4u) & 1u);

    gTouchStage = 3;
    mojitoReport("MOJITO_TOUCH fw-preflight\n");
    EldenNvtImage image = {};
    error = elden_nvt_image(&image, mojito_touch_firmware, mojito_touch_firmware_size);
    if (error) {
        mojitoReport("MOJITO_TOUCH firmware-preflight=%d\n", error);
        mojitoTouchStay(3, error);
        return;
    }

    gTouchStage = 4;
    mojitoReport("MOJITO_TOUCH fw-enter\n");
    c.device.context = &c;
    c.device.transfer = touchProtocolTransfer;
    c.device.delay_us = touchProtocolDelay;
    c.device.tx = c.tx;
    c.device.rx = c.rx;
    c.device.tx_bytes = sizeof(c.tx);
    c.device.rx_bytes = sizeof(c.rx);

    error = elden_nvt_upload(&c.device, &image);
    gTouchChip = c.device.pid;
    mojitoReport("MOJITO_TOUCH chip=%d trim=%02x,%02x,%02x,%02x,%02x,%02x pid=%04x fw=%02x cascade=%u stage=%u\n",
                 error, c.device.trim[0], c.device.trim[1], c.device.trim[2],
                 c.device.trim[3], c.device.trim[4], c.device.trim[5],
                 c.device.pid, c.device.firmware_version, c.device.cascade,
                 c.device.stage);
    if (error) {
        mojitoTouchStay(4, error);
        return;
    }
    mojitoReport("MOJITO_TOUCH fw-ok\n");
    gTouchFwOk = true;
    gTouchError = 0;

    gTouchStage = 5;
    mojitoReport("MOJITO_TOUCH hid-enter\n");
    thread_t hidThread = nullptr;
    if (kernel_thread_start(mojitoHidWorker, nullptr, &hidThread) == KERN_SUCCESS) {
        thread_deallocate(hidThread);
        mojitoReport("MOJITO_TOUCH hid-spawned\n");
    } else {
        mojitoReport("MOJITO_TOUCH hid-spawn-failed\n");
    }
    gTouchStage = 6;
    mojitoReport("MOJITO_TOUCH poll-enter\n");

    unsigned invalid = 0;
    elden_nvt_frame previous = {};
    bool havePrevious = false;
    bool firstPoint = false;

    /* Clear any stale IRQ edge latched during firmware boot before entering loop. */
    touchWrite(&c, EldenTouchIrq, 0x0cu, 0u);

    for (;;) {
        gTouchPoll = gTouchPoll + 1u;
        gTouchGpio = static_cast<int>(touchRead(&c, EldenTouchIrq, 4u) & 1u);

        bool didRead = false;
        for (unsigned burst = 0; burst < 8u; ++burst) {
            const uint32_t irqSt = touchRead(&c, EldenTouchIrq, 0x0cu);
            if (!(irqSt & 1u)) {
                /* If no hardware IRQ edge has ever fired yet, sample once per
                 * second (every 500 x 2 ms ticks) for diagnostic visibility
                 * without hammering SPI at 125 Hz. */
                if (burst > 0u || gTouchIrq > 0u || (gTouchPoll != 1u && (gTouchPoll % 500u) != 0u)) break;
            } else {
                touchWrite(&c, EldenTouchIrq, 0x0cu, 0u);
                gTouchIrq = gTouchIrq + 1u;
            }

            didRead = true;
            uint8_t packet[ELDEN_NVT_POINT_BYTES];
            error = elden_nvt_points(&c.device, packet);
            if (error) {
                gTouchError = error;
                invalid++;
                if (invalid <= 4u) mojitoReport("MOJITO_TOUCH read-error=%d invalid=%u\n", error, invalid);
                break;
            }
            invalid = 0;

            uint8_t sum = 0;
            for (unsigned k = 1u; k <= 65u; ++k) sum = static_cast<uint8_t>(sum + packet[k]);
            for (unsigned k = 0u; k < 8u; ++k) gLastPkt[k] = packet[1u + k];
            gLastCksum = packet[65];
            gLastSum = sum;

            /* Ignore NT36536 0x77 ESD/reset sentinel packets (matches ErhaiTouch). */
            if (packet[1] == 0x77u && packet[2] == 0x77u && packet[3] == 0x77u &&
                packet[4] == 0x77u && packet[5] == 0x77u && packet[6] == 0x77u) {
                gTouchEsd = gTouchEsd + 1u;
                continue;
            }

            elden_nvt_frame frame = {};
            error = elden_nvt_decode_rotated(packet, sizeof(packet),
                                             ELDEN_TOUCH_RAW_MAX_X, ELDEN_TOUCH_RAW_MAX_Y,
                                             ELDEN_TOUCH_ROTATE, &frame);
            if (error) {
                gTouchError = error;
            } else {
                gTouchError = 0;
                if (!firstPoint && frame.count) {
                    firstPoint = true;
                    const elden_nvt_contact &p = frame.contacts[0];
                    mojitoReport("MOJITO_TOUCH first-point count=%u id=%u raw=%u,%u norm=%u,%u\n",
                                 frame.count, p.id, p.raw_x, p.raw_y, p.x, p.y);
                }
                if (frame.count) {
                    gTouchPts = gTouchPts + 1u;
                    gTouchX = frame.contacts[0].x;
                    gTouchY = frame.contacts[0].y;
                }
                if (!havePrevious || !sameFrame(previous, frame)) {
                    publishFrame(frame);
                    previous = frame;
                    havePrevious = true;
                }
            }
        }
        (void)didRead;
        if (gTouchStatPeriodic && (gTouchPoll == 1u || (gTouchPoll % 1000u) == 0u)) mojitoTouchPrintStat();
        IOSleep(2);
    }
}

extern "C" void mojito_touch_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("touch", &enabled, sizeof(enabled)) || enabled != 4) return;
    unsigned stat = 0;
    gTouchStatPeriodic = PE_parse_boot_argn("touch-stat", &stat, sizeof(stat)) && stat == 1;
    if (gTouchStarted) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(mojitoTouchWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else
        mojitoReport("MOJITO_TOUCH worker-start-failed\n");
}
