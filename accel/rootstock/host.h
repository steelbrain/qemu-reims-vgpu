/*
 * Whether this PC can run Rootstock
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ROOTSTOCK_HOST_H
#define ROOTSTOCK_HOST_H

/* What CPUID says of a function, with 0 in ECX, to the monitor's CPU */
typedef struct Leaf {
    uint32_t eax, ebx, ecx, edx;
} Leaf;
typedef Leaf LeafFn(uint32_t function);

/* EBX of function 0 on AMD's CPUs */
#define MAKER_AMD       0x68747541

/*
 * What the monitor asks for as it starts, and ends without: the first that
 * @leaf doesn't have, or NULL. The same list is in crates/monitor/src/start.rs,
 * with the TSC deadline timer, which KVM tells of by a call of its own.
 */
const char *cpu_lacks(LeafFn *leaf);

/* The same, with a sentence on the PC's CPU */
bool check_cpu(LeafFn *leaf, Error **errp);

/*
 * For `check=`: a sentence, and 0 it can, 1 it can't, 2 nobody knows. The check
 * is `abi`, of the monitor's file alone, `on`, or the macOS that is to run.
 * @err is what was missing already, and @place the CPU for whole_check_once().
 */
G_NORETURN void tell_check(const char *check, LeafFn *leaf, const char *place,
                           Error *err);

#endif
