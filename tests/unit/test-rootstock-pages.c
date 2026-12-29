/*
 * Which 2 MiB Rootstock takes in a large page next
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "../../accel/rootstock/next-block.h"

/* A block for each letter: Empty, Begun, Taken, Used, Refused */
static int next(const char *blocks)
{
    static const char letters[] = "EBTUR";
    uint8_t state[32];
    int n = strlen(blocks);

    g_assert(n <= ARRAY_SIZE(state));
    for (int i = 0; i < n; i++) {
        state[i] = strchr(letters, blocks[i]) - letters;
    }
    return next_block(state, n, 3);
}

static void test_the_next_ones_both_ways(void)
{
    g_assert_cmpint(next("EEEEUEEEE"), ==, 3);
    g_assert_cmpint(next("EEETUEEEE"), ==, 2);
    g_assert_cmpint(next("ETTTUEEEE"), ==, 5);
    g_assert_cmpint(next("UEE"), ==, 1);
    g_assert_cmpint(next("EEU"), ==, 1);
}

static void test_no_more_than_so_many(void)
{
    g_assert_cmpint(next("ETTTUTTTE"), ==, -1);
    g_assert_cmpint(next("ETTTUUTTE"), ==, 8);
}

static void test_only_beside_a_used_one(void)
{
    g_assert_cmpint(next("EEEEEE"), ==, -1);
    g_assert_cmpint(next("EBETEE"), ==, -1);
    g_assert_cmpint(next(""), ==, -1);
}

/* Memory that somebody else writes into, or that the host has none for */
static void test_not_past_a_foreign_one(void)
{
    g_assert_cmpint(next("EEBUBEE"), ==, -1);
    g_assert_cmpint(next("EERUTRE"), ==, -1);
    g_assert_cmpint(next("EEEBUREE"), ==, -1);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-pages/next", test_the_next_ones_both_ways);
    g_test_add_func("/rootstock-pages/most", test_no_more_than_so_many);
    g_test_add_func("/rootstock-pages/beside", test_only_beside_a_used_one);
    g_test_add_func("/rootstock-pages/foreign", test_not_past_a_foreign_one);
    return g_test_run();
}
