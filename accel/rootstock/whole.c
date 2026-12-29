/*
 * Whether this host's CPU reads and writes 8 bytes at once where Rootstock
 * counts on it.
 *
 * An ARM CPU does so for 8 bytes anywhere inside 16 aligned ones, and for each
 * half of a pair of registers at any multiple of 8. The monitor turns these
 * into plain x86 accesses of 8, 16 and 32 bytes, which goes beyond what the
 * makers promise for every CPU. So one thread stores bytes that are all alike,
 * other ones each time, and another looks for 8 of them that are not.
 *
 * A CPU may have cores of two kinds or three, which are different designs. What
 * one kind does says nothing of another, so each stores for each.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bitops.h"
#include "qemu/thread.h"
#include <cpuid.h>
#include <sched.h>
#include "whole.h"

#define PAGE 4096

/* Cores of one design, and the CPUs that this process may use of them */
typedef struct Kind {
    uint32_t design;            /* as CPUID says it, 0 where all are alike */
    cpu_set_t cpus;
} Kind;

enum { KINDS = 4 };

/*
 * Answers how many kinds there are, at least one. @all_kinds becomes false
 * where some core is out of reach that may be of another.
 */
static int kinds_of_cores(Kind *kinds, bool *all_kinds)
{
    uint32_t a, b, c, d = 0;
    cpu_set_t all;
    int n = 0;

    memset(kinds, 0, KINDS * sizeof(*kinds));
    *all_kinds = true;
    if (sched_getaffinity(0, sizeof(all), &all) != 0) {
        return 1;               /* No CPU in it: it stays where it is. */
    }
    __get_cpuid_count(7, 0, &a, &b, &c, &d);
    if (!(d & 1 << 15) || __get_cpuid_max(0, NULL) < 0x1a) {
        kinds[0].cpus = all;
        return 1;
    }
    if (CPU_COUNT(&all) < sysconf(_SC_NPROCESSORS_ONLN)) {
        *all_kinds = false;
    }
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        cpu_set_t one;
        int i = 0;

        CPU_ZERO(&one);
        CPU_SET(cpu, &one);
        if (!CPU_ISSET(cpu, &all)) {
            continue;
        }
        if (sched_setaffinity(0, sizeof(one), &one) != 0) {
            *all_kinds = false;
            continue;
        }
        __cpuid_count(0x1a, 0, a, b, c, d);
        while (i < n && kinds[i].design != a) {
            i++;
        }
        if (i == n && n < KINDS) {
            kinds[n++].design = a;
        }
        if (i < n) {
            CPU_SET(cpu, &kinds[i].cpus);
        }
    }
    sched_setaffinity(0, sizeof(all), &all);
    return MAX(n, 1);
}

static void run_on(const Kind *kind)
{
    if (CPU_COUNT(&kind->cpus)) {
        sched_setaffinity(0, sizeof(kind->cpus), &kind->cpus);
    }
}

typedef struct Look {
    const Kind *kind;           /* of the core that stores */
    uint8_t *at;
    int stored;                 /* bytes at once: 8, 16 or 32 */
    bool ready, stop;
} Look;

static void store(uint8_t *to, int size, uint8_t byte)
{
    uint64_t all[4];

    memset(all, byte, sizeof(all));
    if (size == 8) {
        asm volatile("movq %1, %0" : "=m"(*(uint8_t (*)[8])to) : "r"(all[0]));
    } else if (size == 16) {
        asm volatile("vmovdqu %1, %%xmm0; vmovdqu %%xmm0, %0"
                     : "=m"(*(uint8_t (*)[16])to)
                     : "m"(*(uint8_t (*)[16])all) : "xmm0");
    } else {
        asm volatile("vmovdqu %1, %%ymm0; vmovdqu %%ymm0, %0"
                     : "=m"(*(uint8_t (*)[32])to) : "m"(all) : "xmm0");
    }
}

/* True: one of the values of 8 bytes was made of two stores. */
static bool load_is_torn(const uint8_t *from, int size)
{
    uint64_t seen[4];

    if (size == 8) {
        asm volatile("movq %1, %0" : "=r"(seen[0])
                     : "m"(*(const uint8_t (*)[8])from));
    } else if (size == 16) {
        asm volatile("vmovdqu %1, %%xmm0; vmovdqu %%xmm0, %0"
                     : "=m"(*(uint8_t (*)[16])seen)
                     : "m"(*(const uint8_t (*)[16])from) : "xmm0");
    } else {
        asm volatile("vmovdqu %1, %%ymm0; vmovdqu %%ymm0, %0"
                     : "=m"(seen) : "m"(*(const uint8_t (*)[32])from) : "xmm0");
    }
    for (int i = 0; i < size / 8; i++) {
        if (seen[i] != rol64(seen[i], 8)) {
            return true;
        }
    }
    return false;
}

/* The unit test has a CPU here that tears. */
#ifndef STORE
#define STORE(kind, to, size, byte) store(to, size, byte)
#endif

static void *store_thread(void *opaque)
{
    Look *look = opaque;

    run_on(look->kind);
    qatomic_set(&look->ready, true);
    for (uint8_t byte = 0; !qatomic_read(&look->stop); ) {
        for (int i = 0; i < 1024; i++) {
            STORE(look->kind, look->at, look->stored, ++byte);
        }
    }
    return NULL;
}

/* Looks for @ms, and @kind stores. True: a value was torn. */
static bool torn(const Kind *kind, uint8_t *at, int stored, int loaded, int ms)
{
    Look look = { .kind = kind, .at = at, .stored = stored };
    QemuThread thread;
    bool found = false;
    int64_t end;

    memset(at, 0, 32);
    qemu_thread_create(&thread, "whole", store_thread, &look,
                       QEMU_THREAD_JOINABLE);
    while (!qatomic_read(&look.ready)) {
        g_usleep(10);
    }
    end = g_get_monotonic_time() + ms * 1000;
    while (!found && g_get_monotonic_time() < end) {
        for (int i = 0; i < 4096; i++) {
            found |= load_is_torn(at, loaded);
        }
    }
    qatomic_set(&look.stop, true);
    qemu_thread_join(&thread);
    return found;
}

/* This thread looks at what @kind stores, for @each ms at each place. */
static Whole check_kind(const Kind *kind, uint8_t *page, int each)
{
    enum { CONTROL = 500 };                             /* ms */
    /* Inside a cache line, over its end and over the end of a page */
    static const int places[] = { 8, 24, 40, 48, 56, PAGE - 16, PAGE - 8 };
    static const int sizes[] = { 16, 32 };

    for (int at = 1; at < 8; at++) {
        if (torn(kind, page + at, 8, 8, each)) {
            return WHOLE_TORN;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(places); i++) {
        for (int s = 0; s < 2; s++) {
            for (int l = 0; l < 2; l++) {
                if (torn(kind, page + places[i], sizes[s], sizes[l], each)) {
                    return WHOLE_TORN;
                }
            }
        }
    }
    /* 8 bytes over the end of a line are not whole: that has to be seen. */
    return torn(kind, page + 60, 8, 8, CONTROL) ? WHOLE : WHOLE_UNKNOWN;
}

static Whole check_kinds(const Kind *kinds, int n)
{
    g_autofree uint8_t *memory = g_malloc0(4 * PAGE);
    uint8_t *page = QEMU_ALIGN_PTR_UP(memory, PAGE);
    Whole whole = WHOLE;

    for (int i = 0; i < n * n && whole != WHOLE_TORN; i++) {
        Whole found;

        run_on(&kinds[i / n]);
        found = check_kind(&kinds[i % n], page, n == 1 ? 20 : 10);
        whole = found == WHOLE ? whole : found;
    }
    return whole;
}

Whole whole_check(bool *all_kinds)
{
    Kind kinds[KINDS], all = { };
    int n = kinds_of_cores(kinds, all_kinds);
    Whole whole;

    if (sched_getaffinity(0, sizeof(all.cpus), &all.cpus) != 0) {
        CPU_ZERO(&all.cpus);
    }
    whole = check_kinds(kinds, n);
    run_on(&all);
    return whole;
}
