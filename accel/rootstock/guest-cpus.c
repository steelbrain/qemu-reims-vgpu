/*
 * What the guest reads of its CPUs that the board has said
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
/* Windows has it as an empty word, and the monitor as a register. */
#undef far

#include "qemu/error-report.h"
#include "cpu.h"
#include "hw/intc/arm_gicv3_common.h"
#include "guest-cpus.h"

uint32_t guest_cpu_numbers(const MonitorImageHeader *image,
                           const char *monitor)
{
    bool by_16 = true, in_a_row = true;
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        uint64_t number = arm_cpu_mp_affinity(ARM_CPU(cpu));

        by_16 &= number == arm_build_mp_affinity(cpu->cpu_index,
                                                 GICV3_TARGETLIST_BITS);
        in_a_row &= number == cpu->cpu_index;
    }
    if (by_16) {
        return MONITOR_CPUS_BY_16;
    }
    if (!in_a_row) {
        error_report("rootstock: the monitor can't number the CPUs as this "
                     "machine does");
        exit(1);
    }
    if (!(image->own_cpus & MONITOR_NUMBERS_CPUS)) {
        error_report("rootstock: the monitor '%s' is too old for more than 16 "
                     "vCPUs on this machine: take a newer one, or fewer vCPUs",
                     monitor ?: "rootstock.bin");
        exit(1);
    }
    return MONITOR_CPUS_IN_A_ROW;
}

uint32_t guest_cpu_midr(const MonitorImageHeader *image, const char *monitor)
{
    static bool told;
    uint32_t midr = GET_IDREG(&ARM_CPU(first_cpu)->isar, MIDR);

    if (midr && !(image->own_cpus & MONITOR_NAMES_CPU) && !told) {
        told = true;
        info_report("rootstock: the monitor '%s' gives the guest a CPU number "
                    "of its own (MIDR_EL1), not this machine's",
                    monitor ?: "rootstock.bin");
    }
    return midr;
}
