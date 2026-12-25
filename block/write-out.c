/*
 * What a file on the host's drive is behind its writes, kept short
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/aio.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "block/block-io.h"
#include "block/block_int.h"
#include "block/write-out.h"
#include "trace.h"

/*
 * A round is to take the drive between ROUND_SHORT and ROUND_LONG, so a flush
 * of the guest's waits a few seconds at most: for the round that runs, and for
 * what was written since.
 */
#define ROUND_SHORT (NANOSECONDS_PER_SECOND / 4)
#define ROUND_LONG  NANOSECONDS_PER_SECOND

/*
 * A drive can slow down at once, as an SSD whose cache is full does. All that
 * a fast drive let wait then goes out at the new speed before the limit
 * follows: LIMIT_MOST takes 9 seconds at 30 MB/s.
 */
#define LIMIT_FIRST (64 * MiB)
#define LIMIT_LEAST (4 * MiB)
#define LIMIT_MOST  (256 * MiB)

/*
 * A small write costs a hard disk the way to its place, in which it could have
 * written much more. Counted by its bytes alone, 32 MiB of 4 KiB writes would
 * be one round, of a minute.
 */
#define COST_LEAST  (256 * KiB)

void write_out_init(WriteOut *w, BlockDriverState *bs,
                    int coroutine_fn (*flush)(BlockDriverState *bs))
{
    *w = (WriteOut) {
        .bs = bs,
        .flush = flush,
        .limit = LIMIT_FIRST,
    };
    qemu_mutex_init(&w->lock);
    qemu_co_queue_init(&w->held);
}

void write_out_destroy(WriteOut *w)
{
    assert(!w->running && qemu_co_queue_empty(&w->held));
    qemu_mutex_destroy(&w->lock);
}

/* Without the page cache nothing waits, and with cache=unsafe no flush does. */
static bool write_out_is_off(WriteOut *w)
{
    return w->bs->open_flags & (BDRV_O_NOCACHE | BDRV_O_NO_FLUSH);
}

/* Called with w->lock held. */
static uint64_t write_out_behind(WriteOut *w)
{
    return w->written - w->saved;
}

static int coroutine_fn write_out_flush_file(WriteOut *w)
{
    uint64_t written = 0;
    int ret;

    WITH_QEMU_LOCK_GUARD(&w->lock) {
        written = w->written;
    }
    ret = w->flush(w->bs);
    WITH_QEMU_LOCK_GUARD(&w->lock) {
        if (ret == 0) {
            w->saved = MAX(w->saved, written);
            qemu_co_queue_restart_all(&w->held);
        }
    }
    return ret;
}

static void coroutine_fn write_out_rounds(void *opaque)
{
    WriteOut *w = opaque;
    BlockDriverState *bs = w->bs;
    uint64_t behind;
    int64_t took;
    int ret;

    qemu_mutex_lock(&w->lock);
    do {
        behind = write_out_behind(w);
        qemu_mutex_unlock(&w->lock);

        took = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        ret = write_out_flush_file(w);
        took = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - took;

        qemu_mutex_lock(&w->lock);
        if (ret < 0) {
            w->error = ret;
        } else if (took > ROUND_LONG) {
            w->limit = MAX(w->limit / (2 * took / ROUND_LONG), LIMIT_LEAST);
        } else if (took < ROUND_SHORT) {
            w->limit = MIN(w->limit * 2, LIMIT_MOST);
        }
        trace_write_out_round(bs, behind, took / SCALE_US, ret, w->limit);

        /* A drained node's requests end: only a write still held goes on. */
    } while (!w->error && write_out_behind(w) >= w->limit / 2 &&
             !qatomic_read(&bs->quiesce_counter));
    w->running = false;
    qemu_co_queue_restart_all(&w->held);
    qemu_mutex_unlock(&w->lock);

    bdrv_dec_in_flight(bs);
}

/* Called with w->lock held. */
static void write_out_start(WriteOut *w)
{
    if (!w->running) {
        w->running = true;
        bdrv_inc_in_flight(w->bs);
        aio_co_schedule(bdrv_get_aio_context(w->bs),
                        qemu_coroutine_create(write_out_rounds, w));
    }
}

void coroutine_fn write_out_wrote(WriteOut *w, uint64_t bytes)
{
    if (write_out_is_off(w)) {
        return;
    }

    QEMU_LOCK_GUARD(&w->lock);
    w->written += MAX(bytes, COST_LEAST);
    if (!w->error && write_out_behind(w) >= w->limit / 2 &&
        !qatomic_read(&w->bs->quiesce_counter)) {
        write_out_start(w);
    }
}

void coroutine_fn write_out_wait(WriteOut *w)
{
    if (write_out_is_off(w)) {
        return;
    }

    QEMU_LOCK_GUARD(&w->lock);
    while (!w->error && write_out_behind(w) >= w->limit) {
        write_out_start(w);
        qemu_co_queue_wait(&w->held, &w->lock);
    }
}

int coroutine_fn write_out_flush(WriteOut *w)
{
    int ret = 0;

    WITH_QEMU_LOCK_GUARD(&w->lock) {
        ret = w->error;
        w->error = 0;
    }
    return ret < 0 ? ret : write_out_flush_file(w);
}
