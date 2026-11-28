/*
 * Sony CXD90045 Front-End Capture & Timing Cluster
 *
 * Copyright (c) 2026
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_CXD90045_FE_H
#define HW_MISC_CXD90045_FE_H

#include "hw/core/qdev.h"

#define TYPE_CXD90045_FE "cxd90045-fe"

void cxd90045_fe_kick_irq_banks(DeviceState *dev);

#endif /* HW_MISC_CXD90045_FE_H */
