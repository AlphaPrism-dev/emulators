/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sony compressed raw ("ARW2", 8 bit per pixel): encoder for the still frame the ILCE-6700 CP model writes into the
 * raw capture ports, decoder for its still development.  Header-only so that tests/test_a6700_arw2.py can compile it with the host C compiler.
 * Written from the public description of the file format [W], not from any decoder's source.
 *
 * [W] A line is a run of 32-column spans.  Each span holds two 16-byte blocks: first its 16 even columns (one
 * colour of the Bayer row), then its 16 odd columns.  A block is one little-endian 128-bit word: bits 0..10 the
 * largest of the 16 codes, 11..21 the smallest, 22..25 the position of the largest, 26..29 of the smallest, then
 * the 14 other codes as 7-bit (code - smallest) >> shift, the shift (0..4) the least with max - min < 128 << shift.
 * [W] An 11-bit code c stands for the 14-bit sample curve[2 * c]; the curve rises by 1 per entry up to the first
 * of the four points of the file's tone curve tag, then by 2, 4, 8 and 16 up to entry 4095.  The points are the
 * ones of the camera's own files [O], >> 2.
 */
#ifndef A6700_ARW2_H
#define A6700_ARW2_H

#include <stdint.h>

#define A6700_ARW2_SPAN     32          /* columns, and bytes, per pair of blocks */

/* The 14-bit sample curve, entries 0..4095. */
static inline void a6700_arw2_curve(uint16_t curve[4096])
{
    static const unsigned point[6] = { 0, 8000 >> 2, 10400 >> 2, 12900 >> 2, 14100 >> 2, 4095 };

    curve[0] = 0;
    for (unsigned s = 0; s < 5; s++) {
        for (unsigned j = point[s] + 1; j <= point[s + 1]; j++) {
            curve[j] = curve[j - 1] + (1u << s);
        }
    }
}

/* code_of[v]: the code whose sample is nearest to the 14-bit sample v [A: the hardware's rounding is unknown]. */
static inline void a6700_arw2_table(uint16_t code_of[16384])
{
    uint16_t curve[4096];
    unsigned c = 0;

    a6700_arw2_curve(curve);
    for (unsigned v = 0; v < 16384; v++) {
        while (c < 2047 && 2 * v >= (unsigned)curve[2 * c] + curve[2 * c + 2]) {
            c++;
        }
        code_of[v] = c;
    }
}

static inline void a6700_arw2_put(uint64_t w[2], unsigned bit, unsigned n, uint32_t v)
{
    w[bit / 64] |= (uint64_t)v << (bit % 64);
    if (bit % 64 + n > 64) {
        w[1] |= (uint64_t)v >> (64 - bit % 64);
    }
}

/* One block: the 16 samples pix[0], pix[2], ... pix[30] (14 bit) to 16 bytes. */
static inline void a6700_arw2_block(const uint16_t *pix, uint8_t *out, const uint16_t *code_of)
{
    unsigned v[16], imax = 0, imin = 0, sh = 0, bit = 30;
    uint64_t w[2] = { 0, 0 };

    for (unsigned i = 0; i < 16; i++) {
        v[i] = code_of[pix[2 * i] & 0x3FFF];
        if (v[i] > v[imax]) {
            imax = i;
        }
        if (v[i] < v[imin]) {
            imin = i;
        }
    }
    if (imin == imax) {
        imin = (imax + 1) % 16;         /* two positions, or a flat block would need 15 deltas */
    }
    while (sh < 4 && (0x80u << sh) <= v[imax] - v[imin]) {
        sh++;
    }
    a6700_arw2_put(w, 0, 11, v[imax]);
    a6700_arw2_put(w, 11, 11, v[imin]);
    a6700_arw2_put(w, 22, 4, imax);
    a6700_arw2_put(w, 26, 4, imin);
    for (unsigned i = 0; i < 16; i++) {
        if (i != imax && i != imin) {
            unsigned d = (v[i] - v[imin]) >> sh;

            a6700_arw2_put(w, bit, 7, d > 127 ? 127 : d);
            bit += 7;
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        out[i] = w[i / 8] >> (8 * (i % 8));
    }
}

/* One block back to its 16 samples pix[0], pix[2], ... pix[30] (14 bit). */
static inline void a6700_arw2_unblock(const uint8_t *in, uint16_t *pix, const uint16_t *curve)
{
    uint64_t w[2] = { 0, 0 };
    unsigned max, min, imax, imin, sh = 0, bit = 30;

    for (unsigned i = 0; i < 16; i++) {
        w[i / 8] |= (uint64_t)in[i] << (8 * (i % 8));
    }
    max = w[0] & 0x7FF;
    min = (w[0] >> 11) & 0x7FF;
    imax = (w[0] >> 22) & 0xF;
    imin = (w[0] >> 26) & 0xF;
    while (sh < 4 && max >= min && (0x80u << sh) <= max - min) {
        sh++;
    }
    for (unsigned i = 0; i < 16; i++) {
        unsigned c;

        if (i == imax) {
            c = max;
        } else if (i == imin) {
            c = min;
        } else {
            /* with imax == imin 15 positions are left for the block's 14 deltas: the last one has no bits */
            uint64_t d = bit < 128 ? w[bit / 64] >> (bit % 64) : 0;

            if (bit % 64 > 57 && bit < 64) {
                d |= w[1] << (64 - bit % 64);
            }
            c = min + ((d & 0x7F) << sh);
            bit += 7;
        }
        pix[2 * i] = curve[2 * (c > 2047 ? 2047 : c)];
    }
}

/* n samples of one line (a multiple of A6700_ARW2_SPAN) to n bytes. */
static inline void a6700_arw2_line(const uint16_t *pix, unsigned n, uint8_t *out, const uint16_t *code_of)
{
    for (unsigned x = 0; x + A6700_ARW2_SPAN <= n; x += A6700_ARW2_SPAN) {
        a6700_arw2_block(pix + x, out + x, code_of);
        a6700_arw2_block(pix + x + 1, out + x + 16, code_of);
    }
}

#endif
