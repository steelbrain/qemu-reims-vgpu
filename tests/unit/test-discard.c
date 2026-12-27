/*
 * Tests of a guest's discards of a qcow2 image on a host whose drive is busy
 *
 * fdatasync() and fallocate() are this file's own: no flush of the image's file
 * ends while a test holds them, and a hole takes a random time.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/syscall.h>
#include "block/block.h"
#include "block/block_int.h"
#include "block/snapshot.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qobject/qdict.h"

#define SECOND  NANOSECONDS_PER_SECOND

/* The host's file system */
static struct {
    QemuMutex lock;
    QemuCond cond;
    bool syncs_held;    /* no flush ends before this is false again */
    unsigned syncs;     /* the flushes so far */
} host;

int fdatasync(int fd)
{
    WITH_QEMU_LOCK_GUARD(&host.lock) {
        host.syncs++;
        while (host.syncs_held) {
            qemu_cond_wait(&host.cond, &host.lock);
        }
    }
    return syscall(SYS_fdatasync, fd);
}

int fallocate(int fd, int mode, off_t at, off_t n)
{
    if (mode & FALLOC_FL_PUNCH_HOLE) {
        g_usleep(g_random_int_range(0, 2000));
    }
    return syscall(SYS_fallocate, fd, mode, at, n);
}

/* From here on no flush of the image's file ends. */
static unsigned host_hold_syncs(void)
{
    QEMU_LOCK_GUARD(&host.lock);
    host.syncs_held = true;
    return host.syncs;
}

/* The flushes so far, which end from here on */
static unsigned host_let_syncs(void)
{
    QEMU_LOCK_GUARD(&host.lock);
    host.syncs_held = false;
    qemu_cond_broadcast(&host.cond);
    return host.syncs;
}

static int64_t now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
}

static void turn(void)
{
    if (!aio_poll(qemu_get_aio_context(), false)) {
        g_usleep(100);
    }
}

/* One request, and its answer */
typedef struct Request {
    bool done;
    int ret;
} Request;

static void request_done(void *opaque, int ret)
{
    Request *r = opaque;

    r->ret = ret;
    r->done = true;
}

/* The guest has its answer in a time that is short to it. */
static void answered(Request *r)
{
    int64_t end = now() + 10 * SECOND;

    while (!r->done) {
        g_assert_cmpint(now(), <, end);
        turn();
    }
    g_assert_cmpint(r->ret, ==, 0);
}

static void trim(BlockBackend *blk, int64_t offset, int64_t bytes)
{
    Request r = {};

    blk_aio_pdiscard(blk, offset, bytes, request_done, &r);
    answered(&r);
}

static void flush(BlockBackend *blk)
{
    Request r = {};

    blk_aio_flush(blk, request_done, &r);
    answered(&r);
}

typedef struct Transfer {
    Request r;
    QEMUIOVector qiov;
} Transfer;

static void send_transfer(BlockBackend *blk, Transfer *t, bool write,
                          int64_t offset, int64_t bytes, void *buf)
{
    *t = (Transfer) {};
    qemu_iovec_init_buf(&t->qiov, buf, bytes);
    if (write) {
        blk_aio_pwritev(blk, offset, &t->qiov, 0, request_done, &t->r);
    } else {
        blk_aio_preadv(blk, offset, &t->qiov, 0, request_done, &t->r);
    }
}

static void write_byte(BlockBackend *blk, int64_t offset, int64_t bytes, int c)
{
    g_autofree uint8_t *buf = g_malloc(bytes);
    Transfer t;

    memset(buf, c, bytes);
    send_transfer(blk, &t, true, offset, bytes, buf);
    answered(&t.r);
}

static void reads_as(BlockBackend *blk, int64_t offset, int64_t bytes, int c)
{
    g_autofree uint8_t *buf = g_malloc(bytes);
    Transfer t;

    send_transfer(blk, &t, false, offset, bytes, buf);
    answered(&t.r);
    for (int64_t i = 0; i < bytes; i++) {
        if (buf[i] != c) {
            g_test_message("byte %" PRId64 " is %d, not %d", offset + i,
                           buf[i], c);
            g_assert_not_reached();
        }
    }
}

typedef struct Image {
    bool no_unref;
    char *path;
    BlockBackend *blk;
} Image;

static void image_open(Image *im)
{
    QDict *options = qdict_new();

    qdict_put_str(options, "driver", "qcow2");
    if (im->no_unref) {
        qdict_put_str(options, "discard-no-unref", "on");
    }
    qdict_put_str(options, "file.driver", "file");
    qdict_put_str(options, "file.filename", im->path);
    im->blk = blk_new_open(NULL, NULL, options,
                           BDRV_O_RDWR | BDRV_O_RESIZE | BDRV_O_UNMAP,
                           &error_abort);
}

static void image_make(Image *im, bool no_unref, int64_t size, int cluster)
{
    g_autofree char *options = g_strdup_printf("cluster_size=%d", cluster);
    int fd = g_file_open_tmp("test-discard.XXXXXX", &im->path, NULL);

    im->no_unref = no_unref;

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    bdrv_img_create(im->path, "qcow2", NULL, NULL, options, size,
                    BDRV_O_RDWR, true, &error_abort);
    image_open(im);
}

static void image_close(Image *im)
{
    blk_unref(im->blk);
    im->blk = NULL;
}

static void image_end(Image *im)
{
    if (im->blk) {
        image_close(im);
    }
    unlink(im->path);
    g_free(im->path);
}

static void image_is_clean(BlockBackend *blk, bool after_kill)
{
    BdrvCheckResult result = {};

    g_assert_cmpint(bdrv_check(blk_bs(blk), &result, 0), ==, 0);
    g_assert_cmpint(result.corruptions, ==, 0);
    g_assert_cmpint(result.check_errors, ==, 0);
    /* A kill leaves the clusters that were replaced and not yet freed. */
    if (!after_kill) {
        g_assert_cmpint(result.leaks, ==, 0);
    }
}

/*
 * A new disk, or one over a backing file, has no L2 table for most of its
 * length. A guest that trims all of it, as macOS does as it starts, has no
 * table made, and so waits for no flush of the image's file. Where the backing
 * file has data, the trimmed range reads as zeros all the same.
 */
static void test_no_table(const void *opaque)
{
    bool backed = GPOINTER_TO_INT(opaque);
    Image im, base;
    unsigned syncs;

    image_make(&im, true, 64 * GiB, 64 * KiB);
    if (backed) {
        base = im;
        write_byte(base.blk, 8 * GiB, 1 * MiB, 9);
        write_byte(base.blk, 9 * GiB, 1 * MiB, 9);
        image_close(&base);
        image_make(&im, true, 64 * GiB, 64 * KiB);
        image_close(&im);
        bdrv_img_create(im.path, "qcow2", base.path, "qcow2", NULL, 64 * GiB,
                        BDRV_O_RDWR, true, &error_abort);
        image_open(&im);
    }
    write_byte(im.blk, 0, 1 * MiB, 1);
    flush(im.blk);

    syncs = host_hold_syncs();
    for (int i = 1; i < 64; i++) {
        if (i != 8 && i != 9) {
            trim(im.blk, i * GiB, 1 * GiB);
        }
    }
    trim(im.blk, 512 * KiB, 1 * GiB);
    write_byte(im.blk, 2 * MiB, 1 * MiB, 2);
    g_assert_cmpint(host_let_syncs(), ==, syncs);

    /* NVMe's DLFEAT promises zeros after a trim: the base has data here. */
    trim(im.blk, 8 * GiB, 1 * GiB);
    g_assert_cmpint(blk_pwrite_zeroes(im.blk, 9 * GiB, 1 * GiB,
                                      BDRV_REQ_MAY_UNMAP), ==, 0);

    image_close(&im);
    image_open(&im);
    image_is_clean(im.blk, false);
    reads_as(im.blk, 0, 512 * KiB, 1);
    reads_as(im.blk, 512 * KiB, 512 * KiB, 0);
    reads_as(im.blk, 2 * MiB, 1 * MiB, 2);
    reads_as(im.blk, 8 * GiB, 1 * MiB, 0);
    reads_as(im.blk, 9 * GiB, 1 * MiB, 0);
    write_byte(im.blk, 8 * GiB + 5000, 10, 3);
    reads_as(im.blk, 8 * GiB, 5000, 0);
    reads_as(im.blk, 8 * GiB + 5000, 10, 3);
    image_end(&im);
    if (backed) {
        base.blk = NULL;
        image_end(&base);
    }
}

/*
 * A snapshot shares the disk's L2 tables. What was free before it is trimmed
 * again without a copy of a table, and so without a flush. Data that is trimmed
 * reads as zeros on the disk, and stays in the snapshot.
 */
static void test_shared_table(const void *opaque)
{
    QEMUSnapshotInfo sn = { .name = "kept" };
    unsigned syncs;
    Image im;

    image_make(&im, GPOINTER_TO_INT(opaque), 1 * GiB, 64 * KiB);
    write_byte(im.blk, 0, 4 * MiB, 1);
    trim(im.blk, 1 * MiB, 1 * MiB);
    flush(im.blk);
    bdrv_drain_all_begin();
    g_assert_cmpint(bdrv_snapshot_create(blk_bs(im.blk), &sn), ==, 0);
    bdrv_drain_all_end();

    syncs = host_hold_syncs();
    for (int i = 0; i < 3; i++) {
        trim(im.blk, 1 * MiB, 1 * MiB);
        trim(im.blk, 4 * MiB, 1 * GiB - 4 * MiB);
    }
    g_assert_cmpint(host_let_syncs(), ==, syncs);

    trim(im.blk, 1 * MiB, 2 * MiB);
    write_byte(im.blk, 1 * MiB, 64 * KiB, 5);
    image_close(&im);
    image_open(&im);
    image_is_clean(im.blk, false);
    reads_as(im.blk, 0, 1 * MiB, 1);
    reads_as(im.blk, 1 * MiB, 64 * KiB, 5);
    reads_as(im.blk, 1 * MiB + 64 * KiB, 2 * MiB - 64 * KiB, 0);
    reads_as(im.blk, 3 * MiB, 1 * MiB, 1);

    bdrv_drain_all_begin();
    g_assert_cmpint(bdrv_snapshot_goto(blk_bs(im.blk), "1", &error_abort),
                    ==, 0);
    bdrv_drain_all_end();
    reads_as(im.blk, 0, 1 * MiB, 1);
    reads_as(im.blk, 1 * MiB, 1 * MiB, 0);
    reads_as(im.blk, 2 * MiB, 2 * MiB, 1);
    image_is_clean(im.blk, false);
    image_end(&im);
}

/*
 * Guests that write, trim, zero and read at random on a host that takes a
 * random time for a hole, each in its own part of the disk, against what the
 * disk must hold. Between their turns the disk is snapshotted, resized, or
 * looked at as it would be after QEMU was killed.
 */
#define PART    (2 * MiB)
#define PARTS   4
#define DISK    (PARTS * PART)

typedef struct Guest {
    Image *im;
    uint8_t *must;
    int cluster;
    int64_t part;
    int left;
    int *running;
} Guest;

static void coroutine_fn guest_turns(void *opaque)
{
    Guest *g = opaque;
    BlockBackend *blk = g->im->blk;
    g_autofree uint8_t *buf = g_malloc(PART);

    while (g->left--) {
        int64_t unit = g_random_boolean() ? 4 * KiB :
                       g_random_boolean() ? 64 * KiB : 1;
        int64_t from = g_random_int_range(0, PART / unit) * unit;
        int64_t bytes = MIN(PART - from,
                            g_random_int_range(1, 40) *
                            (unit == 1 ? 300 : unit));
        int64_t at = g->part + from;
        uint8_t *must = g->must + at;
        int64_t end;

        switch (g_random_int_range(0, 10)) {
        case 0: case 1: case 2:
            memset(buf, g_random_int_range(1, 256), bytes);
            g_assert_cmpint(blk_co_pwrite(blk, at, bytes, buf, 0), ==, 0);
            memcpy(must, buf, bytes);
            break;
        case 3: case 4: case 5:
            g_assert_cmpint(blk_co_pdiscard(blk, at, bytes, 0), ==, 0);
            /* A cluster that is not covered whole keeps its data. */
            end = ROUND_DOWN(at + bytes, g->cluster);
            at = ROUND_UP(at, g->cluster);
            must = g->must + at;
            bytes = MAX(end - at, 0);
            memset(must, 0, bytes);
            break;
        case 6:
            g_assert_cmpint(blk_co_pwrite_zeroes(blk, at, bytes,
                                                 g_random_boolean() ?
                                                 BDRV_REQ_MAY_UNMAP : 0),
                            ==, 0);
            memset(must, 0, bytes);
            break;
        default:
            g_assert_cmpint(blk_co_pread(blk, at, bytes, buf, 0), ==, 0);
            g_assert(!memcmp(buf, must, bytes));
        }
        if (!g_random_int_range(0, 50)) {
            g_assert_cmpint(blk_co_flush(blk), ==, 0);
        }
    }
    --*g->running;
}

static void disk_holds(BlockBackend *blk, const uint8_t *must)
{
    g_autofree uint8_t *buf = g_malloc(DISK);

    g_assert_cmpint(blk_pread(blk, 0, DISK, buf, 0), ==, 0);
    g_assert(!memcmp(buf, must, DISK));
}

/* What a kill of QEMU would leave: the file as it is */
static void killed_holds(Image *im, const uint8_t *must)
{
    g_autofree char *data = NULL;
    Image killed = *im;
    gsize size;
    int fd;

    g_assert_cmpint(blk_flush(im->blk), ==, 0);
    g_assert_true(g_file_get_contents(im->path, &data, &size, NULL));
    fd = g_file_open_tmp("test-discard.XXXXXX", &killed.path, NULL);
    g_assert_cmpint(write(fd, data, size), ==, size);
    close(fd);
    image_open(&killed);
    image_is_clean(killed.blk, true);
    disk_holds(killed.blk, must);
    image_end(&killed);
}

/*
 * A disk that came with its first half compressed, as a downloaded image can.
 * Nothing QEMU runs for a guest compresses, so the image is opened again.
 */
static void compress_half(Image *im, uint8_t *must, int cluster)
{
    for (int64_t at = 0; at < DISK / 2; at += cluster) {
        /* Of a size of its own, so that some share a host cluster */
        int random = g_random_int_range(0, cluster * 3 / 4);

        memset(must + at, 1 + at / cluster, cluster);
        for (int i = 0; i < random; i++) {
            must[at + i] = g_random_int_range(0, 256);
        }
        g_assert_cmpint(blk_pwrite_compressed(im->blk, at, cluster, must + at),
                        ==, 0);
    }
    image_close(im);
    image_open(im);
}

typedef struct RandomCase {
    int cluster;
    bool no_unref;
    bool snapshots;
} RandomCase;

static void test_random(const void *opaque)
{
    const RandomCase *c = opaque;
    g_autofree uint8_t *must = g_malloc0(DISK);
    g_autofree uint8_t *kept = NULL;
    Image im;

    image_make(&im, c->no_unref, DISK, c->cluster);
    compress_half(&im, must, c->cluster);
    for (int round = 0; round < 40; round++) {
        Guest guests[PARTS];
        int running = PARTS;

        for (int i = 0; i < PARTS; i++) {
            guests[i] = (Guest) {
                .im = &im, .must = must, .cluster = c->cluster,
                .part = i * PART, .left = 60, .running = &running,
            };
            qemu_coroutine_enter(qemu_coroutine_create(guest_turns,
                                                       &guests[i]));
        }
        while (running) {
            aio_poll(qemu_get_aio_context(), true);
        }

        switch (g_random_int_range(0, 6)) {
        case 0:
            killed_holds(&im, must);
            break;
        case 1:
            image_close(&im);
            image_open(&im);
            break;
        case 2:
            g_assert_cmpint(blk_truncate(im.blk, DISK - PART / 2 - 512, true,
                                         PREALLOC_MODE_OFF, 0, NULL), ==, 0);
            g_assert_cmpint(blk_truncate(im.blk, DISK, true,
                                         PREALLOC_MODE_OFF,
                                         BDRV_REQ_ZERO_WRITE, NULL), ==, 0);
            memset(must + DISK - PART / 2 - 512, 0, PART / 2 + 512);
            break;
        case 3:
            if (c->snapshots && !kept) {
                QEMUSnapshotInfo sn = { .name = "kept" };

                bdrv_drain_all_begin();
                g_assert_cmpint(bdrv_snapshot_create(blk_bs(im.blk), &sn),
                                ==, 0);
                bdrv_drain_all_end();
                kept = g_memdup2(must, DISK);
            }
            break;
        case 4:
            if (kept) {
                bdrv_drain_all_begin();
                if (g_random_boolean()) {
                    g_assert_cmpint(bdrv_snapshot_goto(blk_bs(im.blk), "1",
                                                       &error_abort), ==, 0);
                    memcpy(must, kept, DISK);
                }
                bdrv_graph_rdlock_main_loop();
                g_assert_cmpint(bdrv_snapshot_delete(blk_bs(im.blk), NULL,
                                                     "kept", &error_abort),
                                ==, 0);
                bdrv_graph_rdunlock_main_loop();
                bdrv_drain_all_end();
                g_clear_pointer(&kept, g_free);
            }
            break;
        default:
            break;
        }
        disk_holds(im.blk, must);
    }
    image_close(&im);
    image_open(&im);
    image_is_clean(im.blk, false);
    disk_holds(im.blk, must);
    image_end(&im);
}

int main(int argc, char **argv)
{
    static const RandomCase kept = { 64 * KiB, true }, freed = { 64 * KiB },
                            snapshots = { 64 * KiB, true, true },
                            tables = { 4 * KiB, true, true };

    qemu_mutex_init(&host.lock);
    qemu_cond_init(&host.cond);
    bdrv_init();
    qemu_init_main_loop(&error_abort);

    g_test_init(&argc, &argv, NULL);
    g_test_add_data_func("/discard/no-table/new",
                         GINT_TO_POINTER(false), test_no_table);
    g_test_add_data_func("/discard/no-table/backed",
                         GINT_TO_POINTER(true), test_no_table);
    g_test_add_data_func("/discard/shared-table/no-unref",
                         GINT_TO_POINTER(true), test_shared_table);
    g_test_add_data_func("/discard/shared-table/unref",
                         GINT_TO_POINTER(false), test_shared_table);
    g_test_add_data_func("/discard/random/no-unref", &kept, test_random);
    g_test_add_data_func("/discard/random/unref", &freed, test_random);
    g_test_add_data_func("/discard/random/snapshots", &snapshots,
                         test_random);
    g_test_add_data_func("/discard/random/tables", &tables, test_random);
    return g_test_run();
}
