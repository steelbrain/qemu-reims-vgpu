/*
 * How much of Rootstock's translation file is read ahead, and when
 * (accel/rootstock/ahead-room.h, ahead-pace.h)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "accel/rootstock/ahead-pace.h"
#include "accel/rootstock/ahead-room.h"

#define SLOW 40000      /* us for a MiB, as on Windows */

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

/* So many pieces are read in @us, if each takes @took. */
static unsigned int pieces(int64_t *mean, int64_t us, int64_t took)
{
    unsigned int n = 0;

    for (int64_t at = 0; at < us; n++) {
        at += took + ahead_rest(mean, took, SLOW);
    }
    return n;
}

static void test_a_slow_disk_is_the_guests(void)
{
    int64_t mean = 0;

    /* At 8 MB/s: the guest has nine tenths of the time at least. */
    g_assert_cmpuint(pieces(&mean, 60000000, 125000), <=, 48);
    /* A disk that hardly gives anything is still asked again. */
    mean = 0;
    g_assert_cmpuint(pieces(&mean, 60000000, 1000000), >=, 20);
}

static void test_a_quick_disk_never_rests(void)
{
    int64_t mean = 0;

    /* 1,440 MiB at 70 MB/s, with a slow piece now and then */
    for (int i = 0; i < 1440; i++) {
        g_assert_cmpint(ahead_rest(&mean, i % 10 ? 15000 : 90000, SLOW), ==, 0);
    }
}

/* So long until it rests no more, in us, with pieces of 10 ms */
static int64_t until_quick(int64_t *mean)
{
    int64_t at = 0, rest;

    do {
        rest = ahead_rest(mean, 10000, SLOW);
        at += 10000 + rest;
    } while (rest);
    return at;
}

static void test_a_disk_that_is_quick_again(void)
{
    int64_t mean = 0;

    pieces(&mean, 60000000, 125000);
    g_assert_cmpint(until_quick(&mean), <, 2000000);
    mean = 0;
    pieces(&mean, 60000000, 1000000);
    g_assert_cmpint(until_quick(&mean), <, 9000000);
}

/* The disk tidies itself up, say. */
static void test_one_slow_piece_costs_little(void)
{
    int64_t mean = 10000;

    g_assert_cmpint(ahead_rest(&mean, 120000, SLOW), ==, 0);
    mean = 10000;
    g_assert_cmpint(ahead_rest(&mean, 500000, SLOW) + until_quick(&mean), <,
                    4000000);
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
    g_test_add_func("/rootstock-ahead/slow", test_a_slow_disk_is_the_guests);
    g_test_add_func("/rootstock-ahead/quick", test_a_quick_disk_never_rests);
    g_test_add_func("/rootstock-ahead/again", test_a_disk_that_is_quick_again);
    g_test_add_func("/rootstock-ahead/one", test_one_slow_piece_costs_little);
    return g_test_run();
}
