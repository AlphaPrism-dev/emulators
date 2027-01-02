/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 AP <-> CP PCIe bus address forms (plan AO, G4/G11/G12).
 *
 * A PCIe address is only a TLP address and each receiver decodes it, so one number means different things per
 * direction.  This header holds the one decision per direction.  sony-a6700.c calls a6700_busform_to_cp for the GPL
 * slot's peer side, the DW eDMA destination and the outbound CPU aperture; sony-a6700-cp.c and the AP's reverse
 * check call a6700_busform_to_ap.  No QEMU dependency: tests/test_a6700_busform.py compiles this file unchanged.
 * Every check covers the whole [bus, bus + len), not only its start.
 *
 * AP -> CP, the bus address the AP puts on the link, the CP physical address out:
 *   0x8_xxxxxxxx  offset < 2 GiB, CP PA = offset                       [O E6700037 loader DMA, E9552 Icdt dst;
 *                                                                        table 0xCD0980 {0x8_0 -> 0, 0x80000000}]
 *   0x5_xxxxxxxx  offset < 0x7E000000, CP PA = 0x80000000 + offset      [O table 0xCD0960 {0x5_0 -> 0x80000000,
 *                                                                        0x7E000000}; its hardware role is I]
 *   0xB_xxxxxxxx  CP PA = low 32 bits                                   [I plan Q.2 alias; loader writes O]
 *   0x0_/0x4_xxxxxxxx  CP PA = low 32 bits, GPL slot class only         [I convention: the kernel's bank-B pulls
 *                                                                        carry plain CP addresses (hi 0, am-b2),
 *                                                                        its ack words 0x4_03F8xxxx (hi 4, am-b3)]
 * Anything else refuses.  The 0x8_ and 0x5_ forms are the CP physical map of pcie-mem-cp-map (cp_map); 0xB_ stays
 * with it off.  The DW eDMA and the aperture keep today's forms (0x8_, 0xB_) and gain 0x5_.
 *
 * CP -> AP, the bus address the CP puts on the link, the AP physical address out: 0x8_xxxxxxxx (the ring peer words,
 * bus bit 35 = the AP's bit 34, E9240 2.1) and, for the CP DMAC only, 0x4_xxxxxxxx (the AP PA in the AP's request
 * descriptors, E9422) are AP PA 0x4_00000000 + low 32 bits [I].  The link carries the 0x8_ form.
 */
#ifndef A6700_BUSFORM_H
#define A6700_BUSFORM_H

#include <stdint.h>
#include <stdbool.h>

/* The user classes of the AP -> CP forms. */
enum {
    A6700_BUS_GPL,      /* GPL pcie-dma slot: the bank's peer side (bank A destination, bank B source) */
    A6700_BUS_DW,       /* DW eDMA data element destination */
    A6700_BUS_OB,       /* CPU load or store through the outbound iATU aperture */
    A6700_BUS_CLASSES
};

#define A6700_BUS_AP_BASE 0x400000000ULL    /* AP DRAM: bus 0x8_xxxxxxxx = AP PA 0x4_xxxxxxxx */

static inline bool a6700_busform_to_cp(unsigned cls, bool cp_map, uint64_t bus, uint64_t len, uint32_t *cp_pa)
{
    uint64_t hi = bus >> 32, off = bus & 0xFFFFFFFFULL;

    switch (hi) {
    case 0x8:
        if (!cp_map || off + len > 0x80000000ULL) {
            return false;
        }
        *cp_pa = (uint32_t)off;
        return true;
    case 0x5:
        if (!cp_map || off + len > 0x7E000000ULL) {
            return false;
        }
        *cp_pa = 0x80000000U + (uint32_t)off;
        return true;
    case 0xB:
        break;
    case 0x0:
    case 0x4:
        if (cls != A6700_BUS_GPL) {
            return false;
        }
        break;
    default:
        return false;
    }
    if (off + len > 0x100000000ULL) {
        return false;
    }
    *cp_pa = (uint32_t)off;
    return true;
}

static inline bool a6700_busform_to_ap(bool dmac, uint64_t bus, uint64_t len, uint64_t *ap_pa)
{
    uint64_t hi = bus >> 32, low = bus & 0xFFFFFFFFULL;

    if ((hi != 0x8 && !(dmac && hi == 0x4)) || low + len > 0x100000000ULL) {
        return false;
    }
    *ap_pa = A6700_BUS_AP_BASE + low;
    return true;
}

#endif
