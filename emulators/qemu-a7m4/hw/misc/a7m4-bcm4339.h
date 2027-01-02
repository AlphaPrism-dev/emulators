/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Broadcom BCM4339 SDIO Wi-Fi + SDHCI v3.0/v4 host (CXD90057 mmc2 @ 0xF10D8000,
 * SPI 178) and Bluetooth H4 HCI chardev, ported from AlphaPrism cxd90045_bcm4339.
 */
#ifndef HW_MISC_A7M4_BCM4339_H
#define HW_MISC_A7M4_BCM4339_H

#include "exec/hwaddr.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "system/memory.h"

DeviceState *a7m4_bcm4339_sdio_create(MemoryRegion *sysmem, MemoryRegion *dma,
                                      hwaddr base, qemu_irq irq,
                                      DeviceState *gpio);
Chardev *a7m4_bcm4339_bt_chardev_new(const char *id);

#endif /* HW_MISC_A7M4_BCM4339_H */
