/*
 * Which 2 MiB of the monitor's memory to take in a large page next.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ROOTSTOCK_NEXT_BLOCK_H
#define ROOTSTOCK_NEXT_BLOCK_H

/* What is known of a block of 2 MiB */
typedef enum BlockState {
    BLOCK_EMPTY,                /* no page of it is there */
    BLOCK_BEGUN,                /* some are, by the monitor's own writes */
    BLOCK_TAKEN,                /* it is there, and nothing was written yet */
    BLOCK_USED,                 /* the monitor uses most of it */
    BLOCK_REFUSED,              /* the host gave none */
} BlockState;

/*
 * The monitor fills its memory from some places on, up or down. So the blocks
 * next to a used one are written soon: at most @ahead of them are to be there
 * before. Returns the first that is not, or -1 where all are.
 */
static inline int next_block(const uint8_t *state, int n, int ahead)
{
    for (int i = 0; i < n; i++) {
        if (state[i] != BLOCK_USED) {
            continue;
        }
        for (int way = -1; way <= 1; way += 2) {
            for (int step = 1; step <= ahead; step++) {
                int at = i + way * step;

                if (at < 0 || at >= n || (state[at] != BLOCK_EMPTY &&
                                          state[at] != BLOCK_TAKEN)) {
                    break;
                }
                if (state[at] == BLOCK_EMPTY) {
                    return at;
                }
            }
        }
    }
    return -1;
}

#endif
