/*
 * Rootstock's look at whether the CPU reads and writes 8 bytes at once
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

/* Stores two halves on one kind of core alone. */
struct Kind;
static void store_here(const struct Kind *kind, uint8_t *to, int size,
                       uint8_t byte);
#define STORE store_here
static const char *cpu_directory = "/sys/devices/system/cpu";
#define CPU_DIRECTORY cpu_directory
static int test_version = 1;
#define TEST_VERSION test_version
#include "../../accel/rootstock/whole.c"

static uint32_t torn_design;
static uint64_t stores;

static void store_here(const Kind *kind, uint8_t *to, int size, uint8_t byte)
{
    qatomic_set(&stores, stores + 1);
    if (torn_design && kind->design == torn_design) {
        uint32_t half = byte * 0x01010101u;

        for (int at = 0; at < size; at += 4) {
            asm volatile("movl %1, %0" : "=m"(*(uint8_t (*)[4])(to + at))
                         : "r"(half));
        }
    } else {
        store(to, size, byte);
    }
}

static void test_a_kind_that_tears_is_found(void)
{
    Kind kinds[2] = { { .design = 1 }, { .design = 2 } };

    if (!__builtin_cpu_supports("avx2")) {
        g_test_skip("this CPU has no AVX2");
        return;
    }
    for (torn_design = 1; torn_design <= 2; torn_design++) {
        g_assert_cmpint(check_kinds(kinds, 2), ==, WHOLE_TORN);
    }
    torn_design = 3;
    g_assert_cmpint(check_kinds(kinds, 2), !=, WHOLE_TORN);
    torn_design = 0;
}

/* A made-up host, on which @cpu's L3 cache is that of the CPUs in @list */
static void has_l3(int cpu, const char *list)
{
    g_autofree char *dir = g_strdup_printf("%s/cpu%d/cache/index3",
                                           cpu_directory, cpu);
    g_autofree char *name = g_strdup_printf("%s/shared_cpu_list", dir);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(name, list, -1, NULL));
}

/* Each CPU has a cache of its own: the one store tears, the others don't. */
static void test_a_store_from_another_l3(void)
{
    const char *real = cpu_directory;
    g_autofree char *made_up = g_dir_make_tmp("rootstock-whole-XXXXXX", NULL);
    g_autofree char *remove = g_strdup_printf("rm -r '%s'", made_up);
    bool all_cores = true;
    cpu_set_t mine, now;
    Kind two[2];
    int first = 0;

    g_assert_cmpint(sched_getaffinity(0, sizeof(mine), &mine), ==, 0);
    while (!CPU_ISSET(first, &mine)) {
        first++;
    }
    cpu_directory = made_up;
    /* None that Linux names */
    g_assert_false(two_l3(two, &all_cores));
    g_assert_true(all_cores);
    /* One for all */
    has_l3(first, "0-1023\n");
    g_assert_false(two_l3(two, &all_cores));
    g_assert_true(all_cores);
    if (CPU_COUNT(&mine) > 1) {
        g_autofree char *alone = g_strdup_printf("%d,%d-%d\n", first,
                                                 CPU_SETSIZE - 2,
                                                 CPU_SETSIZE - 1);
        has_l3(first, alone);
        g_assert_true(two_l3(two, &all_cores));
        g_assert_true(all_cores);
        g_assert_cmpint(CPU_COUNT(&two[0].cpus), ==, 1);
        g_assert_true(CPU_ISSET(first, &two[0].cpus));
        g_assert_cmpint(CPU_COUNT(&two[1].cpus), ==, CPU_COUNT(&mine) - 1);
        g_assert_false(CPU_ISSET(first, &two[1].cpus));

        if (__builtin_cpu_supports("avx2")) {
            two[0].design = torn_design = 1;
            g_assert_cmpint(check_l3(two), ==, WHOLE_TORN);
            torn_design = 0;
            g_assert_cmpint(check_l3(two), !=, WHOLE_TORN);
            /* This thread looked from the others. */
            g_assert_cmpint(sched_getaffinity(0, sizeof(now), &now), ==, 0);
            g_assert_true(CPU_EQUAL(&now, &two[1].cpus));
        }

        /* This process may use the one alone. */
        g_assert_cmpint(sched_setaffinity(0, sizeof(mine), &two[0].cpus), ==,
                        0);
        g_assert_false(two_l3(two, &all_cores));
        g_assert_cmpint(all_cores, ==, sysconf(_SC_NPROCESSORS_ONLN) <= 3);
        g_assert_cmpint(sched_setaffinity(0, sizeof(mine), &mine), ==, 0);
    }
    cpu_directory = real;
    g_assert_cmpint(system(remove), ==, 0);
}

/* An access that nobody promises to be whole: the look has to see it. */
static void test_a_torn_value_is_seen(void)
{
    g_autofree uint8_t *memory = g_malloc0(3 * PAGE);
    uint8_t *page = QEMU_ALIGN_PTR_UP(memory, PAGE);
    const Kind any = { };

    if (!__builtin_cpu_supports("avx2")) {
        g_test_skip("this CPU has no AVX2");
        return;
    }
    for (int i = 0; i < 20; i++) {
        if (torn(&any, page + 60, 8, 8, 200)) {
            return;
        }
    }
    g_test_skip("the two threads never ran side by side");
}

/* Each CPU that this process may use is of one kind. */
static void test_the_kinds_of_cores(void)
{
    Kind kinds[KINDS];
    cpu_set_t all, before;
    int n, cpus = 0;
    bool all_cores;

    g_assert_cmpint(sched_getaffinity(0, sizeof(before), &before), ==, 0);
    n = kinds_of_cores(kinds, &all_cores);
    g_assert_cmpint(sched_getaffinity(0, sizeof(all), &all), ==, 0);
    g_assert_true(CPU_EQUAL(&all, &before));
    for (int i = 0; i < n; i++) {
        g_test_message("%d CPUs of design 0x%x", CPU_COUNT(&kinds[i].cpus),
                       kinds[i].design);
        cpus += CPU_COUNT(&kinds[i].cpus);
    }
    g_test_message(all_cores ? "all kinds" : "some cores are out of reach");
    g_assert_cmpint(cpus, ==, CPU_COUNT(&all));
}

static void test_no_other_is_torn(void)
{
    bool all_cores;

    if (!__builtin_cpu_supports("avx2")) {
        g_test_skip("this CPU has no AVX2");
        return;
    }
    g_assert_cmpint(whole_check(&all_cores), !=, WHOLE_TORN);
}

/* What has passed is tested again by a newer test alone. No other is kept. */
static void test_a_cpu_is_tested_once(void)
{
    g_autofree char *dir = g_dir_make_tmp("rootstock-whole-XXXXXX", NULL);
    g_autofree char *remove = g_strdup_printf("rm -r '%s'", dir);
    g_autofree char *cpu = g_build_filename(dir, "cpus", "this", NULL);
    g_autofree char *passed = g_strconcat(cpu, "-test1", NULL);
    bool all_cores;
    uint64_t was;
    Whole whole;

    if (!__builtin_cpu_supports("avx2")) {
        g_test_skip("this CPU has no AVX2");
        return;
    }
    whole = whole_check_once(cpu, &all_cores);
    g_assert_cmpint(g_file_test(passed, G_FILE_TEST_EXISTS), ==,
                    whole == WHOLE && all_cores);
    was = stores;
    g_assert_cmpuint(was, >, 0);
    if (whole == WHOLE && all_cores) {
        all_cores = false;
        g_assert_cmpint(whole_check_once(cpu, &all_cores), ==, WHOLE);
        g_assert_true(all_cores);
        g_assert_cmpuint(stores, ==, was);
        test_version = 2;
        g_assert_cmpint(whole_check_once(cpu, &all_cores), !=, WHOLE_TORN);
        g_assert_cmpuint(stores, >, was);
        test_version = 1;
    }
    g_assert_cmpint(system(remove), ==, 0);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-whole/seen", test_a_torn_value_is_seen);
    g_test_add_func("/rootstock-whole/kinds", test_the_kinds_of_cores);
    g_test_add_func("/rootstock-whole/torn-kind",
                    test_a_kind_that_tears_is_found);
    g_test_add_func("/rootstock-whole/another-l3",
                    test_a_store_from_another_l3);
    g_test_add_func("/rootstock-whole/check", test_no_other_is_torn);
    g_test_add_func("/rootstock-whole/once", test_a_cpu_is_tested_once);
    return g_test_run();
}
