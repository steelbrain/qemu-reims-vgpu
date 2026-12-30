/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * BlockAcctStats latency histogram locking regression test
 *
 * Copyright (c) 2026 Virtuozzo International GmbH.
 *
 * Regression test for missing stats->lock in
 * block_latency_histogram_set()/block_latency_histograms_clear(),
 * racing block_account_one_io() reading the same fields from an
 * iothread. Aborts reliably before the fix, passes after it.
 */

#include "qemu/osdep.h"
#include "block/block.h"
#include "block/accounting.h"
#include "system/block-backend.h"
#include "system/block-backend-io.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"

#define RACE_DURATION_MS 2000
#define NUM_READER_THREADS 8

static bool stop_workers;

/*
 * Different bin counts, so the writer's g_free()/g_new() churn can be
 * caught mid-update. Values are small enough (nanoseconds) that plain
 * back-to-back start/done calls exercise every bin without sleeping.
 */
static uint64List boundaries_a[] = {
    { .next = &boundaries_a[1], .value = 1000 },
    { .next = &boundaries_a[2], .value = 5000 },
    { .next = NULL,             .value = 50000 },
};

static uint64List boundaries_b[] = {
    { .next = &boundaries_b[1], .value = 800 },
    { .next = &boundaries_b[2], .value = 3000 },
    { .next = &boundaries_b[3], .value = 20000 },
    { .next = NULL,             .value = 200000 },
};

static void *writer_thread(void *opaque)
{
    BlockAcctStats *stats = opaque;

    while (!qatomic_read(&stop_workers)) {
        block_latency_histogram_set(stats, BLOCK_ACCT_READ, boundaries_a);
        block_latency_histogram_set(stats, BLOCK_ACCT_READ, boundaries_b);
        block_latency_histograms_clear(stats);
    }

    return NULL;
}

static void *reader_thread(void *opaque)
{
    BlockAcctStats *stats = opaque;

    while (!qatomic_read(&stop_workers)) {
        BlockAcctCookie cookie;

        block_acct_start(stats, &cookie, 4096, BLOCK_ACCT_READ);
        block_acct_done(stats, &cookie);
    }

    return NULL;
}

static void test_latency_histogram_race(void)
{
    BlockBackend *blk = blk_new(qemu_get_aio_context(),
                                BLK_PERM_ALL, BLK_PERM_ALL);
    BlockAcctStats *stats = blk_get_stats(blk);
    QemuThread writer, readers[NUM_READER_THREADS];
    int i;

    /* Histogram has to be enabled (bins != NULL) before racing it. */
    g_assert(block_latency_histogram_set(stats, BLOCK_ACCT_READ,
                                         boundaries_a) == 0);

    stop_workers = false;
    qemu_thread_create(&writer, "hist-writer", writer_thread, stats,
                       QEMU_THREAD_JOINABLE);
    for (i = 0; i < NUM_READER_THREADS; i++) {
        qemu_thread_create(&readers[i], "hist-reader", reader_thread, stats,
                           QEMU_THREAD_JOINABLE);
    }

    g_usleep(RACE_DURATION_MS * 1000);
    qatomic_set(&stop_workers, true);

    qemu_thread_join(&writer);
    for (i = 0; i < NUM_READER_THREADS; i++) {
        qemu_thread_join(&readers[i]);
    }

    blk_unref(blk);
}

/* A drive that takes @latency_ms for each request, under the name "slow" */
static BlockBackend *drive_new(int latency_ms)
{
    QDict *options = qdict_new();
    BlockBackend *blk;

    qdict_put_str(options, "driver", "null-co");
    qdict_put_int(options, "size", 16 * MiB);
    qdict_put_int(options, "latency-ns", latency_ms * (int64_t)SCALE_MS);
    blk = blk_new_open(NULL, NULL, options, BDRV_O_RDWR, &error_abort);
    monitor_add_blk(blk, "slow", &error_abort);
    return blk;
}

static void drive_free(BlockBackend *blk)
{
    monitor_remove_blk(blk);
    blk_unref(blk);
}

/* A request of the guest's, as a device counts it */
static void guest_request(BlockBackend *blk, enum BlockAcctType type,
                          int64_t bytes)
{
    static uint8_t buf[MiB];
    BlockAcctCookie cookie;
    int ret;

    g_assert_cmpint(bytes, <=, sizeof(buf));
    block_acct_start(blk_get_stats(blk), &cookie, bytes, type);
    switch (type) {
    case BLOCK_ACCT_READ:
        ret = blk_pread(blk, 0, bytes, buf, 0);
        break;
    case BLOCK_ACCT_WRITE:
        ret = blk_pwrite(blk, 0, bytes, buf, 0);
        break;
    case BLOCK_ACCT_FLUSH:
        ret = blk_flush(blk);
        break;
    default:
        g_assert_not_reached();
    }
    g_assert_cmpint(ret, ==, 0);
    block_acct_done(blk_get_stats(blk), &cookie);
}

/* A request that took @ms, without the wait for it */
static void took(BlockBackend *blk, enum BlockAcctType type, int64_t bytes,
                 int ms)
{
    BlockAcctCookie cookie;

    block_acct_start(blk_get_stats(blk), &cookie, bytes, type);
    cookie.start_time_ns -= ms * (int64_t)SCALE_MS;
    block_acct_done(blk_get_stats(blk), &cookie);
}

static void assert_line(BlockBackend *blk, const char *pattern)
{
    g_autofree char *line = block_acct_take_slow(blk_get_stats(blk));

    g_assert_nonnull(line);
    if (!g_pattern_match_simple(pattern, line)) {
        g_error("\"%s\" is not like \"%s\"", line, pattern);
    }
}

static void test_slow_drive(void)
{
    BlockBackend *blk = drive_new(BLOCK_ACCT_SLOW_NS / SCALE_MS + 20);

    guest_request(blk, BLOCK_ACCT_READ, 4 * KiB);
    guest_request(blk, BLOCK_ACCT_WRITE, MiB);
    guest_request(blk, BLOCK_ACCT_FLUSH, 0);
    assert_line(blk, "disk 'slow' was slow: a flush took ??? ms; "
                     "a write took ??? ms (1024 KiB); "
                     "a read took ??? ms (4 KiB)");
    g_assert_null(block_acct_take_slow(blk_get_stats(blk)));
    drive_free(blk);
}

static void test_slow_counts(void)
{
    BlockBackend *blk = drive_new(0);

    took(blk, BLOCK_ACCT_FLUSH, 0, 150);
    took(blk, BLOCK_ACCT_FLUSH, 0, 2000);
    took(blk, BLOCK_ACCT_FLUSH, 0, 300);
    took(blk, BLOCK_ACCT_WRITE, 512, 700);
    /* A TRIM takes as long as it takes. */
    took(blk, BLOCK_ACCT_UNMAP, MiB, 9000);
    assert_line(blk, "disk 'slow' was slow: 3 flushes took 100 ms or more, "
                     "the longest 200? ms; a write took 70? ms (1 KiB)");
    drive_free(blk);
}

static void test_healthy_drive(void)
{
    BlockBackend *blk = drive_new(0);
    BlockAcctStats *stats = blk_get_stats(blk);

    for (int i = 0; i < 100; i++) {
        took(blk, BLOCK_ACCT_WRITE, 4 * KiB, 50);
        took(blk, BLOCK_ACCT_FLUSH, 0, 50);
    }
    g_assert_false(stats->slow_timer_armed);
    g_assert_false(timer_pending(&stats->slow_timer));
    g_assert_null(block_acct_take_slow(stats));
    drive_free(blk);
}

/* The log's lines: one at once, and one for all that came until its time */
static void test_slow_lines(void)
{
    BlockBackend *blk;
    BlockAcctStats *stats;

    if (!g_test_subprocess()) {
        g_test_trap_subprocess(NULL, 0, 0);
        g_test_trap_assert_passed();
        g_test_trap_assert_stderr("*disk 'slow' was slow: a flush took 15? ms\n"
                                  "*disk 'slow' was slow: 40 writes took 100 "
                                  "ms or more, the longest 20? ms (4 KiB)\n");
        g_test_trap_assert_stderr_unmatched("*slow*slow*slow*slow*slow*");
        return;
    }

    blk = drive_new(0);
    stats = blk_get_stats(blk);
    took(blk, BLOCK_ACCT_FLUSH, 0, 150);
    main_loop_wait(true);

    for (int i = 0; i < 40; i++) {
        took(blk, BLOCK_ACCT_WRITE, 4 * KiB, i ? 120 : 200);
        main_loop_wait(true);
    }
    g_assert_cmpint(timer_expire_time_ns(&stats->slow_timer) -
                    qemu_clock_get_ns(QEMU_CLOCK_REALTIME), >,
                    BLOCK_ACCT_TELL_NS / 2);

    /* Its time comes, and then once more with nothing to tell. */
    timer_mod(&stats->slow_timer, 0);
    main_loop_wait(true);
    g_assert_true(stats->slow_timer_armed);
    timer_mod(&stats->slow_timer, 0);
    main_loop_wait(true);
    g_assert_false(stats->slow_timer_armed);
    drive_free(blk);
}

int main(int argc, char **argv)
{
    bdrv_init();
    qemu_init_main_loop(&error_abort);

    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/block-accounting/latency_histogram_race",
                    test_latency_histogram_race);
    g_test_add_func("/block-accounting/slow_drive", test_slow_drive);
    g_test_add_func("/block-accounting/slow_counts", test_slow_counts);
    g_test_add_func("/block-accounting/healthy_drive", test_healthy_drive);
    g_test_add_func("/block-accounting/slow_lines", test_slow_lines);

    return g_test_run();
}
