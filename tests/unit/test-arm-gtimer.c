/*
 * The Arm generic timer's counter against the clock it counts
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "target/arm/gtimer-count.h"

#define DAY (86400 * NANOSECONDS_PER_SECOND)

/* Whole and broken periods, below and past 1 GHz, and a prime number */
static const uint64_t frequencies[] = {
    1, 32768, 8000000, 19200000, 24000000, 25000000, 31250000, 54000000,
    62500000, 100000000, 999999937, 1000000000, 1125000000, UINT32_MAX,
};

/* The counter counts its frequency in each second of the clock, for a year. */
static void test_keeps_time(void)
{
    for (int i = 0; i < ARRAY_SIZE(frequencies); i++) {
        uint64_t hz = frequencies[i];
        GTimerRatio r = gt_ratio(hz);

        for (uint64_t s = 1; s <= 365 * 86400; s = s * 3 + 1) {
            uint64_t at = s * NANOSECONDS_PER_SECOND;

            g_assert_cmpuint(gt_count_at(r, at), ==, s * hz);
            g_assert_cmpuint(gt_count_at(r, at - 1), <, s * hz);
        }
    }
}

/* A timer finds its count at the time it is set for, and not before. */
static void test_timer_fires_at_its_count(void)
{
    for (int i = 0; i < ARRAY_SIZE(frequencies); i++) {
        GTimerRatio r = gt_ratio(frequencies[i]);

        for (int n = 0; n < 20000; n++) {
            /* Over the first moments, and spread over a year */
            uint64_t now = n < 1000 ? n : g_random_double() * 365 * DAY;
            uint64_t count = gt_count_at(r, now);
            uint64_t next = count + 1 + (n % 7) * (n % 1000);
            int64_t at = gt_time_of(r, next);

            g_assert_cmpint(at, >, now);
            g_assert_cmpuint(gt_count_at(r, at), >=, next);
            g_assert_cmpuint(gt_count_at(r, at - 1), <, next);
        }
    }
}

/* A count past what a timer takes is as far away as one can be set. */
static void test_far_counts(void)
{
    for (int i = 0; i < ARRAY_SIZE(frequencies); i++) {
        GTimerRatio r = gt_ratio(frequencies[i]);

        g_assert_cmpint(gt_time_of(r, 0), ==, 0);
        /* Past 1 GHz the counter itself wraps within a timer's reach. */
        if (frequencies[i] <= NANOSECONDS_PER_SECOND) {
            uint64_t last = gt_count_at(r, INT64_MAX - 1);

            g_assert_cmpint(gt_time_of(r, last), <, INT64_MAX);
            g_assert_cmpint(gt_time_of(r, UINT64_MAX), ==, INT64_MAX);
        }
    }
}

/* With a whole period nothing changes: each count, and each timer's time. */
static void test_whole_periods_stay(void)
{
    static const uint64_t whole[] = { 8000000, 25000000, 62500000, 1000000000 };

    for (int i = 0; i < ARRAY_SIZE(whole); i++) {
        GTimerRatio r = gt_ratio(whole[i]);
        uint64_t period = NANOSECONDS_PER_SECOND / whole[i];

        for (int n = 0; n < 20000; n++) {
            uint64_t ns = g_random_double() * 365 * DAY;

            g_assert_cmpuint(gt_count_at(r, ns), ==, ns / period);
            g_assert_cmpint(gt_time_of(r, ns / period), ==,
                            ns / period * period);
        }
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/arm-gtimer/keeps-time", test_keeps_time);
    g_test_add_func("/arm-gtimer/timer-fires-at-its-count",
                    test_timer_fires_at_its_count);
    g_test_add_func("/arm-gtimer/far-counts", test_far_counts);
    g_test_add_func("/arm-gtimer/whole-periods-stay", test_whole_periods_stay);
    return g_test_run();
}
