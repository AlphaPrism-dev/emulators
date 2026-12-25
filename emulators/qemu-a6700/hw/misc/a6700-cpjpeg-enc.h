/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Baseline JPEG entropy encoder for the ILCE-6700 CP codec model (a6700-cpjpeg.c): one scan of 4:2:2 MCUs
 * (16 x 8: Y Y Cb Cr) with the quantiser and Huffman tables the firmware loads, then EOI.  No markers before the
 * scan: the CP writes the headers itself.  Header-only so that tests/test_a6700_cpjpeg_enc.py can compile it
 * with the host C compiler.
 */
#ifndef A6700_CPJPEG_ENC_H
#define A6700_CPJPEG_ENC_H

#include <math.h>
#include <stdint.h>
#include <stddef.h>

typedef struct CpjEncHuff {
    uint16_t code[256];
    uint8_t len[256];
} CpjEncHuff;

typedef struct CpjEncTables {
    uint8_t q[2][64];           /* luma, chroma; in the zigzag order of a DQT segment */
    CpjEncHuff dc[2], ac[2];
} CpjEncTables;

typedef struct CpjEncOut {
    uint8_t *buf;
    size_t len, cap;
    uint64_t bits;
    unsigned n;
    int full;
} CpjEncOut;

/* A DHT segment's 16 counts and values to codes.  Non-zero if they are not a prefix code of at most max values. */
static inline int cpj_enc_huff(CpjEncHuff *h, const uint8_t *count, const uint8_t *val, unsigned max)
{
    unsigned code = 0, k = 0;

    for (unsigned i = 0; i < 256; i++) {
        h->len[i] = 0;
    }
    for (unsigned l = 1; l <= 16; l++, code <<= 1) {
        for (unsigned i = 0; i < count[l - 1]; i++, k++, code++) {
            if (k >= max || code >= (1u << l)) {
                return 1;
            }
            h->code[val[k]] = code;
            h->len[val[k]] = l;
        }
    }
    return !k;
}

static inline void cpj_enc_byte(CpjEncOut *o, uint8_t b)
{
    if (o->len < o->cap) {
        o->buf[o->len++] = b;
    } else {
        o->full = 1;
    }
}

static inline void cpj_enc_bits(CpjEncOut *o, uint32_t v, unsigned n)
{
    o->bits = o->bits << n | (v & ((1u << n) - 1));
    o->n += n;
    while (o->n >= 8) {
        uint8_t b = o->bits >> (o->n - 8);

        cpj_enc_byte(o, b);
        if (b == 0xFF) {
            cpj_enc_byte(o, 0);
        }
        o->n -= 8;
    }
}

static inline void cpj_enc_value(CpjEncOut *o, const CpjEncHuff *h, unsigned run, int v)
{
    unsigned mag = v < 0 ? -v : v, size = 0;

    while (mag >> size) {
        size++;
    }
    cpj_enc_bits(o, h->code[run << 4 | size], h->len[run << 4 | size]);
    if (size) {
        cpj_enc_bits(o, v < 0 ? v - 1 : v, size);
    }
}

static const uint8_t cpj_enc_zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21,
    28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61,
    54, 47, 55, 62, 63
};

/* One 8x8 block: samples at p, step bytes apart, pitch bytes per row, columns and rows clamped to nx / ny. */
static inline void cpj_enc_block(CpjEncOut *o, const float cosine[8][8], const uint8_t *p, size_t pitch,
                                 unsigned step, unsigned nx, unsigned ny, const uint8_t *q, const CpjEncHuff *dc,
                                 const CpjEncHuff *ac, int *pred)
{
    float in[8][8], tmp[8][8];
    unsigned run = 0;

    for (unsigned y = 0; y < 8; y++) {
        const uint8_t *row = p + (y < ny ? y : ny - 1) * pitch;

        for (unsigned x = 0; x < 8; x++) {
            in[y][x] = (float)row[(x < nx ? x : nx - 1) * step] - 128.0f;
        }
    }
    for (unsigned y = 0; y < 8; y++) {
        for (unsigned u = 0; u < 8; u++) {
            float s = 0;

            for (unsigned x = 0; x < 8; x++) {
                s += in[y][x] * cosine[u][x];
            }
            tmp[y][u] = s;
        }
    }
    for (unsigned k = 0; k < 64; k++) {
        unsigned u = cpj_enc_zigzag[k] % 8, v = cpj_enc_zigzag[k] / 8;
        float s = 0;
        int c;

        for (unsigned y = 0; y < 8; y++) {
            s += tmp[y][u] * cosine[v][y];
        }
        c = (int)lrintf(s / (q[k] ? q[k] : 1));
        if (!k) {
            cpj_enc_value(o, dc, 0, c - *pred);
            *pred = c;
            continue;
        }
        c = c > 1023 ? 1023 : c < -1023 ? -1023 : c;
        if (!c) {
            run++;
            continue;
        }
        for (; run > 15; run -= 16) {
            cpj_enc_bits(o, ac->code[0xF0], ac->len[0xF0]);
        }
        cpj_enc_value(o, ac, run, c);
        run = 0;
    }
    if (run) {
        cpj_enc_bits(o, ac->code[0], ac->len[0]);
    }
}

/*
 * The scan of a w x h picture of C,Y pixel pairs (Cb on even, Cr on odd columns; w even), lines pitch bytes apart.
 * Returns the bytes written including EOI, 0 if they do not fit in cap.
 */
static inline size_t cpj_encode_422(const uint8_t *cy, size_t pitch, unsigned w, unsigned h, const CpjEncTables *t,
                                    uint8_t *out, size_t cap)
{
    CpjEncOut o = { out, 0, cap, 0, 0, 0 };
    float cosine[8][8];
    int pred[3] = { 0, 0, 0 };

    for (unsigned u = 0; u < 8; u++) {
        for (unsigned x = 0; x < 8; x++) {
            cosine[u][x] = (u ? 0.5f : 0.35355339f) * cosf((2 * x + 1) * u * 3.14159265f / 16);
        }
    }
    for (unsigned y = 0; y < h && !o.full; y += 8) {
        const uint8_t *row = cy + y * pitch;
        unsigned ny = h - y < 8 ? h - y : 8;

        for (unsigned x = 0; x < w; x += 16) {
            for (unsigned b = 0; b < 2; b++) {
                unsigned x0 = x + 8 * b < w ? x + 8 * b : w - 2;

                cpj_enc_block(&o, cosine, row + 2 * x0 + 1, pitch, 2, w - x0, ny, t->q[0], &t->dc[0], &t->ac[0],
                              &pred[0]);
            }
            for (unsigned c = 0; c < 2; c++) {
                unsigned n = (w - x) / 2;

                cpj_enc_block(&o, cosine, row + 2 * x + 2 * c, pitch, 4, n, ny, t->q[1], &t->dc[1], &t->ac[1],
                              &pred[1 + c]);
            }
        }
    }
    if (o.n) {
        cpj_enc_bits(&o, 0x7F, 8 - o.n);
    }
    cpj_enc_byte(&o, 0xFF);
    cpj_enc_byte(&o, 0xD9);
    return o.full ? 0 : o.len;
}

#endif
