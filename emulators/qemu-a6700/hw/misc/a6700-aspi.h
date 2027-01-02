/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 "ASPI": the CP's SPI master at 0xF101C000 and the Adam PL022 slave on the other end of the
 * wires.  See a6700-aspi.c.
 */
#ifndef A6700_ASPI_H
#define A6700_ASPI_H

/* DeviceState and MemoryRegion come from qemu/typedefs.h (qemu/osdep.h); include this after osdep. */

/* CP side: SSI units at 0xF101C000 (unit 0 interrupt = CP INTID 410), clients of the PL080 (create that first). */
void a6700_aspi_create_cp(MemoryRegion *sysmem, DeviceState *gic);
/*
 * Adam side: the slave PL022 at 0x01009000 in Adam's space (Adam INTID 65), with its DMA unit at 0x0100B000, whose
 * register words belong to the machine (the same block is Adam's copy engine) and whose transfers go through as
 * (Adam INTIDs 73 and 74).  The machine calls a6700_aspi_adam_dma_write after storing a word of that block and a6700_aspi_adam_dma_read at a
 * load from it.
 */
void a6700_aspi_create_adam(MemoryRegion *space, DeviceState *gic, uint32_t *dma_regs, AddressSpace *as);
void a6700_aspi_adam_reset(void);
void a6700_aspi_adam_dma_write(unsigned off);
void a6700_aspi_adam_dma_read(unsigned off);

#endif
