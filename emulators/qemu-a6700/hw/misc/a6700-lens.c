/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 generic lens, mounted from power-on (sony-a6700-cp cp-lens).  A generic fixed 35 mm
 * F2.8 lens: no field is copied from a real lens.  All addresses below are CP (cpapp-b) code.
 *
 * Wiring [O] unless marked:
 *   - LENS_XDETECT P17.21 low = lens on the mount (the machine leaves it low with cp-lens).
 *   - Power-up handshake 0x40029C: the CP drives P5.7 and waits for P17.22 to follow, drives P3.3
 *     and waits for P3.2, drops P5.7 and waits for P17.22 = 0.  P11.22 is the lens drive power;
 *     when it goes off (power-off 0x400600 then waits for P3.2 = 0) the lens releases its lines.
 *   - After the handshake P17.22 frames the lens's transmissions; its fall is the CS interrupt
 *     (INTID 0x136) on which the CP reads how far the RX DMA got and arms the next one.
 *   - UART PL011 0xF1001000 moved by the DMAC at 0xF1058000 (PL080 register layout): channel 0
 *     receives (source request 9), channel 1 transmits (destination request 8, words), TC
 *     interrupt INTID 0x17B.  The UART itself stays QEMU's pl011 (its FIFOs stay empty).
 *   - The driver's DMA buffers are in on-chip memory at 0xF6000000 (transmit at +0, three
 *     receive buffers of 0x240 from +0x440, pointers at 0x1939B4C / 0x1939C40); one page of
 *     RAM [I size].
 * Frame (parser 0x3F9700): F0, length u16, type (1 = per V, 2 = sync, 3 = async), sequence,
 * items [id][payload of a length fixed per id and direction, table at 0x11D4E0E], 16-bit byte
 * sum over bytes 1..length-4, 55.
 * Per-V data: the CP sends a 16-byte request mask (item 0x0A, echoed); items 0x05 (mask bits
 * 0..63) and 0x06 (bits 64..127) are the requested blocks in bit order, lengths from the CP
 * tables at [0x10D69A0] and [0x10D69A4] (parsers 0xA7678E, 0xA76810).
 * [A] reply times, edge delays, all optical values and every field sent as zero.
 */
#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "system/reset.h"
#include "a6700-lens.h"
#include "../arm/a6700-ckpt.h"    /* state sections and arena of the boot checkpoint: after the QEMU headers */
#include "../arm/a6700-snap.h"

#define LENS_BYTE_NS      13334     /* 10 bit times at 750 kbaud */
#define LENS_EDGE_NS      100000    /* [A] handshake line response */
#define LENS_REPLY_NS     200000    /* [A] from the end of the CP's frame to the lens's CS */
#define LENS_FRAME_MAX    0x220     /* the CP's own limit */
#define LENS_QUEUE        4

#define DMAC_CH(ch, r)    ((0x100 + (ch) * 0x20 + (r)) / 4)
#define CH_SRC            0x00
#define CH_DST            0x04
#define CH_CTRL           0x0C
#define CH_CFG            0x10
#define CH_RX             0
#define CH_TX             1

/* Optics [A].  Aperture code = 0x1000 + 512 * log2(F-number) (256 per EV). */
#define AV_F2_8           0x1300
#define AV_F22            0x1900
#define FOCAL_01MM        350
#define FOCUS_MID         0x2000

typedef struct A6700Lens {
    uint32_t regs[A6700_LENS_DMAC_SIZE / 4];
    /* pins as the CP drives them */
    bool p5_7, p3_3, p11_22;
    bool comm;                  /* handshake done: P17.22 frames lens transmissions */
    uint8_t mask[16];           /* per-V request (item 0x0A) */
    bool mask_valid;
    uint16_t av, focus;
    /* replies waiting for the wire */
    uint8_t q[LENS_QUEUE][LENS_FRAME_MAX];
    uint16_t qlen[LENS_QUEUE];
    uint8_t qhead, qcount;
    bool sending;               /* P17.22 high for q[qhead] */
    uint32_t nframes, nwarn;
    /* host handles */
    MemoryRegion mr;
    qemu_irq cs_body;           /* P17.22 */
    qemu_irq data_in;           /* P3.2 */
    qemu_irq dmac_irq;
    QEMUTimer *t_cs, *t_data, *t_tx, *t_rx;
    AddressSpace *as;
} A6700Lens;

static A6700Lens lens;
static MemoryRegion lens_sram;

#define lens_warn(...) do {                                   \
        if (lens.nwarn < 8) {                                 \
            lens.nwarn++;                                     \
            error_printf("a6700-lens: " __VA_ARGS__);         \
        }                                                     \
    } while (0)

static int64_t lens_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void lens_dmac_irq_update(void)
{
    qemu_set_irq(lens.dmac_irq, lens.regs[0] != 0);
}

/* Payload of one reply item (without the id); returns its length, -1 for an id the lens has not. */
static int lens_item(uint8_t id, const uint8_t *tx, uint8_t *out)
{
    switch (id) {
    case 0x01: {                /* capability bitmap: bit id-1 */
        /* 0x0D and 0x10 are needed: the CP waits for their replies in start-up (sub-states
         * 0x19, 0x1A) but sends them only to a lens that declares them. */
        static const uint8_t ids[] = { 1, 3, 4, 5, 6, 7, 8, 9, 0x0A, 0x0B, 0x0D, 0x10, 0x16 };
        unsigned i;

        memset(out, 0, 32);
        for (i = 0; i < ARRAY_SIZE(ids); i++) {
            out[(ids[i] - 1) / 8] |= 1 << ((ids[i] - 1) % 8);
        }
        return 32;
    }
    case 0x07:                  /* lens record: type 1, neutral model id */
        memset(out, 0, 34);
        out[0] = 1;
        out[9] = 1;
        return 34;
    case 0x08:                  /* lens data: shortest and longest focal length, BCD mm */
        memset(out, 0, 201);
        out[0x11] = 0x35;
        out[0x13] = 0x35;
        return 201;
    case 0x09:
        memset(out, 0, 11);
        return 11;
    case 0x0A:                  /* per-V request mask, echoed */
        memcpy(lens.mask, tx, 16);
        lens.mask_valid = true;
        memcpy(out, tx, 16);
        return 16;
    case 0x0B:
        memset(out, 0, 2);
        return 2;
    case 0x0D:                  /* baud selection, echoed [A] */
        out[0] = tx[0];
        return 1;
    case 0x10:                  /* bit 0 = keep waiting (0xA7A162): ready at once */
    case 0x16:
        out[0] = 0;
        return 1;
    default:
        return -1;
    }
}

static int lens_tx_item_len(uint8_t id)
{
    switch (id) {
    case 0x01: return 33;
    case 0x03: return 21;
    case 0x04: return 14;
    case 0x07: return 2;
    case 0x08: return 9;
    case 0x09: return 5;
    case 0x0A: return 17;
    case 0x0B: return 3;
    case 0x0D: return 2;
    case 0x10: return 2;
    case 0x16: return 2;
    default:   return 0;
    }
}

/* One block of the per-V items (bit = mask bit number); zero except the decoded optical fields. */
static void lens_block(unsigned bit, uint8_t *p)
{
    switch (bit) {
    case 0x04:                  /* focus position, focal lengths (0.1 mm), focus limit */
        stw_le_p(p + 0, lens.focus);
        stw_le_p(p + 4, FOCAL_01MM);
        stw_le_p(p + 6, FOCAL_01MM);
        stw_le_p(p + 8, 0x3C00);
        break;
    case 0x41:                  /* aperture: now, now, wide open, closed; focus distance */
        stw_le_p(p + 0, lens.av);
        stw_le_p(p + 2, lens.av);
        stw_le_p(p + 5, AV_F2_8);
        stw_le_p(p + 7, AV_F22);
        stw_le_p(p + 9, lens.focus);
        break;
    case 0x47:                  /* aperture limits */
        stw_le_p(p + 0, AV_F2_8);
        stw_le_p(p + 2, AV_F22);
        break;
    }
}

static unsigned lens_blocks(unsigned first, const uint8_t *lens_of, unsigned n, uint8_t *out)
{
    unsigned i, used = 0;

    for (i = 0; i < n; i++) {
        unsigned bit = first + i;

        if (lens.mask[bit / 8] & (1 << (bit % 8))) {
            memset(out + used, 0, lens_of[i]);
            lens_block(bit, out + used);
            used += lens_of[i];
        }
    }
    return used;
}

/* Lay a frame around `items` bytes at f + 5 and queue it. */
static void lens_queue(uint8_t type, uint8_t seq, const uint8_t *items, unsigned n)
{
    unsigned slot, i, len = n + 8;
    uint16_t sum = 0;
    uint8_t *f;

    if (lens.qcount == LENS_QUEUE || len > LENS_FRAME_MAX) {
        lens_warn("reply of %u bytes dropped (queue %u)\n", len, lens.qcount);
        return;
    }
    slot = (lens.qhead + lens.qcount) % LENS_QUEUE;
    f = lens.q[slot];
    f[0] = 0xF0;
    stw_le_p(f + 1, len);
    f[3] = type;
    f[4] = seq;
    memcpy(f + 5, items, n);
    for (i = 1; i < len - 3; i++) {
        sum += f[i];
    }
    stw_le_p(f + len - 3, sum);
    f[len - 1] = 0x55;
    lens.qlen[slot] = len;
    lens.qcount++;
    if (!lens.sending && !timer_pending(lens.t_rx)) {
        timer_mod(lens.t_rx, lens_now() + LENS_REPLY_NS);
    }
}

/* A complete frame from the CP. */
static void lens_receive(const uint8_t *f, unsigned n)
{
    static const uint8_t len5[] = {
        8, 1, 8, 3, 10, 28, 2, 6, 1, 2, 8, 6, 6, 6, 1, 6, 3, 3, 4, 4, 4, 8, 36, 40, 8, 4, 6, 3,
    };
    static const uint8_t len6[] = { 2, 11, 9, 4, 6, 7, 45, 4, 8, 8, 24 };
    uint8_t items[LENS_FRAME_MAX];
    unsigned len, i, used = 0;
    uint16_t sum = 0;
    uint8_t type;

    len = n >= 3 ? lduw_le_p(f + 1) : 0;
    if (len < 9 || len > n || f[0] != 0xF0 || f[len - 1] != 0x55) {
        lens_warn("bad frame from the CP (%u bytes, length %u)\n", n, len);
        return;
    }
    for (i = 1; i < len - 3; i++) {
        sum += f[i];
    }
    if (sum != lduw_le_p(f + len - 3)) {
        lens_warn("checksum error from the CP\n");
        return;
    }
    type = f[3] & 7;
    for (i = 5; i < len - 3 && f[i]; ) {
        uint8_t id = f[i];
        int tl = lens_tx_item_len(id), rl;

        if (!tl || i + tl > len - 3) {
            lens_warn("item 0x%02x from the CP is not modelled (type %u)\n", id, type);
            break;
        }
        rl = used + 1 + 201 <= sizeof(items) - 8 ? lens_item(id, f + i + 1, items + used + 1) : -1;
        if (rl >= 0) {
            items[used] = id;
            used += 1 + rl;
        }
        i += tl;
    }
    if (type == 1 && lens.mask_valid && !used) {
        items[used++] = 0x05;
        used += lens_blocks(0, len5, ARRAY_SIZE(len5), items + used);
        items[used++] = 0x06;
        used += lens_blocks(64, len6, ARRAY_SIZE(len6), items + used);
    }
    if (used) {
        lens_queue(f[3], f[4], items, used);
    }
    if (lens.nframes < 12) {
        lens.nframes++;
        error_printf("a6700-lens: CP frame type %u first item 0x%02x, %u bytes; reply %u item bytes\n",
                     type, f[5], len, used);
    }
}

/* TX DMA finished (the time of the bytes on the wire has passed). */
static void lens_tx_done(void *opaque)
{
    uint32_t cfg = lens.regs[DMAC_CH(CH_TX, CH_CFG)];
    unsigned n = (lens.regs[DMAC_CH(CH_TX, CH_CTRL)] & 0xFFF) * 4;
    uint8_t f[LENS_FRAME_MAX];

    n = MIN(n, sizeof(f));
    address_space_read(lens.as, lens.regs[DMAC_CH(CH_TX, CH_SRC)], MEMTXATTRS_UNSPECIFIED, f, n);
    lens.regs[DMAC_CH(CH_TX, CH_CFG)] = cfg & ~1u;
    lens.regs[DMAC_CH(CH_TX, CH_CTRL)] &= ~0xFFFu;
    lens.regs[0] |= 1u << CH_TX;            /* IntStatus */
    lens.regs[1] |= 1u << CH_TX;            /* IntTCStatus */
    lens_dmac_irq_update();
    if (lens.comm) {
        lens_receive(f, n);
    }
}

/* The lens raises its CS, then writes the frame through the armed RX channel and drops CS. */
static void lens_rx_step(void *opaque)
{
    unsigned len;
    uint32_t ctrl, room;

    if (!lens.comm || !lens.qcount) {
        return;
    }
    len = lens.qlen[lens.qhead];
    if (!lens.sending) {
        lens.sending = true;
        qemu_set_irq(lens.cs_body, 1);
        timer_mod(lens.t_rx, lens_now() + (int64_t)len * LENS_BYTE_NS);
        return;
    }
    ctrl = lens.regs[DMAC_CH(CH_RX, CH_CTRL)];
    room = ctrl & 0xFFF;
    if ((lens.regs[DMAC_CH(CH_RX, CH_CFG)] & 1) && len < room) {
        address_space_write(lens.as, lens.regs[DMAC_CH(CH_RX, CH_DST)], MEMTXATTRS_UNSPECIFIED,
                            lens.q[lens.qhead], len);
        lens.regs[DMAC_CH(CH_RX, CH_DST)] += len;
        lens.regs[DMAC_CH(CH_RX, CH_CTRL)] = ctrl - len;
    } else {
        lens_warn("RX DMA not armed for a reply of %u bytes\n", len);
    }
    lens.qhead = (lens.qhead + 1) % LENS_QUEUE;
    lens.qcount--;
    lens.sending = false;
    qemu_set_irq(lens.cs_body, 0);
    if (lens.qcount) {
        timer_mod(lens.t_rx, lens_now() + LENS_REPLY_NS);
    }
}

/* Handshake: P17.22 follows P5.7; P3.2 follows P3.3. */
static void lens_cs_edge(void *opaque)
{
    qemu_set_irq(lens.cs_body, lens.p5_7);
    if (!lens.p5_7 && lens.p3_3) {
        lens.comm = true;
    }
}

static void lens_data_edge(void *opaque)
{
    qemu_set_irq(lens.data_in, lens.p3_3);
}

static void lens_power_off(void)
{
    lens.comm = lens.sending = lens.mask_valid = false;
    lens.qcount = 0;
    timer_del(lens.t_rx);
    timer_del(lens.t_cs);
    timer_del(lens.t_data);
    qemu_set_irq(lens.cs_body, 0);
    qemu_set_irq(lens.data_in, 0);
}

static void lens_pin(void *opaque, int n, int level)
{
    switch (n) {
    case 0:                     /* P5.7 BODY_CS_LENS */
        lens.p5_7 = level;
        if (!lens.comm) {
            timer_mod(lens.t_cs, lens_now() + LENS_EDGE_NS);
        }
        break;
    case 1:                     /* P3.3, body data line */
        if (!lens.comm) {
            lens.p3_3 = level;
            timer_mod(lens.t_data, lens_now() + LENS_EDGE_NS);
        }
        break;
    case 2:                     /* P11.22 drive power */
        if (lens.p11_22 && !level) {
            lens_power_off();
        }
        lens.p11_22 = level;
        break;
    }
}

static uint64_t lens_dmac_read(void *opaque, hwaddr off, unsigned size)
{
    return lens.regs[off / 4];
}

static void lens_dmac_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    unsigned i = off / 4;
    uint32_t old = lens.regs[i];

    if (off == 0x08) {                      /* IntTCClear */
        lens.regs[0] &= ~val;
        lens.regs[1] &= ~val;
        lens_dmac_irq_update();
        return;
    }
    lens.regs[i] = val;
    if (i == DMAC_CH(CH_TX, CH_CFG)) {
        /* memory to peripheral (flow type 1), destination request 8 = the lens UART */
        if ((val & 1) && !(old & 1) && ((val >> 11) & 7) == 1 && ((val >> 6) & 0xF) == 8) {
            unsigned n = (lens.regs[DMAC_CH(CH_TX, CH_CTRL)] & 0xFFF) * 4;

            timer_mod(lens.t_tx, lens_now() + (int64_t)n * LENS_BYTE_NS);
        } else if (!(val & 1)) {
            timer_del(lens.t_tx);
        }
    }
}

static const MemoryRegionOps lens_dmac_ops = {
    .read = lens_dmac_read,
    .write = lens_dmac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void lens_reset(void *opaque)
{
    memset(lens.regs, 0, sizeof(lens.regs));
    lens.p5_7 = lens.p3_3 = lens.p11_22 = false;
    lens.av = AV_F2_8;
    lens.focus = FOCUS_MID;
    lens.qhead = 0;
    timer_del(lens.t_tx);
    lens_power_off();
}

void a6700_lens_create(MemoryRegion *sysmem, DeviceState *gpio, qemu_irq dmac_irq)
{
    static const int outs[] = { 5 * 32 + 7, 3 * 32 + 3, 11 * 32 + 22 };
    A6700SnapBlob *b;
    unsigned i;

    lens.cs_body = qdev_get_gpio_in(gpio, 17 * 32 + 22);
    lens.data_in = qdev_get_gpio_in(gpio, 3 * 32 + 2);
    lens.dmac_irq = dmac_irq;
    for (i = 0; i < ARRAY_SIZE(outs); i++) {
        qdev_connect_gpio_out_named(gpio, "out", outs[i], qemu_allocate_irq(lens_pin, NULL, i));
    }
    lens.as = &address_space_memory;        /* the CP system memory */
    lens.t_cs = timer_new_ns(QEMU_CLOCK_VIRTUAL, lens_cs_edge, NULL);
    lens.t_data = timer_new_ns(QEMU_CLOCK_VIRTUAL, lens_data_edge, NULL);
    lens.t_tx = timer_new_ns(QEMU_CLOCK_VIRTUAL, lens_tx_done, NULL);
    lens.t_rx = timer_new_ns(QEMU_CLOCK_VIRTUAL, lens_rx_step, NULL);
    memory_region_init_io(&lens.mr, NULL, &lens_dmac_ops, NULL, "a6700-lens.dmac",
                          A6700_LENS_DMAC_SIZE);
    memory_region_add_subregion_overlap(sysmem, A6700_LENS_DMAC_BASE, &lens.mr, 2);
    memory_region_init_ram(&lens_sram, NULL, "a6700-lens.sram", A6700_LENS_SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion_overlap(sysmem, A6700_LENS_SRAM_BASE, &lens_sram, 2);
    b = a6700_snap_register("cp-lens", 0, &lens, sizeof(lens));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, mr));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, cs_body));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, data_in));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, dmac_irq));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, as));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, t_cs));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, t_data));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, t_tx));
    a6700_snap_keep(b, A6700_SNAP_FIELD(A6700Lens, t_rx));
    a6700_snap_timer(b, lens.t_cs);
    a6700_snap_timer(b, lens.t_data);
    a6700_snap_timer(b, lens.t_tx);
    a6700_snap_timer(b, lens.t_rx);
    qemu_register_reset(lens_reset, NULL);
    lens_reset(NULL);
    error_printf("sony-a6700-cp: cp-lens=on: generic lens on the mount (P17.21 low), DMAC channels "
                 "0/1 at 0x%llx, CS P17.22, TC INTID 0x17B\n",
                 (unsigned long long)A6700_LENS_DMAC_BASE);
}
