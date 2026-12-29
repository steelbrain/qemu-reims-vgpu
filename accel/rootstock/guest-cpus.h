/*
 * What the guest reads of its CPUs that the board has said
 *
 * @monitor is the name of the file that @image is from, or NULL.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ROOTSTOCK_GUEST_CPUS_H
#define ROOTSTOCK_GUEST_CPUS_H

#include "monitor_abi.h"

/*
 * How the board numbers its CPUs in MPIDR_EL1, by which the guest starts them
 * and sends them interrupts. Up to 16 CPUs are the same in both ways.
 */
uint32_t guest_cpu_numbers(const MonitorImageHeader *image,
                           const char *monitor);

/*
 * What the guest reads in MIDR_EL1: what the board or the user gave the CPUs, or
 * 0, with which the monitor shows a number of its own.
 */
uint32_t guest_cpu_midr(const MonitorImageHeader *image, const char *monitor);

#endif
