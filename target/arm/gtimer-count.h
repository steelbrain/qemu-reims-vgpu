/*
 * The generic timer's counter and the clock it counts
 *
 * The counter is the virtual clock's nanoseconds times its frequency, rounded
 * down. A frequency whose period is no whole number of nanoseconds, as the
 * 24 MHz of Apple's CPUs, takes the exact product: with the period rounded to
 * 41 ns the guest's clock ran 1.6 % fast.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARM_GTIMER_COUNT_H
#define TARGET_ARM_GTIMER_COUNT_H

#include "qemu/host-utils.h"
#include "qemu/timer.h"

/* The ratio of the counter to the clock in lowest terms: ticks to a time */
typedef struct GTimerRatio {
    uint64_t ticks;
    uint64_t ns;
} GTimerRatio;

static inline GTimerRatio gt_ratio(uint64_t hz)
{
    uint64_t a = hz, b = NANOSECONDS_PER_SECOND;

    while (b) {
        uint64_t rest = a % b;

        a = b;
        b = rest;
    }
    return (GTimerRatio) {
        .ticks = hz / a,
        .ns = NANOSECONDS_PER_SECOND / a,
    };
}

/* @a * @b / @c, modulo 2^64; and what is left in @rest, @over: past 2^64 */
static inline uint64_t gt_muldiv(uint64_t a, uint64_t b, uint64_t c,
                                 uint64_t *rest, bool *over)
{
    uint64_t low, high;

    mulu64(&low, &high, a, b);
    if (likely(!high)) {
        *rest = low % c;
        *over = false;
        return low / c;
    }
    *rest = divu128(&low, &high, c);
    *over = high;
    return low;
}

/* The counter at @ns of the clock */
static inline uint64_t gt_count_at(GTimerRatio r, uint64_t ns)
{
    uint64_t rest;
    bool over;

    return gt_muldiv(ns, r.ticks, r.ns, &rest, &over);
}

/*
 * When the counter reaches @count: the first nanosecond that gt_count_at()
 * gives @count or more for, so that a timer set for it finds its count there
 * and not a tick before. INT64_MAX past what a QEMUTimer takes.
 */
static inline int64_t gt_time_of(GTimerRatio r, uint64_t count)
{
    uint64_t rest;
    bool over;
    uint64_t ns = gt_muldiv(count, r.ns, r.ticks, &rest, &over);

    if (over || ns >= INT64_MAX) {
        return INT64_MAX;
    }
    return ns + (rest != 0);
}

#endif
