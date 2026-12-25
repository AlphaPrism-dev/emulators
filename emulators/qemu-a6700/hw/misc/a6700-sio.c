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
 * write returns (the BQL held), so the guest sees BUSY clear at its first poll and its
 * instruction count does not depend on host timing [A].  The Darwin machine answers each XFER
 * at once from its SIO slave state (J.1, sony-a6700-darwin.c).  The wait is bounded by a host
 * wall budget per START (J.2, SIO_WAIT_US) [A]: a budget expiry, a closed peer or a protocol
 * error never completes the transfer, leaves BUSY set and requests a shutdown with a host-error
 * cause (never a synchronous vm_stop: START runs inside a vCPU MMIO write).  The launcher reports
 * that stop as stop.reason "sio-timeout".  Without a connected, greeted peer START leaves BUSY
 * set (fail-closed: no byte is invented; the loader then times out its poll, error 3).
 * plan U.1 (sio-boundary-apply, default on through the machine): the START sends a stamped XFER
 * {seq, u64 stamp, n bytes}, the stamp being the guest ns of the START; the machine is asked for a stop
 * A6700_SIO_CUT_NS later (U.1.2, the epoch then holds one frame).  Darwin answers from its paused TX FIFO
 * and applies the frame at its stamp (sony-a6700-darwin.c dw_sio_receive / dw_sio_apply).  HELLO version 2
 * when on.  =off: the on-arrival exchange above, HELLO version 1.
 * plan Y.1 (sio-xfer-time, default on, needs darwin-link and sio-boundary-apply): the answer is still taken at the
 * START, but BUSY (bit 29) stays set for T = 8 * n * 2 * (div + 1) / 47 MHz, div = B+0x14 >> 24, and the done
 * latch and the IRQ follow at the end of T, as the kernel driver expects (the AP keeps its self-clearing bit 29: the
 * loader polls it until clear).  The formula is the CP's cp-sio-xfer contract (sony-a6700-cp.c, E9865, the
 * "Open conflict" block): [I] the same Sony SIO macro on the AP.  A zero +0x14 word takes the 100 us fallback
 * (logged once).  T goes to Darwin in the stamped XFER, which applies the frame character by character.  A write
 * while the transfer is in flight (bit 29 cleared, or set again) stops the VM: "sio-abort-mid-frame".  =off: T = 0,
 * BUSY clears at the START as in plan U.
 * plan AR (property role = "cp", the CP's channel 5 at 0xF100A000 towards the same Darwin MFS5): the same registers and
 * stamped XFER, with the two differences of the CP driver [O cpapp-b.bin 0xBDBD6C / 0xBDBDC8 / 0xBDBD8C].  (1) Bit 29 is
 * the done latch: it stays set after the end of T until software clears it (the CP's completion test reads it set; the
 * AP loader polls it until clear, so role "ap" self-clears).  [A] The cause is [U]: no register bit separates the two
 * drivers.  (2) The answer is not taken at the START: Darwin feeds its MFS5 from the DMAC and answers only after it
 * has run through the frame, so the START sends the XFER and returns, and the end of T (stamp + T + A6700_SIO_SETTLE_NS)
 * reads the XFER_RESP; the launcher has run Darwin to that point by then (the CP's cut stop is at stamp + T).
 * The CP's stop at stamp + T (the end of the frame, with Darwin's at stamp + T + A6700_SIO_SETTLE_NS) is new: the AP's cut is
 * stamp + A6700_SIO_CUT_NS.  A frame in flight across a boundary asks for its stop again when the machine resumes.
 * plan AV (role cp, HELLO version 4): Darwin's P09 level changes arrive as LINE frames {id, level, stamp} between the answers; they
 * are queued in stamp order and applied to the CP's input port 0x11 pin 0x10 when the CP resumes at a boundary (sio_line_apply);
 * one applied more than a tick (33.3 ms) after the CP frame it follows (within a tick) is the stop "link-line-late"; a line
 * that follows no CP frame has no deadline.
 * Snapshots are blocked while the device exists.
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
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qom/object.h"
#include "exec/memory.h"
#include "io/channel.h"
#include "io/channel-socket.h"
#include "chardev/char-socket.h"
#include "system/runstate.h"
#include "a6700-sio.h"
#include "../arm/a6700-ckpt.h"    /* state sections and arena of the boot checkpoint: after the QEMU headers */

OBJECT_DECLARE_SIMPLE_TYPE(A6700SioState, A6700_SIO)

#define SIO_CTRL_ACK    BIT(31)
#define SIO_CTRL_ERRCLR BIT(30)
#define SIO_CTRL_BUSY   BIT(29)
#define SIO_CTRL_ERR    BIT(25)
#define SIO_CTRL_STORE  (BIT(28) | BIT(27) | BIT(26) | BIT(24))
#define SIO_CFG_IE      BIT(24)
#define SIO_DATA        0x100
#define SIO_LOG_MAX     32
/* J.2 [A]: host wall budget for the peer's answers to one START (HELLO, then XFER), a safety stop. */
#define SIO_WAIT_US     (10 * G_USEC_PER_SEC)
/* plan Y.1 [I]: the CP's SIO clock (E9865 CP_SIO_CLK_HZ) and fallback (B+0x14 = 0); the AP loader writes +0x14 = 0x03000000 */
#define SIO_CLK_HZ      47000000ULL
#define SIO_FALLBACK_NS 100000

/*
 * Drift-guard counters (a6700-sio.h, tools/research/a6700.py lockstep): the XFER and XFER_RESP
 * frames that crossed the link in this process.  File-scope and not migrated (no vmstate field,
 * no property): the snapshot layout is unchanged.
 */
static uint64_t sio_frames_tx, sio_frames_rx;
static A6700SioState *sio_ap;           /* the AP's greeted link, for the XPWR_OFF line (file scope, layout-neutral) */

/*
 * plan U.1 (sio-boundary-apply, file scope like the counters, one SIO endpoint per process): the stamped
 * XFER and HELLO version 2.  The AP stamps each XFER with its guest ns and asks for a stop SIO_CUT ns later
 * (U.1.2).  sio_queue_in / sio_queue_out: XFERs sent and answers received (queued = in - out).
 */
static bool sio_bapply;
static A6700SioCutFn sio_cut_fn;
static uint64_t sio_queue_in, sio_queue_out;
/* plan Y.1 sio-xfer-time (file scope, set by the machine before the device is realized), and its one-time fallback log */
static bool sio_xtime;
static bool sio_fallback_logged;

struct A6700SioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    CharBackend chr;
    uint32_t ch;

    uint32_t ctrl, ctrl2, r08, len, cfg, rate0, rate1;
    uint8_t data[DW_LINK_MAX_DATA];
    bool done, error;
    bool inflight;              /* plan Y.1: BUSY is held for the frame's duration T (busy_timer pending) */
    QEMUTimer *busy_timer;
    char *role;                 /* plan AR: "ap" (default) or "cp" */
    bool cp;                    /* role == "cp": done latch, answer read at the end of T */
    uint32_t cp_n;              /* cp: bytes of the frame in flight */
    int64_t cp_end;             /* cp: stamp + T of the frame in flight */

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

/*
 * J.2: a link failure stops the VM (fail-closed) with an error cause.  BUSY stays set and no later
 * START completes a transfer.  The stop is requested, not synchronous: START runs in a vCPU write.
 */
static void sio_stop(A6700SioState *s)
{
    s->failed = true;
    s->error = true;
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_ERROR);
}

static void sio_fail(A6700SioState *s, const char *why)
{
    if (!s->failed) {
        error_printf("a6700-sio ch%u: LINK-REFUSE %s; BUSY stays set, the VM is stopped\n",
                     s->ch, why);
    }
    sio_stop(s);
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

enum { SIO_RX_OK, SIO_RX_TIMEOUT, SIO_RX_CLOSED };

/*
 * J.2: read exactly len bytes from the peer.  Each chunk waits in poll() on the socket fd (the
 * chardev's QIOChannel) for the rest of the START's host budget; the read after a ready poll
 * returns at once.  A zero-length read, or an error, is a closed peer.
 */
static int sio_read_exact(A6700SioState *s, uint8_t *buf, uint32_t len, int64_t deadline)
{
    SocketChardev *sc = SOCKET_CHARDEV(qemu_chr_fe_get_driver(&s->chr));
    uint32_t got = 0;

    while (got < len) {
        GPollFD pfd;
        int64_t left = deadline - g_get_monotonic_time();
        int ready;
        Error *err = NULL;
        ssize_t n;

        if (!sc->ioc) {
            return SIO_RX_CLOSED;
        }
        pfd.fd = QIO_CHANNEL_SOCKET(sc->ioc)->fd;
        pfd.events = G_IO_IN;
        ready = left > 0 ? qemu_poll_ns(&pfd, 1, left * 1000) : 0;
        if (ready == 0) {
            return SIO_RX_TIMEOUT;
        }
        if (ready < 0) {
            return SIO_RX_CLOSED;
        }
        n = qio_channel_read(sc->ioc, (char *)buf + got, len - got, &err);
        if (n == QIO_CHANNEL_ERR_BLOCK) {
            error_free(err);
            continue;
        }
        if (n <= 0) {
            error_free(err);
            return SIO_RX_CLOSED;
        }
        got += n;
    }
    return SIO_RX_OK;
}

/* J.2: a budget expiry or a closed peer during a transfer: log the distinct text, then stop. */
static void sio_rx_fail(A6700SioState *s, int rc, uint8_t want)
{
    g_autofree char *what = want == DW_LINK_HELLO ? g_strdup("HELLO")
                                                  : g_strdup_printf("XFER #%u", s->seq);

    if (rc == SIO_RX_TIMEOUT) {
        error_printf("a6700-sio: SIO-TIMEOUT: Darwin did not answer %s within %u s (host-side "
                     "safety, not a hardware behaviour); BUSY stays set, the VM is stopped\n",
                     what, (unsigned)(SIO_WAIT_US / G_USEC_PER_SEC));
    } else {
        error_printf("a6700-sio: SIO-PEER-CLOSED: the Darwin side closed the link (or its socket "
                     "failed) during %s; BUSY stays set, the VM is stopped\n", what);
    }
    sio_stop(s);
}

/*
 * plan AV: LINE frames (Darwin -> CP, the net P09 -> port 17 pin 16) arrive on the same socket, between the answers.  They are
 * queued as they are read (here, or by sio_pull when the CP resumes) and applied in stamp order once the CP's clock has
 * reached the stamp (sio_line_apply).  Other frames read ahead by sio_pull wait in the stash for sio_recv.
 */
#define SIO_LINE_MAX     64
#define SIO_LINE_TICK_NS 33333333   /* [I] the CP's link tick (33.3 ms): a line applied later than a tick after its frame is late */

/* test-block-begin: sio-line */
typedef struct SioLine {
    int64_t stamp;
    uint8_t id, level;
} SioLine;

/* Stable insert in stamp order (equal stamps keep their arrival order); false when the queue is full. */
static bool sio_line_insert(SioLine *q, unsigned *n, SioLine l)
{
    unsigned i;

    if (*n >= SIO_LINE_MAX) {
        return false;
    }
    for (i = *n; i > 0 && q[i - 1].stamp > l.stamp; i--) {
        q[i] = q[i - 1];
    }
    q[i] = l;
    (*n)++;
    return true;
}

/*
 * A line is late when it is applied more than one CP tick after the end of the frame it follows.  cp_end is the end of the
 * CP's last frame.  A line that does not follow it within a tick has no deadline: the next lockstep boundary can be up to
 * 100 ms away, so it is applied at the next resume and is never late.
 */
static bool sio_line_late(int64_t now, int64_t stamp, int64_t cp_end)
{
    if (!(cp_end > 0 && stamp >= cp_end && stamp - cp_end <= SIO_LINE_TICK_NS)) {
        return false;
    }
    return now - cp_end > SIO_LINE_TICK_NS;
}
/* test-block-end: sio-line */

typedef struct SioStash {
    uint8_t type;
    uint32_t len;
    uint8_t body[DW_LINK_MAX_PAYLOAD];
} SioStash;

static SioLine sio_lineq[SIO_LINE_MAX];
static unsigned sio_lineq_n;
static SioStash sio_stash[4];
static unsigned sio_stash_n;
static A6700SioLineFn sio_line_fn;
static bool sio_line_level[DW_LINE_P1A + 1];    /* the last applied level per id */
static A6700SioState *sio_cp;                   /* the CP's link, once greeted */
static uint64_t sio_line_applied;

void a6700_sio_set_line_sink(A6700SioLineFn fn)
{
    sio_line_fn = fn;
}

void a6700_sio_redrive_line(void)
{
    if (sio_line_fn) {
        sio_line_fn(DW_LINE_P09, sio_line_level[DW_LINE_P09]);
        sio_line_fn(DW_LINE_P24, sio_line_level[DW_LINE_P24]);
        sio_line_fn(DW_LINE_P1A, sio_line_level[DW_LINE_P1A]);
    }
}

static bool sio_line_take(A6700SioState *s, const uint8_t *body, uint32_t len)
{
    SioLine l;

    if (len != DW_LINE_LEN || (body[0] != DW_LINE_P09 && body[0] != DW_LINE_P24 && body[0] != DW_LINE_P1A) ||
        body[1] > 1 || !sio_line_fn) {
        sio_fail(s, "LINE frame length, id or level");
        return false;
    }
    l.id = body[0];
    l.level = body[1];
    l.stamp = (int64_t)ldq_le_p(body + 2);
    if (!sio_line_insert(sio_lineq, &sio_lineq_n, l)) {
        sio_fail(s, "LINE queue full");
        return false;
    }
    return true;
}

/* Applies the queued lines whose stamp the CP's clock has reached, in stamp order; a line late after its CP frame is the stop link-line-late. */
static void sio_line_apply(A6700SioState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    while (sio_lineq_n && sio_lineq[0].stamp <= now && !s->failed) {
        SioLine l = sio_lineq[0];

        if (sio_line_late(now, l.stamp, s->cp_end)) {
            error_printf("a6700-sio ch%u: link-line-late: line %u -> %u (stamp %" PRId64 " ns) applied at %" PRId64
                         " ns, more than one tick (%d ns) after the frame end %" PRId64 " ns\n", s->ch, l.id, l.level,
                         l.stamp, now, SIO_LINE_TICK_NS, s->cp_end);
            sio_fail(s, "link-line-late");
            return;
        }
        memmove(sio_lineq, sio_lineq + 1, (sio_lineq_n - 1) * sizeof(SioLine));
        sio_lineq_n--;
        sio_line_level[l.id] = l.level;
        sio_line_fn(l.id, l.level);
        sio_line_applied++;
        if (sio_line_applied <= SIO_LOG_MAX || sio_line_applied % 100 == 0) {
            error_printf("a6700-sio ch%u: LINE #%" PRIu64 " id %u level %u stamp %" PRId64 " applied at %" PRId64 " ns\n",
                         s->ch, sio_line_applied, l.id, l.level, l.stamp, now);
        }
    }
}

/* The next frame from the socket (bounded wait, J.2): type, payload and its length. */
static bool sio_frame_read(A6700SioState *s, uint8_t want, uint8_t *type, uint8_t *body, uint32_t *len,
                           int64_t deadline)
{
    uint8_t hdr[DW_LINK_HDR];
    int rc;

    rc = sio_read_exact(s, hdr, DW_LINK_HDR, deadline);
    if (rc != SIO_RX_OK) {
        sio_rx_fail(s, rc, want);
        return false;
    }
    *len = lduw_le_p(hdr + 2);
    if (hdr[0] != DW_LINK_MAGIC || *len > DW_LINK_MAX_PAYLOAD) {
        sio_fail(s, "bad frame magic or length from the Darwin side");
        return false;
    }
    rc = sio_read_exact(s, body, *len, deadline);
    if (rc != SIO_RX_OK) {
        sio_rx_fail(s, rc, want);
        return false;
    }
    *type = hdr[1];
    return true;
}

/* Read one frame of the expected type and exact payload length (bounded wait, J.2); LINE frames on the way are queued. */
static bool sio_recv(A6700SioState *s, uint8_t want, uint8_t *body, uint32_t len, int64_t deadline)
{
    uint8_t type, buf[DW_LINK_MAX_PAYLOAD + 1];
    uint32_t got;

    for (;;) {
        if (sio_stash_n) {
            type = sio_stash[0].type;
            got = sio_stash[0].len;
            memcpy(buf, sio_stash[0].body, got);
            memmove(sio_stash, sio_stash + 1, --sio_stash_n * sizeof(SioStash));
        } else if (!sio_frame_read(s, want, &type, buf, &got, deadline)) {
            return false;
        }
        if (type != DW_LINK_LINE) {
            break;
        }
        if (!sio_line_take(s, buf, got)) {
            return false;
        }
    }
    if (type == DW_LINK_ERROR) {
        buf[got] = 0;
        error_printf("a6700-sio ch%u: Darwin side reported: %s\n", s->ch, (char *)buf);
        sio_fail(s, "peer ERROR frame");
        return false;
    }
    if (type != want || got != len) {
        sio_fail(s, "unexpected frame type or payload length from the Darwin side");
        return false;
    }
    memcpy(body, buf, len);
    return true;
}

/*
 * plan AV: at a resume (the lockstep boundary) the CP reads what Darwin has sent meanwhile: LINE frames are queued, any other
 * frame waits in the stash for sio_recv.  Nothing is read when the socket holds no data.
 */
static void sio_pull(A6700SioState *s)
{
    while (s->connected && !s->failed) {
        SocketChardev *sc = SOCKET_CHARDEV(qemu_chr_fe_get_driver(&s->chr));
        GPollFD pfd;
        SioStash *st;

        if (!sc->ioc) {
            return;
        }
        pfd.fd = QIO_CHANNEL_SOCKET(sc->ioc)->fd;
        pfd.events = G_IO_IN;
        if (qemu_poll_ns(&pfd, 1, 0) <= 0) {
            return;
        }
        if (sio_stash_n == G_N_ELEMENTS(sio_stash)) {
            sio_fail(s, "too many frames read ahead");
            return;
        }
        st = &sio_stash[sio_stash_n];
        if (!sio_frame_read(s, DW_LINK_XFER_RESP, &st->type, st->body, &st->len,
                            g_get_monotonic_time() + SIO_WAIT_US)) {
            return;
        }
        if (st->type == DW_LINK_LINE) {
            if (!sio_line_take(s, st->body, st->len)) {
                return;
            }
        } else {
            sio_stash_n++;
        }
    }
}

static uint8_t sio_version(void)
{
    return sio_bapply ? DW_LINK_VERSION_STAMPED : DW_LINK_VERSION;
}

static bool sio_hello(A6700SioState *s, int64_t deadline)
{
    uint8_t b[4] = { sio_version(), DW_ROLE_AP, 0, 0 };

    if (!sio_send(s, DW_LINK_HELLO, b, sizeof(b)) ||
        !sio_recv(s, DW_LINK_HELLO, b, sizeof(b), deadline)) {
        return false;
    }
    if (b[0] != sio_version() || b[1] != DW_ROLE_DARWIN) {
        sio_fail(s, "HELLO version/role from the Darwin side");
        return false;
    }
    s->hello_ok = true;
    if (s->cp) {
        sio_cp = s;
    } else {
        sio_ap = s;
    }
    error_printf("a6700-sio ch%u: Darwin link open (peer role %u)\n", s->ch, b[1]);
    return true;
}

void a6700_sio_poff_line(void *opaque, int n, int level)
{
    uint8_t b[DW_LINE_LEN] = { DW_LINE_XPWR_OFF, !!level };
    int64_t stamp = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!sio_bapply || !sio_ap) {
        return;
    }
    stq_le_p(b + 2, stamp);
    error_printf("a6700-sio ch%u: XPWR_OFF line %d at %" PRId64 " ns\n", sio_ap->ch, !!level, stamp);
    if (sio_send(sio_ap, DW_LINK_LINE, b, sizeof(b))) {
        sio_frames_tx++;            /* the lockstep drift guard waits until Darwin has it */
    }
}

void a6700_sio_cp_line(void *opaque, int n, int level)
{
    uint8_t b[DW_LINE_LEN] = { n, !!level };
    int64_t stamp = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!sio_bapply || !sio_cp) {
        return;
    }
    stq_le_p(b + 2, stamp);
    error_printf("a6700-sio ch%u: %s line %d at %" PRId64 " ns\n", sio_cp->ch,
                 n == DW_LINE_CAP_REQ ? "CAP_REQ" : "EXP_READY", !!level, stamp);
    if (sio_send(sio_cp, DW_LINK_LINE, b, sizeof(b))) {
        sio_frames_tx++;            /* the lockstep drift guard waits until Darwin has it */
    }
}

/* The XFER_RESP of the frame in flight: copies the n bytes into the data window and counts the frame. */
static bool sio_answer(A6700SioState *s, uint32_t n, uint8_t tx0, int64_t deadline)
{
    uint8_t body[DW_LINK_MAX_PAYLOAD];

    if (!sio_recv(s, DW_LINK_XFER_RESP, body, 4 + n, deadline)) {
        return false;
    }
    sio_frames_rx++;
    if (ldl_le_p(body) != s->seq) {
        sio_fail(s, "XFER_RESP sequence differs from the XFER");
        return false;
    }
    memcpy(s->data, body + 4, n);
    a6700_sio_count_queue(false);
    s->xfers++;
    if (s->logged < SIO_LOG_MAX || s->xfers % 100 == 0) {
        s->logged++;
        error_printf("a6700-sio ch%u: XFER #%" PRIu64 " %u bytes: %s byte0 0x%02x, Darwin byte0 "
                     "0x%02x, Darwin crc field 0x%04x\n", s->ch, s->xfers, n, s->cp ? "CP" : "AP", tx0,
                     s->data[0], n == 0x80 ? lduw_le_p(s->data + 0x7E) : 0);
    }
    return true;
}

/* test-block-begin: sio-cp-stop */
/*
 * The CP's frame in flight (one CP link per process; file scope, layout-neutral).  Its answer may be read only after
 * the CP has stopped at or after the frame's end, because only then does the launcher run Darwin through the frame.
 * The end-of-T timer alone does not show that: under parallel-time a cut armed inside an open round fires at the round's
 * end, together with the timer when T ends inside that round, and the read would block the loop that has to stop the CP.
 */
static bool sio_cp_inside;      /* the last stop asked for is a cut inside the epoch */
static bool sio_cp_stopped;     /* the CP has resumed from such a stop: Darwin has run through the frame */

static void sio_cp_ask(int64_t ns)
{
    sio_cp_inside = sio_cut_fn(ns);
}

/*
 * A resume with a CP frame in flight.  Before end: ask for the stop again (a boundary came first).  At or past end: the
 * stop was made, unless a full boundary came less than SETTLE - DW_GRAIN after end: Darwin's own stop (end + SETTLE)
 * then lies past anything its boundary stop can have reached, and one more stop SETTLE later runs it there.  Nearer to
 * that stop Darwin may stand at or past it already; a request would then run it a whole epoch ahead (stop "skew").
 * It has run through the frame either way, and arms what is left of its own stop at its next resume.
 * Returns the time of the end-of-T timer, 0 while no stop has been made.
 */
static int64_t sio_cp_resume(int64_t now, int64_t end)
{
    if (now < end) {
        sio_cp_ask(end);
        return 0;
    }
    if (!sio_cp_inside && now < end + A6700_SIO_SETTLE_NS - A6700_SIO_DW_GRAIN_NS) {
        sio_cp_ask(now + A6700_SIO_SETTLE_NS);
        return 0;
    }
    sio_cp_stopped = true;
    return MAX(now, end + A6700_SIO_SETTLE_NS);
}
/* test-block-end: sio-cp-stop */

static bool sio_exchange(A6700SioState *s, uint32_t n, int64_t t_ns, int64_t deadline)
{
    uint8_t body[DW_LINK_MAX_PAYLOAD];
    uint8_t tx0 = s->data[0];
    uint32_t hdr = 4;

    s->seq++;
    stl_le_p(body, s->seq);
    if (sio_bapply) {
        /* plan U.1: the frame carries the START's guest ns; the stop is cut to a short epoch (U.1.2) */
        int64_t stamp = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        stq_le_p(body + 4, stamp);
        stl_le_p(body + 12, (uint32_t)t_ns);     /* plan Y.1: T, 0 = one frame at the stamp */
        hdr += DW_LINK_STAMP;
        s->cp_end = stamp + t_ns;
        if (s->cp) {
            sio_cp_stopped = !sio_cut_fn;                   /* without a cut hook there is no stop to wait for */
            if (sio_cut_fn) {
                sio_cp_ask(s->cp_end);                      /* plan AR: the CP stops at the end of T */
            }
        } else if (sio_cut_fn) {
            sio_cut_fn(stamp + A6700_SIO_CUT_NS);
        }
        a6700_sio_count_queue(true);
    }
    memcpy(body + hdr, s->data, n);
    if (!sio_send(s, DW_LINK_XFER, body, hdr + n)) {
        return false;
    }
    sio_frames_tx++;
    if (s->cp) {
        s->cp_n = n;                              /* the answer is read at the end of T (sio_busy_fire) */
        return true;
    }
    return sio_answer(s, n, tx0, deadline);
}

/*
 * plan Y.1: the frame duration in ns, 0 = BUSY clears at the START (plan U).  Needs the stamped link (the Darwin side
 * learns T from the XFER).  A zero +0x14 word is the CP's 100 us fallback (E9865), logged once; otherwise
 * 8 * n * 2 * (div + 1) bit times at 47 MHz with div = +0x14 bits 31:24.
 */
static int64_t sio_duration_ns(A6700SioState *s, uint32_t n)
{
    uint32_t div = s->rate0 >> 24;

    if (!sio_xtime || !sio_bapply) {
        return 0;
    }
    if (!s->rate0) {
        if (!sio_fallback_logged) {
            sio_fallback_logged = true;
            error_printf("a6700-sio ch%u: +0x14 is 0, frame time is the 100 us fallback (E9865) [A]\n", s->ch);
        }
        return SIO_FALLBACK_NS;
    }
    return muldiv64(8ULL * n * 2 * (div + 1), NANOSECONDS_PER_SECOND, SIO_CLK_HZ);
}

static void sio_start(A6700SioState *s)
{
    uint32_t n = ((s->len >> 24) & 0xFF) + 1;
    int64_t deadline, t_ns;

    if (!s->connected || s->failed) {
        if (!s->nopeer_logged) {
            s->nopeer_logged = true;
            error_printf("a6700-sio ch%u: START of %u bytes without a Darwin peer; BUSY stays "
                         "set (fail-closed, no data invented)\n", s->ch, n);
        }
        return;
    }
    deadline = g_get_monotonic_time() + SIO_WAIT_US;
    if (!s->hello_ok && !sio_hello(s, deadline)) {
        return;
    }
    t_ns = sio_duration_ns(s, n);
    if (s->cp && !t_ns) {               /* plan AR: the answer needs the frame time (sio-xfer-time) */
        sio_fail(s, "the CP role needs sio-boundary-apply and sio-xfer-time (the answer comes at the end of T)");
        return;
    }
    if (t_ns >= A6700_SIO_CUT_NS) {     /* plan Y.1.2 not implemented: one frame must fit the epoch's cut */
        sio_fail(s, "sio-frame-past-cut: the frame takes longer than the SIO cut (plan Y.1)");
        return;
    }
    if (!sio_exchange(s, n, t_ns, deadline)) {
        return;
    }
    if (!t_ns) {
        s->ctrl &= ~SIO_CTRL_BUSY;
        s->done = true;
        return;
    }
    s->inflight = true;
    timer_mod(s->busy_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + t_ns + (s->cp ? A6700_SIO_SETTLE_NS : 0));
}

/*
 * plan Y.1: the end of T. BUSY self-clears; the done latch and the IRQ follow (the answer was taken at the START).
 * plan AR (role cp): bit 29 stays set as the latch, and the answer is read now (Darwin has run through the frame).
 */
static void sio_busy_fire(void *opaque)
{
    A6700SioState *s = opaque;

    if (s->cp && !sio_cp_stopped) {
        return;                     /* the stop is still to come: its resume arms the timer again */
    }
    s->inflight = false;
    if (s->cp) {
        if (!sio_answer(s, s->cp_n, s->data[0], g_get_monotonic_time() + SIO_WAIT_US)) {
            return;
        }
    } else {
        s->ctrl &= ~SIO_CTRL_BUSY;
    }
    s->done = true;
    sio_update_irq(s);
}

/* plan AR: a resume with a frame in flight: the CP sees whether its stop was made */
static void sio_vm_change(void *opaque, bool running, RunState state)
{
    A6700SioState *s = opaque;

    if (running) {
        sio_pull(s);            /* plan AV: the lines Darwin sent while the CP was paused, applied at this boundary */
        sio_line_apply(s);
    }
    if (running && s->inflight && sio_cut_fn && !sio_cp_stopped) {
        int64_t at = sio_cp_resume(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), s->cp_end);

        if (at) {
            timer_mod(s->busy_timer, at);
        }
    }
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

void a6700_sio_frame_counts(uint64_t *tx, uint64_t *rx)
{
    *tx = sio_frames_tx;
    *rx = sio_frames_rx;
}

/* Darwin side: an XFER received (sent = false) or an XFER_RESP sent (sent = true). */
void a6700_sio_count_frame(bool sent)
{
    if (sent) {
        sio_frames_tx++;
    } else {
        sio_frames_rx++;
    }
}

/* plan U.1: the machine sets the option before the device is realized (the HELLO version depends on it). */
void a6700_sio_set_boundary_apply(bool on)
{
    sio_bapply = on;
}

/* plan U.1.2: the AP's stop-cut hook (the machine's a6700_timebase_cut); unset means no cut. */
void a6700_sio_set_cut(A6700SioCutFn fn)
{
    sio_cut_fn = fn;
}

/* plan Y.1: the machine sets sio-xfer-time before the device is realized (the XFER carries T only when on). */
void a6700_sio_set_xfer_time(bool on)
{
    sio_xtime = on;
}

/* plan U.1: XFER held for its stamp (in) or answered / applied (out); counted only with sio-boundary-apply. */
void a6700_sio_count_queue(bool in)
{
    if (!sio_bapply) {
        return;
    }
    if (in) {
        sio_queue_in++;
    } else {
        sio_queue_out++;
    }
}

/* plan U.1: the boundary JSON counters (queued = in - out, applied = out); false when the option is off. */
bool a6700_sio_queue_counts(uint64_t *queued, uint64_t *applied)
{
    *queued = sio_queue_in - sio_queue_out;
    *applied = sio_queue_out;
    return sio_bapply;
}

/* plan Y follow-up: the Darwin side's due counter (set by its machine; unset means nothing is held). */
static A6700SioDueFn sio_due_fn;

void a6700_sio_set_due(A6700SioDueFn fn)
{
    sio_due_fn = fn;
}

uint64_t a6700_sio_queue_due(void)
{
    return sio_due_fn ? sio_due_fn() : 0;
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

        if (s->inflight) {
            /* plan Y.1: Darwin already holds the whole frame, so no write may end or repeat it (fail-closed) */
            sio_fail(s, (v & SIO_CTRL_BUSY) ? "sio-abort-mid-frame: START while busy"
                                            : "sio-abort-mid-frame: bit 29 cleared during the transfer");
            break;
        }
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
    s->inflight = false;
    if (s->busy_timer) {
        timer_del(s->busy_timer);
    }
    sio_update_irq(s);
}

static void sio_realize(DeviceState *dev, Error **errp)
{
    A6700SioState *s = A6700_SIO(dev);

    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "a6700-sio: needs a chardev (darwin-link)");
        return;
    }
    if (!object_dynamic_cast(OBJECT(qemu_chr_fe_get_driver(&s->chr)), TYPE_CHARDEV_SOCKET)) {
        error_setg(errp, "a6700-sio: darwin-link needs a socket chardev (poll on its fd, J.2)");
        return;
    }
    /* no read handler: the XFER_RESP is read synchronously in sio_start() (sio_read_exact) */
    qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, sio_event, NULL, s, NULL, true);
    s->busy_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sio_busy_fire, s);   /* plan Y.1: BUSY for T */
    if (s->role && strcmp(s->role, "ap") && strcmp(s->role, "cp")) {
        error_setg(errp, "a6700-sio: role must be ap or cp");
        return;
    }
    s->cp = s->role && !strcmp(s->role, "cp");
    if (s->cp) {
        qemu_add_vm_change_state_handler(sio_vm_change, s);
    }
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
    DEFINE_PROP_STRING("role", A6700SioState, role),   /* plan AR: "ap" (default) or "cp" */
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
