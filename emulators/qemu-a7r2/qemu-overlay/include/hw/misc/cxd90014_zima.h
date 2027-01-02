/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/include/hw/misc/cxd90014_zima.h.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator, there as part of hw/misc/cxd90014_sa.c); not
 * part of voxivoid/a6000-qemu.
 */
/*
 * Simulated ZIMA still JPEG codec commands of the ILCE-6000 (opt-in,
 * machine option still-capture), see hw/misc/cxd90014_zima.c.
 */

#ifndef HW_MISC_CXD90014_ZIMA_H
#define HW_MISC_CXD90014_ZIMA_H

typedef struct CxdZima CxdZima;

/* One immutable source per machine, shared by JPEG and FE capture. */
typedef struct CxdStill CxdStill;
struct CxdMovieScene;
void cxd90014_still_set_movie(CxdStill *still, struct CxdMovieScene *scene);
CxdStill *cxd90014_still_new(const char *source, Error **errp);
CxdZima *cxd90014_zima_new(unsigned index, CxdStill *still);
const uint8_t *cxd90014_still_raw(void *opaque);

/* a CxdSaCommandFn (hw/misc/cxd90014_sa.h); opaque = CxdZima */
void cxd90014_zima_command(void *opaque, unsigned index, int src,
                           uint32_t op, uint32_t desc);

#endif
