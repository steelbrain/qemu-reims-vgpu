/*
 * The lines of the shared interrupts, as QEMU gives them to the monitor
 *
 * Two words for each 64 SPIs, in memory that both sides have. `level` is what
 * the lines are at. A bit of `raised` is an edge that the monitor hasn't taken
 * yet: QEMU sets it with each rise, whether the line was high already or not,
 * and the monitor takes the whole word with an exchange, and reads `level`
 * after it. For each bit it took, an edge-triggered interrupt becomes pending
 * in its GIC. So a rise makes an edge of its own, or it is one with an edge
 * that the monitor has yet to take. Then the guest's handler begins after both.
 *
 * All of these are for any thread. Each answers whether the monitor must be
 * told: whoever finds a bit in the word of `raised` needn't, since whoever set
 * the first one has told it or is about to, and it takes the word after that.
 *
 * Apart from rootstock-all.c, so that tests/unit/test-rootstock-lines.c holds
 * it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_ROOTSTOCK_LINES_H
#define ACCEL_ROOTSTOCK_LINES_H

#include "qemu/atomic.h"

/* An edge of the SPI @n, 0 being interrupt 32, whatever its line is at */
static inline bool pulse_line(uint64_t *raised, unsigned int n)
{
    return qatomic_fetch_or(&raised[n / 64], 1ULL << (n % 64)) == 0;
}

/* The SPI's line goes to @high. */
static inline bool move_line(uint64_t *level, uint64_t *raised, unsigned int n,
                             bool high)
{
    uint64_t bit = 1ULL << (n % 64);

    if (high) {
        qatomic_or(&level[n / 64], bit);
        return pulse_line(raised, n);
    }
    if (!(qatomic_fetch_and(&level[n / 64], ~bit) & bit)) {
        return false;
    }
    smp_mb__after_rmw();
    /*
     * The monitor is told of a line that fell too: it would take the interrupt
     * again and again until it knows.
     */
    return qatomic_read(&raised[n / 64]) == 0;
}

#endif
