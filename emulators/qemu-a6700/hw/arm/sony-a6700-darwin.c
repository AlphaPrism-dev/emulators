/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sony-a6700-darwin: the ILCE-6700 Darwin sub-MCU (power/system controller, Cortex-M3) running
 * the real darwin_core.bin, linked to the AP's SIO channel 0 (E6700011, opt-in research machine).
 *
 * Run it as its own process (qemu-system-aarch64 -M sony-a6700-darwin,...); the AP machine
 * (sony-a6700 darwin-link=<chardev id>) is the SIO master on the other end of a socket chardev.
 * Labels: [O] observed in a6700 bytes (darwin_core.bin, sha256 e4b4b5f1...ad27, or the AP loader),
 * [O harness] observed in the unicorn trace of darwin_core.bin (prism-research tmp/darwin-plan,
 * record_darwin.md), [I] inference (FM3-family register semantics), [A] assumption, [W] upstream
 * lead.  Every block the firmware touches before its first SIO exchange is listed in dw_blocks;
 * any other access, and any access a block does not model, is a REFUSE: one line on stderr,
 * then the run is stopped (fail-closed, nothing invented).
 *
 * Firmware facts [O]: 0x38320 bytes, linked at 0x4200 (vector table: SP 0x200026D0, reset
 * 0x45ED); it never writes VTOR (the absent boot block at 0x0..0x41FF sets it on the camera
 * [I]), so the model starts with VTOR = 0x4200.  SRAM 0x20000000..0x20003FFF (range check
 * 0x4E58..0x4E64).  System clock 40 MHz [I: MFS baud formula literal 0x02625A00 at 0xB824];
 * the dual timer at 0x40015000 (SP804 layout [I]) runs at 5 MHz [I: ticks / 5 = us, 0xAB90],
 * interrupt NVIC 14 (enable 0x4000 at 0x1ACE2, handler 0x1AE97 reads IRQ14MON 0x4003104C).
 * The AP link: MFS5 (0x40038500) in CSIO slave mode with 128-byte FIFOs; NVIC 21 = RX
 * (handler 0xBB47), 22 = TX (handler 0xBBF3) [O channel table 0x39628 entry 1].
 */
#include "qemu/osdep.h"
#include "a6700-qemu-compat.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "hw/boards.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#if A6700_QEMU_11
#include "hw/core/qdev-clock.h"
#else
#include "hw/qdev-clock.h"
#endif
#include "hw/arm/armv7m.h"
#include "target/arm/cpu-qom.h"
#include "chardev/char-fe.h"
#include "migration/blocker.h"
#include "system/runstate.h"
#include "exec/address-spaces.h"
#include "../misc/a6700-sio.h"
#include "a6700-timebase.h"

#define TYPE_SONY_A6700_DARWIN_MACHINE MACHINE_TYPE_NAME("sony-a6700-darwin")

typedef struct SonyA6700DarwinState {
    MachineState parent_obj;
    char *image;   /* darwin-image [param] */
    char *link;    /* darwin-link [harness] */
    char *adc;     /* darwin-adc [param] */
    char *pins;    /* darwin-pins [param] */
    A6700Timebase tb;   /* M1 lockstep time base, off by default (timebase-quantum-ns) */
} SonyA6700DarwinState;

#define DW_IMAGE_SIZE   0x38320u     /* [O] darwin_core.bin */
#define DW_IMAGE_BASE   0x4200u      /* [O] link base, vector table */
#define DW_FLASH_BASE   0x4000u      /* ROM region start (1 KiB page aligned) [A] */
#define DW_FLASH_END    0x40000u     /* [A] 256 KiB flash */
#define DW_SRAM_BASE    0x20000000u
#define DW_SRAM_SIZE    0x4000u      /* [O] 0x4E58..0x4E64 */
#define DW_IO_BASE      0x40000000u
#define DW_IO_SIZE      0x100000u
#define DW_SYSCLK_HZ    40000000u    /* [I] */
#define DW_TIMER_HZ     5000000u     /* [I] */
#define DW_NUM_IRQ      48           /* [I] FM3 IRQ0..IRQ47 */
#define DW_IRQ_DTIM     14           /* [O] */
#define DW_IRQ_MFS5_RX  21           /* [O] */
#define DW_IRQ_MFS5_TX  22           /* [O] */
#define DW_IRQ_ADC0     25           /* [O] handler 0x5E61, unit 0 */
#define DW_FIFO         128          /* [O] 128-byte frames, FBYTE2 = 0x80 */
#define DW_ADC_FIFO     16           /* [I] FM3 scan FIFO depth */
#define DW_IRQ_MFS3     18           /* [O] channel table 0x37DE8 (MFS3 entry): IRQ byte +8 = 18 */
#define DW_I2C_FIFO     16           /* [I] FM3 MFS FIFO depth */
#define DW_I2C_SLAVE    0x6B         /* [O] slave 7-bit address of the I2C driver (E6700011 decode) */
#define DW_POWER_STATE  0x200026D4u  /* [O] Darwin power state: 0 Init, 1 Seton, 2 On (E6700011) */
#define DW_LOG_MAX      16

/* ------------------------------------------------------------------ file-scope state */

enum { BK_STORE, BK_RAZ, BK_CRG, BK_IRQMON, BK_GPIO, BK_ADC, BK_CRC, BK_MFS5, BK_MFS0,
       BK_MFS3, BK_DMAC, BK_LVD };

typedef struct DwBlock {
    uint32_t base, size;
    int kind;
    const char *name;
    bool seen;
} DwBlock;

/* [O harness] every block darwin_core.bin touches from reset to its first SIO exchange */
static DwBlock dw_blocks[] = {
    { 0x40000000, 0x1000, BK_STORE,  "flash-if" },
    { 0x40010000, 0x1000, BK_CRG,    "crg" },
    { 0x40011000, 0x1000, BK_STORE,  "hw-wdt" },
    { 0x40023000, 0x1000, BK_STORE,  "blk-23000" },
    { 0x40025000, 0x1000, BK_STORE,  "base-timer" },
    { 0x40027000, 0x0200, BK_ADC,    "adc" },
    { 0x4002E000, 0x1000, BK_STORE,  "cr-trim" },
    { 0x4002F000, 0x1000, BK_RAZ,    "blk-2f000" },
    { 0x40030000, 0x1000, BK_STORE,  "ext-int" },
    { 0x40031000, 0x1000, BK_IRQMON, "irq-batch" },
    { 0x40033000, 0x1000, BK_GPIO,   "gpio" },
    { 0x40035000, 0x1000, BK_LVD,    "lvd-dstb" },
    { 0x40038000, 0x0100, BK_MFS0,   "mfs0" },
    { 0x40038300, 0x0100, BK_MFS3,   "mfs3" },
    { 0x40038500, 0x0100, BK_MFS5,   "mfs5" },
    { 0x40039000, 0x1000, BK_CRC,    "crc" },
    { 0x4003B000, 0x1000, BK_STORE,  "rtc" },
    { 0x40060000, 0x1000, BK_DMAC,   "dmac" },
};

typedef struct DwState {
    uint8_t io[DW_IO_SIZE];         /* stored register bytes, indexed by offset from 0x40000000 */
    qemu_irq nvic[DW_NUM_IRQ];
    bool refused;
    uint64_t refusals;
    /* darwin-adc / darwin-pins */
    int32_t adc_val[2][32];         /* -1 = not given */
    uint16_t pin_mask[16], pin_level[16];
    /* ADC scan FIFOs */
    uint32_t adc_fifo[2][DW_ADC_FIFO];
    unsigned adc_n[2], adc_convs, adc_empty_logs;
    /* CRC unit */
    uint16_t crc;
    /* MFS5 FIFOs */
    uint8_t txf[DW_FIFO], rxf[DW_FIFO];
    unsigned tx_n, rx_n;
    bool rdr_empty_logged;
    /* J.1 case counts (XFERs answered with the slave off, with a TX underrun, with an RX overrun) */
    uint64_t off_xfers, under_xfers, ore_xfers;
    /* link */
    CharBackend chr;
    bool linked;
    uint8_t rbuf[DW_LINK_HDR + DW_LINK_MAX_PAYLOAD];
    unsigned rlen;
    bool hello_ok, link_dead;
    uint64_t xfers;
    Error *blocker;
} DwState;

static DwState dw;

static int64_t dw_icount(void)
{
    return icount_enabled() ? icount_get_raw() : -1;
}

static void dw_refuse(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

static void dw_refuse(const char *fmt, ...)
{
    va_list ap;
    char *msg;

    dw.refusals++;
    if (dw.refused) {
        return;
    }
    dw.refused = true;
    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    error_printf("sony-a6700-darwin: REFUSE %s (icount %" PRId64 "); stopping the run\n", msg,
                 dw_icount());
    g_free(msg);
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_ERROR);
}

static uint32_t st_get(uint32_t off, unsigned size)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        v |= (uint32_t)dw.io[off + i] << (8 * i);
    }
    return v;
}

static void st_put(uint32_t off, unsigned size, uint32_t v)
{
    for (unsigned i = 0; i < size; i++) {
        dw.io[off + i] = v >> (8 * i);
    }
}

/* Bytes [o, o + size) of a register word w located at word offset wo. */
static uint32_t word_part(uint32_t w, uint32_t wo, uint32_t o, unsigned size)
{
    uint64_t v = w >> (8 * (o - wo));

    return size == 4 ? (uint32_t)v : (uint32_t)(v & ((1u << (8 * size)) - 1));
}

/* ------------------------------------------------------------------ CRG, IRQ batch read, GPIO */

/*
 * CRG 0x40010000: SCM_CTL +0x00, SCM_STR +0x04.  [O] 0x4834..0x4846 and 0x52A8..0x52CE set
 * SCM_CTL bit 3, then bit 1, write 0x2A, and poll SCM_STR until the ready bits (and the clock
 * source field) match.  [I FM3] SCM_STR = SCM_CTL & 0xFA (RCS 7:5, PLRDY 4, SORDY 3, MORDY 1),
 * ready at once [A].  Everything else in the block is stored.
 */
static uint32_t crg_read(uint32_t off, uint32_t o, unsigned size)
{
    uint32_t v = st_get(off, size);

    if (o <= 4 && o + size > 4) {
        unsigned sh = 8 * (4 - o);

        v = (v & ~(0xFFu << sh)) | ((uint32_t)(dw.io[off - o] & 0xFA) << sh);
    }
    return v;
}

/* sp804 masked interrupt status of timer 1 / 2 (MIS +0x14 / +0x34) */
static uint32_t dtim_mis(unsigned t)
{
    return address_space_ldl_le(&address_space_memory, 0x40015014 + 0x20 * t,
                                MEMTXATTRS_UNSPECIFIED, NULL) & 1;
}

/*
 * Darwin's power state word (SRAM 0x200026D4, [O] main 0x96EA sets 1 "Seton", InitCom 0x4D0E arms
 * the AP link after it).  Read with no side effect (K.2): the boundary JSON and the MFS5 enable log.
 */
static uint32_t dw_power_state(void)
{
    return address_space_ldl_le(&address_space_memory, DW_POWER_STATE, MEMTXATTRS_UNSPECIFIED, NULL);
}

/*
 * IRQ batch-read block 0x40031000: [O] DRQSEL +0x00 (read, written 0 by SioStart) is stored;
 * IRQ14MON +0x4C bit 0 = dual timer 1, bit 1 = dual timer 2 interrupt [O handler 0x1AE97 reads it,
 * I FM3 layout].  Any other offset is a REFUSE.
 */
static bool irqmon_read(uint32_t off, uint32_t o, unsigned size, uint32_t *v)
{
    if (o >= 0x4C && o + size <= 0x50) {
        *v = word_part(dtim_mis(0) | (dtim_mis(1) << 1), 0x4C, o, size);
        return true;
    }
    if (o + size <= 4) {
        *v = st_get(off, size);
        return true;
    }
    return false;
}

/*
 * GPIO 0x40033000 [I FM3]: PFR +0x000, PCR (pull-up) +0x100, DDR +0x200, PDIR +0x300 (read
 * only), PDOR +0x400, ADE +0x500, EPFR +0x600..; one 32-bit word per port 0..F, 16 pins each.
 * PDIR = (DDR & PDOR) | (~DDR & input), input = the darwin-pins level of a listed pin, else the
 * pull-up enable (an undriven pin with its pull-up reads 1 [I], without it 0 [A]).  [O harness]
 * PCR3 = 7 and PCR6 = 0x8A make the mode-switch pins P31/P61 read 1; P5B (no pull-up) must read 1
 * or 0x7B6E requests power-off (cause 2): P5B is the AP's XPWR_OFF line [I], darwin-pins=P5B:1.
 */
static uint32_t gpio_pdir(unsigned port)
{
    uint32_t ddr = st_get(0x33200 + 4 * port, 4), pdor = st_get(0x33400 + 4 * port, 4);
    uint32_t in = st_get(0x33100 + 4 * port, 4);

    in = (in & ~dw.pin_mask[port]) | (dw.pin_level[port] & dw.pin_mask[port]);
    return ((ddr & pdor) | (~ddr & in)) & 0xFFFF;
}

static bool gpio_read(uint32_t off, uint32_t o, unsigned size, uint32_t *v)
{
    if (o >= 0x300 && o < 0x340) {
        uint32_t wo = o & ~3u;

        if (o + size > wo + 4) {
            return false;
        }
        *v = word_part(gpio_pdir((o - 0x300) / 4), wo, o, size);
        return true;
    }
    *v = st_get(off, size);
    return true;
}

/* ------------------------------------------------------------------ ADC (two units) */

/*
 * ADC 0x40027000 (unit 0) and 0x40027100 (unit 1) [I FM3 12-bit ADC]: ADSR +0x00 (0x40 = FDAS,
 * result in SCFD bits 27:16), ADCR +0x01 (7 SCIF, 6 PCIF, 5 CMPIF: write 0 clears, 1 keeps;
 * 3 SCIE, 2 PCIE, 1 CMPIE, 0 OVRIE), SFNS +0x08, SCCR +0x09 (0 SSTR, 2 RPT, 4 SFCLR), SCFD +0x0C
 * (lo half: channel 4:0, INVL bit 12; reading the hi half or the word pops), SCIS +0x14 (one bit
 * per channel), CMPCR +0x24 (7 CMPEN, 6 CMD1, 4:0 channel), CMPD +0x26 (10-bit value in 15:6),
 * ADCEN +0x3C (0 ENBL, 1 READY = ENBL [I], [O] 0x5D32 reads it back after writing 0xA01).
 * [O] 0x5DB2..0x5E22: start only when ADSR bit 0 is clear, set SSTR, poll ADCR SCIF, clear it,
 * read SCFD lo (INVL) and hi, value = hi >> 2 (10 bits).  A conversion completes at once [A] with
 * the darwin-adc value of that unit/channel (12 bits); a channel without a value is a REFUSE.
 * [O harness] channels converted before the first exchange: unit 0 ch 0..3, unit 1 ch 4 (the
 * power-switch ladder, comparator CMPCR 0x84, CMPD 0xCF40).  Comparator [I]: CMD1 = 0 fires when
 * value10 < CMPD10, CMD1 = 1 when value10 >= CMPD10; it sets CMPIF, and CMPIF && CMPIE drives
 * NVIC 25 + unit [O handlers 0x5E61 / 0x5ECD].  The scan/priority/overrun interrupts are not
 * modelled: enabling them is a REFUSE.
 */
static void adc_update_irq(unsigned u)
{
    uint8_t adcr = dw.io[0x27001 + 0x100 * u];

    qemu_set_irq(dw.nvic[DW_IRQ_ADC0 + u], (adcr & 0x20) && (adcr & 0x02));
}

static void adc_convert(unsigned u)
{
    uint32_t base = 0x27000 + 0x100 * u;
    uint32_t scis = st_get(base + 0x14, 4);
    uint8_t cmpcr = dw.io[base + 0x24];
    unsigned ch;
    int32_t val;

    if (scis == 0 || (scis & (scis - 1))) {
        dw_refuse("adc unit %u: scan start with SCIS 0x%08x (one channel modelled)", u, scis);
        return;
    }
    ch = ctz32(scis);
    val = dw.adc_val[u][ch];
    if (val < 0) {
        dw_refuse("adc unit %u ch %u: conversion without a darwin-adc value (add %u.%u:<12-bit>)",
                  u, ch, u, ch);
        return;
    }
    if (dw.adc_n[u] >= DW_ADC_FIFO) {
        dw_refuse("adc unit %u: scan FIFO overflow", u);
        return;
    }
    dw.adc_fifo[u][dw.adc_n[u]++] =
        ((dw.io[base] & 0x40) ? ((uint32_t)val << 16) : ((uint32_t)val << 20)) | ch;
    dw.io[base + 1] |= 0x80;                                   /* SCIF */
    if (++dw.adc_convs <= 2 * DW_LOG_MAX) {
        error_printf("sony-a6700-darwin: adc unit %u ch %u converts 0x%03x (FIFO %u, icount %"
                     PRId64 ")\n", u, ch, val, dw.adc_n[u], dw_icount());
    }
    if ((cmpcr & 0x80) && (cmpcr & 0x1F) == ch) {
        uint32_t c10 = (st_get(base + 0x26, 2) >> 6) & 0x3FF, v10 = (uint32_t)val >> 2;
        bool fire = (cmpcr & 0x40) ? v10 >= c10 : v10 < c10;

        if (fire) {
            dw.io[base + 1] |= 0x20;                           /* CMPIF */
        }
        error_printf("sony-a6700-darwin: adc unit %u ch %u comparator: value10 0x%x, CMPD10 0x%x, "
                     "CMD1 %u -> %s\n", u, ch, v10, c10, (cmpcr >> 6) & 1,
                     fire ? "fires" : "quiet");
    }
    adc_update_irq(u);
}

static bool adc_read(uint32_t off, uint32_t o, unsigned size, uint32_t *v)
{
    unsigned u = o >> 8, r = o & 0xFF;

    if (u > 1) {
        return false;
    }
    if (r >= 0x0C && r < 0x10) {
        uint32_t head = dw.adc_n[u] ? dw.adc_fifo[u][0] : 0x1000;   /* INVL when empty [I] */
        bool pop = false;

        if (!dw.adc_n[u] && dw.adc_empty_logs < DW_LOG_MAX) {
            dw.adc_empty_logs++;
            error_printf("sony-a6700-darwin: adc unit %u SCFD +0x%x read with an empty FIFO "
                         "(INVL) (icount %" PRId64 ")\n", u, r, dw_icount());
        }
        if (r == 0x0C && size == 2) {
            *v = head & 0xFFFF;
        } else if (r == 0x0E && size == 2) {
            *v = head >> 16;
            pop = true;
        } else if (r == 0x0C && size == 4) {
            *v = head;
            pop = true;
        } else {
            return false;
        }
        if (pop && dw.adc_n[u]) {
            memmove(dw.adc_fifo[u], dw.adc_fifo[u] + 1, --dw.adc_n[u] * sizeof(uint32_t));
        }
        return true;
    }
    *v = st_get(off, size);
    if (r <= 0x3C && r + size > 0x3C) {                         /* ADCEN READY = ENBL */
        unsigned sh = 8 * (0x3C - r);

        *v = (*v & ~(2u << sh)) | ((uint32_t)(dw.io[off - r + 0x3C] & 1) << (sh + 1));
    }
    return true;
}

static bool adc_write(uint32_t off, uint32_t o, unsigned size, uint32_t val)
{
    unsigned u = o >> 8, r0 = o & 0xFF;

    if (u > 1 || (r0 < 0x10 && r0 + size > 0x0C)) {
        return false;                                         /* SCFD is read only */
    }
    for (unsigned i = 0; i < size; i++) {
        unsigned r = r0 + i;
        uint8_t b = val >> (8 * i), *p = &dw.io[off + i];

        if (r == 0x01) {
            *p = (*p & b & 0xE0) | (b & 0x1F);
            if (*p & 0x0D) {
                dw_refuse("adc unit %u: ADCR 0x%02x enables a scan/priority/overrun interrupt "
                          "(not modelled)", u, *p);
                return true;
            }
        } else if (r == 0x09) {
            if (b & 0x10) {
                dw.adc_n[u] = 0;
            }
            *p = b & ~0x11;                /* SSTR and SFCLR read 0 [I]: 0x5DF2 writes SCCR back */
            if (b & 1) {
                adc_convert(u);
            }
        } else {
            *p = b;
        }
    }
    adc_update_irq(u);
    return true;
}

/* ------------------------------------------------------------------ CRC unit */

/*
 * CRC 0x40039000 [I FM3]: CRCCR +0x00 (bit 0 INIT; bits 1..6 select CRC32 / bit and byte order /
 * final XOR: not modelled, a REFUSE), CRCINIT +0x04 (reset 0xFFFFFFFF), CRCIN +0x08 (byte
 * writes), CRCR +0x0C.  CRC-16/CCITT, polynomial 0x1021, MSB first.  [O] 0xC788 frames the
 * Darwin status reply: CRCCR = 0, INIT, 0x7E bytes, CRCR -> frame +0x7E; the AP loader checks
 * the same CRC in software (0xFE04D43C, init 0xFFFF, poly 0x1021).
 */
static bool crc_write(uint32_t off, uint32_t o, unsigned size, uint32_t val)
{
    if (o == 0x00 && size == 1) {
        if (val & 0x7E) {
            dw_refuse("crc: CRCCR 0x%02x selects a mode that is not modelled", val);
            return true;
        }
        if (val & 1) {
            dw.crc = st_get(0x39004, 4) & 0xFFFF;
        }
        dw.io[off] = val & ~1u;
        return true;
    }
    if (o >= 0x04 && o + size <= 0x08) {
        st_put(off, size, val);
        return true;
    }
    if (o == 0x08 && size == 1) {
        uint16_t c = dw.crc ^ (uint16_t)(val << 8);

        for (int k = 0; k < 8; k++) {
            c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
        }
        dw.crc = c;
        return true;
    }
    return false;
}

static bool crc_read(uint32_t off, uint32_t o, unsigned size, uint32_t *v)
{
    if (o >= 0x0C && o + size <= 0x10) {
        *v = word_part(dw.crc, 0x0C, o, size);
        return true;
    }
    if (o + size <= 0x08) {
        *v = st_get(off, size);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ MFS5: CSIO slave to the AP */

/*
 * MFS5 0x40038500 [I FM3 MFS CSIO]: SMR +0x00 (7:5 mode, 2 = CSIO), SCR +0x01 (7 UPCL, 6 MS =
 * slave, 4 RIE, 3 TIE, 1 RXE, 0 TXE), ESCR +0x04, SSR +0x05 (3 ORE, 2 RDRF, 1 TDRE, 0 TBI),
 * TDR/RDR +0x08, BGR +0x0C, FCR0 +0x14 (3 FCL2, 2 FCL1, 1 FE2, 0 FE1), FCR1 +0x15 (0 FSEL: 0 =
 * FIFO1 transmit), FBYTE1 +0x18 / FBYTE2 +0x19 (write: trigger level, read: bytes held),
 * +0x20 / +0x24 stored.  [O harness] SioOpen 0xB404 / SioStart 0xBA04 arm the slave: FIFOs
 * cleared, SMR 0x41, FBYTE2 0x80, 128 TDR writes (the status frame), SCR 0x5B last; the RX ISR
 * 0xBB47 needs RDRF with 128 bytes (FBYTE2 trigger) and reads them from RDR; the TX ISR 0xBBF3
 * needs TDRE.  Transmit and receive FIFOs hold 128 bytes.
 * J.1: an AP XFER is never held.  It is answered at once from the hardware enable state
 * (mfs5_slave_on: SMR mode 2 and SCR MS, RXE and TXE [I]).  Slave on: the AP's bytes enter the RX
 * FIFO, a byte that does not fit sets SSR ORE and is dropped (cleared by SCR CRE [I]), and the
 * reply shifts out the TX FIFO; an empty TX FIFO shifts out 0xFF (underrun [A]).  Slave off: the
 * reply is 0xFF and nothing is delivered to Darwin [A].  The AP's checks reject an all-0xFF reply,
 * so an underrun or an off slave is a visible firmware retry, never a faked success.
 */
static unsigned mfs5_trigger(void)
{
    uint8_t t = dw.io[0x38519];

    return (dw.io[0x38514] & 2) && t ? t : 1;
}

/* J.1 hardware enable state [I FM3 MFS CSIO]: SMR mode 2 (CSIO), SCR MS (slave), RXE and TXE. */
static bool mfs5_slave_on(void)
{
    uint8_t smr = dw.io[0x38500], scr = dw.io[0x38501];

    return (smr & 0xE0) == 0x40 && (scr & 0x40) && (scr & 3) == 3;
}

static void dw_link_send(uint8_t type, const uint8_t *body, uint32_t len);
static void mfs5_update(void);

/*
 * plan U.1 sio-boundary-apply (file scope, resolved at init like the other options).  The AP's XFER carries its
 * guest ns (the stamp).  Darwin's clock is the AP's plus sio-vclock-offset-ns (U.2: the launcher's phase-1 offset,
 * set while paused, never inferred).  A stamped XFER is answered at once from the paused state: the first n bytes
 * of the TX FIFO, not popped (0xFF past the FIFO, or with the slave off), and the answer is kept with the seq.  The
 * frame is applied at its stamp (QEMU_CLOCK_VIRTUAL timer; a stamp already past at a resume fires at the resume):
 * the AP bytes enter RX, n bytes are popped from TX and must equal the answer, else the run stops fail-closed
 * (sio-stale-answer).  Darwin also cuts its stop to stamp + A6700_SIO_CUT_NS (U.1.2), the AP's cut.  Other stops:
 * sio-unstaggered (an XFER while Darwin runs, or Darwin past the stamp), sio-offset-unset, sio-pending-at-answer
 * (a frame not applied when the next asks for its answer).
 */
#define DW_SIO_GRAIN_NS 31      /* [I] icount shift 5: a stop overshoots its boundary by 0..31 ns */

typedef struct DwSioRec {
    int64_t stamp;              /* Darwin ns at which the frame is applied */
    uint32_t seq, n;
    bool on;                    /* slave enable at the answer */
    uint8_t in[DW_FIFO], ans[DW_FIFO];
} DwSioRec;

static bool dw_sio_bapply = true;       /* [model] sio-boundary-apply */
static bool dw_sio_bapply_set;
static int64_t dw_sio_offset;           /* [harness] sio-vclock-offset-ns: Darwin vclock minus AP vclock */
static bool dw_sio_offset_set;
static int64_t dw_sio_last_at;
static GQueue dw_sioq = G_QUEUE_INIT;   /* received XFERs not yet applied, in stamp order */
static QEMUTimer *dw_sio_timer;

static uint8_t dw_link_version(void)
{
    return dw_sio_bapply ? DW_LINK_VERSION_STAMPED : DW_LINK_VERSION;
}

static char *dw_sio_hex(const uint8_t *b, uint32_t n)
{
    GString *g = g_string_sized_new(2 * n + 1);

    for (uint32_t i = 0; i < n; i++) {
        g_string_append_printf(g, "%02x", b[i]);
    }
    return g_string_free(g, false);
}

static void dw_sio_arm(void);
static void dw_sio_apply(DwSioRec *r);

/* Applies the queued frames whose stamp is due by limit, in stamp order. */
static void dw_sio_drain(int64_t limit)
{
    DwSioRec *r;

    while ((r = g_queue_peek_head(&dw_sioq)) && r->stamp <= limit) {
        g_queue_pop_head(&dw_sioq);
        if (!dw.refused) {
            dw_sio_apply(r);
        }
        g_free(r);
    }
    dw_sio_arm();
}

static void dw_sio_fire(void *opaque)
{
    dw_sio_drain(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void dw_sio_arm(void)
{
    DwSioRec *head = g_queue_peek_head(&dw_sioq);

    if (!head) {
        if (dw_sio_timer) {
            timer_del(dw_sio_timer);
        }
        return;
    }
    if (!dw_sio_timer) {
        dw_sio_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dw_sio_fire, NULL);
    }
    timer_mod(dw_sio_timer, head->stamp);
}

/* A resume fires the frames whose stamp is already past (the stop overshoot, plan U notes 2). */
static void dw_sio_vm_change(void *opaque, bool running, RunState state)
{
    if (running) {
        dw_sio_drain(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

/* plan U.1: the frame's effect at its stamp (see the block above); the answer was sent at the XFER. */
static void dw_sio_apply(DwSioRec *r)
{
    uint8_t got[DW_FIFO];
    uint32_t lost = 0, under = 0;
    bool on = mfs5_slave_on();

    if (on != r->on) {
        dw_refuse("sio-stale-answer: XFER seq %u (stamp %" PRId64 " ns) was answered with the slave %s "
                  "and applied with it %s", r->seq, r->stamp, r->on ? "on" : "off", on ? "on" : "off");
        return;
    }
    if (on) {
        for (uint32_t i = 0; i < r->n; i++) {
            if (dw.rx_n < DW_FIFO) {
                dw.rxf[dw.rx_n++] = r->in[i];
            } else {
                lost++;
            }
            if (dw.tx_n) {
                got[i] = dw.txf[0];
                memmove(dw.txf, dw.txf + 1, --dw.tx_n);
            } else {
                got[i] = 0xFF;
                under++;
            }
        }
        if (memcmp(got, r->ans, r->n)) {
            char *want = dw_sio_hex(r->ans, r->n), *have = dw_sio_hex(got, r->n);

            dw_refuse("sio-stale-answer: XFER seq %u (stamp %" PRId64 " ns) answered %s, the TX FIFO "
                      "shifted %s at its stamp (the answer and the applied bytes differ)",
                      r->seq, r->stamp, want, have);
            g_free(want);
            g_free(have);
            return;
        }
    }
    if (lost) {
        dw.io[0x38505] |= 0x08;                  /* SSR ORE [I]: RX genuinely full at the stamp */
        if (dw.ore_xfers++ < DW_LOG_MAX) {
            error_printf("sony-a6700-darwin: mfs5 receive overrun: %u AP bytes dropped, ORE set "
                         "[I] (XFER seq %u, stamp %" PRId64 " ns, icount %" PRId64 ")\n", lost,
                         r->seq, r->stamp, dw_icount());
        }
    }
    if (!on) {
        if (dw.off_xfers++ < DW_LOG_MAX) {
            error_printf("sony-a6700-darwin: SIO slave off: XFER seq %u not delivered, answered with "
                         "0xFF [A] (icount %" PRId64 ")\n", r->seq, dw_icount());
        }
    } else if (under) {
        if (dw.under_xfers++ < DW_LOG_MAX) {
            error_printf("sony-a6700-darwin: mfs5 TX underrun: %u of %u bytes shifted out as 0xFF "
                         "[A] (XFER seq %u, icount %" PRId64 ")\n", under, r->n, r->seq, dw_icount());
        }
    }
    mfs5_update();
    a6700_sio_count_queue(false);
}

/*
 * plan U.1: a stamped XFER from the AP (dw_link_frame).  Darwin must be paused (a running Darwin is a stop), its
 * clock must not be past the stamp by more than the grain, and no earlier frame may still be held.
 */
static void dw_sio_receive(uint32_t seq, int64_t stamp, const uint8_t *in, uint32_t n)
{
    uint8_t body[4 + DW_FIFO];
    DwSioRec *r;
    int64_t at, now;

    if (runstate_is_running()) {
        dw_refuse("sio-unstaggered: XFER seq %u arrived while Darwin runs (the epoch is not staggered, "
                  "plan U.2)", seq);
        return;
    }
    if (!dw_sio_offset_set) {
        dw_refuse("sio-offset-unset: XFER seq %u arrived before sio-vclock-offset-ns was set", seq);
        return;
    }
    if (n > DW_FIFO) {
        dw_refuse("link: stamped XFER of %u bytes exceeds the %u-byte MFS5 FIFO", n, DW_FIFO);
        return;
    }
    at = stamp + dw_sio_offset;
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (now > at + DW_SIO_GRAIN_NS) {
        dw_refuse("sio-unstaggered: XFER seq %u stamp %" PRId64 " ns (Darwin %" PRId64 " ns) is behind "
                  "the paused Darwin clock %" PRId64 " ns", seq, stamp, at, now);
        return;
    }
    if (!g_queue_is_empty(&dw_sioq)) {
        dw_refuse("sio-pending-at-answer: XFER seq %u asks for an answer while an earlier frame is not "
                  "applied (plan U notes 2)", seq);
        return;
    }
    if (at < dw_sio_last_at) {
        dw_refuse("link: XFER seq %u stamp %" PRId64 " ns is before the previous stamp", seq, stamp);
        return;
    }
    r = g_new0(DwSioRec, 1);
    r->stamp = at;
    r->seq = seq;
    r->n = n;
    r->on = mfs5_slave_on();
    memcpy(r->in, in, n);
    for (uint32_t i = 0; i < n; i++) {
        r->ans[i] = (r->on && i < dw.tx_n) ? dw.txf[i] : 0xFF;   /* underrun 0xFF only past the FIFO */
    }
    g_queue_push_tail(&dw_sioq, r);
    dw_sio_last_at = at;
    a6700_sio_count_queue(true);
    stl_le_p(body, seq);
    memcpy(body + 4, r->ans, n);
    dw_link_send(DW_LINK_XFER_RESP, body, 4 + n);
    a6700_sio_count_frame(true);
    dw.xfers++;
    if (dw.xfers <= DW_LOG_MAX || dw.xfers % 100 == 0) {
        error_printf("sony-a6700-darwin: XFER #%" PRIu64 " seq %u, %u bytes, stamp %" PRId64 " ns "
                     "(Darwin %" PRId64 " ns), %s: AP byte0 0x%02x, answer byte0 0x%02x (icount %"
                     PRId64 ")\n", dw.xfers, seq, n, stamp, at, r->on ? "answered" : "slave off",
                     in[0], r->ans[0], dw_icount());
    }
    a6700_timebase_cut(at + A6700_SIO_CUT_NS);   /* plan U.1.2: the AP's cut, in Darwin's clock */
    dw_sio_arm();
}

/*
 * J.1: answer one AP XFER from the slave's current state (see the MFS5 comment above).  Called
 * from the chardev read handler, so it also runs while Darwin is paused at a lockstep boundary.
 * Overrun and underrun are counted; their logs are bounded like the XFER log.
 */
static void dw_serve_xfer(uint32_t seq, const uint8_t *in, uint32_t n)
{
    uint8_t body[DW_LINK_MAX_PAYLOAD];
    bool on = mfs5_slave_on();
    uint32_t under = 0, lost = 0;

    stl_le_p(body, seq);
    for (uint32_t i = 0; i < n; i++) {
        if (!on) {
            body[4 + i] = 0xFF;
            continue;
        }
        if (dw.rx_n < DW_FIFO) {
            dw.rxf[dw.rx_n++] = in[i];
        } else {
            lost++;
        }
        if (dw.tx_n) {
            body[4 + i] = dw.txf[0];
            memmove(dw.txf, dw.txf + 1, --dw.tx_n);
        } else {
            body[4 + i] = 0xFF;
            under++;
        }
    }
    if (lost) {
        dw.io[0x38505] |= 0x08;                  /* SSR ORE [I] */
        if (dw.ore_xfers++ < DW_LOG_MAX) {
            error_printf("sony-a6700-darwin: mfs5 receive overrun: %u AP bytes dropped, ORE set "
                         "[I] (icount %" PRId64 ")\n", lost, dw_icount());
        }
    }
    if (!on) {
        if (dw.off_xfers++ < DW_LOG_MAX) {
            error_printf("sony-a6700-darwin: SIO slave off (SMR 0x%02x SCR 0x%02x): XFER seq %u "
                         "answered with 0xFF, nothing delivered [A] (icount %" PRId64 ")\n",
                         dw.io[0x38500], dw.io[0x38501], seq, dw_icount());
        }
    } else if (under) {
        if (dw.under_xfers++ < DW_LOG_MAX) {
            error_printf("sony-a6700-darwin: mfs5 TX underrun: %u of %u bytes shifted out as 0xFF "
                         "[A] (icount %" PRId64 ")\n", under, n, dw_icount());
        }
    }
    mfs5_update();
    dw.xfers++;
    if (dw.xfers <= DW_LOG_MAX || dw.xfers % 100 == 0) {
        error_printf("sony-a6700-darwin: XFER #%" PRIu64 " seq %u, %u bytes, %s: AP byte0 0x%02x, "
                     "Darwin byte0 0x%02x crc field 0x%04x (icount %" PRId64 ")\n", dw.xfers, seq,
                     n, !on ? "slave off, not delivered" :
                     under ? "received, TX underrun" : "received", in[0], body[4],
                     n == DW_FIFO ? lduw_le_p(body + 4 + 0x7E) : 0, dw_icount());
    }
    dw_link_send(DW_LINK_XFER_RESP, body, 4 + n);
    a6700_sio_count_frame(true);
}

static void mfs5_update(void)
{
    uint8_t scr = dw.io[0x38501];
    bool rdrf = dw.rx_n >= mfs5_trigger();

    qemu_set_irq(dw.nvic[DW_IRQ_MFS5_RX], (scr & 0x10) && rdrf);
    qemu_set_irq(dw.nvic[DW_IRQ_MFS5_TX], (scr & 0x08) && dw.tx_n == 0);
}

static bool mfs5_read(uint32_t off, uint32_t o, unsigned size, uint32_t *v)
{
    if (o == 0x08 && size <= 2) {
        if (dw.rx_n) {
            *v = dw.rxf[0];
            memmove(dw.rxf, dw.rxf + 1, --dw.rx_n);
        } else {
            *v = 0;
            if (!dw.rdr_empty_logged) {
                dw.rdr_empty_logged = true;
                error_printf("sony-a6700-darwin: mfs5 RDR read with an empty receive FIFO "
                             "reads 0 [A] (logged once)\n");
            }
        }
        mfs5_update();
        return true;
    }
    if (o < 0x0A && o + size > 0x08) {
        return false;                      /* TDR/RDR: byte or halfword only */
    }
    *v = 0;
    for (unsigned i = 0; i < size; i++) {
        unsigned r = o + i;
        uint8_t b = dw.io[off + i];

        if (r == 0x05) {
            b = (dw.rx_n >= mfs5_trigger() ? 0x04 : 0) | (dw.tx_n == 0 ? 0x03 : 0) |
                (dw.io[0x38505] & 0x08);            /* ORE [I] */
        } else if (r == 0x18) {
            b = dw.tx_n;
        } else if (r == 0x19) {
            b = dw.rx_n;
        }
        *v |= (uint32_t)b << (8 * i);
    }
    return true;
}

static bool mfs5_write(uint32_t off, uint32_t o, unsigned size, uint32_t val)
{
    static bool enable_logged;

    if (o == 0x08 && size <= 2) {
        if (dw.tx_n >= DW_FIFO) {
            dw_refuse("mfs5: transmit FIFO overflow");
            return true;
        }
        dw.txf[dw.tx_n++] = val;
        mfs5_update();
        return true;
    }
    if (o < 0x0A && o + size > 0x08) {
        return false;                      /* TDR/RDR: byte or halfword only */
    }
    for (unsigned i = 0; i < size; i++) {
        unsigned r = o + i;
        uint8_t b = val >> (8 * i);

        if (r == 0x01) {
            b &= 0x7F;                     /* UPCL reads 0 [I] */
            if (b & 0x04) {
                dw.io[0x38505] &= ~0x08;   /* CRE clears ORE [I] */
            }
            b &= ~0x04;                    /* CRE reads 0 [I] */
        } else if (r == 0x05) {
            continue;                      /* SSR: writes ignored [I]; ORE is cleared by SCR CRE */
        } else if (r == 0x14) {
            if (b & 0x04) {
                dw.tx_n = 0;
            }
            if (b & 0x08) {
                dw.rx_n = 0;
            }
            b &= ~0x0C;
        } else if (r == 0x15 && (b & 1)) {
            dw_refuse("mfs5: FCR1 FSEL = 1 (FIFO2 transmit) is not modelled");
            return true;
        }
        dw.io[off + i] = b;
    }
    mfs5_update();
    if (!enable_logged && mfs5_slave_on()) {
        /* K.2 log: the power word at the first slave enable (the power gate of the owner decision) */
        uint32_t ps = dw_power_state();

        enable_logged = true;
        error_printf("sony-a6700-darwin: mfs5 CSIO slave armed #1 (SMR 0x%02x SCR 0x%02x), power "
                     "state 0x%08x = %u (icount %" PRId64 ")\n", dw.io[0x38500], dw.io[0x38501],
                     ps, ps, dw_icount());
    }
    return true;
}

/* ------------------------------------------------------------------ MFS3: I2C master (E6700011 K.1) */

/*
 * Options (file-scope state, layout-neutral; bool properties of the Darwin machine).
 * darwin-mfs3-i2c [model]: the MFS3 I2C master below; =off keeps the stored-only model (writes
 * stored, nothing completes).  darwin-i2c-0x6b [stand-in]: the slave at DW_I2C_SLAVE; =off makes
 * it NACK like an absent device.  Without the master the stand-in is inert (one log line; an
 * explicit =on refuses).
 */
static bool dw_mfs3_i2c = true;
static bool dw_i2c_0x6b = true;
static bool dw_i2c_0x6b_set;

/*
 * MFS3 0x40038300 [I FM3 MFS I2C public layout], each bit cross-checked against the Darwin I2C
 * driver (init 0xC0C2, start 0xBE92, completion callback 0xBEE4 (set at 0xC026 on the NACK path),
 * IRQ 18 -> 0xC626 -> callback [0x200027AC], timeout 0xACAC / 0xBE21).  Channel table 0x37DE8 [O]: base
 * 0x40038300, rate 400 kHz, IRQ 18, timeout 10000 ticks.
 *
 * Registers: SMR +0x00 (0xC0C2 writes 0x80, I2C mode); IBCR +0x01; IBSR +0x04; SSR +0x05; TDR/RDR
 * +0x08 (halfword writes 0xBED0, read 0xBF78); BGR +0x0C (rate = 40 MHz / (BGR + 1) [I]; 0xC0C2
 * computes BGR = (40 MHz + rate / 2) / rate - 1 [O]); ISBA +0x10 and ISMK +0x11 (slave function:
 * 0xC0EC and 0xC0F0 write 0 and 0xFF; stored, master only; 0xC670 clears ISMK bit 7 [O], not
 * modelled); FCR0 +0x14, FCR1 +0x15, FBYTE1 +0x18, FBYTE2 +0x19 (start 0xBEAE..0xBEC6: FCR0 0,
 * FCR1 0, FCR0 0x0C = flush, FBYTE1 0, FBYTE2 0, FCR0 3 [O]; 0xC040 tests FBYTE1 == 0 [O]).
 *
 * IBCR (+0x01), driver evidence per bit [O]:
 *   MSS 0x80: set with INTE by the start (0xBEDC orr 0x84); cleared by every stop write (0xBF98
 *     bic 0xA0, 0xC036 bic 0xE1, 0xC258 bic 0xC5; each one also sets 0x08).
 *   ACT 0x40: cleared by the start (0xBEA0 bic 0x50) and by every INT acknowledge (0xBF2A bic 0x41,
 *     0xBFD4 bic 0x41, 0xC0AE bic 0x41).  Set by the hardware at START [I]; the driver's ACT = 0
 *     writes are ignored, so ACT is not a driver-owned flag.
 *   ACKE 0x20: set at the start (0xBEA4 orr 0x20); cleared at the stop (0xBF98 bic 0xA0).
 *   WSEL 0x10: cleared at the start (0xBEA0 bic 0x50); stored only.
 *   INTE 0x04: set at the start (0x84); cleared by the completion callback (0xBF0C, 0xBF20 bic 0x0C)
 *     and by the stop write 0xC258.  An IRQ is raised only while INTE is set [I].
 *   0x08: set by every stop write, cleared by the completion callback [O]; its meaning is not
 *     decoded [U]: stored only.
 *   INT 0x01: read by the driver at 0xC006 (and r7, r5, #1); cleared by writing 0 (0xC0AE, 0xBF2A);
 *     set by the hardware after each byte and at STOP [I].
 * IBSR (+0x04):
 *   RACK 0x40, 1 = NACK: read at 0xC002, tested at 0xC016 (set -> result -4) [O]; set by the
 *     hardware after each byte [I].
 *   SPC 0x02: tested at 0xBF00 (completion) and cleared by writing 0 (0xBF04 bic #2) [O]; set by the
 *     hardware at STOP [I].
 *   BB 0x01: not read by the decoded driver code [U]; busy from START to STOP [I, public layout].
 *   0x80: tested at 0xBF62 (receive setup) [U]; not modelled.
 * SSR (+0x05): written 0 at the start (0xBE9A) [O]; bit 2 RDRF (0xBF5A, receive path) and bit 3
 *   error (0xBFBA, result -2) [O] are never set here: no receive path and no error source.
 * Result cell [0x200027A8 + ch * 4] [O]: -1 pending, 0 success (0xBF0C..0xBF1A, SPC seen), -4 NACK
 * (0xC01A), -2 SSR error (0xBFC4), -5 (0xBFB2).
 *
 * Cadence: the TX bytes are queued before the start (0xBECC loop).  START (MSS 0 -> 1 with a queued
 * byte) sets BB and ACT.  Each byte takes 9 bit times [I] (bit = (BGR + 1) / 40 MHz, virtual clock);
 * then INT = 1, IRQ 18 if INTE, with RACK = the slave's answer.  The driver's INT acknowledge (INT
 * written 0, MSS kept) starts the next queued byte [O 0xC0AE].  STOP (MSS 1 -> 0 with BB or ACT)
 * sets BB = 0, ACT = 0, SPC = 1 and INT = 1 [I]; the completion callback reads SPC as success.
 * Open driver question: the stop write 0xC258 clears INTE in the same write.  If the TX success path
 * uses it, the STOP INT raises no IRQ and the completion reaches the driver only through its timeout
 * (0xACAC / 0xBE21, 10000 ticks) [O for the write, U for the path].  The model follows the rule
 * "IRQ only with INTE" and raises nothing the driver did not enable.
 * Fail-closed: a START with no queued byte, an MSS 1 write on an active bus (no repeated START in
 * this model), a read address (R/W bit 1) and any slave other than 0x6B are logged and NACKed;
 * nothing is read back and no completion is invented.
 */
static struct {
    QEMUTimer *byte_timer;
    uint8_t txf[DW_I2C_FIFO];
    unsigned tx_n;
    uint8_t dev;                          /* slave that ACKed the address, 0 = none */
    bool addressed, nack_rest, reg_set;
    uint8_t reg;                          /* 0x6B register pointer */
    uint8_t regs6b[256];                  /* 0x6B stand-in: written registers [A] */
    bool addr_logged[128], rdr_logged;
    unsigned tx_logs, dev_logs;
} dw_i2c;

static void mfs3_irq(void)
{
    uint8_t ibcr = dw.io[0x38301];

    qemu_set_irq(dw.nvic[DW_IRQ_MFS3], (ibcr & 0x04) && (ibcr & 0x01));
}

/* One byte = 9 bit times [I]; one bit = (BGR + 1) / 40 MHz [I], BGR is the halfword at +0x0C. */
static void mfs3_byte_start(void)
{
    uint64_t bit_ns = (uint64_t)(st_get(0x3830C, 2) + 1) * 1000000000u / DW_SYSCLK_HZ;

    timer_mod(dw_i2c.byte_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)(9 * bit_ns));
}

static void mfs3_log_addr(uint8_t wire, const char *what)
{
    unsigned a7 = wire >> 1;

    if (dw_i2c.addr_logged[a7]) {
        return;
    }
    dw_i2c.addr_logged[a7] = true;
    error_printf("sony-a6700-darwin: mfs3 address 0x%02x (wire 0x%02x): %s (icount %" PRId64 ")\n",
                 a7, wire, what, dw_icount());
}

/*
 * The addressed slave's answer to one byte (true = ACK) [A].  The first byte of a transfer is the
 * address: 0x6B (stand-in on) ACKs it; a read (R/W bit 1) and every other address are NACKed.  Then
 * the 0x6B stand-in takes the first data byte as its register pointer and stores the rest with
 * auto-increment.  After a NACK the rest of the transfer is NACKed.
 */
static bool mfs3_slave_answer(uint8_t b)
{
    unsigned a7 = b >> 1;

    if (dw_i2c.nack_rest) {
        return false;
    }
    if (!dw_i2c.addressed) {
        dw_i2c.addressed = true;
        if (b & 1) {
            dw_i2c.nack_rest = true;
            mfs3_log_addr(b, "read transfer not served: NACK [A]");
            return false;
        }
        if (a7 == DW_I2C_SLAVE && dw_i2c_0x6b) {
            dw_i2c.dev = DW_I2C_SLAVE;
            dw_i2c.reg_set = false;
            mfs3_log_addr(b, "0x6B stand-in ACKs the address [A]");
            return true;
        }
        dw_i2c.nack_rest = true;
        mfs3_log_addr(b, "no device at this address: NACK [A]");
        return false;
    }
    if (!dw_i2c.reg_set) {
        dw_i2c.reg = b;
        dw_i2c.reg_set = true;
        return true;
    }
    dw_i2c.regs6b[dw_i2c.reg++] = b;
    if (dw_i2c.dev_logs++ < DW_LOG_MAX) {
        error_printf("sony-a6700-darwin: 0x6B stand-in: reg 0x%02x <- 0x%02x (icount %" PRId64
                     ") [A]\n", dw_i2c.reg - 1, b, dw_icount());
    }
    return true;
}

/* A byte has been shifted out: the slave answers, RACK holds the answer, INT is raised [I]. */
static void mfs3_byte_done(void *opaque)
{
    uint8_t b;
    bool ack;

    if (!(dw.io[0x38301] & 0x40) || !dw_i2c.tx_n) {
        return;
    }
    b = dw_i2c.txf[0];
    memmove(dw_i2c.txf, dw_i2c.txf + 1, --dw_i2c.tx_n);
    ack = mfs3_slave_answer(b);
    dw.io[0x38304] = (dw.io[0x38304] & ~0x40) | (ack ? 0 : 0x40);   /* RACK, 1 = NACK [O 0xC016] */
    dw.io[0x38301] |= 0x01;                                          /* INT [I] */
    mfs3_irq();
}

/* STOP (MSS 1 -> 0 with a transfer active): BB 0, ACT 0, SPC 1, INT 1 [I]; IRQ only with INTE. */
static void mfs3_stop(void)
{
    timer_del(dw_i2c.byte_timer);
    dw_i2c.addressed = false;
    dw_i2c.nack_rest = false;
    dw_i2c.reg_set = false;
    dw_i2c.dev = 0;
    dw.io[0x38301] &= ~0x40;
    dw.io[0x38304] = (dw.io[0x38304] & ~0x01) | 0x02;
    dw.io[0x38301] |= 0x01;
    mfs3_irq();
}

/* START (MSS 0 -> 1): BB 1, ACT 1 [I], then the queued address byte takes 9 bit times. */
static void mfs3_start(void)
{
    if (!dw_i2c.tx_n) {
        if (dw_i2c.tx_logs++ < DW_LOG_MAX) {
            error_printf("sony-a6700-darwin: mfs3 START with an empty TX FIFO: nothing sent "
                         "(fail-closed) (icount %" PRId64 ")\n", dw_icount());
        }
        return;
    }
    dw_i2c.addressed = false;
    dw_i2c.nack_rest = false;
    dw_i2c.reg_set = false;
    dw_i2c.dev = 0;
    dw.io[0x38304] |= 0x01;
    dw.io[0x38301] |= 0x40;
    mfs3_byte_start();
}

static void mfs3_ibcr_write(uint8_t b)
{
    uint8_t old = dw.io[0x38301];
    bool was_mss = old & 0x80, now_mss = b & 0x80;

    /* ACT and INT are hardware-owned: a write cannot set them, a 0 written clears INT [O 0xC0AE] */
    dw.io[0x38301] = (b & ~0x41) | (old & 0x40) | (old & b & 0x01);
    if (now_mss && !was_mss) {
        mfs3_start();
    } else if (!now_mss && was_mss && ((dw.io[0x38304] & 0x01) || (old & 0x40))) {
        mfs3_stop();
    } else if (now_mss && was_mss && (old & 0x40) && dw_i2c.tx_logs++ < DW_LOG_MAX) {
        error_printf("sony-a6700-darwin: mfs3 MSS written 1 on an active bus: no repeated START "
                     "is modelled, ignored [I] (icount %" PRId64 ")\n", dw_icount());
    } else if ((old & 0x01) && !(b & 0x01) && (dw.io[0x38301] & 0x40) && now_mss &&
               !dw_i2c.nack_rest && dw_i2c.tx_n) {
        mfs3_byte_start();              /* INT acknowledged: the next queued byte goes out [O 0xC0AE] */
    }
    mfs3_irq();
}

/* IBSR: SPC is cleared by writing 0 [O 0xBF04]; RACK and BB are hardware-owned [I]. */
static void mfs3_ibsr_write(uint8_t b)
{
    uint8_t old = dw.io[0x38304];

    dw.io[0x38304] = (old & ~0x02) | (old & b & 0x02);
}

static bool mfs3_write(uint32_t off, uint32_t o, unsigned size, uint32_t val)
{
    if (o == 0x08 && size <= 2) {        /* TDR: queue one byte for the transmitter */
        if (dw_i2c.tx_n >= DW_I2C_FIFO) {
            dw_refuse("mfs3: transmit FIFO overflow");
            return true;
        }
        dw_i2c.txf[dw_i2c.tx_n++] = val;
        return true;
    }
    if (o < 0x0A && o + size > 0x08) {
        return false;                    /* TDR: byte or halfword only */
    }
    for (unsigned i = 0; i < size; i++) {
        unsigned r = o + i;
        uint8_t b = val >> (8 * i);

        if (r == 0x01) {
            mfs3_ibcr_write(b);
            continue;
        }
        if (r == 0x04) {
            mfs3_ibsr_write(b);
            continue;
        }
        if (r == 0x14 && (b & 0x0C)) {   /* FCL flushes the transmit FIFO [I] */
            dw_i2c.tx_n = 0;
            b &= ~0x0C;
        }
        dw.io[off + i] = b;
    }
    return true;
}

static bool mfs3_read(uint32_t off, uint32_t o, unsigned size, uint32_t *v)
{
    if (o == 0x08 && size <= 2) {        /* RDR: no receive path (read transfers are NACKed) [A] */
        *v = 0;
        if (!dw_i2c.rdr_logged) {
            dw_i2c.rdr_logged = true;
            error_printf("sony-a6700-darwin: mfs3 RDR read: no receive data is modelled, reads 0 "
                         "[A] (logged once)\n");
        }
        return true;
    }
    if (o < 0x0A && o + size > 0x08) {
        return false;
    }
    *v = st_get(off, size);
    return true;
}

/* ------------------------------------------------------------------ stored blocks with guards */

/*
 * MFS0 0x40038000 (UART, [O harness] SMR 1, SCR 3/0x13, BGR 0x56): stored; transmit data and an
 * interrupt-driven transmitter are not modelled (REFUSE).  MFS3 0x40038300 with darwin-mfs3-i2c=off
 * (the K.1 master is in the MFS3 section above): stored, no bus: the transfer never completes and
 * the firmware's own timeout path runs [A, O harness]; logged once.  DMAC 0x40060000: stored, a
 * channel enable (DMACA bit 31) is a REFUSE.  LVD / deep standby 0x40035000: stored, the deep
 * standby controls (+0x800..+0x813) are logged (the power-off path [O harness]).
 */
static bool guard_write(DwBlock *b, uint32_t off, uint32_t o, unsigned size, uint32_t val)
{
    static bool i2c_logged;

    switch (b->kind) {
    case BK_MFS0:
        if (o <= 0x01 && o + size > 0x01 && ((val >> (8 * (1 - o))) & 0x08)) {
            dw_refuse("mfs0: SCR TIE (interrupt-driven UART transmit) is not modelled");
            return true;
        }
        if (o < 0x0A && o + size > 0x08) {
            dw_refuse("mfs0: UART transmit data 0x%x is not modelled", val);
            return true;
        }
        break;
    case BK_MFS3:
        if (!i2c_logged && o <= 0x01 && o + size > 0x01) {
            i2c_logged = true;
            error_printf("sony-a6700-darwin: mfs3 I2C control write 0x%x: no I2C bus is modelled; "
                         "the transfer never completes [A] (logged once)\n", val);
        }
        break;
    case BK_DMAC:
        if (o >= 0x10 && ((o & 0x0F) + size > 3) && (o & 0x0F) <= 3 &&
            ((val >> (8 * (3 - (o & 0x0F)))) & 0x80)) {
            dw_refuse("dmac: channel %u enable (DMACA 0x%x) is not modelled", (o - 0x10) >> 4, val);
            return true;
        }
        break;
    case BK_LVD:
        if (o >= 0x800 && o < 0x814) {
            error_printf("sony-a6700-darwin: deep-standby control +0x%x <- 0x%x (icount %" PRId64
                         ")\n", o, val, dw_icount());
        }
        break;
    }
    st_put(off, size, val);
    return true;
}

/* ------------------------------------------------------------------ AP link (slave side) */

static void dw_link_send(uint8_t type, const uint8_t *body, uint32_t len)
{
    uint8_t frame[DW_LINK_HDR + DW_LINK_MAX_PAYLOAD];

    if (!dw.linked) {
        dw_refuse("link: reply type 0x%02x without a connected AP", type);
        return;
    }
    frame[0] = DW_LINK_MAGIC;
    frame[1] = type;
    stw_le_p(frame + 2, len);
    memcpy(frame + DW_LINK_HDR, body, len);
    if (qemu_chr_fe_write_all(&dw.chr, frame, DW_LINK_HDR + len) != (int)(DW_LINK_HDR + len)) {
        dw_refuse("link: write of a type 0x%02x frame failed", type);
    }
}

static void dw_link_frame(uint8_t type, const uint8_t *p, uint32_t len)
{
    if (type == DW_LINK_HELLO) {
        uint8_t b[4] = { dw_link_version(), DW_ROLE_DARWIN, 0, 0 };

        if (len != 4 || p[0] != dw_link_version() || p[1] != DW_ROLE_AP) {
            dw_refuse("link: HELLO version/role from the AP side (this side speaks version %u)",
                      dw_link_version());
            return;
        }
        dw_link_send(DW_LINK_HELLO, b, sizeof(b));
        dw.hello_ok = true;
        error_printf("sony-a6700-darwin: AP link open (peer role %u, version %u)\n", p[1], p[0]);
        return;
    }
    if (type == DW_LINK_XFER && dw_sio_bapply) {
        uint32_t hdr = 4 + DW_LINK_STAMP;

        if (!dw.hello_ok || len < hdr + 1 || len - hdr > DW_LINK_MAX_DATA) {
            dw_refuse("link: stamped XFER out of protocol (hello %d, length %u)", dw.hello_ok, len);
            return;
        }
        a6700_sio_count_frame(false);
        dw_sio_receive(ldl_le_p(p), (int64_t)ldq_le_p(p + 4), p + hdr, len - hdr);
        return;
    }
    if (type == DW_LINK_XFER) {
        if (!dw.hello_ok || len < 5 || len - 4 > DW_LINK_MAX_DATA) {
            dw_refuse("link: XFER out of protocol (hello %d, length %u)", dw.hello_ok, len);
            return;
        }
        a6700_sio_count_frame(false);
        dw_serve_xfer(ldl_le_p(p), p + 4, len - 4);
        return;
    }
    if (type == DW_LINK_ERROR) {
        dw_refuse("link: AP side reported: %.*s", (int)len, (const char *)p);
        return;
    }
    dw_refuse("link: unknown frame type 0x%02x", type);
}

static int dw_link_can_read(void *opaque)
{
    return dw.refused ? 0 : (int)(sizeof(dw.rbuf) - dw.rlen);
}

static void dw_link_read(void *opaque, const uint8_t *buf, int size)
{
    memcpy(dw.rbuf + dw.rlen, buf, size);
    dw.rlen += size;
    while (dw.rlen >= DW_LINK_HDR && !dw.refused) {
        uint32_t len = lduw_le_p(dw.rbuf + 2), total = DW_LINK_HDR + len;

        if (dw.rbuf[0] != DW_LINK_MAGIC || len > DW_LINK_MAX_PAYLOAD) {
            dw_refuse("link: bad frame magic 0x%02x or length %u", dw.rbuf[0], len);
            return;
        }
        if (dw.rlen < total) {
            return;
        }
        dw_link_frame(dw.rbuf[1], dw.rbuf + DW_LINK_HDR, len);
        memmove(dw.rbuf, dw.rbuf + total, dw.rlen - total);
        dw.rlen -= total;
    }
}

static void dw_link_event(void *opaque, QEMUChrEvent event)
{
    if (event == CHR_EVENT_OPENED) {
        dw.linked = true;
        error_printf("sony-a6700-darwin: AP connected\n");
    } else if (event == CHR_EVENT_CLOSED) {
        dw.linked = false;
        dw.hello_ok = false;
        dw.rlen = 0;
        error_printf("sony-a6700-darwin: AP disconnected after %" PRIu64 " XFERs\n", dw.xfers);
    }
}

/* ------------------------------------------------------------------ dispatch */

static DwBlock *dw_find(uint32_t off)
{
    for (size_t i = 0; i < ARRAY_SIZE(dw_blocks); i++) {
        DwBlock *b = &dw_blocks[i];

        if (off + DW_IO_BASE >= b->base && off + DW_IO_BASE < b->base + b->size) {
            if (!b->seen) {
                b->seen = true;
                error_printf("sony-a6700-darwin: first access to %s 0x%08x (icount %" PRId64 ")\n",
                             b->name, off + DW_IO_BASE, dw_icount());
            }
            return b;
        }
    }
    return NULL;
}

static uint64_t dw_io_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t off = addr, v = 0;
    DwBlock *b = dw.refused ? NULL : dw_find(off);
    uint32_t o;
    bool ok = true;

    if (dw.refused) {
        return 0;
    }
    if (!b) {
        dw_refuse("read of unmodelled 0x%08x size %u", off + DW_IO_BASE, size);
        return 0;
    }
    o = off + DW_IO_BASE - b->base;
    switch (b->kind) {
    case BK_RAZ:    v = 0; break;
    case BK_CRG:    v = crg_read(off, o, size); break;
    case BK_IRQMON: ok = irqmon_read(off, o, size, &v); break;
    case BK_GPIO:   ok = gpio_read(off, o, size, &v); break;
    case BK_ADC:    ok = adc_read(off, o, size, &v); break;
    case BK_CRC:    ok = crc_read(off, o, size, &v); break;
    case BK_MFS5:   ok = mfs5_read(off, o, size, &v); break;
    case BK_MFS3:
        if (dw_mfs3_i2c) {
            ok = mfs3_read(off, o, size, &v);
        } else {
            v = st_get(off, size);
        }
        break;
    default:        v = st_get(off, size); break;
    }
    if (!ok) {
        dw_refuse("%s: read of +0x%x size %u is not modelled", b->name, o, size);
        return 0;
    }
    return v;
}

static void dw_io_write(void *opaque, hwaddr addr, uint64_t val64, unsigned size)
{
    uint32_t off = addr, val = val64;
    DwBlock *b = dw.refused ? NULL : dw_find(off);
    uint32_t o;
    bool ok = true;

    if (dw.refused) {
        return;
    }
    if (!b) {
        dw_refuse("write 0x%x to unmodelled 0x%08x size %u", val, off + DW_IO_BASE, size);
        return;
    }
    o = off + DW_IO_BASE - b->base;
    switch (b->kind) {
    case BK_RAZ:    ok = false; break;
    case BK_CRG:    ok = !(o < 8 && o + size > 4); if (ok) { st_put(off, size, val); } break;
    case BK_IRQMON: ok = o + size <= 4; if (ok) { st_put(off, size, val); } break;
    case BK_GPIO:   ok = !(o < 0x340 && o + size > 0x300); if (ok) { st_put(off, size, val); }
                    break;
    case BK_ADC:    ok = adc_write(off, o, size, val); break;
    case BK_CRC:    ok = crc_write(off, o, size, val); break;
    case BK_MFS5:   ok = mfs5_write(off, o, size, val); break;
    case BK_MFS3:
        ok = dw_mfs3_i2c ? mfs3_write(off, o, size, val) : guard_write(b, off, o, size, val);
        break;
    case BK_MFS0:
    case BK_DMAC:
    case BK_LVD:    ok = guard_write(b, off, o, size, val); break;
    default:        st_put(off, size, val); break;
    }
    if (!ok) {
        dw_refuse("%s: write 0x%x to +0x%x size %u is not modelled", b->name, val, o, size);
    }
}

static const MemoryRegionOps dw_io_ops = {
    .read = dw_io_read,
    .write = dw_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* Everything outside flash, SRAM, the I/O window and the PPB (the boot block 0x0..0x3FFF too). */
static uint64_t dw_bg_read(void *opaque, hwaddr addr, unsigned size)
{
    dw_refuse("read of unmapped 0x%08" HWADDR_PRIx " size %u", addr, size);
    return 0;
}

static void dw_bg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    dw_refuse("write 0x%" PRIx64 " to unmapped 0x%08" HWADDR_PRIx " size %u", val, addr, size);
}

static const MemoryRegionOps dw_bg_ops = {
    .read = dw_bg_read,
    .write = dw_bg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/*
 * A store to flash while the flash interface is in read mode does not change it [I FM3]; the
 * firmware does this itself: 0x6A78 / 0x6A80 call the NVIC enable helper 0x7470 with -2 (PendSV)
 * and -5 (SVCall), whose address arithmetic wraps to 0x0000E0FC (values 0x40000000, 0x08000000)
 * [O].  Such stores are logged and dropped.  With the flash interface in programming mode
 * (FASZR 0x40000000 = 1, 16-bit [I FM3]) a store is a REFUSE: flash programming is not modelled.
 */
static void dw_flash_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    static unsigned logged;

    if ((dw.io[0x00000] & 3) == 1) {
        dw_refuse("flash write 0x%" PRIx64 " to 0x%08" HWADDR_PRIx " in programming mode "
                  "(not modelled)", val, addr + DW_FLASH_BASE);
        return;
    }
    if (logged++ < DW_LOG_MAX) {
        error_printf("sony-a6700-darwin: store 0x%" PRIx64 " to flash 0x%08" HWADDR_PRIx
                     " in read mode dropped [I] (icount %" PRId64 ")\n", val,
                     addr + DW_FLASH_BASE, dw_icount());
    }
}

static MemoryRegion dw_flash_mr;

static uint64_t dw_flash_read(void *opaque, hwaddr addr, unsigned size)
{
    return ldn_le_p((uint8_t *)memory_region_get_ram_ptr(&dw_flash_mr) + addr, size);
}

static const MemoryRegionOps dw_flash_ops = {
    .read = dw_flash_read,
    .write = dw_flash_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ machine */

static MemoryRegion dw_bg_mr, dw_sram_mr, dw_io_mr;

/*
 * Board inputs (plan T.1; board-power-on=on is the default). The physical inputs of the Darwin
 * power IC at the last real boot: the pin levels are backup-derived [O] (backup 0x510014 of the
 * real camera gives reply +0x18 = 0x4A09); the meaning of P2A (power switch, ON = 0), P63 (AC
 * adapter, 0 = present) and P0D (power-source wait enable) is [I], the other pins are [U].
 * ADC: unit 0 ch 0 = battery, ch 1 = AC adapter voltage [O]; the 12-bit values are [A] until a real
 * value exists (0xB00 battery = owner assumption 2026-12-15). Unit 1 ch 4 is the power-switch ladder
 * (E6700011); its USB/charger meaning is [I].
 */
static bool dw_board_power_on = true;

static const struct DwBoardPin {
    uint8_t port, pin, level;
    const char *label;
} dw_board_pins[] = {
    { 0x2, 0xA, 0, "P2A power switch, ON = 0 [I]" },
    { 0x2, 0xB, 1, "P2B [U]" },
    { 0x3, 0x0, 1, "P30 [U]" },
    { 0x3, 0x3, 0, "P33 [U]" },
    { 0x3, 0x2, 1, "P32 [U]" },
    { 0x3, 0xF, 1, "P3F [U]" },
    { 0x3, 0xD, 1, "P3D [U]" },
    { 0x3, 0xE, 0, "P3E [U]" },
    { 0x6, 0x2, 1, "P62 [U]" },
    { 0x0, 0xD, 1, "P0D power-source wait enable [I]" },
    { 0x6, 0x3, 1, "P63 AC adapter, 1 = none [I]" },
    { 0x5, 0x9, 1, "P59 [U]" },
    { 0x5, 0xD, 0, "P5D [U]" },
    { 0x5, 0xB, 1, "P5B AP XPWR_OFF, high [I]" },
};

static const struct DwBoardAdc {
    uint8_t unit, ch;
    uint16_t val;
    const char *label;
} dw_board_adc[] = {
    { 0, 0, 0xB00, "battery [A]" },
    { 0, 1, 0x000, "AC adapter voltage, none [A]" },
    { 0, 2, 0x800, "unit 0 ch 2 [A, E6700011]" },
    { 0, 3, 0x800, "unit 0 ch 3 [A, E6700011]" },
    { 1, 4, 0xE00, "power-switch ladder [A, E6700011]" },
};

static void dw_pin_set(unsigned port, unsigned pin, unsigned level)
{
    dw.pin_mask[port] |= 1u << pin;
    dw.pin_level[port] = (dw.pin_level[port] & ~(1u << pin)) | (level << pin);
}

/*
 * Board defaults first; darwin-adc and darwin-pins then override per channel and per pin, so an
 * override of one input keeps the others. board-power-on=off gives the values before T.1 instead:
 * P5B high and the battery/ladder values 0x800/0xE00 (regression control).
 */
static void dw_board_inputs(void)
{
    if (dw_board_power_on) {
        for (unsigned i = 0; i < ARRAY_SIZE(dw_board_pins); i++) {
            dw_pin_set(dw_board_pins[i].port, dw_board_pins[i].pin, dw_board_pins[i].level);
        }
        for (unsigned i = 0; i < ARRAY_SIZE(dw_board_adc); i++) {
            dw.adc_val[dw_board_adc[i].unit][dw_board_adc[i].ch] = dw_board_adc[i].val;
        }
    } else {
        dw_pin_set(0x5, 0xB, 1);
        for (unsigned c = 0; c < 4; c++) {
            dw.adc_val[0][c] = 0x800;
        }
        dw.adc_val[1][4] = 0xE00;
    }
}

/* darwin-adc=U.C:V/U.C:V/...  (unit 0|1, channel 0..31, 12-bit value) */
static void dw_parse_adc(const char *s)
{
    char **tok = g_strsplit(s ? s : "", "/", -1);

    for (int i = 0; tok[i]; i++) {
        char *end;
        unsigned long u, c, v;

        if (!*tok[i]) {
            continue;
        }
        u = strtoul(tok[i], &end, 10);
        if (*end != '.') {
            goto bad;
        }
        c = strtoul(end + 1, &end, 10);
        if (*end != ':') {
            goto bad;
        }
        v = strtoul(end + 1, &end, 0);
        if (*end || u > 1 || c > 31 || v > 0xFFF) {
            goto bad;
        }
        dw.adc_val[u][c] = v;
        continue;
bad:
        error_report("darwin-adc: '%s' is not unit.channel:value (unit 0|1, channel 0..31, value "
                     "0..0xFFF), tokens separated by '/'", tok[i]);
        exit(1);
    }
    g_strfreev(tok);
}

/* darwin-pins=P5B:1/P31:0  (FM3 pin name: port hex digit, pin hex digit; level 0|1) */
static void dw_parse_pins(const char *s)
{
    char **tok = g_strsplit(s ? s : "", "/", -1);

    for (int i = 0; tok[i]; i++) {
        const char *t = tok[i];
        int port, pin;

        if (!*t) {
            continue;
        }
        port = g_ascii_xdigit_value(t[1]);
        pin = (t[0] == 'P' && port >= 0) ? g_ascii_xdigit_value(t[2]) : -1;
        if (pin < 0 || t[3] != ':' || (t[4] != '0' && t[4] != '1') || t[5]) {
            error_report("darwin-pins: '%s' is not P<port><pin>:<0|1> (hex digits, e.g. P5B:1), "
                         "tokens separated by '/'", t);
            exit(1);
        }
        dw_pin_set(port, pin, t[4] - '0');
    }
    g_strfreev(tok);
}

static void sony_a6700_darwin_init(MachineState *machine)
{
    SonyA6700DarwinState *ms = (SonyA6700DarwinState *)machine;
    MemoryRegion *sysmem = get_system_memory();
    DeviceState *armv7m, *dtim;
    Clock *sysclk;
    g_autofree char *img = NULL;
    gsize len = 0;
    GError *gerr = NULL;
    uint8_t *flash;

    if (!ms->image || !*ms->image) {
        error_report("sony-a6700-darwin: darwin-image=<darwin_core.bin> is required");
        exit(1);
    }
    if (!g_file_get_contents(ms->image, &img, &len, &gerr)) {
        error_report("darwin-image=%s: %s", ms->image, gerr->message);
        exit(1);
    }
    if (len != DW_IMAGE_SIZE || ldl_le_p(img) != 0x200026D0 || ldl_le_p(img + 4) != 0x45ED) {
        error_report("darwin-image=%s: not darwin_core.bin (%zu bytes, SP 0x%08x, reset 0x%08x; "
                     "expected 0x%x bytes, 0x200026D0, 0x000045ED)", ms->image, (size_t)len,
                     len >= 8 ? ldl_le_p(img) : 0, len >= 8 ? ldl_le_p(img + 4) : 0,
                     DW_IMAGE_SIZE);
        exit(1);
    }
    memset(dw.adc_val, 0xFF, sizeof(dw.adc_val));             /* -1: no value given */
    dw_board_inputs();                                         /* T.1: board defaults first */
    dw_parse_adc(ms->adc);
    dw_parse_pins(ms->pins);
    st_put(0x39004, 4, 0xFFFFFFFF);                            /* CRCINIT reset [I] */
    dw.crc = 0xFFFF;

    memory_region_init_io(&dw_bg_mr, NULL, &dw_bg_ops, NULL, "darwin.unmapped", 0x100000000ULL);
    memory_region_add_subregion_overlap(sysmem, 0, &dw_bg_mr, -1000);
    memory_region_init_rom_device(&dw_flash_mr, NULL, &dw_flash_ops, NULL, "darwin.flash",
                                  DW_FLASH_END - DW_FLASH_BASE, &error_fatal);
    flash = memory_region_get_ram_ptr(&dw_flash_mr);
    memset(flash, 0xFF, DW_FLASH_END - DW_FLASH_BASE);         /* erased flash [A] */
    memcpy(flash + (DW_IMAGE_BASE - DW_FLASH_BASE), img, len);
    memory_region_add_subregion(sysmem, DW_FLASH_BASE, &dw_flash_mr);
    memory_region_init_ram(&dw_sram_mr, NULL, "darwin.sram", DW_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, DW_SRAM_BASE, &dw_sram_mr);
    memory_region_init_io(&dw_io_mr, NULL, &dw_io_ops, NULL, "darwin.io", DW_IO_SIZE);
    memory_region_add_subregion(sysmem, DW_IO_BASE, &dw_io_mr);

    sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(sysclk, DW_SYSCLK_HZ);
    armv7m = qdev_new(TYPE_ARMV7M);
    object_property_add_child(OBJECT(machine), "armv7m", OBJECT(armv7m));
    qdev_prop_set_uint32(armv7m, "num-irq", DW_NUM_IRQ);
    qdev_prop_set_uint8(armv7m, "num-prio-bits", 4);          /* [I] FM3 */
    qdev_prop_set_string(armv7m, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m3"));
    qdev_prop_set_bit(armv7m, "enable-bitband", true);        /* [O harness] GPIO/ADC/DMAC */
    qdev_prop_set_uint32(armv7m, "init-nsvtor", DW_IMAGE_BASE);
    qdev_prop_set_uint32(armv7m, "init-svtor", DW_IMAGE_BASE);
    qdev_connect_clock_in(armv7m, "cpuclk", sysclk);
    object_property_set_link(OBJECT(armv7m), "memory", OBJECT(sysmem), &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(armv7m), &error_fatal);
    for (int i = 0; i < DW_NUM_IRQ; i++) {
        dw.nvic[i] = qdev_get_gpio_in(armv7m, i);
    }

    /* dual timer 0x40015000: SP804 layout [I], 5 MHz [I], one interrupt NVIC 14 [O] */
    dtim = qdev_new("sp804");
    qdev_prop_set_uint32(dtim, "freq0", DW_TIMER_HZ);
    qdev_prop_set_uint32(dtim, "freq1", DW_TIMER_HZ);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dtim), &error_fatal);
    memory_region_add_subregion_overlap(sysmem, 0x40015000,
                                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dtim), 0), 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(dtim), 0, dw.nvic[DW_IRQ_DTIM]);

    if (dw_sio_bapply && !(ms->link && *ms->link && ms->tb.quantum_ns)) {
        if (dw_sio_bapply_set) {
            error_report("sio-boundary-apply=on needs darwin-link and timebase-quantum-ns (plan U.1)");
            exit(1);
        }
        dw_sio_bapply = false;
        error_printf("sony-a6700-darwin: default-on options inert (prerequisite absent, not set "
                     "explicitly): sio-boundary-apply\n");
    }
    a6700_sio_set_boundary_apply(dw_sio_bapply);   /* plan U.1: HELLO version 2 and the stamped XFER */
    if (dw_sio_bapply) {
        qemu_add_vm_change_state_handler(dw_sio_vm_change, NULL);
    }
    if (ms->link && *ms->link) {
        Chardev *chr = qemu_chr_find(ms->link);

        if (!chr) {
            error_report("darwin-link=%s: no chardev with that id (add -chardev ...,id=%s)",
                         ms->link, ms->link);
            exit(1);
        }
        qemu_chr_fe_init(&dw.chr, chr, &error_fatal);
        qemu_chr_fe_set_handlers(&dw.chr, dw_link_can_read, dw_link_read, dw_link_event, NULL,
                                 NULL, NULL, true);
    }
    if (dw_mfs3_i2c) {
        dw_i2c.byte_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mfs3_byte_done, NULL);
    } else if (dw_i2c_0x6b) {
        if (dw_i2c_0x6b_set) {
            error_report("darwin-i2c-0x6b=on requires darwin-mfs3-i2c=on (no I2C master to answer)");
            exit(1);
        }
        error_printf("sony-a6700-darwin: darwin-i2c-0x6b stand-in inert (darwin-mfs3-i2c=off) [A]\n");
    }
    error_setg(&dw.blocker, "sony-a6700-darwin: the peripheral and link state is not migrated");
    migrate_add_blocker(&dw.blocker, &error_fatal);
    error_printf("sony-a6700-darwin: darwin_core.bin (%zu bytes) at 0x%x, VTOR 0x%x, SYSCLK %u Hz, "
                 "dual timer %u Hz; board-power-on %s; link '%s', adc '%s', pins '%s' (E6700011)\n",
                 (size_t)len, DW_IMAGE_BASE, DW_IMAGE_BASE, DW_SYSCLK_HZ, DW_TIMER_HZ,
                 dw_board_power_on ? "on" : "off", ms->link ? ms->link : "",
                 ms->adc ? ms->adc : "", ms->pins ? ms->pins : "");
    a6700_timebase_start(&ms->tb, "sony-a6700-darwin");
}

#define DW_STR_PROP(field)                                                              \
static char *dw_get_##field(Object *obj, Error **errp)                                  \
{                                                                                       \
    SonyA6700DarwinState *s = (SonyA6700DarwinState *)obj;                              \
    return g_strdup(s->field ? s->field : "");                                          \
}                                                                                       \
static void dw_set_##field(Object *obj, const char *value, Error **errp)                \
{                                                                                       \
    SonyA6700DarwinState *s = (SonyA6700DarwinState *)obj;                              \
    g_free(s->field);                                                                   \
    s->field = g_strdup(value ? value : "");                                            \
}
DW_STR_PROP(image)
DW_STR_PROP(link)
DW_STR_PROP(adc)
DW_STR_PROP(pins)
#undef DW_STR_PROP

static bool dw_get_mfs3_i2c(Object *obj, Error **errp)
{
    return dw_mfs3_i2c;
}

static void dw_set_mfs3_i2c(Object *obj, bool value, Error **errp)
{
    dw_mfs3_i2c = value;
}

static bool dw_get_i2c_0x6b(Object *obj, Error **errp)
{
    return dw_i2c_0x6b;
}

static void dw_set_i2c_0x6b(Object *obj, bool value, Error **errp)
{
    dw_i2c_0x6b = value;
    dw_i2c_0x6b_set = true;
}

static bool dw_get_sio_boundary_apply(Object *obj, Error **errp)
{
    return dw_sio_bapply;
}

static void dw_set_sio_boundary_apply(Object *obj, bool value, Error **errp)
{
    dw_sio_bapply = value;
    dw_sio_bapply_set = true;
}

/*
 * plan U.2: Darwin's clock minus the AP's at the same instant (the launcher's phase-1 offset, 112000000 ns).
 * Set only while paused, before the first stamped XFER; a running Darwin refuses.
 */
static void dw_get_sio_offset(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    int64_t val = dw_sio_offset;

    visit_type_int(v, name, &val, errp);
}

static void dw_set_sio_offset(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    int64_t val;

    if (!visit_type_int(v, name, &val, errp)) {
        return;
    }
    if (runstate_is_running()) {
        error_setg(errp, "sio-vclock-offset-ns: refused while the VM runs (set it while paused)");
        return;
    }
    dw_sio_offset = val;
    dw_sio_offset_set = true;
}

static bool dw_get_board_power_on(Object *obj, Error **errp)
{
    return dw_board_power_on;
}

static void dw_set_board_power_on(Object *obj, bool value, Error **errp)
{
    dw_board_power_on = value;
}

/*
 * J.3: the lockstep boundary sample (a6700-timebase.h), the same JSON as the AP and CP machines.
 * Darwin has no cp-link, so "link" is null.  Read-only: no setter, not in the snapshot layout.
 * K.2: Darwin appends "power_gate" here, not in the shared builder (AP and CP do not carry it).
 * "state" is the firmware's own power state word (SRAM 0x200026D4, [O]); "seton" is state >= 1,
 * the gate of the owner decision [A]: the firmware's Seton stands in for the unknown supply enable.
 */
static char *dw_get_timebase_boundary(Object *obj, Error **errp)
{
    char *base = a6700_timebase_boundary_json(NULL);
    uint32_t st = dw_power_state();
    char *out;

    base[strlen(base) - 1] = '\0';          /* drop the closing brace of the shared object */
    out = g_strdup_printf("%s,\"power_gate\":{\"state\":%u,\"seton\":%s}}", base, st,
                          st >= 1 ? "true" : "false");
    g_free(base);
    return out;
}

A6700_TIMEBASE_DEFINE_PROPS(sony_a6700_darwin, SonyA6700DarwinState)

static void sony_a6700_darwin_class_init(ObjectClass *oc, A6700_CLASS_DATA *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m3"), NULL };

    mc->desc = "Sony ILCE-6700 Darwin sub-MCU (Cortex-M3, darwin_core.bin) research machine";
    mc->init = sony_a6700_darwin_init;
    mc->max_cpus = 1;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m3");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 0;
    mc->no_cdrom = true;
    mc->no_floppy = true;
    mc->no_parallel = true;

    object_class_property_add_str(oc, "darwin-image", dw_get_image, dw_set_image);
    object_class_property_set_description(oc, "darwin-image",
                                          "[param] E6700011: darwin_core.bin (0x38320 bytes), "
                                          "mapped at its link base 0x4200 (required)");
    object_class_property_add_str(oc, "darwin-link", dw_get_link, dw_set_link);
    object_class_property_set_description(oc, "darwin-link",
                                          "[harness] E6700011: chardev id of the AP<->Darwin SIO "
                                          "link (default: empty/off); the AP's sony-a6700 "
                                          "darwin-link is the master. Blocks snapshots");
    object_class_property_add_bool(oc, "board-power-on", dw_get_board_power_on, dw_set_board_power_on);
    object_class_property_set_description(oc, "board-power-on",
                                          "[model] E6700011 T.1: physical board inputs of the last "
                                          "real boot (power switch ON, battery and adapter ADC, pin "
                                          "levels; default on, =off: the values before T.1)");
    object_class_property_add_str(oc, "darwin-adc", dw_get_adc, dw_set_adc);
    object_class_property_set_description(oc, "darwin-adc",
                                          "[param] E6700011: ADC inputs unit.channel:value "
                                          "(12-bit) separated by '/', overriding the board "
                                          "inputs per channel (a conversion without a value "
                                          "refuses) [A]");
    object_class_property_add_str(oc, "darwin-pins", dw_get_pins, dw_set_pins);
    object_class_property_set_description(oc, "darwin-pins",
                                          "[param] E6700011: input pin levels P<port><pin>:<0|1> "
                                          "separated by '/', overriding the board inputs per pin "
                                          "(P5B:1 = AP XPWR_OFF high [I])");
    object_class_property_add_bool(oc, "darwin-mfs3-i2c", dw_get_mfs3_i2c, dw_set_mfs3_i2c);
    object_class_property_set_description(oc, "darwin-mfs3-i2c",
                                          "[model] E6700011 K.1: Darwin MFS3 I2C master, register "
                                          "model decoded from the Darwin driver (default: on, "
                                          "=off: writes stored, no bus)");
    object_class_property_add_bool(oc, "darwin-i2c-0x6b", dw_get_i2c_0x6b, dw_set_i2c_0x6b);
    object_class_property_set_description(oc, "darwin-i2c-0x6b",
                                          "[stand-in] E6700011 K.1: I2C slave 0x6B stand-in, ACKs "
                                          "writes and stores registers (default: on, needs "
                                          "darwin-mfs3-i2c; =off: NACK like an absent device) [A]");
    object_class_property_add_bool(oc, "sio-boundary-apply", dw_get_sio_boundary_apply,
                                   dw_set_sio_boundary_apply);
    object_class_property_set_description(oc, "sio-boundary-apply",
                                          "[model] plan U.1 (paused-time SIO link): the AP's XFER is "
                                          "stamped (HELLO version 2), answered from the paused TX FIFO and "
                                          "applied at its stamp; needs darwin-link and timebase-quantum-ns "
                                          "(a defaulted option is dropped with one line otherwise); default: "
                                          "on; =off is the on-arrival link");
    object_class_property_add(oc, "sio-vclock-offset-ns", "int", dw_get_sio_offset, dw_set_sio_offset,
                              NULL, NULL);
    object_class_property_set_description(oc, "sio-vclock-offset-ns",
                                          "[harness] plan U.2: Darwin vclock minus the AP vclock at the same "
                                          "instant (the launcher sets it while paused, from the phase-1 "
                                          "gate); needed before the first stamped XFER");
    object_class_property_add_str(oc, "timebase-boundary", dw_get_timebase_boundary, NULL);
    object_class_property_set_description(oc, "timebase-boundary",
                                          "[harness] Read-only JSON (E9880, J.3): run state, "
                                          "vclock-ns, icount, spi0 and sio frame counts, the "
                                          "lockstep boundary sample; K.2 adds power_gate");
    sony_a6700_darwin_tb_class_props(oc);
}

static const TypeInfo sony_a6700_darwin_machine_type = {
    .name          = TYPE_SONY_A6700_DARWIN_MACHINE,
    .parent        = TYPE_MACHINE,
    .instance_size = sizeof(SonyA6700DarwinState),
    .class_init    = sony_a6700_darwin_class_init,
    .interfaces    = A6700_MACHINE_INTERFACES,
};

static void sony_a6700_darwin_register(void)
{
    type_register_static(&sony_a6700_darwin_machine_type);
}

type_init(sony_a6700_darwin_register)
