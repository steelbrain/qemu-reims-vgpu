/*
 * How much is read ahead of a guest at a time, and when to stop
 * (hw/block/read-ahead-pace.h)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/block/read-ahead-pace.h"

#define MS 1000000LL
#define MiB (1024 * 1024ULL)

/*
 * 200 requests on a disk that takes @each for one and serves them one after the
 * other; the longest that a guest's read had to wait for those before it, once
 * the first ten are over, and in @busy how much of the time the disk had one.
 */
static int64_t longest_wait(int64_t each, unsigned *most, double *busy)
{
    int64_t begun[READ_AHEAD_MOST], now = 0, longest = 0, worked = 0;
    unsigned under_way = 0;
    ReadAheadPace pace;

    *most = 0;
    read_ahead_pace_start(&pace);
    for (int i = 0; i < 200; i++) {
        if (!under_way) {
            now = MAX(now, pace.rest_until);
        }
        while (read_ahead_pace_may(&pace, now, under_way)) {
            g_assert_cmpint(under_way, <, READ_AHEAD_MOST);
            begun[under_way++] = now;
        }
        g_assert_cmpint(under_way, >, 0);
        if (i >= 10) {
            longest = MAX(longest, under_way * each);
            *most = MAX(*most, under_way);
        }
        now += each;
        worked += each;
        read_ahead_pace_ended(&pace, begun[0], now);
        memmove(begun, begun + 1, --under_way * sizeof(begun[0]));
    }
    *busy = (double)worked / now;
    return longest;
}

static void test_quick_disk_has_all(void)
{
    unsigned most;
    double busy;

    /* 1 MiB at 2 GiB/s */
    longest_wait(MS / 2, &most, &busy);
    g_assert_cmpint(most, ==, READ_AHEAD_MOST);
    g_assert_cmpfloat(busy, >, 0.99);
}

static void test_slow_disk_is_not_kept_busy(void)
{
    unsigned most;
    double busy;

    /* 1 MiB at 500 MB/s, and at a hard disk's 120 MB/s */
    g_assert_cmpint(longest_wait(2 * MS, &most, &busy), <, 25 * MS);
    g_assert_cmpint(most, >, 3);
    g_assert_cmpint(longest_wait(9 * MS, &most, &busy), <=, 27 * MS);
    g_assert_cmpfloat(busy, >, 0.99);
}

static void test_slowest_disk_is_half_the_guests(void)
{
    unsigned most;
    double busy;

    /* 1 MiB at 10 MB/s: never two, and as long nothing after each */
    g_assert_cmpint(longest_wait(100 * MS, &most, &busy), ==, 100 * MS);
    g_assert_cmpint(most, ==, 1);
    g_assert_cmpfloat(busy, <, 0.51);
}

/*
 * An SSD whose cache is full, or a folder of the network: each request takes
 * 1 ms, with eight under way, and from one moment on 200 ms
 */
static void test_quick_disk_gets_slow(void)
{
    int64_t ends[READ_AHEAD_MOST] = {}, begun[READ_AHEAD_MOST];
    int64_t slow_from = 100 * MS, alone_from = 0;
    unsigned under_way = 0, most_before = 0;
    ReadAheadPace pace;

    read_ahead_pace_start(&pace);
    for (int64_t now = 0; now < 5000 * MS; now += MS) {
        for (int i = 0; i < READ_AHEAD_MOST; i++) {
            if (ends[i] && ends[i] <= now) {
                read_ahead_pace_ended(&pace, begun[i], now);
                ends[i] = 0;
                under_way--;
            }
        }
        for (int i = 0; i < READ_AHEAD_MOST; i++) {
            if (!ends[i] && read_ahead_pace_may(&pace, now, under_way)) {
                begun[i] = now;
                ends[i] = now + (now < slow_from ? MS : 200 * MS);
                under_way++;
            }
        }
        if (now < slow_from) {
            most_before = MAX(most_before, under_way);
        } else if (under_way > 1) {
            alone_from = now + MS;
        }
    }
    g_assert_cmpint(most_before, ==, READ_AHEAD_MOST);
    /* From eight to one within three rounds of them, and it stays there */
    g_assert_cmpint(alone_from, >, slow_from);
    g_assert_cmpint(alone_from, <=, slow_from + 3 * 200 * MS + MS);
    g_assert_cmpint(pace.most, ==, 1);
    g_assert_cmpint(pace.rest_until, >, 4000 * MS);
}

static void test_disk_gets_quick_again(void)
{
    ReadAheadPace pace;
    int64_t now = 0;

    read_ahead_pace_start(&pace);
    for (int i = 0; i < 20; i++) {
        read_ahead_pace_ended(&pace, now, now + 200 * MS);
        now += 200 * MS;
    }
    g_assert_false(read_ahead_pace_may(&pace, now, 0));
    g_assert_true(read_ahead_pace_may(&pace, now += 200 * MS, 0));
    g_assert_false(read_ahead_pace_may(&pace, now, 1));
    for (int i = 0; i < 20; i++) {
        read_ahead_pace_ended(&pace, now, now + MS);
        now += MS;
    }
    g_assert_true(read_ahead_pace_may(&pace, now, READ_AHEAD_MOST - 1));
    g_assert_false(read_ahead_pace_may(&pace, now, READ_AHEAD_MOST));
}

static void test_memory(void)
{
    const char *full = "MemTotal:       16151068 kB\n"
                       "MemFree:          201232 kB\n"
                       "MemAvailable:     941232 kB\n"
                       "Buffers:              16 kB\n";
    const char *old = "MemTotal:       16151068 kB\nMemFree:  201232 kB\n";

    g_assert_cmpuint(read_ahead_meminfo_available(full), ==, 941232 * 1024ULL);
    g_assert_false(read_ahead_has_room(read_ahead_meminfo_available(full)));
    /* A host that does not say is not taken for a full one */
    g_assert_true(read_ahead_has_room(read_ahead_meminfo_available(old)));
    g_assert_true(read_ahead_has_room(1024 * MiB));
    g_assert_false(read_ahead_has_room(1023 * MiB));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/read-ahead-pace/quick-disk", test_quick_disk_has_all);
    g_test_add_func("/read-ahead-pace/slow-disk",
                    test_slow_disk_is_not_kept_busy);
    g_test_add_func("/read-ahead-pace/slowest-disk",
                    test_slowest_disk_is_half_the_guests);
    g_test_add_func("/read-ahead-pace/gets-slow", test_quick_disk_gets_slow);
    g_test_add_func("/read-ahead-pace/quick-again", test_disk_gets_quick_again);
    g_test_add_func("/read-ahead-pace/memory", test_memory);
    return g_test_run();
}
