/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * CXD90014 / CXD90045 ADC unit: PA 0xF2406000 + 0x1000*u, GIC 215 + u.
 *
 * Adapted from Oein/a5000-emulator qemu-overlay/hw/misc/cxd90014_adc.c
 * (GPL-2.0, Park SungHyun), unchanged except this header.  The a6400
 * av-cam registers liro-215/216 and touches 0xF2406000/0xF2407000;
 * its input.ko ADC key ranges all end at or below 0x304, so 1023 reads
 * as "released" there too (E0526).
 *
 * Original description (a5000):
 * From av-cam.bin (docs/RE_AVCAM_IRQ_BOOT.md, 0x4391722c result reader):
 *   +0x00 channel mask   +0x04 bit0 start   +0x08 mode (2 = continuous [?])
 *   +0x0C bit0 IRQ status, bit4 ack, bit8 IRQ enable   +0x10 bit0 busy
 *   +0x14 + 4*ch  result (u16, 10 bit), 12 channels
 *   +0x44 (div<<8)|n, +0x48 timing
 * All results read 1023: every resistor-ladder key released, zoom lever in
 * its neutral band (input.ko key table, docs/RE_INPUT_I2C_POWER.md).
 * The board drives levels with cxd90014_adc_set() (key front end in
 * hw/arm/sony_a5000.c).
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "hw/misc/cxd90014_adc.h"
#include "hw/core/qdev-properties.h"

#define TYPE_CXD_ADC "cxd90014-adc"
OBJECT_DECLARE_SIMPLE_TYPE(AdcState, CXD_ADC)

struct AdcState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t reg[0x100 / 4];
    uint16_t result[12];
    QEMUTimer *t;
    qemu_irq irq;
    /* Board option: one channel that reads a fixed level after reset. */
    int32_t fixed_channel;
    uint32_t fixed_level;
};

static void adc_update(AdcState *s)
{
    qemu_set_irq(s->irq, (s->reg[0x0C / 4] & 0x101) == 0x101);
}

static void adc_done(void *opaque)
{
    AdcState *s = opaque;
    s->reg[0x0C / 4] |= 1;
    adc_update(s);
    if ((s->reg[0x08 / 4] & 3) == 2 && (s->reg[0x04 / 4] & 1)) {
        timer_mod(s->t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
    }
}

static uint64_t adc_read(void *opaque, hwaddr off, unsigned size)
{
    AdcState *s = opaque;
    if (off >= 0x14 && off < 0x14 + 4 * 12) {
        return s->result[(off - 0x14) / 4];
    }
    if (off == 0x10) {
        return 0;                       /* never busy */
    }
    return s->reg[off / 4];
}

static void adc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    AdcState *s = opaque;
    if (off == 0x0C) {
        if (v & 0x10) {
            v &= ~0x11u;
            s->reg[0x0C / 4] &= ~1u;    /* ack */
        }
        s->reg[0x0C / 4] = (s->reg[0x0C / 4] & 1) | (v & ~1u);
        adc_update(s);
        return;
    }
    s->reg[off / 4] = v;
    if (off == 0x04 && (v & 1)) {
        timer_mod(s->t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_US);
    }
}

static const MemoryRegionOps adc_ops = {
    .read = adc_read, .write = adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
};

void cxd90014_adc_set(DeviceState *dev, int ch, uint16_t level)
{
    AdcState *s = CXD_ADC(dev);
    if (ch >= 0 && ch < 12) {
        s->result[ch] = level & 0x3ff;
    }
}

static void adc_reset(DeviceState *dev)
{
    AdcState *s = CXD_ADC(dev);
    memset(s->reg, 0, sizeof(s->reg));
    for (int i = 0; i < 12; i++) {
        s->result[i] = 1023;
    }
    if (s->fixed_channel >= 0 && s->fixed_channel < 12) {
        s->result[s->fixed_channel] = s->fixed_level & 0x3ff;
    }
    timer_del(s->t);
}

static void adc_init(Object *obj)
{
    AdcState *s = CXD_ADC(obj);
    memory_region_init_io(&s->mr, obj, &adc_ops, s, "cxd-adc", 0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->t = timer_new_ns(QEMU_CLOCK_VIRTUAL, adc_done, s);
}

static const VMStateDescription vmstate_cxd_adc = {
    .name = "cxd90014-adc",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, AdcState, 0x100 / 4),
        VMSTATE_UINT16_ARRAY(result, AdcState, 12),
        VMSTATE_TIMER_PTR(t, AdcState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property adc_properties[] = {
    DEFINE_PROP_INT32("fixed-channel", AdcState, fixed_channel, -1),
    DEFINE_PROP_UINT32("fixed-level", AdcState, fixed_level, 1023),
};

static void adc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->vmsd = &vmstate_cxd_adc;
    device_class_set_props(dc, adc_properties);
    device_class_set_legacy_reset(dc, adc_reset);
}

static const TypeInfo adc_info = {
    .name = TYPE_CXD_ADC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AdcState),
    .instance_init = adc_init,
    .class_init = adc_class_init,
};

static void adc_register(void)
{
    type_register_static(&adc_info);
}
type_init(adc_register)
