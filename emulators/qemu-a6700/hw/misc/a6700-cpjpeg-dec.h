/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Baseline JPEG entropy decoder and inverse DCT for the ILCE-6700 CP hardware JPEG codec model
 * (a6700-cpjpeg.c, E9470).  Header-only so that the focused test (tests/test_a6700_cpjpeg_dec.py)
 * can compile it with the host C compiler, outside QEMU.
 *
 * Role [I, E9470 section 3]: the CP codec parses the marker stream itself (the CP driver programs no
 * quantisation or Huffman table; the stream it hands to the codec starts at the same address the
 * CP header check `0x00526514` walks marker by marker).  This file is the engine that turns the
 * stream bytes the guest programmed into decoded samples.  It takes nothing else as input.
 *
 * Accepted streams are exactly the ones the CP software lets through (E9464 section 4, header
 * check 0x00526514): SOF0, 8-bit, three components, luma sampling 2x1 (4:2:2) or 2x2 (4:2:0),
 * chroma 1x1, one interleaved scan Ss=0 Se=63 Ah=Al=0, 8-bit quantisation tables.  Anything else
 * is an error with a message, never a partial picture.  Restart intervals (DRI/RSTn) are
 * supported.  A marker inside entropy-coded data (other than the expected RSTn) is an error.
 *
 * IDCT: the integer algorithm of the Independent JPEG Group's jidctint.c (jpeg_idct_islow,
 * CONST_BITS 13, PASS1_BITS 2), so the luma plane equals the libjpeg(-turbo) JDCT_ISLOW output
 * byte for byte; the test compares it with Pillow.  The hardware IDCT rounding is [U]; this is the
 * [A] that it equals the reference integer IDCT.
 *
 * Output: the MCU-padded planes, luma pw x ph and each chroma plane (pw / 2) x (ph / v), where v is
 * the luma vertical sampling factor.  The padding samples are real decoded samples of the edge MCUs.
 */
#ifndef A6700_CPJPEG_DEC_H
#define A6700_CPJPEG_DEC_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#define CPJPEG_MAX_DIM    16384
#define CPJPEG_MAX_PIXELS (64u << 20)

typedef struct CpJpegImage {
    int w, h;            /* frame size from SOF0 */
    int v;               /* luma vertical sampling factor: 1 = 4:2:2, 2 = 4:2:0 */
    int pw, ph;          /* MCU-padded luma size */
    int cw, ch;          /* chroma plane size */
    int restart;         /* DRI interval, 0 = none */
    int rate;            /* 1, 2, 4 or 8: pw/ph/cw/ch are the reduced sizes */
    uint8_t *y, *cb, *cr;
} CpJpegImage;

typedef struct CpJpegHuff {
    int defined;
    int32_t maxcode[18];
    int32_t mincode[17];
    int valptr[17];
    uint8_t val[256];
} CpJpegHuff;

typedef struct CpJpegBits {
    const uint8_t *p, *end;
    unsigned cur;
    int nbits;
} CpJpegBits;

static const uint8_t cpjpeg_natural_order[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static inline int cpjpeg_err(char *err, size_t errlen, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static inline int cpjpeg_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (err && errlen) {
        va_start(ap, fmt);
        vsnprintf(err, errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static inline void cpjpeg_free(CpJpegImage *img)
{
    free(img->y);
    free(img->cb);
    free(img->cr);
    img->y = img->cb = img->cr = NULL;
}

/* One entropy-coded bit; -1 at the end of the buffer or at a marker (no padding is invented). */
static inline int cpjpeg_bit(CpJpegBits *b)
{
    if (b->nbits == 0) {
        unsigned c;

        if (b->p >= b->end) {
            return -1;
        }
        c = *b->p;
        if (c == 0xFF) {
            if (b->p + 1 >= b->end || b->p[1] != 0x00) {
                return -1;
            }
            b->p += 2;
        } else {
            b->p++;
        }
        b->cur = c;
        b->nbits = 8;
    }
    b->nbits--;
    return (b->cur >> b->nbits) & 1;
}

static inline int cpjpeg_bits(CpJpegBits *b, int n, int *out)
{
    int v = 0;

    while (n--) {
        int bit = cpjpeg_bit(b);

        if (bit < 0) {
            return -1;
        }
        v = (v << 1) | bit;
    }
    *out = v;
    return 0;
}

/* ITU-T T.81 F.2.2.3 DECODE. */
static inline int cpjpeg_huff_decode(CpJpegBits *b, const CpJpegHuff *h)
{
    int32_t code;
    int l = 1, bit = cpjpeg_bit(b);

    if (bit < 0) {
        return -1;
    }
    code = bit;
    while (l <= 16 && code > h->maxcode[l]) {
        bit = cpjpeg_bit(b);
        if (bit < 0) {
            return -1;
        }
        code = (code << 1) | bit;
        l++;
    }
    if (l > 16) {
        return -2;
    }
    return h->val[h->valptr[l] + code - h->mincode[l]];
}

static inline int cpjpeg_extend(int v, int t)
{
    return v < (1 << (t - 1)) ? v - (1 << t) + 1 : v;
}

/* Range limit of jidctint.c: the 10-bit wrap of RANGE_MASK, then +128 and clamp. */
static inline uint8_t cpjpeg_range(int32_t x)
{
    int32_t v = x & 0x3FF;

    if (v >= 512) {
        v -= 1024;
    }
    v += 128;
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

#define CPJ_CONST_BITS 13
#define CPJ_PASS1_BITS 2
#define CPJ_DESCALE(x, n) (((x) + ((int32_t)1 << ((n) - 1))) >> (n))
#define CPJ_FIX_0_298631336 ((int32_t)2446)
#define CPJ_FIX_0_390180644 ((int32_t)3196)
#define CPJ_FIX_0_541196100 ((int32_t)4433)
#define CPJ_FIX_0_765366865 ((int32_t)6270)
#define CPJ_FIX_0_899976223 ((int32_t)7373)
#define CPJ_FIX_1_175875602 ((int32_t)9633)
#define CPJ_FIX_1_501321110 ((int32_t)12299)
#define CPJ_FIX_1_847759065 ((int32_t)15137)
#define CPJ_FIX_1_961570560 ((int32_t)16069)
#define CPJ_FIX_2_053119869 ((int32_t)16819)
#define CPJ_FIX_2_562915447 ((int32_t)20995)
#define CPJ_FIX_3_072711026 ((int32_t)25172)

/* jpeg_idct_islow: coef (natural order) * q (natural order) -> 8x8 samples at out/stride. */
static inline void cpjpeg_idct(const int16_t *coef, const uint16_t *q, uint8_t *out, int stride)
{
    int32_t ws[64];
    int32_t tmp0, tmp1, tmp2, tmp3, tmp10, tmp11, tmp12, tmp13, z1, z2, z3, z4, z5;
    int i;

    for (i = 0; i < 8; i++) {
        const int16_t *in = coef + i;
        const uint16_t *qq = q + i;
        int32_t *w = ws + i;

        if (!in[8] && !in[16] && !in[24] && !in[32] && !in[40] && !in[48] && !in[56]) {
            int32_t dc = ((int32_t)in[0] * qq[0]) * (1 << CPJ_PASS1_BITS);

            w[0] = w[8] = w[16] = w[24] = w[32] = w[40] = w[48] = w[56] = dc;
            continue;
        }
        z2 = (int32_t)in[16] * qq[16];
        z3 = (int32_t)in[48] * qq[48];
        z1 = (z2 + z3) * CPJ_FIX_0_541196100;
        tmp2 = z1 + z3 * (-CPJ_FIX_1_847759065);
        tmp3 = z1 + z2 * CPJ_FIX_0_765366865;
        z2 = (int32_t)in[0] * qq[0];
        z3 = (int32_t)in[32] * qq[32];
        tmp0 = (z2 + z3) * (1 << CPJ_CONST_BITS);
        tmp1 = (z2 - z3) * (1 << CPJ_CONST_BITS);
        tmp10 = tmp0 + tmp3;
        tmp13 = tmp0 - tmp3;
        tmp11 = tmp1 + tmp2;
        tmp12 = tmp1 - tmp2;
        tmp0 = (int32_t)in[56] * qq[56];
        tmp1 = (int32_t)in[40] * qq[40];
        tmp2 = (int32_t)in[24] * qq[24];
        tmp3 = (int32_t)in[8] * qq[8];
        z1 = tmp0 + tmp3;
        z2 = tmp1 + tmp2;
        z3 = tmp0 + tmp2;
        z4 = tmp1 + tmp3;
        z5 = (z3 + z4) * CPJ_FIX_1_175875602;
        tmp0 = tmp0 * CPJ_FIX_0_298631336;
        tmp1 = tmp1 * CPJ_FIX_2_053119869;
        tmp2 = tmp2 * CPJ_FIX_3_072711026;
        tmp3 = tmp3 * CPJ_FIX_1_501321110;
        z1 = z1 * (-CPJ_FIX_0_899976223);
        z2 = z2 * (-CPJ_FIX_2_562915447);
        z3 = z3 * (-CPJ_FIX_1_961570560);
        z4 = z4 * (-CPJ_FIX_0_390180644);
        z3 += z5;
        z4 += z5;
        tmp0 += z1 + z3;
        tmp1 += z2 + z4;
        tmp2 += z2 + z3;
        tmp3 += z1 + z4;
        w[0] = CPJ_DESCALE(tmp10 + tmp3, CPJ_CONST_BITS - CPJ_PASS1_BITS);
        w[56] = CPJ_DESCALE(tmp10 - tmp3, CPJ_CONST_BITS - CPJ_PASS1_BITS);
        w[8] = CPJ_DESCALE(tmp11 + tmp2, CPJ_CONST_BITS - CPJ_PASS1_BITS);
        w[48] = CPJ_DESCALE(tmp11 - tmp2, CPJ_CONST_BITS - CPJ_PASS1_BITS);
        w[16] = CPJ_DESCALE(tmp12 + tmp1, CPJ_CONST_BITS - CPJ_PASS1_BITS);
        w[40] = CPJ_DESCALE(tmp12 - tmp1, CPJ_CONST_BITS - CPJ_PASS1_BITS);
        w[24] = CPJ_DESCALE(tmp13 + tmp0, CPJ_CONST_BITS - CPJ_PASS1_BITS);
        w[32] = CPJ_DESCALE(tmp13 - tmp0, CPJ_CONST_BITS - CPJ_PASS1_BITS);
    }
    for (i = 0; i < 8; i++) {
        int32_t *w = ws + i * 8;
        uint8_t *o = out + i * stride;
        const int sh = CPJ_CONST_BITS + CPJ_PASS1_BITS + 3;

        if (!w[1] && !w[2] && !w[3] && !w[4] && !w[5] && !w[6] && !w[7]) {
            uint8_t v = cpjpeg_range(CPJ_DESCALE(w[0], CPJ_PASS1_BITS + 3));

            memset(o, v, 8);
            continue;
        }
        z2 = w[2];
        z3 = w[6];
        z1 = (z2 + z3) * CPJ_FIX_0_541196100;
        tmp2 = z1 + z3 * (-CPJ_FIX_1_847759065);
        tmp3 = z1 + z2 * CPJ_FIX_0_765366865;
        tmp0 = (w[0] + w[4]) * (1 << CPJ_CONST_BITS);
        tmp1 = (w[0] - w[4]) * (1 << CPJ_CONST_BITS);
        tmp10 = tmp0 + tmp3;
        tmp13 = tmp0 - tmp3;
        tmp11 = tmp1 + tmp2;
        tmp12 = tmp1 - tmp2;
        tmp0 = w[7];
        tmp1 = w[5];
        tmp2 = w[3];
        tmp3 = w[1];
        z1 = tmp0 + tmp3;
        z2 = tmp1 + tmp2;
        z3 = tmp0 + tmp2;
        z4 = tmp1 + tmp3;
        z5 = (z3 + z4) * CPJ_FIX_1_175875602;
        tmp0 = tmp0 * CPJ_FIX_0_298631336;
        tmp1 = tmp1 * CPJ_FIX_2_053119869;
        tmp2 = tmp2 * CPJ_FIX_3_072711026;
        tmp3 = tmp3 * CPJ_FIX_1_501321110;
        z1 = z1 * (-CPJ_FIX_0_899976223);
        z2 = z2 * (-CPJ_FIX_2_562915447);
        z3 = z3 * (-CPJ_FIX_1_961570560);
        z4 = z4 * (-CPJ_FIX_0_390180644);
        z3 += z5;
        z4 += z5;
        tmp0 += z1 + z3;
        tmp1 += z2 + z4;
        tmp2 += z2 + z3;
        tmp3 += z1 + z4;
        o[0] = cpjpeg_range(CPJ_DESCALE(tmp10 + tmp3, sh));
        o[7] = cpjpeg_range(CPJ_DESCALE(tmp10 - tmp3, sh));
        o[1] = cpjpeg_range(CPJ_DESCALE(tmp11 + tmp2, sh));
        o[6] = cpjpeg_range(CPJ_DESCALE(tmp11 - tmp2, sh));
        o[2] = cpjpeg_range(CPJ_DESCALE(tmp12 + tmp1, sh));
        o[5] = cpjpeg_range(CPJ_DESCALE(tmp12 - tmp1, sh));
        o[3] = cpjpeg_range(CPJ_DESCALE(tmp13 + tmp0, sh));
        o[4] = cpjpeg_range(CPJ_DESCALE(tmp13 - tmp0, sh));
    }
}

/*
 * Reduced inverse DCT for a scaled decode: the n x n (n = 4, 2, 1) lowest frequencies of the block
 * give n x n samples.  [A] The unit's scaling filter is [U].
 */
static inline void cpjpeg_idct_reduced(const int16_t *coef, const uint16_t *q, int n, uint8_t *out,
                                       int stride)
{
    static const double cos4[4][4] = {      /* cos((2x+1) u pi / 8), [x][u] */
        { 1, 0.9238795325112867, 0.7071067811865476, 0.3826834323650898 },
        { 1, 0.3826834323650898, -0.7071067811865476, -0.9238795325112867 },
        { 1, -0.3826834323650898, -0.7071067811865476, 0.9238795325112867 },
        { 1, -0.9238795325112867, 0.7071067811865476, -0.3826834323650898 },
    };
    static const double cos2[2][2] = { { 1, 0.7071067811865476 }, { 1, -0.7071067811865476 } };

    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            double acc = 0;
            int v;

            for (int w = 0; w < n; w++) {
                for (int u = 0; u < n; u++) {
                    double cx = n == 4 ? cos4[x][u] : n == 2 ? cos2[x][u] : 1;
                    double cy = n == 4 ? cos4[y][w] : n == 2 ? cos2[y][w] : 1;

                    acc += (u ? 1 : 0.7071067811865476) * (w ? 1 : 0.7071067811865476) *
                           coef[w * 8 + u] * q[w * 8 + u] * cx * cy;
                }
            }
            v = (int)(acc / 4 + 128.5 + 1024) - 1024;
            out[y * stride + x] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
        }
    }
}

static inline int cpjpeg_build_huff(CpJpegHuff *h, const uint8_t *counts, const uint8_t *vals,
                                    int nvals)
{
    int32_t code = 0;
    int k = 0, l;

    for (l = 1; l <= 16; l++) {
        if (counts[l - 1]) {
            h->valptr[l] = k;
            h->mincode[l] = code;
            code += counts[l - 1];
            k += counts[l - 1];
            h->maxcode[l] = code - 1;
        } else {
            h->maxcode[l] = -1;
        }
        if (code > (1 << l)) {
            return -1;          /* over-subscribed table */
        }
        code <<= 1;
    }
    h->maxcode[17] = 0x7FFFFFFF;
    memcpy(h->val, vals, nvals);
    h->defined = 1;
    return 0;
}

typedef struct CpJpegComp {
    int id, hs, vs, tq;
    int td, ta;
    int pred;
} CpJpegComp;

static inline int cpjpeg_decode_block(CpJpegBits *b, const CpJpegHuff *dc, const CpJpegHuff *ac,
                                      int *pred, int16_t *coef)
{
    int t, k, v;

    memset(coef, 0, 64 * sizeof(*coef));
    t = cpjpeg_huff_decode(b, dc);
    if (t < 0 || t > 11) {
        return -1;
    }
    v = 0;
    if (t && cpjpeg_bits(b, t, &v)) {
        return -1;
    }
    *pred += t ? cpjpeg_extend(v, t) : 0;
    coef[0] = (int16_t)*pred;
    for (k = 1; k < 64;) {
        int rs = cpjpeg_huff_decode(b, ac), r, s;

        if (rs < 0) {
            return -1;
        }
        r = rs >> 4;
        s = rs & 15;
        if (!s) {
            if (r != 15) {
                break;          /* EOB */
            }
            k += 16;
            continue;
        }
        k += r;
        if (k > 63 || s > 10 || cpjpeg_bits(b, s, &v)) {
            return -1;
        }
        coef[cpjpeg_natural_order[k]] = (int16_t)cpjpeg_extend(v, s);
        k++;
    }
    return 0;
}

/*
 * Decode buf[0, len) (must start with SOI) at 1/rate size.  Returns 0 and fills img, or -1 with a
 * message in err.  On error img holds no buffers.
 */
static inline int cpjpeg_decode(const uint8_t *buf, size_t len, int rate, CpJpegImage *img,
                                char *err, size_t errlen)
{
    uint16_t q[4][64];
    int qdef[4] = { 0 };
    CpJpegHuff hdc[4], hac[4];
    CpJpegComp comp[3];
    int sof = 0, i;
    size_t p = 2;

    memset(img, 0, sizeof(*img));
    memset(hdc, 0, sizeof(hdc));
    memset(hac, 0, sizeof(hac));
    img->rate = rate;
    if (rate != 1 && rate != 2 && rate != 4 && rate != 8) {
        return cpjpeg_err(err, errlen, "rate %d", rate);
    }
    if (len < 4 || buf[0] != 0xFF || buf[1] != 0xD8) {
        return cpjpeg_err(err, errlen, "stream does not start with SOI");
    }
    for (;;) {
        unsigned m, seglen;
        const uint8_t *s;

        while (p < len && buf[p] == 0xFF && p + 1 < len && buf[p + 1] == 0xFF) {
            p++;                /* fill bytes before a marker */
        }
        if (p + 4 > len || buf[p] != 0xFF) {
            return cpjpeg_err(err, errlen, "no marker at stream offset %zu", p);
        }
        m = buf[p + 1];
        if (m == 0xD9) {
            return cpjpeg_err(err, errlen, "EOI before SOS");
        }
        seglen = ((unsigned)buf[p + 2] << 8) | buf[p + 3];
        if (seglen < 2 || p + 2 + seglen > len) {
            return cpjpeg_err(err, errlen, "marker 0x%02x length %u overruns the stream", m,
                              seglen);
        }
        s = buf + p + 4;
        seglen -= 2;
        if (m == 0xDB) {                                    /* DQT */
            unsigned o = 0;

            while (o < seglen) {
                unsigned pq = s[o] >> 4, tq = s[o] & 15, k;

                if (pq != 0 || tq > 3 || o + 65 > seglen) {
                    return cpjpeg_err(err, errlen, "DQT Pq %u Tq %u not 8-bit baseline", pq, tq);
                }
                for (k = 0; k < 64; k++) {
                    q[tq][cpjpeg_natural_order[k]] = s[o + 1 + k];
                }
                qdef[tq] = 1;
                o += 65;
            }
        } else if (m == 0xC4) {                             /* DHT */
            unsigned o = 0;

            while (o < seglen) {
                unsigned tc = s[o] >> 4, th = s[o] & 15, n = 0, k;
                CpJpegHuff *h;

                if (tc > 1 || th > 3 || o + 17 > seglen) {
                    return cpjpeg_err(err, errlen, "DHT Tc %u Th %u invalid", tc, th);
                }
                for (k = 0; k < 16; k++) {
                    n += s[o + 1 + k];
                }
                if (n > 256 || o + 17 + n > seglen) {
                    return cpjpeg_err(err, errlen, "DHT table %u/%u has %u values", tc, th, n);
                }
                h = tc ? &hac[th] : &hdc[th];
                if (cpjpeg_build_huff(h, s + o + 1, s + o + 17, n)) {
                    return cpjpeg_err(err, errlen, "DHT table %u/%u over-subscribed", tc, th);
                }
                o += 17 + n;
            }
        } else if (m == 0xDD) {                             /* DRI */
            if (seglen != 2) {
                return cpjpeg_err(err, errlen, "DRI length %u", seglen);
            }
            img->restart = (s[0] << 8) | s[1];
        } else if (m == 0xC0) {                             /* SOF0 */
            if (sof || seglen != 6 + 3 * 3 || s[0] != 8 || s[5] != 3) {
                return cpjpeg_err(err, errlen, "SOF0 not 8-bit three-component (P %u Nf %u)",
                                  s[0], s[5]);
            }
            img->h = (s[1] << 8) | s[2];
            img->w = (s[3] << 8) | s[4];
            for (i = 0; i < 3; i++) {
                comp[i].id = s[6 + 3 * i];
                comp[i].hs = s[7 + 3 * i] >> 4;
                comp[i].vs = s[7 + 3 * i] & 15;
                comp[i].tq = s[8 + 3 * i];
                comp[i].pred = 0;
                if (comp[i].tq > 3) {
                    return cpjpeg_err(err, errlen, "SOF0 component %d Tq %d", i, comp[i].tq);
                }
            }
            if (comp[0].hs != 2 || (comp[0].vs != 1 && comp[0].vs != 2) ||
                comp[1].hs != 1 || comp[1].vs != 1 || comp[2].hs != 1 || comp[2].vs != 1) {
                return cpjpeg_err(err, errlen, "sampling %dx%d,%dx%d,%dx%d is not 4:2:2 or 4:2:0",
                                  comp[0].hs, comp[0].vs, comp[1].hs, comp[1].vs, comp[2].hs,
                                  comp[2].vs);
            }
            if (!img->w || !img->h || img->w > CPJPEG_MAX_DIM || img->h > CPJPEG_MAX_DIM) {
                return cpjpeg_err(err, errlen, "frame %dx%d out of range", img->w, img->h);
            }
            img->v = comp[0].vs;
            sof = 1;
        } else if ((m >= 0xC1 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC)) {
            return cpjpeg_err(err, errlen, "SOF%u is not baseline (only SOF0 is accepted)",
                              m - 0xC0);
        } else if (m == 0xDA) {                             /* SOS */
            int order[3];

            if (!sof || seglen != 1 + 3 * 2 + 3 || s[0] != 3) {
                return cpjpeg_err(err, errlen, "SOS without SOF0 or not one 3-component scan");
            }
            for (i = 0; i < 3; i++) {
                int cs = s[1 + 2 * i], k;

                for (k = 0; k < 3 && comp[k].id != cs; k++) {
                }
                if (k == 3) {
                    return cpjpeg_err(err, errlen, "SOS selector %d not in SOF0", cs);
                }
                order[i] = k;
                comp[k].td = s[2 + 2 * i] >> 4;
                comp[k].ta = s[2 + 2 * i] & 15;
                if (comp[k].td > 3 || comp[k].ta > 3 || !hdc[comp[k].td].defined ||
                    !hac[comp[k].ta].defined || !qdef[comp[k].tq]) {
                    return cpjpeg_err(err, errlen, "SOS component %d refers to an undefined "
                                      "table (DC %d AC %d Q %d)", k, comp[k].td, comp[k].ta,
                                      comp[k].tq);
                }
            }
            if (s[7] != 0 || s[8] != 63 || s[9] != 0) {
                return cpjpeg_err(err, errlen, "SOS Ss %u Se %u Ah/Al 0x%02x not baseline",
                                  s[7], s[8], s[9]);
            }
            p += 4 + seglen;
            {
                int mcux = (img->w + 15) / 16, mcuy = (img->h + 8 * img->v - 1) / (8 * img->v);
                int mx, my, n = 0, rst = 0, total = mcux * mcuy, bs = 8 / rate;
                CpJpegBits b = { buf + p, buf + len, 0, 0 };
                int16_t coef[64];

                img->pw = mcux * 2 * bs;
                img->ph = mcuy * bs * img->v;
                img->cw = mcux * bs;
                img->ch = mcuy * bs;
                if ((size_t)img->pw * img->ph > CPJPEG_MAX_PIXELS) {
                    return cpjpeg_err(err, errlen, "frame %dx%d too large", img->w, img->h);
                }
                img->y = malloc((size_t)img->pw * img->ph);
                img->cb = malloc((size_t)img->cw * img->ch);
                img->cr = malloc((size_t)img->cw * img->ch);
                if (!img->y || !img->cb || !img->cr) {
                    cpjpeg_free(img);
                    return cpjpeg_err(err, errlen, "out of memory");
                }
                for (my = 0; my < mcuy; my++) {
                    for (mx = 0; mx < mcux; mx++, n++) {
                        if (img->restart && n && n % img->restart == 0) {
                            b.nbits = 0;
                            if (b.p + 2 > b.end || b.p[0] != 0xFF || b.p[1] != (0xD0 | (rst & 7))) {
                                cpjpeg_free(img);
                                return cpjpeg_err(err, errlen, "RST%d missing before MCU %d",
                                                  rst & 7, n);
                            }
                            b.p += 2;
                            rst++;
                            comp[0].pred = comp[1].pred = comp[2].pred = 0;
                        }
                        for (i = 0; i < 3; i++) {
                            CpJpegComp *c = &comp[order[i]];
                            int bx, by;

                            for (by = 0; by < c->vs; by++) {
                                for (bx = 0; bx < c->hs; bx++) {
                                    uint8_t *dst;
                                    int stride;

                                    if (cpjpeg_decode_block(&b, &hdc[c->td], &hac[c->ta],
                                                            &c->pred, coef)) {
                                        cpjpeg_free(img);
                                        return cpjpeg_err(err, errlen, "entropy data ends or is "
                                                          "invalid in MCU %d of %d", n, total);
                                    }
                                    if (order[i] == 0) {
                                        stride = img->pw;
                                        dst = img->y + (size_t)(my * img->v + by) * bs * stride
                                              + (mx * 2 + bx) * bs;
                                    } else {
                                        stride = img->cw;
                                        dst = (order[i] == 1 ? img->cb : img->cr)
                                              + (size_t)my * bs * stride + mx * bs;
                                    }
                                    if (rate == 1) {
                                        cpjpeg_idct(coef, q[c->tq], dst, stride);
                                    } else {
                                        cpjpeg_idct_reduced(coef, q[c->tq], bs, dst, stride);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            return 0;
        } else if (!((m >= 0xE0 && m <= 0xEF) || m == 0xFE)) {
            return cpjpeg_err(err, errlen, "marker 0x%02x not accepted", m);
        }
        p += 4 + seglen;
    }
}

#endif /* A6700_CPJPEG_DEC_H */
