/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/hw/misc/cxd90014_zma.c.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator); not part of voxivoid/a6000-qemu.
 */
/*
 * CXD90014 "ZMA" still/JPEG codec unit, command level only.
 *
 * Two units: 0xF3810000 (GIC 81) and 0xF3910000 (GIC 82); the AIF channel
 * group of each unit sits at +0x1000 (hw/dma/cxd90014_aif.c).  From
 * av-cam 3.21 (VA = file offset + 0x43541000), driver object 4395xxxx:
 *   open 43952658:  +0x000 = 0xF, +0x008 = 0x7F (unit on), +0x014 =
 *                   0x11111 (clear all status), +0x0B0/B8/BC, +0x018 =
 *                   0x11010 (interrupt enable)
 *   job  43B53084:  +0x100.. command block (+0x100 = operation), +0x200..
 *                   tables, +0x024, +0x040.., then the unit's AIF channels
 *                   0..2 are started and +0x020 = 1 starts the job
 *   ISR  43952A34 (IRQ table 0x43FD5C.., {1, 81/82}): reads +0x010, writes
 *                   the value back to +0x014 (W1C).  43950E54: bit 0x10 =
 *                   job done (callback(0)), bit 0x1000 = second event
 *                   (callback list +4), bit 0x10000 = error (callback(9)).
 *   close:          +0x014 = 0x11111, +0x018 = 0, +0x020 = 0, +0x004 = 8,
 *                   0xF, +0x00C = 0x7F
 * The DGI JPEG layer (av-cam "[jpg] src/dgi_jpeg_*.c", ddl_jpeg_open /
 * tanz_ready / tanz_encode / sort / close) drives the unit together with
 * the ZIMA program on SA core 0, which gets the actual encode commands
 * through its mailboxes (hw/misc/cxd90014_sa.c).  A still is encoded in
 * 125 vertical strips ("tanzaku"): Y and C arrive as IIB streams on the
 * unit's AIF channels 0 / 1 (bus 0x60000000), the code stream leaves on
 * channel 2 into DRAM.
 * Model: a write of +0x020 bit 0 = 1 raises status bit 0x10 after done-us
 * and bit 0x1000 after another done-us; IRQ = (status & +0x018) != 0.
 * Everything else reads back.  No data moves here: the scan data is
 * produced by the SA model when it answers the ZIMA commands.
 * hypothesis: the delays and the 0x10 -> 0x1000 order for every job.
 */

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qom/object.h"

#define TYPE_CXD_ZMA "cxd90014-zma"
OBJECT_DECLARE_SIMPLE_TYPE(CxdZmaState, CXD_ZMA)

#define ZMA_SIZE    0x1000
#define ZMA_STATUS  0x010
#define ZMA_ACK     0x014
#define ZMA_ENABLE  0x018
#define ZMA_GO      0x020
#define ZMA_DONE    0x10u

struct CxdZmaState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t r[ZMA_SIZE / 4];
    uint32_t status;
    uint32_t index;
    uint32_t done_us;
    uint32_t jobs;
    uint32_t phase;
    QEMUTimer *done;
    qemu_irq irq;
};

#define R(o) (s->r[(o) / 4])

static void zma_update(CxdZmaState *s)
{
    qemu_set_irq(s->irq, (s->status & R(ZMA_ENABLE)) != 0);
}

static void zma_done(void *opaque)
{
    CxdZmaState *s = opaque;

    if (!(s->phase++)) {
        s->status |= ZMA_DONE;          /* job accepted / started */
        timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)s->done_us * SCALE_US);
    } else {
        s->status |= 0x1000;            /* job finished */
        R(ZMA_GO) &= ~1u;
    }
    zma_update(s);
}

static uint64_t zma_read(void *opaque, hwaddr off, unsigned size)
{
    CxdZmaState *s = opaque;
    uint32_t v = off == ZMA_STATUS ? s->status : R(off);

    qemu_log_mask(LOG_UNIMP, "zma%u: rd 0x%03" HWADDR_PRIx " -> 0x%x\n",
                  s->index, off, v);
    return v;
}

static void zma_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    CxdZmaState *s = opaque;

    qemu_log_mask(LOG_UNIMP, "zma%u: wr 0x%03" HWADDR_PRIx " = 0x%" PRIx64
                  "\n", s->index, off, v);
    switch (off) {
    case ZMA_ACK:
        s->status &= ~(uint32_t)v;
        zma_update(s);
        return;
    case ZMA_ENABLE:
        R(off) = v;
        zma_update(s);
        return;
    case ZMA_GO:
        R(off) = v;
        if (v & 1) {
            s->jobs++;
            s->phase = 0;
            qemu_log_mask(LOG_UNIMP, "zma%u: job #%u op 0x%x\n", s->index, s->jobs,
                        R(0x100));
            timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (int64_t)s->done_us * SCALE_US);
        } else {
            timer_del(s->done);
        }
        return;
    }
    R(off) = v;
}

static const MemoryRegionOps zma_ops = {
    .read = zma_read, .write = zma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void zma_reset(DeviceState *dev)
{
    CxdZmaState *s = CXD_ZMA(dev);

    memset(s->r, 0, sizeof(s->r));
    s->status = 0;
    timer_del(s->done);
    zma_update(s);
}

static void zma_init(Object *obj)
{
    CxdZmaState *s = CXD_ZMA(obj);

    memory_region_init_io(&s->mr, obj, &zma_ops, s, "cxd90014-zma", ZMA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, zma_done, s);
}

static const Property zma_props[] = {
    DEFINE_PROP_UINT32("index", CxdZmaState, index, 0),
    DEFINE_PROP_UINT32("done-us", CxdZmaState, done_us, 500),
};

static void zma_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, zma_reset);
    device_class_set_props(dc, zma_props);
}

static const TypeInfo zma_info = {
    .name = TYPE_CXD_ZMA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdZmaState),
    .instance_init = zma_init,
    .class_init = zma_class_init,
};

static void zma_register(void)
{
    type_register_static(&zma_info);
}
type_init(zma_register)
