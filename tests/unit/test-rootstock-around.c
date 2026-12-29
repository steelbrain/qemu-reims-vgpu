/*
 * What of Rootstock's translation file is read around a piece
 * (accel/rootstock/read-around.h)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "accel/rootstock/read-around.h"

#define SIZE (64 * MiB)

/* How much is read for [@at, @at + @len), all of which is missing */
static uint64_t miss(unsigned long *seen, uint64_t at, uint64_t len)
{
    uint64_t end = at + len, read = 0;

    while (at < end) {
        uint64_t from, to = around_next(seen, at, end, &from);

        g_assert_cmpuint(from, <=, at);
        g_assert_cmpuint(to, >, at);
        read += to - from;
        at = to;
    }
    return read;
}

/* A file that the host loses all of between two rounds through it */
static void test_a_quarter_the_second_time(void)
{
    g_autofree unsigned long *seen = bitmap_new(around_blocks(SIZE));

    for (int round = 0; round < 3; round++) {
        uint64_t read = 0;

        for (uint64_t at = 0; at < SIZE; at += AROUND_BLOCK) {
            read += miss(seen, at + at / 32 % AROUND_BLOCK, 4 * KiB);
        }
        g_assert_cmpuint(read, ==, round ? SIZE / 4 : SIZE);
    }
}

static void test_all_that_is_wanted_is_read(void)
{
    g_autofree unsigned long *seen = bitmap_new(around_blocks(SIZE));

    /* Beyond the end of a block and of a piece */
    g_assert_cmpuint(miss(seen, 100 * KiB, 100 * KiB), ==, 256 * KiB);
    g_assert_cmpuint(miss(seen, 100 * KiB, 100 * KiB), ==, 128 * KiB);
    g_assert_cmpuint(miss(seen, 30 * KiB, 4 * KiB), ==, 64 * KiB);
    /* The one block was read, and the next was not. */
    g_assert_cmpuint(miss(seen, 252 * KiB, 8 * KiB), ==, 160 * KiB);
}

static void test_what_changes_is_new(void)
{
    g_autofree unsigned long *seen = bitmap_new(around_blocks(SIZE));

    around_seen(seen, 10 * KiB, 300 * KiB);
    g_assert_cmpuint(miss(seen, 0, 4 * KiB), ==, 32 * KiB);
    g_assert_cmpuint(miss(seen, 256 * KiB, 4 * KiB), ==, 32 * KiB);
    g_assert_cmpuint(miss(seen, 384 * KiB, 4 * KiB), ==, 128 * KiB);
    around_changed(seen, 200 * KiB, 204 * KiB);
    g_assert_cmpuint(miss(seen, 0, 4 * KiB), ==, 32 * KiB);
    g_assert_cmpuint(miss(seen, 128 * KiB, 4 * KiB), ==, 128 * KiB);
    g_assert_cmpuint(miss(seen, 128 * KiB, 4 * KiB), ==, 32 * KiB);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-around/quarter",
                    test_a_quarter_the_second_time);
    g_test_add_func("/rootstock-around/all", test_all_that_is_wanted_is_read);
    g_test_add_func("/rootstock-around/changed", test_what_changes_is_new);
    return g_test_run();
}
