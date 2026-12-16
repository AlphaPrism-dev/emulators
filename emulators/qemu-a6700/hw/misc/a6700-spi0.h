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
#define A6700_SPI0_LINK_MEM_WR      0x50  /* plan Q.3: AP -> CP {u32 CP local addr, u32 n, n bytes}, posted */
#define A6700_SPI0_LINK_MEM_RD      0x51  /* plan Q.3: AP -> CP {u32 CP local addr, u32 n}, answered at once */
#define A6700_SPI0_LINK_MEM_RD_RESP 0x52  /* plan Q.3: CP -> AP {u32 status, n bytes when status 0} */
#define A6700_SPI0_LINK_ERROR     0x7F  /* text */

/* plan Q.1: LINE id of the PRSNT net (CP -> AP, level 1 = CP drives P0.21 high; plan R.1); ids 0 and 1 are REQ and ACK. */
#define A6700_SPI0_LINE_PRSNT     2

/* plan Q.3 MEM_RD_RESP status */
#define A6700_SPI0_MEM_OK          0  /* the n bytes follow */
#define A6700_SPI0_MEM_UR          1  /* not RAM on the CP: unsupported request (all ones) */
#define A6700_SPI0_MEM_UNSTAGGERED 2  /* the CP is running: the AP stops (pcie-mem-unstaggered) */

/*
 * spi0-boundary-apply (plan P.1): HELLO version 2 when on; every frame except HELLO and ERROR then
 * carries an 8-byte little-endian sender stamp ahead of its payload (data: the boundary ns of its
 * flush; LINE/SCU: the sender's guest ns at the write). A peer without stamps fails the link.
 * pcie-mem-link (plan Q.3): HELLO version 3 when on (stamped, plus the MEM frames); peers must agree.
 */
#define A6700_SPI0_LINK_VERSION_STAMPED 2
#define A6700_SPI0_LINK_VERSION_MEM     3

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
/* plan U.1.2: the next stop is an SIO cut, not a boundary: the outbox stays queued until the boundary. */
void a6700_spi0_note_cut(void);
/* Frames received and not yet taken by spi0-apply, and scheduled level frames not yet fired. */
bool a6700_spi0_queue_counts(uint64_t *queued, uint64_t *pending);
/* spi0-apply at the paused boundary: returns NULL, or the reason it was refused. */
const char *a6700_spi0_apply(DeviceState *dev);

/*
 * plan Q (file scope, set before the device is realized like spi0-boundary-apply): pcie-prsnt-net
 * (the PRSNT LINE id, CP -> AP) and pcie-mem-link (MEM frames, HELLO version 3).
 */
void a6700_spi0_set_prsnt(bool on);
void a6700_spi0_set_mem_link(bool on);
/* plan Q.1: the PRSNT net level this device drives (CP side, 0 = not driven high, plan R.1). */
int a6700_spi0_prsnt_level(DeviceState *dev);
/* plan Q.3 AP side: a posted store (queued, sent at the stop) and a load (sync, paused CP). */
bool a6700_spi0_mem_write(DeviceState *dev, uint32_t addr, uint64_t data, unsigned size);
bool a6700_spi0_mem_read(DeviceState *dev, uint32_t addr, unsigned size, uint64_t *data);
/* plan AC.1: data bytes per posted-store record, and the free records left in the AP posted-store queue. */
#define A6700_SPI0_MEM_REC_BYTES 256
uint32_t a6700_spi0_mem_free(void);
/* plan Q.3 counters: the "pcie_mem" object of the boundary JSON for this device's role. */
char *a6700_spi0_mem_json(DeviceState *dev);

#endif
