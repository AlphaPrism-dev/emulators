/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 generic E-mount lens on the CP (sony-a6700-cp cp-lens, default on; =off: empty mount).
 * See a6700-lens.c for the contract.
 */
#ifndef A6700_LENS_H
#define A6700_LENS_H

/* The DMAC 0 register page whose channels 0 and 1 the CP uses for the lens UART. */
#define A6700_LENS_DMAC_BASE  0xF1058000ULL
#define A6700_LENS_DMAC_SIZE  0x140

/*
 * gpio: the CP a6700-gpio (lens pins); dmac_irq: the GIC input of INTID 0x17B; sysmem: the CP
 * address space the DMA channels move bytes in; mf: the lens's AF/MF switch stands at MF.
 */
void a6700_lens_create(MemoryRegion *sysmem, DeviceState *gpio, qemu_irq dmac_irq,
                       bool mf);

/* The aperture the lens stands at: 0x1000 + 256 * Av (N^2 = 2^Av); F2.8 before the lens exists. */
uint16_t a6700_lens_aperture(void);

/* One V of the body: the lens sends its per-V frame. */
void a6700_lens_vd(void);

#endif
