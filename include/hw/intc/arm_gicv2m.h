/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GICv2m extension for MSI/MSI-x support with a GICv2-based system
 */

#ifndef HW_INTC_ARM_GICV2M_H
#define HW_INTC_ARM_GICV2M_H

#include "exec/hwaddr.h"

/*
 * The interrupt ID of the SPI that an MSI's write of @data to @address
 * pulses, or 0 where @address is no GICv2m frame's MSI register or @data
 * names no SPI of the frame's. Called with the BQL held.
 */
uint32_t gicv2m_msi_intid(hwaddr address, uint32_t data);

#endif
