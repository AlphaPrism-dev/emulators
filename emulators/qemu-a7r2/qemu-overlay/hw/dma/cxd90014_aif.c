/*
 * CXD90014 AIF DMA channel group (camera pipeline instances, a5000).
 *
 * The generic AIF driver of av-cam.bin 1.10 (pbl_aif_* at 43895C64..
 * 438967E0) addresses channel k through table 0x43B278D4
 * {group base, channel base, dir | nibble << 8}; a group is
 * base + 0x000 header, channels at base + 0x200 + 0x80 * k
 * (docs/RE_SENSOR_ISP.md §2.4, docs/RE_DISPLAY_SCANOUT.md §2).
 * One instance per group; VPH (0xF3441000) has its own model.
 *
 * Group header:
 *   +0x000  per-channel status nibbles, write-1-to-clear (read 43896484
 *           and 43AB98B6, acked with 0xF << 4k by 43AB98C6 and by the Pig
 *           "done" hook 438964B6).  Bit 0 of a nibble = transfer done OK
 *           (43AB8E64 treats a clear bit 0 as error 8).
 *   +0x004  error status, reads 0 (as in the VPH group)
 *   +0x008  per-channel interrupt enable nibbles, read-modify-write
 *           (43896442; e.g. 0xF3881008 = 0xF000 while channel 3 is
 *           waited for) [? enable meaning inferred]
 *   Interrupt: channel k's output (sysbus IRQ k) is asserted while
 *   (status nibble & enable nibble) != 0.  Only some channels are wired:
 *   the resize/RC groups' channel 1/3 completions are GIC 40..50 (av-cam
 *   ISRs 438CB804.. read and ack the nibble through objects whose status
 *   pointer / nibble index are e.g. {0xF3881000, 3} for IRQ 41).
 * Channel (+0x200 + 0x80 * k):
 *   +0x00  ctrl: bit0 = start / busy (set by 43896588, cleared by 43896614;
 *          pbl_aif_set_func returns -3 while it reads 1, 438965E8)
 *   +0x04  bit31 = running (43896650), bit30 / bit0 set / cleared by driver
 *   +0x08 .. +0x5C  address, size, offsets/counts (43896374, 438964EE,
 *          4389653A) -- read back as written
 * Completion model: a started channel is "running" (+0x04 bit31) until it
 * completes; then ctrl bit0 and +0x04 bit31 clear and status bit 0 of its
 * nibble sets.  With frame-sync=on
 * (front-end groups 0xF3002000 / 0xF3102000) the channel completes at the
 * next frame end of its CamCore unit (GPIO in 0, from cxd90014-campig);
 * otherwise after delay-us (hypothesis: the trigger of the develop /
 * resize engines is not decoded). Only explicitly enabled test sources
 * and memory-to-memory jobs move pixels, plus the paired VDO IIB input
 * when the board supplies a decoded playback surface.
 *
 * GPIO out "done" pulses once per completion (after the status nibbles
 * are set): the IDT develop block (cxd90014-idt) ends its frame on the
 * completion of group 0xF3020000 (docs/RE_RAW_DEVELOP.md §7.2).
 *
 * Debug option (not hardware), docs/RE_LIVEVIEW_IMAGE.md §4 option (a):
 * lv-source=bars|ramp|file:PATH writes one 8-bit luma frame into guest
 * DRAM when channel lv-ch completes, just before its status nibble / IRQ
 * are raised.  The board sets lv-ch = 3 only on the resize group
 * 0xF3881000 (ch26 = RC output = the ch51 live-view buffer); every other
 * instance has lv-ch = -1 and never writes.  The frame follows the
 * channel's own address generator (+0x20 address, +0x24 bytes per line,
 * +0x28 skip after each line, +0x2C lines - 1, outer loops +0x30..+0x44).
 * file: is a binary PGM (P5, maxval <= 255), scaled nearest-neighbour to
 * the programmed geometry.  Default (empty): nothing is written.
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "hw/sysbus.h"
#include "hw/dma/cxd90014_aif.h"
#include "hw/dma/cxd90014_mdma.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/address-spaces.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_CXD_AIF "cxd90014-aif"
OBJECT_DECLARE_SIMPLE_TYPE(AifState, CXD_AIF)

#define AIF_MAXCH 8
#define CH(k)     (0x200 + 0x80 * (k))
#define AIF_SIZE  CH(AIF_MAXCH)

struct AifState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    uint32_t r[AIF_SIZE / 4];
    uint32_t busy;                  /* bit k = channel k started */
    uint64_t base;
    uint32_t nch;
    uint32_t delay_us;
    bool frame_sync;
    QEMUTimer *done;
    qemu_irq irq[AIF_MAXCH];
    qemu_irq done_out;              /* "done": pulse per group completion */
    /* debug live-view source (see header) */
    char *lv_source;
    int32_t lv_ch;
    uint32_t lv_ram_size;
    bool m2m;
    CxdRawFrameFn raw_frame;
    CxdMovieScene *scene;
    void *raw_opaque;
    CxdVdoFrameFn vdo_frame;
    void *vdo_opaque;
    unsigned vdo_side;
    int lv_mode;                    /* LV_* */
    uint8_t *lv_img;                /* file: luma, lv_w x lv_h */
    uint32_t lv_w, lv_h;
    uint32_t lv_frame;
    bool lv_c_warned;
    AifState *rc;
    DeviceState *rc_mdma;
    unsigned rc_side;
};

enum { LV_NONE, LV_BARS, LV_RAMP, LV_FILE };

#define R(o) (s->r[(o) / 4])

static void aif_update(AifState *s)
{
    for (int k = 0; k < s->nch; k++) {
        qemu_set_irq(s->irq[k], (R(0) & R(8) & (0xfu << (4 * k))) != 0);
    }
}

/* luma of the 75 % colour bars (BT.601, full range, black 0x10) */
static const uint8_t lv_bars[8] = { 191, 170, 134, 112, 79, 57, 22, 16 };

static uint8_t lv_sample(AifState *s, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h, uint32_t frame)
{
    if (s->scene && s->scene->current) {
        return s->scene->current[(y * A7R2_MON_H / h) * A7R2_MON_W +
                                 x * A7R2_MON_W / w];
    }
    switch (s->lv_mode) {
    case LV_BARS:
        return lv_bars[(uint64_t)x * 8 / w];
    case LV_RAMP:
        /* diagonal gradient that moves 4 levels per frame */
        return (uint8_t)(((uint64_t)x * 256 / w + (uint64_t)y * 64 / h +
                          frame * 4) & 0xff);
    case LV_FILE:
        return s->lv_img[(uint64_t)y * s->lv_h / h * s->lv_w +
                         (uint64_t)x * s->lv_w / w];
    }
    return 0;
}

/*
 * Write one luma frame along channel k's address generator.  Address
 * generator (docs/RE_LIVEVIEW_IMAGE.md §1.2): after each transfer of +0x24
 * bytes the address advances by +0x24 + ofs0, count0 + 1 times; level n
 * (1..3) repeats level n-1 countn + 1 times and adds ofsn after each
 * repetition.  hypothesis: the outer-loop rule (counts 1..3 are 0 in live
 * view, so only the inner loop is exercised).
 * Bus address A is seen by the CPU at 0x80000000 + A (the RC job gets
 * 0x8CF34000, ch26 is programmed 0x0CF34000; docs/RE_LIVEVIEW_IMAGE.md
 * §2.2).  hypothesis: the bus -> CPU alias.
 */
static void aif_lv_inject(AifState *s, int k)
{
    uint32_t ctrl = R(CH(k)), a = R(CH(k) + 0x20), sz = R(CH(k) + 0x24);
    int32_t ofs[4];
    uint32_t cnt[4];

    for (int n = 0; n < 4; n++) {
        ofs[n] = (int32_t)R(CH(k) + 0x28 + 8 * n);
        cnt[n] = R(CH(k) + 0x2C + 8 * n) + 1;
    }
    /* IIB mode (ctrl bit11) or non-DRAM bus address: not a memory frame */
    if ((ctrl & 0x800) || a >= s->lv_ram_size || !sz || sz > 16384) {
        return;
    }
    /* Check the complete address range, including negative row offsets,
     * before injecting any test pixels. The A7R2's RAM extends to 1 GiB. */
    uint32_t lines = 1;
    int64_t span = sz, low = a, high = a;
    for (int n = 0; n < 4; n++) {
        if (!cnt[n] || cnt[n] > 16384 / lines) {
            return;
        }
        lines *= cnt[n];
        int64_t step = span + ofs[n];
        int64_t delta = (cnt[n] - 1) * step;
        low += MIN(delta, 0);
        high += MAX(delta, 0);
        span = step * cnt[n];
    }
    if (low < 0 || high + sz > s->lv_ram_size) {
        return;
    }
    trace_cxd_aif_inject(s->base, k, a, sz, (uint32_t)lines);

    g_autofree uint8_t *row = g_malloc(sz);
    uint64_t addr = 0x80000000ull + a;
    uint32_t y = 0;
    for (uint32_t i3 = 0; i3 < cnt[3]; i3++) {
        for (uint32_t i2 = 0; i2 < cnt[2]; i2++) {
            for (uint32_t i1 = 0; i1 < cnt[1]; i1++) {
                for (uint32_t i0 = 0; i0 < cnt[0]; i0++, y++) {
                    for (uint32_t x = 0; x < sz; x++) {
                        row[x] = lv_sample(s, x, y, sz, lines, s->lv_frame);
                    }
                    address_space_write(&address_space_memory, addr,
                                        MEMTXATTRS_UNSPECIFIED, row, sz);
                    addr += sz + (int64_t)ofs[0];
                }
                addr += (int64_t)ofs[1];
            }
            addr += (int64_t)ofs[2];
        }
        addr += (int64_t)ofs[3];
    }
    s->lv_frame++;
}

/*
 * Adapted from Kagander's A6000 model, AlphaPrism-dev/emulators
 * 397cf29f, hw/dma/cxd90014_aif.c (GPL-2.0-or-later).
 * Memory-to-memory job of a resize unit (property m2m, set by the board
 * for the scaler groups; Playback: the picture the JPEG
 * codec decoded is scaled into the display buffer): channel 0 reads and
 * channel 1 writes DRAM, both without the IIB bit 0x800, both packed
 * 4:2:2 (U Y V Y).  The scaler itself is not decoded; the read window is
 * mapped onto the write window, nearest neighbour, in pixel pairs.
 * av-cam programs one job with a window of 1784 -> 960 pixels for a
 * picture of 3000 -> 1616 while the display layer then shows 1664 pixels
 * of each line, so the same mapping is continued to the end of the read
 * and write lines (window plus the "skip" part).
 * hypothesis: that continuation (how the hardware covers the rest of the
 * line is not known).
 */
static void aif_m2m(AifState *s)
{
    uint32_t ia, ilb, ipitch, il, oa, olb, opitch, ol;
    g_autofree uint8_t *in = NULL, *out = NULL;

    if (!s->m2m || s->frame_sync || s->nch < 2 || (s->busy & 3) != 3 ||
        ((R(CH(0)) | R(CH(1))) & 0x800)) {
        return;
    }
    ia = R(CH(0) + 0x20); ilb = R(CH(0) + 0x24);
    ipitch = ilb + R(CH(0) + 0x28); il = R(CH(0) + 0x2C) + 1;
    oa = R(CH(1) + 0x20); olb = R(CH(1) + 0x24);
    opitch = olb + R(CH(1) + 0x28); ol = R(CH(1) + 0x2C) + 1;
    if (!ia || !oa || ilb < 4 || olb < 4 || ipitch > 32768 ||
        opitch > 32768 || ipitch < ilb || opitch < olb ||
        !il || !ol || il > 8192 || ol > 8192 ||
        (uint64_t)ia + (uint64_t)il * ipitch > 0x40000000 ||
        (uint64_t)oa + (uint64_t)ol * opitch > 0x40000000) {
        return;
    }
    /* 4.01 UHD playback. Each scaler reads 64 extra bytes across
     * the seam. Discard that margin on the inner edge of each half.
     * Read only the active window, including on the final right row. */
    bool split = (s->base == 0xf31a1000 || s->base == 0xf31b1000) &&
                 R(CH(0)) == 0x2003 && R(CH(1)) == 3 &&
                 ipitch == 3840 && ilb == 1984 && il == 2160 &&
                 opitch == 2048 && olb == 1024 && ol == 576;
    if (split) {
        ia += s->base == 0xf31b1000 ? 64 : 0;
        ilb = 1920;
    }
    in = g_malloc(ipitch);
    out = g_malloc(opitch);
    for (uint32_t y = 0; y < ol; y++) {
        uint32_t sy = (uint64_t)y * il / ol, n = 0;

        if (address_space_read(&address_space_memory,
                               (hwaddr)(ia | 0x80000000u) +
                               (uint64_t)sy * ipitch,
                               MEMTXATTRS_UNSPECIFIED, in,
                               split ? ilb : ipitch) != MEMTX_OK) {
            return;
        }
        if (!(R(CH(1)) & 0x2000)) {
            /* The write channel without bit 0x2000 (read 0x2001, write
             * 0x1): a small picture inside a larger buffer (Playback
             * histogram view 1620 -> 210 pixels at x 144 of a 640 pixel
             * layer, index thumbnails 160 -> 134 on a 1280 pixel sheet,
             * the zoom navigator).  Same U Y V Y pairs; only the window
             * is written, the rest of the line belongs to others.
             * hypothesis: that this is what bit 0x2000 selects. */
            for (uint32_t x = 0; x < olb / 4; x++, n += 4) {
                uint64_t sx = (uint64_t)x * (ilb / 4) / (olb / 4);
                memcpy(out + 4 * x, in + 4 * sx, 4);
            }
            address_space_write(&address_space_memory,
                                (hwaddr)(oa | 0x80000000u) +
                                (uint64_t)y * opitch,
                                MEMTXATTRS_UNSPECIFIED, out, n);
            continue;
        }
        for (uint32_t x = 0; x < opitch / 4; x++, n += 4) {
            uint64_t sx = (uint64_t)x * (ilb / 4) / (olb / 4);

            if (4 * sx + 4 > ipitch) {
                stl_le_p(out + 4 * x, 0x10801080);      /* black */
                continue;
            }
            memcpy(out + 4 * x, in + 4 * sx, 4);
        }
        address_space_write(&address_space_memory,
                            (hwaddr)(oa | 0x80000000u) + (uint64_t)y * opitch,
                            MEMTXATTRS_UNSPECIFIED, out, n);
    }
}

/* APL +0x420 supplies a 1920x540 UYVY monitor. The optional +0x4a4
 * model assumes 3840x2160 byte luma. Match both to the same scene and
 * frame, with each unit writing only its own half of every row. */
static void aif_movie_half(AifState *s, unsigned unit, uint32_t bus,
                           uint32_t frame, bool monitor)
{
    enum { PITCH = 3840, HALF = PITCH / 2 };
    const unsigned rows = monitor ? 540 : 2160;
    uint8_t row[HALF];

    if (unit > 1 || s->lv_mode == LV_NONE ||
        (s->lv_mode == LV_FILE && !s->lv_img) ||
        bus <= unit * HALF || (bus & 3) ||
        (uint64_t)bus - unit * HALF + PITCH * rows > s->lv_ram_size) {
        return;
    }
    for (unsigned y = 0; y < rows; y++) {
        if (s->scene && s->scene->current) {
            const uint8_t *pixels = s->scene->current;
            unsigned sy = y * A7R2_MON_H / rows;
            const uint8_t *yr = pixels + sy * A7R2_MON_W;
            const uint8_t *uv = pixels + A7R2_MON_W * (A7R2_MON_H + sy / 2);
            for (unsigned x = 0; x < HALF; x++) {
                unsigned sx = (unit * HALF + x) * A7R2_MON_W / PITCH;
                row[x] = monitor && !(x & 1) ? uv[(sx & ~1u) + ((x >> 1) & 1)] : yr[sx];
            }
        } else if (monitor) {
            for (unsigned x = 0; x < HALF; x += 2) {
                row[x] = 128;
                row[x + 1] = lv_sample(s, (unit * HALF + x) / 2, y,
                                       PITCH / 2, rows, frame);
            }
        } else {
            for (unsigned x = 0; x < HALF; x++) {
                row[x] = lv_sample(s, unit * HALF + x, y, PITCH, rows, frame);
            }
        }
        if (address_space_write(&address_space_memory,
                                0x80000000ull + bus + y * PITCH,
                                MEMTXATTRS_UNSPECIFIED, row, HALF) != MEMTX_OK) {
            return;
        }
    }
}

void cxd90014_aif_movie_preview(DeviceState *dev, unsigned unit, uint32_t bus,
                                uint32_t frame)
{
    aif_movie_half(CXD_AIF(dev), unit, bus, frame, true);
}

void cxd90014_aif_movie_luma(DeviceState *dev, unsigned unit, uint32_t bus,
                             uint32_t frame)
{
    aif_movie_half(CXD_AIF(dev), unit, bus, frame, false);
}

void cxd90014_aif_set_scene(DeviceState *dev, CxdMovieScene *scene)
{
    CXD_AIF(dev)->scene = scene;
}

void cxd90014_aif_set_raw(DeviceState *dev, CxdRawFrameFn frame, void *opaque)
{
    AifState *s = CXD_AIF(dev);

    s->raw_frame = frame;
    s->raw_opaque = opaque;
}

/* AlphaPrism E0822: all stripes address one compressed frame. 7RM2 4.01
 * programs FE1 ch0 in five consecutive jobs: every third row, then four
 * overlapping vertical stripes. Only accept physical DDR and in-row
 * transfers. The last observed stripe ends at column 7968, leaving 32
 * padding bytes untouched on rows outside the first job. */
static void aif_raw_complete(AifState *s)
{
    uint32_t addr = R(CH(0) + 0x20);
    uint32_t width = R(CH(0) + 0x24);
    uint32_t skip = R(CH(0) + 0x28);
    uint32_t lines = R(CH(0) + 0x2c) + 1;
    uint32_t base = addr & ~0xfffffu;
    uint32_t offset = addr - base;
    uint32_t size = A7R2_RAW_WIDTH * A7R2_RAW_HEIGHT;
    bool third = lines == DIV_ROUND_UP(A7R2_RAW_HEIGHT, 3) &&
                 !offset && width == A7R2_RAW_WIDTH &&
                 skip == 2 * A7R2_RAW_WIDTH;
    bool stripe = lines == A7R2_RAW_HEIGHT && width &&
                  width <= A7R2_RAW_WIDTH && skip == A7R2_RAW_WIDTH - width &&
                  offset < A7R2_RAW_WIDTH && !(offset & 31) && !(width & 31) &&
                  offset + width <= A7R2_RAW_WIDTH;

    if ((!stripe && !third) || R(CH(0)) != 3 ||
        base < 0x80000000u || base > 0xc0000000u - size ||
        R(CH(0) + 0x34) || R(CH(0) + 0x3c) || R(CH(0) + 0x44)) {
        return;
    }
    const uint8_t *frame = s->raw_frame(s->raw_opaque);
    for (uint32_t y = 0; y < lines; y++, offset += width + skip) {
        if (offset >= size ||
            address_space_write(&address_space_memory, base + offset,
                                MEMTXATTRS_UNSPECIFIED, frame + offset,
                                MIN(width, size - offset)) != MEMTX_OK) {
            return;
        }
    }
}

void cxd90014_aif_set_rc(DeviceState *dev, DeviceState *rc,
                         DeviceState *mdma, unsigned side)
{
    AifState *s = CXD_AIF(dev);

    s->rc = CXD_AIF(rc);
    s->rc_mdma = mdma;
    s->rc_side = side;
}

/*
 * 4.01's RC request objects for the IIB path wait on nibble 3. The
 * separate DRAM path waits on nibble 1. Use completion of the matching
 * SPICA input as the consumption boundary (timing hypothesis). Never
 * start the old channel 3 DRAM descriptor or touch the live-view buffer.
 */
static void aif_rc_consume(AifState *s)
{
    AifState *rc = s->rc;

    if (rc && (s->busy & 1) && !(rc->busy & 8) && !(rc->r[0] & 0x1000) &&
        cxd90014_mdma_rc_consume(s->rc_mdma, s->rc_side, R(CH(0)),
                                 R(CH(0) + 0x20), R(CH(0) + 0x24))) {
        rc->r[0] |= 1u << 12;
        trace_cxd_aif_done(rc->base, 8);
        aif_update(rc);
    }
}

void cxd90014_aif_set_vdo(DeviceState *dev, CxdVdoFrameFn frame, void *opaque,
                          unsigned side)
{
    AifState *s = CXD_AIF(dev);

    assert(side <= 1);
    s->vdo_frame = frame;
    s->vdo_opaque = opaque;
    s->vdo_side = side;
}

/* The two VFX units consume the same VDO picture over IIB and each
 * write half a line to the ARM-selected DDR slot. Model the observed
 * 3840-byte pitch as 1920 packed UYVY pixels at full vertical resolution.
 * The horizontal filter and chroma siting are approximations. */
static void aif_vdo_complete(AifState *s)
{
    enum { PITCH = A7R2_VDO_WIDTH, HALF = PITCH / 2, H = A7R2_VDO_HEIGHT };
    unsigned side = s->vdo_side;
    uint32_t addr = R(CH(3) + 0x20);
    uint32_t base = addr - side * HALF;
    uint8_t row[HALF];

    if ((s->busy & 9) != 9 || R(CH(0)) != (0x803 | side << 16) ||
        R(CH(0) + 0x20) != 0x60000000 || R(CH(0) + 0x24) != PITCH ||
        R(CH(0) + 0x28) || R(CH(0) + 0x2c) != H - 1 ||
        R(CH(3)) != 3 || R(CH(3) + 0x24) != HALF ||
        R(CH(3) + 0x28) != HALF || R(CH(3) + 0x2c) != H - 1 ||
        R(CH(3) + 0x34) || R(CH(3) + 0x3c) || R(CH(3) + 0x44) ||
        (base & 63) || base < 0x80000000u || base > 0xc0000000u - PITCH * H) {
        return;
    }
    const uint8_t *nv12 = s->vdo_frame(s->vdo_opaque, side, base);
    if (!nv12) {
        return;
    }
    for (unsigned y = 0; y < H; y++) {
        const uint8_t *luma = nv12 + y * PITCH + side * HALF;
        const uint8_t *uv = nv12 + (H + y / 2) * PITCH + side * HALF;
        for (unsigned x = 0; x < HALF; x += 4) {
            row[x] = uv[x];
            row[x + 1] = luma[x];
            row[x + 2] = uv[x + 1];
            row[x + 3] = luma[x + 2];
        }
        if (address_space_write(&address_space_memory, addr + y * PITCH,
                                MEMTXATTRS_UNSPECIFIED, row, HALF) != MEMTX_OK) {
            return;
        }
    }
}

static void aif_complete(AifState *s)
{
    if (!s->busy) {
        return;
    }
    trace_cxd_aif_done(s->base, s->busy);
    if (s->raw_frame && (s->busy & 1)) {
        aif_raw_complete(s);
    }
    if (s->vdo_frame) {
        aif_vdo_complete(s);
    }
    aif_m2m(s);
    aif_rc_consume(s);
    if (s->lv_mode != LV_NONE && s->lv_ch >= 0 && s->lv_ch < s->nch &&
        (s->busy & (1u << s->lv_ch))) {
        /* chroma is not invented: report a second write channel (ch25 =
         * nibble 1 of the RC group, never started in live view) once */
        if ((s->busy & 2) && !(R(CH(1)) & 0x800) && !s->lv_c_warned) {
            s->lv_c_warned = true;
            qemu_log_mask(LOG_UNIMP, "cxd90014-aif: 0x%08" PRIx64
                          " ch1 (C plane?) started with the live-view "
                          "channel, addr 0x%08x size 0x%x: not filled\n",
                          s->base, R(CH(1) + 0x20), R(CH(1) + 0x24));
        }
        aif_lv_inject(s, s->lv_ch);
    }
    for (int k = 0; k < s->nch; k++) {
        if (s->busy & (1u << k)) {
            R(CH(k)) &= ~1u;
            R(CH(k) + 4) &= ~0x80000000u;
            R(0) |= 1u << (4 * k);
        }
    }
    s->busy = 0;
    aif_update(s);
    qemu_irq_pulse(s->done_out);
}

static void aif_timer(void *opaque)
{
    aif_complete(opaque);
}

static void aif_frame(void *opaque, int n, int level)
{
    AifState *s = opaque;
    if (level && s->frame_sync) {
        aif_complete(s);
    }
}

static uint64_t aif_read(void *opaque, hwaddr off, unsigned size)
{
    AifState *s = opaque;

    if (off == 0x004) {
        return 0;
    }
    if (off == 0x000) {
        trace_cxd_aif_status(s->base, R(0));
    }
    if (off >= CH(s->nch) || (off >= 0x00C && off < CH(0))) {
        qemu_log_mask(LOG_UNIMP, "cxd90014-aif: rd 0x%08" HWADDR_PRIx
                      " -> 0x%x\n", s->base + off, R(off));
    }
    return R(off);
}

static void aif_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    AifState *s = opaque;

    if (off == 0x000) {
        R(off) &= ~v;
        aif_update(s);
        return;
    }
    if (off >= CH(s->nch) || (off >= 0x00C && off < CH(0))) {
        qemu_log_mask(LOG_UNIMP, "cxd90014-aif: wr 0x%08" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", s->base + off, v);
    }
    if (off >= CH(0) && off < CH(s->nch) && (off & 0x7f) == 0) {
        int k = (off - CH(0)) / 0x80;
        bool was = R(off) & 1;
        R(off) = v;
        if ((v & 1) && !was) {
            trace_cxd_aif_start(s->base, k, (uint32_t)v, R(off + 0x20),
                                R(off + 0x24));
            s->busy |= 1u << k;
            R(off + 4) |= 0x80000000u;
            if (!s->frame_sync) {
                timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          (int64_t)s->delay_us * SCALE_US);
            }
        } else if (!(v & 1) && was) {
            /* stopped by the driver (43896614) */
            s->busy &= ~(1u << k);
            R(off + 4) &= ~0x80000000u;
        }
        return;
    }
    if (off >= CH(0) && (off & 0x7f) == 4) {
        /* bit31 is the hardware "running" flag */
        R(off) = (v & ~0x80000000u) | (R(off) & 0x80000000u);
        return;
    }
    R(off) = v;
    if (off == 0x008) {
        aif_update(s);
    }
}

static const MemoryRegionOps aif_ops = {
    .read = aif_read, .write = aif_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void aif_reset(DeviceState *dev)
{
    AifState *s = CXD_AIF(dev);
    memset(s->r, 0, sizeof(s->r));
    s->busy = 0;
    timer_del(s->done);
    aif_update(s);
}

/* binary PGM: "P5" ws width ws height ws maxval single-ws data (# comments) */
static bool lv_load_pgm(AifState *s, const char *path, Error **errp)
{
    g_autofree char *buf = NULL;
    gsize len;
    g_autoptr(GError) gerr = NULL;
    unsigned long v[3];
    size_t p = 2;

    if (!g_file_get_contents(path, &buf, &len, &gerr)) {
        error_setg(errp, "cxd90014-aif: lv-source: %s", gerr->message);
        return false;
    }
    if (len < 2 || buf[0] != 'P' || buf[1] != '5') {
        error_setg(errp, "cxd90014-aif: lv-source: '%s' is not a binary "
                   "PGM (P5)", path);
        return false;
    }
    for (int i = 0; i < 3; i++) {
        for (;;) {
            while (p < len && g_ascii_isspace(buf[p])) {
                p++;
            }
            if (p < len && buf[p] == '#') {
                while (p < len && buf[p] != '\n') {
                    p++;
                }
                continue;
            }
            break;
        }
        if (p >= len || !g_ascii_isdigit(buf[p])) {
            error_setg(errp, "cxd90014-aif: lv-source: '%s': bad PGM "
                       "header", path);
            return false;
        }
        v[i] = 0;
        while (p < len && g_ascii_isdigit(buf[p]) && v[i] < 100000) {
            v[i] = v[i] * 10 + (buf[p++] - '0');
        }
    }
    if (p >= len || !g_ascii_isspace(buf[p])) {
        error_setg(errp, "cxd90014-aif: lv-source: '%s': bad PGM header",
                   path);
        return false;
    }
    p++;
    if (!v[0] || !v[1] || v[0] > 16384 || v[1] > 16384) {
        error_setg(errp, "cxd90014-aif: lv-source: '%s': bad size %lux%lu",
                   path, v[0], v[1]);
        return false;
    }
    if (!v[2] || v[2] > 255) {
        error_setg(errp, "cxd90014-aif: lv-source: '%s': maxval %lu "
                   "(only 8-bit PGM is supported)", path, v[2]);
        return false;
    }
    if (len - p < (size_t)v[0] * v[1]) {
        error_setg(errp, "cxd90014-aif: lv-source: '%s': truncated "
                   "(%zu of %lu data bytes)", path, len - p, v[0] * v[1]);
        return false;
    }
    s->lv_w = v[0];
    s->lv_h = v[1];
    s->lv_img = g_malloc((size_t)s->lv_w * s->lv_h);
    for (size_t i = 0; i < (size_t)s->lv_w * s->lv_h; i++) {
        s->lv_img[i] = MIN(255u, (uint8_t)buf[p + i] * 255u / v[2]);
    }
    return true;
}

static void aif_realize(DeviceState *dev, Error **errp)
{
    AifState *s = CXD_AIF(dev);
    if (s->nch < 1 || s->nch > AIF_MAXCH) {
        error_setg(errp, "cxd90014-aif: nch must be 1..%d", AIF_MAXCH);
        return;
    }
    s->lv_mode = LV_NONE;
    if (s->lv_source && *s->lv_source) {
        const char *path;
        if (!strcmp(s->lv_source, "bars")) {
            s->lv_mode = LV_BARS;
        } else if (!strcmp(s->lv_source, "ramp")) {
            s->lv_mode = LV_RAMP;
        } else if (strstart(s->lv_source, "file:", &path) && *path) {
            s->lv_mode = LV_FILE;
            /* -global reaches every group: load only where it is used */
            if (s->lv_ch >= 0 && !lv_load_pgm(s, path, errp)) {
                return;
            }
        } else {
            error_setg(errp, "cxd90014-aif: lv-source must be empty, "
                       "'bars', 'ramp' or 'file:PATH' (got '%s')",
                       s->lv_source);
            return;
        }
    }
    memory_region_init_io(&s->mr, OBJECT(dev), &aif_ops, s, "aif",
                          CH(s->nch));
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    for (int k = 0; k < AIF_MAXCH; k++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq[k]);
    }
}

static void aif_init(Object *obj)
{
    AifState *s = CXD_AIF(obj);
    qdev_init_gpio_in(DEVICE(obj), aif_frame, 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->done_out, "done", 1);
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, aif_timer, s);
}

static const Property aif_props[] = {
    DEFINE_PROP_UINT64("base", AifState, base, 0),      /* log only */
    DEFINE_PROP_UINT32("nch", AifState, nch, AIF_MAXCH),
    DEFINE_PROP_UINT32("delay-us", AifState, delay_us, 2000),
    DEFINE_PROP_BOOL("frame-sync", AifState, frame_sync, false),
    DEFINE_PROP_BOOL("m2m", AifState, m2m, false),
    /* debug, not hardware: live-view frame source (see header) */
    DEFINE_PROP_STRING("lv-source", AifState, lv_source),
    DEFINE_PROP_UINT32("lv-ram-size", AifState, lv_ram_size, 0x20000000),
    DEFINE_PROP_INT32("lv-ch", AifState, lv_ch, -1),  /* set by the board */
};

static void aif_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = aif_realize;
    device_class_set_legacy_reset(dc, aif_reset);
    device_class_set_props(dc, aif_props);
}

static const TypeInfo aif_info = {
    .name = TYPE_CXD_AIF,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AifState),
    .instance_init = aif_init,
    .class_init = aif_class_init,
};

static void aif_register(void)
{
    type_register_static(&aif_info);
}
type_init(aif_register)
