/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sony CXD90045 / CXD90057 Digital Front-End (DFE) Sensor Timing,
 * Coprocessor Mailbox, SLVS-EC Receiver, and RdcW0 Bayer RAW DMA Model.
 */

#ifndef HW_MISC_CXD90045_DFE_H
#define HW_MISC_CXD90045_DFE_H

#include "qemu/osdep.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/misc/cxd90045_cam.h"
#include "system/memory.h"

#define TYPE_CXD90045_DFE "cxd90045-dfe"

/*
 * Verified GIC interrupt IDs in ILCE-6400 av-cam.bin IRQ registration table
 * (0x645046F8 / 0x64504708):
 *   - GIC ID 135 (SPI 103): 0x6377DDBC ("IMG:dfe_int_handler0")
 *   - GIC ID 136 (SPI 104): 0x6377DC08 (DFE vector dispatcher via 0xFC01FF00)
 */
#define CXD90045_DFE_IRQ_ERR_GIC  135
#define CXD90045_DFE_IRQ_MAIN_GIC 136

bool cxd90014_p2s_imx284_streaming(DeviceState *dev);

DeviceState *cxd90045_dfe_create(MachineState *machine,
                                 MemoryRegion *sysmem,
                                 DeviceState *p2s1,
                                 DeviceState *vph,
                                 const Cxd90045LiveViewSource *lv_src,
                                 qemu_irq irq_main,
                                 qemu_irq irq_err);

/* Opt-in DfeTop path-end events (machine dfe-path-end=on); off by default. */
void cxd90045_dfe_set_path_end_hle(DeviceState *dev, bool enabled);

typedef struct Cxd90045DfeFrameInfo {
    uint32_t pa;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint32_t max_val;
    uint32_t seq;
} Cxd90045DfeFrameInfo;

bool cxd90045_dfe_get_last_frame(Cxd90045DfeFrameInfo *out);

#endif /* HW_MISC_CXD90045_DFE_H */
