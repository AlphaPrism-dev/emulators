/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 SPI0: ARM PL022 at 0xF1017000 with master AND slave (peripheral) mode, and the
 * AP <-> CP SPI0 link chardev (stream SPI, 2026-12-13; record draft record_spi.md, E6700003).
 *
 * Opt-in only: the AP machine creates it with spi0-link=<chardev> (role master), the CP machine
 * with cp-spi0=slave (role slave, cp-loader-exec only; cp-spi0-link=<chardev> attaches the link).
 * With the options off nothing here exists.  Labels: [O] observed, [I] inference, [A] assumption,
 * [W] upstream A7IV lead (DavidBuchanan314/ILCE-7M4-RE 38edb6da), [U] unknown.
 *
 * Why a new device: QEMU's pl022 has no peripheral mode (hw/ssi/pl022.c: "SPI peripheral mode
 * not implemented"; it keeps master semantics, every TX word "transfers" at once and the RX FIFO
 * fills with 0).  The a6700 loader_nor drives SPI0 as a slave (CR1 = MS | SSE, CR0 0x01CF:
 * 16-bit, SPO = SPH = 1) [O spi_slave_init 0xFE05A7A8], and so does the Cetus ROM monitor [W].
 *
 * Registers (ARM PL022 TRM layout, 16-bit data): CR0 +0x00, CR1 +0x04 (LBM 0, SSE 1, MS 2, SOD 3),
 * DR +0x08, SR +0x0C (TFE 0, TNF 1, RNE 2, RFF 3, BSY 4), CPSR +0x10, IMSC +0x14, RIS +0x18,
 * MIS +0x1C, ICR +0x20 (write 1 clears ROR/RT), DMACR +0x24, PeriphID/PCellID +0xFE0..+0xFFC
 * (0x22 0x10 0x04 0x00 / 0x0D 0xF0 0x05 0xB1, the values QEMU's pl022 reports).  FIFOs are
 * 8 deep.  RIS: ROR bit 0 and RT bit 1 are latched, RX bit 2 = RX level >= 4, TX bit 3 = TX
 * level <= 4; the interrupt line is MIS != 0.  Clock rate, frame format bits, loopback (LBM) and
 * DMA are stored but not modelled (a non-zero DMACR or LBM is logged).
 *
 * Wire model.  A transfer is a list of 16-bit words clocked with chip select held.  The link
 * carries it as one XFER frame (master -> slave) and one XFER_RESP frame (slave -> master) with
 * exactly the same number of words; nothing is answered without the peer:
 *   master (role 1): DR writes queue in the TX FIFO; a bottom half sends every queued word as one
 *     XFER once SSE is set with MS clear.  The words leave the TX FIFO when sent (TFE may read 1),
 *     BSY stays set until XFER_RESP returns them, and the returned words enter the RX FIFO (a
 *     full RX FIFO drops the word and latches ROR).  One XFER is in flight at a time.  Without a
 *     connected, greeted peer the words stay queued and BSY stays set (logged once): no word is
 *     invented.
 *   slave (role 2): DR writes queue in the TX FIFO.  For each XFER word the slave shifts out the
 *     next TX FIFO word and receives the master's word into the RX FIFO (full -> dropped, ROR).
 *     [A] An empty TX FIFO (underrun) shifts out the last word shifted out again ([W] upstream
 *     cetus.c: "the target repeats its last word until it has another ready"; reset value 0xFFFF).
 *     [A] With SSE or MS clear the slave is not on the bus: each word is answered 0xFFFF (an
 *     undriven MISO read high) and nothing is received; logged.  [A] BSY = TX FIFO not empty (the
 *     loader's BSY waits after queueing a filler word are "until the master clocked it", [O]
 *     spi_read flag 1, 0xFE05A300..0xFE05A374).  [A] RT is latched when a transfer leaves the RX
 *     FIFO non-empty.
 * Side band on the same link (AP master -> CP slave unless noted):
 *   LINE line 0 = REQ (AP output, CP input), line 1 = ACK (CP output, AP input), level 0/1
 *     [O loader_nor spi_handshake_gpio_slave_init 0xFE05A128; W A7IV AP 0xFE060E4C].  The device's
 *     named GPIO input "line-in" is the local pin's driven level (a6700-gpio "drive" output) and is
 *     sent on change; "line-out" drives the local GPIO input with the peer's level.  [A] Before a
 *     peer drives the line, and after it disconnects, line-out is 1 (undriven, read high; both
 *     lines are active low, so this is "deasserted").
 *   SCU {offset, value}: the AP SCU CP_RESET (+0xF1C) / CP_BOOTMODE (+0xF20) writes [O a6700
 *     updater ud_spicom_boot.elf, E6700007; W upstream cetus_monitor_boot]; the CP machine applies
 *     them through its handler.
 * [O] The a6700 AP user (updater spicom.elf, E6700007) opens /dev/spidev0.0 at 4 MHz, 16-bit words,
 * SPI mode 3, and uses write(16) = one 8-word burst and read(2) = one word: both map to one XFER.
 *   SYNC / SYNC_RESP: host flow control only (the a6700_spi0_link harness).  The slave answers
 *     once its RX FIFO level is <= the requested level, i.e. once the guest drained what the master
 *     sent.  A real master cannot see this; it stands in for the master's settle delays, whose
 *     guest-time equivalent the host cannot know.  The QEMU master never sends it.
 * HELLO {version 1, role} is exchanged first; any other frame before it, a frame of the wrong
 * direction, a bad length or an unknown type fails the link (ERROR frame, log line, no further
 * frame is applied).  Outbound frames use qemu_chr_fe_write_all (blocking; the frames are at most
 * 1 KiB and the peers drain them at once).  Snapshots are blocked while a link is attached.
 * spi0-boundary-apply (plan P.1, default on with the timebase): the link is paused-time.  Frames carry
 * a sender stamp (HELLO version 2), nothing is sent during an epoch (the stop and spi0-apply flush),
 * and received frames are taken by spi0-apply at the boundary (see the boundary apply section).
 */
#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "migration/vmstate.h"
#include "migration/blocker.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "system/runstate.h"
#include "qom/object.h"
#include "exec/memory.h"
#include "a6700-spi0.h"

OBJECT_DECLARE_SIMPLE_TYPE(A6700Spi0State, A6700_SPI0)

#define SPI0_FIFO          8
#define SPI0_MAX_PAYLOAD   1024
#define SPI0_MAX_WORDS     (SPI0_MAX_PAYLOAD / 2)
#define SPI0_HDR           4

#define SPI0_CR1_LBM  BIT(0)
#define SPI0_CR1_SSE  BIT(1)
#define SPI0_CR1_MS   BIT(2)

#define SPI0_SR_TFE   BIT(0)
#define SPI0_SR_TNF   BIT(1)
#define SPI0_SR_RNE   BIT(2)
#define SPI0_SR_RFF   BIT(3)
#define SPI0_SR_BSY   BIT(4)

#define SPI0_INT_ROR  BIT(0)
#define SPI0_INT_RT   BIT(1)
#define SPI0_INT_RX   BIT(2)
#define SPI0_INT_TX   BIT(3)

#define SPI0_LOG_MAX  32

/*
 * Drift-guard counters (a6700-spi0.h, tools/research/a6700.py lockstep): the frames that crossed the
 * link in this process.  Every frame type counts except the host-only HELLO, SYNC and SYNC_RESP.
 * File-scope and not migrated (no vmstate field, no property): the snapshot layout is unchanged.
 */
static uint64_t spi0_frames_tx, spi0_frames_rx;

static bool spi0_host_only(uint8_t type)
{
    return type == A6700_SPI0_LINK_HELLO || type == A6700_SPI0_LINK_SYNC ||
           type == A6700_SPI0_LINK_SYNC_RESP;
}

/*
 * spi0-boundary-apply (plan P.1; file scope like the counters, one SPI0 endpoint per process, no
 * struct field, no vmstate).  Nothing is sent during an epoch: frames leave only at the stop (the
 * change-state handler) and at the end of spi0-apply.  Arrived frames wait in spi0_inq and are taken
 * in arrival order by spi0-apply at the boundary B (spi0_boundary, noted by the timebase).  Data
 * frames: due = max(B, last_due).  Level frames (LINE, SCU): due = max(B, last_due, last_lvl_due + g)
 * with g = stamp - last_lvl_stamp when g <= G_LINK, so consecutive level frames keep their spacing.
 * A frame with due <= B is applied at once; a later one waits on spi0_schq (QEMU_CLOCK_VIRTUAL).
 */
#define SPI0_STAMP        8
#define SPI0_QUEUE_MAX    256
#define SPI0_LINK_GAP_NS  10000000      /* G_LINK = 10 ms [A] */

typedef struct Spi0Frame {
    uint8_t type;
    bool level;
    uint32_t off;                       /* payload start (past the sender stamp) */
    uint32_t len;                       /* payload length (stamp included until taken) */
    int64_t stamp;                      /* sender stamp: level frames carry the guest ns at the write */
    int64_t due;
    uint8_t body[];
} Spi0Frame;

static bool spi0_bapply;
static int64_t spi0_boundary;
static uint32_t spi0_pending;
static GQueue spi0_inq = G_QUEUE_INIT;
static GQueue spi0_schq = G_QUEUE_INIT;
static GQueue spi0_outq = G_QUEUE_INIT;
static int64_t spi0_last_due, spi0_lvl_stamp, spi0_lvl_due;
static bool spi0_lvl_seen;
static QEMUTimer *spi0_timer;

static uint8_t spi0_version(void)
{
    return spi0_bapply ? A6700_SPI0_LINK_VERSION_STAMPED : A6700_SPI0_LINK_VERSION;
}

static bool spi0_level_frame(uint8_t type)
{
    return type == A6700_SPI0_LINK_LINE || type == A6700_SPI0_LINK_SCU;
}

static bool spi0_stamped(uint8_t type)
{
    return type != A6700_SPI0_LINK_HELLO && type != A6700_SPI0_LINK_ERROR;
}

static Spi0Frame *spi0_frame_new(uint8_t type, const uint8_t *p, uint32_t len)
{
    Spi0Frame *f = g_malloc(sizeof(*f) + len);

    f->type = type;
    f->level = spi0_level_frame(type);
    f->off = 0;
    f->len = len;
    f->stamp = 0;
    f->due = 0;
    if (len) {
        memcpy(f->body, p, len);
    }
    return f;
}

struct A6700Spi0State {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    qemu_irq line_out;
    CharBackend chr;
    uint32_t role;

    /* PL022 registers and FIFOs (migrated) */
    uint32_t cr0, cr1, cpsr, imsc, ris, dmacr;
    uint16_t tx[SPI0_FIFO];
    uint32_t tx_head, tx_len;
    uint16_t rx[SPI0_FIFO];
    uint32_t rx_head, rx_len;
    uint32_t last_tx;
    uint32_t inflight;

    /* link endpoint (not migrated: snapshots are blocked while a chardev is attached) */
    bool connected, hello_sent, hello_rx, failed;
    uint8_t rxbuf[SPI0_HDR + SPI0_MAX_PAYLOAD];
    uint32_t rxbuf_len;
    int remote_level;
    int local_level;
    int sync_max;              /* -1: no SYNC pending */
    uint32_t discard;          /* words of an XFER sent before a reset, dropped on return */
    uint32_t overruns, xfers, words, logged, cfg_logged;
    bool nopeer_logged, disabled_logged, dma_logged, lbm_logged, wrong_mode_logged;
    QEMUBH *flush_bh;
    A6700Spi0ScuFn scu_fn;
    void *scu_opaque;
    Error *blocker;
};

static const uint8_t spi0_id[8] = { 0x22, 0x10, 0x04, 0x00, 0x0d, 0xf0, 0x05, 0xb1 };

static const char *spi0_side(A6700Spi0State *s)
{
    return s->role == A6700_SPI0_ROLE_MASTER ? "AP master" : "CP slave";
}

static bool spi0_greeted(A6700Spi0State *s)
{
    return s->connected && s->hello_rx && !s->failed;
}

static bool spi0_slave_on_bus(A6700Spi0State *s)
{
    return (s->cr1 & (SPI0_CR1_SSE | SPI0_CR1_MS)) == (SPI0_CR1_SSE | SPI0_CR1_MS);
}

static bool spi0_master_on(A6700Spi0State *s)
{
    return (s->cr1 & (SPI0_CR1_SSE | SPI0_CR1_MS)) == SPI0_CR1_SSE;
}

static void spi0_update_irq(A6700Spi0State *s)
{
    uint32_t ris = s->ris & (SPI0_INT_ROR | SPI0_INT_RT);

    if (s->rx_len >= SPI0_FIFO / 2) {
        ris |= SPI0_INT_RX;
    }
    if (s->tx_len <= SPI0_FIFO / 2) {
        ris |= SPI0_INT_TX;
    }
    s->ris = ris;
    qemu_set_irq(s->irq, (s->ris & s->imsc) != 0);
}

static void spi0_rx_push(A6700Spi0State *s, uint16_t w)
{
    if (s->rx_len == SPI0_FIFO) {
        s->ris |= SPI0_INT_ROR;
        s->overruns++;
        if (s->overruns <= SPI0_LOG_MAX) {
            error_printf("a6700-spi0 (%s): RX FIFO overrun, word 0x%04x dropped (#%u)\n",
                         spi0_side(s), w, s->overruns);
        }
        return;
    }
    s->rx[(s->rx_head + s->rx_len) % SPI0_FIFO] = w;
    s->rx_len++;
}

static uint16_t spi0_tx_pop(A6700Spi0State *s)
{
    uint16_t w = s->tx[s->tx_head];

    s->tx_head = (s->tx_head + 1) % SPI0_FIFO;
    s->tx_len--;
    return w;
}

/* ------------------------------------------------------------------ link output */

static void spi0_fail(A6700Spi0State *s, const char *why);
static void spi0_handle(A6700Spi0State *s, uint8_t type, const uint8_t *p, uint32_t len);
static void spi0_drain(A6700Spi0State *s, int64_t limit);

/* Writes one frame; a stamped frame (spi0-boundary-apply) carries the sender stamp first. */
static void spi0_write(A6700Spi0State *s, uint8_t type, int64_t stamp, const uint8_t *body,
                       uint32_t len)
{
    uint8_t frame[SPI0_HDR + SPI0_MAX_PAYLOAD];
    uint32_t n = 0;

    if (spi0_bapply && spi0_stamped(type)) {
        stq_le_p(frame + SPI0_HDR, stamp);
        n = SPI0_STAMP;
    }
    if (n + len > SPI0_MAX_PAYLOAD) {
        return;
    }
    frame[0] = A6700_SPI0_LINK_MAGIC;
    frame[1] = type;
    stw_le_p(frame + 2, n + len);
    if (len) {
        memcpy(frame + SPI0_HDR + n, body, len);
    }
    if (qemu_chr_fe_write_all(&s->chr, frame, SPI0_HDR + n + len) != (int)(SPI0_HDR + n + len)) {
        error_printf("a6700-spi0 (%s): link write failed (type 0x%02x)\n", spi0_side(s), type);
    } else if (!spi0_host_only(type)) {
        spi0_frames_tx++;
    }
}

static void spi0_send(A6700Spi0State *s, uint8_t type, const uint8_t *body, uint32_t len)
{
    if (!s->connected || s->failed || len > SPI0_MAX_PAYLOAD) {
        return;
    }
    if (spi0_bapply && type != A6700_SPI0_LINK_ERROR) {
        /* plan P.1: no send during an epoch; the stop or spi0-apply flush writes it */
        Spi0Frame *f = spi0_frame_new(type, body, len);

        f->stamp = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        g_queue_push_tail(&spi0_outq, f);
        return;
    }
    spi0_write(s, type, 0, body, len);
}

/* The master's bottom half is the send path only with spi0-boundary-apply off. */
static void spi0_kick(A6700Spi0State *s)
{
    if (!spi0_bapply) {
        qemu_bh_schedule(s->flush_bh);
    }
}

static void spi0_send_hello(A6700Spi0State *s)
{
    uint8_t b[4] = { spi0_version(), (uint8_t)s->role, 0, 0 };

    spi0_send(s, A6700_SPI0_LINK_HELLO, b, sizeof(b));
    s->hello_sent = true;
}

static void spi0_send_line(A6700Spi0State *s)
{
    uint8_t b[2] = { s->role == A6700_SPI0_ROLE_MASTER ? 0 : 1, (uint8_t)!!s->local_level };

    if (spi0_greeted(s)) {
        spi0_send(s, A6700_SPI0_LINK_LINE, b, sizeof(b));
    }
}

static void spi0_fail(A6700Spi0State *s, const char *why)
{
    if (s->failed) {
        return;
    }
    error_printf("a6700-spi0 (%s): LINK-REFUSE %s; no further frame is applied\n",
                 spi0_side(s), why);
    spi0_send(s, A6700_SPI0_LINK_ERROR, (const uint8_t *)why, strlen(why));
    s->failed = true;
}

static void spi0_sync_check(A6700Spi0State *s)
{
    uint8_t b[8];

    if (s->sync_max < 0 || (int)s->rx_len > s->sync_max) {
        return;
    }
    s->sync_max = -1;
    b[0] = s->rx_len;
    b[1] = s->tx_len;
    b[2] = s->cr1;
    b[3] = 0;
    stl_le_p(b + 4, s->overruns);
    spi0_send(s, A6700_SPI0_LINK_SYNC_RESP, b, sizeof(b));
}

/* ------------------------------------------------------------------ master path */

static void spi0_master_flush(void *opaque)
{
    A6700Spi0State *s = opaque;
    uint8_t body[SPI0_FIFO * 2];
    uint32_t n = 0;

    if (s->role != A6700_SPI0_ROLE_MASTER || !s->tx_len || s->inflight) {
        return;
    }
    if (!spi0_master_on(s)) {
        if ((s->cr1 & SPI0_CR1_SSE) && !s->wrong_mode_logged) {
            s->wrong_mode_logged = true;
            error_printf("a6700-spi0 (AP master): CR1 0x%x selects slave mode on the master side "
                         "of the link; words stay queued\n", s->cr1);
        }
        return;
    }
    if (!spi0_greeted(s)) {
        if (!s->nopeer_logged) {
            s->nopeer_logged = true;
            error_printf("a6700-spi0 (AP master): %u word(s) queued but no SPI0 peer is "
                         "connected; they stay in the TX FIFO and BSY stays set\n", s->tx_len);
        }
        return;
    }
    while (s->tx_len) {
        stw_le_p(body + 2 * n, spi0_tx_pop(s));
        n++;
    }
    s->inflight = n;
    s->xfers++;
    s->words += n;
    spi0_send(s, A6700_SPI0_LINK_XFER, body, 2 * n);
    spi0_update_irq(s);
}

static void spi0_master_resp(A6700Spi0State *s, const uint8_t *p, uint32_t n)
{
    if (s->discard && n == s->discard) {
        s->discard = 0;       /* answer to an XFER sent before a device reset */
        return;
    }
    if (n != s->inflight) {
        spi0_fail(s, "XFER_RESP word count differs from the XFER in flight");
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        spi0_rx_push(s, lduw_le_p(p + 2 * i));
    }
    s->inflight = 0;
    if (s->rx_len) {
        s->ris |= SPI0_INT_RT;   /* [A] transfer ended with data waiting */
    }
    spi0_update_irq(s);
    if (s->tx_len) {
        spi0_kick(s);
    }
}

/* ------------------------------------------------------------------ slave path */

static void spi0_slave_xfer(A6700Spi0State *s, const uint8_t *p, uint32_t n)
{
    uint8_t out[SPI0_MAX_PAYLOAD];
    bool on = spi0_slave_on_bus(s);

    if (!on && !s->disabled_logged) {
        s->disabled_logged = true;
        error_printf("a6700-spi0 (CP slave): master clocked %u word(s) while CR1 = 0x%x (slave "
                     "not enabled): answered 0xFFFF [A undriven MISO], nothing received\n",
                     n, s->cr1);
    }
    for (uint32_t i = 0; i < n; i++) {
        uint16_t w = 0xFFFF;

        if (on) {
            if (s->tx_len) {
                s->last_tx = spi0_tx_pop(s);
            }
            w = s->last_tx;
            spi0_rx_push(s, lduw_le_p(p + 2 * i));
        }
        stw_le_p(out + 2 * i, w);
    }
    s->xfers++;
    s->words += n;
    if (s->logged < SPI0_LOG_MAX) {
        s->logged++;
        error_printf("a6700-spi0 (CP slave): XFER #%u %u word(s), first in 0x%04x out 0x%04x, "
                     "rx %u tx %u\n", s->xfers, n, lduw_le_p(p), lduw_le_p(out), s->rx_len,
                     s->tx_len);
    }
    if (on && s->rx_len) {
        s->ris |= SPI0_INT_RT;   /* [A] */
    }
    spi0_update_irq(s);
    spi0_send(s, A6700_SPI0_LINK_XFER_RESP, out, 2 * n);
    spi0_sync_check(s);
}

/* ------------------------------------------------------------------ boundary apply (plan P.1) */

static void spi0_enqueue(A6700Spi0State *s, uint8_t type, const uint8_t *p, uint32_t len)
{
    if (g_queue_get_length(&spi0_inq) >= SPI0_QUEUE_MAX) {
        error_printf("a6700-spi0 (%s): receive queue full (%u frames) with spi0-boundary-apply\n",
                     spi0_side(s), SPI0_QUEUE_MAX);
        spi0_fail(s, "receive queue overflow");
        return;
    }
    g_queue_push_tail(&spi0_inq, spi0_frame_new(type, p, len));
}

static void spi0_sched_fire(void *opaque)
{
    A6700Spi0State *s = opaque;

    spi0_drain(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void spi0_arm(A6700Spi0State *s)
{
    Spi0Frame *head = g_queue_peek_head(&spi0_schq);

    if (!head) {
        if (spi0_timer) {
            timer_del(spi0_timer);
        }
        return;
    }
    if (!spi0_timer) {
        spi0_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, spi0_sched_fire, s);
    }
    timer_mod(spi0_timer, head->due);
}

/*
 * Applies the scheduled frames due by limit, in order.  A slave XFER applied here queues its reply
 * (no send from the timer); it leaves at the next stop flush.
 */
static void spi0_drain(A6700Spi0State *s, int64_t limit)
{
    Spi0Frame *f;

    while ((f = g_queue_peek_head(&spi0_schq)) && f->due <= limit) {
        g_queue_pop_head(&spi0_schq);
        if (f->level) {
            spi0_pending--;
        }
        if (!s->failed) {
            spi0_handle(s, f->type, f->body + f->off, f->len);
        }
        g_free(f);
    }
    spi0_arm(s);
}

/* Takes one arrived frame at boundary b: applies it when due, otherwise schedules it. */
static void spi0_take(A6700Spi0State *s, Spi0Frame *f, int64_t b)
{
    int64_t due;

    if (!spi0_host_only(f->type)) {
        spi0_frames_rx++;
    }
    if (s->failed) {
        g_free(f);
        return;
    }
    if (spi0_stamped(f->type)) {
        if (f->len < SPI0_STAMP) {
            spi0_fail(s, "frame without a sender stamp (peer without spi0-boundary-apply)");
            g_free(f);
            return;
        }
        f->stamp = (int64_t)ldq_le_p(f->body);
        f->off = SPI0_STAMP;
        f->len -= SPI0_STAMP;
        if (f->stamp < 0 || (!f->level && f->stamp > b) ||
            (f->level && spi0_lvl_seen && f->stamp < spi0_lvl_stamp)) {
            spi0_fail(s, "sender stamp out of order or after the boundary");
            g_free(f);
            return;
        }
    }
    due = b > spi0_last_due ? b : spi0_last_due;
    if (f->level && spi0_lvl_seen && f->stamp - spi0_lvl_stamp <= SPI0_LINK_GAP_NS &&
        spi0_lvl_due + (f->stamp - spi0_lvl_stamp) > due) {
        due = spi0_lvl_due + (f->stamp - spi0_lvl_stamp);
    }
    f->due = due;
    spi0_last_due = due;
    if (f->level) {
        spi0_lvl_seen = true;
        spi0_lvl_stamp = f->stamp;
        spi0_lvl_due = due;
    }
    if (due <= b && g_queue_is_empty(&spi0_schq)) {
        spi0_handle(s, f->type, f->body + f->off, f->len);
        g_free(f);
        return;
    }
    if (f->level) {
        spi0_pending++;
    }
    g_queue_push_tail(&spi0_schq, f);
    spi0_arm(s);
}

/* Sends what the queue holds: stamped at the write for level frames, at the boundary otherwise. */
static void spi0_out_flush(A6700Spi0State *s)
{
    Spi0Frame *f;

    while ((f = g_queue_pop_head(&spi0_outq))) {
        if (s->connected) {
            spi0_write(s, f->type, f->level ? f->stamp : spi0_boundary, f->body, f->len);
        }
        g_free(f);
    }
}

/* The stop flush and the end of spi0-apply: the master's TX FIFO as one XFER, then the queue. */
static void spi0_flush(A6700Spi0State *s)
{
    if (s->role == A6700_SPI0_ROLE_MASTER) {
        spi0_master_flush(s);
    }
    spi0_out_flush(s);
}

static void spi0_vm_change(void *opaque, bool running, RunState state)
{
    if (!running && spi0_bapply) {
        spi0_flush(opaque);
    }
}

/* A new or closed link starts with empty queues and no level history. */
static void spi0_link_reset(void)
{
    Spi0Frame *f;

    while ((f = g_queue_pop_head(&spi0_inq))) {
        g_free(f);
    }
    while ((f = g_queue_pop_head(&spi0_schq))) {
        g_free(f);
    }
    while ((f = g_queue_pop_head(&spi0_outq))) {
        g_free(f);
    }
    spi0_pending = 0;
    spi0_last_due = 0;
    spi0_lvl_seen = false;
    if (spi0_timer) {
        timer_del(spi0_timer);
    }
}

/* ------------------------------------------------------------------ link input */

static void spi0_frame(A6700Spi0State *s, uint8_t type, const uint8_t *p, uint32_t len)
{
    if (spi0_bapply) {
        spi0_enqueue(s, type, p, len);
        return;
    }
    if (!spi0_host_only(type)) {
        spi0_frames_rx++;
    }
    spi0_handle(s, type, p, len);
}

/* Applies one received frame (on arrival, or taken by spi0-apply with spi0-boundary-apply). */
static void spi0_handle(A6700Spi0State *s, uint8_t type, const uint8_t *p, uint32_t len)
{
    bool master = s->role == A6700_SPI0_ROLE_MASTER;

    if (type == A6700_SPI0_LINK_ERROR) {
        error_printf("a6700-spi0 (%s): peer ERROR: %.*s; link closed\n", spi0_side(s),
                     (int)len, (const char *)p);
        s->failed = true;
        return;
    }
    if (type == A6700_SPI0_LINK_HELLO) {
        uint8_t want = master ? A6700_SPI0_ROLE_SLAVE : A6700_SPI0_ROLE_MASTER;

        if (len != 4 || p[0] != spi0_version() || p[1] != want || s->hello_rx) {
            spi0_fail(s, "HELLO version/role/length or a second HELLO");
            return;
        }
        s->hello_rx = true;
        if (!s->hello_sent) {
            spi0_send_hello(s);
        }
        error_printf("a6700-spi0 (%s): link open (peer role %u)\n", spi0_side(s), p[1]);
        spi0_send_line(s);
        if (master) {
            spi0_kick(s);
        }
        return;
    }
    if (!s->hello_rx) {
        spi0_fail(s, "frame before HELLO");
        return;
    }
    switch (type) {
    case A6700_SPI0_LINK_XFER:
        if (master || !len || (len & 1)) {
            spi0_fail(s, "XFER direction or length");
            return;
        }
        spi0_slave_xfer(s, p, len / 2);
        return;
    case A6700_SPI0_LINK_XFER_RESP:
        if (!master || (len & 1)) {
            spi0_fail(s, "XFER_RESP direction or length");
            return;
        }
        spi0_master_resp(s, p, len / 2);
        return;
    case A6700_SPI0_LINK_LINE:
        if (len != 2 || p[0] != (master ? 1 : 0) || p[1] > 1) {
            spi0_fail(s, "LINE id/direction/level");
            return;
        }
        s->remote_level = p[1];
        qemu_set_irq(s->line_out, s->remote_level);
        if (s->logged < SPI0_LOG_MAX) {
            s->logged++;
            error_printf("a6700-spi0 (%s): peer %s -> %u\n", spi0_side(s),
                         master ? "ACK" : "REQ", p[1]);
        }
        return;
    case A6700_SPI0_LINK_SCU:
        if (master || len != 8) {
            spi0_fail(s, "SCU direction or length");
            return;
        }
        if (!s->scu_fn) {
            error_printf("a6700-spi0 (CP slave): SCU +0x%x <- 0x%x arrived; no handler on this "
                         "machine, ignored\n", ldl_le_p(p), ldl_le_p(p + 4));
            return;
        }
        s->scu_fn(s->scu_opaque, ldl_le_p(p), ldl_le_p(p + 4));
        return;
    case A6700_SPI0_LINK_SYNC:
        if (master || len != 4) {
            spi0_fail(s, "SYNC direction or length");
            return;
        }
        s->sync_max = p[0];
        spi0_sync_check(s);
        return;
    default:
        spi0_fail(s, "unknown frame type");
        return;
    }
}

static int spi0_can_read(void *opaque)
{
    A6700Spi0State *s = opaque;

    return s->failed ? 0 : (int)(sizeof(s->rxbuf) - s->rxbuf_len);
}

static void spi0_read(void *opaque, const uint8_t *buf, int size)
{
    A6700Spi0State *s = opaque;
    uint32_t off = 0;

    if (s->failed || size <= 0 || (uint32_t)size > sizeof(s->rxbuf) - s->rxbuf_len) {
        return;
    }
    memcpy(s->rxbuf + s->rxbuf_len, buf, size);
    s->rxbuf_len += size;
    while (!s->failed && s->rxbuf_len - off >= SPI0_HDR) {
        const uint8_t *h = s->rxbuf + off;
        uint32_t len = lduw_le_p(h + 2);

        if (h[0] != A6700_SPI0_LINK_MAGIC || len > SPI0_MAX_PAYLOAD) {
            spi0_fail(s, "bad frame magic or length");
            break;
        }
        if (s->rxbuf_len - off < SPI0_HDR + len) {
            break;
        }
        spi0_frame(s, h[1], h + SPI0_HDR, len);
        off += SPI0_HDR + len;
    }
    memmove(s->rxbuf, s->rxbuf + off, s->rxbuf_len - off);
    s->rxbuf_len -= off;
}

static void spi0_event(void *opaque, QEMUChrEvent event)
{
    A6700Spi0State *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        s->connected = true;
        s->hello_sent = s->hello_rx = s->failed = false;
        s->rxbuf_len = 0;
        s->sync_max = -1;
        spi0_link_reset();
        error_printf("a6700-spi0 (%s): chardev connected\n", spi0_side(s));
        if (s->role == A6700_SPI0_ROLE_MASTER) {
            spi0_send_hello(s);
        }
    } else if (event == CHR_EVENT_CLOSED) {
        s->connected = false;
        s->hello_rx = false;
        spi0_link_reset();
        error_printf("a6700-spi0 (%s): chardev closed%s; peer line reads 1 again [A]\n",
                     spi0_side(s), s->inflight ? " with an XFER in flight (BSY stays set)" : "");
        s->remote_level = 1;
        qemu_set_irq(s->line_out, 1);
    }
}

/* ------------------------------------------------------------------ registers */

static uint64_t spi0_reg_read(void *opaque, hwaddr off, unsigned size)
{
    A6700Spi0State *s = opaque;
    uint32_t v = 0;

    switch (off) {
    case 0x00: v = s->cr0; break;
    case 0x04: v = s->cr1; break;
    case 0x08:
        if (s->rx_len) {
            v = s->rx[s->rx_head];
            s->rx_head = (s->rx_head + 1) % SPI0_FIFO;
            s->rx_len--;
            spi0_update_irq(s);
            spi0_sync_check(s);
        }
        break;
    case 0x0C:
        v = (s->tx_len == 0 ? SPI0_SR_TFE : 0) | (s->tx_len < SPI0_FIFO ? SPI0_SR_TNF : 0) |
            (s->rx_len ? SPI0_SR_RNE : 0) | (s->rx_len == SPI0_FIFO ? SPI0_SR_RFF : 0);
        if (s->tx_len || (s->role == A6700_SPI0_ROLE_MASTER && s->inflight)) {
            v |= SPI0_SR_BSY;
        }
        break;
    case 0x10: v = s->cpsr; break;
    case 0x14: v = s->imsc; break;
    case 0x18: v = s->ris; break;
    case 0x1C: v = s->ris & s->imsc; break;
    case 0x24: v = s->dmacr; break;
    default:
        if (off >= 0xFE0 && off < 0x1000) {
            v = spi0_id[(off - 0xFE0) >> 2];
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "a6700-spi0: read of unknown offset 0x%x\n",
                          (unsigned)off);
        }
        break;
    }
    return v;
}

static void spi0_reg_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700Spi0State *s = opaque;
    uint32_t v = (uint32_t)val & 0xFFFF;

    if ((off == 0x00 || off == 0x04 || off == 0x10 || off == 0x14 || off == 0x24) &&
        s->cfg_logged < SPI0_LOG_MAX) {
        s->cfg_logged++;    /* configuration writes are rare: log the first ones (receipts) */
        error_printf("a6700-spi0 (%s): config +0x%02x <- 0x%04x\n", spi0_side(s), (unsigned)off, v);
    }
    switch (off) {
    case 0x00:
        s->cr0 = v;
        break;
    case 0x04:
        s->cr1 = v & 0xF;
        if ((s->cr1 & SPI0_CR1_LBM) && !s->lbm_logged) {
            s->lbm_logged = true;
            error_printf("a6700-spi0 (%s): loopback (CR1.LBM) is not modelled\n", spi0_side(s));
        }
        if (s->role == A6700_SPI0_ROLE_SLAVE && (s->cr1 & SPI0_CR1_SSE) &&
            !(s->cr1 & SPI0_CR1_MS) && !s->wrong_mode_logged) {
            s->wrong_mode_logged = true;
            error_printf("a6700-spi0 (CP slave): CR1 0x%x selects master mode on the slave side "
                         "of the link; TX words stay queued\n", s->cr1);
        }
        spi0_kick(s);
        break;
    case 0x08:
        if (s->tx_len == SPI0_FIFO) {
            qemu_log_mask(LOG_GUEST_ERROR, "a6700-spi0: DR write 0x%x with a full TX FIFO "
                          "dropped\n", v);
            break;
        }
        s->tx[(s->tx_head + s->tx_len) % SPI0_FIFO] = v;
        s->tx_len++;
        if (s->role == A6700_SPI0_ROLE_MASTER) {
            spi0_kick(s);
        }
        break;
    case 0x10:
        s->cpsr = v & 0xFF;
        break;
    case 0x14:
        s->imsc = v & 0xF;
        break;
    case 0x20:
        s->ris &= ~(v & (SPI0_INT_ROR | SPI0_INT_RT));
        break;
    case 0x24:
        s->dmacr = v & 3;
        if (s->dmacr && !s->dma_logged) {
            s->dma_logged = true;
            error_printf("a6700-spi0 (%s): DMACR 0x%x: DMA requests are not modelled\n",
                         spi0_side(s), s->dmacr);
        }
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-spi0: write 0x%x to read-only/unknown offset "
                      "0x%x ignored\n", v, (unsigned)off);
        return;
    }
    spi0_update_irq(s);
}

static const MemoryRegionOps spi0_ops = {
    .read = spi0_reg_read,
    .write = spi0_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ public API */

void a6700_spi0_set_scu_handler(DeviceState *dev, A6700Spi0ScuFn fn, void *opaque)
{
    A6700Spi0State *s = A6700_SPI0(dev);

    s->scu_fn = fn;
    s->scu_opaque = opaque;
}

void a6700_spi0_send_scu(DeviceState *dev, uint32_t offset, uint32_t value)
{
    A6700Spi0State *s = A6700_SPI0(dev);
    uint8_t b[8];

    if (!spi0_greeted(s)) {
        error_printf("a6700-spi0 (AP master): SCU +0x%x <- 0x%x not forwarded: no SPI0 peer "
                     "connected\n", offset, value);
        return;
    }
    stl_le_p(b, offset);
    stl_le_p(b + 4, value);
    spi0_send(s, A6700_SPI0_LINK_SCU, b, sizeof(b));
    error_printf("a6700-spi0 (AP master): SCU +0x%x <- 0x%x forwarded to the CP\n", offset, value);
}

void a6700_spi0_redrive(DeviceState *dev)
{
    A6700Spi0State *s = A6700_SPI0(dev);

    qemu_set_irq(s->line_out, s->remote_level);
}

void a6700_spi0_frame_counts(uint64_t *tx, uint64_t *rx)
{
    *tx = spi0_frames_tx;
    *rx = spi0_frames_rx;
}

void a6700_spi0_set_boundary_apply(bool on)
{
    spi0_bapply = on;
}

void a6700_spi0_note_boundary(int64_t ns)
{
    spi0_boundary = ns;
}

bool a6700_spi0_queue_counts(uint64_t *queued, uint64_t *pending)
{
    if (!spi0_bapply) {
        return false;
    }
    *queued = g_queue_get_length(&spi0_inq);
    *pending = spi0_pending;
    return true;
}

const char *a6700_spi0_apply(DeviceState *dev)
{
    A6700Spi0State *s = A6700_SPI0(dev);
    Spi0Frame *f;

    if (!spi0_bapply) {
        return "spi0-boundary-apply is off on this SPI0 link";
    }
    if (runstate_is_running()) {
        return "refused while the VM runs (apply at a paused boundary)";
    }
    spi0_drain(s, spi0_boundary);
    while ((f = g_queue_pop_head(&spi0_inq))) {
        spi0_take(s, f, spi0_boundary);
    }
    spi0_flush(s);
    return NULL;
}

/* ------------------------------------------------------------------ device */

static void spi0_line_in(void *opaque, int n, int level)
{
    A6700Spi0State *s = opaque;

    if (s->local_level == !!level) {
        return;
    }
    s->local_level = !!level;
    spi0_send_line(s);
}

static void spi0_reset(DeviceState *dev)
{
    A6700Spi0State *s = A6700_SPI0(dev);

    s->cr0 = s->cr1 = s->cpsr = s->imsc = s->ris = s->dmacr = 0;
    s->tx_head = s->tx_len = s->rx_head = s->rx_len = 0;
    s->last_tx = 0xFFFF;
    if (s->inflight) {
        s->discard = s->inflight;
    }
    s->inflight = 0;
    s->sync_max = -1;
    /* the peer keeps driving its line across our reset (created after the GPIO block) */
    qemu_set_irq(s->line_out, s->remote_level);
    spi0_update_irq(s);
}

static void spi0_realize(DeviceState *dev, Error **errp)
{
    A6700Spi0State *s = A6700_SPI0(dev);

    if (s->role != A6700_SPI0_ROLE_MASTER && s->role != A6700_SPI0_ROLE_SLAVE) {
        error_setg(errp, "a6700-spi0: role must be 1 (master) or 2 (slave)");
        return;
    }
    s->remote_level = 1;
    s->local_level = 1;
    s->sync_max = -1;
    s->last_tx = 0xFFFF;
    s->flush_bh = qemu_bh_new(spi0_master_flush, s);
    qemu_add_vm_change_state_handler(spi0_vm_change, s);
    if (qemu_chr_fe_backend_connected(&s->chr)) {
        qemu_chr_fe_set_handlers(&s->chr, spi0_can_read, spi0_read, spi0_event, NULL, s,
                                 NULL, true);
        error_setg(&s->blocker, "a6700-spi0: the SPI0 link endpoint state is not migrated");
        if (migrate_add_blocker(&s->blocker, errp) < 0) {
            return;
        }
    }
}

static void spi0_init(Object *obj)
{
    A6700Spi0State *s = A6700_SPI0(obj);

    memory_region_init_io(&s->iomem, obj, &spi0_ops, s, TYPE_A6700_SPI0, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in_named(DEVICE(obj), spi0_line_in, "line-in", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->line_out, "line-out", 1);
}

/* Reject a snapshot whose FIFO indices would index past tx[]/rx[] (fail-closed load). */
static int spi0_post_load(void *opaque, int version_id)
{
    A6700Spi0State *s = opaque;

    if (s->tx_head >= SPI0_FIFO || s->tx_len > SPI0_FIFO ||
        s->rx_head >= SPI0_FIFO || s->rx_len > SPI0_FIFO) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_a6700_spi0 = {
    .name = "a6700-spi0",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = spi0_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cr0, A6700Spi0State),
        VMSTATE_UINT32(cr1, A6700Spi0State),
        VMSTATE_UINT32(cpsr, A6700Spi0State),
        VMSTATE_UINT32(imsc, A6700Spi0State),
        VMSTATE_UINT32(ris, A6700Spi0State),
        VMSTATE_UINT32(dmacr, A6700Spi0State),
        VMSTATE_UINT16_ARRAY(tx, A6700Spi0State, SPI0_FIFO),
        VMSTATE_UINT32(tx_head, A6700Spi0State),
        VMSTATE_UINT32(tx_len, A6700Spi0State),
        VMSTATE_UINT16_ARRAY(rx, A6700Spi0State, SPI0_FIFO),
        VMSTATE_UINT32(rx_head, A6700Spi0State),
        VMSTATE_UINT32(rx_len, A6700Spi0State),
        VMSTATE_UINT32(last_tx, A6700Spi0State),
        VMSTATE_UINT32(inflight, A6700Spi0State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property spi0_props[] = {
    DEFINE_PROP_CHR("chardev", A6700Spi0State, chr),
    DEFINE_PROP_UINT32("role", A6700Spi0State, role, 0),
};

static void spi0_class_init(ObjectClass *klass, A6700_CLASS_DATA *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 SPI0 (PL022 master/slave + AP<->CP link, opt-in)";
    dc->realize = spi0_realize;
    dc->vmsd = &vmstate_a6700_spi0;
    device_class_set_props(dc, spi0_props);
    device_class_set_legacy_reset(dc, spi0_reset);
}

static const TypeInfo spi0_info = {
    .name          = TYPE_A6700_SPI0,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700Spi0State),
    .instance_init = spi0_init,
    .class_init    = spi0_class_init,
};

static void spi0_register_types(void)
{
    type_register_static(&spi0_info);
}

type_init(spi0_register_types)
