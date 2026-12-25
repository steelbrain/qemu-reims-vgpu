/*
 * What a file on the host's drive is behind its writes, kept short
 *
 * A write with the host's page cache ends in the host's RAM, and the drive gets
 * the data later: on Linux once a tenth of the RAM waits, and up to a fifth of
 * it may. A guest's flush then waits for all of it, for minutes on a slow
 * drive. macOS gives a drive less time than that for a command, and panics.
 *
 * So the drivers of the host's files flush the file themselves as the guest
 * writes, a round of WriteOut's each time half of a limit was written, and a
 * guest's write waits while the whole of it was. One limit is of bytes and one
 * of writes far from the one before, as a hard disk moves its head for each.
 * Both follow how long the rounds take. This changes when data reaches the
 * drive, and never what a flush of the guest's promises: each still flushes the
 * file itself.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef BLOCK_WRITE_OUT_H
#define BLOCK_WRITE_OUT_H

#include "qemu/coroutine.h"
#include "qemu/thread.h"

enum { WRITE_OUT_BYTES, WRITE_OUT_SEEKS, WRITE_OUT__MAX };

typedef struct WriteOutCount {
    uint64_t written;   /* of the writes that ended */
    uint64_t saved;     /* as much of it is on the drive */
    uint64_t limit;     /* the most that may be written and not saved */
} WriteOutCount;

typedef struct WriteOut {
    BlockDriverState *bs;
    /* Has the drive take all that was written to the file: 0 or -errno */
    int coroutine_fn (*flush)(BlockDriverState *bs);

    QemuMutex lock;     /* for all that follows */
    CoQueue held;       /* the guest's writes that wait for a round */
    WriteOutCount count[WRITE_OUT__MAX];
    uint64_t last;      /* where the last write that ended was */
    unsigned flushing;  /* flushes of the guest's that run */
    uint64_t flushed;   /* those that ended */
    int error;          /* a round's -errno that no flush has told of */
    bool running;       /* the rounds' coroutine is there */
} WriteOut;

void write_out_init(WriteOut *w, BlockDriverState *bs,
                    int coroutine_fn (*flush)(BlockDriverState *bs));
void write_out_destroy(WriteOut *w);

/* A write of @bytes to the file at @offset ended. */
void coroutine_fn write_out_wrote(WriteOut *w, uint64_t offset,
                                  uint64_t bytes);

/*
 * Waits while the file is too far behind. To be called before a guest's write
 * takes any lock that its other requests wait for.
 */
void coroutine_fn write_out_wait(WriteOut *w);

/*
 * The driver's bdrv_co_flush_to_disk(). An error that a round had is this
 * flush's: the host tells of it once.
 */
int coroutine_fn write_out_flush(WriteOut *w);

#endif
