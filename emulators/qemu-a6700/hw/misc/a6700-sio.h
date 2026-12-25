/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 AP SIO channel (0xF1005000 + ch * 0x1000) with the AP <-> Darwin link (darwin-link,
 * E6700011) and the wire format shared with the sony-a6700-darwin machine.  See a6700-sio.c.
 */
#ifndef A6700_SIO_H
#define A6700_SIO_H

#define TYPE_A6700_SIO "a6700-sio"

/*
 * Darwin link wire (little-endian), one socket chardev, AP = client/master, Darwin = server/slave.
 * 4-byte header {u8 magic 'D', u8 type, u16 payload length}, then the payload.
 */
#define DW_LINK_MAGIC      0x44   /* 'D' (the SPI0 link uses 'S': a cross-wired socket fails at once) */
#define DW_LINK_VERSION    1
/*
 * plan U.1 sio-boundary-apply on: HELLO version 2 and stamped XFER frames (a version-1 peer fails the link).
 * plan Y.1: version 3 adds the frame duration T to the stamped XFER (a version-2 peer fails the link).
 * plan AV: version 4 adds the LINE frame (Darwin -> CP, a version-3 peer fails the link).
 * Version 5 adds the LINE frame AP -> Darwin (XPWR_OFF).
 */
#define DW_LINK_VERSION_STAMPED 5
#define DW_LINK_HDR        4
#define DW_LINK_HELLO      0x01   /* {u8 version, u8 role (1 AP master, 2 Darwin slave), u8 0, u8 0} */
#define DW_LINK_XFER       0x10   /* AP -> Darwin: {u32 seq, n bytes clocked with XCS low}, 1 <= n <= 256;
                                     stamped (plan U.1, Y.1): {u32 seq, u64 stamp, u32 T, n bytes}, stamp = AP guest
                                     ns, T = the frame's duration in ns (0: applied at the stamp as one frame) */
#define DW_LINK_XFER_RESP  0x11   /* Darwin -> AP: {u32 seq, the n bytes Darwin shifted out} */
#define DW_LINK_LINE       0x12   /* plan AV, Darwin -> CP: {u8 id, u8 level, u64 stamp}, one per level change of the net (id 1 =
                                     Darwin P09 -> CP port 0x11 pin 0x10), stamp = CP guest ns; the level after the HELLO.
                                     AP -> Darwin, id 2 = XPWR_OFF (AP GPIO 18.6 -> Darwin P5B), stamp = AP guest ns.
                                     The capture handshake: id 3 = Darwin P24 -> CP port 5 pin 5 (stamp as id 1), CP ->
                                     Darwin id 4 = CAP_REQ (CP port 0xB pin 0x1A -> Darwin P29), id 5 = EXP_READY (CP port 0xB pin 0x19 ->
                                     Darwin P28), stamp = CP guest ns */
#define DW_LINK_ERROR      0x7F   /* text; the receiver applies no further frame */
#define DW_LINK_MAX_DATA   256
#define DW_LINK_STAMP      12     /* stamped XFER: u64 stamp and u32 T, after the seq */
#define DW_LINK_MAX_PAYLOAD (4 + DW_LINK_STAMP + DW_LINK_MAX_DATA)
#define DW_LINE_LEN        10
#define DW_LINE_P09        1
#define DW_LINE_XPWR_OFF   2
#define DW_LINE_P24        3
#define DW_LINE_CAP_REQ    4
#define DW_LINE_EXP_READY  5
/* Darwin P1A -> CP port 0x11 pin 0x0F [I]: the exposure hotline.  Darwin raises P1A once it saw EXP_READY (state 0x0E,
 * 0x1D74A) and lowers it at the end of the capture (0x1D418) [O]; the CP's ISR 0x72FA1A reads that pin (pair 0x16EF88C
 * [O real CP RAM]) and runs the CA_BEFORE_EXP callback on a high level, the other one on a low level [O]. */
#define DW_LINE_P1A        6
/*
 * The CP's capture request, a qemu_irq handler on the CP's GPIO 11.26 drive level.  The CP firmware raises the pin for
 * CaifCom CAP_REQ (Backup 0x00F90455/56, 0x72E9B4) [O] and Darwin takes a capture event on a high level of P29 (INT05,
 * armed H level, 0xA5B8) and then drives P24, which the CP reads on 5.5 to stay in that mode (0x731D12, 0x730F22) [O
 * code]; both wires are [I].
 * CaifCom EXP_READY drives CP GPIO 11.25 (pin pair at 0x16EF87C, real RAM) [O]; Darwin's capture list waits for P28 high
 * in state 0x0D (0x1D6FA) [O]; that the two are one net is [I].
 * n is the line id (DW_LINE_CAP_REQ or DW_LINE_EXP_READY).
 */
void a6700_sio_cp_line(void *opaque, int n, int level);
/*
 * The AP's power-off line, a qemu_irq handler on the AP's GPIO 18.6 drive level.  The kernel's command line names the pin
 * (pm.poff=18,6) and its suspend finisher ends by clearing it (mach-cxd900xx pm_core.c, sleep.S dd_off) [O]; the wire to
 * Darwin P5B is [I].  An undriven pin reads high [A].
 */
void a6700_sio_poff_line(void *opaque, int n, int level);
#define DW_ROLE_AP         1
#define DW_ROLE_DARWIN     2

/*
 * plan U.1.2: the SIO stop cut.  A stamped XFER at guest time t asks the machines for a stop at t + the cut
 * (the AP at its START, Darwin at the XFER's stamp + offset), so the epoch holds one frame.
 */
#define A6700_SIO_CUT_NS  250000
/*
 * plan AR: the CP's frame (role "cp") is asked for a stop at stamp + T, and the answer comes from Darwin only after it
 * has run through the frame.  Darwin's cut and the CP's completion lie this much after stamp + T [A], so the stop of
 * the CP comes first and Darwin's last character event (at stamp + T) has fired when Darwin stops.
 */
#define A6700_SIO_SETTLE_NS 64
/*
 * Darwin's icount grain (shift=5): when it is running code at a boundary it stops up to 31 ns past it [O, runs en-78 and
 * fc/r37: 10 and 12 ns].  Only a stop of its own that lies at least this much past the boundary is surely still ahead.
 */
#define A6700_SIO_DW_GRAIN_NS 32
typedef bool (*A6700SioCutFn)(int64_t ns);     /* true: the stop at ns will be made inside this epoch */
/* plan U.1 (file scope, set before the device is realized, like spi0-boundary-apply): stamped link and cut hook */
void a6700_sio_set_boundary_apply(bool on);
void a6700_sio_set_cut(A6700SioCutFn fn);
/* plan Y.1 (file scope, same rule): sio-xfer-time, the START takes the duration T and BUSY stays set for it */
void a6700_sio_set_xfer_time(bool on);
/* plan U.1 counters: an XFER held for its stamp (in: sent by the AP, received by Darwin) and answered or applied (out) */
void a6700_sio_count_queue(bool in);
bool a6700_sio_queue_counts(uint64_t *queued, uint64_t *applied);
/*
 * plan Y follow-up: "due" = frames the Darwin side holds with an event before its virtual clock that has not fired
 * (the boundary JSON). A frame in flight across a full boundary has its later events not due and is not counted.
 * The machine that holds the queue sets the counter; the other end reports 0.
 */
typedef uint64_t (*A6700SioDueFn)(void);
void a6700_sio_set_due(A6700SioDueFn fn);
uint64_t a6700_sio_queue_due(void);

/*
 * plan AV: the CP end of the line frames.  The sink sets the CP's input pin of the net (id, level); the lines are queued as
 * they arrive and applied in stamp order when the CP resumes at a boundary (a6700-sio.c).  The redrive re-applies the
 * last applied level after a CP GPIO reset.
 */
typedef void (*A6700SioLineFn)(unsigned id, bool level);
void a6700_sio_set_line_sink(A6700SioLineFn fn);
void a6700_sio_redrive_line(void);

/*
 * Frames that crossed the SIO link in this process, for the lockstep drift guard (a6700-timebase.h,
 * tools/research/a6700.py): tx = XFER / XFER_RESP frames sent here, rx = those received here.  The
 * AP sends XFER and receives XFER_RESP; Darwin receives XFER and sends XFER_RESP.
 */
void a6700_sio_frame_counts(uint64_t *tx, uint64_t *rx);
void a6700_sio_count_frame(bool sent);

#endif
