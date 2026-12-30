/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_DMA_CXD90014_AIF_H
#define HW_DMA_CXD90014_AIF_H

/* Compressed RAW layout measured on the ILCE-7RM2 in RAW+J mode. */
#define A7R2_RAW_WIDTH  8000u
#define A7R2_RAW_HEIGHT 5320u

typedef const uint8_t *(*CxdRawFrameFn)(void *opaque);
void cxd90014_aif_set_raw(DeviceState *dev, CxdRawFrameFn frame, void *opaque);
void cxd90014_aif_movie_preview(DeviceState *dev, unsigned unit, uint32_t bus,
                                uint32_t frame);

#endif
