/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator); not part of voxivoid/a6000-qemu.
 */
/*
 * CXD90014 digital front end (DFE) of the A6000 (av-cam 3.21): the DFE
 * interrupt source controller and the sync-generator (SGC) start bits.
 *
 * Evidence (av-cam.bin 3.21, VA = file offset + 0x43541000):
 *
 * Interrupt controller, MMIO 0 at 0xFC01F000 (page):
 *   The DFE ISR 436CF279 is registered on GIC 136 (0x88) in av-cam's IRQ
 *   table at 0x43FD5E30 ({2, 0x88, 0, handler}).  It reads the pending
 *   source number from 0xFC01FF00 (43AD6B94 -> 43AD6942: base 0xFC000000
 *   + 0x1FF00), dispatches sources 0..13 through a tbb at 436CF284
 *   (callback table 0x43E7EBF0, registered by 436CF0C8) and ends with a
 *   write of 1 to the same register (43AD6B8A -> 43AD694E).
 *   Sources 0 and 1 are the P2S serialisers DFE0/DFE1 (436D59DC /
 *   436D5A18, "P2S(DFE0)/(DFE1) Callback"), whose units are 0xFC088300 /
 *   0xFC089300 in av-cam's P2S table 0x43BC14E8; their handlers ack the
 *   unit's 0x904 bit 0 (436D5FDC) before the callback.
 *   Model: 14 level-sensitive inputs; +0xF00 reads the lowest asserted
 *   input (0xFFFFFFFF when none, which the ISR rejects as > 13); a write
 *   of +0xF00 is the end of interrupt; the GIC line is high while any
 *   input is asserted.  Sources 0 and 1 are always driven; sources 4..7,
 *   9 and 10 only with the "still" property (below).  The other words of
 *   the page read back as written.
 *
 * The next two blocks belong to the simulated still capture and are
 * active only with the "still" property (the board sets it, and maps
 * MMIO 3, for still-capture=on).  Without it the path-status words read
 * back as written and "still-end" is ignored.
 *
 * HDMAC, MMIO 3 at 0xFC01D000 (page): the DFE's DMA engine
 *   (av-cam "HDMAC TransferMem" 436CF564, accessors 43AD67AA..43AD67FA,
 *   base 0xFC000000 + 0x1D000).  +0x00 global (0x80000000 written before a
 *   start); channel n (0..3) at +0x10 * n: +0x10 control, written
 *   0xA0800000 | (words - 1), bit 31 = busy (a start is refused with
 *   error 8 while it reads 1); +0x14 flags/status: 0x08000000 | 0x180000
 *   (interrupt on completion) or polled; bits 16..18 = completion status,
 *   0x50000 = OK (43AD6806 maps it to 0), cleared by writing them 0
 *   (436CF648); +0x18 source, +0x1C destination (DFE bus addresses,
 *   0x01xxxxxx).  Completion is DFE source 4 + n (ISR tbb cases 4..7 read
 *   the status with 436CF684(n)).
 *   Model: a start completes after HDMAC_US with status 0x50000 and, if
 *   0x180000 is set, asserts source 4 + n until the status is cleared.
 *   No data moves: the DFE bus (ZPD SRAM etc.) is not modelled [?].
 *
 * Path-end events, in the SGC window: 0xFC0A0014 = status of DFE source
 *   9 (ISR case 9, 436CFA94 reads it via 43AD6916 and acks it with a
 *   write-back, 436CF7DC), 0xFC0A0020 = status of source 10 (43AD6926,
 *   ack 436CF800).  Source 9's handler runs the callbacks registered with
 *   436CFAE0(mask, cb); 43AD68E0 maps the mask bits 0x1/0x2/0x10/0x20 to
 *   status bits 0x80000/0x100000/0x1000000/0x2000000.  The still capture's
 *   read-out path registers one (av-cam 436D477C, from 438C7DA4) whose
 *   callback 43AFF7EA sets flag 22 bit 0x200 for StartRdraw_AfterCap's
 *   F22_wait(0x600).
 *   Model: both status words are write-1-to-clear and drive their source
 *   while non-zero.  GPIO in DFE_SOURCES ("still frame end", pulsed by the
 *   input unit's Sgc1 at the end of a one-shot frame) sets all four path
 *   bits of 0xFC0A0014.  hypothesis: the DFE output paths finish with the
 *   sensor read-out frame.
 *
 * Sync generators, MMIO 1 at 0xFC0A0000 (64 KiB) and MMIO 2 at
 *   0xFC099000 (4 KiB):
 *   DFECore SGC objects ("DrvSGC%d", "imgSGC", "OfSGC", "OutSGC",
 *   "ZpdPreSGC", "BlkSGC%d", "RcvSGC%d") check before each frame that
 *   the previous frame was started: vtable slot +0x14 (43AD758C ->
 *   436D1DAC) returns base+0xA1110 bit 0, and while it is still 1 av-cam
 *   prints "[DFECore]: xxxSGC:Last frame is not started." (436D2058..).
 *   The register blocks are at a 0x100 stride (0xFC0A1100 DrvSGC0,
 *   0xFC0A2100 DrvSGC1 = base 0xFC001000 + 0xA1100, ...); during a half
 *   press av-cam writes +0x10 = 1 on 0xFC0A1100/1400/2300/2600/2700 and
 *   0xFC099100 and polls it.
 *   Model: bit 0 of every +0x10 word is a start request that the device
 *   accepts at the next frame start, i.e. it reads 1 until the next
 *   33367 us frame boundary (the engine frame, docs/reference/
 *   RE_ENGINE_TICK.md in voxivoid/a6000-qemu) and 0
 *   after.  hypothesis: the clear point (frame start) and the frame period
 *   for the high-speed DFE sequence.  Everything else reads back.
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_CXD_DFE "cxd90014-dfe"
OBJECT_DECLARE_SIMPLE_TYPE(DfeState, CXD_DFE)

#define DFE_SOURCES   14
#define FRAME_US      33367
#define SGC_A_SIZE    0x10000           /* 0xFC0A0000 */
#define SGC_B_SIZE    0x1000            /* 0xFC099000 */
#define HDMAC_CH      4
#define ST9_OFF       0x0014            /* in the 0xFC0A0000 window */
#define ST10_OFF      0x0020
#define ST9_PATHS     0x03180000u
#define HDMAC_US      20                /* hypothesis */

struct DfeState {
    SysBusDevice parent_obj;
    MemoryRegion intc_mr, sga_mr, sgb_mr, hd_mr;
    bool still;                     /* simulated still capture parts */
    uint32_t hd[0x1000 / 4];
    QEMUTimer *hd_t[HDMAC_CH];
    uint32_t intc[0x1000 / 4];
    GHashTable *sgc;                    /* sparse readback, key = window|off */
    uint32_t level;                     /* asserted sources */
    qemu_irq irq;
    QEMUTimer *frame;
    unsigned pending_starts;
};

static void dfe_update(DfeState *s)
{
    qemu_set_irq(s->irq, s->level != 0);
}

static void dfe_set_source(void *opaque, int n, int level)
{
    DfeState *s = opaque;
    if (level) {
        s->level |= 1u << n;
    } else {
        s->level &= ~(1u << n);
    }
    trace_cxd_dfe_source(n, level);
    dfe_update(s);
}

static uint64_t intc_read(void *opaque, hwaddr off, unsigned size)
{
    DfeState *s = opaque;
    if (off == 0xF00) {
        return s->level ? ctz32(s->level) : 0xFFFFFFFFu;
    }
    return s->intc[off / 4];
}

static void intc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    DfeState *s = opaque;
    if (off == 0xF00) {
        dfe_update(s);                  /* end of interrupt */
        return;
    }
    s->intc[off / 4] = v;
}

static const MemoryRegionOps intc_ops = {
    .read = intc_read, .write = intc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- HDMAC ---- */

#define HD_CTL(n)   ((0x10 + 0x10 * (n)) / 4)
#define HD_STAT(n)  ((0x14 + 0x10 * (n)) / 4)

static void hd_done(DfeState *s, int n)
{
    s->hd[HD_CTL(n)] &= ~0x80000000u;
    s->hd[HD_STAT(n)] = (s->hd[HD_STAT(n)] & ~0x70000u) | 0x50000u;
    trace_cxd_dfe_hdmac(n, 1, s->hd[HD_STAT(n)]);
    if (s->hd[HD_STAT(n)] & 0x180000u) {
        dfe_set_source(s, 4 + n, 1);
    }
}

static void hd_done0(void *o) { hd_done(o, 0); }
static void hd_done1(void *o) { hd_done(o, 1); }
static void hd_done2(void *o) { hd_done(o, 2); }
static void hd_done3(void *o) { hd_done(o, 3); }

static uint64_t hd_read(void *opaque, hwaddr off, unsigned size)
{
    DfeState *s = opaque;
    return s->hd[off / 4];
}

static void hd_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    DfeState *s = opaque;
    int n = (int)(off / 0x10) - 1;

    s->hd[off / 4] = v;
    if (n < 0 || n >= HDMAC_CH) {
        return;
    }
    if ((off & 0xF) == 0x0 && (v & 0x80000000u)) {
        trace_cxd_dfe_hdmac(n, 0, (uint32_t)v);
        timer_mod(s->hd_t[n], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  HDMAC_US * SCALE_US);
    } else if ((off & 0xF) == 0x4 && !(v & 0x70000u)) {
        dfe_set_source(s, 4 + n, 0);    /* status cleared: ack */
    }
}

static const MemoryRegionOps hd_ops = {
    .read = hd_read, .write = hd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- SGC windows ---- */

static uint32_t sgc_get(DfeState *s, uint32_t key)
{
    return GPOINTER_TO_UINT(g_hash_table_lookup(s->sgc,
                                                GUINT_TO_POINTER(key)));
}

static void sgc_put(DfeState *s, uint32_t key, uint32_t v)
{
    g_hash_table_insert(s->sgc, GUINT_TO_POINTER(key), GUINT_TO_POINTER(v));
}

static gboolean sgc_accept(gpointer k, gpointer v, gpointer opaque)
{
    DfeState *s = opaque;
    uint32_t key = GPOINTER_TO_UINT(k), val = GPOINTER_TO_UINT(v);
    if ((key & 0xFF) == 0x10 && (val & 1)) {
        g_hash_table_insert(s->sgc, k, GUINT_TO_POINTER(val & ~1u));
        trace_cxd_dfe_sgc_start(key);
    }
    return FALSE;
}

static void dfe_frame(void *opaque)
{
    DfeState *s = opaque;
    /* collect first: inserting while iterating a GHashTable is not safe */
    GList *keys = g_hash_table_get_keys(s->sgc);
    for (GList *l = keys; l; l = l->next) {
        sgc_accept(l->data, g_hash_table_lookup(s->sgc, l->data), s);
    }
    g_list_free(keys);
    s->pending_starts = 0;
}

static void dfe_arm_frame(DfeState *s)
{
    if (!timer_pending(s->frame)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        int64_t period = FRAME_US * SCALE_US;
        timer_mod(s->frame, (now / period + 1) * period);
    }
}

static uint64_t sgc_read(DfeState *s, uint32_t win, hwaddr off)
{
    return sgc_get(s, win | off);
}

static void sgc_write(DfeState *s, uint32_t win, hwaddr off, uint64_t v)
{
    sgc_put(s, win | off, v);
    if ((off & 0xFF) == 0x10 && (v & 1)) {
        s->pending_starts++;
        dfe_arm_frame(s);
    }
}

static void path_update(DfeState *s)
{
    dfe_set_source(s, 9, sgc_get(s, ST9_OFF) != 0);
    dfe_set_source(s, 10, sgc_get(s, ST10_OFF) != 0);
}

static uint64_t sga_read(void *o, hwaddr off, unsigned size)
{
    return sgc_read(o, 0x00000000, off);
}

static void sga_write(void *o, hwaddr off, uint64_t v, unsigned size)
{
    DfeState *s = o;
    if (s->still && (off == ST9_OFF || off == ST10_OFF)) {
        sgc_put(s, off, sgc_get(s, off) & ~(uint32_t)v);   /* W1C */
        path_update(s);
        return;
    }
    sgc_write(o, 0x00000000, off, v);
}

static void dfe_still_end(void *opaque, int n, int level)
{
    DfeState *s = opaque;
    if (level && s->still) {
        sgc_put(s, ST9_OFF, sgc_get(s, ST9_OFF) | ST9_PATHS);
        trace_cxd_dfe_source(9, 2);
        path_update(s);
    }
}

static uint64_t sgb_read(void *o, hwaddr off, unsigned size)
{
    return sgc_read(o, 0x00100000, off);
}

static void sgb_write(void *o, hwaddr off, uint64_t v, unsigned size)
{
    sgc_write(o, 0x00100000, off, v);
}

static const MemoryRegionOps sga_ops = {
    .read = sga_read, .write = sga_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps sgb_ops = {
    .read = sgb_read, .write = sgb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dfe_reset(DeviceState *dev)
{
    DfeState *s = CXD_DFE(dev);
    memset(s->intc, 0, sizeof(s->intc));
    memset(s->hd, 0, sizeof(s->hd));
    for (int n = 0; n < HDMAC_CH; n++) {
        timer_del(s->hd_t[n]);
    }
    g_hash_table_remove_all(s->sgc);
    s->level = 0;
    s->pending_starts = 0;
    timer_del(s->frame);
    dfe_update(s);
}

static void dfe_init(Object *obj)
{
    DfeState *s = CXD_DFE(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->sgc = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&s->intc_mr, obj, &intc_ops, s, "dfe-intc", 0x1000);
    memory_region_init_io(&s->sga_mr, obj, &sga_ops, s, "dfe-sgc-a",
                          SGC_A_SIZE);
    memory_region_init_io(&s->sgb_mr, obj, &sgb_ops, s, "dfe-sgc-b",
                          SGC_B_SIZE);
    sysbus_init_mmio(sbd, &s->intc_mr);
    sysbus_init_mmio(sbd, &s->sga_mr);
    sysbus_init_mmio(sbd, &s->sgb_mr);
    memory_region_init_io(&s->hd_mr, obj, &hd_ops, s, "dfe-hdmac", 0x1000);
    sysbus_init_mmio(sbd, &s->hd_mr);
    s->hd_t[0] = timer_new_ns(QEMU_CLOCK_VIRTUAL, hd_done0, s);
    s->hd_t[1] = timer_new_ns(QEMU_CLOCK_VIRTUAL, hd_done1, s);
    s->hd_t[2] = timer_new_ns(QEMU_CLOCK_VIRTUAL, hd_done2, s);
    s->hd_t[3] = timer_new_ns(QEMU_CLOCK_VIRTUAL, hd_done3, s);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in(DEVICE(obj), dfe_set_source, DFE_SOURCES);
    qdev_init_gpio_in_named(DEVICE(obj), dfe_still_end, "still-end", 1);
    s->frame = timer_new_ns(QEMU_CLOCK_VIRTUAL, dfe_frame, s);
}

static const Property dfe_props[] = {
    DEFINE_PROP_BOOL("still", DfeState, still, false),
};

static void dfe_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_props(DEVICE_CLASS(klass), dfe_props);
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
