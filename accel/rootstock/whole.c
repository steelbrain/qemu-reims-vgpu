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
 * one kind does says nothing of another, so each stores for each. Groups of
 * cores with an L3 cache of their own are a border too, whatever their kind.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bitops.h"
#include "qemu/thread.h"
#include "qemu/cpuid.h"
#include "whole.h"
#ifdef _WIN32
#include "cpus-windows.h"
#else
#include <sched.h>

static int cpus_online(void)
{
    return sysconf(_SC_NPROCESSORS_ONLN);
}
#endif

/*
 * Goes up with every change by which whole_check() may find what it didn't
 * before: a CPU that has passed an older one is tested again.
 */
#ifndef TEST_VERSION
#define TEST_VERSION 1
#endif

#define PAGE 4096

/* Cores of one design, and the CPUs that this process may use of them */
typedef struct Kind {
    uint32_t design;            /* as CPUID says it, 0 where all are alike */
    cpu_set_t cpus;
} Kind;

enum { KINDS = 4 };

/*
 * Answers how many kinds there are, at least one. @all_cores becomes false
 * where some core is out of reach that may be of another.
 */
static int kinds_of_cores(Kind *kinds, bool *all_cores)
{
    uint32_t a, b, c, d = 0;
    cpu_set_t all;
    int n = 0;

    memset(kinds, 0, KINDS * sizeof(*kinds));
    *all_cores = true;
    if (sched_getaffinity(0, sizeof(all), &all) != 0) {
        return 1;               /* No CPU in it: it stays where it is. */
    }
    __get_cpuid_count(7, 0, &a, &b, &c, &d);
    if (!(d & 1 << 15) || __get_cpuid_max(0, NULL) < 0x1a) {
        kinds[0].cpus = all;
        return 1;
    }
    if (CPU_COUNT(&all) < cpus_online()) {
        *all_cores = false;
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
            *all_cores = false;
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

#ifndef _WIN32
/* Where the unit test may have other caches than this CPU's */
#ifndef CPU_DIRECTORY
#define CPU_DIRECTORY "/sys/devices/system/cpu"
#endif

/* The CPUs that share @cpu's L3 cache. False: Linux names none. */
static bool same_l3(int cpu, cpu_set_t *cpus)
{
    g_autofree char *name = g_strdup_printf("%s/cpu%d/cache/index3/"
                                            "shared_cpu_list", CPU_DIRECTORY,
                                            cpu);
    g_autofree char *list = NULL;
    g_auto(GStrv) ranges = NULL;

    if (!g_file_get_contents(name, &list, NULL, NULL)) {
        return false;
    }
    CPU_ZERO(cpus);
    ranges = g_strsplit(g_strstrip(list), ",", -1);
    for (int i = 0; ranges[i]; i++) {
        int first, last, n = sscanf(ranges[i], "%d-%d", &first, &last);

        if (n < 1 || first < 0) {
            return false;
        }
        last = n == 1 ? first : last;
        for (int at = first; at <= last && at < CPU_SETSIZE; at++) {
            CPU_SET(at, cpus);
        }
    }
    return CPU_ISSET(cpu, cpus);
}
#endif

/*
 * One L3 cache's CPUs, and all others. False: this process may use only one's.
 * @all_cores becomes false then if the host has another.
 */
static bool two_l3(Kind *two, bool *all_cores)
{
    cpu_set_t mine, l3;
    int cpu = 0;

    memset(two, 0, 2 * sizeof(*two));
    if (sched_getaffinity(0, sizeof(mine), &mine) != 0) {
        return false;
    }
    /* Some small cores have none. */
    while (cpu < CPU_SETSIZE && !(CPU_ISSET(cpu, &mine) && same_l3(cpu, &l3))) {
        cpu++;
    }
    if (cpu == CPU_SETSIZE) {
        return false;
    }
    CPU_AND(&two[0].cpus, &mine, &l3);
    CPU_XOR(&two[1].cpus, &mine, &two[0].cpus);
    if (CPU_COUNT(&two[1].cpus)) {
        return true;
    }
    if (CPU_COUNT(&l3) < cpus_online()) {
        *all_cores = false;
    }
    return false;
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

/* The one stores, and this thread looks from the other. */
static Whole check_l3(const Kind *two)
{
    g_autofree uint8_t *memory = g_malloc0(4 * PAGE);

    run_on(&two[1]);
    return check_kind(&two[0], QEMU_ALIGN_PTR_UP(memory, PAGE), 10);
}

Whole whole_check(bool *all_cores)
{
    Kind kinds[KINDS], two[2], all = { };
    int n = kinds_of_cores(kinds, all_cores);
    Whole whole;

    if (sched_getaffinity(0, sizeof(all.cpus), &all.cpus) != 0) {
        CPU_ZERO(&all.cpus);
    }
    whole = check_kinds(kinds, n);
    if (whole != WHOLE_TORN && two_l3(two, all_cores)) {
        Whole found = check_l3(two);

        whole = found == WHOLE ? whole : found;
    }
    run_on(&all);
    return whole;
}

Whole whole_check_once(const char *cpu, bool *all_cores)
{
    g_autofree char *passed = g_strdup_printf("%s-test%d", cpu, TEST_VERSION);
    g_autofree char *dir = g_path_get_dirname(passed);
    Whole whole;

    *all_cores = true;
    if (g_file_test(passed, G_FILE_TEST_IS_REGULAR)) {
        return WHOLE;
    }
    whole = whole_check(all_cores);
    /* If it can't be made, the next one has to look again, and that is all. */
    if (whole == WHOLE && *all_cores &&
        g_mkdir_with_parents(dir, 0700) == 0) {
        g_file_set_contents(passed, "", 0, NULL);
    }
    return whole;
}
