/*
 * When to leave the disk to the guest while the translation file is read ahead
 *
 * The guest reads its own disk at the same time, and waits for it. What is not
 * read ahead costs less: it is read when it is wanted, or translated again. On
 * one PC a start of macOS took 46 s with 1,440 MiB of a full file read ahead,
 * and 75 s with an empty one. 1,440 MiB in 29 s are 50 MB/s: so much a disk has
 * to give for it, or the reading takes longer than it saves. At 8 MB/s it would
 * take 3 minutes.
 *
 * The reads themselves say how fast it is, all the time: it can be slow because
 * others use it too, and for a while only. They share it with the guest's, so
 * half of those 50 MB/s is taken as enough. Under that a sixteenth of the time
 * is left, or a piece every 2 s where one takes very long: that tells when it
 * is quick again. A priority would not do: a disk on the network knows none, and
 * few of the others go by it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_ROOTSTOCK_AHEAD_PACE_H
#define ACCEL_ROOTSTOCK_AHEAD_PACE_H

#define AHEAD_REST_MOST 2000000

/*
 * So many us to rest after a piece that took @took us. @slow is what a piece
 * may take. @mean is that of the
 * last few pieces, and 0 before the first. It falls faster than it rises, so
 * that one slow piece on a quick disk costs little.
 */
static inline int64_t ahead_rest(int64_t *mean, int64_t took, int64_t slow)
{
    *mean += (took - *mean) / (took < *mean ? 2 : 4);
    return *mean > slow ? MIN(*mean * 15, AHEAD_REST_MOST) : 0;
}

#endif
