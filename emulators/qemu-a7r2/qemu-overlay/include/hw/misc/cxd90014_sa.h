/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted for QEMU 10.1 / ILCE-7RM2 from AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/qemu-overlay/include/hw/misc/cxd90014_sa.h.
 * Addresses in the upstream notes below refer to the ILCE-6000.
 */
/*
 * Written for the sony-a6000 machine of this directory;
 * not part of voxivoid/a6000-qemu.
 */
/*
 * Command hook of the shared CXD90014 SA core model (hw/misc/cxd90014_sa.c,
 * added by the ILCE-6000 patch).
 */

#ifndef HW_MISC_CXD90014_SA_H
#define HW_MISC_CXD90014_SA_H

#include "hw/qdev-core.h"

/*
 * A command for the running SA program: +0x00C "send" bit 0 / 16 / 1 says
 * that one is in the host->SA mailbox of source A / B / C (src 0 / 1 / 2).
 * op = mailbox word 0, desc = mailbox word 1.  The handler runs delay-us
 * after the send; the model then clears the send bit and raises factor
 * bit 0 of that source.
 */
typedef void (*CxdSaCommandFn)(void *opaque, unsigned index, int src,
                               uint32_t op, uint32_t desc);

/*
 * Install a handler on one core.  With a handler, every send goes to it
 * on enabled cores. A program
 * start may report factor 0x80 when the client did not
 * arm bit 0.  Not part of the migration stream.
 */
void cxd90014_sa_set_command_hle(DeviceState *dev, CxdSaCommandFn fn,
                                 void *opaque);

#endif
