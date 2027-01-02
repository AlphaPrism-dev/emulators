/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 CP (sony-a6700-cp) GPE (cpgpe / CGL library) register blocks: FIFO accounting
 * (E9502, contract E9495 + E9206) and, opt-in, the sync completion contract (E9503).
 *
 * Opt-in device of the sony-a6700-cp machine (property `cp-gpe=fifo` or `cp-gpe=sync`, default
 * `off`; with it off nothing here exists and 0xF5500000..0xF551FFFF stays in the cp.unmapped
 * catch-all).  `fifo` is the E9502 behaviour, unchanged.  `sync` = `fifo` + the device property
 * `sync=on` (section "Sync completion" below).
 * Labels: [O] observed in code, [I] inference, [A] assumption, [U] unknown.
 *
 *   unit 0  0xF5500000, unit 1  0xF5510000 [O cpapp-b.bin FUN_00BD7D4E, the only writer of the
 *           base table 0x01A6A398]; 4 KiB each [A]; the highest offset the CP library uses is
 *           +0x2E8 (FUN_00BD694C / FUN_00BD67C4) [O]
 *   +0x000  read: C-FIFO free-entry count = depth - (C-FIFO 0 fill + C-FIFO 1 fill) [O FUN_00BD7C02
 *           / FUN_00BD7BE2 read one count for both FIFOs, as libgpe cglWaitCFifoAvailableMC
 *           0x13f44 on the AP, E9206]; write: C-FIFO 0 data port [O FUN_00BD7C4E]
 *   +0x120  write: C-FIFO 1 data port [O FUN_00BD7C4E]
 *   +0x060  read: S-FIFO free count = depth - S-FIFO fill [O FUN_00BD7E2E]; write: S-FIFO data port
 *   other   plain storage: reads return the last written value (reset 0)
 *
 * Depth 64 and the 1000 ns drain latency are the E9206 assumptions [A]: 64 is the smallest power of
 * two above the derived lower bound 60 (FUN_00BD7616 waits for chunks of up to 0x3C words), and the
 * drain is a fixed virtual-clock latency, not a timing model.
 *
 * `fifo` (sync=off): no command is interpreted or executed, no pixel is written, no status or
 * interrupt bit is produced.  Every accepted word is logged as queued and every drain as "NOT
 * executed, no completion".  A write into a full FIFO is logged and dropped (no completion either).
 *
 * Sync completion (`sync`, E9503).  Static contract, cpapp-b.bin [O static unless labelled]:
 *   - PE-unit sync FUN_00BD7990 (FIFO 0): FUN_00BD7F40(unit, 0x01000000) = enable cache
 *     0x019CC49C[unit] |= bit, write +0x10 (clear) and +0x0C (enable); then the C-FIFO packet
 *     0x48000001, 0x00000001 (PE[0] <- 1), optional 0xDECAFACE; then FUN_00BD7EC6 = C-FIFO drain
 *     wait (FUN_00BD7678) and wai_flg(0x4D + 2 * unit, enable cache, OR) [I name].  FIFO 1 uses
 *     +0x100/+0x104 and flag 0x4E/0x50 (FUN_00BD7592).
 *   - SP sync FUN_00BD7B42 (S-FIFO): SP write 0xB000 | (reg << 16) [+ count - 1, E9206 format]
 *     and one data word, optional 0xDECAFACE, then FUN_00BD7F40(unit, 0x10000000) - the SAME
 *     bank-0 registers +0x0C/+0x10 and flag 0x4D as the PE sync, not +0x100/+0x108 - then the
 *     S-FIFO word 0xD000 (FUN_00BD7A12), optional terminator, FUN_00BD7EC6.
 *   - ISR INTID 0x7B (0x00BD725C; INTNO entry 0x00E8C298): r1 = status +0x14, r5 = enable +0x0C;
 *     if status != 0: set_flg(0x4D, status) [I name, 0x005DD6B4]; r6 = enable & status; if r6 has
 *     bit 0x800, enable &= ~0x800; if r6 has any of 0x01111000, enable &= 0xFEEEEFFF; then
 *     +0x10 <- r6.  INTID 0x7C (0x00BD72A4): +0x100/+0x108/+0x104, flag 0x4E, plus bit
 *     0x40000000.  INTID 0x7D/0x7E: the same for unit 1 (0xF551....), flags 0x4F/0x50.
 *     So unit u, status bank c (c = 0: +0x0C/+0x10/+0x14, c = 1: +0x100/+0x104/+0x108) drives
 *     INTID 0x7B + 2u + c = GIC input line 0x5B + 2u + c (SPI = INTID - 32, as for every other
 *     CP device) [I].  The words +0x04/+0x08 of the INTNO entries (1,1 for 0x7B; 2,2 for the
 *     other three) are [U] (possibly a target-CPU mask).
 *   Model (only for syncs the guest actually sent):
 *   - Words stay queued as in `fifo`; at the drain each C-FIFO stream is parsed in order as
 *     header 0x48000000 | (reg << 12) | count, count data words, optional 0xDECAFACE.  Only the
 *     exact packet reg 0, count 1, data 1 (PE[0] <- 1) completes: status bank c |= 0x01000000,
 *     c = the C-FIFO index (0 for +0x0, 1 for +0x120).  Every other packet is counted and
 *     logged as NOT executed; a word that is not a header where one is expected is logged as
 *     NOT executed and skipped.
 *   - The S-FIFO stream is parsed as 0xB000 | (reg << 16) | (count - 1) + count data words (NOT
 *     executed), optional 0xDECAFACE, and the sync word 0xD000, which sets status bank 0
 *     |= 0x10000000.  Any other S-FIFO word is logged as NOT executed.
 *   - +0x14 / +0x108 read the status banks; writes to them are ignored and logged (read-only
 *     [A]).  +0x10 / +0x104 are write-1-to-clear on bank 0 / 1 (the ISR writes enable & status
 *     there) and also keep the written value for readback [A].  +0x0C / +0x100 are the enables
 *     (plain storage).
 *   - IRQ line of bank c = (status_c & enable_c) != 0, re-evaluated after every completion and
 *     every write to +0x0C/+0x10/+0x100/+0x104.  Level-sensitive [I]: the handler removes the
 *     source itself before it returns (drops the fired enable bits and writes enable & status to
 *     the clear register), which is the level pattern; with an edge configuration the GIC still
 *     sees one rising edge per completion.  Active-high [A].
 *   - Completion time = the drain time (1000 ns after the first queued word) [A]: the library's
 *     own wait (FUN_00BD7EC6) first waits for the C-FIFO to drain, then for the flag.
 *   NOT modelled by the FIFO ports: no PE or SP register value is applied there, no pixel is
 *   written, no other status bit (0x800, 0x1000, 0x10000, 0x100000, 0x40000000) is produced.
 *
 * CMF command ring (`sync`): the path the CP's OSD composition uses [O run ap-lv3: ring and
 * command words in CP DRAM]. +0x70 ring address, +0x74 entries - 1, +0x80 bit 0 enable, +0x78
 * write = one kick, read = entries not consumed (0 here). Entry = {0x40000000 | (words - 1),
 * address >> 2}; a command is a list of register-set packets (cpgpe_cmf_run). Draws are CME
 * fill16 / blit16 with the blend registers (cpgpe_draw), RGBA4444 [I, as the AP GPE], on CP
 * physical addresses in RAM only. Register and blend meanings are those decoded for the AP
 * (E9445) [I for the CP]. Commands run inside the kick write [A: no execution time]. Anything
 * else is refused and writes nothing.
 *
 * This is the CP twin of the AP model's default (FIFO-only) path, A6700Gpe in
 * hw/arm/sony-a6700.c.  It is a separate device because the AP struct carries the AP-only
 * execute/draw/scanout/IRQ state and is static to the AP machine file; sharing it would change
 * the AP file.
 */

#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "qemu/bswap.h"
#include "../arm/a6700-ckpt.h"    /* state sections and arena of the boot checkpoint: after the QEMU headers */

#define TYPE_A6700_CPGPE "a6700-cpgpe"
OBJECT_DECLARE_SIMPLE_TYPE(A6700CpGpeState, A6700_CPGPE)

#define CPGPE_UNITS     2
#define CPGPE_SIZE      0x1000      /* [A] one page; the library's highest offset is +0x2E8 */
#define CPGPE_DEPTH     64          /* [A] E9206: >= 60 (0x3C-word chunks) */
#define CPGPE_DRAIN_NS  1000        /* [A] E9206: fixed drain latency, not a timing model */
#define CPGPE_MAX_LOGS  2048        /* stderr lines per device; qemu_log (-d unimp) is unbounded */
#define CPGPE_INTID0    0x7B        /* [O] INTNO entry 0x00E8C298; unit u bank c = 0x7B + 2u + c */
#define CPGPE_PE_SYNC   0x01000000u /* [O] FUN_00BD7990 -> FUN_00BD7F40 */
#define CPGPE_SP_SYNC   0x10000000u /* [O] FUN_00BD7B42 -> FUN_00BD7F40 */
#define CPGPE_TERM      0xDECAFACEu
#define CPGPE_SP_WRITE  0xB000u     /* SP register write, (count - 1) in bits 3:0 [O E9206 format] */
#define CPGPE_SP_SYNCW  0xD000u     /* [O] FUN_00BD7B42 -> FUN_00BD7A12(unit, 0xD000) */
#define CPGPE_PE_REGS   0x1000      /* [A] register number space of the 0xE000 packets */

typedef struct A6700CpGpeUnit {
    MemoryRegion mr;
    struct A6700CpGpeState *s;
    unsigned n;
    QEMUTimer *drain;
    uint32_t cfill[2];              /* C-FIFO 0/1 words accepted and not yet drained */
    uint32_t sfill;                 /* S-FIFO words accepted and not yet drained */
    uint32_t r[CPGPE_SIZE / 4];     /* plain storage for every other offset */
    uint64_t words;                 /* words accepted (all ports) */
    uint64_t drained;               /* words drained, NOT executed */
    uint64_t dropped;               /* words written into a full FIFO */
    /* sync=on only (E9503); kept in a vmstate subsection so `fifo` snapshots are unchanged */
    uint32_t cword[2][CPGPE_DEPTH]; /* queued C-FIFO 0/1 words, in order */
    uint32_t sword[CPGPE_DEPTH];    /* queued S-FIFO words, in order */
    bool in_packet[2];              /* C-FIFO parser, per FIFO */
    uint32_t preg[2], pcount[2], prem[2];
    bool psync[2];                  /* current packet is exactly PE[0] <- 1 so far */
    uint32_t srem;                  /* S-FIFO SP data words left */
    uint32_t status[2];             /* bank 0 = +0x14, bank 1 = +0x108 */
    bool line[2];
    uint64_t pe_syncs[2], sp_syncs, not_executed, unknown;
    qemu_irq irq[2];                /* INTID 0x7B + 2n + bank */
    /* CMF command ring (sync=on); subsection sent only while a ring is enabled */
    uint32_t pe[CPGPE_PE_REGS];     /* PE registers written by ring commands */
    uint32_t cmf_tail;              /* next ring entry */
    uint64_t draws;
} A6700CpGpeUnit;

struct A6700CpGpeState {
    SysBusDevice parent_obj;
    A6700CpGpeUnit unit[CPGPE_UNITS];
    uint32_t log_count;
    bool sync;                      /* property "sync" (cp-gpe=sync), default off */
};

static void G_GNUC_PRINTF(2, 3) cpgpe_log(A6700CpGpeState *s, const char *fmt, ...)
{
    va_list ap;
    char *msg;

    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    qemu_log_mask(LOG_UNIMP, "a6700-cpgpe: %s", msg);
    if (s->log_count < CPGPE_MAX_LOGS) {
        error_printf("a6700-cpgpe: %s", msg);
        if (++s->log_count == CPGPE_MAX_LOGS) {
            error_printf("a6700-cpgpe: log cap %u reached, further lines only under -d unimp\n",
                         CPGPE_MAX_LOGS);
        }
    }
    g_free(msg);
}

static uint32_t cpgpe_cfree(A6700CpGpeUnit *u)
{
    return CPGPE_DEPTH - (u->cfill[0] + u->cfill[1]);
}

/* sync=on: line of bank c = (status_c & enable_c) != 0, level [I], active-high [A] */
static void cpgpe_update(A6700CpGpeUnit *u)
{
    for (unsigned c = 0; c < 2; c++) {
        uint32_t en = u->r[(c ? 0x100 : 0x0C) >> 2];
        bool l = (u->status[c] & en) != 0;

        if (l != u->line[c]) {
            u->line[c] = l;
            cpgpe_log(u->s, "unit %u bank %u INTID 0x%x (GIC input %u) line %u "
                      "(status 0x%08x, enable 0x%08x)\n", u->n, c,
                      CPGPE_INTID0 + 2 * u->n + c, CPGPE_INTID0 + 2 * u->n + c - 32, l,
                      u->status[c], en);
            qemu_set_irq(u->irq[c], l);
        }
    }
}

/* ---- CMF command ring (sync=on) ------------------------------------------------------ */

static bool cpgpe_is_ram(hwaddr pa, hwaddr n)
{
    hwaddr xlat, len = n;
    MemoryRegion *mr;

    mr = address_space_translate(&address_space_memory, pa, &xlat, &len, false,
                                 MEMTXATTRS_UNSPECIFIED);
    return memory_region_is_ram(mr) && !memory_region_is_rom(mr) &&
           !memory_region_is_romd(mr) && len >= n;
}

/* All n bytes at pa are RAM, then moved; false = nothing moved. */
static bool cpgpe_mem(hwaddr pa, void *buf, size_t n, bool write)
{
    return cpgpe_is_ram(pa, n) &&
           address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED, buf, n,
                            write) == MEMTX_OK;
}

static int cpgpe_factor(unsigned code, unsigned sa, const uint32_t *pe)
{
    switch (code) {
    case 0:
        return 0;
    case 1:
        return 255;
    case 4:
        return sa;
    case 5:
        return 255 - sa;
    case 8:
        return pe[0xB04] & 0xFF;
    case 9:
        return 255 - (pe[0xB05] & 0xFF);
    }
    return -1;
}

/* RGBA4444 source over destination with the blend registers 0xB01..0xB06. */
static uint16_t cpgpe_blend(const uint32_t *pe, uint16_t src, uint16_t dst)
{
    uint32_t fac = pe[0xB02];
    unsigned sc[4], dc[4], v, k, sa;
    int f[4];

    for (k = 0; k < 4; k++) {
        sc[k] = ((src >> (12 - 4 * k)) & 0xF) * 0x11;
        dc[k] = ((dst >> (12 - 4 * k)) & 0xF) * 0x11;
    }
    sa = sc[3];
    if (pe[0xB01] & 2) {
        sa = (sa * (pe[0xB06] & 0xFF) + 127) / 255;
    }
    for (k = 0; k < 4; k++) {
        f[k] = cpgpe_factor((fac >> (8 * k)) & 0xFF, sa, pe);
    }
    for (k = 0; k < 3; k++) {
        v = (sc[k] * f[2] + dc[k] * f[3] + 127) / 255;
        dc[k] = MIN(v, 255);
    }
    v = (sa * f[0] + dc[3] * f[1] + 127) / 255;
    dc[3] = MIN(v, 255);
    return (dc[0] >> 4) << 12 | (dc[1] >> 4) << 8 | (dc[2] >> 4) << 4 | (dc[3] >> 4);
}

/*
 * CME draw, started by PE[0xB00] <- 1: op PE[0xB10] 0xE1 fill16 (colour 0xB07, no blend) or
 * 0x03 blit16 (source 0xB11; blend mode 0xB01 0/1/3), destination 0xB12, size 0xB13 =
 * (w - 1) | (h - 1) << 16, pads 0xB14 = dst << 16 | src. Anything else writes nothing.
 * false = the draw was refused or failed.
 */
static bool cpgpe_draw(A6700CpGpeUnit *u)
{
    const uint32_t *pe = u->pe;
    uint32_t op = pe[0xB10] & 0xFF, mode = pe[0xB01];
    uint32_t w = (pe[0xB13] & 0xFFFF) + 1, h = (pe[0xB13] >> 16) + 1;
    uint32_t dstride = (pe[0xB14] >> 16) + w, sstride = (pe[0xB14] & 0xFFFF) + w;
    uint32_t dst = pe[0xB12], src = pe[0xB11];
    g_autofree uint16_t *drow = NULL;
    g_autofree uint16_t *srow = NULL;
    bool ok;

    ok = (op == 0xE1 && mode == 0) || (op == 0x03 && (mode == 0 || mode == 1 || mode == 3));
    for (unsigned k = 0; ok && op == 0x03 && mode && k < 4; k++) {
        ok = cpgpe_factor((pe[0xB02] >> (8 * k)) & 0xFF, 0, pe) >= 0;
    }
    /* both whole spans first: a refused draw changes no pixel */
    ok = ok && w <= 4096 && h <= 4096 &&
         cpgpe_is_ram(dst, ((uint64_t)(h - 1) * dstride + w) * 2) &&
         (op == 0xE1 || cpgpe_is_ram(src, ((uint64_t)(h - 1) * sstride + w) * 2));
    if (!ok) {
        u->not_executed++;
        cpgpe_log(u->s, "unit %u CMF draw REFUSED (not modelled or outside RAM): op 0x%02x "
                  "blend 0x%x factors 0x%08x %ux%u src 0x%08x dst 0x%08x\n", u->n, op, mode,
                  pe[0xB02], w, h, src, dst);
        return false;
    }
    drow = g_new(uint16_t, w);
    srow = g_new(uint16_t, w);
    for (uint32_t y = 0; ok && y < h; y++) {
        hwaddr dpa = dst + (hwaddr)y * dstride * 2;

        if (op == 0xE1) {
            for (uint32_t x = 0; x < w; x++) {
                drow[x] = cpu_to_le16(pe[0xB07]);
            }
        } else {
            ok = cpgpe_mem(src + (hwaddr)y * sstride * 2, srow, w * 2, false) &&
                 (!mode || cpgpe_mem(dpa, drow, w * 2, false));
            for (uint32_t x = 0; ok && x < w; x++) {
                drow[x] = mode ? cpu_to_le16(cpgpe_blend(pe, le16_to_cpu(srow[x]),
                                                         le16_to_cpu(drow[x])))
                               : srow[x];
            }
        }
        ok = ok && cpgpe_mem(dpa, drow, w * 2, true);
    }
    u->draws++;
    if (u->draws <= 32 || !(u->draws % 256)) {
        cpgpe_log(u->s, "unit %u CMF draw #%" PRIu64 " %s blend 0x%x %ux%u src 0x%08x "
                  "dst 0x%08x%s\n", u->n, u->draws, op == 0xE1 ? "fill16" : "blit16", mode,
                  w, h, src, dst, ok ? "" : " FAILED");
    }
    return ok;
}

/*
 * One ring command: register-set packets {reg << 16 | 0xE000 | (pairs - 1), value, ...} with an
 * optional 0xDECAFACE after each. PE[0xB00] <- 1 draws at once; PE[0] <- 1 is the PE-unit sync
 * (bank 0 |= 0x01000000 after the whole command), PE[0] <- 0 is fire-and-forget. A command with
 * a refused or failed draw signals no completion.
 */
static void cpgpe_cmf_run(A6700CpGpeUnit *u, const uint32_t *w, uint32_t n)
{
    bool sync = false, drawn = true;
    uint32_t i = 0;

    while (i < n) {
        uint32_t w0 = le32_to_cpu(w[i]);
        uint32_t pairs = (w0 & 7) + 1;

        if (((w0 >> 12) & 0xF) != 0xE || i + 2 * pairs > n) {
            u->unknown++;
            cpgpe_log(u->s, "unit %u CMF word %u = 0x%08x: not a register-set packet, rest of "
                      "the command NOT executed, no completion\n", u->n, i, w0);
            return;
        }
        for (uint32_t k = 0; k < pairs; k++, i += 2) {
            uint32_t reg = le32_to_cpu(w[i]) >> 16, val = le32_to_cpu(w[i + 1]);

            if (reg >= CPGPE_PE_REGS) {
                u->unknown++;
                cpgpe_log(u->s, "unit %u CMF PE register 0x%x out of range, rest of the "
                          "command NOT executed, no completion\n", u->n, reg);
                return;
            }
            u->pe[reg] = val;
            if (reg == 0xB00 && (val & 1)) {
                u->pe[reg] = 0;
                drawn &= cpgpe_draw(u);
            } else if (reg == 0) {
                sync = val & 1;
                u->pe[0] = 0;
            }
        }
        if (i < n && le32_to_cpu(w[i]) == CPGPE_TERM) {
            i++;
        }
    }
    if (sync && !drawn) {
        cpgpe_log(u->s, "unit %u CMF command had a refused or failed draw, no completion\n", u->n);
    } else if (sync) {
        u->status[0] |= CPGPE_PE_SYNC;
        u->pe_syncs[0]++;
        cpgpe_update(u);
    }
}

/*
 * +0x78 write (kick): consume one ring entry {0x40000000 | (words - 1), address >> 2} at once, so
 * +0x78 reads 0 pending [A: no execution time]. One kick = one entry, modelled or not.
 */
static void cpgpe_cmf_kick(A6700CpGpeUnit *u)
{
    uint32_t base = u->r[0x70 >> 2];
    uint32_t entries = MIN((u->r[0x74 >> 2] & 0xFFFF) + 1, 4096);
    uint32_t d[2], n, pa, entry = u->cmf_tail % entries;
    g_autofree uint32_t *words = NULL;

    if (!(u->r[0x80 >> 2] & 1) || !base || !cpgpe_mem(base + entry * 8, d, 8, false)) {
        cpgpe_log(u->s, "unit %u CMF kick with ring 0x%08x, enable 0x%x: not consumed\n",
                  u->n, base, u->r[0x80 >> 2]);
        return;
    }
    u->cmf_tail = (entry + 1) % entries;
    n = (le32_to_cpu(d[0]) & 0x3FFFFFFF) + 1;
    pa = (le32_to_cpu(d[1]) & 0x3FFFFFFF) << 2;
    if (!(le32_to_cpu(d[0]) & 0x40000000) || n > 4096) {
        cpgpe_log(u->s, "unit %u CMF ring entry %u invalid (0x%08x 0x%08x), NOT executed\n",
                  u->n, entry, le32_to_cpu(d[0]), le32_to_cpu(d[1]));
        return;
    }
    words = g_new(uint32_t, n);
    if (!cpgpe_mem(pa, words, (size_t)n * 4, false)) {
        cpgpe_log(u->s, "unit %u CMF command 0x%08x + %u words outside RAM, NOT executed\n",
                  u->n, pa, n);
        return;
    }
    cpgpe_cmf_run(u, words, n);
}

static void cpgpe_packet_end(A6700CpGpeUnit *u, unsigned c)
{
    if (u->psync[c]) {
        u->status[c] |= CPGPE_PE_SYNC;
        u->pe_syncs[c]++;
        cpgpe_log(u->s, "unit %u cfifo%u PE-unit sync (PE[0] <- 1) complete: status +0x%x "
                  "|= 0x%08x -> 0x%08x (sync %" PRIu64 ")\n", u->n, c, c ? 0x108 : 0x14,
                  CPGPE_PE_SYNC, u->status[c], u->pe_syncs[c]);
    } else {
        u->not_executed++;
        qemu_log_mask(LOG_UNIMP, "a6700-cpgpe: unit %u cfifo%u packet PE[0x%x] count %u "
                      "NOT executed\n", u->n, c, u->preg[c], u->pcount[c]);
    }
    u->in_packet[c] = false;
    u->psync[c] = false;
}

static void cpgpe_cword(A6700CpGpeUnit *u, unsigned c, uint32_t v)
{
    if (!u->in_packet[c]) {
        if (v == CPGPE_TERM) {
            return;                 /* optional separator after a count-complete packet */
        }
        if ((v & 0xFF000000u) != 0x48000000u) {
            u->unknown++;
            cpgpe_log(u->s, "unit %u cfifo%u word 0x%08x is not a packet header, "
                      "NOT executed\n", u->n, c, v);
            return;
        }
        u->in_packet[c] = true;
        u->preg[c] = (v >> 12) & 0xFFF;
        u->pcount[c] = u->prem[c] = v & 0xFFF;
        u->psync[c] = false;
        if (u->prem[c] == 0) {
            cpgpe_packet_end(u, c);
        }
        return;
    }
    if (v == CPGPE_TERM) {
        u->unknown++;
        cpgpe_log(u->s, "unit %u cfifo%u terminator before %u data words, packet PE[0x%x] "
                  "dropped, NOT executed\n", u->n, c, u->prem[c], u->preg[c]);
        u->in_packet[c] = false;
        u->psync[c] = false;
        return;
    }
    /* only the exact packet the library sends for the PE-unit sync: reg 0, count 1, data 1 */
    u->psync[c] = u->preg[c] == 0 && u->pcount[c] == 1 && v == 1;
    if (--u->prem[c] == 0) {
        cpgpe_packet_end(u, c);
    }
}

static void cpgpe_sword(A6700CpGpeUnit *u, uint32_t v)
{
    if (u->srem) {
        if (v == CPGPE_TERM) {
            u->unknown++;
            cpgpe_log(u->s, "unit %u sfifo terminator before %u SP data words, NOT executed\n",
                      u->n, u->srem);
            u->srem = 0;
        } else {
            u->srem--;              /* SP data word, not applied */
        }
        return;
    }
    if (v == CPGPE_TERM) {
        return;
    }
    if ((v & 0xFFF0FFF0u) == CPGPE_SP_WRITE) {
        u->srem = (v & 0xF) + 1;
        u->not_executed++;
        qemu_log_mask(LOG_UNIMP, "a6700-cpgpe: unit %u sfifo SP reg 0x%x count %u "
                      "NOT executed\n", u->n, (v >> 16) & 0xF, u->srem);
        return;
    }
    if (v == CPGPE_SP_SYNCW) {
        u->status[0] |= CPGPE_SP_SYNC;
        u->sp_syncs++;
        cpgpe_log(u->s, "unit %u sfifo SP sync (0xD000) complete: status +0x14 |= 0x%08x "
                  "-> 0x%08x (sync %" PRIu64 ")\n", u->n, CPGPE_SP_SYNC, u->status[0],
                  u->sp_syncs);
        return;
    }
    u->unknown++;
    cpgpe_log(u->s, "unit %u sfifo word 0x%08x unknown, NOT executed\n", u->n, v);
}

static void cpgpe_drain(void *opaque)
{
    A6700CpGpeUnit *u = opaque;
    uint32_t n = u->cfill[0] + u->cfill[1] + u->sfill;

    u->drained += n;
    if (u->s->sync) {
        uint64_t ne = u->not_executed, unk = u->unknown;
        uint64_t ps = u->pe_syncs[0] + u->pe_syncs[1], ss = u->sp_syncs;

        for (unsigned c = 0; c < 2; c++) {
            for (uint32_t i = 0; i < u->cfill[c]; i++) {
                cpgpe_cword(u, c, u->cword[c][i]);
            }
        }
        for (uint32_t i = 0; i < u->sfill; i++) {
            cpgpe_sword(u, u->sword[i]);
        }
        cpgpe_log(u->s, "unit %u drained %u words (cfifo0 %u, cfifo1 %u, sfifo %u): "
                  "%" PRIu64 " packets NOT executed, %" PRIu64 " unknown words, "
                  "%" PRIu64 " PE-unit syncs and %" PRIu64 " SP syncs completed "
                  "(total accepted %" PRIu64 ")\n", u->n, n, u->cfill[0], u->cfill[1],
                  u->sfill, u->not_executed - ne, u->unknown - unk,
                  u->pe_syncs[0] + u->pe_syncs[1] - ps, u->sp_syncs - ss, u->words);
        u->cfill[0] = u->cfill[1] = 0;
        u->sfill = 0;
        cpgpe_update(u);
        return;
    }
    cpgpe_log(u->s, "unit %u drained %u words (cfifo0 %u, cfifo1 %u, sfifo %u), "
              "NOT executed, no completion (total accepted %" PRIu64 ")\n",
              u->n, n, u->cfill[0], u->cfill[1], u->sfill, u->words);
    u->cfill[0] = u->cfill[1] = 0;
    u->sfill = 0;
}

static void cpgpe_push(A6700CpGpeUnit *u, const char *port, uint32_t *fill, uint32_t used,
                       uint32_t *store, uint32_t v)
{
    if (used >= CPGPE_DEPTH) {
        u->dropped++;
        cpgpe_log(u->s, "unit %u %s overflow, word 0x%08x dropped (no completion)\n",
                  u->n, port, v);
        return;
    }
    store[*fill] = v;               /* *fill <= used < depth */
    (*fill)++;
    u->words++;
    cpgpe_log(u->s, "unit %u %s word 0x%08x queued (not executed)\n", u->n, port, v);
    if (!timer_pending(u->drain)) {
        timer_mod(u->drain, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CPGPE_DRAIN_NS);
    }
}

static uint64_t cpgpe_read(void *opaque, hwaddr off, unsigned size)
{
    A6700CpGpeUnit *u = opaque;

    switch (off) {
    case 0x0:       /* not logged: the library polls it */
        return cpgpe_cfree(u);
    case 0x60:
        return CPGPE_DEPTH - u->sfill;
    case 0x14:
    case 0x108:
        if (u->s->sync) {
            qemu_log_mask(LOG_UNIMP, "a6700-cpgpe: unit %u read  +0x%x -> 0x%x (status)\n",
                          u->n, (unsigned)off, u->status[off == 0x108]);
            return u->status[off == 0x108];
        }
        break;
    }
    qemu_log_mask(LOG_UNIMP, "a6700-cpgpe: unit %u read  +0x%x -> 0x%x (storage)\n",
                  u->n, (unsigned)off, u->r[off >> 2]);
    return u->r[off >> 2];
}

static void cpgpe_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700CpGpeUnit *u = opaque;

    switch (off) {
    case 0x0:
        cpgpe_push(u, "cfifo0", &u->cfill[0], u->cfill[0] + u->cfill[1], u->cword[0], val);
        return;
    case 0x120:
        cpgpe_push(u, "cfifo1", &u->cfill[1], u->cfill[0] + u->cfill[1], u->cword[1], val);
        return;
    case 0x60:
        cpgpe_push(u, "sfifo", &u->sfill, u->sfill, u->sword, val);
        return;
    }
    if (u->s->sync) {
        switch (off) {
        case 0x14:
        case 0x108:
            cpgpe_log(u->s, "unit %u write +0x%x <- 0x%08x ignored (status, read-only [A])\n",
                      u->n, (unsigned)off, (uint32_t)val);
            return;
        case 0x10:
        case 0x104:
            u->status[off == 0x104] &= ~(uint32_t)val;
            cpgpe_log(u->s, "unit %u write +0x%x <- 0x%08x (W1C, status +0x%x -> 0x%08x)\n",
                      u->n, (unsigned)off, (uint32_t)val, off == 0x104 ? 0x108 : 0x14,
                      u->status[off == 0x104]);
            u->r[off >> 2] = val;
            cpgpe_update(u);
            return;
        case 0x0C:
        case 0x100:
            cpgpe_log(u->s, "unit %u write +0x%x <- 0x%08x (enable)\n", u->n, (unsigned)off,
                      (uint32_t)val);
            u->r[off >> 2] = val;
            cpgpe_update(u);
            return;
        }
    }
    cpgpe_log(u->s, "unit %u write +0x%x <- 0x%08x (storage)\n", u->n, (unsigned)off,
              (uint32_t)val);
    u->r[off >> 2] = val;
    if (u->s->sync) {
        if (off == 0x78) {
            cpgpe_cmf_kick(u);
            u->r[off >> 2] = 0;         /* readback = entries not yet consumed */
        } else if (off == 0x80 && (val & 1)) {
            u->cmf_tail = 0;            /* [I] as the AP ring: enable restarts it */
        }
    }
}

static const MemoryRegionOps cpgpe_ops = {
    .read = cpgpe_read,
    .write = cpgpe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static bool cpgpe_unit_sync_needed(void *opaque)
{
    return ((A6700CpGpeUnit *)opaque)->s->sync;
}

static const VMStateDescription vmstate_a6700_cpgpe_unit_sync = {
    .name = "a6700-cpgpe-unit/sync",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cpgpe_unit_sync_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_2DARRAY(cword, A6700CpGpeUnit, 2, CPGPE_DEPTH),
        VMSTATE_UINT32_ARRAY(sword, A6700CpGpeUnit, CPGPE_DEPTH),
        VMSTATE_BOOL_ARRAY(in_packet, A6700CpGpeUnit, 2),
        VMSTATE_UINT32_ARRAY(preg, A6700CpGpeUnit, 2),
        VMSTATE_UINT32_ARRAY(pcount, A6700CpGpeUnit, 2),
        VMSTATE_UINT32_ARRAY(prem, A6700CpGpeUnit, 2),
        VMSTATE_BOOL_ARRAY(psync, A6700CpGpeUnit, 2),
        VMSTATE_UINT32(srem, A6700CpGpeUnit),
        VMSTATE_UINT32_ARRAY(status, A6700CpGpeUnit, 2),
        VMSTATE_BOOL_ARRAY(line, A6700CpGpeUnit, 2),
        VMSTATE_UINT64_ARRAY(pe_syncs, A6700CpGpeUnit, 2),
        VMSTATE_UINT64(sp_syncs, A6700CpGpeUnit),
        VMSTATE_UINT64(not_executed, A6700CpGpeUnit),
        VMSTATE_UINT64(unknown, A6700CpGpeUnit),
        VMSTATE_END_OF_LIST()
    }
};

static bool cpgpe_unit_cmf_needed(void *opaque)
{
    A6700CpGpeUnit *u = opaque;

    return u->s->sync && (u->r[0x80 >> 2] & 1);
}

static const VMStateDescription vmstate_a6700_cpgpe_unit_cmf = {
    .name = "a6700-cpgpe-unit/cmf",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cpgpe_unit_cmf_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(pe, A6700CpGpeUnit, CPGPE_PE_REGS),
        VMSTATE_UINT32(cmf_tail, A6700CpGpeUnit),
        VMSTATE_UINT64(draws, A6700CpGpeUnit),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_a6700_cpgpe_unit = {
    .name = "a6700-cpgpe-unit",
    .version_id = 1,
    .minimum_version_id = 1,
    .subsections = (const VMStateDescription * const []) {
        &vmstate_a6700_cpgpe_unit_sync,
        &vmstate_a6700_cpgpe_unit_cmf,
        NULL
    },
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(drain, A6700CpGpeUnit),
        VMSTATE_UINT32_ARRAY(cfill, A6700CpGpeUnit, 2),
        VMSTATE_UINT32(sfill, A6700CpGpeUnit),
        VMSTATE_UINT32_ARRAY(r, A6700CpGpeUnit, CPGPE_SIZE / 4),
        VMSTATE_UINT64(words, A6700CpGpeUnit),
        VMSTATE_UINT64(drained, A6700CpGpeUnit),
        VMSTATE_UINT64(dropped, A6700CpGpeUnit),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_a6700_cpgpe = {
    .name = TYPE_A6700_CPGPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(unit, A6700CpGpeState, CPGPE_UNITS, 1,
                             vmstate_a6700_cpgpe_unit, A6700CpGpeUnit),
        VMSTATE_UINT32(log_count, A6700CpGpeState),
        VMSTATE_END_OF_LIST()
    }
};

static void cpgpe_reset(DeviceState *dev)
{
    A6700CpGpeState *s = A6700_CPGPE(dev);

    for (unsigned n = 0; n < CPGPE_UNITS; n++) {
        A6700CpGpeUnit *u = &s->unit[n];

        timer_del(u->drain);
        memset(u->r, 0, sizeof(u->r));
        u->cfill[0] = u->cfill[1] = u->sfill = 0;
        u->words = u->drained = u->dropped = 0;
        memset(u->cword, 0, sizeof(u->cword));
        memset(u->sword, 0, sizeof(u->sword));
        for (unsigned c = 0; c < 2; c++) {
            u->in_packet[c] = u->psync[c] = false;
            u->preg[c] = u->pcount[c] = u->prem[c] = 0;
            u->status[c] = 0;
            u->pe_syncs[c] = 0;
            if (u->line[c]) {
                u->line[c] = false;
                qemu_set_irq(u->irq[c], 0);
            }
        }
        u->srem = 0;
        u->sp_syncs = u->not_executed = u->unknown = 0;
        memset(u->pe, 0, sizeof(u->pe));
        u->cmf_tail = 0;
        u->draws = 0;
    }
}

static void cpgpe_realize(DeviceState *dev, Error **errp)
{
    A6700CpGpeState *s = A6700_CPGPE(dev);

    for (unsigned n = 0; n < CPGPE_UNITS; n++) {
        s->unit[n].drain = timer_new_ns(QEMU_CLOCK_VIRTUAL, cpgpe_drain, &s->unit[n]);
    }
}

static void cpgpe_init(Object *obj)
{
    A6700CpGpeState *s = A6700_CPGPE(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    for (unsigned n = 0; n < CPGPE_UNITS; n++) {
        char *name = g_strdup_printf("a6700-cpgpe-unit%u", n);

        s->unit[n].s = s;
        s->unit[n].n = n;
        memory_region_init_io(&s->unit[n].mr, obj, &cpgpe_ops, &s->unit[n], name, CPGPE_SIZE);
        g_free(name);
        sysbus_init_mmio(sbd, &s->unit[n].mr);
    }
    /* IRQ i = unit i / 2, bank i % 2 -> INTID 0x7B + i; wired by the machine only for sync */
    for (unsigned n = 0; n < CPGPE_UNITS; n++) {
        for (unsigned c = 0; c < 2; c++) {
            sysbus_init_irq(sbd, &s->unit[n].irq[c]);
        }
    }
}

static bool cpgpe_get_sync(Object *obj, Error **errp)
{
    return A6700_CPGPE(obj)->sync;
}

static void cpgpe_set_sync(Object *obj, bool value, Error **errp)
{
    if (DEVICE(obj)->realized) {
        error_setg(errp, "a6700-cpgpe: sync can only be set before realize");
        return;
    }
    A6700_CPGPE(obj)->sync = value;
}

static void cpgpe_class_init(ObjectClass *klass, A6700_CLASS_DATA *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_a6700_cpgpe;
    dc->realize = cpgpe_realize;
    device_class_set_legacy_reset(dc, cpgpe_reset);
    object_class_property_add_bool(klass, "sync", cpgpe_get_sync, cpgpe_set_sync);
    object_class_property_set_description(klass, "sync",
        "E9503: complete the PE-unit sync (PE[0] <- 1) and S-FIFO SP sync (0xD000) the guest "
        "sent: status +0x14/+0x108, W1C +0x10/+0x104, IRQ INTID 0x7B + 2 * unit + bank");
}

static const TypeInfo cpgpe_info = {
    .name          = TYPE_A6700_CPGPE,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700CpGpeState),
    .instance_init = cpgpe_init,
    .class_init    = cpgpe_class_init,
};

static void cpgpe_register_types(void)
{
    type_register_static(&cpgpe_info);
}

type_init(cpgpe_register_types)
