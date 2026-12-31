/*
 * CXD90014 OPD block (a5000, fw 1.10).
 *
 * Spec: docs/RE_RAW_DEVELOP.md §4 and §7.3.  Addresses below are av-cam.bin
 * VAs (load address 0x43541000, Thumb).
 *
 * PA 0xF3030000..0xF3031FFF.  Four interrupt units share one layout:
 *   unit 0  +0x100  IRQ 67  ISR 436AC9B4  handler 43ADF086 set_flg(29, st)
 *   unit 1  +0x140  IRQ 68  ISR 436AC9D0  handler 439836D4
 *   unit 2  +0x200  IRQ 69  ISR 436AC9EC  handler 43983750 (IDT sync pass)
 *   unit 3  +0x300  IRQ 70  ISR 436ACA08  handler 43983710
 * (av-cam IRQ records at 0x43E9510C; handlers installed by 43983668 after
 * IDT init 4397BB1C succeeds.)
 *   unit +0x04  status byte, write-1-to-clear (the ISRs write back what they
 *               read; 43A49198 writes 0xFF to all four at init)
 *   unit +0x08  source enable byte (0xFF armed, 0 idle; 43A49190)
 *   IRQ_k level = (status_k & enable_k) != 0.
 *   +0x00C      control.  A write with bit 1 going 0 -> 1 (436ADA9C, the
 *               "start" of the synchronous IDT pass 43973F50) completes
 *               after start-us by setting status bit 0 in every unit whose
 *               enable is non-zero, and clearing bit 1 again.
 *               hypothesis: which unit belongs to which job (only unit 2 /
 *               IRQ 69 is proven, for 43973F50), which status bit the
 *               hardware sets (the handlers do not test it), the self-clear
 *               of bit 1 and the delay.
 *   +0x000..+0x008, unit +0x00/+0x0C, 0xF3031000..0xF30317FF (OPD tables;
 *               436ADB7A clears 512 words at 0xF3031000) and +0x17C0..
 *               +0x17FC (FOPD output address 0x9EC00000 at +0x17C0,
 *               439739F0): read back as written.
 * With still-grid enabled, a still pass also writes synthetic statistics.
 * live-grid separately enables synthetic 99-zone live metering on A7R II.
 */

#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_CXD_OPD "cxd90014-opd"
OBJECT_DECLARE_SIMPLE_TYPE(CxdOpdState, CXD_OPD)

#define OPD_SIZE    0x2000
#define OPD_CTRL    0x00C
#define OPD_START   0x2u
#define OPD_NUNIT   4
#define OPD_MODE    0x1084
#define OPD_LAYOUT  0x1098
#define OPD_RESULT  0x109c
#define OPD_KIND    0xf48
#define OPD_COLS    11
#define OPD_ROWS    9

static const hwaddr opd_unit[OPD_NUNIT] = { 0x100, 0x140, 0x200, 0x300 };

struct CxdOpdState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t r[OPD_SIZE / 4];
    uint64_t base;
    uint32_t start_us;
    bool still_grid;
    bool live_grid;
    uint32_t live_layout;
    uint32_t live_result;
    QEMUTimer *done;
    qemu_irq irq[OPD_NUNIT];
};

#define R(o) (s->r[(o) / 4])

static void opd_update(CxdOpdState *s)
{
    for (int k = 0; k < OPD_NUNIT; k++) {
        qemu_set_irq(s->irq[k], (R(opd_unit[k] + 4) &
                                 R(opd_unit[k] + 8) & 0xFF) != 0);
    }
}

/*
 * Compare AlphaPrism's A6000 OPD model. The 4.01 loop at 439031bc
 * reads 11 cells per row at +0x1ec. 43902f78 divides the sum by the
 * 16-bit sample count. Approximate a uniform mid-grey input, with
 * identical sums for both accumulators. Only target the A7R2 DDR.
 */
static void opd_grid(CxdOpdState *s)
{
    uint32_t base = R(0x17d4);
    uint8_t cells[9 * 11 * 12] = { 0 };

    if (base < 0x80000000u || base > 0xc0000000u - 0x1ec - sizeof(cells)) {
        return;
    }
    for (unsigned i = 0; i < sizeof(cells); i += 12) {
        stw_le_p(cells + i, 1024);
        stl_le_p(cells + i + 4, 1024 * 512);
        stl_le_p(cells + i + 8, 1024 * 512);
    }
    address_space_write(&address_space_memory, base + 0x1ec,
                        MEMTXATTRS_UNSPECIFIED, cells, sizeof(cells));
}

/*
 * Live metering uses a different destination from the still record.
 * Compare Oein/a5000-emulator 05742f1, cxd90014_opd.c. On ILCE-7RM2
 * 4.01 the reader at 43ac0668 selects the pass and 43ac04ec consumes
 * the 0x4a4-byte grid. Both bus addresses are offsets into 1 GiB DDR.
 */
static void opd_live_grid(CxdOpdState *s)
{
    uint32_t layout = s->live_layout, result = s->live_result;
    uint8_t edges[OPD_COLS + OPD_ROWS + 2];
    const uint8_t *rows = edges + OPD_COLS + 1;
    uint8_t data[OPD_KIND + 2] = { 0 };

    if (!layout || layout > 0x40000000u - 0x10 - sizeof(edges) ||
        !result || result > 0x40000000u - sizeof(data)) {
        return;
    }
    if (address_space_read(&address_space_memory, 0x80000000u + layout + 0x10,
                           MEMTXATTRS_UNSPECIFIED, edges,
                           sizeof(edges)) != MEMTX_OK) {
        return;
    }
    for (unsigned y = 0; y < OPD_ROWS; y++) {
        for (unsigned x = 0; x < OPD_COLS; x++) {
            int w = edges[x + 1] - edges[x];
            int h = rows[y + 1] - rows[y];
            uint8_t *cell = data + (y * OPD_COLS + x) * 12;
            unsigned count;

            if (w <= 0 || h <= 0) {
                return;
            }
            /* Approximate each tile as 8x8 samples at a fixed grey level. */
            count = MIN(w * h * 64, UINT16_MAX);
            stw_le_p(cell, count);
            stl_le_p(cell + 4, count * 19);
            stl_le_p(cell + 8, 19 * 853);
        }
    }
    stw_le_p(data + OPD_KIND, 0x1000);
    address_space_write(&address_space_memory, 0x80000000u + result,
                        MEMTXATTRS_UNSPECIFIED, data, sizeof(data));
}

static void opd_done(void *opaque)
{
    CxdOpdState *s = opaque;
    uint32_t units = 0;

    for (int k = 0; k < OPD_NUNIT; k++) {
        if (R(opd_unit[k] + 8) & 0xFF) {
            R(opd_unit[k] + 4) |= 1;
            units |= 1u << k;
        }
    }
    if (s->still_grid && units == 0xf) {
        opd_grid(s);
    } else if (s->live_grid && units == 0xb && s->live_result) {
        opd_live_grid(s);
    }
    R(OPD_CTRL) &= ~OPD_START;
    trace_cxd_opd_done(units);
    opd_update(s);
}

/* unit index of a status/enable register, or -1 */
static int opd_unit_reg(hwaddr w, hwaddr *reg)
{
    for (int k = 0; k < OPD_NUNIT; k++) {
        if (w >= opd_unit[k] && w < opd_unit[k] + 0x10) {
            *reg = w - opd_unit[k];
            return k;
        }
    }
    return -1;
}

static bool opd_known(hwaddr w)
{
    hwaddr reg;

    return w <= OPD_CTRL || opd_unit_reg(w, &reg) >= 0 ||
           (w >= 0x1000 && w < 0x1800);
}

static uint64_t opd_read(void *opaque, hwaddr off, unsigned size)
{
    CxdOpdState *s = opaque;
    hwaddr w = off & ~3;
    unsigned sh = (off & 3) * 8;
    uint32_t v = R(w);

    if (!opd_known(w)) {
        qemu_log_mask(LOG_UNIMP, "cxd90014-opd: rd 0x%08" HWADDR_PRIx
                      " -> 0x%x\n", s->base + w, v);
    }
    return size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);
}

static void opd_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CxdOpdState *s = opaque;
    hwaddr w = off & ~3, reg;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;
    uint32_t v = (uint32_t)val << sh;
    int k = opd_unit_reg(w, &reg);

    trace_cxd_opd_wr((uint32_t)(s->base + w), v, m);
    if (k >= 0 && reg == 0x04) {    /* status byte, W1C */
        R(w) &= ~(v & m & 0xFF);
        opd_update(s);
        return;
    }
    if (k >= 0 && reg == 0x08) {    /* enable byte */
        R(w) = (R(w) & ~(m & 0xFF)) | (v & m & 0xFF);
        opd_update(s);
        return;
    }
    if (w == OPD_CTRL) {
        bool was = R(w) & OPD_START;

        R(w) = (R(w) & ~m) | (v & m);
        if (!was && (R(w) & OPD_START)) {
            /* The next frame may use the other layout before completion. */
            s->live_layout = R(OPD_LAYOUT);
            s->live_result = R(OPD_MODE) == 0 ? R(OPD_RESULT) : 0;
            trace_cxd_opd_start(R(w), R(0x108), R(0x148), R(0x208),
                                R(0x308));
            timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (int64_t)s->start_us * SCALE_US);
        }
        return;
    }
    if (!opd_known(w)) {
        qemu_log_mask(LOG_UNIMP, "cxd90014-opd: wr 0x%08" HWADDR_PRIx
                      " = 0x%x (mask 0x%x)\n", s->base + w, v, m);
    }
    R(w) = (R(w) & ~m) | (v & m);
}

static const MemoryRegionOps opd_ops = {
    .read = opd_read,
    .write = opd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void opd_reset(DeviceState *dev)
{
    CxdOpdState *s = CXD_OPD(dev);

    memset(s->r, 0, sizeof(s->r));
    s->live_layout = s->live_result = 0;
    timer_del(s->done);
    opd_update(s);
}

static void opd_init(Object *obj)
{
    CxdOpdState *s = CXD_OPD(obj);

    memory_region_init_io(&s->mr, obj, &opd_ops, s, "cxd90014-opd",
                          OPD_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    for (int k = 0; k < OPD_NUNIT; k++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[k]);
    }
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, opd_done, s);
}

static const Property opd_props[] = {
    DEFINE_PROP_BOOL("still-grid", CxdOpdState, still_grid, false),
    DEFINE_PROP_BOOL("live-grid", CxdOpdState, live_grid, false),
    DEFINE_PROP_UINT64("base", CxdOpdState, base, 0xF3030000), /* log */
    /* hypothesis: completion delay, see header */
    DEFINE_PROP_UINT32("start-us", CxdOpdState, start_us, 1000),
};

static void opd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, opd_reset);
    device_class_set_props(dc, opd_props);
}

static const TypeInfo opd_info = {
    .name = TYPE_CXD_OPD,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdOpdState),
    .instance_init = opd_init,
    .class_init = opd_class_init,
};

static void opd_register(void)
{
    type_register_static(&opd_info);
}
type_init(opd_register)
