/*
 * Tests of block/write-out.c, over a file whose flush takes as long as asked
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "block/block.h"
#include "block/block_int.h"
#include "block/write-out.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/units.h"

#define MS 1000000LL

typedef struct BDRVTestState {
    WriteOut write_out;
    int64_t flush_ns;       /* what a flush takes */
    int flush_ret;          /* what the next flush gives, once */
    int flushes;
    uint64_t written;
    uint64_t saved;
    uint64_t behind_most;
} BDRVTestState;

static int coroutine_fn test_flush_file(BlockDriverState *bs)
{
    BDRVTestState *s = bs->opaque;
    uint64_t written = s->written;
    int ret = s->flush_ret;

    s->flush_ret = 0;
    if (s->flush_ns) {
        qemu_co_sleep_ns(QEMU_CLOCK_REALTIME, s->flush_ns);
    }
    s->flushes++;
    if (ret == 0) {
        s->saved = MAX(s->saved, written);
    }
    return ret;
}

static int coroutine_fn test_co_pwritev(BlockDriverState *bs, int64_t offset,
                                        int64_t bytes, QEMUIOVector *qiov,
                                        BdrvRequestFlags flags)
{
    BDRVTestState *s = bs->opaque;

    s->written += bytes;
    s->behind_most = MAX(s->behind_most, s->written - s->saved);
    write_out_wrote(&s->write_out, offset, bytes);
    return 0;
}

static int coroutine_fn test_co_flush_to_disk(BlockDriverState *bs)
{
    BDRVTestState *s = bs->opaque;

    return write_out_flush(&s->write_out);
}

static void coroutine_fn test_co_wait_write_out(BlockDriverState *bs)
{
    BDRVTestState *s = bs->opaque;

    write_out_wait(&s->write_out);
}

static int64_t coroutine_fn test_co_getlength(BlockDriverState *bs)
{
    return 1 * TiB;
}

static void test_close(BlockDriverState *bs)
{
    BDRVTestState *s = bs->opaque;

    write_out_destroy(&s->write_out);
}

static BlockDriver bdrv_test = {
    .format_name            = "test",
    .instance_size          = sizeof(BDRVTestState),
    .bdrv_close             = test_close,
    .bdrv_co_pwritev        = test_co_pwritev,
    .bdrv_co_flush_to_disk  = test_co_flush_to_disk,
    .bdrv_co_wait_write_out = test_co_wait_write_out,
    .bdrv_co_getlength      = test_co_getlength,
};

static BlockBackend *test_open(int flags, int64_t flush_ns, BDRVTestState **s)
{
    BlockBackend *blk = blk_new(qemu_get_aio_context(),
                                BLK_PERM_ALL, BLK_PERM_ALL);
    BlockDriverState *bs = bdrv_new_open_driver(&bdrv_test, "file",
                                                BDRV_O_RDWR | flags,
                                                &error_abort);

    *s = bs->opaque;
    (*s)->flush_ns = flush_ns;
    write_out_init(&(*s)->write_out, bs, test_flush_file);
    blk_insert_bs(blk, bs, &error_abort);
    bdrv_unref(bs);
    return blk;
}

typedef struct Writer {
    BlockBackend *blk;
    size_t size;
    int64_t step;   /* from where a write is to where the next is */
    int64_t offset; /* of the next write */
    int count;      /* writes left to send, shared by the writers */
    int writers;    /* that have not ended */
} Writer;

static void coroutine_fn writer_entry(void *opaque)
{
    Writer *w = opaque;
    g_autofree void *buf = g_malloc0(w->size);

    while (w->count > 0) {
        int64_t offset = w->offset;

        w->count--;
        w->offset += w->step;
        g_assert_cmpint(blk_co_pwrite(w->blk, offset, w->size, buf, 0), ==, 0);
    }
    w->writers--;
}

static void writers_start(Writer *w)
{
    for (int i = w->writers; i > 0; i--) {
        aio_co_enter(qemu_get_aio_context(),
                     qemu_coroutine_create(writer_entry, w));
    }
}

static void writers_wait(Writer *w)
{
    while (w->writers > 0) {
        aio_poll(qemu_get_aio_context(), true);
    }
}

static void write_all(BlockBackend *blk, size_t size, int64_t step, int count)
{
    Writer w = {
        .blk = blk, .size = size, .step = step, .count = count, .writers = 8,
    };

    writers_start(&w);
    writers_wait(&w);
}

/* Without a flush of the guest's, the file is never far behind its writes. */
static void test_bounded(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 600 * MS, &s);

    write_all(blk, 1 * MiB, 1 * MiB, 256);
    g_assert_cmpuint(s->flushes, >=, 2);
    g_assert_cmpuint(s->behind_most, >=, 64 * MiB);
    g_assert_cmpuint(s->behind_most, <=, 64 * MiB + 8 * MiB);
    blk_unref(blk);
}

/*
 * A hard disk moves its head for each write that is far from the one before,
 * however small: few may wait. Small writes in a row are no such.
 */
static void test_small(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 600 * MS, &s);

    write_all(blk, 4 * KiB, 16 * MiB, 512);
    g_assert_cmpuint(s->behind_most, >=, 256 * 4 * KiB);
    g_assert_cmpuint(s->behind_most, <=, (256 + 8) * 4 * KiB);
    blk_unref(blk);

    blk = test_open(0, 0, &s);
    write_all(blk, 4 * KiB, 4 * KiB, 4096);
    g_assert_cmpint(s->flushes, ==, 0);
    blk_unref(blk);
}

/*
 * A hard disk is quick with small writes in a row. That does not let more wait
 * of those all over the file, each of which takes it some 8 ms.
 */
static void test_row_then_far(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 10 * MS, &s);

    write_all(blk, 4 * KiB, 4 * KiB, 128 * KiB);
    blk_drain(blk);
    g_assert_cmpint(blk_flush(blk), ==, 0);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_BYTES].limit, ==, 256 * MiB);

    s->flush_ns = 1024 * MS;
    s->behind_most = 0;
    write_all(blk, 4 * KiB, 16 * MiB, 512);
    g_assert_cmpuint(s->behind_most, <=, (256 + 8) * 4 * KiB);
    s->flush_ns = 0;
    blk_unref(blk);
}

/* The slower the drive, the less may wait for it. */
static void test_slow(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 2100 * MS, &s);

    write_all(blk, 1 * MiB, 1 * MiB, 32);
    blk_drain(blk);
    g_assert_cmpint(s->flushes, ==, 1);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_BYTES].limit, <=, 24 * MiB);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_SEEKS].limit, ==, 256);

    s->flush_ns = 0;
    blk_unref(blk);
}

/* A fast drive's writes hardly wait: the limit grows. */
static void test_fast(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 0, &s);

    write_all(blk, 1 * MiB, 1 * MiB, 2048);
    blk_drain(blk);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_BYTES].limit, ==, 256 * MiB);
    blk_unref(blk);
}

/*
 * The two limits grow apart: a drive that is quick with a few small writes has
 * said nothing of many bytes, nor the other way round.
 */
static void test_fast_one(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 0, &s);

    write_all(blk, 4 * KiB, 16 * MiB, 4096);
    blk_drain(blk);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_BYTES].limit, ==, 64 * MiB);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_SEEKS].limit, ==, 16 * KiB);
    blk_unref(blk);

    blk = test_open(0, 0, &s);
    write_all(blk, 1 * MiB, 1 * MiB, 1024);
    blk_drain(blk);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_BYTES].limit, ==, 256 * MiB);
    g_assert_cmpuint(s->write_out.count[WRITE_OUT_SEEKS].limit, ==, 256);
    blk_unref(blk);
}

static void coroutine_fn flush_entry(void *opaque)
{
    Writer *w = opaque;

    g_assert_cmpint(blk_co_flush(w->blk), ==, 0);
    w->writers--;
}

/*
 * A round beside a flush of the guest's can end at once as that does its work.
 * This says nothing of the drive: the limit does not grow. One that takes long
 * lowers it all the same, or a guest that flushes all the time would have the
 * limit stay too high.
 */
static void test_beside_flush(void)
{
    static const struct {
        int64_t round_ns;
        uint64_t least, most;
    } cases[] = {
        { 0, 64 * MiB, 64 * MiB },
        { 2100 * MS, 4 * MiB, 24 * MiB },
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        BDRVTestState *s;
        BlockBackend *blk = test_open(0, cases[i].round_ns + 600 * MS, &s);
        WriteOutCount *bytes = &s->write_out.count[WRITE_OUT_BYTES];
        Writer w = { .blk = blk, .writers = 1 };

        write_all(blk, 1 * MiB, 1 * MiB, 16);
        aio_co_enter(qemu_get_aio_context(),
                     qemu_coroutine_create(flush_entry, &w));
        g_assert_cmpint(s->write_out.flushing, ==, 1);

        s->flush_ns = cases[i].round_ns;
        write_all(blk, 1 * MiB, 1 * MiB, 16);
        while (s->write_out.running) {
            aio_poll(qemu_get_aio_context(), true);
        }
        g_assert_cmpint(s->flushes, ==, 1);
        g_assert_cmpint(s->write_out.flushing, ==, 1);
        g_assert_cmpuint(bytes->limit, >=, cases[i].least);
        g_assert_cmpuint(bytes->limit, <=, cases[i].most);

        writers_wait(&w);
        blk_unref(blk);
    }
}

/* The host tells of a failed write once, to a round: the next flush has it. */
static void test_error(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 10 * MS, &s);

    s->flush_ret = -EIO;
    write_all(blk, 1 * MiB, 1 * MiB, 200);
    blk_drain(blk);
    g_assert_cmpint(s->flushes, ==, 1);
    g_assert_cmpint(blk_flush(blk), ==, -EIO);
    g_assert_cmpint(s->flushes, ==, 1);
    g_assert_cmpint(blk_flush(blk), ==, 0);
    g_assert_cmpint(s->flushes, ==, 2);
    blk_unref(blk);
}

/* A drain ends with the round that runs, and starts no other. */
static void test_drain(void)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(0, 600 * MS, &s);
    Writer w = {
        .blk = blk, .size = 1 * MiB, .step = 1 * MiB, .count = 1000,
        .writers = 8,
    };
    int64_t start;

    writers_start(&w);
    while (qemu_co_queue_empty(&s->write_out.held)) {
        aio_poll(qemu_get_aio_context(), true);
    }
    g_assert_true(s->write_out.running);

    start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    bdrv_drained_begin(blk_bs(blk));
    g_assert_cmpint(qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - start, <,
                    1000 * MS);
    g_assert_false(s->write_out.running);
    g_assert_true(qemu_co_queue_empty(&s->write_out.held));
    g_assert_cmpint(w.count, >, 0);

    w.count = 0;
    bdrv_drained_end(blk_bs(blk));
    writers_wait(&w);
    blk_unref(blk);
}

/*
 * With cache=unsafe no flush waits for the drive, and with cache=none the drive
 * has all that was written.
 */
static void test_off(const void *opaque)
{
    BDRVTestState *s;
    BlockBackend *blk = test_open(GPOINTER_TO_INT(opaque), 0, &s);

    write_all(blk, 1 * MiB, 1 * MiB, 256);
    g_assert_cmpint(s->flushes, ==, 0);
    blk_unref(blk);
}

int main(int argc, char **argv)
{
    bdrv_init();
    qemu_init_main_loop(&error_abort);

    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/write-out/bounded", test_bounded);
    g_test_add_func("/write-out/small", test_small);
    g_test_add_func("/write-out/row-then-far", test_row_then_far);
    g_test_add_func("/write-out/slow", test_slow);
    g_test_add_func("/write-out/fast", test_fast);
    g_test_add_func("/write-out/fast-one", test_fast_one);
    g_test_add_func("/write-out/beside-flush", test_beside_flush);
    g_test_add_func("/write-out/error", test_error);
    g_test_add_func("/write-out/drain", test_drain);
    g_test_add_data_func("/write-out/unsafe", GINT_TO_POINTER(BDRV_O_NO_FLUSH),
                         test_off);
    g_test_add_data_func("/write-out/none", GINT_TO_POINTER(BDRV_O_NOCACHE),
                         test_off);
    return g_test_run();
}
