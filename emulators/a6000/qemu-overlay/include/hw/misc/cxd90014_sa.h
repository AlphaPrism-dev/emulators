/* SPDX-License-Identifier: GPL-2.0-or-later */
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

#include "hw/core/qdev.h"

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
 * instead of the model's own source-A command handling, and a program
 * start completes with the factor bits the client armed when it did not
 * arm bit 0.  Not part of the migration stream.
 */
void cxd90014_sa_set_command_hle(DeviceState *dev, CxdSaCommandFn fn,
                                 void *opaque);

#endif
