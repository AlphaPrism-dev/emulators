/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/hw/misc/cxd90014_jpeg.c.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator); not part of voxivoid/a6000-qemu.
 */
/*
 * Baseline JPEG entropy-coded-segment encoder for the CXD90014 ZIMA still
 * codec HLE (hw/misc/cxd90014_sa.c).
 *
 * av-cam writes the JPEG header itself (DQT, DHT, SOF0, SOS; no DRI) and
 * leaves the scan data to the codec.  Its header always carries the
 * ITU-T T.81 Annex K "typical" Huffman tables and three components
 * Y 2x1, Cb 1x1, Cr 1x1 (4:2:2), so that is all this encoder does:
 * MCU = Y0 Y1 Cb Cr, 16 x 8 pixels, sequential DCT, 8 bit.
 * The output is the scan data with 0xFF byte stuffing, padded with 1 bits,
 * followed by EOI.  The decoder takes the same kind of scan (no restart
 * markers) and can reduce the picture by 2, 4 or 8.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "cxd90014_jpeg.h"

static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* T.81 Annex K.3 tables: number of codes per length, then the symbols */
static const uint8_t dc_y_bits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1 };
static const uint8_t dc_c_bits[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static const uint8_t dc_vals[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t ac_y_bits[16] = {
    0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d
};
static const uint8_t ac_y_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06,
    0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
    0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
    0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
    0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
    0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
    0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
    0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9,
    0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4,
    0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};
static const uint8_t ac_c_bits[16] = {
    0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77
};
static const uint8_t ac_c_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41,
    0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91,
    0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
    0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
    0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
    0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
    0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
    0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
    0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4,
    0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

typedef struct { uint16_t code[256]; uint8_t len[256]; } Huff;

static void huff_build(Huff *h, const uint8_t bits[16], const uint8_t *vals)
{
    unsigned code = 0, k = 0;

    memset(h, 0, sizeof(*h));
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < bits[l - 1]; i++, k++) {
            h->code[vals[k]] = code++;
            h->len[vals[k]] = l;
        }
        code <<= 1;
    }
}

typedef struct {
    GByteArray *out;
    uint32_t acc;
    int n;
} Bits;

static void put_bits(Bits *b, unsigned v, int n)
{
    b->acc = (b->acc << n) | (v & ((1u << n) - 1));
    b->n += n;
    while (b->n >= 8) {
        uint8_t c = b->acc >> (b->n - 8);
        g_byte_array_append(b->out, &c, 1);
        if (c == 0xFF) {
            c = 0;
            g_byte_array_append(b->out, &c, 1);
        }
        b->n -= 8;
    }
}

/* forward DCT (Arai, Agui and Nakajima), output scaled by 8 * aan[u] *
 * aan[v]; the scale is folded into the quantiser divisors */
static void fdct(float *d)
{
    float *p = d;

    for (int pass = 0; pass < 2; pass++) {
        int st = pass ? 8 : 1, step = pass ? 1 : 8;
        p = d;
        for (int i = 0; i < 8; i++, p += step) {
            float t0 = p[0] + p[7 * st], t7 = p[0] - p[7 * st];
            float t1 = p[st] + p[6 * st], t6 = p[st] - p[6 * st];
            float t2 = p[2 * st] + p[5 * st], t5 = p[2 * st] - p[5 * st];
            float t3 = p[3 * st] + p[4 * st], t4 = p[3 * st] - p[4 * st];
            float t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
            float z1, z2, z3, z4, z5, z11, z13;

            p[0] = t10 + t11;
            p[4 * st] = t10 - t11;
            z1 = (t12 + t13) * 0.707106781f;
            p[2 * st] = t13 + z1;
            p[6 * st] = t13 - z1;
            t10 = t4 + t5;
            t11 = t5 + t6;
            t12 = t6 + t7;
            z5 = (t10 - t12) * 0.382683433f;
            z2 = 0.541196100f * t10 + z5;
            z4 = 1.306562965f * t12 + z5;
            z3 = t11 * 0.707106781f;
            z11 = t7 + z3;
            z13 = t7 - z3;
            p[5 * st] = z13 + z2;
            p[3 * st] = z13 - z2;
            p[st] = z11 + z4;
            p[7 * st] = z11 - z4;
        }
    }
}

typedef struct {
    float div[2][64];           /* natural order, 1 / (q * scale) */
    Huff dc[2], ac[2];
    Bits bits;
} Enc;

static void enc_block(Enc *e, const uint8_t *src, int stride, int tbl,
                      int *pred)
{
    float d[64];
    int q[64], diff, mag, nb, run = 0;

    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            d[y * 8 + x] = (float)src[y * stride + x] - 128.0f;
        }
    }
    fdct(d);
    for (int i = 0; i < 64; i++) {
        float v = d[zigzag[i]] * e->div[tbl][zigzag[i]];
        q[i] = (int)(v < 0 ? v - 0.5f : v + 0.5f);
    }

    diff = q[0] - *pred;
    *pred = q[0];
    mag = diff < 0 ? -diff : diff;
    for (nb = 0; mag >> nb; nb++) {
    }
    put_bits(&e->bits, e->dc[tbl].code[nb], e->dc[tbl].len[nb]);
    if (nb) {
        put_bits(&e->bits, diff < 0 ? diff - 1 : diff, nb);
    }
    for (int i = 1; i < 64; i++) {
        int v = q[i], sym;

        if (!v) {
            run++;
            continue;
        }
        while (run > 15) {
            put_bits(&e->bits, e->ac[tbl].code[0xF0], e->ac[tbl].len[0xF0]);
            run -= 16;
        }
        mag = v < 0 ? -v : v;
        for (nb = 0; mag >> nb; nb++) {
        }
        sym = (run << 4) | nb;
        put_bits(&e->bits, e->ac[tbl].code[sym], e->ac[tbl].len[sym]);
        put_bits(&e->bits, v < 0 ? v - 1 : v, nb);
        run = 0;
    }
    if (run) {
        put_bits(&e->bits, e->ac[tbl].code[0], e->ac[tbl].len[0]);
    }
}

GByteArray *cxd90014_jpeg_encode_422(const uint8_t *y, const uint8_t *cb,
                                     const uint8_t *cr, unsigned w,
                                     unsigned h, const uint8_t q_luma[64],
                                     const uint8_t q_chroma[64])
{
    static const float aan[8] = {
        1.0f, 1.387039845f, 1.306562965f, 1.175875602f,
        1.0f, 0.785694958f, 0.541196100f, 0.275899379f
    };
    static const uint8_t eoi[2] = { 0xFF, 0xD9 };
    g_autofree Enc *e = g_new0(Enc, 1);
    int pred[3] = { 0, 0, 0 };
    unsigned cw = w / 2;

    g_assert(w % 16 == 0 && h % 8 == 0);
    for (int t = 0; t < 2; t++) {
        const uint8_t *q = t ? q_chroma : q_luma;
        for (int i = 0; i < 64; i++) {
            int n = zigzag[i];
            e->div[t][n] = 1.0f / ((q[i] ? q[i] : 1) * aan[n / 8] *
                                   aan[n % 8] * 8.0f);
        }
    }
    huff_build(&e->dc[0], dc_y_bits, dc_vals);
    huff_build(&e->dc[1], dc_c_bits, dc_vals);
    huff_build(&e->ac[0], ac_y_bits, ac_y_vals);
    huff_build(&e->ac[1], ac_c_bits, ac_c_vals);
    e->bits.out = g_byte_array_sized_new(w * h / 6);

    for (unsigned my = 0; my < h; my += 8) {
        for (unsigned mx = 0; mx < w; mx += 16) {
            enc_block(e, y + my * w + mx, w, 0, &pred[0]);
            enc_block(e, y + my * w + mx + 8, w, 0, &pred[0]);
            enc_block(e, cb + my * cw + mx / 2, cw, 1, &pred[1]);
            enc_block(e, cr + my * cw + mx / 2, cw, 1, &pred[2]);
        }
    }
    if (e->bits.n) {
        put_bits(&e->bits, 0x7F, 8 - e->bits.n);
    }
    g_byte_array_append(e->bits.out, eoi, sizeof(eoi));
    return e->bits.out;
}

/* ---- decoder ---- */

typedef struct {
    int mincode[17], maxcode[18], valptr[17];
    const uint8_t *vals;
} HuffDec;

static void huffdec_build(HuffDec *h, const uint8_t bits[16],
                          const uint8_t *vals)
{
    int code = 0, k = 0;

    h->vals = vals;
    for (int l = 1; l <= 16; l++) {
        h->valptr[l] = k;
        h->mincode[l] = code;
        code += bits[l - 1];
        k += bits[l - 1];
        h->maxcode[l] = bits[l - 1] ? code - 1 : -1;
        code <<= 1;
    }
    h->maxcode[17] = INT_MAX;
}

typedef struct {
    const uint8_t *p, *end;
    uint32_t acc;
    int n;
    bool eof;
} BitsIn;

static int get_bit(BitsIn *b)
{
    if (!b->n) {
        uint8_t c = 0;

        if (b->p < b->end) {
            c = *b->p++;
            if (c == 0xFF) {
                if (b->p < b->end && *b->p == 0) {
                    b->p++;
                } else {
                    b->eof = true;      /* a marker: no more scan data */
                    b->p = b->end;
                    c = 0;
                }
            }
        } else {
            b->eof = true;
        }
        b->acc = c;
        b->n = 8;
    }
    return (b->acc >> --b->n) & 1;
}

static int get_bits(BitsIn *b, int n)
{
    int v = 0;

    while (n--) {
        v = (v << 1) | get_bit(b);
    }
    return v;
}

static int huff_get(BitsIn *b, const HuffDec *h)
{
    int code = 0;

    for (int l = 1; l <= 16; l++) {
        code = (code << 1) | get_bit(b);
        if (h->maxcode[l] >= 0 && code <= h->maxcode[l] &&
            code >= h->mincode[l]) {
            return h->vals[h->valptr[l] + code - h->mincode[l]];
        }
    }
    b->eof = true;
    return 0;
}

static int extend(int v, int n)
{
    return n && v < (1 << (n - 1)) ? v - (1 << n) + 1 : v;
}

typedef struct {
    HuffDec dc[2], ac[2];
    float cs[8][8];             /* cs[x][u] = c(u) cos((2x + 1) u pi / 16) / 2 */
    BitsIn in;
} Dec;

/* decode one block into 8 x 8 samples */
static void dec_block(Dec *d, int tbl, const uint8_t q[64], int *pred,
                      uint8_t out[64])
{
    float f[64] = { 0 }, t[64];
    int n = huff_get(&d->in, &d->dc[tbl]);
    bool ac = false;

    *pred += extend(get_bits(&d->in, n), n);
    f[0] = *pred * q[0];
    for (int k = 1; k < 64 && !d->in.eof; k++) {
        int rs = huff_get(&d->in, &d->ac[tbl]), r = rs >> 4, sz = rs & 15;

        if (!sz) {
            if (r != 15) {
                break;                  /* EOB */
            }
            k += 15;
            continue;
        }
        k += r;
        if (k > 63) {
            break;
        }
        f[zigzag[k]] = extend(get_bits(&d->in, sz), sz) * q[k];
        ac = true;
    }
    if (!ac) {
        int v = (int)(f[0] / 8.0f + 128.5f);

        memset(out, v < 0 ? 0 : v > 255 ? 255 : v, 64);
        return;
    }
    for (int y = 0; y < 8; y++) {           /* rows: over u */
        for (int x = 0; x < 8; x++) {
            float a = 0;
            for (int u = 0; u < 8; u++) {
                a += d->cs[x][u] * f[y * 8 + u];
            }
            t[y * 8 + x] = a;
        }
    }
    for (int x = 0; x < 8; x++) {           /* columns: over v */
        for (int y = 0; y < 8; y++) {
            float a = 128.5f;
            for (int v = 0; v < 8; v++) {
                a += d->cs[y][v] * t[v * 8 + x];
            }
            out[y * 8 + x] = a < 0 ? 0 : a > 255 ? 255 : (uint8_t)a;
        }
    }
}

/* mean of an n x n cell of an 8-wide block */
static uint8_t cell(const uint8_t *b, int x, int y, int n)
{
    int a = 0;

    for (int j = 0; j < n; j++) {
        for (int i = 0; i < n; i++) {
            a += b[(y + j) * 8 + x + i];
        }
    }
    return (a + n * n / 2) / (n * n);
}

bool cxd90014_jpeg_decode_422(const uint8_t *scan, size_t len, unsigned w,
                              unsigned h, const uint8_t q_luma[64],
                              const uint8_t q_chroma[64], unsigned scale,
                              uint8_t *uyvy, size_t stride)
{
    g_autofree Dec *d = g_new0(Dec, 1);
    int pred[3] = { 0, 0, 0 };
    unsigned ow, oh;

    if ((w & 15) || (scale != 1 && scale != 2 && scale != 4 && scale != 8) ||
        stride < (size_t)w * 2 / scale) {
        return false;
    }
    ow = 16 / scale;
    oh = 8 / scale;
    huffdec_build(&d->dc[0], dc_y_bits, dc_vals);
    huffdec_build(&d->dc[1], dc_c_bits, dc_vals);
    huffdec_build(&d->ac[0], ac_y_bits, ac_y_vals);
    huffdec_build(&d->ac[1], ac_c_bits, ac_c_vals);
    for (int x = 0; x < 8; x++) {
        for (int u = 0; u < 8; u++) {
            d->cs[x][u] = (u ? 0.5f : 0.353553391f) *
                          cosf((2 * x + 1) * u * (float)M_PI / 16.0f);
        }
    }
    d->in.p = scan;
    d->in.end = scan + len;

    for (unsigned my = 0; my < (h + 7) / 8; my++) {
        for (unsigned mx = 0; mx < w / 16; mx++) {
            uint8_t y0[64], y1[64], cb[64], cr[64];

            dec_block(d, 0, q_luma, &pred[0], y0);
            dec_block(d, 0, q_luma, &pred[0], y1);
            dec_block(d, 1, q_chroma, &pred[1], cb);
            dec_block(d, 1, q_chroma, &pred[2], cr);
            if (d->in.eof) {
                return false;
            }
            for (unsigned r = 0; r < oh; r++) {
                if ((my * oh + r) * scale >= h) {
                    break;
                }
                uint8_t *o = uyvy + (size_t)(my * oh + r) * stride +
                             (size_t)mx * ow * 2;

                for (unsigned c = 0; c < ow; c += 2) {
                    /* output pixel c covers source columns c * scale.. */
                    unsigned sx = c * scale, sx1 = (c + 1) * scale;
                    unsigned cx = sx / 2;       /* chroma column */

                    o[2 * c + 0] = cell(cb, cx, r * scale, scale);
                    o[2 * c + 1] = sx < 8 ? cell(y0, sx, r * scale, scale)
                                          : cell(y1, sx - 8, r * scale, scale);
                    o[2 * c + 2] = cell(cr, cx, r * scale, scale);
                    o[2 * c + 3] = sx1 < 8 ? cell(y0, sx1, r * scale, scale)
                                           : cell(y1, sx1 - 8, r * scale,
                                                  scale);
                }
            }
        }
    }
    return true;
}
