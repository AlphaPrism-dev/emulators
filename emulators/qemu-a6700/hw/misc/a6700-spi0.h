/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 SPI0 (ARM PL022 at 0xF1017000) with master and slave mode and an optional
 * AP <-> CP link chardev (spi0-link / cp-spi0-link).  See a6700-spi0.c for the contract.
 */
#ifndef A6700_SPI0_H
#define A6700_SPI0_H

/* DeviceState comes from qemu/typedefs.h (qemu/osdep.h); include this after osdep. */

#define TYPE_A6700_SPI0 "a6700-spi0"

/* Link wire (little-endian): 4-byte header {u8 magic 'S', u8 type, u16 payload length}. */
#define A6700_SPI0_LINK_MAGIC     0x53
#define A6700_SPI0_LINK_VERSION   1
#define A6700_SPI0_LINK_HELLO     0x01  /* {u8 version, u8 role (1 master/AP, 2 slave/CP), u16 0} */
#define A6700_SPI0_LINK_XFER      0x10  /* master -> slave: n x u16 words clocked with CS held */
#define A6700_SPI0_LINK_XFER_RESP 0x11  /* slave -> master: the n words the slave shifted out */
#define A6700_SPI0_LINK_LINE      0x20  /* {u8 line (0 REQ master->slave, 1 ACK slave->master), u8 level} */
#define A6700_SPI0_LINK_SCU       0x30  /* master -> slave: {u32 AP SCU offset 0xF1C/0xF20, u32 value} */
#define A6700_SPI0_LINK_SYNC      0x40  /* master -> slave: {u8 max RX level, 3 x 0} (host flow control) */
#define A6700_SPI0_LINK_SYNC_RESP 0x41  /* {u8 rx level, u8 tx level, u8 cr1, u8 0, u32 overruns} */
#define A6700_SPI0_LINK_ERROR     0x7F  /* text */

/*
 * spi0-boundary-apply (plan P.1): HELLO version 2 when on; every frame except HELLO and ERROR then
 * carries an 8-byte little-endian sender stamp ahead of its payload (data: the boundary ns of its
 * flush; LINE/SCU: the sender's guest ns at the write). A peer without stamps fails the link.
 */
#define A6700_SPI0_LINK_VERSION_STAMPED 2

#define A6700_SPI0_ROLE_MASTER 1
#define A6700_SPI0_ROLE_SLAVE  2

/* Slave side: an AP SCU CP_RESET (+0xF1C) / CP_BOOTMODE (+0xF20) write arrived on the link. */
typedef void (*A6700Spi0ScuFn)(void *opaque, uint32_t offset, uint32_t value);

void a6700_spi0_set_scu_handler(DeviceState *dev, A6700Spi0ScuFn fn, void *opaque);
/* Master side: forward an AP SCU write; logged and dropped when no peer is connected. */
void a6700_spi0_send_scu(DeviceState *dev, uint32_t offset, uint32_t value);
/* Drive line-out again with the peer's level (after a machine reset reloaded the GPIO inputs). */
void a6700_spi0_redrive(DeviceState *dev);
/* Frames that crossed the link in this process (sent, received), for the lockstep drift guard. */
void a6700_spi0_frame_counts(uint64_t *tx, uint64_t *rx);

/*
 * spi0-boundary-apply (plan P.1, file scope).  Set before the device is realized; the machine turns it
 * on only with a link and timebase-quantum-ns > 0.  The timebase notes each boundary it reaches.
 */
void a6700_spi0_set_boundary_apply(bool on);
void a6700_spi0_note_boundary(int64_t ns);
/* Frames received and not yet taken by spi0-apply, and scheduled level frames not yet fired. */
bool a6700_spi0_queue_counts(uint64_t *queued, uint64_t *pending);
/* spi0-apply at the paused boundary: returns NULL, or the reason it was refused. */
const char *a6700_spi0_apply(DeviceState *dev);

#endif
