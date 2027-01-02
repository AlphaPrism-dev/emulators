/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 DDR controller/PHY access contract, shared by the AP eMMC loader (Wake DDR, step 8)
 * and the CP DGU script (SPI push path).  Four parts:
 *
 *  - DDRC latches (a6700_ddrc_latch_write, called by the DDRC block of sony-a6700 ddr-phy and of
 *    sony-a6700-cp cp-ddr-phy): INTSTAT +0x44C bit 4 per channel and bit 23 of channel 0.
 *  - DDRC command model (plan R/R2/W.1, a6700_ddrc_cmd_*): one state per DDRC instance, used by the
 *    AP (sony-a6700 ddrc-cmd) and the CP (sony-a6700-cp cp-ddrc-cmd). WRMODE completion, INTACK,
 *    LPCMD ENTER+SREF and LPSTATE; plan W.1.2: INTACK bit 4 is write-1-to-clear of the latch.
 *  - DDR PHY, 4 channels at 0xF105E000 + n * 0x1000 (a6700_ddr_phy_map): status B+0x400 driven by
 *    writes to B+0x050; per-channel readback seeds; every other offset is plain storage. With the
 *    instance's ddrc-cmd on (plan W.1.3, [I]): B+0x9F0 bit 4 is set by a write of 1 to B+0x054
 *    bit 0 (sticky until PHY reset, [A]), bit 5 is 1 while B+0x050[29:28] == 3, and the SREF tail
 *    rule of plan R2.2 applies.
 *  - eFuse, 0xF13B8000..0xF13B8013 read-only (a6700_efuse_map).
 *
 * Source: the decoded contract in artifacts/a6700-boot/analysis/notes/ddr-20261214/ (CP:
 * cp_dgu_ddr_contract.md sections 2-4, 6-8; AP: ap_wake_ddr_contract.md and ap/wake_ddr_findings*.md
 * section 8; eFuse: ilce7m4re-audit-20261213/spi0_handshake.md section 11).  Labels: [O] observed in
 * firmware bytes or decoded code, [I] inferred, [A] assumed, [U] unknown.  No training result is
 * invented: a value the firmware does not fix is storage (reset 0).
 *
 * Off (ddr-phy=off / cp-ddr-phy=off): none of this is mapped and the DDRC block behaves as before.
 * No VMStateDescription: the PHY and eFuse state is not part of the snapshot (see the plan notes).
 * The DDRC command state is saved by its machine (AP: vmstate "a6700-ddrc-cmd"; CP: E9413 blob).
 */

#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "exec/memory.h"
#include "a6700-ddr.h"
#include "../arm/a6700-ckpt.h"    /* state sections and arena of the boot checkpoint: after the QEMU headers */

#define A6700_DDR_PHY_CHANNELS  4
#define A6700_DDR_PHY_CH_SIZE   0x1000
#define A6700_DDR_PHY_WORDS     (A6700_DDR_PHY_CH_SIZE / 4)
#define A6700_DDR_PHY_STATUS    0x400   /* B+0x400: completion status (read-only) */
#define A6700_DDR_PHY_TRIG      0x050   /* B+0x050: group A/B trigger register */
#define A6700_DDR_PHY_CTRL      0x054   /* B+0x054: bit 0 = START (plan W.1.3) */
#define A6700_DDR_PHY_EXT       0x9F0   /* B+0x9F0: bit 4 sticky latch, bit 5 derived (plan W.1.3) */

/*
 * Readback seeds [A, synthetic]: the DDR source of each copy into MIS.  Training results are per board,
 * so no captured value is used.  Index 0..3 = E,F,G,H.  Rule kept: the scripts only copy and mask these
 * (no verify), so each value is mid-window for its field and each array keeps its length.
 * The other training readbacks reset to 0 [A], see below.
 */
static const uint8_t a6700_ddr_cp_430[4] = { 0x0A, 0x0A, 0x0A, 0x0A };   /* MIS 0x700/0x720/0x740/0x760 */
static const uint8_t a6700_ddr_cp_432[4] = { 0xFA, 0xFA, 0xFA, 0xFA };   /* MIS 0x701/0x721/0x741/0x761 */
static const uint8_t a6700_ddr_ap_430[4] = { 0x07, 0x07, 0x07, 0x07 };
static const uint8_t a6700_ddr_ap_432[4] = { 0xF6, 0xF6, 0xF6, 0xF6 };
/*
 * 0xF105x900..0x92F -> MIS 0x780..0x7AF; the same 48 bytes for all four channels.  Synthetic [A]:
 * uniform packed 6-bit fields, 8 (CP) and 9 (AP).
 */
static const uint8_t a6700_ddr_cp_900[48] = {
    0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08,
    0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82,
    0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20, 0x08, 0x82, 0x20,
};
static const uint8_t a6700_ddr_ap_900[48] = {
    0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49,
    0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92,
    0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24,
};
/*
 * [A] Multi-valued sources (several recovered values across their copies), reset 0 (storage
 * default), first guest read logs LOG_UNIMP once.  Their recovered values are per board and are
 * not recorded here: 0xF105E440 (4 B), 0xF105E560 (4 B), 0xF105E474 (2 B), 0xF105E470 (1 B),
 * 0xF105E5E0 (2 B), 0xF105E96C (1 B), and the same offsets of the other channels.
 * 0xF105E570 (4 B, channel E only) reads 00 00 00 00 on both sides and feeds a verify: reset 0.
 * 0xF105x930 (1 B) reads 00 in every copy on both sides: reset 0 (storage default).
 */

typedef struct A6700DdrPhyState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    bool cp;                                                     /* seed table side */
    bool cmd;                                                    /* plan W.1.2/W.1.3: this side's ddrc-cmd */
    uint32_t reg[A6700_DDR_PHY_CHANNELS * A6700_DDR_PHY_WORDS];  /* per channel, word offset */
    bool unimp[A6700_DDR_PHY_CHANNELS * A6700_DDR_PHY_WORDS];    /* readback LOG_UNIMP done */
} A6700DdrPhyState;
OBJECT_DECLARE_SIMPLE_TYPE(A6700DdrPhyState, A6700_DDR_PHY)

static bool a6700_ddr_unseeded_word(unsigned word)
{
    switch (word) {
    case 0x440: case 0x470: case 0x474: case 0x560: case 0x5E0: case 0x96C:
        return true;
    default:
        return false;
    }
}

static void a6700_ddr_phy_store_byte(A6700DdrPhyState *s, unsigned ch, unsigned coff, uint8_t val)
{
    uint32_t *w = &s->reg[ch * A6700_DDR_PHY_WORDS + (coff >> 2)];
    unsigned shift = (coff & 3) * 8;

    *w = (*w & ~(0xFFu << shift)) | ((uint32_t)val << shift);
}

static void a6700_ddr_phy_seed(A6700DdrPhyState *s)
{
    const uint8_t *g430 = s->cp ? a6700_ddr_cp_430 : a6700_ddr_ap_430;
    const uint8_t *g432 = s->cp ? a6700_ddr_cp_432 : a6700_ddr_ap_432;
    const uint8_t *g900 = s->cp ? a6700_ddr_cp_900 : a6700_ddr_ap_900;
    unsigned ch, i;

    for (ch = 0; ch < A6700_DDR_PHY_CHANNELS; ch++) {
        a6700_ddr_phy_store_byte(s, ch, 0x430, g430[ch]);
        a6700_ddr_phy_store_byte(s, ch, 0x432, g432[ch]);
        for (i = 0; i < ARRAY_SIZE(a6700_ddr_cp_900); i++) {
            a6700_ddr_phy_store_byte(s, ch, 0x900 + i, g900[i]);
        }
    }
}

/*
 * B+0x050 trigger rules.  The write-trigger rule: `old` and `new` are the merged 32-bit values.
 * [I] Precedence: a write that changes field 11:8 applies only the 11:8 rules; the 29:28 rules
 * apply only to writes that leave 11:8 unchanged.  Set rules are [O] (group A: the script writes
 * 0xB, waits 1 us, writes 0xA; group B and ipsx: field 29:28 := 0b10 right before the poll).  Clear
 * rules are [A]: no firmware record states a clear.
 */
static void a6700_ddr_phy_trigger(uint32_t *status, uint32_t old, uint32_t new)
{
    if (((old ^ new) & 0xF00) != 0) {
        if (((old >> 8) & 0xF) == 0xB && ((new >> 8) & 0xF) == 0xA) {
            *status |= BIT(1);                  /* [O] group A poll (sub 0x7C) */
        } else if (((new >> 8) & 0xF) == 0xB) {
            *status &= ~BIT(1);                 /* [A] clear */
        }
        return;
    }
    switch ((new >> 28) & 3) {
    case 2:
        *status |= BIT(1) | BIT(0);             /* [O] group B polls and ipsx completion */
        break;
    case 3:
        *status &= ~(BIT(1) | BIT(0));          /* [A] clear */
        break;
    default:
        break;
    }
}

/*
 * plan R2.2 (ddrc-cmd on): a B+0x050 write whose only change is bit 4 going 1 -> 0 (the SREF tail
 * clear of R_SRE_IO_N) is stored as data and does not re-run the trigger rule. A bit-4-only set and
 * every write that changes another bit run the rule as before. plan W.1.2: per PHY instance (the
 * AP and the CP each take it from their own ddrc-cmd option), replacing the AP-only file flag.
 */
static bool a6700_ddr_sre_tail(A6700DdrPhyState *s, uint32_t old, uint32_t new)
{
    return s->cmd && (old ^ new) == BIT(4) && !(new & BIT(4));
}

/*
 * plan W.1.3 [I, labels per field]: with ddrc-cmd on, B+0x9F0 bit 5 is 1 while B+0x050[29:28] == 3
 * (the script writes 3, then polls bit 5) and bit 4 is the latch set by a write of 1 to B+0x054 bit 0
 * (the script writes START, then polls bit 4). Bit 4 is stored in reg[] and stays set until the PHY is
 * reset [A]; a guest write does not change bits 5:4. Other bits are storage.
 */
static uint32_t a6700_ddr_phy_ext_read(A6700DdrPhyState *s, unsigned ch, uint32_t v)
{
    uint32_t trig = s->reg[ch * A6700_DDR_PHY_WORDS + (A6700_DDR_PHY_TRIG >> 2)];

    return (v & ~BIT(5)) | ((((trig >> 28) & 3) == 3) ? BIT(5) : 0);
}

static uint64_t a6700_ddr_phy_read(void *opaque, hwaddr off, unsigned size)
{
    A6700DdrPhyState *s = opaque;
    unsigned ch = off >> 12;
    unsigned word = (off & 0xFFF) & ~3u;
    unsigned idx = ch * A6700_DDR_PHY_WORDS + (word >> 2);
    uint32_t v = s->reg[idx];

    if (word == A6700_DDR_PHY_STATUS) {
        v &= 0x3;                               /* [A] bits 31:2 read 0 */
    } else if (s->cmd && word == A6700_DDR_PHY_EXT) {
        v = a6700_ddr_phy_ext_read(s, ch, v);   /* plan W.1.3 */
    } else if (a6700_ddr_unseeded_word(word) && !s->unimp[idx]) {
        s->unimp[idx] = true;
        qemu_log_mask(LOG_UNIMP, "a6700-ddr-phy: first read of channel %u +0x%x (multi-valued "
                      "readback, reset 0 [A]) -> 0x%x\n", ch, word, v);
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a6700_ddr_phy_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700DdrPhyState *s = opaque;
    unsigned ch = off >> 12;
    unsigned word = (off & 0xFFF) & ~3u;
    unsigned idx = ch * A6700_DDR_PHY_WORDS + (word >> 2);
    unsigned shift = (off & 3) * 8;
    uint32_t mask = (uint32_t)(MAKE_64BIT_MASK(0, size * 8) << shift);
    uint32_t old = s->reg[idx];
    uint32_t new = (old & ~mask) | (((uint32_t)val << shift) & mask);

    if (word == A6700_DDR_PHY_STATUS) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-ddr-phy: write channel %u +0x%x <- 0x%x ignored "
                      "(status is read-only)\n", ch, word, (uint32_t)val);
        return;
    }
    if (s->cmd && word == A6700_DDR_PHY_EXT) {
        new = (new & ~(BIT(5) | BIT(4))) | (old & (BIT(5) | BIT(4)));   /* plan W.1.3: sticky bits */
    }
    s->reg[idx] = new;
    if (s->cmd && word == A6700_DDR_PHY_CTRL && (new & BIT(0))) {
        s->reg[ch * A6700_DDR_PHY_WORDS + (A6700_DDR_PHY_EXT >> 2)] |= BIT(4);   /* plan W.1.3 [I] */
    }
    if (word == A6700_DDR_PHY_TRIG && !a6700_ddr_sre_tail(s, old, new)) {
        a6700_ddr_phy_trigger(&s->reg[ch * A6700_DDR_PHY_WORDS + (A6700_DDR_PHY_STATUS >> 2)],
                              old, new);
    }
}

static const MemoryRegionOps a6700_ddr_phy_ops = {
    .read = a6700_ddr_phy_read,
    .write = a6700_ddr_phy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void a6700_ddr_phy_init(Object *obj)
{
    A6700DdrPhyState *s = A6700_DDR_PHY(obj);

    memory_region_init_io(&s->iomem, obj, &a6700_ddr_phy_ops, s, TYPE_A6700_DDR_PHY,
                          A6700_DDR_PHY_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void a6700_ddr_phy_reset(DeviceState *dev)
{
    A6700DdrPhyState *s = A6700_DDR_PHY(dev);

    memset(s->reg, 0, sizeof(s->reg));
    memset(s->unimp, 0, sizeof(s->unimp));
    a6700_ddr_phy_seed(s);
}

static void a6700_ddr_phy_class_init(ObjectClass *klass, A6700_CLASS_DATA *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 DDR PHY, 4 channels (ddr-phy / cp-ddr-phy, default on)";
    device_class_set_legacy_reset(dc, a6700_ddr_phy_reset);
}

static const TypeInfo a6700_ddr_phy_info = {
    .name          = TYPE_A6700_DDR_PHY,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700DdrPhyState),
    .instance_init = a6700_ddr_phy_init,
    .class_init    = a6700_ddr_phy_class_init,
};

/*
 * eFuse, 0xF13B8000..0xF13B8013 [O layout, I mapping] (spi0_handshake.md section 11).
 * Bytes +0x12/+0x13 read [A] 0; every bit not listed reads 0 [A] "not consumed by any decoded
 * reader" (+0 and the low nibbles are not read by the DGU script).
 * The die-unique bytes +2..+8 are synthetic [A].  Rule kept: the DGU script builds an 8-byte
 * signature from them (+4..+7, +8, +2, +3, 0xD0 | +9 bit 0) and compares it with the saved signature
 * at MIS 0x7F8 (diffL); it has no checksum.  The type nibbles (+1, +0x11) select script paths.
 */
typedef struct A6700EfuseState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint8_t byte[A6700_EFUSE_SIZE];
} A6700EfuseState;
OBJECT_DECLARE_SIMPLE_TYPE(A6700EfuseState, A6700_EFUSE)

static const uint8_t a6700_efuse_cp[A6700_EFUSE_SIZE] = {
    [0x01] = 0x10,   /* bits 7:4 = 1 (CHIPID term; live 0x7C1 = 0x10) */
    [0x02] = 0x11,
    [0x03] = 0x22,
    [0x04] = 0x78, [0x05] = 0x56, [0x06] = 0x34, [0x07] = 0x12,   /* word 0x12345678, synthetic */
    [0x08] = 0x3C,
    [0x09] = 0x00,   /* bit 0 = 0 (copied to 0x137 as 0xD0) */
    [0x11] = 0xA0,   /* bits 7:4 = 0xA (0x780 = 0x0A with SCU 0xF1388F41 = 0) */
};

static const uint8_t a6700_efuse_ap[A6700_EFUSE_SIZE] = {
    [0x01] = 0x30,   /* bits 7:4 = 3 (live AP 0x7C1 = 0x30) */
    /* [A] signature bytes +2..+9 = the synthetic CP values: the only set checked in the AP simulation.
     * They must NOT equal the AP saved signature at MIS 0x7F8, otherwise diffL matches, call 0xE runs
     * and the path contradicts the live variables. */
    [0x02] = 0x11,
    [0x03] = 0x22,
    [0x04] = 0x78, [0x05] = 0x56, [0x06] = 0x34, [0x07] = 0x12,
    [0x08] = 0x3C,
    [0x09] = 0x00,
    [0x11] = 0x80,   /* bits 7:4 = 8 (live AP 0x7C0 = 0x88 after sub 1 sets bit 7) */
};

static uint64_t a6700_efuse_read(void *opaque, hwaddr off, unsigned size)
{
    A6700EfuseState *s = opaque;
    uint64_t v = 0;
    unsigned i;

    if (off + size > A6700_EFUSE_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-efuse: read +0x%" HWADDR_PRIx " size %u crosses the "
                      "0x14-byte block; bytes past +0x13 read 0\n", off, size);
    }
    for (i = 0; i < size; i++) {
        if (off + i < A6700_EFUSE_SIZE) {
            v |= (uint64_t)s->byte[off + i] << (8 * i);
        }
    }
    return v;
}

static void a6700_efuse_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR, "a6700-efuse: write +0x%" HWADDR_PRIx " size %u <- 0x%" PRIx64
                  " ignored (read-only)\n", off, size, val);
}

static const MemoryRegionOps a6700_efuse_ops = {
    .read = a6700_efuse_read,
    .write = a6700_efuse_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void a6700_efuse_init(Object *obj)
{
    A6700EfuseState *s = A6700_EFUSE(obj);

    memory_region_init_io(&s->iomem, obj, &a6700_efuse_ops, s, TYPE_A6700_EFUSE,
                          A6700_EFUSE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void a6700_efuse_class_init(ObjectClass *klass, A6700_CLASS_DATA *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 eFuse block 0xF13B8000..0xF13B8013 (read-only, ddr-phy / cp-ddr-phy)";
}

static const TypeInfo a6700_efuse_info = {
    .name          = TYPE_A6700_EFUSE,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700EfuseState),
    .instance_init = a6700_efuse_init,
    .class_init    = a6700_efuse_class_init,
};

static void a6700_ddr_register_types(void)
{
    type_register_static(&a6700_ddr_phy_info);
    type_register_static(&a6700_efuse_info);
}

type_init(a6700_ddr_register_types)

void a6700_ddr_phy_map(bool cp, bool cmd)
{
    DeviceState *dev = qdev_new(TYPE_A6700_DDR_PHY);

    A6700_DDR_PHY(dev)->cp = cp;
    A6700_DDR_PHY(dev)->cmd = cmd;
    a6700_ddr_phy_seed(A6700_DDR_PHY(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, A6700_DDR_PHY_BASE, 1);
    error_printf("a6700-ddr-phy: DDR PHY (4 channels) at 0x%llx, %s seed table\n",
                 (unsigned long long)A6700_DDR_PHY_BASE, cp ? "CP" : "AP");
}

void a6700_efuse_map(bool cp)
{
    DeviceState *dev = qdev_new(TYPE_A6700_EFUSE);

    memcpy(A6700_EFUSE(dev)->byte, cp ? a6700_efuse_cp : a6700_efuse_ap, A6700_EFUSE_SIZE);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, A6700_EFUSE_BASE, 1);
}

/*
 * DDRC latches, applied to the new word at DDRC block offset `off` (already stored).  Level rules
 * on the new value, so no old value is needed.
 */
void a6700_ddrc_latch_write(uint32_t *r, hwaddr off)
{
    uint32_t v = r[off >> 2];
    hwaddr ch_base = off & ~0xFFFull;

    /*
     * [O] group C: DDRC+0x058 bits 25:24 := 0, then DDRC+0x000 bit 0 := 1, then the poll on
     * DDRC+0x44C bit 4 (AP file 1 sub 0x52; the CP equivalent).  Level: any write leaving bit 0 set.
     */
    if ((off & 0xFFF) == 0x000 && (v & BIT(0))) {
        r[(ch_base + 0x44C) >> 2] |= BIT(4);
    }
    /*
     * [O] group D: the poll on DDRC+0x44C bit 23 (channel 0) is preceded by a write of 0x01000800
     * (first poll, CP and AP) or 0x01000500 (second poll, CP record 0xFE0933C8).  Any other value:
     * storage only.
     */
    if (off == 0x2C8 && (v == 0x01000800 || v == 0x01000500)) {
        r[0x44C >> 2] |= BIT(23);
    }
    /*
     * [A] DDRC+0x454 := 0x800000 before each group-D poll is plain storage; it is not a clear or an
     * ack of bit 23 (no firmware record states one).
     */
}

/*
 * plan R.2 ddrc-cmd, plan R2 and plan W.1 (per DDRC instance; the machine calls these only when its
 * ddrc-cmd option is on). Registers from the GPL regs-ddrc.h (drivers/udif/mach-cxd900xx/include/mach/
 * regs-ddrc.h) [O names, bit positions]: WRMODE +0x2C4 (EXEC bit 25, CS_ALL bit 24, SINGLE bit 23, CS
 * bit 8, MR bits 7:0), MRSINGLE0 +0x314 bits 7:0 (CS0), MRSINGLE1 +0x334 bits 23:16 (CS1), INTSTAT
 * +0x44C (WRMODE bit 26, LPCMD_DONE bit 5, group-C bit 4), INTACK +0x454 (write 1 to clear), LPCMD
 * +0x248 (command bits 14:8), LPSTATE_CS0 +0x270 bits 30:24 and LPSTATE_CS1 +0x274 bits 6:0 (LPSTATE_IDLE
 * 0x40 [O name]); START is DDRC+0x000 bit 0 of each channel. Channel n is at +0x1000*n of the block.
 *
 * T_MRW = 10 ns [O LPDDR4 tMRW = max(10 nCK, 10 ns); 10 nCK is below 10 ns at this clock] on
 * QEMU_CLOCK_VIRTUAL; completion is compared on each INTSTAT read (no timer). A WRMODE EXEC sets the
 * pending state, bit 26 is set after the deadline and stays until INTACK writes bit 26.
 *
 * plan R2: ENTER with SREF (any MCKG/MCCKG) puts both chip selects into SREF and latches INTSTAT bit 5
 * (no datasheet or GPL timing is known [A]). Any other LP command is logged once per channel and leaves
 * the state unchanged. LPSTATE reads the model state: 0 before START, IDLE 0x40 after START [I], SREF
 * 0x44 after ENTER+SREF [A]; the other bits of those words keep their storage.
 *
 * plan W.1.2 [O]: INTACK bit 4 is write-1-to-clear of the group-C latch DDRC+0x44C bit 4. The script
 * polls bit 4 after each START and acknowledges it with 0x10 (CP sub 0x5B, AP sub 0x52 and the others;
 * ddrc_recs.txt). The group-D write 0x800000 to INTACK is not an ack (see a6700_ddrc_latch_write).
 */
#define A6700_DDRC_CMD_TMRW  10
#define A6700_DDRC_CMD_IDLE  0x40
#define A6700_DDRC_CMD_SREF  0x44     /* plan R2 [A]: IDLE valid bit | LPCMD_SREF state code 4 */

bool a6700_ddrc_cmd_dirty(void *opaque)
{
    A6700DdrcCmdState *st = opaque;

    for (unsigned n = 0; n < A6700_DDRC_CMD_NCH; n++) {
        A6700DdrcCmdCh *c = &st->ch[n];

        if (c->mrw_pending || c->mrw_done || c->lp_cmd || c->mrw_deadline ||
            c->mr_num[0] || c->mr_num[1] || c->mr_val[0] || c->mr_val[1] ||
            c->sref[0] || c->sref[1] || c->lp_done) {
            return true;
        }
    }
    return false;
}

/* WRMODE write of the lanes `wr` (already in position) on the DDRC block storage `r`, at block offset `word`. */
void a6700_ddrc_cmd_write(A6700DdrcCmdState *st, uint32_t *r, hwaddr word, uint32_t wr)
{
    unsigned n = word >> 12;
    unsigned base = n << 12;
    A6700DdrcCmdCh *c = &st->ch[n];

    switch (word & 0xFFF) {
    case 0x2C4:                             /* WRMODE: EXEC starts the write */
        if (wr & BIT(25)) {
            uint32_t w = r[word >> 2];
            unsigned cs = (w >> 8) & 1;

            for (unsigned k = 0; k < 2; k++) {
                if ((w & BIT(24)) || k == cs) {
                    c->mr_num[k] = w & 0xFF;
                    c->mr_val[k] = k ? (r[(base + 0x334) >> 2] >> 16) & 0xFF
                                     : r[(base + 0x314) >> 2] & 0xFF;
                }
            }
            c->mrw_pending = true;
            c->mrw_deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A6700_DDRC_CMD_TMRW;
        }
        break;
    case 0x454:                             /* INTACK: write 1 to clear, bits 26, 5 and 4 */
        if (wr & BIT(26)) {
            c->mrw_done = false;
        }
        if (wr & BIT(5)) {
            c->lp_done = false;
        }
        if (wr & BIT(4)) {                  /* plan W.1.2: group-C latch of this channel */
            r[(base + 0x44C) >> 2] &= ~BIT(4);
        }
        break;
    case 0x248: {                           /* LPCMD: command field bits 14:8 (regs-ddrc.h LPCMD_*) */
        unsigned cmd = (wr >> 8) & 0x7F;

        if (!cmd) {
            break;
        }
        c->lp_cmd = true;
        if ((cmd & 0x03) == 0x01 && (cmd & 0x1C) == 0x10) {    /* ENTER + SREF, any MCKG/MCCKG */
            c->sref[0] = true;
            c->sref[1] = true;
            c->lp_done = true;
        } else if (!c->lp_logged) {
            c->lp_logged = true;
            error_printf("ddrc-cmd: LP command 0x%x on channel %u not modelled (LPSTATE and INTSTAT "
                         "bit 5 unchanged)\n", cmd, n);
        }
        break;
    }
    }
}

/*
 * INTSTAT +0x44C read of channel n: storage value `v` plus bit 26 once the WRMODE has completed, and
 * bit 5 while the LPCMD latch is set.
 */
uint32_t a6700_ddrc_cmd_intstat(A6700DdrcCmdState *st, uint32_t v, unsigned n)
{
    A6700DdrcCmdCh *c = &st->ch[n];

    if (c->mrw_pending && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= c->mrw_deadline) {
        c->mrw_pending = false;
        c->mrw_done = true;
    }
    if (c->mrw_done) {
        v |= BIT(26);
    }
    if (c->lp_done) {
        v |= BIT(5);
    }
    return v;
}

/*
 * LPSTATE_CS0 (+0x270 bits 30:24) or LPSTATE_CS1 (+0x274 bits 6:0) of channel n: the model state,
 * read-only (the stored bits are not returned).
 */
uint32_t a6700_ddrc_cmd_lpstate(A6700DdrcCmdState *st, uint32_t *r, unsigned n, hwaddr reg,
                                uint32_t v)
{
    A6700DdrcCmdCh *c = &st->ch[n];
    unsigned cs = (reg == 0x270) ? 0 : 1;
    uint32_t state = 0;

    if (c->sref[cs]) {
        state = A6700_DDRC_CMD_SREF;
    } else if (r[(n << 12) >> 2] & BIT(0)) {         /* START */
        state = A6700_DDRC_CMD_IDLE;
    }
    if (reg == 0x270) {
        return (v & ~(0x7Fu << 24)) | (state << 24);
    }
    return (v & ~0x7Fu) | state;
}

/*
 * Read of the DDRC block word `word` (aligned, block offset) with the command model on: INTSTAT +0x44C
 * and LPSTATE +0x270/+0x274 are computed, every other word returns the storage `v`.
 */
uint32_t a6700_ddrc_cmd_read(A6700DdrcCmdState *st, uint32_t *r, hwaddr word, uint32_t v)
{
    unsigned n = word >> 12;

    switch (word & 0xFFF) {
    case 0x44C:
        return a6700_ddrc_cmd_intstat(st, v, n);
    case 0x270:
    case 0x274:
        return a6700_ddrc_cmd_lpstate(st, r, n, word & 0xFFF, v);
    default:
        return v;
    }
}
