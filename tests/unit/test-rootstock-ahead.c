/*
 * How much of Rootstock's translation file is read ahead
 * (accel/rootstock/ahead-room.h)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "accel/rootstock/ahead-room.h"

static void test_a_quarter_where_there_is_plenty(void)
{
    g_assert_cmpuint(ahead_room(24 * GiB, 32 * GiB, 8 * GiB, 0), ==, 6 * GiB);
    g_assert_cmpuint(ahead_room(14 * GiB, 32 * GiB, 8 * GiB, 0), ==,
                     3 * GiB + 512 * MiB);
}

static void test_what_stays_where_there_is_not(void)
{
    g_assert_cmpuint(ahead_room(12 * GiB, 16 * GiB, 8 * GiB, 0), ==, 2 * GiB);
    g_assert_cmpuint(ahead_room(11 * GiB, 16 * GiB, 8 * GiB, 0), ==, GiB);
    /* A few hundred MiB are read however little stays. */
    g_assert_cmpuint(ahead_room(10 * GiB, 16 * GiB, 8 * GiB, 0), ==,
                     256 * MiB);
    g_assert_cmpuint(ahead_room(3 * GiB, 16 * GiB, 8 * GiB, 0), ==, 256 * MiB);
    /* And no more than a quarter, whatever else. */
    g_assert_cmpuint(ahead_room(512 * MiB, 16 * GiB, 8 * GiB, 0), ==,
                     128 * MiB);
}

/* A machine that goes on from a file has its RAM by then. */
static void test_ram_that_is_there_is_not_to_come(void)
{
    g_assert_cmpuint(ahead_room(4 * GiB, 16 * GiB, 8 * GiB, 8 * GiB), ==, GiB);
    g_assert_cmpuint(ahead_room(4 * GiB, 16 * GiB, 8 * GiB, 9 * GiB), ==, GiB);
    g_assert_cmpuint(ahead_room(8 * GiB, 16 * GiB, 8 * GiB, 5 * GiB), ==,
                     2 * GiB);
}

/* A control group with a limit is a small host in a large one. */
static void test_a_limit_counts_as_the_host(void)
{
    g_assert_cmpuint(ahead_room(40 * GiB, 12 * GiB, 8 * GiB, 0), ==, 2 * GiB);
    g_assert_cmpuint(ahead_room(40 * GiB, 9 * GiB, 8 * GiB, 0), ==, 256 * MiB);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-ahead/plenty",
                    test_a_quarter_where_there_is_plenty);
    g_test_add_func("/rootstock-ahead/stays", test_what_stays_where_there_is_not);
    g_test_add_func("/rootstock-ahead/there",
                    test_ram_that_is_there_is_not_to_come);
    g_test_add_func("/rootstock-ahead/limit", test_a_limit_counts_as_the_host);
    return g_test_run();
}
