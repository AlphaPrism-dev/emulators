/*
 * QEMU version compatibility for the sony-a6700 machine sources (E9430).
 *
 * The machine builds on QEMU 10.0.0 (current) and 11.1.x (port). Include this right after
 * "qemu/osdep.h" (which brings config-host.h with QEMU_VERSION_MAJOR/MINOR). Every shim keeps
 * the 10.0.0 spelling in the machine sources and maps it to the 11.1 API; on 10.0.0 this
 * header changes nothing. Other versions are refused at compile time (only 10.0 and 11.1
 * were built and checked).
 *
 * API changes covered (10.0.0 -> 11.1.x):
 *   - TypeInfo.class_init takes `const void *data` (A6700_CLASS_DATA);
 *   - CharBackend was renamed CharFrontend (typedef below);
 *   - icount_enabled()/icount_get_raw()/icount_to_ns() moved to "exec/icount.h";
 *   - load_image_targphys() gained an Error **errp argument (NULL keeps the 10.0 silence);
 *   - dpy_gfx_replace_surface()/dpy_gfx_update_full() became qemu_console_set_surface()/
 *     qemu_console_update_full();
 *   - GraphicHwOps.gfx_update returns bool (true: handled synchronously);
 *   - graphic_console_init() became qemu_graphic_console_create();
 *   - sdbus_do_command() takes the response buffer size (A6700_SDBUS_DO_COMMAND);
 *   - cpu_unwind_state_data() is declared in "accel/tcg/cpu-loop.h";
 *   - a machine TypeInfo must name its target interface (A6700_MACHINE_INTERFACES), or
 *     11.x hides it from qemu-system-aarch64 (no "-machine sony-a6700");
 *   - ChardevClass.open(chr, backend, &be_opened, errp) became
 *     bool chr_open(chr, backend, errp); a backend that opens at once now sends
 *     CHR_EVENT_OPENED itself, so "return true without an event" equals be_opened = false.
 *   - moved headers (hw/sysbus.h -> hw/core/sysbus.h, exec/memory.h -> system/memory.h, ...)
 *     are handled by forwarding headers that install_machine.sh adds to an 11.1 tree.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef A6700_QEMU_COMPAT_H
#define A6700_QEMU_COMPAT_H

#if QEMU_VERSION_MAJOR == 10 && QEMU_VERSION_MINOR == 0
#define A6700_QEMU_11 0
#elif QEMU_VERSION_MAJOR == 11 && QEMU_VERSION_MINOR == 1
#define A6700_QEMU_11 1
#else
#error "sony-a6700: only QEMU 10.0.x and 11.1.x are supported (see emulators/qemu-a6700/qemu_tree.py)"
#endif

#if A6700_QEMU_11
#include "chardev/char-fe.h"
#include "exec/icount.h"
#include "ui/console.h"

#define A6700_CLASS_DATA const void
typedef CharFrontend CharBackend;
#define A6700_LOAD_IMAGE_TARGPHYS(file, addr, max) load_image_targphys((file), (addr), (max), NULL)
#define dpy_gfx_replace_surface(con, surface) qemu_console_set_surface((con), (surface))
#define dpy_gfx_update_full(con) qemu_console_update_full(con)
#define A6700_GFX_UPDATE_RET bool
#define A6700_GFX_UPDATE_DONE true
#define graphic_console_init(dev, head, ops, opaque) \
    qemu_graphic_console_create((dev), (head), (ops), (opaque))
/* resp must be an array (its size is the response buffer size 11.1 asks for) */
#define A6700_SDBUS_DO_COMMAND(bus, req, resp) sdbus_do_command((bus), (req), (resp), sizeof(resp))
#include "accel/tcg/cpu-loop.h"   /* cpu_unwind_state_data() */
#include "hw/arm/machines-qom.h"
/* 11.x lists a machine only in binaries whose target interface it declares */
#define A6700_MACHINE_INTERFACES aarch64_machine_interfaces
#else
#define A6700_MACHINE_INTERFACES NULL
#define A6700_CLASS_DATA void
#define A6700_LOAD_IMAGE_TARGPHYS(file, addr, max) load_image_targphys((file), (addr), (max))
#define A6700_SDBUS_DO_COMMAND(bus, req, resp) sdbus_do_command((bus), (req), (resp))
#define A6700_GFX_UPDATE_RET void
#define A6700_GFX_UPDATE_DONE
#endif

#endif /* A6700_QEMU_COMPAT_H */
