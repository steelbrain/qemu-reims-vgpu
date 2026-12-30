/*
 * Which timer the monitor's vCPUs have
 *
 * The monitor has an interrupt come at a value of the time-stamp counter, by
 * the TSC deadline timer. KVM makes one for a vCPU on any CPU. The Windows
 * Hypervisor Platform gives a vCPU what the CPU has, and AMD's have none. There
 * the monitor has the APIC's timer count down, if it knows how and is told how
 * fast that counts.
 *
 * Apart from rootstock-windows.c, so that tests/unit/test-rootstock-timer.c
 * holds it on every host.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_ROOTSTOCK_WHICH_TIMER_H
#define ACCEL_ROOTSTOCK_WHICH_TIMER_H

#include "monitor_abi.h"

/*
 * What keeps the monitor from having a timer, the rest of a sentence, or NULL:
 * the vCPUs have a TSC deadline timer or not, their APICs' timers count
 * @apic_hz times a second, 0 if nobody said, and @own_cpus is the monitor's
 * image's.
 */
static inline const char *timer_lacks(bool has_deadline, uint64_t apic_hz,
                                      uint32_t own_cpus)
{
    if (has_deadline) {
        return NULL;
    }
    if (!(own_cpus & MONITOR_COUNTS)) {
        return "this monitor can't do without: take Rootstock 0.1.0-beta.6 or "
               "later";
    }
    return apic_hz ? NULL : "no rate of its other timer";
}

#endif
