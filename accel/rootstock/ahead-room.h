/*
 * How much of the translation file a start brings into the host's memory
 *
 * A quarter of what is free there. More would push out what the guest's own
 * disk needs.
 *
 * And no more than stays. A start asks before the guest has all its RAM, which
 * then takes the memory that the file was read into: with 2 GiB free, 1.6 GiB
 * of the file were in memory after 5 s and 0.6 after 10. So what is still to
 * come of the RAM doesn't count as free, nor do 2 GiB for what the monitor, the
 * graphics and the guest's disk take in the first minute.
 *
 * Apart from rootstock-all.c, so that tests/unit/test-rootstock-ahead.c holds
 * it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_ROOTSTOCK_AHEAD_ROOM_H
#define ACCEL_ROOTSTOCK_AHEAD_ROOM_H

#include "qemu/units.h"

#define AHEAD_OTHERS    (2 * GiB)
/* What a start wants first: this much is worth its room anywhere. */
#define AHEAD_LEAST     (256 * MiB)

/*
 * @free: what the host has free; @host: what it has for this process at all;
 * @guest: the guest's RAM; @there: as much of that is in memory already
 */
static inline uint64_t ahead_room(uint64_t free, uint64_t host, uint64_t guest,
                                  uint64_t there)
{
    uint64_t to_come = guest - MIN(guest, there) + AHEAD_OTHERS;
    uint64_t taken = guest + AHEAD_OTHERS;
    uint64_t room = MIN(free > to_come ? free - to_come : 0,
                        host > taken ? host - taken : 0);

    return MIN(MIN(free, host) / 4, MAX(room, AHEAD_LEAST));
}

#endif
