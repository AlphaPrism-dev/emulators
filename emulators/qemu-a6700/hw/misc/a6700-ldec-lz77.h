/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sony LDEC LZ77 stream decoder for the ILCE-6700 a6700-ldec device (E9421).
 *
 * Provenance: the stream format and the decoding rules are the A6400 decoder
 * `cxd90045_ldec_lz77_decode` (emulators/qemu-a6400/qemu-overlay/hw/arm/
 * sony_a6400.c, verified on a6400 E0657), the chunk iteration is the resumable
 * form of `lz77_stream` from emulators/a6000/qemu-overlay/hw/misc/
 * cxd90014_ldec.c (voxivoid/a6000-qemu, from Oein/a5000-emulator, GPL-2.0).
 * Chunk kinds: 0x0F stored (4-byte header: kind, skip, u16 length), 0xF0
 * compressed (flag bytes; flag 0 = 8 literals; a back-reference token with
 * distance 0 ends the chunk).
 *
 * Differences from the sources, all fail-closed:
 *  - input that ends inside a chunk is "incomplete", not an error, so the
 *    device can feed it page by page and resume at the last chunk boundary;
 *  - a back-reference before the start of the output, or output that would
 *    pass `cap`, is malformed (the A6000 code filled zeros / truncated);
 *  - the A6400 limit "stop at max_out" is kept (`op < cap` loop condition).
 *
 * Pure C (no QEMU types) so a host harness can include it unchanged.
 */
#ifndef A6700_LDEC_LZ77_H
#define A6700_LDEC_LZ77_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    A6700_LDEC_LZ77_OK = 0,
    A6700_LDEC_LZ77_BAD = -1,
};

/*
 * Decode whole chunks of in[*ip, inlen) into out[*op, cap).  *ip / *op are
 * the resume state: they always point at a chunk boundary and advance past
 * every completed chunk.  A chunk that is not complete yet is left untouched
 * (it is decoded again on the next call).  *complete is set when every input
 * byte was consumed by whole chunks.
 */
static inline int a6700_ldec_lz77_stream(const uint8_t *in, size_t inlen,
                                         uint8_t *out, size_t cap,
                                         size_t *ip, size_t *op,
                                         bool *complete)
{
    static const uint8_t lens[16] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32, 64
    };
    size_t i = *ip, o_done = *op;

    *complete = false;
    while (i < inlen && o_done < cap) {
        uint8_t kind = in[i];

        if (kind == 0x0f) {                    /* stored chunk */
            size_t n;

            if (i + 4 > inlen) {
                break;
            }
            n = in[i + 2] | ((size_t)in[i + 3] << 8);
            if (i + 4 + n > inlen) {
                break;
            }
            if (o_done + n > cap) {
                return A6700_LDEC_LZ77_BAD;
            }
            memcpy(out + o_done, in + i + 4, n);
            o_done += n;
            i += 4 + n;
            continue;
        }
        if (kind != 0xf0) {
            return A6700_LDEC_LZ77_BAD;
        }
        {
            size_t j = i + 1, o = o_done;
            bool end = false, partial = false;

            while (!end && !partial) {
                uint8_t flags;
                int b;

                if (j >= inlen) {
                    partial = true;
                    break;
                }
                flags = in[j++];
                for (b = 0; b < 8; b++) {
                    if ((flags >> b) & 1) {
                        uint8_t d0, d1;
                        uint32_t dist, len, k;

                        if (j + 2 > inlen) {
                            partial = true;
                            break;
                        }
                        d0 = in[j];
                        d1 = in[j + 1];
                        j += 2;
                        dist = ((uint32_t)(d0 & 0x0f) << 8) | d1;
                        if (dist == 0) {
                            end = true;
                            break;
                        }
                        len = lens[d0 >> 4];
                        if (dist > o || o + len > cap) {
                            return A6700_LDEC_LZ77_BAD;
                        }
                        for (k = 0; k < len; k++, o++) {
                            out[o] = out[o - dist];
                        }
                    } else {
                        if (j >= inlen) {
                            partial = true;
                            break;
                        }
                        if (o >= cap) {
                            return A6700_LDEC_LZ77_BAD;
                        }
                        out[o++] = in[j++];
                    }
                }
            }
            if (partial) {
                break;
            }
            o_done = o;
            i = j;
        }
    }
    *ip = i;
    *op = o_done;
    *complete = (i == inlen);
    return A6700_LDEC_LZ77_OK;
}

#endif /* A6700_LDEC_LZ77_H */
