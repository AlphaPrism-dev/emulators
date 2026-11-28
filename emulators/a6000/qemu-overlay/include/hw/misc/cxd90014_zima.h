/* SPDX-License-Identifier: GPL-2.0-or-later */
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

/* still_source: "file:PATH" of a binary PGM / PPM, or NULL for colour bars */
CxdZima *cxd90014_zima_new(unsigned index, const char *still_source);

/* a CxdSaCommandFn (hw/misc/cxd90014_sa.h); opaque = CxdZima */
void cxd90014_zima_command(void *opaque, unsigned index, int src,
                           uint32_t op, uint32_t desc);

#endif
