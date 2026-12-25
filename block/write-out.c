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
 * a fast drive let wait then goes out at the new speed before the limits
 * follow: 256 MiB take 9 seconds at 30 MB/s.
 *
 * A hard disk does 100 to 200 writes a second where each is at a place of its
 * own, so the first limit of writes is of about 2 seconds there. An SSD does
 * tens of thousands, and its limit grows to the bytes' own in 4 KiB writes.
 */
static const struct {
    uint64_t first, least, most;
} limits[WRITE_OUT__MAX] = {
    [WRITE_OUT_BYTES] = { 64 * MiB, 4 * MiB, 256 * MiB },
    [WRITE_OUT_WRITES] = { 256, 16, 64 * KiB },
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
 * After a long round no limit is more than the drive did in a second of it.
 * After a short one only a limit that had the round start grows: the round
 * tells nothing of the other.
 */
static void write_out_adapt(WriteOut *w, const uint64_t *behind, int64_t took)
{
    for (int i = 0; i < WRITE_OUT__MAX; i++) {
        uint64_t *limit = &w->count[i].limit;

        if (took > ROUND_LONG) {
            *limit = MIN(*limit, behind[i] * 1000 / (took / SCALE_MS));
            *limit = MAX(*limit, limits[i].least);
        } else if (took < ROUND_SHORT && behind[i] >= *limit / 2) {
            *limit = MIN(*limit * 2, limits[i].most);
        }
    }
}

static void coroutine_fn write_out_rounds(void *opaque)
{
    WriteOut *w = opaque;
    BlockDriverState *bs = w->bs;
    uint64_t behind[WRITE_OUT__MAX];
    int64_t took;
    int ret;

    qemu_mutex_lock(&w->lock);
    do {
        for (int i = 0; i < WRITE_OUT__MAX; i++) {
            behind[i] = write_out_behind(&w->count[i]);
        }
        qemu_mutex_unlock(&w->lock);

        took = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        ret = write_out_flush_file(w);
        took = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - took;

        qemu_mutex_lock(&w->lock);
        if (ret < 0) {
            w->error = ret;
        } else {
            write_out_adapt(w, behind, took);
        }
        trace_write_out_round(bs, behind[WRITE_OUT_BYTES],
                              behind[WRITE_OUT_WRITES], took / SCALE_US, ret,
                              w->count[WRITE_OUT_BYTES].limit,
                              w->count[WRITE_OUT_WRITES].limit);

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

void coroutine_fn write_out_wrote(WriteOut *w, uint64_t bytes)
{
    if (write_out_is_off(w)) {
        return;
    }

    QEMU_LOCK_GUARD(&w->lock);
    w->count[WRITE_OUT_BYTES].written += bytes;
    w->count[WRITE_OUT_WRITES].written++;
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
    }
    return ret < 0 ? ret : write_out_flush_file(w);
}
