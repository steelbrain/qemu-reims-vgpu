/*
 * Rootstock: arm64 guests on x86-64 hosts, translated inside a KVM virtual
 * machine by a monitor that is the machine's only program. QEMU keeps the
 * machine and its devices.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* header to be included in non-Rootstock-specific code */

#ifndef SYSTEM_ROOTSTOCK_H
#define SYSTEM_ROOTSTOCK_H

#include "qemu/accel.h"

#ifdef COMPILING_PER_TARGET
# ifdef CONFIG_ROOTSTOCK
#  define CONFIG_ROOTSTOCK_IS_POSSIBLE
# endif
#else
# define CONFIG_ROOTSTOCK_IS_POSSIBLE
#endif

#ifdef CONFIG_ROOTSTOCK_IS_POSSIBLE
extern bool rootstock_allowed;
#define rootstock_enabled() (rootstock_allowed)
#else
#define rootstock_enabled() 0
#endif

/*
 * The width of the ARM physical addresses the accelerator can give a guest.
 * RAM and everything else the guest reaches ends below 1 << this.
 */
unsigned int rootstock_pa_bits(void);

/*
 * The device that stands for the monitor's GICv3, which has so many SPIs. The
 * monitor is told where the machine has mapped it.
 */
void rootstock_set_gic(DeviceState *gic, unsigned int spis);

/*
 * An SPI goes by its INTID in all of these, as in system/hvf.h: 32 is the
 * first, and 0 is none.
 */

/*
 * The level of an SPI's line for the monitor's GIC. A rise reaches the guest
 * even where the fall follows before the monitor has looked. On any thread.
 */
void rootstock_set_spi(uint32_t intid, bool level);

/*
 * An edge of an SPI, as an MSI's write makes it, on any thread. It is one
 * atomic change, and leaves the line's level alone. So whatever others do with
 * the same SPI meanwhile, the guest takes an interrupt that begins after this
 * call has.
 */
void rootstock_pulse_spi(uint32_t intid);

/*
 * The machine's AES engine is at @at in ARM's physical memory and raises the
 * SPI @intid: the monitor may do its work itself. Its keys that a guest only
 * names follow, each once.
 */
void rootstock_set_engine(uint64_t at, uint32_t intid);
void rootstock_add_engine_key(unsigned int name, const uint8_t *key,
                              size_t len);

/*
 * Gives the guest [@arm, @arm + @size) over @host on any thread, without the
 * BQL, ahead of the add of the RAM region that holds exactly that memory
 * there, which then finds it done. The host's kernel waits for each vCPU in a
 * fault, for as long as its disk or a GPU's driver takes, and all vCPUs that
 * reach for a device would wait with it for the BQL. The range holds nothing
 * in the guest's address space until the add. False, with nothing done, where
 * the range is not above the first 4 GiB, or the kernel refuses it: the add
 * does it then.
 */
bool rootstock_map_ahead(void *host, uint64_t arm, uint64_t size);

/* Undoes a rootstock_map_ahead whose region was never added. */
void rootstock_unmap_ahead(uint64_t arm, uint64_t size);

/*
 * Takes exactly [@arm, @arm + @size) from the guest on any thread, without the
 * BQL, ahead of the removal of its RAM region, which then finds nothing to do.
 * Until then QEMU carries out what the guest does there. False, with nothing
 * done, where no such memory is known.
 */
bool rootstock_unmap_before_del(uint64_t arm, uint64_t size);

/* The SPI that a write of @data to @address by a PCI device pulses, or 0. */
uint32_t rootstock_msi_spi(uint64_t address, uint32_t data);

#define TYPE_ROOTSTOCK_ACCEL ACCEL_CLASS_NAME("rootstock")
#define TYPE_ROOTSTOCK_GICV3 "rootstock-arm-gicv3"

#endif
