/*
 * CXD90014 16-channel memory DMA used by av-cam.bin (a5000).
 * Units at PA 0xF0102000 (ch0-7) and 0xF0103000 (ch8-15), GIC 173 + ch.
 * Recovered from av-cam: entry_pre copies its initialised data section
 * with it (ch6 regs +0x1C0..+0x1D0, 25 x 16 KiB), ISR 0x439172b0,
 * status 0x43917994, stop 0x43917bb0 (docs/RE_AVCAM_IRQ_BOOT.md):
 *   unit +0x00  per-channel done/IRQ status (bit ch)     +0x08 W clear
 *        +0x0C  per-channel error status                 +0x10 W clear
 *        +0x1C  busy bits (always 0: transfers finish at once)
 *   ch k +0x100 + 0x20*k: +0x00 src PA, +0x04 dst PA, +0x0C cfg (bits
 *        [11:0] = 32-bit word count, 0 = 4096), +0x10 ctl bit0 = start
 * Without this model the engine ran with an all-zero .data section.
 *
 * Peripheral-paced channels (docs/RE_LENS_EMOUNT.md 9.4, lens on UART1):
 * when src or dst equals the FIFO address registered by the board
 * (cxd90014_mdma_set_periph, 0xF2001000 = UART1 DR) the channel does not
 * copy memory.  The driver packs (av-cam 439174D2) cfg bits[11:0] = count
 * in source units, [14:12] = dst width, [17:15] = src width, bit31 = done
 * IRQ enable (43917A4C); ctl +0x10 bit0 = run (start 43917BB0(ch, 1), stop
 * 43917BB0(ch, 0); 43917BF4 reports busy while bit0 = 1).
 *   TX (dst = FIFO): the count * unit bytes go to the peer; done (status
 *       bit, GIC 173 + ch) after the serial time of those bytes.
 *   RX (src = FIFO): stays armed (bit0 = 1).  Bytes the peer produces are
 *       written at +0x04, which advances (43993840 measures progress as
 *       +0x04 - ring start); done when the count is used up.  A read of
 *       +0x04 first lets the peer deliver bytes that are due, so the
 *       guest never loses bytes between that read and its stop.
 * Width code -> bytes: 1 -> 1, 2 -> 2, 3 -> 4 [hypothesis: lens ring
 * 0x200 units of width 1 = 512 bytes, TX 12 units of width 3 >= 41-byte
 * frame].
 */
#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "qemu/timer.h"
#include "hw/dma/cxd90014_mdma.h"
#include "trace.h"

#define TYPE_CXD_MDMA "cxd90014-mdma"
OBJECT_DECLARE_SIMPLE_TYPE(MdmaState, CXD_MDMA)

struct MdmaState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t reg[0x1000 / 4];
    uint32_t status, err;
    bool rc_lists;
    enum { RC_IDLE, RC_LOADED, RC_NEXT } rc[2];
    qemu_irq irq[8];
    /* peripheral-paced mode */
    uint32_t pfifo;
    uint32_t ns_per_byte;
    CxdMdmaPeriphTx ptx;
    CxdMdmaPeriphPull ppull;
    void *popaque;
    uint32_t rx_left[8];
    QEMUTimer *tx_t[8];
};

static void mdma_update(MdmaState *s)
{
    for (int k = 0; k < 8; k++) {
        qemu_set_irq(s->irq[k], (s->status >> k) & 1);
    }
}

static uint32_t *mdma_ch(MdmaState *s, int k)
{
    return &s->reg[(0x100 + 0x20 * k) / 4];
}

static void mdma_done(MdmaState *s, int k)
{
    mdma_ch(s, k)[4] &= ~1u;
    s->status |= 1u << k;
    mdma_update(s);
}

static void mdma_tx_done(void *opaque)
{
    MdmaState *s = opaque;
    for (int k = 0; k < 8; k++) {
        if (s->tx_t[k] && !timer_pending(s->tx_t[k]) &&
            (mdma_ch(s, k)[4] & 1) && mdma_ch(s, k)[1] == s->pfifo) {
            trace_cxd_mdma_periph_done(k,
                                       qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
            mdma_done(s, k);
        }
    }
}

/* count in source units, width code from cfg [17:15] (hypothesis above) */
static size_t mdma_periph_len(uint32_t cfg)
{
    static const uint8_t unit[8] = { 1, 1, 2, 4, 4, 4, 4, 4 };
    uint32_t n = cfg & 0xfff;
    return (size_t)(n ? n : 4096) * unit[(cfg >> 15) & 7];
}

static void mdma_run_periph(MdmaState *s, int k)
{
    uint32_t *c = mdma_ch(s, k);
    size_t len = mdma_periph_len(c[3]);

    if (c[1] == s->pfifo) {
        g_autofree uint8_t *buf = g_malloc(len);
        address_space_read(&address_space_memory, c[0],
                           MEMTXATTRS_UNSPECIFIED, buf, len);
        trace_cxd_mdma_periph_tx(k, c[0], len);
        if (s->ptx) {
            s->ptx(s->popaque, buf, len);
        }
        timer_mod(s->tx_t[k], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)len * s->ns_per_byte);
    } else {
        s->rx_left[k] = len;
        trace_cxd_mdma_periph_rx_arm(k, c[1], len);
    }
}

size_t cxd90014_mdma_periph_rx(DeviceState *dev, const uint8_t *buf,
                               size_t len)
{
    MdmaState *s = CXD_MDMA(dev);

    for (int k = 0; k < 8; k++) {
        uint32_t *c = mdma_ch(s, k);
        size_t n;

        if (!(c[4] & 1) || c[0] != s->pfifo || c[1] == s->pfifo) {
            continue;
        }
        n = MIN(len, s->rx_left[k]);
        address_space_write(&address_space_memory, c[1],
                            MEMTXATTRS_UNSPECIFIED, buf, n);
        trace_cxd_mdma_periph_rx(k, c[1], n);
        c[1] += n;
        s->rx_left[k] -= n;
        if (!s->rx_left[k]) {
            mdma_done(s, k);
        }
        return n;
    }
    return 0;
}

void cxd90014_mdma_set_periph(DeviceState *dev, uint32_t fifo,
                              uint32_t ns_per_byte,
                              CxdMdmaPeriphTx tx, CxdMdmaPeriphPull pull,
                              void *opaque)
{
    MdmaState *s = CXD_MDMA(dev);
    s->pfifo = fifo;
    s->ns_per_byte = ns_per_byte;
    s->ptx = tx;
    s->ppull = pull;
    s->popaque = opaque;
    for (int k = 0; k < 8; k++) {
        if (!s->tx_t[k]) {
            s->tx_t[k] = timer_new_ns(QEMU_CLOCK_VIRTUAL, mdma_tx_done, s);
        }
    }
}

/*
 * The RC strip loader and the bit 13 frame delimiter were identified in
 * Oein/a5000-emulator (05742f1, RE_MOVIE_STANDBY.md, sections 6.17-6.19).
 * ILCE-7RM2 4.01 uses two independent rings on MDMA1. Each head is in
 * the channel registers. Subsequent items are little-endian DDR tuples.
 * Restrict descriptor reads to DDR and writes to the observed RC banks.
 */
enum {
    RC_IIB_BASE = 0x60000000,
    RC_UHD_PITCH = 3840 * 2,
    RC_UHD_WINDOW = 1984 * 2,
    RC_UHD_ROWS = 2160,
};

static uint32_t mdma_rc_control(unsigned side)
{
    return 0x20803 + (side << 16);
}

static bool mdma_rc_read(uint32_t addr, void *buf, size_t len)
{
    return !(addr & 3) && addr >= 0x80000000 && addr <= 0xc0000000 - len &&
           address_space_read(&address_space_memory, addr,
                              MEMTXATTRS_UNSPECIFIED, buf, len) == MEMTX_OK;
}

static bool mdma_rc_frame(MdmaState *s, int k, bool resume)
{
    uint32_t *c = mdma_ch(s, k);
    unsigned side = k / 2;
    uint32_t base = side ? 0xf3980000 : 0xf3880000;
    uint32_t start = RC_IIB_BASE + side * (RC_UHD_PITCH - RC_UHD_WINDOW);
    uint32_t filled = 0;
    bool movie = true;
    static const struct {
        uint16_t offset, bytes;
    } layout[] = {
        { 0x6018, 4 }, { 0x7010, 0x1e4 }, /* once per frame */
        { 0xd024, 20 }, { 0xe024, 20 }, { 0x0044, 4 }, { 0xb000, 0x70 },
    };
    uint8_t buf[0x1e4];

    /* 31 strips per side at 4K. Bound even a cyclic or unfinished list. */
    for (unsigned i = 0; i < 2 + 4 * 64; i++) {
        unsigned slot = i < 2 ? i : 2 + (i - 2) % 4;
        size_t len = layout[slot].bytes;

        if (i || resume) {
            uint32_t item[4];

            if (!mdma_rc_read(c[2], item, sizeof(item))) {
                return false;
            }
            for (unsigned j = 0; j < ARRAY_SIZE(item); j++) {
                c[j] = le32_to_cpu(item[j]);
            }
        }
        if (c[1] != base + layout[slot].offset || (c[3] & 0xfff) != len / 4 ||
            !mdma_rc_read(c[0], buf, len) ||
            address_space_write(&address_space_memory, c[1],
                                MEMTXATTRS_UNSPECIFIED, buf, len) != MEMTX_OK) {
            return false;
        }
        trace_cxd_mdma_copy(k, c[0], c[1], len);
        if (c[1] == base + 0xb000) {
            uint32_t ctrl = ldl_le_p(buf + 0x14);
            uint32_t addr = ldl_le_p(buf + 0x18);
            uint32_t bytes = ldl_le_p(buf + 0x1c);
            uint32_t skip = ldl_le_p(buf + 0x20);
            uint32_t rows = ldl_le_p(buf + 0x24);

            /* Two 1984-pixel windows overlap by 128 pixels at UHD. */
            movie = movie && (ctrl & ~0x2000u) == mdma_rc_control(side) &&
                    addr == start + filled && bytes && !(bytes & 3) &&
                    bytes <= RC_UHD_WINDOW - filled &&
                    skip == RC_UHD_PITCH - bytes && rows == RC_UHD_ROWS - 1;
            if (movie) {
                filled += bytes;
            }
            if (!(ctrl & 0x2000)) {
                /* Never fetch the opposite frame speculatively. */
                if (movie && filled == RC_UHD_WINDOW) {
                    s->rc[side] = RC_LOADED;
                }
                return true;
            }
        }
    }
    return false;
}

static void mdma_rc_run(MdmaState *s, int k, bool resume)
{
    uint32_t *c = mdma_ch(s, k);

    if (mdma_rc_frame(s, k, resume)) {
        mdma_done(s, k);
    } else {
        c[4] &= ~1u;
        s->err |= 1u << k;
        qemu_log_mask(LOG_GUEST_ERROR, "cxd90014-mdma: invalid RC list "
                      "ch%d dst=0x%08x next=0x%08x\n", k, c[1], c[2]);
    }
}

bool cxd90014_mdma_rc_consume(DeviceState *dev, unsigned side, uint32_t ctrl,
                              uint32_t addr, uint32_t size)
{
    MdmaState *s = CXD_MDMA(dev);
    int k = 2 * side;

    if (side >= ARRAY_SIZE(s->rc) || !s->rc_lists ||
        ctrl != mdma_rc_control(side) || addr != RC_IIB_BASE ||
        size != RC_UHD_WINDOW * RC_UHD_ROWS) {
        return false;
    }
    if (s->rc[side] == RC_NEXT) {
        s->rc[side] = RC_IDLE;
        mdma_rc_run(s, k, true);
    }
    if (s->rc[side] != RC_LOADED) {
        return false;
    }
    s->rc[side] = mdma_ch(s, k)[2] ? RC_NEXT : RC_IDLE;
    return true;
}

static void mdma_run(MdmaState *s, int k)
{
    uint32_t *c = mdma_ch(s, k);
    uint32_t words = c[3] & 0xfff;
    size_t len = (size_t)(words ? words : 4096) * 4;
    uint32_t base = k == 0 ? 0xf3880000 : 0xf3980000;

    if (s->rc_lists && (k == 0 || k == 2) && c[1] == base + 0x6018 &&
        words == 1 && c[2]) {
        mdma_rc_run(s, k, false);
        return;
    }
    g_autofree uint8_t *buf = g_malloc(len);
    address_space_read(&address_space_memory, c[0], MEMTXATTRS_UNSPECIFIED,
                       buf, len);
    address_space_write(&address_space_memory, c[1], MEMTXATTRS_UNSPECIFIED,
                        buf, len);
    trace_cxd_mdma_copy(k, c[0], c[1], len);
    mdma_done(s, k);
}

static uint64_t mdma_read(void *opaque, hwaddr off, unsigned size)
{
    MdmaState *s = opaque;
    switch (off) {
    case 0x00: return s->status;
    case 0x0C: return s->err;
    case 0x1C: return 0;
    }
    if (s->ppull && off >= 0x100 && off < 0x200 && (off & 0x1f) == 0x04) {
        uint32_t *c = mdma_ch(s, (off - 0x100) / 0x20);
        if ((c[4] & 1) && c[0] == s->pfifo && c[1] != s->pfifo) {
            s->ppull(s->popaque);       /* RX progress read: take bytes */
        }
    }
    return s->reg[off / 4];
}

static void mdma_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    MdmaState *s = opaque;
    switch (off) {
    case 0x08:
        s->status &= ~v;
        mdma_update(s);
        return;
    case 0x10:
        s->err &= ~v;
        return;
    }
    uint32_t old = s->reg[off / 4];
    s->reg[off / 4] = v;
    if (s->rc_lists && ((off >= 0x100 && off <= 0x110) ||
                        (off >= 0x140 && off <= 0x150))) {
        /* Reprogram or stop cancels any pending ring continuation. */
        unsigned side = (off - 0x100) / 0x40;
        s->rc[side] = RC_IDLE;
    }
    if (off >= 0x100 && off < 0x200 && (off & 0x1f) == 0x10) {
        int k = (off - 0x100) / 0x20;
        uint32_t *c = mdma_ch(s, k);

        if (s->pfifo && (c[0] == s->pfifo || c[1] == s->pfifo)) {
            /* the driver read-modify-writes +0x10: act on bit0 edges */
            if (!((old ^ v) & 1)) {
                return;
            }
            if (!(v & 1)) {
                if (s->tx_t[k]) {
                    timer_del(s->tx_t[k]);      /* stop (43917BB0(ch, 0)) */
                }
            } else {
                mdma_run_periph(s, k);
            }
        } else if (v & 1) {
            mdma_run(s, k);
        }
    }
}

static const MemoryRegionOps mdma_ops = {
    .read = mdma_read, .write = mdma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void mdma_reset(DeviceState *dev)
{
    MdmaState *s = CXD_MDMA(dev);
    memset(s->reg, 0, sizeof(s->reg));
    s->status = s->err = 0;
    memset(s->rc, 0, sizeof(s->rc));
    mdma_update(s);
    memset(s->rx_left, 0, sizeof(s->rx_left));
    for (int k = 0; k < 8; k++) {
        if (s->tx_t[k]) {
            timer_del(s->tx_t[k]);
        }
    }
}

static void mdma_init(Object *obj)
{
    MdmaState *s = CXD_MDMA(obj);
    memory_region_init_io(&s->mr, obj, &mdma_ops, s, "cxd-mdma", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    for (int i = 0; i < 8; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
}

static const Property mdma_props[] = {
    DEFINE_PROP_BOOL("rc-lists", MdmaState, rc_lists, false),
};

static void mdma_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_props(DEVICE_CLASS(klass), mdma_props);
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mdma_reset);
}

static const TypeInfo mdma_info = {
    .name = TYPE_CXD_MDMA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MdmaState),
    .instance_init = mdma_init,
    .class_init = mdma_class_init,
};

static void mdma_register(void)
{
    type_register_static(&mdma_info);
}
type_init(mdma_register)
