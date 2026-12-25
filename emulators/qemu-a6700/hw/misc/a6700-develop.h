/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 still development, the pixel math of the stand-in [A] (not Sony's image pipe): demosaic by RGGB quad,
 * black 512, white 16383 (14-bit), gains 1, linear tone, BT.601 full range.  Output is packed 4:2:2, either 8-bit
 * (C Y C Y, Cb first) or 10-bit (Cb Y Cr Y per 5 bytes, little-endian) [A].  Plain C: also built by the host test.
 */
#ifndef A6700_DEVELOP_H
#define A6700_DEVELOP_H

#include <stdbool.h>
#include <stdint.h>

/* 14-bit sample / 16 to 8 bit */
static inline void a6700_develop_levels(uint8_t level[1024])
{
    for (unsigned i = 0; i < 1024; i++) {
        int v = (int)(i * 16) - 512;

        level[i] = v < 0 ? 0 : (v * 255 + (16383 - 512) / 2) / (16383 - 512);
    }
}

/*
 * One output line of the strip [x0, x0 + w) of a picture pw wide, whose pixel x comes from the raw column
 * 40 + x * main_w / pw.  raw holds two raw lines (an RG and a GB one) of raw_w samples.  w is even.
 */
static inline void a6700_develop_line(const uint16_t *raw, unsigned raw_w, const uint8_t level[1024], unsigned x0,
                                      unsigned w, unsigned pw, unsigned main_w, bool deep, uint8_t *line)
{
    for (unsigned x = 0; x < w; x += 2) {
        int yy[2], cb = 0, cr = 0;

        for (unsigned i = 0; i < 2; i++) {
            unsigned sx = (40 + (uint64_t)(x0 + x + i) * main_w / pw) & ~1u;
            int r = level[raw[sx] >> 4], b = level[raw[raw_w + sx + 1] >> 4];
            int g = level[(raw[sx + 1] + raw[raw_w + sx]) >> 5];
            int u = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
            int v = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;

            yy[i] = (77 * r + 150 * g + 29 * b + 128) >> 8;
            cb += u > 255 ? 255 : u;
            cr += v > 255 ? 255 : v;
        }
        if (!deep) {
            line[2 * x] = (cb + 1) / 2;
            line[2 * x + 1] = yy[0];
            line[2 * x + 2] = (cr + 1) / 2;
            line[2 * x + 3] = yy[1];
        } else {
            uint64_t v = (uint64_t)(cb * 2) | (uint64_t)(yy[0] << 2) << 10 | (uint64_t)(cr * 2) << 20 |
                         (uint64_t)(yy[1] << 2) << 30;

            for (unsigned i = 0; i < 5; i++) {
                line[x / 2 * 5 + i] = v >> (8 * i);
            }
        }
    }
}

#endif
