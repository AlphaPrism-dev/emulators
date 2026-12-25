/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 CP (sony-a6700-cp) hardware JPEG codec (decode: E9470; baseline encode of still captures).
 *
 * Device of the sony-a6700-cp machine (property `cp-jpeg`, default on; with =off the
 * windows stay in the cp.unmapped catch-all and nothing here exists).  The register contract is
 * decoded from the CP driver in cpapp-b.bin (Ghidra base 0x108000 = runtime VA); E9470 section 3
 * lists every claim with its address.  Labels: [O] observed in code, [I] inference, [A] assumption,
 * [U] unknown.
 *
 *   units   0xF55A0000 + n * 0x10000, n = 0..4 [O table 0x00522234]; 64 KiB each [A]
 *   IRQ     unit n -> INTID 0x8E + n (GIC input INTID - 32) [O INTNO table entries
 *           0x00E8BD04 + n * 0x1C: +0x0C INTID, +0x14 handler 0x00B5B523/61/67/6D/73]; level [A]
 *   enable  0xF300B000 + port * 0x10 bit 0 (AIF port enable; port = unit +0x1200 bits 19:16; 0x00496740 also
 *           reads the words between, so the first 64 words are storage [A])
 *           [O 0x00B594B8, 0x00B59A3C]; plain storage here, page 4 KiB [A], words 0..15 only
 *
 * Decode programming (dgi_jpeg_decode 0x00527134 -> 0x00B5BA44, start 0x00B5B8D4):
 *   +0x000  mode: 2 = 4:2:2 stream, 3 = 4:2:0 stream (MCU height 16) [O 0x0052728A, I]
 *   +0x008  bit 0 = start [O 0x00B5B8D4]
 *   +0x010  interrupt status, read by the ISR [O 0x00B58DCC]
 *   +0x014  the ISR writes the status it read here [O 0x00B58DA2]: write-1-to-clear [I]
 *   +0x018  0x011FF000, written verbatim [O 0x00B5BA5E]; meaning [U], other values refused
 *   +0x07C/+0x0B0/+0x0A0 bit 0, +0x0A4 low half: 0 in the decode path [O]; others refused
 *   +0x080/+0x084  MCU-aligned height/width of the stream (not divided by the rate)
 *           [O 0x00B58E24 <- 0x00526098]
 *   +0x090  stream size + 0x22 [O 0x00B59D2A]; meaning [U], logged only
 *   +0x400  low half: byte offset of the stream in its 16-byte aligned window [O 0x00B59006]
 *   +0x490  bit 0 = trim enable; +0x494 = x/16 | y/MCUh << 16, +0x498 = width/16 |
 *           height/MCUh << 16, in stream pixels [O 0x00B59010 <- 0x00526360].  The output is the window,
 *           placed at the generator's origin [I: the driver sizes the generator from the window]
 *   +0x800  stream AIF address low 32 bits; +0x804 window length in bytes (16-aligned);
 *           +0x808..+0x824 written 0 in decode [O 0x00B5916E]; non-zero refused
 *   +0x870  bit 0 set in decode [O 0x00B59362]; meaning [U], 0 refused
 *   +0x1000 AIF interrupt status byte, the ISR forwards it and writes it back (W1C [I])
 *           [O 0x00B596B4, 0x00B59530]; bit 4 = output transfer done [I 0x005274F0]
 *   +0x1008 AIF interrupt enable byte; start sets bit 4 [O 0x00B59B10]
 *   +0x1200 + s*0x80  AIF slot control (bit 13 started by 0x00B59B10/0x00B595EC)
 *   +0x1218 + s*0x80  AIF address bits 39:32 << 8 (slot 0 stream, slot 1 output) [O 0x00B598A6,
 *                     0x00528624 conversion table 0x00CD07E0]
 *   +0x1280 slot 1 control, start sets bits 1:0 = 3 [O 0x00B59B10]; bit 0 reads busy: dgi_jpeg_close
 *           (0x00525420 -> 0x00B5B718) fails with JPEG_BUSY while it is set, so the finished transfer
 *           clears it [I]
 *   +0x12A0..+0x12C4  output address generator [O 0x00B5923A <- 0x005286D4]:
 *           +0x12A0 output AIF low 32, +0x12A4 unit bytes, +0x12A8 line step, +0x12AC lines - 1,
 *           +0x12B0 block step, +0x12B4 blocks - 1, +0x12B8 row step, +0x12BC rows - 1,
 *           +0x12C0/+0x12C4 0 in decode (non-zero refused)
 *   +0x2400 3x3 YC matrix (row stride 0x10, 10-bit signed, 256 = 1.0) [O 0x00B593C8, table
 *           0x00CADFC0]; +0x2430/+0x2440 pre/post offsets [O]; arithmetic [A] (see cpj_matrix)
 *   +0x2450 rate (1, 2, 4, 8) [O 0x00B59428]: the picture comes out at 1/rate in both directions and
 *           the generator's block is 256/rate bytes by MCUh/rate lines [O 0x005286D4].  The filter is
 *           the reduced-size inverse DCT [A]
 *
 * Completion [O 0x0052747C dispatch on table 0x00E71544]: decode is done when the ISR has seen
 * status bit 0x10000 (code 2) and AIF bit 4; status bit 0x1 (code 1) is an error for decode.
 * The model raises both in one interrupt after a fixed virtual delay [A].  A stream the decoder cannot
 * decode raises status bit 0x1 [I].
 *
 * Output format [I]: 2 bytes per pixel (dgi_jpeg_common_make_rsl_image 0x00526098 scales the
 * stride by 2), written through the address generator; byte order per pixel {C, Y} with C = Cb on
 * even and Cr on odd pixels [I: the playback screen's black fill word 0x00800080]; 4:2:0 chroma is repeated on both lines of a pair [A].  Pixels of
 * the generator outside the decoded (MCU-padded) picture are not written [U what the codec does].
 *
 * Address space [O, conversion table 0x00CD07E0 + window table 0x00CD0960]: AIF hi 0 = CP PA
 * (segment 0x8_xxxxxxxx), hi 1 = segment 0x5_xxxxxxxx = CP PA 0x80000000 + lo (below 0x7E000000),
 * hi 3 = the 0xFE000000/0xFE800000 windows (identity).
 *
 * AP instance (sony-a6700 `apjpeg`, default on): av-cam runs the same driver on five units of the same
 * block at 0xF3020000 / 30000 / 40000 and 0xF3120000 / 30000, INTID 0x3D + n [O av-cam tables], e.g. to
 * decode the main picture of a still capture before it reports the still info.  The registers it writes are the
 * ones above [O eh-33 AP trace].  The device is this one with `ap-bus` set: an AIF address is AP DRAM
 * (0x4_00000000 + lo; [I] as the AP rc engines; other high bits refused), and the CP's enable page is not mapped.
 *
 * Fail-closed: an access outside the decoded register windows, a write to the status, or a start
 * with an unmodelled configuration logs a REFUSED line with the guest PC and produces no status
 * (the CP driver's own watchdog then runs).
 */

#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "exec/memory.h"
#include "target/arm/cpu.h"
#include "../arm/a6700-ckpt.h"    /* state sections and arena of the boot checkpoint: after the QEMU headers */
#include "a6700-cpjpeg-dec.h"
#include "a6700-cpjpeg-enc.h"

#define TYPE_A6700_CPJPEG "a6700-cpjpeg"
OBJECT_DECLARE_SIMPLE_TYPE(A6700CpJpegState, A6700_CPJPEG)

#define CPJ_UNITS        5
#define CPJ_AP_DRAM      0x400000000ULL
#define CPJ_UNIT_SIZE    0x10000            /* [A] */
#define CPJ_STORE        0x2460             /* highest decoded register + 4 */
#define CPJ_EN_SIZE      0x1000             /* [A] */
#define CPJ_EN_WORDS     64
#define CPJ_DONE_NS      100000             /* [A] decode latency, virtual time */
#define CPJ_MAX_STREAM   (32u << 20)
#define CPJ_MAX_LOGS     64
/* [A] encode bounds against bad registers: the largest still (6192 x 4128) has a 52 MB source in 202 k reads [O] */
#define CPJ_MAX_CANVAS   (64u << 20)
#define CPJ_MAX_READS    (1u << 20)

#define R_MODE    0x000
#define R_RESET   0x004
#define R_START   0x008
#define R_STATUS  0x010
#define R_CLEAR   0x014
#define R_CFG     0x018
#define R_AIF_ST  0x1000
#define R_AIF_EN  0x1008

#define ST_DEC_DONE   0x10000u              /* code 2 in table 0x00E71544 [O], decode done [I] */
#define ST_DEC_ERR    0x1u                  /* code 1, an error for decode [O 0x0052747C] */
#define AIF_OUT_DONE  0x10u                 /* bit 4 tested at 0x005274F0 [O] */
#define CFG_DECODE    0x011FF000u           /* the only value written by 0x00B5BA44 [O] */
#define CFG_ENCODE    0x01100005u           /* 0x00B5BB30 [O] */
#define ST_ENC_DONE   0x1u                  /* code 1: the encode waiter's done (0x00B5A920) [O] */

typedef struct CpJpegUnit {
    struct A6700CpJpegState *s;
    unsigned n;
    MemoryRegion mr;
} CpJpegUnit;

struct A6700CpJpegState {
    SysBusDevice parent_obj;
    CpJpegUnit unit[CPJ_UNITS];
    MemoryRegion en_mr;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;
    qemu_irq irq[CPJ_UNITS];
    QEMUTimer *timer[CPJ_UNITS];

    uint8_t regs[CPJ_UNITS][CPJ_STORE];
    uint32_t en[CPJ_EN_WORDS];
    bool pending[CPJ_UNITS];
    uint32_t jobs[CPJ_UNITS];
    uint32_t log_count;
    bool ap_bus;                              /* configuration, not state */
};

/* Register windows the CP driver was seen to use (E9470 section 3); anything else is refused. */
static const struct { uint32_t lo, hi; } cpj_windows[] = {
    { 0x0000, 0x0100 },   /* control, status, per-channel block (2 x 0x40 from +0x7C) */
    { 0x0200, 0x0300 },   /* encode: quantiser tables (0x00B58F20) */
    { 0x0400, 0x0800 },   /* per-channel byte offset, trim; encode: table enables, Huffman tables (0x00B59070) */
    { 0x0800, 0x0874 },   /* stream descriptors (ch 0 0x800, ch 1 0x840), +0x870 */
    { 0x1000, 0x1020 },   /* AIF interrupt status/enable groups */
    { 0x1200, 0x1300 },   /* AIF slots 0 and 1 */
    { 0x2400, 0x2454 },   /* YC matrix, offsets, rate */
};

static void cpj_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void cpj_log(const char *fmt, ...)
{
    va_list ap;
    char *msg;

    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    error_printf("a6700-cpjpeg: %s", msg);
    qemu_log_mask(LOG_UNIMP, "a6700-cpjpeg: %s", msg);
    g_free(msg);
}

static bool cpj_pc(uint64_t *pc)
{
    CPUState *cs = current_cpu;
    CPUARMState *env;

    if (!cs) {
        return false;
    }
    env = &ARM_CPU(cs)->env;
    *pc = is_a64(env) ? env->pc : env->regs[15];
    return true;
}

static void cpj_refuse(A6700CpJpegState *s, unsigned n, const char *what, hwaddr off,
                       uint64_t val)
{
    uint64_t pc;

    if (s->log_count++ >= CPJ_MAX_LOGS) {
        return;
    }
    if (cpj_pc(&pc)) {
        cpj_log("REFUSED unit %u %s: off 0x%" HWADDR_PRIx " val 0x%" PRIx64 " pc=0x%08" PRIx64
                " job %u\n", n, what, off, val, pc, s->jobs[n]);
    } else {
        cpj_log("REFUSED unit %u %s: off 0x%" HWADDR_PRIx " val 0x%" PRIx64
                " pc=none(timer) job %u\n", n, what, off, val, s->jobs[n]);
    }
}

static uint32_t cpj_r32(A6700CpJpegState *s, unsigned n, uint32_t off)
{
    return ldl_le_p(&s->regs[n][off]);
}

static void cpj_w32(A6700CpJpegState *s, unsigned n, uint32_t off, uint32_t v)
{
    stl_le_p(&s->regs[n][off], v);
}

static bool cpj_decoded(hwaddr off, unsigned size)
{
    for (size_t i = 0; i < ARRAY_SIZE(cpj_windows); i++) {
        if (off >= cpj_windows[i].lo && off + size <= cpj_windows[i].hi) {
            return true;
        }
    }
    return false;
}

static void cpj_update_irq(A6700CpJpegState *s, unsigned n)
{
    bool level = cpj_r32(s, n, R_STATUS) != 0 ||
                 (s->regs[n][R_AIF_ST] & s->regs[n][R_AIF_EN]) != 0;

    qemu_set_irq(s->irq[n], level);
}

/*
 * AIF address -> CP physical address: hi 0 = CP PA, hi 1 = 0x80000000 + lo, hi 3 = the identity
 * windows at 0xFE000000 / 0xFE800000 (0x500000 each).  Everything else, or a range that leaves its window,
 * is refused.
 */
static bool cpj_aif_to_pa(A6700CpJpegState *s, uint32_t slot, uint32_t lo, uint64_t len, hwaddr *pa)
{
    uint32_t hi = slot >> 8;

    if (slot & 0xFF) {
        return false;
    }
    if (s->ap_bus) {
        if (hi || (uint64_t)lo + len > 0x100000000ULL) {
            return false;
        }
        *pa = CPJ_AP_DRAM + lo;
        return true;
    }
    if (hi == 0) {
        if ((uint64_t)lo + len > 0x80000000ULL) {
            return false;
        }
    } else if (hi == 1) {
        if ((uint64_t)lo + len > 0x7E000000ULL) {
            return false;
        }
        *pa = 0x80000000u + lo;
        return true;
    } else if (hi == 3) {
        bool in0 = lo >= 0xFE000000u && (uint64_t)lo + len <= 0xFE500000ULL;
        bool in1 = lo >= 0xFE800000u && (uint64_t)lo + len <= 0xFED00000ULL;

        if (!in0 && !in1) {
            return false;
        }
    } else {
        return false;
    }
    *pa = lo;
    return true;
}

static bool cpj_is_encode(A6700CpJpegState *s, unsigned n)
{
    return cpj_r32(s, n, R_MODE) == 0 && cpj_r32(s, n, R_CFG) == CFG_ENCODE;
}

/*
 * Encode (0x00B5BB30): source 4:2:2 C,Y read through a generator at +0x800 (address, unit bytes, line step,
 * lines - 1, block step, blocks - 1, row step, rows - 1: the layout of the decode output at +0x12A0) [O values,
 * I fields]; picture +0x84 x +0x80; quantisers +0x200 / +0x280, DC tables +0x600 / +0x700, AC +0x620 / +0x720;
 * stream at +0x12A0 + the offset +0x400, at most +0x12A4 bytes.  [O] the CP reads the size from +0x4C when
 * +0x44 is non-zero (0x00B59430), takes its header (0x23D bytes, DQT DHT SOF0, written afterwards by 0x00B5A4F8)
 * + that size as the file and fails the job unless the stream begins with FF DA: the unit writes SOS, the scan
 * and EOI.
 * [A] the tables are in DQT (zigzag) order.  Restart markers (+0xA4 != 0) are refused at the start.
 */
static void cpj_encode(A6700CpJpegState *s, unsigned n)
{
    /* components 1, 2, 3 of the CP's frame header; luma tables 0, chroma tables 1 */
    static const uint8_t sos[14] = { 0xFF, 0xDA, 0, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0 };
    uint32_t w = cpj_r32(s, n, 0x84) & 0xFFFF, h = cpj_r32(s, n, 0x80) & 0xFFFF;
    uint32_t src = cpj_r32(s, n, 0x800), unit = cpj_r32(s, n, 0x804);
    int32_t step_line = (int32_t)cpj_r32(s, n, 0x808), step_blk = (int32_t)cpj_r32(s, n, 0x810);
    int32_t step_row = (int32_t)cpj_r32(s, n, 0x818);
    uint32_t nlines = (cpj_r32(s, n, 0x80C) & 0xFFFF) + 1, nblk = (cpj_r32(s, n, 0x814) & 0xFFFF) + 1;
    uint32_t nrow = (cpj_r32(s, n, 0x81C) & 0xFFFF) + 1;
    uint32_t dst = cpj_r32(s, n, 0x12A0) + (cpj_r32(s, n, 0x400) & 0xFFFF), limit = cpj_r32(s, n, 0x12A4);
    size_t pitch = (size_t)unit * nblk, size;
    g_autofree uint8_t *canvas = NULL, *out = NULL;
    g_autofree CpjEncTables *t = g_new0(CpjEncTables, 1);
    const uint8_t *r = s->regs[n];
    hwaddr spa, dpa;

    s->pending[n] = false;
    if (!w || !h || (w & 1) || !unit || unit > 0x1000 || pitch > 0x10000 || 2 * w > pitch ||
        (uint64_t)nrow * nlines < h || (uint64_t)nrow * nlines >= (uint64_t)h + nlines ||
        (uint64_t)pitch * nrow * nlines > CPJ_MAX_CANVAS || (uint64_t)nrow * nblk * nlines > CPJ_MAX_READS ||
        !limit || limit > CPJ_MAX_STREAM) {
        cpj_refuse(s, n, "encode geometry", 0x800, (uint64_t)w << 32 | h);
        return;
    }
    memcpy(t->q[0], r + 0x200, 64);
    memcpy(t->q[1], r + 0x280, 64);
    if (cpj_enc_huff(&t->dc[0], r + 0x600, r + 0x610, 12) || cpj_enc_huff(&t->dc[1], r + 0x700, r + 0x710, 12) ||
        cpj_enc_huff(&t->ac[0], r + 0x620, r + 0x630, 162) || cpj_enc_huff(&t->ac[1], r + 0x720, r + 0x730, 162)) {
        cpj_refuse(s, n, "encode Huffman tables", 0x600, cpj_r32(s, n, 0x600));
        return;
    }
    canvas = g_malloc0(pitch * nrow * nlines);
    {
        int64_t a = src;

        for (uint32_t row = 0; row < nrow; row++) {
            for (uint32_t b = 0; b < nblk; b++) {
                for (uint32_t l = 0; l < nlines; l++) {
                    if (a < 0 || !cpj_aif_to_pa(s, cpj_r32(s, n, 0x1218), a, unit, &spa) ||
                        address_space_read(&s->dma_as, spa, MEMTXATTRS_UNSPECIFIED,
                                           canvas + (size_t)(row * nlines + l) * pitch + (size_t)b * unit,
                                           unit) != MEMTX_OK) {
                        cpj_refuse(s, n, "encode source not mappable", 0x800, a);
                        return;
                    }
                    a += unit + (l + 1 < nlines ? step_line : 0);
                }
                a += b + 1 < nblk ? step_blk : 0;
            }
            a += row + 1 < nrow ? step_row : 0;
        }
    }
    out = g_malloc(limit);
    size = limit > sizeof(sos) ? cpj_encode_422(canvas, pitch, w, h, t, out + sizeof(sos), limit - sizeof(sos)) : 0;
    if (size) {
        memcpy(out, sos, sizeof(sos));
        size += sizeof(sos);
    }
    if (!size || !cpj_aif_to_pa(s, cpj_r32(s, n, 0x1298), dst, size, &dpa) ||
        address_space_write(&s->dma_as, dpa, MEMTXATTRS_UNSPECIFIED, out, size) != MEMTX_OK) {
        cpj_refuse(s, n, "encode stream does not fit or is not mappable", 0x12A0, dst);
        return;
    }
    cpj_log("unit %u job %u encoded %ux%u from 0x%x to 0x%x: %zu bytes\n", n, s->jobs[n], w, h, src, dst, size);
    cpj_w32(s, n, 0x4C, size);
    cpj_w32(s, n, 0x44, 1);
    cpj_w32(s, n, R_STATUS, cpj_r32(s, n, R_STATUS) | ST_ENC_DONE);
    s->regs[n][R_AIF_ST] |= AIF_OUT_DONE;
    s->regs[n][0x1280] &= ~1;
    cpj_update_irq(s, n);
}

/* Static checks at the start write; a failure refuses the job before anything is armed. */
static const char *cpj_check_start(A6700CpJpegState *s, unsigned n)
{
    uint32_t mode = cpj_r32(s, n, R_MODE);

    if (cpj_is_encode(s, n)) {
        if (!(cpj_r32(s, n, 0x1200) & 0x2000) || (cpj_r32(s, n, 0x1280) & 3) != 3 ||
            !(s->regs[n][R_AIF_EN] & AIF_OUT_DONE)) {
            return "AIF slots not started as 0x00B59B10 does";
        }
        if (cpj_r32(s, n, 0xA4) & 0xFFFF) {
            return "encode with restart markers (+0xA4) is not modelled";
        }
        /* [I] a source block is one MCU row, as the decode output is: 8 lines for 4:2:2, the only sampling here */
        if ((cpj_r32(s, n, 0x80C) & 0xFFFF) != 7) {
            return "encode source blocks are not 8 lines (only 4:2:2 is modelled)";
        }
        return NULL;
    }
    if (mode != 2 && mode != 3) {
        return "mode is neither decode (2/3) nor encode (0 with +0x18 0x01100005)";
    }
    if (cpj_r32(s, n, R_CFG) != CFG_DECODE) {
        return "+0x18 is not 0x011FF000 (the only decode value decoded)";
    }
    if ((cpj_r32(s, n, 0x7C) & 1) || (cpj_r32(s, n, 0xB0) & 1) || (cpj_r32(s, n, 0xA0) & 1) ||
        (cpj_r32(s, n, 0xA4) & 0xFFFF)) {
        return "+0x7C/+0xA0/+0xA4/+0xB0 not the decode values (0)";
    }
    if (!(cpj_r32(s, n, 0x870) & 1)) {
        return "+0x870 bit 0 clear (decode sets it)";
    }
    for (uint32_t off = 0x808; off <= 0x824; off += 4) {
        if (cpj_r32(s, n, off)) {
            return "stream descriptor +0x808..+0x824 not zero";
        }
    }
    if (cpj_r32(s, n, 0x12C0) || (cpj_r32(s, n, 0x12C4) & 0xFFFF)) {
        return "output generator +0x12C0/+0x12C4 not zero";
    }
    uint32_t rate = cpj_r32(s, n, 0x2450);

    if (rate != 1 && rate != 2 && rate != 4 && rate != 8) {
        return "rate (+0x2450) is not 1, 2, 4 or 8";
    }
    if (!(cpj_r32(s, n, 0x1200) & 0x2000) || (cpj_r32(s, n, 0x1280) & 3) != 3 ||
        !(s->regs[n][R_AIF_EN] & AIF_OUT_DONE)) {
        return "AIF slots not started as 0x00B59B10 does";
    }
    return NULL;
}

static int32_t cpj_coef(uint32_t v)
{
    return (int32_t)(v << 22) >> 22;          /* 10-bit two's complement [I table 0x00CADFC0] */
}

static uint8_t cpj_clamp(int32_t v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/*
 * [A] matrix arithmetic: chroma centred on 128, o = (M * (in + pre) + 128) >> 8, then + post
 * (+ 128 for chroma), clamped.  The identity table entry with zero offsets is an exact copy.
 */
static void cpj_matrix(A6700CpJpegState *s, unsigned n, uint8_t yin, uint8_t cbin, uint8_t crin,
                       uint8_t out[3])
{
    int32_t in[3], pre, post;

    for (int i = 0; i < 3; i++) {
        pre = (int32_t)cpj_r32(s, n, 0x2430 + 4 * i);
        in[i] = (i == 0 ? yin : (i == 1 ? cbin : crin)) - (i ? 128 : 0) + pre;
    }
    for (int r = 0; r < 3; r++) {
        int32_t acc = 128;

        for (int c = 0; c < 3; c++) {
            acc += cpj_coef(cpj_r32(s, n, 0x2400 + 0x10 * r + 4 * c)) * in[c];
        }
        post = (int32_t)cpj_r32(s, n, 0x2440 + 4 * r);
        out[r] = cpj_clamp((acc >> 8) + post + (r ? 128 : 0));
    }
}

static bool cpj_identity(A6700CpJpegState *s, unsigned n)
{
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            if (cpj_coef(cpj_r32(s, n, 0x2400 + 0x10 * r + 4 * c)) != (r == c ? 256 : 0)) {
                return false;
            }
        }
        if (cpj_r32(s, n, 0x2430 + 4 * r) || cpj_r32(s, n, 0x2440 + 4 * r)) {
            return false;
        }
    }
    return true;
}

static void cpj_run(void *opaque)
{
    CpJpegUnit *u = opaque;
    A6700CpJpegState *s = u->s;
    unsigned n = u->n;
    uint32_t mode = cpj_r32(s, n, R_MODE);
    uint32_t slot0 = cpj_r32(s, n, 0x1218), slot1 = cpj_r32(s, n, 0x1298);
    uint32_t lo = cpj_r32(s, n, 0x800), len = cpj_r32(s, n, 0x804);
    uint32_t skip = cpj_r32(s, n, 0x400) & 0xFFFF;
    uint32_t unit = cpj_r32(s, n, 0x12A4);
    int32_t step_line = (int32_t)cpj_r32(s, n, 0x12A8);
    uint32_t nlines = (cpj_r32(s, n, 0x12AC) & 0xFFFF) + 1;
    int32_t step_blk = (int32_t)cpj_r32(s, n, 0x12B0);
    uint32_t nblk = (cpj_r32(s, n, 0x12B4) & 0xFFFF) + 1;
    int32_t step_row = (int32_t)cpj_r32(s, n, 0x12B8);
    uint32_t nrow = (cpj_r32(s, n, 0x12BC) & 0xFFFF) + 1;
    uint32_t mcu_h = mode == 3 ? 16 : 8, rate = cpj_r32(s, n, 0x2450);
    uint32_t tx = 0, ty = 0, tw, th;
    hwaddr spa, opa;
    uint8_t *stream = NULL, *chunk = NULL;
    CpJpegImage img;
    char err[160];
    uint64_t addr, skipped = 0, written = 0;
    bool ident;

    if (cpj_is_encode(s, n)) {
        cpj_encode(s, n);
        return;
    }
    s->pending[n] = false;
    if (!len || len > CPJ_MAX_STREAM || skip >= len || !cpj_aif_to_pa(s, slot0, lo, len, &spa)) {
        cpj_refuse(s, n, "stream address/length not mappable (AIF hi/lo/len, skip)",
                   0x800, ((uint64_t)slot0 << 32) | lo);
        return;
    }
    stream = g_malloc(len);
    if (address_space_read(&s->dma_as, spa, MEMTXATTRS_UNSPECIFIED, stream, len) != MEMTX_OK) {
        cpj_refuse(s, n, "stream read failed", 0x800, spa);
        g_free(stream);
        return;
    }
    if (cpjpeg_decode(stream + skip, len - skip, rate, &img, err, sizeof(err))) {
        cpj_log("unit %u job %u decode error: stream at PA 0x%" HWADDR_PRIx "+%u len %u: %s\n",
                n, s->jobs[n], spa, skip, len, err);
        g_free(stream);
        cpj_w32(s, n, R_STATUS, cpj_r32(s, n, R_STATUS) | ST_DEC_ERR);
        cpj_update_irq(s, n);
        return;
    }
    g_free(stream);
    if (img.v != (mode == 3 ? 2 : 1) ||
        (cpj_r32(s, n, 0x84) & 0xFFFF) != (uint32_t)((img.w + 15) & ~15) ||
        (cpj_r32(s, n, 0x80) & 0xFFFF) != (uint32_t)((img.h + mcu_h - 1) / mcu_h * mcu_h)) {
        cpj_log("REFUSED unit %u job %u: stream %dx%d v%d does not match mode %u, +0x84 %u, "
                "+0x80 %u\n", n, s->jobs[n], img.w, img.h, img.v, mode,
                cpj_r32(s, n, 0x84) & 0xFFFF, cpj_r32(s, n, 0x80) & 0xFFFF);
        cpjpeg_free(&img);
        return;
    }
    tw = (img.w + 15) & ~15;
    th = (img.h + mcu_h - 1) / mcu_h * mcu_h;
    if (cpj_r32(s, n, 0x490) & 1) {
        uint32_t org = cpj_r32(s, n, 0x494), ext = cpj_r32(s, n, 0x498);

        tx = (org & 0xFFFF) * 16;
        ty = (org >> 16) * mcu_h;
        if (tx + (ext & 0xFFFF) * 16 > tw || ty + (ext >> 16) * mcu_h > th) {
            cpj_refuse(s, n, "trim window outside the picture", 0x494, ((uint64_t)ext << 32) | org);
            cpjpeg_free(&img);
            return;
        }
        tw = (ext & 0xFFFF) * 16;
        th = (ext >> 16) * mcu_h;
    }
    if (!unit || (unit & 1) || unit > 0x1000 || nlines != mcu_h / rate) {
        cpj_log("REFUSED unit %u job %u: output unit %u bytes, %u lines (MCU height %u)\n",
                n, s->jobs[n], unit, nlines, mcu_h);
        cpjpeg_free(&img);
        return;
    }
    /* Bound the generator's span, then map it once (it never leaves the first..last address). */
    {
        int64_t a = 0, amin = 0, amax = 0;

        for (uint32_t r = 0; r < nrow; r++) {
            for (uint32_t b = 0; b < nblk; b++) {
                for (uint32_t l = 0; l < nlines; l++) {
                    amin = MIN(amin, a);
                    amax = MAX(amax, a + (int64_t)unit);
                    a += unit;
                    if (l + 1 < nlines) {
                        a += step_line;
                    }
                }
                if (b + 1 < nblk) {
                    a += step_blk;
                }
            }
            if (r + 1 < nrow) {
                a += step_row;
            }
        }
        if (amin < 0 || !cpj_aif_to_pa(s, slot1, cpj_r32(s, n, 0x12A0), amax, &opa)) {
            cpj_refuse(s, n, "output generator span not mappable", 0x12A0,
                       ((uint64_t)slot1 << 32) | cpj_r32(s, n, 0x12A0));
            cpjpeg_free(&img);
            return;
        }
    }
    ident = cpj_identity(s, n);
    chunk = g_malloc(unit);
    addr = opa;
    for (uint32_t r = 0; r < nrow; r++) {
        for (uint32_t b = 0; b < nblk; b++) {
            for (uint32_t l = 0; l < nlines; l++) {
                uint32_t y = r * nlines + l, x0 = b * (unit / 2), npx = 0;

                if (y < th / rate) {
                    for (uint32_t i = 0; i < unit / 2 && x0 + i < tw / rate; i++) {
                        uint32_t x = tx / rate + x0 + i, sy = ty / rate + y;
                        uint8_t yv = img.y[(size_t)sy * img.pw + x];
                        size_t ci = (size_t)(sy / img.v) * img.cw + x / 2;
                        uint8_t px[3] = { yv, img.cb[ci], img.cr[ci] };

                        if (!ident) {
                            cpj_matrix(s, n, yv, img.cb[ci], img.cr[ci], px);
                        }
                        chunk[2 * i] = (x & 1) ? px[2] : px[1];
                        chunk[2 * i + 1] = px[0];
                        npx++;
                    }
                }
                if (npx) {
                    address_space_write(&s->dma_as, addr, MEMTXATTRS_UNSPECIFIED, chunk, 2 * npx);
                    written += npx;
                }
                skipped += unit / 2 - npx;
                addr += unit;
                if (l + 1 < nlines) {
                    addr += step_line;
                }
            }
            if (b + 1 < nblk) {
                addr += step_blk;
            }
        }
        if (r + 1 < nrow) {
            addr += step_row;
        }
    }
    g_free(chunk);
    cpj_log("unit %u job %u done: %dx%d (%s, DRI %d, rate %u, window %u,%u %ux%u) stream PA 0x%" HWADDR_PRIx
            "+%u len %u -> PA 0x%" HWADDR_PRIx " %ux%u blocks of %u B x %u lines, %" PRIu64
            " px written, %" PRIu64 " px outside the picture not written, matrix %s\n",
            n, s->jobs[n], img.w, img.h, img.v == 2 ? "4:2:0" : "4:2:2",
            img.restart, rate, tx, ty, tw, th, spa, skip, len, opa, nblk, nrow, unit, nlines, written, skipped,
            ident ? "identity" : "programmed [A arithmetic]");
    cpjpeg_free(&img);
    cpj_w32(s, n, R_STATUS, cpj_r32(s, n, R_STATUS) | ST_DEC_DONE);
    s->regs[n][R_AIF_ST] |= AIF_OUT_DONE;
    s->regs[n][0x1280] &= ~1;           /* the output slot is idle again */
    cpj_update_irq(s, n);
}

static void cpj_reset_unit(A6700CpJpegState *s, unsigned n)
{
    timer_del(s->timer[n]);
    s->pending[n] = false;
    cpj_w32(s, n, R_STATUS, 0);
    s->regs[n][R_AIF_ST] = 0;
    cpj_update_irq(s, n);
}

static MemTxResult cpj_read(void *opaque, hwaddr off, uint64_t *data, unsigned size,
                            MemTxAttrs attrs)
{
    CpJpegUnit *u = opaque;

    if (!cpj_decoded(off, size)) {
        cpj_refuse(u->s, u->n, "read outside the decoded register windows", off, size);
        *data = 0;
        return MEMTX_ERROR;
    }
    *data = ldn_le_p(&u->s->regs[u->n][off], size);
    return MEMTX_OK;
}

static MemTxResult cpj_write(void *opaque, hwaddr off, uint64_t val, unsigned size,
                             MemTxAttrs attrs)
{
    CpJpegUnit *u = opaque;
    A6700CpJpegState *s = u->s;
    unsigned n = u->n;
    const char *why;

    if (!cpj_decoded(off, size)) {
        cpj_refuse(s, n, "write outside the decoded register windows", off, val);
        return MEMTX_ERROR;
    }
    if (off < R_STATUS + 4 && off + size > R_STATUS) {
        cpj_refuse(s, n, "write to the interrupt status", off, val);
        return MEMTX_ERROR;
    }
    if (off == R_CLEAR && size == 4) {                 /* W1C of the status [I] */
        cpj_w32(s, n, R_STATUS, cpj_r32(s, n, R_STATUS) & ~(uint32_t)val);
        cpj_w32(s, n, R_CLEAR, val);
        cpj_update_irq(s, n);
        return MEMTX_OK;
    }
    if (off == R_AIF_ST || off == R_AIF_ST + 0x10) {   /* low byte W1C, upper bytes storage [I] */
        uint8_t st = s->regs[n][off] & ~(uint8_t)val;

        stn_le_p(&s->regs[n][off], size, val);
        s->regs[n][off] = st;
        cpj_update_irq(s, n);
        return MEMTX_OK;
    }
    stn_le_p(&s->regs[n][off], size, val);
    if (off == R_AIF_EN) {
        cpj_update_irq(s, n);
    }
    if (off == R_RESET && (val & 1)) {                 /* soft reset [I 0x00B5B75A] */
        cpj_log("unit %u reset (+0x04 bit 0)%s\n", n, s->pending[n] ? ", job dropped" : "");
        cpj_reset_unit(s, n);
        s->regs[n][R_RESET] &= ~1;                     /* self-clearing [A] */
    }
    if (off == R_START && size == 4 && (val & 1)) {
        uint64_t pc = 0;
        char pcs[24] = "none";

        s->regs[n][R_START] &= ~1;                     /* self-clearing [A] */
        s->jobs[n]++;
        if (s->pending[n]) {
            cpj_refuse(s, n, "start while a job is pending", off, val);
            return MEMTX_OK;
        }
        why = cpj_check_start(s, n);
        if (why) {
            cpj_refuse(s, n, why, off, cpj_r32(s, n, R_MODE));
            return MEMTX_OK;
        }
        if (cpj_pc(&pc)) {
            snprintf(pcs, sizeof(pcs), "0x%08" PRIx64, pc);
        }
        cpj_log("unit %u job %u start pc=%s mode %u slot0 0x%x stream 0x%x len %u "
                "skip %u +0x90 %u out slot1 0x%x lo 0x%x\n", n, s->jobs[n], pcs,
                cpj_r32(s, n, R_MODE), cpj_r32(s, n, 0x1218), cpj_r32(s, n, 0x800),
                cpj_r32(s, n, 0x804), cpj_r32(s, n, 0x400) & 0xFFFF, cpj_r32(s, n, 0x90),
                cpj_r32(s, n, 0x1298), cpj_r32(s, n, 0x12A0));
        s->pending[n] = true;
        timer_mod(s->timer[n], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CPJ_DONE_NS);
    }
    return MEMTX_OK;
}

static MemTxResult cpj_en_read(void *opaque, hwaddr off, uint64_t *data, unsigned size,
                               MemTxAttrs attrs)
{
    A6700CpJpegState *s = opaque;

    if ((off & 3) || size != 4 || off / 4 >= CPJ_EN_WORDS) {
        cpj_refuse(s, 0, "enable page read outside the first 64 words", 0xF300B000 + off, size);
        *data = 0;
        return MEMTX_ERROR;
    }
    *data = s->en[off / 4];
    return MEMTX_OK;
}

static MemTxResult cpj_en_write(void *opaque, hwaddr off, uint64_t val, unsigned size,
                                MemTxAttrs attrs)
{
    A6700CpJpegState *s = opaque;

    if ((off & 3) || size != 4 || off / 4 >= CPJ_EN_WORDS) {
        cpj_refuse(s, 0, "enable page write outside the first 64 words", 0xF300B000 + off,
                   val);
        return MEMTX_ERROR;
    }
    s->en[off / 4] = val;
    return MEMTX_OK;
}

static const MemoryRegionOps cpj_ops = {
    .read_with_attrs = cpj_read,
    .write_with_attrs = cpj_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps cpj_en_ops = {
    .read_with_attrs = cpj_en_read,
    .write_with_attrs = cpj_en_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static int cpj_post_load(void *opaque, int version_id)
{
    A6700CpJpegState *s = opaque;

    for (unsigned n = 0; n < CPJ_UNITS; n++) {
        cpj_update_irq(s, n);
    }
    return 0;
}

static const VMStateDescription vmstate_a6700_cpjpeg = {
    .name = "a6700-cpjpeg",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cpj_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_2DARRAY(regs, A6700CpJpegState, CPJ_UNITS, CPJ_STORE),
        VMSTATE_UINT32_ARRAY(en, A6700CpJpegState, CPJ_EN_WORDS),
        VMSTATE_BOOL_ARRAY(pending, A6700CpJpegState, CPJ_UNITS),
        VMSTATE_UINT32_ARRAY(jobs, A6700CpJpegState, CPJ_UNITS),
        VMSTATE_TIMER_PTR_ARRAY(timer, A6700CpJpegState, CPJ_UNITS),
        VMSTATE_END_OF_LIST()
    }
};

static void cpj_reset(DeviceState *dev)
{
    A6700CpJpegState *s = A6700_CPJPEG(dev);

    for (unsigned n = 0; n < CPJ_UNITS; n++) {
        memset(s->regs[n], 0, CPJ_STORE);
        s->jobs[n] = 0;
        cpj_reset_unit(s, n);
    }
    memset(s->en, 0, sizeof(s->en));
    s->log_count = 0;
}

static void cpj_realize(DeviceState *dev, Error **errp)
{
    A6700CpJpegState *s = A6700_CPJPEG(dev);

    if (!s->dma_mr) {
        error_setg(errp, "a6700-cpjpeg: the 'dma' link (CP system memory) is required");
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, "a6700-cpjpeg-dma");
    for (unsigned n = 0; n < CPJ_UNITS; n++) {
        s->timer[n] = timer_new_ns(QEMU_CLOCK_VIRTUAL, cpj_run, &s->unit[n]);
    }
}

static void cpj_set_ap_bus(Object *obj, bool value, Error **errp)
{
    A6700_CPJPEG(obj)->ap_bus = value;
}

static void cpj_init(Object *obj)
{
    A6700CpJpegState *s = A6700_CPJPEG(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    for (unsigned n = 0; n < CPJ_UNITS; n++) {
        char *name = g_strdup_printf("a6700-cpjpeg-unit%u", n);

        s->unit[n].s = s;
        s->unit[n].n = n;
        memory_region_init_io(&s->unit[n].mr, obj, &cpj_ops, &s->unit[n], name, CPJ_UNIT_SIZE);
        g_free(name);
        sysbus_init_mmio(sbd, &s->unit[n].mr);
        sysbus_init_irq(sbd, &s->irq[n]);
    }
    memory_region_init_io(&s->en_mr, obj, &cpj_en_ops, s, "a6700-cpjpeg-aif-enable",
                          CPJ_EN_SIZE);
    sysbus_init_mmio(sbd, &s->en_mr);
    object_property_add_bool(obj, "ap-bus", NULL, cpj_set_ap_bus);
    object_property_add_link(obj, "dma", TYPE_MEMORY_REGION, (Object **)&s->dma_mr,
                             qdev_prop_allow_set_link_before_realize, OBJ_PROP_LINK_STRONG);
}

static void cpj_class_init(ObjectClass *klass, A6700_CLASS_DATA *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_a6700_cpjpeg;
    dc->realize = cpj_realize;
    device_class_set_legacy_reset(dc, cpj_reset);
}

static const TypeInfo cpj_info = {
    .name          = TYPE_A6700_CPJPEG,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700CpJpegState),
    .instance_init = cpj_init,
    .class_init    = cpj_class_init,
};

static void cpj_register_types(void)
{
    type_register_static(&cpj_info);
}

type_init(cpj_register_types)
