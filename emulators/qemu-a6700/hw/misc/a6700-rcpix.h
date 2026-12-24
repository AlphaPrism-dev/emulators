/*
 * ILCE-6700 "rc" resize engines (CP and AP have the same block): the scaling of one plane of two-byte pixels,
 * shared by both models.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef A6700_RCPIX_H
#define A6700_RCPIX_H

/* One sample of a plane of 16-bit pixels at (x, y) in 1/4096, 'step' bytes apart. */
static inline uint8_t a6700_rc_sample(const uint8_t *src, uint32_t pitch, uint32_t n, uint32_t h, unsigned step,
                                      uint64_t x, uint64_t y)
{
    uint32_t x0 = MIN(x >> 12, n - 1), x1 = MIN(x0 + 1, n - 1), y0 = MIN(y >> 12, h - 1), y1 = MIN(y0 + 1, h - 1);
    uint32_t fx = x & 0xFFF, fy = y & 0xFFF;
    const uint8_t *a = src + (size_t)y0 * pitch, *b = src + (size_t)y1 * pitch;
    uint32_t top = a[x0 * step] * (4096 - fx) + a[x1 * step] * fx;
    uint32_t bot = b[x0 * step] * (4096 - fx) + b[x1 * step] * fx;

    return ((uint64_t)top * (4096 - fy) + (uint64_t)bot * fy + (1 << 23)) >> 24;
}

/*
 * Bilinear 4:2:2 resize, packed lines of sp / dp bytes.  'c' is the chroma byte of a pixel (0 or 1); Cb or Cr
 * sit every second pixel.  hstep and vstep are source pixels per destination pixel in 1/4096.
 * [A] the first sample is on the first source pixel.
 */
static inline void a6700_rc_scale(const uint8_t *src, uint32_t sp, uint32_t sw, uint32_t sh, uint8_t *dst,
                                  uint32_t dp, uint32_t dw, uint32_t dh, uint32_t hstep, uint32_t vstep, unsigned c)
{
    for (uint32_t y = 0; y < dh; y++) {
        for (uint32_t x = 0; x < dw; x++) {
            uint8_t *d = dst + (size_t)y * dp + 2 * x;

            d[c] = a6700_rc_sample(src + 2 * (x & 1) + c, sp, sw / 2, sh, 4, (uint64_t)(x / 2) * hstep,
                                   (uint64_t)y * vstep);
            d[c ^ 1] = a6700_rc_sample(src + (c ^ 1), sp, sw, sh, 2, (uint64_t)x * hstep, (uint64_t)y * vstep);
        }
    }
}

#endif
