/*
 * Rootstock stubs for QEMU
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/rootstock.h"

bool rootstock_allowed;

unsigned int rootstock_pa_bits(void)
{
    g_assert_not_reached();
}

void rootstock_set_gic(DeviceState *gic, unsigned int spis)
{
    g_assert_not_reached();
}

void rootstock_set_spi(uint32_t intid, bool level)
{
    g_assert_not_reached();
}

void rootstock_pulse_spi(uint32_t intid)
{
    g_assert_not_reached();
}

void rootstock_set_engine(uint64_t at, uint32_t intid)
{
    g_assert_not_reached();
}

void rootstock_add_engine_key(unsigned int name, const uint8_t *key,
                              size_t len)
{
    g_assert_not_reached();
}

uint32_t rootstock_msi_spi(uint64_t address, uint32_t data)
{
    g_assert_not_reached();
}

bool rootstock_map_ahead(void *host, uint64_t arm, uint64_t size)
{
    g_assert_not_reached();
}

void rootstock_unmap_ahead(uint64_t arm, uint64_t size)
{
    g_assert_not_reached();
}

bool rootstock_unmap_before_del(uint64_t arm, uint64_t size)
{
    g_assert_not_reached();
}
