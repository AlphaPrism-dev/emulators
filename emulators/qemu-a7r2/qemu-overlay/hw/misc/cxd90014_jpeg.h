/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/hw/misc/cxd90014_jpeg.h.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator); not part of voxivoid/a6000-qemu.
 */
/*
 * Baseline JPEG scan encoder for the CXD90014 ZIMA still codec HLE.
 */

#ifndef HW_MISC_CXD90014_JPEG_H
#define HW_MISC_CXD90014_JPEG_H

/*
 * Encode a 4:2:2 picture (Y w x h, Cb / Cr w/2 x h; w a multiple of 16,
 * h a multiple of 8) with the T.81 Annex K Huffman tables.  q_luma and
 * q_chroma are in zigzag order, as in a DQT segment.  Returns the scan
 * data (byte-stuffed, padded) followed by EOI.
 */
GByteArray *cxd90014_jpeg_encode_422(const uint8_t *y, const uint8_t *cb,
                                     const uint8_t *cr, unsigned w,
                                     unsigned h, const uint8_t q_luma[64],
                                     const uint8_t q_chroma[64]);

/*
 * Decode such a scan (w a multiple of 16) into packed U Y V Y, reduced by
 * scale = 1, 2, 4 or 8: (w / scale) x (h / scale) pixels, `stride` bytes
 * per line.  q tables in zigzag order.
 */
bool cxd90014_jpeg_decode_422(const uint8_t *scan, size_t len, unsigned w,
                              unsigned h, const uint8_t q_luma[64],
                              const uint8_t q_chroma[64], unsigned scale,
                              uint8_t *uyvy, size_t stride);

#endif
