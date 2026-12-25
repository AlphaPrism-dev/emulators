/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 "ASPI" (cp-aspi, default on): the serial link from the CP to Adam.
 *
 * CP side, SSI units at 0xF101C000 + unit * 0x100: a DesignWare DW_apb_ssi master.  [O] register offsets, fields and
 * values of the CP driver pbl_adam_spi_* (0x162E00..0x164900, accessors 0x62D600..0x62DA80): CTRLR0 0x00 (TMOD
 * bits 9:8), CTRLR1 0x04, SSIENR 0x08, SER 0x10, BAUDR 0x14, TXFTLR 0x18, RXFTLR 0x1C, SR 0x28, IMR 0x2C, ISR 0x30,
 * ICR 0x48, DMACR 0x4C, DMATDLR 0x50, DMARDLR 0x54, DR 0x60 (16-bit frames); unit 0 interrupt INTID 410 (handler
 * 0x62D868, live RAM descriptor).  Register meanings are the public DW_apb_ssi ones [I].  Unit 1 has no slave and no
 * interrupt [U].
 *
 * CP DMA, two ARM PL080 at 0xF1058000 / 0xF1059000 (driver 0xBDA0xx..0xBDA9xx [O]: SrcAddr/DestAddr/LLI/Control/
 * Configuration at 0x100 + ch * 0x20, IntStatus +0x00, IntTCClear +0x08, IntErrClr +0x10): ISR of logical channel n
 * (controller 0: 0..7, 1: 8..15) is CP INTID 378 + n [O live RAM descriptors, handlers 0xBDA8D0..].  Only channels
 * whose source or destination is an SSI data register run (request lines 4 TX, 5 RX [O table 0xFC0950]); every
 * other channel keeps the written words and does nothing [U]: its peripheral is not modelled.
 *
 * Adam side, PL022 SSP0 at 0x01009000 in slave mode (QEMU's pl022 is master only).  Adam's own driver (0xFE3Cxxx..
 * 0xFE3Exxx) runs on it, by polling or by interrupt; the four lines INTID 65..68 share one handler [O], so the
 * combined output drives INTID 65.
 *
 * Adam's DMA for it, the block at 0x0100B000 (driver 0xFE3D14C, 0xFE3E1D0 [O]): channel c (0 receive, 1 transmit)
 * at 0x10 + 0x30 * c with count - 1 (bytes), source, destination, +0x18 start word (bit 28) and +0x20 status.  A
 * channel whose source or destination is the PL022 data register moves on the PL022's DMA request (DMACR); its end
 * sets status bit 3 (the handler takes it as success) and raises INTID 73 + c (handlers 0xFE3D20C / 0xFE3D204).
 * Each handler reads its own status word first and both then write channel 0's control and status words, so the line
 * drops at the read of the channel's status [A].  Channel 0 starts only with start-word bits 1:0 = 3 (the handlers
 * write the word back with them cleared).
 *
 * The wire: frames move when both ends can take them.  No bit clock is modelled [A]: a frame the master sends waits
 * while the slave's receive FIFO is full, and in receive-only mode the master clocks only when the slave has a word
 * in its transmit FIFO (on the camera Adam arms first and then toggles the ready pin, so it never clocks an empty
 * one).  Full duplex: a slave word is consumed by every frame, and the master's dummy words that find the slave's
 * receive FIFO full are lost with the overrun flag, as on a PL022.
 * The ready and request pins are board wires in sony-a6700-cp.c.
 *
 * [U] The data and status phases of a transfer are not proven: in the runs so far the CP's transmit DMA channel
 * started for the first data phase and the machine then stopped.  A quick later shot can reach this.
 */
#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "qemu/error-report.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "a6700-aspi.h"
#include "../arm/a6700-ckpt.h"    /* state sections and arena of the boot checkpoint: after the QEMU headers */

#define ASPI_BASE       0xF101C000u
#define ASPI_UNITS      2
#define ASPI_INTID      410
#define PL080_BASE      0xF1058000u
#define PL080_INTID0    378
#define ADAM_SSP0_BASE  0x01009000u
#define ADAM_SSP0_INTID 65
#define ADAM_DMA_INTID  73
#define ADAM_SSP0_DR    (ADAM_SSP0_BASE + 8)
#define SDMA_CH(c)      ((0x10 + 0x30 * (c)) / 4)   /* count - 1, source, destination, .., [6] start, .., [8] status */

#define M_FIFO          64          /* master FIFO depth [A]; the driver's thresholds are 16 */
#define S_FIFO          8           /* PL022 */

/* DW_apb_ssi */
#define SSI_CTRLR0      0x00
#define SSI_CTRLR1      0x04
#define SSI_SSIENR      0x08
#define SSI_TXFTLR      0x18
#define SSI_RXFTLR      0x1C
#define SSI_TXFLR       0x20
#define SSI_RXFLR       0x24
#define SSI_SR          0x28
#define SSI_IMR         0x2C
#define SSI_ISR         0x30
#define SSI_RISR        0x34
#define SSI_ICR         0x48
#define SSI_DMACR       0x4C
#define SSI_IDR         0x58
#define SSI_DR          0x60

typedef struct Fifo {
    uint16_t d[M_FIFO];
    unsigned head, n;
} Fifo;

static void fifo_push(Fifo *f, uint16_t v)
{
    f->d[(f->head + f->n++) % M_FIFO] = v;
}

static uint16_t fifo_pop(Fifo *f)
{
    uint16_t v = f->d[f->head];

    f->head = (f->head + 1) % M_FIFO;
    f->n--;
    return v;
}

static struct {
    uint32_t reg[0x60 / 4];         /* the written configuration words */
    Fifo tx, rx;
    uint32_t rx_left;               /* frames left of the receive-only transfer */
    bool rx_started;                /* one receive-only transfer per enable */
    uint32_t sent, got;             /* frames of this enable, for the log */
} ssi[ASPI_UNITS];

static struct {
    uint32_t cr0, cr1, cpsr, imsc, ris, dmacr;
    Fifo tx, rx;
} ssp;

static struct {
    uint32_t word[0x1000 / 4];      /* every register as written; the status words below override */
    uint32_t tc;                    /* raw terminal count, one bit per channel */
} dmac[2];

static struct {
    bool armed;
    uint32_t done;                  /* bytes moved */
} sdma[2];

static qemu_irq ssi_irq, ssp_irq, dmac_irq[16], sdma_irq[2];
static uint32_t *sdma_reg;          /* the machine's words and space, set at creation */
static AddressSpace *sdma_as;
static unsigned aspi_logs;

/* ---------------------------------------------------------------- the wire */

static bool ssp_enabled(void)
{
    return ssp.cr1 & 2;
}

static uint32_t ssp_ris(void)
{
    return ssp.ris | (ssp.rx.n >= S_FIFO / 2 ? 4 : 0) | (ssp.tx.n <= S_FIFO / 2 ? 8 : 0);
}

static void aspi_pump(void);

static void ssp_update(void)
{
    qemu_set_irq(ssp_irq, (ssp_ris() & ssp.imsc) != 0);
}

static uint32_t ssi_risr(unsigned u)
{
    uint32_t r = 0;

    if (!(ssi[u].reg[SSI_SSIENR / 4] & 1)) {
        return 0;
    }
    if (ssi[u].tx.n <= ssi[u].reg[SSI_TXFTLR / 4]) {
        r |= 1u << 0;               /* TXE */
    }
    if (ssi[u].rx.n > ssi[u].reg[SSI_RXFTLR / 4]) {
        r |= 1u << 4;               /* RXF */
    }
    return r;
}

static void ssi_update(unsigned u)
{
    if (u == 0) {
        qemu_set_irq(ssi_irq, (ssi_risr(0) & ssi[0].reg[SSI_IMR / 4]) != 0);
    }
}

/* The PL080 channel (0..15) that is enabled with register +off equal to the data register of unit u, or -1. */
static int dma_channel(unsigned u, unsigned off)
{
    uint32_t dr = ASPI_BASE + u * 0x100 + SSI_DR;

    for (unsigned n = 0; n < 16; n++) {
        const uint32_t *c = &dmac[n / 8].word[(0x100 + (n % 8) * 0x20) / 4];

        if ((c[4] & 1) && c[off / 4] == dr) {
            return n;
        }
    }
    return -1;
}

static void dma_update(unsigned n)
{
    const uint32_t *c = &dmac[n / 8].word[(0x100 + (n % 8) * 0x20) / 4];

    qemu_set_irq(dmac_irq[n], (dmac[n / 8].tc >> (n % 8) & 1) && (c[4] & (1u << 15)));
}

/* One 16-bit word from (to_ram false) or to memory through channel n; ends the channel at count 0. */
static uint16_t dma_word(unsigned n, bool to_ram, uint16_t v)
{
    uint32_t *c = &dmac[n / 8].word[(0x100 + (n % 8) * 0x20) / 4];
    uint32_t ctrl = c[3];
    unsigned swidth = 1u << MIN((ctrl >> 18) & 7, 2);
    uint32_t left = (ctrl & 0xFFF) * swidth;       /* bytes, in source units */
    uint32_t *addr = &c[to_ram ? 1 : 0];
    uint8_t b[2];

    if (left >= 2) {
        if (to_ram) {
            stw_le_p(b, v);
            address_space_write(&address_space_memory, *addr, MEMTXATTRS_UNSPECIFIED, b, 2);
        } else {
            address_space_read(&address_space_memory, *addr, MEMTXATTRS_UNSPECIFIED, b, 2);
            v = lduw_le_p(b);
        }
        if (ctrl & (1u << (to_ram ? 27 : 26))) {
            *addr += 2;
        }
        left -= 2;
        /* TransferSize counts whole source units; a half-done 32-bit unit keeps its count */
        c[3] = (ctrl & ~0xFFFu) | DIV_ROUND_UP(left, swidth);
    }
    if (!left) {
        c[4] &= ~1u;
        if (ctrl & (1u << 31)) {
            dmac[n / 8].tc |= 1u << (n % 8);
        }
        dma_update(n);
    }
    return v;
}

/* Adam's DMA: what the PL022's requests move now. */
static void sdma_run(void)
{
    for (unsigned c = 0; c < 2; c++) {
        uint32_t *r = sdma_reg ? &sdma_reg[SDMA_CH(c)] : NULL;
        uint8_t b[2 * S_FIFO];
        unsigned len, n = 0;

        if (!sdma[c].armed || !(ssp.dmacr & (1u << c))) {
            continue;
        }
        len = r[0] + 1;
        if (c == 0) {                                /* receive: source DR */
            while (ssp.rx.n && sdma[c].done + n < len) {
                stw_le_p(b + n, fifo_pop(&ssp.rx));
                n += 2;
            }
            if (n) {
                address_space_write(sdma_as, r[2] + sdma[c].done, MEMTXATTRS_UNSPECIFIED, b, n);
                ssp.ris &= ~2u;
            }
        } else {                                     /* transmit: destination DR */
            n = MIN((S_FIFO - ssp.tx.n) * 2, len - sdma[c].done);
            n &= ~1u;
            if (n) {
                address_space_read(sdma_as, r[1] + sdma[c].done, MEMTXATTRS_UNSPECIFIED, b, n);
                for (unsigned i = 0; i < n; i += 2) {
                    fifo_push(&ssp.tx, lduw_le_p(b + i));
                }
            }
        }
        sdma[c].done += n;
        if (sdma[c].done >= len) {
            sdma[c].armed = false;
            r[8] = 8;
            qemu_set_irq(sdma_irq[c], 1);
        }
    }
}

void a6700_aspi_adam_dma_write(unsigned off)
{
    for (unsigned c = 0; sdma_reg && c < 2; c++) {
        uint32_t *r = &sdma_reg[SDMA_CH(c)];

        if (off == (SDMA_CH(c) + 6) * 4 && (r[6] & (1u << 28)) && (c || (r[6] & 3) == 3)
            && r[c ? 2 : 1] == ADAM_SSP0_DR) {
            sdma[c].armed = true;
            sdma[c].done = 0;
            aspi_pump();
        }
    }
}

void a6700_aspi_adam_dma_read(unsigned off)
{
    for (unsigned c = 0; sdma_reg && c < 2; c++) {
        if (off == (SDMA_CH(c) + 8) * 4 && (sdma_reg[SDMA_CH(c) + 8] & 8)) {
            qemu_set_irq(sdma_irq[c], 0);
        }
    }
}

/* Move every frame both ends can take now. */
static void aspi_pump(void)
{
    static bool busy;

    if (busy) {
        return;
    }
    busy = true;
    sdma_run();
    for (unsigned u = 0; u < ASPI_UNITS; u++) {
        bool linked = u == 0 && ssp_enabled();
        unsigned tmod = (ssi[u].reg[SSI_CTRLR0 / 4] >> 8) & 3;
        uint32_t dmacr = ssi[u].reg[SSI_DMACR / 4];

        if (!(ssi[u].reg[SSI_SSIENR / 4] & 1)) {
            continue;
        }
        for (;;) {
            uint16_t out = 0, in = 0;
            int ch = -1;

            if (tmod == 2) {
                int rxch = (dmacr & 1) ? dma_channel(u, 0x00) : -1;

                if (!ssi[u].rx_left || !linked || !ssp.tx.n || (rxch < 0 && ssi[u].rx.n >= M_FIFO)) {
                    break;
                }
                in = fifo_pop(&ssp.tx);
                if (ssp.rx.n < S_FIFO) {
                    fifo_push(&ssp.rx, out);
                } else {
                    ssp.ris |= 1;
                }
                ssi[u].rx_left--;
                ssi[u].got++;
                sdma_run();
                if (rxch >= 0) {
                    dma_word(rxch, true, in);
                } else {
                    fifo_push(&ssi[u].rx, in);
                }
                continue;
            }
            if (!ssi[u].tx.n) {
                ch = (dmacr & 2) ? dma_channel(u, 0x04) : -1;
                if (ch < 0) {
                    break;
                }
            }
            if ((linked && ssp.rx.n >= S_FIFO) || (tmod == 0 && ssi[u].rx.n >= M_FIFO)) {
                break;
            }
            out = ch < 0 ? fifo_pop(&ssi[u].tx) : dma_word(ch, false, 0);
            if (linked) {
                if (ssp.tx.n) {
                    in = fifo_pop(&ssp.tx);
                }
                fifo_push(&ssp.rx, out);
            }
            if (tmod == 0) {
                fifo_push(&ssi[u].rx, in);
            }
            ssi[u].sent++;
            sdma_run();
        }
        ssi_update(u);
    }
    /* receive timeout: words below the FIFO level stay after the master stopped */
    if (ssp.rx.n && ssp.rx.n < S_FIFO / 2) {
        ssp.ris |= 2;
    }
    ssp_update();
    busy = false;
}

/* ---------------------------------------------------------------- CP: SSI */

static void ssi_first_access(unsigned u)
{
    static bool seen[ASPI_UNITS];

    if (!seen[u]) {
        seen[u] = true;
        error_printf("a6700-aspi: unit %u: first access by the CP\n", u);
    }
}

static uint64_t ssi_read(void *opaque, hwaddr off, unsigned size)
{
    unsigned u = off >> 8, r = off & 0xFF;
    uint32_t v = 0;

    if (u >= ASPI_UNITS) {
        return 0;
    }
    ssi_first_access(u);
    switch (r) {
    case SSI_TXFLR:
        v = ssi[u].tx.n;
        break;
    case SSI_RXFLR:
        v = ssi[u].rx.n;
        break;
    case SSI_SR:
        v = (ssi[u].tx.n || (ssi[u].rx_left && ssi[u].rx_started) ? 1 : 0) | (ssi[u].tx.n < M_FIFO ? 2 : 0)
            | (!ssi[u].tx.n ? 4 : 0) | (ssi[u].rx.n ? 8 : 0) | (ssi[u].rx.n == M_FIFO ? 16 : 0);
        break;
    case SSI_ISR:
        v = ssi_risr(u) & ssi[u].reg[SSI_IMR / 4];
        break;
    case SSI_RISR:
        v = ssi_risr(u);
        break;
    case SSI_ICR:
        break;
    case SSI_IDR:
        break;
    case SSI_DR:
        if (ssi[u].rx.n) {
            v = fifo_pop(&ssi[u].rx);
            aspi_pump();
        }
        break;
    default:
        v = r < SSI_DR ? ssi[u].reg[r / 4] : 0;
        break;
    }
    return v;
}

static void ssi_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    unsigned u = off >> 8, r = off & 0xFF;

    if (u >= ASPI_UNITS) {
        return;
    }
    ssi_first_access(u);
    if (r == SSI_DR) {
        if (!(ssi[u].reg[SSI_SSIENR / 4] & 1)) {
            return;
        }
        if (((ssi[u].reg[SSI_CTRLR0 / 4] >> 8) & 3) == 2) {
            /* receive only: the first write starts CTRLR1 + 1 frames; the driver's further writes add none [A] */
            if (!ssi[u].rx_started) {
                ssi[u].rx_started = true;
                ssi[u].rx_left = (ssi[u].reg[SSI_CTRLR1 / 4] & 0xFFFF) + 1;
            }
        } else if (ssi[u].tx.n < M_FIFO) {
            fifo_push(&ssi[u].tx, val);
        }
    } else if (r < SSI_DR) {
        if (r == SSI_SSIENR && !(val & 1) && (ssi[u].reg[r / 4] & 1)) {
            if ((ssi[u].sent || ssi[u].got) && aspi_logs < 40) {
                aspi_logs++;
                error_printf("a6700-aspi: unit %u transfer: %u words sent, %u received\n", u, ssi[u].sent,
                             ssi[u].got);
            }
            memset(&ssi[u].tx, 0, sizeof(Fifo));    /* disabling flushes the FIFOs */
            memset(&ssi[u].rx, 0, sizeof(Fifo));
            ssi[u].rx_left = ssi[u].sent = ssi[u].got = 0;
            ssi[u].rx_started = false;
        }
        ssi[u].reg[r / 4] = val;
    }
    aspi_pump();
    ssi_update(u);
}

static const MemoryRegionOps ssi_ops = {
    .read = ssi_read,
    .write = ssi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---------------------------------------------------------------- CP: PL080 */

static uint64_t dmac_read(void *opaque, hwaddr off, unsigned size)
{
    unsigned k = off >> 12, r = off & 0xFFC;
    uint32_t masked = 0;

    for (unsigned i = 0; i < 8; i++) {
        if (dmac[k].word[(0x110 + i * 0x20) / 4] & (1u << 15)) {
            masked |= dmac[k].tc & (1u << i);
        }
    }
    switch (r) {
    case 0x00: return masked;                       /* IntStatus */
    case 0x04: return masked;                       /* IntTCStatus */
    case 0x0C: return 0;                            /* IntErrorStatus */
    case 0x14: return dmac[k].tc;                   /* RawIntTCStatus */
    case 0x18: return 0;
    default:   return dmac[k].word[r / 4];
    }
}

static void dmac_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    unsigned k = off >> 12, r = off & 0xFFC;

    if (r == 0x08) {
        dmac[k].tc &= ~val;
        for (unsigned i = 0; i < 8; i++) {
            dma_update(k * 8 + i);
        }
        return;
    }
    dmac[k].word[r / 4] = val;
    if (r >= 0x100 && r < 0x200 && (r & 0x1F) == 0x10) {
        unsigned n = k * 8 + (r - 0x100) / 0x20;

        if ((val & 1) && aspi_logs < 40 && (dmac[k].word[(r - 0x10) / 4] == ASPI_BASE + SSI_DR
                                            || dmac[k].word[(r - 0xC) / 4] == ASPI_BASE + SSI_DR)) {
            aspi_logs++;
            error_printf("a6700-aspi: DMA channel %u start: src 0x%x dst 0x%x control 0x%x config 0x%x\n", n,
                         dmac[k].word[(r - 0x10) / 4], dmac[k].word[(r - 0xC) / 4],
                         dmac[k].word[(r - 0x4) / 4], (unsigned)val);
        }
        dma_update(n);
        aspi_pump();
    }
}

static const MemoryRegionOps dmac_ops = {
    .read = dmac_read,
    .write = dmac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---------------------------------------------------------------- Adam: PL022 slave */

static uint64_t ssp_read(void *opaque, hwaddr off, unsigned size)
{
    static const uint8_t id[8] = { 0x22, 0x10, 0x04, 0x00, 0x0D, 0xF0, 0x05, 0xB1 };
    uint32_t v;

    if (off >= 0xFE0) {
        return id[(off - 0xFE0) >> 2];
    }
    switch (off) {
    case 0x00: return ssp.cr0;
    case 0x04: return ssp.cr1;
    case 0x08:
        v = 0;
        if (ssp.rx.n) {
            v = fifo_pop(&ssp.rx);
            if (!ssp.rx.n) {
                ssp.ris &= ~2u;
            }
            aspi_pump();
        }
        return v;
    case 0x0C:
        return (!ssp.tx.n ? 1 : 0) | (ssp.tx.n < S_FIFO ? 2 : 0) | (ssp.rx.n ? 4 : 0) | (ssp.rx.n == S_FIFO ? 8 : 0);
    case 0x10: return ssp.cpsr;
    case 0x14: return ssp.imsc;
    case 0x18: return ssp_ris();
    case 0x1C: return ssp_ris() & ssp.imsc;
    case 0x24: return ssp.dmacr;
    default:   return 0;
    }
}

static void ssp_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    switch (off) {
    case 0x00: ssp.cr0 = val; break;
    case 0x04: ssp.cr1 = val; break;
    case 0x08:
        if (ssp.tx.n < S_FIFO) {
            fifo_push(&ssp.tx, val);
        }
        break;
    case 0x10: ssp.cpsr = val; break;
    case 0x14: ssp.imsc = val; break;
    case 0x20: ssp.ris &= ~(val & 3); break;
    case 0x24:
        ssp.dmacr = val;
        break;
    default: break;
    }
    aspi_pump();
}

static const MemoryRegionOps ssp_ops = {
    .read = ssp_read,
    .write = ssp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---------------------------------------------------------------- creation */

static void aspi_map(MemoryRegion *space, const MemoryRegionOps *ops, const char *name, hwaddr base, hwaddr size)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, ops, NULL, name, size);
    memory_region_add_subregion_overlap(space, base, mr, 1);
}

void a6700_aspi_create_cp(MemoryRegion *sysmem, DeviceState *gic)
{
    ssi_irq = qdev_get_gpio_in(gic, ASPI_INTID - 32);
    for (unsigned n = 0; n < 16; n++) {
        dmac_irq[n] = qdev_get_gpio_in(gic, PL080_INTID0 + n - 32);
    }
    aspi_map(sysmem, &ssi_ops, "cp-aspi", ASPI_BASE, ASPI_UNITS * 0x100);
    aspi_map(sysmem, &dmac_ops, "cp-pl080", PL080_BASE, 0x2000);
    error_printf("sony-a6700-cp: cp-aspi: SPI master 0x%x (INTID %u), PL080 x2 0x%x (INTIDs %u..%u)\n",
                 ASPI_BASE, ASPI_INTID, PL080_BASE, PL080_INTID0, PL080_INTID0 + 15);
}

void a6700_aspi_create_adam(MemoryRegion *space, DeviceState *gic, uint32_t *dma_regs, AddressSpace *as)
{
    sdma_reg = dma_regs;
    sdma_as = as;
    for (unsigned c = 0; c < 2; c++) {
        sdma_irq[c] = qdev_get_gpio_in(gic, ADAM_DMA_INTID + c - 32);
    }
    ssp_irq = qdev_get_gpio_in(gic, ADAM_SSP0_INTID - 32);
    aspi_map(space, &ssp_ops, "adam.pl022-slave", ADAM_SSP0_BASE, 0x1000);
}
