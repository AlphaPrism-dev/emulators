/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * CXD90014 digital front end, ILCE-7RM2 4.01.
 *
 * Based on the register behaviour documented for the ILCE-6000 by
 * Kagander (AlphaPrism-dev/emulators d04e443). See docs/reference/
 * RE_FRONTEND.md for the A7R2 IRQ dispatch and transfer observations.
 * The two P2S sources and still read-out path drive the controller.
 * A frame accepts pending sync starts but does not generate image data.
 */
#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "qemu/module.h"
#include "qemu/bitops.h"
#include "qemu/timer.h"

#define TYPE_CXD_DFE "cxd90014-dfe"
OBJECT_DECLARE_SIMPLE_TYPE(DfeState, CXD_DFE)

enum { DFE_INTC, DFE_SGC, DFE_PRE, DFE_GRL, DFE_PATH, DFE_HD, DFE_WINDOWS };
#define HD_CHANNELS 4
#define HD_START    0x80000000u
#define HD_RESULT   0x00070000u
#define HD_ENABLE   0x00180000u

typedef struct DfeChannel {
    DfeState *dfe;
    unsigned index;
    QEMUTimer *timer;
} DfeChannel;
#define PAGE_BYTES 0x1000
#define DFE_EOI    0xf00
#define PATH_STATUS 0x14
#define PATH_ENABLE 0x18
#define PATH_MASK   0x03180000u /* 0x43b87994: paths 1, 2, 0x10, 0x20 */

typedef struct DfeWindow {
    MemoryRegion mr;
    DfeState *dfe;
    uint32_t regs[2 * PAGE_BYTES / 4];
} DfeWindow;

struct DfeState {
    SysBusDevice parent_obj;
    DfeWindow win[DFE_WINDOWS];
    DfeChannel hd[HD_CHANNELS];
    qemu_irq irq;
    uint32_t pending;
};

static void dfe_source(void *opaque, int source, int level)
{
    DfeState *s = opaque;

    s->pending = deposit32(s->pending, source, 1, !!level);
    qemu_set_irq(s->irq, !!s->pending);
}

/* 43b8785e..43b878b0, ISR dispatch 4370c9d6..4370ca30. As in
 * Kagander's CXD90014 model (AlphaPrism-dev/emulators 397cf29f),
 * assume completion in 20 us. No sensor SRAM data is transferred. */
static void dfe_hd_done(void *opaque)
{
    DfeChannel *ch = opaque;
    uint32_t *r = &ch->dfe->win[DFE_HD].regs[4 * (1 + ch->index)];

    r[0] &= ~HD_START;
    r[1] = (r[1] & ~HD_RESULT) | 0x50000;
    dfe_source(ch->dfe, 4 + ch->index, r[1] & HD_ENABLE);
}

static void dfe_hd_write(DfeWindow *w, unsigned off, uint32_t value)
{
    unsigned n = off / 16 - 1;

    w->regs[off / 4] = value;
    if (n >= HD_CHANNELS) {
        return;
    }
    if ((off & 15) == 0) {
        DfeChannel *ch = &w->dfe->hd[n];

        if (value & HD_START) {
            timer_mod(ch->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      20 * SCALE_US);
        } else {
            timer_del(ch->timer);
        }
    } else if ((off & 15) == 4 && !(value & HD_RESULT)) {
        dfe_source(w->dfe, 4 + n, 0);
    }
}

static void dfe_path_update(DfeState *s)
{
    uint32_t *r = s->win[DFE_PATH].regs;

    dfe_source(s, 9, r[PATH_STATUS / 4] & r[PATH_ENABLE / 4] & PATH_MASK);
}

static void dfe_raster(void *opaque, int continuous, int level)
{
    DfeState *s = opaque;
    uint32_t *r = s->win[DFE_PATH].regs;

    if (level) {
        /* 4.01 registers mask 0x23 for the one-shot read and 0x10
         * for a subsequent job while continuous input has resumed. */
        uint32_t mask = continuous ? 0x01000000u : 0x02180000u;
        uint32_t done = r[PATH_ENABLE / 4] & mask;

        if (done) {
            r[PATH_STATUS / 4] |= done;
            dfe_path_update(s);
        }
    }
}

static void dfe_frame(void *opaque, int pin, int level)
{
    DfeState *s = opaque;
    /* Relative to FC0A1000, not FC0A0000. 4.01's Rcv, Blk, Of and Out
     * request bits are at FC0A1210/1310/1610/1710 on the first bank.
     * Keep the second bank and leave FC0A0110 alone. */
    static const unsigned starts[] = {
        0x110, 0x210, 0x310, 0x410, 0x610, 0x710,
        0x1210, 0x1310, 0x1610, 0x1710,
    };

    if (!level) {
        return;
    }
    for (size_t i = 0; i < ARRAY_SIZE(starts); i++) {
        s->win[DFE_SGC].regs[starts[i] / 4] &= ~1u;
    }
    s->win[DFE_PRE].regs[0x110 / 4] &= ~1u;
}

static uint64_t dfe_read(void *opaque, hwaddr off, unsigned size)
{
    DfeWindow *w = opaque;
    DfeState *s = w->dfe;

    if (w == &s->win[DFE_INTC] && off == DFE_EOI) {
        return s->pending ? ctz32(s->pending) : UINT32_MAX;
    }
    if (w == &s->win[DFE_GRL] && off == 0x48) {
        /* 4371a690/4371a6a0 set/clear PLL enable. 4371a6b0 polls
         * ready for the same transition. Assume immediate lock. */
        return (w->regs[0x48 / 4] & ~1u) | (w->regs[0x44 / 4] & 1);
    }
    return w->regs[off / 4];
}

static void dfe_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    DfeWindow *w = opaque;

    if (w == &w->dfe->win[DFE_HD]) {
        dfe_hd_write(w, off, val);
        return;
    }
    if (w == &w->dfe->win[DFE_INTC] && off == DFE_EOI) {
        /* Level sources drop on their peripheral W1C. */
        return;
    }
    if (w == &w->dfe->win[DFE_PATH] &&
        (off == PATH_STATUS || off == PATH_ENABLE)) {
        if (off == PATH_STATUS) {
            w->regs[off / 4] &= ~(uint32_t)val;
        } else {
            w->regs[off / 4] = val;
        }
        dfe_path_update(w->dfe);
        return;
    }
    w->regs[off / 4] = val;
}

static const MemoryRegionOps dfe_ops = {
    .read = dfe_read,
    .write = dfe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dfe_reset(DeviceState *dev)
{
    DfeState *s = CXD_DFE(dev);

    for (int i = 0; i < DFE_WINDOWS; i++) {
        memset(s->win[i].regs, 0, sizeof(s->win[i].regs));
    }
    for (int n = 0; n < HD_CHANNELS; n++) {
        timer_del(s->hd[n].timer);
    }
    s->pending = 0;
    qemu_set_irq(s->irq, 0);
}

static void dfe_init(Object *obj)
{
    DfeState *s = CXD_DFE(obj);
    static const char *const names[] = {
        "dfe-intc", "dfe-sgc", "dfe-pre", "dfe-grl", "dfe-path",
        "dfe-hdmac",
    };

    for (int n = 0; n < HD_CHANNELS; n++) {
        DfeChannel *ch = &s->hd[n];

        ch->dfe = s;
        ch->index = n;
        ch->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dfe_hd_done, ch);
    }
    for (int i = 0; i < DFE_WINDOWS; i++) {
        DfeWindow *w = &s->win[i];
        w->dfe = s;
        memory_region_init_io(&w->mr, obj, &dfe_ops, w, names[i],
                              i == DFE_SGC ? 2 * PAGE_BYTES : PAGE_BYTES);
        sysbus_init_mmio(SYS_BUS_DEVICE(obj), &w->mr);
    }
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in(DEVICE(obj), dfe_source, 2);
    qdev_init_gpio_in_named(DEVICE(obj), dfe_frame, "frame", 1);
    qdev_init_gpio_in_named(DEVICE(obj), dfe_raster, "raster", 2);
}

static void dfe_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), dfe_reset);
}

static const TypeInfo dfe_info = {
    .name = TYPE_CXD_DFE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DfeState),
    .instance_init = dfe_init,
    .class_init = dfe_class_init,
};

static void dfe_register(void)
{
    type_register_static(&dfe_info);
}
type_init(dfe_register)
