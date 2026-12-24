/*
 * QEMU Hypervisor.framework (HVF) support
 *
 * Copyright Google Inc., 2017
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

/* header to be included in non-HVF-specific code */

#ifndef HVF_H
#define HVF_H

#include "qemu/accel.h"

#ifdef COMPILING_PER_TARGET
# ifdef CONFIG_HVF
#  define CONFIG_HVF_IS_POSSIBLE
# endif /* !CONFIG_HVF */
#else
# define CONFIG_HVF_IS_POSSIBLE
#endif /* COMPILING_PER_TARGET */

#ifdef CONFIG_HVF_IS_POSSIBLE
extern bool hvf_allowed;
#define hvf_enabled() (hvf_allowed)
extern bool hvf_kernel_irqchip;
#define hvf_irqchip_in_kernel()  (hvf_kernel_irqchip)
extern bool hvf_nested_virt;
#define hvf_nested_virt_enabled()  (hvf_nested_virt)
#else /* !CONFIG_HVF_IS_POSSIBLE */
#define hvf_enabled() 0
#define hvf_irqchip_in_kernel() 0
#define hvf_nested_virt_enabled() 0
#endif /* !CONFIG_HVF_IS_POSSIBLE */

void hvf_nested_virt_enable(bool nested_virt);

/*
 * hvf_ram_alloc: private, zeroed memory for a RAMBlock of an HVF guest.
 * @size: in bytes, a multiple of the host's page size.
 *
 * macOS charges a page of ordinary anonymous memory to the process once for
 * QEMU's mapping of it and once more for the guest's, so a guest's RAM counts
 * twice in the process's physical footprint, the figure that Activity Monitor
 * shows. The hypervisor's own allocations count once. They are there from
 * macOS 12.1 on an Apple silicon Mac and from 12.0 on an Intel one.
 *
 * Returns memory aligned to the host's page size, for hvf_ram_free, or NULL
 * where the hypervisor has none to give.
 */
void *hvf_ram_alloc(size_t size);
void hvf_ram_free(void *ptr, size_t size);

/*
 * The interrupt ID of the SPI of the hypervisor's GIC that the MSI of
 * @address and @data pulses, for hvf_pulse_spi, or 0 where the GIC is not the
 * hypervisor's (hvf_irqchip_in_kernel()) or the message is no GICv2m frame's.
 * Called with the BQL held.
 */
uint32_t hvf_msi_spi(uint64_t address, uint32_t data);
/*
 * Pulses the SPI hvf_msi_spi answered as the MSI's write does, on any thread,
 * with the BQL held or not. False, with nothing delivered, where the
 * hypervisor refused it.
 */
bool hvf_pulse_spi(uint32_t intid);

#define TYPE_HVF_ACCEL ACCEL_CLASS_NAME("hvf")

typedef struct HVFState HVFState;
DECLARE_INSTANCE_CHECKER(HVFState, HVF_STATE,
                         TYPE_HVF_ACCEL)

#endif
