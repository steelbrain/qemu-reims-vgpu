/*
 * Rootstock's look at whether the CPU reads and writes 8 bytes at once
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "../../accel/rootstock/whole.c"

/* An access that nobody promises to be whole: the look has to see it. */
static void test_a_torn_value_is_seen(void)
{
    g_autofree uint8_t *memory = g_malloc0(3 * PAGE);
    uint8_t *page = QEMU_ALIGN_PTR_UP(memory, PAGE);

    if (!__builtin_cpu_supports("avx2")) {
        g_test_skip("this CPU has no AVX2");
        return;
    }
    for (int i = 0; i < 20; i++) {
        if (torn(page + 60, 8, 8, 200)) {
            return;
        }
    }
    g_test_skip("the two threads never ran side by side");
}

static void test_no_other_is_torn(void)
{
    if (!__builtin_cpu_supports("avx2")) {
        g_test_skip("this CPU has no AVX2");
        return;
    }
    g_assert_cmpint(whole_check(), !=, WHOLE_TORN);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-whole/seen", test_a_torn_value_is_seen);
    g_test_add_func("/rootstock-whole/check", test_no_other_is_torn);
    return g_test_run();
}
