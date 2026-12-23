/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ARM Generic Interrupt Controller using HVF platform support stub
 *
 * Copyright (c) 2026 Mohamed Mediouni
 *
 */
#include "qemu/osdep.h"
#include "hw/intc/arm_gicv3_common.h"
#include "migration/vmstate.h"
#include "qemu/typedefs.h"
#include "system/hvf.h"

static bool needed_never(void *opaque)
{
    return false;
}

const VMStateDescription vmstate_gicv3_hvf = {
    .name = "arm_gicv3/hvf_gic_state",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = needed_never,
    .version_id = 1,
    .minimum_version_id = 1,
};

uint32_t hvf_msi_spi(uint64_t address, uint32_t data)
{
    return 0;
}

bool hvf_pulse_spi(uint32_t intid)
{
    return false;
}
