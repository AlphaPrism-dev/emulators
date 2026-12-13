/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 AP SIO channel with the AP <-> Darwin link (darwin-link, E6700011, opt-in).
 *
 * Created only by sony-a6700 darwin-link=<chardev id>; without it 0xF1005000 stays in the
 * a6700-soc catch-all as before.  Labels: [O] observed in a6700 bytes, [W] upstream A7IV lead
 * (DavidBuchanan314/ILCE-7M4-RE 38edb6da), [I] inference, [A] assumption, [U] unknown.
 *
 * Register contract (offsets from 0xF1005000 + ch * 0x1000; [O] a6700 GPL platform.c:215-234
 * SIO_IO_BASE(ch) = 0xF1005000 + 0x1000 * ch, IRQ_SIO(ch) = 261 + ch, i.e. GIC SPI 0xE5 + ch):
 *   +0x00 CTRL   bit 29 START/BUSY: a 0 -> 1 write starts one transfer; it reads 1 until the
 *                transfer has ended.  [O] the a6700 eMMC loader's Darwin primitive 0xFE04DD3C
 *                writes 0xD8000000, sets bit 29 (0xFE04DE98..0xFE04DEA0) and polls until it
 *                reads 0 (0xFE04DEB0..0xFE04DECC, at most 0x10000 reads, else error 3), so the
 *                hardware clears it.  Bits 31/30 are write-1 strobes: [I] bit 31 acknowledges
 *                the end-of-transfer interrupt, bit 30 the error status (a6700 sio.ko IRQ
 *                handler .text+0x298 writes (old & 0x15000000) | 0xC0000000).  Bit 25 reads
 *                the error status [O sio.ko keeps it as the result].  Bits 28/27/26/24 are
 *                stored.  A write with bit 29 clear while a transfer is busy abandons it.
 *   +0x04 CTRL2  0x30000000 | mode << 24 [O loader, sio.ko]; stored.
 *   +0x08        written 0 before every transfer [O]; stored, meaning [U].
 *   +0x0C LEN    (bytes - 1) << 24 [O loader 0x7F000000 for 0x80 bytes, sio.ko (len-1)<<24].
 *   +0x10 CFG    bit 24: interrupt enable [I] (sio.ko sets it before an IRQ-driven start; the
 *                loader sets it and polls).  IRQ line = end-of-transfer status && bit 24.
 *   +0x14/+0x18  rate (rate << 24, (rate << 16) & 0xFF000000) [O]; stored, not modelled.
 *   +0x100..+0x1FF one data buffer for both directions [O loader: TX memcpy to +0x100 before
 *                the start, RX memcpy from +0x100 after it; W upstream darwin.c].
 * The chip select is the AP GPIO XCS (loader: Backup 0xF900B1/0xF9006D, stock Backup map A =
 * P4.2 [O], driven by WDATA_CLR/SET around the transfer); it is not modelled: the START write
 * is the transaction [A].
 *
 * Link (master side, wire in a6700-sio.h): the transfer is synchronous.  The START write sends
 * one XFER {seq, n bytes} and reads the XFER_RESP {seq, n bytes} on the same chardev before the
 * write returns (blocking, the BQL held), so the guest sees BUSY clear at its first poll and
 * its instruction count does not depend on host timing [A].  The Darwin machine answers once
 * its SIO slave is armed (sony-a6700-darwin.c).  Without a connected, greeted peer, or after
 * a link error, START leaves BUSY set (fail-closed: no byte is invented; the loader then times
 * out its poll, error 3).  Snapshots are blocked while the device exists.
 */
#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "migration/blocker.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "exec/memory.h"
#include "a6700-sio.h"

OBJECT_DECLARE_SIMPLE_TYPE(A6700SioState, A6700_SIO)

#define SIO_CTRL_ACK    BIT(31)
#define SIO_CTRL_ERRCLR BIT(30)
#define SIO_CTRL_BUSY   BIT(29)
#define SIO_CTRL_ERR    BIT(25)
#define SIO_CTRL_STORE  (BIT(28) | BIT(27) | BIT(26) | BIT(24))
#define SIO_CFG_IE      BIT(24)
#define SIO_DATA        0x100
#define SIO_LOG_MAX     32

struct A6700SioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    CharBackend chr;
    uint32_t ch;

    uint32_t ctrl, ctrl2, r08, len, cfg, rate0, rate1;
    uint8_t data[DW_LINK_MAX_DATA];
    bool done, error;

    bool connected, hello_ok, failed, nopeer_logged;
    uint32_t seq;
    uint64_t xfers;
    unsigned logged;
    Error *blocker;
};

static void sio_update_irq(A6700SioState *s)
{
    qemu_set_irq(s->irq, s->done && (s->cfg & SIO_CFG_IE));
}

/* ------------------------------------------------------------------ link (synchronous) */

static void sio_fail(A6700SioState *s, const char *why)
{
    if (!s->failed) {
        error_printf("a6700-sio ch%u: LINK-REFUSE %s; BUSY stays set, no further transfer\n",
                     s->ch, why);
    }
    s->failed = true;
    s->error = true;
}

static bool sio_send(A6700SioState *s, uint8_t type, const uint8_t *body, uint32_t len)
{
    uint8_t frame[DW_LINK_HDR + DW_LINK_MAX_PAYLOAD];

    frame[0] = DW_LINK_MAGIC;
    frame[1] = type;
    stw_le_p(frame + 2, len);
    memcpy(frame + DW_LINK_HDR, body, len);
    if (qemu_chr_fe_write_all(&s->chr, frame, DW_LINK_HDR + len) != (int)(DW_LINK_HDR + len)) {
        sio_fail(s, "link write failed");
        return false;
    }
    return true;
}

/* Read one frame of the expected type and exact payload length (blocking). */
static bool sio_recv(A6700SioState *s, uint8_t want, uint8_t *body, uint32_t len)
{
    uint8_t hdr[DW_LINK_HDR];
    uint32_t got;

    if (qemu_chr_fe_read_all(&s->chr, hdr, DW_LINK_HDR) != DW_LINK_HDR) {
        sio_fail(s, "link closed while waiting for the Darwin reply");
        return false;
    }
    got = lduw_le_p(hdr + 2);
    if (hdr[0] != DW_LINK_MAGIC || got > DW_LINK_MAX_PAYLOAD) {
        sio_fail(s, "bad frame magic or length from the Darwin side");
        return false;
    }
    if (hdr[1] == DW_LINK_ERROR) {
        char text[DW_LINK_MAX_PAYLOAD + 1];

        if (qemu_chr_fe_read_all(&s->chr, (uint8_t *)text, got) != (int)got) {
            got = 0;
        }
        text[got] = 0;
        error_printf("a6700-sio ch%u: Darwin side reported: %s\n", s->ch, text);
        sio_fail(s, "peer ERROR frame");
        return false;
    }
    if (hdr[1] != want || got != len) {
        sio_fail(s, "unexpected frame type or payload length from the Darwin side");
        return false;
    }
    if (qemu_chr_fe_read_all(&s->chr, body, len) != (int)len) {
        sio_fail(s, "short payload from the Darwin side");
        return false;
    }
    return true;
}

static bool sio_hello(A6700SioState *s)
{
    uint8_t b[4] = { DW_LINK_VERSION, DW_ROLE_AP, 0, 0 };

    if (!sio_send(s, DW_LINK_HELLO, b, sizeof(b)) || !sio_recv(s, DW_LINK_HELLO, b, sizeof(b))) {
        return false;
    }
    if (b[0] != DW_LINK_VERSION || b[1] != DW_ROLE_DARWIN) {
        sio_fail(s, "HELLO version/role from the Darwin side");
        return false;
    }
    s->hello_ok = true;
    error_printf("a6700-sio ch%u: Darwin link open (peer role %u)\n", s->ch, b[1]);
    return true;
}

static bool sio_exchange(A6700SioState *s, uint32_t n)
{
    uint8_t body[DW_LINK_MAX_PAYLOAD];
    uint8_t tx0 = s->data[0];

    s->seq++;
    stl_le_p(body, s->seq);
    memcpy(body + 4, s->data, n);
    if (!sio_send(s, DW_LINK_XFER, body, 4 + n) ||
        !sio_recv(s, DW_LINK_XFER_RESP, body, 4 + n)) {
        return false;
    }
    if (ldl_le_p(body) != s->seq) {
        sio_fail(s, "XFER_RESP sequence differs from the XFER");
        return false;
    }
    memcpy(s->data, body + 4, n);
    s->xfers++;
    if (s->logged < SIO_LOG_MAX || s->xfers % 100 == 0) {
        s->logged++;
        error_printf("a6700-sio ch%u: XFER #%" PRIu64 " %u bytes: AP byte0 0x%02x, Darwin byte0 "
                     "0x%02x, Darwin crc field 0x%04x\n", s->ch, s->xfers, n, tx0, s->data[0],
                     n == 0x80 ? lduw_le_p(s->data + 0x7E) : 0);
    }
    return true;
}

static void sio_start(A6700SioState *s)
{
    uint32_t n = ((s->len >> 24) & 0xFF) + 1;

    if (!s->connected || s->failed) {
        if (!s->nopeer_logged) {
            s->nopeer_logged = true;
            error_printf("a6700-sio ch%u: START of %u bytes without a Darwin peer; BUSY stays "
                         "set (fail-closed, no data invented)\n", s->ch, n);
        }
        return;
    }
    if (!s->hello_ok && !sio_hello(s)) {
        return;
    }
    if (!sio_exchange(s, n)) {
        return;
    }
    s->ctrl &= ~SIO_CTRL_BUSY;
    s->done = true;
}

static void sio_event(void *opaque, QEMUChrEvent event)
{
    A6700SioState *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        s->connected = true;
        error_printf("a6700-sio ch%u: chardev connected\n", s->ch);
    } else if (event == CHR_EVENT_CLOSED) {
        s->connected = false;
        s->hello_ok = false;
        error_printf("a6700-sio ch%u: chardev closed\n", s->ch);
    }
}

/* ------------------------------------------------------------------ registers */

static uint64_t sio_read(void *opaque, hwaddr off, unsigned size)
{
    A6700SioState *s = opaque;
    uint64_t v = 0;

    if (off >= SIO_DATA && off + size <= SIO_DATA + DW_LINK_MAX_DATA) {
        for (unsigned i = 0; i < size; i++) {
            v |= (uint64_t)s->data[off - SIO_DATA + i] << (8 * i);
        }
        return v;
    }
    if (size != 4) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-sio: %u-byte read of +0x%x\n", size, (unsigned)off);
        return 0;
    }
    switch (off) {
    case 0x00: return s->ctrl | (s->error ? SIO_CTRL_ERR : 0);
    case 0x04: return s->ctrl2;
    case 0x08: return s->r08;
    case 0x0C: return s->len;
    case 0x10: return s->cfg;
    case 0x14: return s->rate0;
    case 0x18: return s->rate1;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-sio: read of unknown offset +0x%x\n", (unsigned)off);
        return 0;
    }
}

static void sio_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700SioState *s = opaque;
    uint32_t v = (uint32_t)val;

    if (off >= SIO_DATA && off + size <= SIO_DATA + DW_LINK_MAX_DATA) {
        for (unsigned i = 0; i < size; i++) {
            s->data[off - SIO_DATA + i] = val >> (8 * i);
        }
        return;
    }
    if (size != 4) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-sio: %u-byte write of +0x%x\n", size, (unsigned)off);
        return;
    }
    switch (off) {
    case 0x00: {
        bool start = (v & SIO_CTRL_BUSY) && !(s->ctrl & SIO_CTRL_BUSY);

        if (v & SIO_CTRL_ACK) {
            s->done = false;
        }
        if (v & SIO_CTRL_ERRCLR) {
            s->error = false;
        }
        s->ctrl = v & (SIO_CTRL_STORE | SIO_CTRL_BUSY);
        if (start) {
            sio_start(s);
        }
        break;
    }
    case 0x04: s->ctrl2 = v; break;
    case 0x08: s->r08 = v; break;
    case 0x0C: s->len = v; break;
    case 0x10: s->cfg = v; break;
    case 0x14: s->rate0 = v; break;
    case 0x18: s->rate1 = v; break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-sio: write 0x%x to unknown offset +0x%x\n", v,
                      (unsigned)off);
        return;
    }
    sio_update_irq(s);
}

/*
 * 8-byte accesses are valid and split into two 4-byte ones: [O] the loader's RX copy is the
 * memcpy at 0xFE04C100 (ldp w3, w4, [x1]), which QEMU performs as one 8-byte load; with
 * max_access_size 4 it took a synchronous abort (run dw-rom1, ELR 0xFE04C100, fatal -307).
 */
static const MemoryRegionOps sio_ops = {
    .read = sio_read,
    .write = sio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ device */

static void sio_reset(DeviceState *dev)
{
    A6700SioState *s = A6700_SIO(dev);

    s->ctrl = s->ctrl2 = s->r08 = s->len = s->cfg = s->rate0 = s->rate1 = 0;
    memset(s->data, 0, sizeof(s->data));
    s->done = s->error = false;
    sio_update_irq(s);
}

static void sio_realize(DeviceState *dev, Error **errp)
{
    A6700SioState *s = A6700_SIO(dev);

    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "a6700-sio: needs a chardev (darwin-link)");
        return;
    }
    /* no read handler: the XFER_RESP is read synchronously in sio_start() */
    qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, sio_event, NULL, s, NULL, true);
    error_setg(&s->blocker, "a6700-sio: the Darwin link state is not migrated");
    migrate_add_blocker(&s->blocker, errp);
}

static void sio_init(Object *obj)
{
    A6700SioState *s = A6700_SIO(obj);

    memory_region_init_io(&s->iomem, obj, &sio_ops, s, TYPE_A6700_SIO, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property sio_props[] = {
    DEFINE_PROP_CHR("chardev", A6700SioState, chr),
    DEFINE_PROP_UINT32("ch", A6700SioState, ch, 0),
};

static void sio_class_init(ObjectClass *klass, A6700_CLASS_DATA *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 AP SIO channel + AP<->Darwin link (opt-in, E6700011)";
    dc->realize = sio_realize;
    device_class_set_props(dc, sio_props);
    device_class_set_legacy_reset(dc, sio_reset);
}

static const TypeInfo sio_info = {
    .name          = TYPE_A6700_SIO,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700SioState),
    .instance_init = sio_init,
    .class_init    = sio_class_init,
};

static void sio_register_types(void)
{
    type_register_static(&sio_info);
}

type_init(sio_register_types)
