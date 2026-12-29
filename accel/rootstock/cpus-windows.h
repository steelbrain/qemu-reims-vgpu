/*
 * The few calls about CPUs that whole.c makes, for Windows, by Linux's names
 *
 * A set is of the first 64 CPUs: on a larger host all_cores becomes false. Only
 * the test of a CPU says where its threads run.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_ROOTSTOCK_CPUS_WINDOWS_H
#define ACCEL_ROOTSTOCK_CPUS_WINDOWS_H

#include "qemu/bitops.h"

typedef uint64_t cpu_set_t;

#define CPU_SETSIZE 64
#define CPU_ZERO(set) (*(set) = 0)
#define CPU_SET(cpu, set) (*(set) |= BIT_ULL(cpu))
#define CPU_ISSET(cpu, set) ((*(set) >> (cpu) & 1) != 0)
#define CPU_COUNT(set) ctpop64(*(set))
#define CPU_AND(to, a, b) (*(to) = *(a) & *(b))
#define CPU_XOR(to, a, b) (*(to) = *(a) ^ *(b))

/* What the process may use: no thread here has less before the test. */
static inline int sched_getaffinity(int thread, size_t size, cpu_set_t *set)
{
    DWORD_PTR mine, all;

    if (!GetProcessAffinityMask(GetCurrentProcess(), &mine, &all)) {
        return -1;
    }
    *set = mine;
    return mine ? 0 : -1;       /* 0: it has CPUs of several groups */
}

static inline int sched_setaffinity(int thread, size_t size,
                                    const cpu_set_t *set)
{
    return SetThreadAffinityMask(GetCurrentThread(), *set) ? 0 : -1;
}

static inline int cpus_online(void)
{
    return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
}

/* The CPUs that share @cpu's L3 cache. False: Windows names none. */
static inline bool same_l3(int cpu, cpu_set_t *cpus)
{
    g_autofree uint8_t *all = NULL;
    DWORD size = 0;

    GetLogicalProcessorInformationEx(RelationCache, NULL, &size);
    all = g_malloc(size);
    if (!GetLogicalProcessorInformationEx(RelationCache, (void *)all, &size)) {
        return false;
    }
    for (DWORD at = 0; at < size; ) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *is = (void *)(all + at);

        if (is->Cache.Level == 3 && is->Cache.GroupMask.Group == 0 &&
            is->Cache.GroupMask.Mask >> cpu & 1) {
            *cpus = is->Cache.GroupMask.Mask;
            return true;
        }
        at += is->Size;
    }
    return false;
}

#endif
