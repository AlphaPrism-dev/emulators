/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/hw/misc/cxd90014_zima.c.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator, there as part of hw/misc/cxd90014_sa.c); not
 * part of voxivoid/a6000-qemu.
 */
/*
 * ZIMA still JPEG codec, high level (cores 0 / 1 = "ZMA0" / "ZMA1").
 *
 * The commands arrive through the SA core's mailboxes (cxd90014_sa.c,
 * cxd90014_sa_set_command_hle): mailbox word 0 = uid << 24 |
 * operation << 8, word 1 = descriptor PA.  The SA model answers with
 * factor bit 0 of the same source after this handler has run.
 * av-cam's DGI JPEG layer (tsk_jpeg, "src/dgi_jpeg_*.c") sends:
 *   0x11  decode a picture for Playback
 *   0x13  fill a YC surface (thumbnail letterbox bars)
 *   0x14  movie preview and thumbnail (1280x720 and 160x120)
 *   0x16  encode one picture (screennail 1616x1080, thumbnail 160x120)
 *   0x18  "tanz ready": start of a strip ("tanzaku") encode
 *   0x19  "tanz encode": one vertical strip of the 24M still; 125 strips,
 *         alternating between sources A and B
 *   0x1A  "tanz sort" (source C): merge the strips into the final scan
 * Descriptor (0x16 / 0x18 / 0x19), little endian:
 *   +0x04  bits 0-6 = byte offset of the scan data in its first 0x80 block
 *   +0x18  width in MCUs, +0x1C height, +0x20 width in pixels
 *   +0x44  scan data bus address (0x80 aligned), +0x48 space left
 *   +0x54  (0x19) per-strip row table, +0x5C report bus address
 *   +0x80 / +0xC0  quantiser tables, zigzag order, as big-endian words
 *   +0x110 extent count, +0x120.. extents {length | 1, bus address}
 * Sort descriptor: +0x00 strips, +0x04 MCU rows, +0x08 / +0x0C lists of
 * the strip scan / row-table addresses, +0x10 output address (just behind
 * the header av-cam wrote: DQT, DHT, SOF0, SOS), +0x14 space, +0x24
 * report address.  Bus address + 0x80000000 = PA.
 * Report: { 0, status, code length }; av-cam accepts status 1 or 2
 * (dgis_jpeg_tanz_sort_check_zima_rpt 4393B0D2, field +4).
 *
 * SIMULATED. JPEG and compressed RAW share a source. The model does
 * not develop the guest's RAW buffer. The source is a binary
 * PGM / PPM file (P5 / P6, 8 bit), cropped to the frame's 3:2, or colour
 * bars when the property is empty.  0x16 writes a real scan; the strips
 * only report a length and 0x1A writes the whole scan of the picture
 * described by the header in the output buffer.  hypothesis: the strip
 * lengths (only their sum against +0x48 seems to matter), the fill report
 * and that EOI belongs to the codec's output.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/dma/cxd90014_aif.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "qemu/bswap.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "hw/misc/cxd90014_zima.h"
#include "cxd90014_jpeg.h"

struct CxdZima {
    unsigned index;                 /* SA core */
    uint8_t jq[2][64];              /* JPEG quantiser tables, zigzag */
    uint32_t tanz_w;                /* strip widths so far */
    CxdStill *still;
};

CxdZima *cxd90014_zima_new(unsigned index, CxdStill *still)
{
    CxdZima *s = g_new0(CxdZima, 1);

    s->index = index;
    s->still = still;
    return s;
}

#define SA_BUS(a)   ((hwaddr)(a) | 0x80000000u)

/* A7R II has 1 GiB of DDR. Reject descriptors and transfers outside
 * that window, including those that would wrap or target MMIO. */
static bool sa_ram(hwaddr addr, size_t bytes)
{
    return addr >= 0x80000000 && addr < 0xc0000000 &&
           bytes <= 0xc0000000 - addr;
}

typedef struct { unsigned w, h, ch; uint8_t *px; } SaPic;

struct CxdStill {
    SaPic pic;
    uint8_t *raw;
    CxdMovieScene *movie;
};

void cxd90014_still_set_movie(CxdStill *still, CxdMovieScene *scene)
{
    still->movie = scene;
}

/* binary PGM / PPM, maxval 255 */
static bool sa_load_pnm(const char *path, SaPic *p)
{
    g_autofree char *buf = NULL;
    gsize len, pos = 2;
    unsigned v[3];

    if (!g_file_get_contents(path, &buf, &len, NULL) || len < 8 ||
        buf[0] != 'P' || (buf[1] != '5' && buf[1] != '6') ||
        !g_ascii_isspace(buf[2])) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        while (pos < len && (g_ascii_isspace(buf[pos]) || buf[pos] == '#')) {
            if (buf[pos] == '#') {
                while (pos < len && buf[pos] != '\n') {
                    pos++;
                }
            } else {
                pos++;
            }
        }
        v[i] = 0;
        while (pos < len && g_ascii_isdigit(buf[pos])) {
            v[i] = v[i] * 10 + (buf[pos++] - '0');
            if (v[i] > 16384) {
                return false;
            }
        }
        if (pos == len || !g_ascii_isspace(buf[pos])) {
            return false;
        }
    }
    pos++;                              /* single whitespace */
    p->ch = buf[1] == '6' ? 3 : 1;
    if (!v[0] || !v[1] || v[0] > 16384 || v[1] > 16384 || v[2] != 255 ||
        pos + (gsize)v[0] * v[1] * p->ch > len) {
        return false;
    }
    p->w = v[0];
    p->h = v[1];
    p->px = g_memdup2(buf + pos, (gsize)v[0] * v[1] * p->ch);
    return true;
}

/* 75 % colour bars over a grey ramp */
static void sa_test_pic(SaPic *p)
{
    static const uint8_t bar[8][3] = {
        { 191, 191, 191 }, { 191, 191, 0 }, { 0, 191, 191 }, { 0, 191, 0 },
        { 191, 0, 191 }, { 191, 0, 0 }, { 0, 0, 191 }, { 16, 16, 16 }
    };

    p->w = 768;
    p->h = 512;
    p->ch = 3;
    p->px = g_malloc(p->w * p->h * 3);
    for (unsigned y = 0; y < p->h; y++) {
        for (unsigned x = 0; x < p->w; x++) {
            uint8_t *o = p->px + (y * p->w + x) * 3;
            if (y < p->h * 3 / 4) {
                memcpy(o, bar[x * 8 / p->w], 3);
            } else {
                o[0] = o[1] = o[2] = x * 255 / (p->w - 1);
            }
        }
    }
}

CxdStill *cxd90014_still_new(const char *source, Error **errp)
{
    CxdStill *still = g_new0(CxdStill, 1);
    const char *path;

    if (!source || !*source || !strcmp(source, "bars")) {
        sa_test_pic(&still->pic);
    } else if (!strstart(source, "file:", &path) ||
               !sa_load_pnm(path, &still->pic)) {
        error_setg(errp, "still-source '%s': expected bars or file:PATH "
                   "(readable P5/P6, maxval 255)", source);
        g_free(still);
        return NULL;
    }
    return still;
}

/* Block packer and level conversion adapted from AlphaPrism-dev/
 * prism-research c9acb6d, emulators/qemu-a6400/qemu-overlay/hw/misc/
 * cxd90045_jpeg.c (GPL-2.0-or-later). The ILCE-7RM2 4.01 ARW has
 * the same tag 0x7010 values as the two E0822 cameras.
 */
/*
 * Sony ARW 2.3 (cRAW2, Compression=32767) 128-bit (16-byte) block format
 * (as decoded by LibRaw sony_arw2_load_raw and rawspeed
 * SonyArw2Decompressor):
 *   bits [10:0]   : 11-bit max code
 *   bits [21:11]  : 11-bit min code
 *   bits [25:22]  : 4-bit imax index (0..15)
 *   bits [29:26]  : 4-bit imin index (0..15, != imax)
 *   bits [127:30] : 14 x 7-bit unsigned deltas ((p - min) >> sh), sh the
 *                   smallest of 0..4 with max - min < 128 << sh
 * One block holds 16 pixels of one colour: a 32-pixel span of a Bayer row is
 * two blocks, the even columns first, then the odd ones.  LibRaw maps a code
 * p to curve[p << 1] of the file's tone curve (SubIFD tag 0x7010); dcraw
 * stores that value >> 2.
 */
static void craw2_pack_block16(const uint16_t codes11[16],
                                 uint8_t out_block[16])
{
    uint16_t p11[16];
    uint16_t max_v = 0, min_v = 0x7FF;
    unsigned imax = 0, imin = 1;

    for (unsigned i = 0; i < 16; i++) {
        uint16_t v = codes11[i] & 0x7FFU;
        p11[i] = v;
        if (i == 0 || v > max_v) {
            max_v = v;
            imax = i;
        }
    }
    imin = (imax == 0) ? 1 : 0;
    min_v = p11[imin];
    for (unsigned i = 0; i < 16; i++) {
        if (i != imax && p11[i] < min_v) {
            min_v = p11[i];
            imin = i;
        }
    }

    uint16_t span = max_v - min_v;
    unsigned sh = 0;
    while (sh < 4 && (span >> sh) > 127) {
        sh++;
    }

    memset(out_block, 0, 16);
    uint32_t hdr = (uint32_t)(max_v & 0x7FFU) |
                   ((uint32_t)(min_v & 0x7FFU) << 11) |
                   ((uint32_t)(imax & 0xFU) << 22) |
                   ((uint32_t)(imin & 0xFU) << 26);
    out_block[0] = hdr & 0xFFU;
    out_block[1] = (hdr >> 8) & 0xFFU;
    out_block[2] = (hdr >> 16) & 0xFFU;
    out_block[3] = (hdr >> 24) & 0x3FU;

    unsigned bitpos = 30;
    for (unsigned i = 0; i < 16; i++) {
        if (i == imax || i == imin) {
            continue;
        }
        uint32_t d = ((uint32_t)(p11[i] - min_v) >> sh) & 0x7FU;
        unsigned byte_idx = bitpos >> 3;
        unsigned bit_off = bitpos & 7U;
        out_block[byte_idx] |= (uint8_t)(d << bit_off);
        if (bit_off + 7U > 8U) {
            out_block[byte_idx + 1] |= (uint8_t)(d >> (8U - bit_off));
        }
        bitpos += 7U;
    }
}

/*
 * The tone curve the firmware writes to SubIFD tag 0x7010 (8000, 10400,
 * 12900, 14100 in ILCE-7RM4A 1.13 and ILCE-6400 2.00 files, E0822): knees
 * at 12-bit index tag >> 2, slope 1, 2, 4, 8 and 16 between them.
 */
static uint32_t craw2_curve14(unsigned j)
{
    static const uint16_t knee[6] = { 0, 2000, 2600, 3225, 3525, 4095 };
    uint32_t v = 0;

    for (unsigned i = 0; i < 5; i++) {
        if (j <= knee[i]) {
            break;
        }
        v += (uint32_t)(MIN(j, knee[i + 1]) - knee[i]) << i;
    }
    return v;
}

static uint16_t craw2_code_for_level(uint16_t level14)
{
    unsigned lo = 0, hi = 0x7FF;

    /* smallest code p with curve[p << 1] >= level14 */
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (craw2_curve14(mid << 1) >= level14) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return (uint16_t)lo;
}


/* Same source and bilinear centre crop as the JPEG path. The 4.01 crop
 * starts at (0,0). Mask unused pixels on the right and bottom at black.
 * This is an ideal RGGB sampler, without camera colour or optics. */
const uint8_t *cxd90014_still_raw(void *opaque)
{
    CxdStill *still = opaque;
    const unsigned w = 7952, h = 5304;
    const SaPic *p = &still->pic;
    uint16_t lut[256];
    unsigned cw = p->w, ch = (uint64_t)p->w * h / w;

    if (still->raw) {
        return still->raw;
    }
    if (ch > p->h) {
        ch = p->h;
        cw = (uint64_t)p->h * w / h;
    }
    cw = MAX(cw, 1u);
    ch = MAX(ch, 1u);
    for (unsigned i = 0; i < 256; i++) {
        double c = i / 255.0;
        double linear = c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);

        lut[i] = craw2_code_for_level(512 + (unsigned)(linear * 14848 + 0.5));
    }
    still->raw = g_malloc(A7R2_RAW_WIDTH * A7R2_RAW_HEIGHT);
    for (unsigned y = 0; y < A7R2_RAW_HEIGHT; y++) {
        uint8_t *row = still->raw + y * A7R2_RAW_WIDTH;
        unsigned fy = (uint64_t)MIN(y, h - 1) * (ch - 1) * 256 / (h - 1);
        unsigned sy = (p->h - ch) / 2 + (fy >> 8);
        unsigned wy = fy & 255;
        const uint8_t *top = p->px + (size_t)sy * p->w * p->ch;
        const uint8_t *bot = sy + 1 < p->h ? top + p->w * p->ch : top;

        for (unsigned x = 0; x < A7R2_RAW_WIDTH; x += 32) {
            for (unsigned odd = 0; odd < 2; odd++) {
                unsigned chan = p->ch == 3 ? (y & 1) + odd : 0;
                uint16_t codes[16];

                for (unsigned k = 0; k < 16; k++) {
                    unsigned dx = x + 2 * k + odd;
                    if (dx >= w || y >= h) {
                        codes[k] = lut[0];
                        continue;
                    }
                    unsigned fx = (uint64_t)dx * (cw - 1) * 256 / (w - 1);
                    unsigned sx = (p->w - cw) / 2 + (fx >> 8);
                    unsigned wx = fx & 255;
                    unsigned a = sx * p->ch + chan;
                    unsigned b = sx + 1 < p->w ? a + p->ch : a;
                    unsigned u = top[a] * (256 - wx) + top[b] * wx;
                    unsigned v = bot[a] * (256 - wx) + bot[b] * wx;
                    codes[k] = lut[(u * (256 - wy) + v * wy) >> 16];
                }
                craw2_pack_block16(codes, row + x + odd * 16);
            }
        }
    }
    return still->raw;
}

/* Render the still source into a w x h 4:2:2 frame: the centre crop of the
 * source with the frame's 3:2 aspect, bilinear, between two black bars of
 * `bar` lines (the thumbnail's letterbox). */
static void sa_render(CxdZima *s, unsigned w, unsigned h, unsigned bar,
                      uint8_t *yp, uint8_t *cb, uint8_t *cr)
{
    const SaPic p = s->still->pic;
    unsigned ch = h - 2 * bar, cw, chh, x0, y0;
    g_autofree uint8_t *row = g_malloc(w * 3);

    /* crop to w : ch */
    cw = p.w;
    chh = (uint64_t)p.w * ch / w;
    if (chh > p.h) {
        chh = p.h;
        cw = (uint64_t)p.h * w / ch;
    }
    cw = MAX(1u, cw);
    chh = MAX(1u, chh);
    x0 = (p.w - cw) / 2;
    y0 = (p.h - chh) / 2;

    memset(yp, 16, (size_t)w * h);
    memset(cb, 128, (size_t)(w / 2) * h);
    memset(cr, 128, (size_t)(w / 2) * h);
    for (unsigned y = 0; y < ch; y++) {
        uint32_t fy = (uint64_t)y * (chh - 1) * 256 / (ch > 1 ? ch - 1 : 1);
        unsigned sy = y0 + (fy >> 8), sy1 = MIN(sy + 1, p.h - 1);
        unsigned wy = fy & 255;
        uint8_t *oy = yp + (size_t)(y + bar) * w;
        uint8_t *ocb = cb + (size_t)(y + bar) * (w / 2);
        uint8_t *ocr = cr + (size_t)(y + bar) * (w / 2);

        for (unsigned x = 0; x < w; x++) {
            uint32_t fx = (uint64_t)x * (cw - 1) * 256 / (w - 1);
            unsigned sx = x0 + (fx >> 8), sx1 = MIN(sx + 1, p.w - 1);
            unsigned wx = fx & 255;
            const uint8_t *a = p.px + ((size_t)sy * p.w + sx) * p.ch;
            const uint8_t *b = p.px + ((size_t)sy * p.w + sx1) * p.ch;
            const uint8_t *c = p.px + ((size_t)sy1 * p.w + sx) * p.ch;
            const uint8_t *d = p.px + ((size_t)sy1 * p.w + sx1) * p.ch;

            for (unsigned k = 0; k < 3; k++) {
                unsigned kk = p.ch == 3 ? k : 0;
                unsigned t = (a[kk] * (256 - wx) + b[kk] * wx) * (256 - wy) +
                             (c[kk] * (256 - wx) + d[kk] * wx) * wy;
                row[x * 3 + k] = t >> 16;
            }
        }
        for (unsigned x = 0; x < w; x += 2) {
            const uint8_t *r = row + x * 3;
            int rr = r[0] + r[3], gg = r[1] + r[4], bb = r[2] + r[5];

            oy[x] = (77 * r[0] + 150 * r[1] + 29 * r[2] + 128) >> 8;
            oy[x + 1] = (77 * r[3] + 150 * r[4] + 29 * r[5] + 128) >> 8;
            ocb[x / 2] = 128 + ((-43 * rr - 85 * gg + 128 * bb) >> 9);
            ocr[x / 2] = 128 + ((128 * rr - 107 * gg - 21 * bb) >> 9);
        }
    }
}

static void sa_report(uint32_t bus, uint32_t len)
{
    uint8_t rpt[12];

    if (!bus || !sa_ram(SA_BUS(bus), sizeof(rpt))) {
        return;
    }
    stl_le_p(rpt + 0, 0);
    stl_le_p(rpt + 4, 1);
    stl_le_p(rpt + 8, len);
    address_space_write(&address_space_memory, SA_BUS(bus),
                        MEMTXATTRS_UNSPECIFIED, rpt, sizeof(rpt));
}

/* quantiser tables of a descriptor: zigzag order, big-endian words */
static void sa_desc_qtables(CxdZima *s, const uint8_t *d)
{
    for (int t = 0; t < 2; t++) {
        for (int i = 0; i < 64; i++) {
            s->jq[t][i] = d[0x80 + 0x40 * t + (i & ~3) + 3 - (i & 3)];
        }
    }
}

/* A5000 movie/0009 and A6400 E6400005: both JPEGs must use the
 * capture input. Model the scaler with the first VDI preview, including
 * the two borders on the embedded image. Do not reuse a still scan. */
static void movie_render(const uint8_t *src, unsigned w, unsigned h,
                         unsigned bar, uint8_t *yp, uint8_t *cb, uint8_t *cr)
{
    unsigned rows = h - 2 * bar;
    memset(yp, 0, w * h);
    memset(cb, 128, w * h / 2);
    memset(cr, 128, w * h / 2);
    for (unsigned y = 0; y < rows; y++) {
        unsigned sy = y * A7R2_MON_H / rows;
        const uint8_t *yr = src + sy * A7R2_MON_W;
        const uint8_t *uv = src + A7R2_MON_W * (A7R2_MON_H + sy / 2);
        for (unsigned x = 0; x < w; x += 2) {
            unsigned pos = (y + bar) * w + x;
            unsigned sx = x * A7R2_MON_W / w;
            /* Movie VUI is limited-range BT.709. JPEG uses full-range
             * BT.601. Resample both chroma sites before 4:2:2 packing. */
            int usum = 0, vsum = 0;
            for (unsigned i = 0; i < 2; i++) {
                unsigned p = i ? (x + 1) * A7R2_MON_W / w : sx;
                int u = uv[p & ~1u] - 128, v = uv[p | 1u] - 128;
                int luma = 1192 * (yr[p] - 16) + 118 * u + 229 * v;
                yp[pos + i] = CLAMP((luma + 512) >> 10, 0, 255);
                usum += u;
                vsum += v;
            }
            int u = 1154 * usum - 129 * vsum;
            int v = 1146 * vsum - 84 * usum;
            cb[pos / 2] = CLAMP(128 + ((u + 1024) >> 11), 0, 255);
            cr[pos / 2] = CLAMP(128 + ((v + 1024) >> 11), 0, 255);
        }
    }
}

/* Encode a w x h picture and write its scan to bus address `out`;
 * returns the length, 0 if it does not fit into `space`. */
/*
 * The picture source does not change while the machine runs, so a scan is
 * kept per (size, bars, quantiser tables).  Encoding 24 megapixels takes
 * seconds of host time with the guest stopped; in continuous shooting the
 * firmware saw the clock jump by that much for every frame and the fourth
 * frame of a burst never got its read-out.
 */
typedef struct SaScan {
    CxdZima *s;
    unsigned w, h, bar;
    uint8_t jq[2][64];
    GByteArray *ecs;
} SaScan;

static uint32_t sa_encode(CxdZima *s, unsigned w, unsigned h,
                          unsigned bar, uint32_t out, uint32_t space,
                          const uint8_t *poster)
{
    static SaScan cache[4];
    static unsigned next;
    SaScan temp = { 0 };
    SaScan *c = NULL;
    uint32_t len;

    if (!w || !h || (w & 15) || (h & 7) || w > 8192 || h > 8192 ||
        2 * bar >= h) {
        return 0;
    }
    for (unsigned i = 0; !poster && i < ARRAY_SIZE(cache); i++) {
        if (cache[i].ecs && cache[i].s == s && cache[i].w == w &&
            cache[i].h == h && cache[i].bar == bar &&
            !memcmp(cache[i].jq, s->jq, sizeof(cache[i].jq))) {
            c = &cache[i];
        }
    }
    if (!c) {
        g_autofree uint8_t *y = g_malloc((size_t)w * h);
        g_autofree uint8_t *cb = g_malloc((size_t)(w / 2) * h);
        g_autofree uint8_t *cr = g_malloc((size_t)(w / 2) * h);

        c = poster ? &temp : &cache[next++ % ARRAY_SIZE(cache)];
        if (c->ecs) {
            g_byte_array_unref(c->ecs);
        }
        if (poster) {
            movie_render(poster, w, h, bar, y, cb, cr);
        } else {
            sa_render(s, w, h, bar, y, cb, cr);
        }
        c->ecs = cxd90014_jpeg_encode_422(y, cb, cr, w, h, s->jq[0],
                                          s->jq[1]);
        c->s = s;
        c->w = w;
        c->h = h;
        c->bar = bar;
        memcpy(c->jq, s->jq, sizeof(c->jq));
    }
    len = c->ecs->len;
    if (len > space || !sa_ram(SA_BUS(out), len) ||
        address_space_write(&address_space_memory, SA_BUS(out),
                            MEMTXATTRS_UNSPECIFIED, c->ecs->data,
                            len) != MEMTX_OK) {
        len = 0;
    }
    g_clear_pointer(&temp.ecs, g_byte_array_unref);
    return len;
}

/* tanz sort: the picture is described by the header av-cam wrote in front
 * of the output address */
static uint32_t sa_sort(CxdZima *s, const uint8_t *d)
{
    uint32_t out = ldl_le_p(d + 0x10), base = ldl_le_p(d + 0x30);
    uint32_t space = ldl_le_p(d + 0x14);
    unsigned w = s->tanz_w, h = ldl_le_p(d + 0x04) * 8;
    uint8_t hdr[0x400];
    uint32_t hl = out - base;

    if (hl >= 4 && hl <= sizeof(hdr) && sa_ram(SA_BUS(base), hl) &&
        address_space_read(&address_space_memory, SA_BUS(base),
                           MEMTXATTRS_UNSPECIFIED, hdr, hl) == MEMTX_OK) {
        for (uint32_t i = 0; i + 4 <= hl && hdr[i] == 0xFF; ) {
            uint32_t sl = lduw_be_p(hdr + i + 2);

            if (i + 2 + sl > hl) {
                break;
            }
            if (hdr[i + 1] == 0xDB) {           /* DQT, 8 bit tables */
                for (uint32_t k = i + 4; k + 65 <= i + 2 + sl; k += 65) {
                    if (hdr[k] < 2) {
                        memcpy(s->jq[hdr[k]], hdr + k + 1, 64);
                    }
                }
            } else if (hdr[i + 1] == 0xC0 && sl >= 8) {
                h = lduw_be_p(hdr + i + 5);
                w = lduw_be_p(hdr + i + 7);
            }
            i += 2 + sl;
        }
    }
    return sa_encode(s, w, h, 0, out, space, NULL);
}

void cxd90014_zima_command(void *opaque, unsigned index, int src,
                           uint32_t op, uint32_t desc)
{
    CxdZima *s = opaque;
    uint8_t d[0x180];
    uint32_t len;

    qemu_log_mask(LOG_UNIMP, "ZIMA%u src %d op %08x desc %08x\n",
                  index, src, op, desc);
    if (!sa_ram(desc, sizeof(d)) ||
        address_space_read(&address_space_memory, desc,
                           MEMTXATTRS_UNSPECIFIED, d, sizeof(d)) != MEMTX_OK) {
        return;
    }
    switch ((op >> 8) & 0xFF) {
    case 0x11: {                        /* decode (Playback) */
        /* +0x18 width in MCUs, +0x1C height, +0x20 output pitch in pixels,
         * +0x34 / +0x38 scan data block and its length (the data starts
         * +0x04 & 0x7F bytes in, just behind SOS), +0x44
         * output: packed U Y V Y.  The picture is reduced by the smallest
         * power of two that fits the pitch (6000 wide into 3008 = 1/2).
         * hypothesis: the reduction rule and the byte order. */
        unsigned w = ldl_le_p(d + 0x18) * 16, h = ldl_le_p(d + 0x1C);
        unsigned pitch = ldl_le_p(d + 0x20) & 0xFFFF, scale = 1;
        uint32_t slen = ldl_le_p(d + 0x38) & 0x3FFFFFFF;
        uint32_t sofs = ldl_le_p(d + 0x04) & 0x7F;
        g_autofree uint8_t *scan = NULL, *out = NULL;
        size_t osz;
        bool ok = false;

        while (scale < 8 && w / scale > pitch) {
            scale *= 2;
        }
        osz = (size_t)pitch * 2 * DIV_ROUND_UP(h, scale);
        if (w && h && w <= 8192 && h <= 8192 && pitch >= w / scale &&
            pitch <= 8192 && slen > sofs && slen <= (64u << 20) &&
            sa_ram(SA_BUS(ldl_le_p(d + 0x34)), slen) &&
            sa_ram(SA_BUS(ldl_le_p(d + 0x44)), osz)) {
            scan = g_malloc(slen);
            out = g_malloc0(osz);
            sa_desc_qtables(s, d);
            if (address_space_read(&address_space_memory,
                                   SA_BUS(ldl_le_p(d + 0x34)),
                                   MEMTXATTRS_UNSPECIFIED, scan,
                                   slen) == MEMTX_OK &&
                (ok = cxd90014_jpeg_decode_422(scan + sofs, slen - sofs, w,
                                               h, s->jq[0], s->jq[1], scale,
                                               out, pitch * 2))) {
                address_space_write(&address_space_memory,
                                    SA_BUS(ldl_le_p(d + 0x44)),
                                    MEMTXATTRS_UNSPECIFIED, out, osz);
            }
        }
        info_report("cxd90014-zima%u: JPEG decode %ux%u 1/%u, pitch %u, to "
                    "0x%08x%s", s->index, w, h, scale, pitch,
                    ldl_le_p(d + 0x44), ok ? "" : " FAILED");
        sa_report(ldl_le_p(d + 0x5C), slen);
        break;
    }
    case 0x13:                          /* fill */
        sa_report(ldl_le_p(d + 0x5C), 0);
        break;
    case 0x14:                          /* movie thumbnail */
    case 0x16: {                        /* encode one picture */
        bool movie = ((op >> 8) & 0xFF) == 0x14;
        unsigned w = ldl_le_p(d + 0x20), h = ldl_le_p(d + 0x1C);
        unsigned bar;
        uint32_t ofs = ldl_le_p(d + 0x04) & 0x7F;
        uint32_t space = ldl_le_p(d + 0x48);

        /* Oein/a5000-emulator movie/0009. On 7RM2 the main movie
         * preview is 80 MCUs wide with a separate 1920-pixel pitch.
         * The two small 0x13 fills frame a 160x90 centre image. */
        if (movie) {
            unsigned mcus = ldl_le_p(d + 0x18);
            if (!((mcus == 80 && h == 720 && w == 1920) ||
                  (mcus == 10 && h == 120 && w == 160))) {
                break;
            }
            w = mcus * 16;
            bar = (h - w * 9 / 16) / 2;
        } else {
            bar = h * 3 > w * 2 ? (h * 3 - w * 2 + 5) / 6 : 0;
        }
        if (ldl_le_p(d + 0x44) > UINT32_MAX - ofs) {
            break;
        }
        sa_desc_qtables(s, d);
        len = sa_encode(s, w, h, bar, ldl_le_p(d + 0x44) + ofs,
                        space > ofs ? space - ofs : 0,
                        movie && s->still->movie ? s->still->movie->poster : NULL);
        info_report("cxd90014-zima%u: JPEG %ux%u, %u bytes", s->index, w, h,
                    len);
        /* The encoder reports the end relative to the aligned DMA base.
         * 4.01 subtracts the SOS offset when copying the scan to the file.
         * Reporting the scan alone truncated both embedded JPEGs. */
        sa_report(ldl_le_p(d + 0x5C), len ? ofs + len : 0);
        break;
    }
    case 0x18:                          /* tanz ready */
        sa_desc_qtables(s, d);
        s->tanz_w = 0;
        sa_report(ldl_le_p(d + 0x5C), 0);
        break;
    case 0x19:                          /* tanz encode: one strip */
        s->tanz_w += ldl_le_p(d + 0x20);
        /* 24 bytes per MCU, in whole 0x80 blocks */
        len = ROUND_UP(ldl_le_p(d + 0x18) * (ldl_le_p(d + 0x1C) / 8) * 24,
                       0x80);
        sa_report(ldl_le_p(d + 0x5C), len);
        break;
    case 0x1A:                          /* tanz sort */
        len = sa_sort(s, d);
        info_report("cxd90014-zima%u: JPEG %u strips, %u bytes", s->index,
                    ldl_le_p(d + 0x00), len);
        sa_report(ldl_le_p(d + 0x24), len);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "cxd90014-zima%u: command 0x%08x desc 0x%08x "
                      "not modelled\n", s->index, op, desc);
        break;
    }
}
