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
 * A guest gives a flush some time: macOS panics 43 seconds after it sent one.
 * A round that takes the drive between ROUND_SHORT and ROUND_LONG has a flush
 * wait a few seconds at most, for the round that runs and for what was written
 * since. Shorter rounds are more of them, and each slows what goes on beside.
 */
#define ROUND_SHORT (NANOSECONDS_PER_SECOND / 2)
#define ROUND_LONG  (NANOSECONDS_PER_SECOND * 3 / 2)

/* No limit grows more than this by one round, which may be unlike the next. */
#define GROWTH_MOST 8

/*
 * A hard disk passes over less than this about as fast as it writes. Writes of
 * a guest's that follow each other can end in another order, but not further
 * apart. They are not to be taken for a drive that is quick with writes all
 * over the file.
 */
#define FAR (4 * MiB)

/*
 * A drive can slow down at once, as an SSD whose cache is full does. All that
 * a fast drive let wait then goes out at the new speed before the limits
 * follow: 256 MiB take 9 seconds at 30 MB/s, and 16,384 writes 16 seconds at
 * 1,000 a second.
 *
 * A hard disk does 100 to 200 writes a second that are far from each other, so
 * the first limit of these is about 2 seconds there. It grows on an SSD, which
 * does tens of thousands.
 */
static const struct {
    uint64_t first, least, most;
} limits[WRITE_OUT__MAX] = {
    [WRITE_OUT_BYTES] = { 64 * MiB, 4 * MiB, 256 * MiB },
    [WRITE_OUT_SEEKS] = { 256, 16, 16 * KiB },
};

void write_out_init(WriteOut *w, BlockDriverState *bs,
                    int coroutine_fn (*flush)(BlockDriverState *bs))
{
    *w = (WriteOut) {
        .bs = bs,
        .flush = flush,
    };
    for (int i = 0; i < WRITE_OUT__MAX; i++) {
        w->count[i].limit = limits[i].first;
    }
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

static uint64_t write_out_behind(const WriteOutCount *c)
{
    return c->written - c->saved;
}

/* Called with w->lock held. */
static bool write_out_is_due(WriteOut *w)
{
    for (int i = 0; i < WRITE_OUT__MAX; i++) {
        if (write_out_behind(&w->count[i]) >= w->count[i].limit / 2) {
            return true;
        }
    }
    return false;
}

/* Called with w->lock held. */
static bool write_out_is_full(WriteOut *w)
{
    for (int i = 0; i < WRITE_OUT__MAX; i++) {
        if (write_out_behind(&w->count[i]) >= w->count[i].limit) {
            return true;
        }
    }
    return false;
}

static int coroutine_fn write_out_flush_file(WriteOut *w)
{
    uint64_t written[WRITE_OUT__MAX];
    int ret;

    WITH_QEMU_LOCK_GUARD(&w->lock) {
        for (int i = 0; i < WRITE_OUT__MAX; i++) {
            written[i] = w->count[i].written;
        }
    }
    ret = w->flush(w->bs);
    WITH_QEMU_LOCK_GUARD(&w->lock) {
        if (ret == 0) {
            for (int i = 0; i < WRITE_OUT__MAX; i++) {
                w->count[i].saved = MAX(w->count[i].saved, written[i]);
            }
            qemu_co_queue_restart_all(&w->held);
        }
    }
    return ret;
}

/*
 * A round that was too short or too long moves the limit that had it start to
 * what the drive does in ROUND_LONG at its pace. It tells little of the other:
 * a few large writes that take long say nothing of many small ones.
 *
 * A round that was not alone may have been short because a flush of the
 * guest's did its work: it raises no limit. It may still lower one, as a guest
 * can flush all the time.
 */
static void write_out_adapt(WriteOut *w, const uint64_t *behind, int64_t took,
                            bool alone)
{
    if ((took >= ROUND_SHORT || !alone) && took <= ROUND_LONG) {
        return;
    }
    for (int i = 0; i < WRITE_OUT__MAX; i++) {
        uint64_t *limit = &w->count[i].limit;

        if (behind[i] >= *limit / 2) {
            uint64_t pace = behind[i] * (ROUND_LONG / SCALE_US) /
                            MAX(took / SCALE_US, 1);

            *limit = MIN(pace, *limit * GROWTH_MOST);
            *limit = MIN(MAX(*limit, limits[i].least), limits[i].most);
        }
    }
}

static void coroutine_fn write_out_rounds(void *opaque)
{
    WriteOut *w = opaque;
    BlockDriverState *bs = w->bs;
    uint64_t behind[WRITE_OUT__MAX];
    uint64_t flushed;
    bool alone;
    int64_t took;
    int ret;

    qemu_mutex_lock(&w->lock);
    do {
        for (int i = 0; i < WRITE_OUT__MAX; i++) {
            behind[i] = write_out_behind(&w->count[i]);
        }
        alone = !w->flushing;
        flushed = w->flushed;
        qemu_mutex_unlock(&w->lock);

        took = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        ret = write_out_flush_file(w);
        took = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - took;

        qemu_mutex_lock(&w->lock);
        if (ret < 0) {
            w->error = ret;
        } else {
            alone = alone && !w->flushing && flushed == w->flushed;
            write_out_adapt(w, behind, took, alone);
        }
        trace_write_out_round(bs, behind[WRITE_OUT_BYTES],
                              behind[WRITE_OUT_SEEKS], took / SCALE_US, ret,
                              w->count[WRITE_OUT_BYTES].limit,
                              w->count[WRITE_OUT_SEEKS].limit);

        /* A drained node's requests end: only a write still held goes on. */
    } while (!w->error && write_out_is_due(w) &&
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

void coroutine_fn write_out_wrote(WriteOut *w, uint64_t offset, uint64_t bytes)
{
    if (write_out_is_off(w)) {
        return;
    }

    QEMU_LOCK_GUARD(&w->lock);
    w->count[WRITE_OUT_BYTES].written += bytes;
    if (MAX(offset, w->last) - MIN(offset, w->last) >= FAR) {
        w->count[WRITE_OUT_SEEKS].written++;
    }
    w->last = offset;
    if (!w->error && write_out_is_due(w) &&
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
    while (!w->error && write_out_is_full(w)) {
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
        w->flushing++;
    }
    if (ret == 0) {
        ret = write_out_flush_file(w);
    }
    WITH_QEMU_LOCK_GUARD(&w->lock) {
        w->flushing--;
        w->flushed++;
    }
    return ret;
}
