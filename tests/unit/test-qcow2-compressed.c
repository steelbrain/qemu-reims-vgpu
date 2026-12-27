/*
 * Tests of qcow2's compressed clusters
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "block/block.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qobject/qdict.h"

#define CLUSTER (64 * KiB)

static void write_byte(BlockBackend *blk, int cluster, int c, bool compressed)
{
    g_autofree uint8_t *buf = g_malloc(CLUSTER);
    int64_t offset = cluster * CLUSTER;

    memset(buf, c, CLUSTER);
    if (compressed) {
        g_assert_cmpint(blk_pwrite_compressed(blk, offset, CLUSTER, buf),
                        ==, 0);
    } else {
        g_assert_cmpint(blk_pwrite(blk, offset, CLUSTER, buf, 0), ==, 0);
    }
}

static void reads_as(BlockBackend *blk, int cluster, int c)
{
    g_autofree uint8_t *buf = g_malloc(CLUSTER);

    g_assert_cmpint(blk_pread(blk, cluster * CLUSTER, CLUSTER, buf, 0), ==, 0);
    for (int i = 0; i < CLUSTER; i++) {
        g_assert_cmpint(buf[i], ==, c);
    }
}

/*
 * Compressed data goes behind the last of it in the same host cluster, but not
 * once that cluster was freed and has other data.
 */
static void test_reused(void)
{
    QDict *options = qdict_new();
    BdrvCheckResult result = {};
    BlockBackend *blk;
    char *path;
    int fd = g_file_open_tmp("test-qcow2-compressed.XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    bdrv_img_create(path, "qcow2", NULL, NULL, NULL, 1 * MiB, BDRV_O_RDWR,
                    true, &error_abort);
    qdict_put_str(options, "driver", "qcow2");
    blk = blk_new_open(path, NULL, options, BDRV_O_RDWR | BDRV_O_UNMAP,
                       &error_abort);

    write_byte(blk, 0, 1, true);
    g_assert_cmpint(blk_pdiscard(blk, 0, CLUSTER, 0), ==, 0);
    /* The cluster's use drops with a flush that covers the L2 table. */
    g_assert_cmpint(blk_flush(blk), ==, 0);
    g_assert_cmpint(blk_flush(blk), ==, 0);
    write_byte(blk, 1, 2, false);
    write_byte(blk, 2, 3, true);
    reads_as(blk, 1, 2);
    write_byte(blk, 1, 4, false);
    reads_as(blk, 2, 3);
    reads_as(blk, 0, 0);

    g_assert_cmpint(blk_flush(blk), ==, 0);
    g_assert_cmpint(bdrv_check(blk_bs(blk), &result, 0), ==, 0);
    g_assert_cmpint(result.corruptions, ==, 0);
    blk_unref(blk);
    unlink(path);
    g_free(path);
}

int main(int argc, char **argv)
{
    bdrv_init();
    qemu_init_main_loop(&error_abort);

    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/qcow2-compressed/reused", test_reused);
    return g_test_run();
}
