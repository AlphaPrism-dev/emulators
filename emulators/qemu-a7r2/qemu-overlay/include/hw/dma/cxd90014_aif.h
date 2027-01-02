/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_DMA_CXD90014_AIF_H
#define HW_DMA_CXD90014_AIF_H

/* Compressed RAW layout measured on the ILCE-7RM2 in RAW+J mode. */
#define A7R2_RAW_WIDTH  8000u
#define A7R2_RAW_HEIGHT 5320u

#define A7R2_VDO_WIDTH 3840u
#define A7R2_VDO_HEIGHT 2160u
#define A7R2_VDO_BYTES (A7R2_VDO_WIDTH * A7R2_VDO_HEIGHT * 3 / 2)

/* Private peer preview, separate from the VDO playback surfaces. */
#define A7R2_MON_W 640u
#define A7R2_MON_H 360u
#define A7R2_MON_BYTES (A7R2_MON_W * A7R2_MON_H * 3 / 2)
typedef struct CxdMovieScene {
    uint8_t *current, *poster;
} CxdMovieScene;
void cxd90014_aif_set_scene(DeviceState *dev, CxdMovieScene *scene);

typedef const uint8_t *(*CxdVdoFrameFn)(void *opaque, unsigned side,
                                        uint32_t base);
void cxd90014_aif_set_vdo(DeviceState *dev, CxdVdoFrameFn frame, void *opaque,
                          unsigned side);

typedef const uint8_t *(*CxdRawFrameFn)(void *opaque);
void cxd90014_aif_set_raw(DeviceState *dev, CxdRawFrameFn frame, void *opaque);
void cxd90014_aif_set_rc(DeviceState *dev, DeviceState *rc,
                         DeviceState *mdma, unsigned side);
void cxd90014_aif_movie_preview(DeviceState *dev, unsigned unit, uint32_t bus,
                                uint32_t frame);
void cxd90014_aif_movie_luma(DeviceState *dev, unsigned unit, uint32_t bus,
                             uint32_t frame);

#endif
