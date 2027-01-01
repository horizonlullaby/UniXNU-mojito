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

static void mojitoTouchStay(unsigned stage, int error) {
    for (;;) {
        mojitoReport("MOJITO_TOUCH st=%u r=%d f=0 c=0 h=0\n", stage, error);
        IOSleep(1000);
    }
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
        native_touch_xs[i] = frame.contacts[i].x;
        native_touch_ys[i] = frame.contacts[i].y;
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

    if (!mapPhysical(ELDEN_TOUCH_GCC_BASE, 0x60000, c.gcc) ||
        !mapPhysical(ELDEN_TOUCH_TLMM_BASE + ELDEN_TOUCH_GPIO_MISO * ELDEN_TOUCH_GPIO_STRIDE,
                     4u * ELDEN_TOUCH_GPIO_STRIDE, c.pins) ||
        !mapPhysical(ELDEN_TOUCH_TLMM_BASE + ELDEN_TOUCH_GPIO_IRQ * ELDEN_TOUCH_GPIO_STRIDE,
                     ELDEN_TOUCH_GPIO_STRIDE, c.irq) ||
        !mapPhysical(ELDEN_TOUCH_SE_BASE, ELDEN_TOUCH_SE_SIZE, c.se) ||
        !mapPhysical(ELDEN_TOUCH_QUP_BASE, ELDEN_TOUCH_QUP_SIZE, c.qup)) {
        mojitoReport("MOJITO_TOUCH map-failed\n");
        mojitoTouchStay(1, -1);
    }

    c.platform.io = { &c, touchRead, touchWrite, touchDelay };
    int error = elden_touch_platform_acquire(&c.platform);
    mojitoReport("MOJITO_TOUCH platform=%d stage=%u fifo-disabled=%u width=%u depth=%u max-hz=%u\n",
                 error, c.platform.stage, c.platform.spi.info.fifo_disabled,
                 c.platform.spi.info.fifo_width_bits, c.platform.spi.info.tx_fifo_depth,
                 ELDEN_TOUCH_SPI_MAX_HZ);
    if (error) mojitoTouchStay(2, error);

    EldenNvtImage image = {};
    error = elden_nvt_image(&image, mojito_touch_firmware, mojito_touch_firmware_size);
    if (error) {
        mojitoReport("MOJITO_TOUCH firmware-preflight=%d\n", error);
        mojitoTouchStay(3, error);
    }

    c.device.context = &c;
    c.device.transfer = touchProtocolTransfer;
    c.device.delay_us = touchProtocolDelay;
    c.device.tx = c.tx;
    c.device.rx = c.rx;
    c.device.tx_bytes = sizeof(c.tx);
    c.device.rx_bytes = sizeof(c.rx);

    error = elden_nvt_upload(&c.device, &image);
    mojitoReport("MOJITO_TOUCH chip=%d trim=%02x,%02x,%02x,%02x,%02x,%02x pid=%04x fw=%02x cascade=%u stage=%u\n",
                 error, c.device.trim[0], c.device.trim[1], c.device.trim[2],
                 c.device.trim[3], c.device.trim[4], c.device.trim[5],
                 c.device.pid, c.device.firmware_version, c.device.cascade,
                 c.device.stage);
    if (error) mojitoTouchStay(4, error);

    if (&native_hid_input_probe) native_hid_input_probe();

    unsigned frames = 0, reports = 0, invalid = 0;
    int lastError = 0;
    elden_nvt_frame previous = {};
    bool havePrevious = false;
    bool firstPoint = false;
    mojitoReport("MOJITO_TOUCH irq gpio=%u level=%u rotate=%u max=%u,%u\n",
                 ELDEN_TOUCH_GPIO_IRQ, touchRead(&c, EldenTouchIrq, 4) & 1u,
                 ELDEN_TOUCH_ROTATE, ELDEN_TOUCH_RAW_MAX_X, ELDEN_TOUCH_RAW_MAX_Y);

    for (;;) {
        uint8_t packet[ELDEN_NVT_POINT_BYTES];
        error = elden_nvt_points(&c.device, packet);
        if (error) {
            lastError = error;
            invalid++;
            if (invalid <= 4u) mojitoReport("MOJITO_TOUCH read-error=%d invalid=%u\n", error, invalid);
            IOSleep(8);
            continue;
        }
        invalid = 0;
        frames++;

        elden_nvt_frame frame = {};
        error = elden_nvt_decode_rotated(packet, sizeof(packet),
                                         ELDEN_TOUCH_RAW_MAX_X, ELDEN_TOUCH_RAW_MAX_Y,
                                         ELDEN_TOUCH_ROTATE, &frame);
        if (error) {
            lastError = error;
            if (frames <= 4u || (frames % 1024u) == 0u)
                mojitoReport("MOJITO_TOUCH decode-error=%d frames=%u\n", error, frames);
        } else {
            if (!firstPoint && frame.count) {
                firstPoint = true;
                const elden_nvt_contact &p = frame.contacts[0];
                mojitoReport("MOJITO_TOUCH first-point count=%u id=%u raw=%u,%u norm=%u,%u\n",
                             frame.count, p.id, p.raw_x, p.raw_y, p.x, p.y);
            }
            if (!havePrevious || !sameFrame(previous, frame)) {
                publishFrame(frame);
                if (frame.count || (havePrevious && previous.count)) {
                    reports++;
                    if (reports <= 8u || (reports % 128u) == 0u)
                        mojitoReport("MOJITO_TOUCH report=%u contacts=%u hid=%u\n",
                                     reports, frame.count, native_touch_hid_reports);
                }
                previous = frame;
                havePrevious = true;
            }
        }
        if (frames == 1u || (frames % 128u) == 0u)
            mojitoReport("MOJITO_TOUCH st=5 r=%d f=%u c=%u h=%u hs=%u hr=%d\n",
                         lastError, frames, native_touch_count,
                         native_touch_hid_reports, native_hid_stage,
                         native_hid_input_results[6]);
        IOSleep(8);
    }
}

extern "C" void mojito_touch_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("touch", &enabled, sizeof(enabled)) || enabled != 4) return;
    if (gTouchStarted) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(mojitoTouchWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else
        mojitoReport("MOJITO_TOUCH worker-start-failed\n");
}
