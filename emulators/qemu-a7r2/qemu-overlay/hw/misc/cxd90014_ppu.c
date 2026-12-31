/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/hw/misc/cxd90014_ppu.c.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator); not part of voxivoid/a6000-qemu.
 */
/*
 * CXD90014 still pipeline unit at 0xF3850000 / 0xF3950000 (GIC 74 / 75),
 * command level only.
 *
 * av-cam 3.21 (VA = file offset + 0x43541000): register accessors
 * 436BFAA4.. (+0x000..), 436C01B8.. (+0x500), 436C12C0 / 436C12E8
 * (+0x610).  The strip ("tanzaku") stage of SDF CCNR_ENCODE programs the
 * strip geometry (+0x024 = lines, +0x028 = width), a source address
 * (+0x4A0) and an IIB destination (+0x4A4 = 0x6000xxxx), then writes
 * +0x500 = 0, 1.
 *   ISR 436BD2A8 (IRQ table {2, 74}) / 436BD2E8 ({2, 75}): reads +0x610,
 *   writes the value back (W1C), calls the two registered callbacks with
 *   error = (status & 0x0F000000) != 0.
 * Model: +0x500 bit 0 = 1 sets status bit 0 after done-us; the interrupt
 * is asserted while +0x610 != 0. The optional A7R2 movie display path
 * below uses a separate address register from the still strip path.
 * hypothesis: status bit 0 as the "done" bit (the ISR only tests the error
 * bits), the delay, and that +0x500 is the start strobe.
 */

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/dma/cxd90014_aif.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

#define TYPE_CXD_PPU "cxd90014-ppu"
OBJECT_DECLARE_SIMPLE_TYPE(CxdPpuState, CXD_PPU)

#define PPU_SIZE    0x2000
#define PPU_START   0x500
#define PPU_STATUS  0x610

struct CxdPpuState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t r[PPU_SIZE / 4];
    uint32_t index;
    uint32_t done_us;
    DeviceState *preview;
    bool movie_luma;
    uint32_t movie_bus;
    uint32_t frame;
    QEMUTimer *done;
    qemu_irq irq;
};

#define R(o) (s->r[(o) / 4])

static void ppu_update(CxdPpuState *s)
{
    qemu_set_irq(s->irq, R(PPU_STATUS) != 0);
}

/*
 * Compare AlphaPrism E3000007 and emulators PR #24. The 4.01 PAL 25p
 * trace alternates two 3840 * 2160 allocations. Each unit covers 1984
 * samples locally, of which 1920 go to the shared surface. Restrict this
 * test layout to those two allocations and the matching split program.
 * The monitor at +0x420 is a separate allocation.
 */
static uint32_t ppu_movie_bus(CxdPpuState *s)
{
    unsigned side = s->index;
    uint32_t bus = R(0x4a4);

    if (!s->movie_luma || !s->preview || side > 1 ||
        R(0x24) != 1984 || R(0x28) != 2160 ||
        R(0x2c) != 1984 || R(0x30) != 540 ||
        R(0xa0) != side || R(0xf8) != side * 1856 ||
        R(0x400) != 0x64000000u + (side << 24) ||
        R(0x46c) != 7680 || R(0x4b0) != 64 * (1 + side) ||
        R(0x1c00) != 1 || R(0x1c04) != 2 - side ||
        R(0x1c30) != side) {
        return 0;
    }
    if (bus != 0x1b7c6000 + side * 1920 &&
        bus != 0x1bfaf000 + side * 1920) {
        return 0;
    }
    return bus;
}

static void ppu_done(void *opaque)
{
    CxdPpuState *s = opaque;

    if (s->movie_bus) {
        cxd90014_aif_movie_luma(s->preview, s->index, s->movie_bus, s->frame);
        s->movie_bus = 0;
    }
    /* Compare AlphaPrism E0825 and Oein movie/0007. 7RM2 ch51 matches
     * +0x420, not +0x4a4. Match only the split 4K monitor job. */
    if (s->preview && R(0x24) == 1984 && R(0x28) == 2160 &&
        R(0x2c) == 1984 && R(0x30) == 540) {
        cxd90014_aif_movie_preview(s->preview, s->index, R(0x420), s->frame++);
    }
    R(PPU_STATUS) |= 1;
    ppu_update(s);
}

static uint64_t ppu_read(void *opaque, hwaddr off, unsigned size)
{
    CxdPpuState *s = opaque;

    qemu_log_mask(LOG_UNIMP, "ppu%u: rd 0x%03" HWADDR_PRIx " -> 0x%x\n",
                  s->index, off, R(off));
    return R(off);
}

static void ppu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    CxdPpuState *s = opaque;

    qemu_log_mask(LOG_UNIMP, "ppu%u: wr 0x%03" HWADDR_PRIx " = 0x%" PRIx64
                  "\n", s->index, off, v);
    switch (off) {
    case PPU_STATUS:
        R(off) &= ~(uint32_t)v;
        ppu_update(s);
        return;
    case PPU_START:
        R(off) = v;
        if (v & 1) {
            s->movie_bus = ppu_movie_bus(s);
            timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (int64_t)s->done_us * SCALE_US);
        }
        return;
    }
    R(off) = v;
}

static const MemoryRegionOps ppu_ops = {
    .read = ppu_read, .write = ppu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void ppu_reset(DeviceState *dev)
{
    CxdPpuState *s = CXD_PPU(dev);

    memset(s->r, 0, sizeof(s->r));
    s->movie_bus = 0;
    s->frame = 0;
    timer_del(s->done);
    ppu_update(s);
}

static void ppu_init(Object *obj)
{
    CxdPpuState *s = CXD_PPU(obj);

    memory_region_init_io(&s->mr, obj, &ppu_ops, s, "cxd90014-ppu", PPU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, ppu_done, s);
}

static const Property ppu_props[] = {
    DEFINE_PROP_BOOL("movie-luma", CxdPpuState, movie_luma, false),
    DEFINE_PROP_LINK("preview", CxdPpuState, preview, "cxd90014-aif",
                     DeviceState *),
    DEFINE_PROP_UINT32("index", CxdPpuState, index, 0),
    DEFINE_PROP_UINT32("done-us", CxdPpuState, done_us, 1000),
};

static void ppu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, ppu_reset);
    device_class_set_props(dc, ppu_props);
}

static const TypeInfo ppu_info = {
    .name = TYPE_CXD_PPU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdPpuState),
    .instance_init = ppu_init,
    .class_init = ppu_class_init,
};

static void ppu_register(void)
{
    type_register_static(&ppu_info);
}
type_init(ppu_register)
