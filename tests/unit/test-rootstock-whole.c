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
#include "../../accel/rootstock/whole.c"

static uint32_t torn_design;

static void store_here(const Kind *kind, uint8_t *to, int size, uint8_t byte)
{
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
    bool all_kinds;

    g_assert_cmpint(sched_getaffinity(0, sizeof(before), &before), ==, 0);
    n = kinds_of_cores(kinds, &all_kinds);
    g_assert_cmpint(sched_getaffinity(0, sizeof(all), &all), ==, 0);
    g_assert_true(CPU_EQUAL(&all, &before));
    for (int i = 0; i < n; i++) {
        g_test_message("%d CPUs of design 0x%x", CPU_COUNT(&kinds[i].cpus),
                       kinds[i].design);
        cpus += CPU_COUNT(&kinds[i].cpus);
    }
    g_test_message(all_kinds ? "all kinds" : "some cores are out of reach");
    g_assert_cmpint(cpus, ==, CPU_COUNT(&all));
}

static void test_no_other_is_torn(void)
{
    bool all_kinds;

    if (!__builtin_cpu_supports("avx2")) {
        g_test_skip("this CPU has no AVX2");
        return;
    }
    g_assert_cmpint(whole_check(&all_kinds), !=, WHOLE_TORN);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-whole/seen", test_a_torn_value_is_seen);
    g_test_add_func("/rootstock-whole/kinds", test_the_kinds_of_cores);
    g_test_add_func("/rootstock-whole/torn-kind",
                    test_a_kind_that_tears_is_found);
    g_test_add_func("/rootstock-whole/check", test_no_other_is_torn);
    return g_test_run();
}
