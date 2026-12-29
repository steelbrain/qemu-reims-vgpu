/*
 * How much of the translation file is read around a piece that a vCPU wants
 *
 * What lies beside a piece is mostly wanted soon after it, so the whole block is
 * read. Where the host's memory is short that is gone again before anybody
 * wants it: a guest of 12 GiB on a host of 30 had 11 GiB read in 97 s, most of
 * it for nothing. A read that misses in a block that was read before tells of
 * such a host, and gets only what is near it.
 *
 * Apart from rootstock-all.c, so that tests/unit/test-rootstock-around.c holds
 * it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_ROOTSTOCK_READ_AROUND_H
#define ACCEL_ROOTSTOCK_READ_AROUND_H

#include "qemu/bitops.h"
#include "qemu/units.h"

#define AROUND_BLOCK    (128 * KiB)
#define AROUND_PIECE    (32 * KiB)

/* As many bits as @seen needs, one for each block, for a file of @size */
static inline uint64_t around_blocks(uint64_t size)
{
    return DIV_ROUND_UP(size, AROUND_BLOCK);
}

/* [@at, @end) was read, or is about to be. */
static inline void around_seen(unsigned long *seen, uint64_t at, uint64_t end)
{
    for (; at < end; at = ROUND_DOWN(at, AROUND_BLOCK) + AROUND_BLOCK) {
        set_bit_atomic(at / AROUND_BLOCK, seen);
    }
}

/* It has changed: what was read before says nothing any more. */
static inline void around_changed(unsigned long *seen, uint64_t at,
                                  uint64_t end)
{
    for (; at < end; at = ROUND_DOWN(at, AROUND_BLOCK) + AROUND_BLOCK) {
        clear_bit_atomic(at / AROUND_BLOCK, seen);
    }
}

/*
 * What to read for the first block of [@at, @end), in which something is
 * missing: from @from up to what comes back, where the next one begins.
 */
static inline uint64_t around_next(unsigned long *seen, uint64_t at,
                                   uint64_t end, uint64_t *from)
{
    uint64_t block = ROUND_DOWN(at, AROUND_BLOCK);

    if (!test_bit(at / AROUND_BLOCK, seen)) {
        around_seen(seen, at, at + 1);
        *from = block;
        return block + AROUND_BLOCK;
    }
    *from = ROUND_DOWN(at, AROUND_PIECE);
    return MIN(ROUND_UP(end, AROUND_PIECE), block + AROUND_BLOCK);
}

#endif
