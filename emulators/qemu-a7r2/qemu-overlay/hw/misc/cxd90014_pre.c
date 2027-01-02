/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/hw/misc/cxd90014_pre.c.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator); not part of voxivoid/a6000-qemu.
 */
/*
 * CXD90014 front-end unit at 0xF3040000 (GIC 73), command level only.
 * Its AIF channel group is 0xF3041000 (hw/dma/cxd90014_aif.c).
 *
 * av-cam 3.21 (VA = file offset + 0x43541000), driver 436CEA5C..436CEDA0:
 *   acquire 436CEA5C  returns 2 (busy) while the driver object is held
 *   start   436CEB20  programs the unit, stores the completion callback,
 *                     clears status bit 1 and sets enable bit 1
 *   ISR     436CEBD8  (IRQ table {2, 73}): reads +0x004 & 0xF; if bit 1 is
 *                     set it clears enable bit 1 and calls the callback,
 *                     which lets the owner release the unit; then writes
 *                     the status back (W1C)
 *   +0x004  status, low 4 bits, write-1-to-clear (accessors 436CED34/54)
 *   +0x008  interrupt enable (bit 1: 436CED64)
 * A half press starts one job here (AIF 0xF3041000 ch0, an IIB stream).
 * Without the completion the unit stays acquired, and the stage after the
 * still JPEG encode (438C5D18) retries its acquire forever, so no file is
 * written.
 * Model: the completion of AIF group 0xF3041000 (GPIO in 0) sets status
 * bit 1; IRQ = (status & enable & 0xF) != 0.  Everything else reads back.
 * hypothesis: that the job ends with its input transfer.
 */

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

#define TYPE_CXD_PRE "cxd90014-pre"
OBJECT_DECLARE_SIMPLE_TYPE(CxdPreState, CXD_PRE)

#define PRE_SIZE    0x1000
#define PRE_STATUS  0x004
#define PRE_ENABLE  0x008

struct CxdPreState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t r[PRE_SIZE / 4];
    qemu_irq irq;
};

#define R(o) (s->r[(o) / 4])

static void pre_update(CxdPreState *s)
{
    qemu_set_irq(s->irq, (R(PRE_STATUS) & R(PRE_ENABLE) & 0xF) != 0);
}

static void pre_job_end(void *opaque, int n, int level)
{
    CxdPreState *s = opaque;

    if (level) {
        R(PRE_STATUS) |= 2;
        pre_update(s);
    }
}

static uint64_t pre_read(void *opaque, hwaddr off, unsigned size)
{
    CxdPreState *s = opaque;

    qemu_log_mask(LOG_UNIMP, "pre: rd 0x%03" HWADDR_PRIx " -> 0x%x\n",
                  off, R(off));
    return R(off);
}

static void pre_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    CxdPreState *s = opaque;

    qemu_log_mask(LOG_UNIMP, "pre: wr 0x%03" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                  off, v);
    if (off == PRE_STATUS) {
        R(off) &= ~(uint32_t)v;
    } else {
        R(off) = v;
    }
    pre_update(s);
}

static const MemoryRegionOps pre_ops = {
    .read = pre_read, .write = pre_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void pre_reset(DeviceState *dev)
{
    CxdPreState *s = CXD_PRE(dev);

    memset(s->r, 0, sizeof(s->r));
    pre_update(s);
}

static void pre_init(Object *obj)
{
    CxdPreState *s = CXD_PRE(obj);

    memory_region_init_io(&s->mr, obj, &pre_ops, s, "cxd90014-pre", PRE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in(DEVICE(obj), pre_job_end, 1);
}

static void pre_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), pre_reset);
}

static const TypeInfo pre_info = {
    .name = TYPE_CXD_PRE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdPreState),
    .instance_init = pre_init,
    .class_init = pre_class_init,
};

static void pre_register(void)
{
    type_register_static(&pre_info);
}
type_init(pre_register)
