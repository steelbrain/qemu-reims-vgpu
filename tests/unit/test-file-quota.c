/*
 * A host's quota that is reached, as a guest's write meets it: file-posix.c
 * answers as for a full disk, for which werror=enospc stops the VM.
 *
 * The write calls of the C library are this file's own, which answer EDQUOT
 * once asked to.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <sys/syscall.h>
#include "block/block.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qobject/qdict.h"

static bool full;

#define REFUSE() do { if (full) { errno = EDQUOT; return -1; } } while (0)

ssize_t pwrite(int fd, const void *buf, size_t n, off_t at)
{
    REFUSE();
    return syscall(SYS_pwrite64, fd, buf, n, at);
}

ssize_t pwritev(int fd, const struct iovec *iov, int n, off_t at)
{
    REFUSE();
    return syscall(SYS_pwritev, fd, iov, n, (unsigned long)at, 0UL);
}

int fallocate(int fd, int mode, off_t at, off_t n)
{
    REFUSE();
    return syscall(SYS_fallocate, fd, mode, at, n);
}

int ftruncate(int fd, off_t n)
{
    REFUSE();
    return syscall(SYS_ftruncate, fd, n);
}

static void test_quota(void)
{
    g_autofree char *path = NULL;
    static uint8_t buf[4096];
    QDict *options = qdict_new();
    BlockBackend *blk;
    int fd = g_file_open_tmp("test-file-quota.XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 1024 * 1024), ==, 0);
    close(fd);

    qdict_put_str(options, "driver", "file");
    blk = blk_new_open(path, NULL, options, BDRV_O_RDWR | BDRV_O_RESIZE,
                       &error_abort);
    memset(buf, 1, sizeof(buf));
    g_assert_cmpint(blk_pwrite(blk, 0, sizeof(buf), buf, 0), ==, 0);

    full = true;
    g_assert_cmpint(blk_pwrite(blk, 0, sizeof(buf), buf, 0), ==, -ENOSPC);
    g_assert_cmpint(blk_pwrite_zeroes(blk, 0, 65536, 0), ==, -ENOSPC);
    g_assert_cmpint(blk_pwrite_zeroes(blk, 0, 65536, BDRV_REQ_MAY_UNMAP), ==,
                    -ENOSPC);
    g_assert_cmpint(blk_truncate(blk, 2 * 1024 * 1024, false, PREALLOC_MODE_OFF,
                                 0, NULL), ==, -ENOSPC);
    full = false;
    g_assert_cmpint(blk_pwrite(blk, 0, sizeof(buf), buf, 0), ==, 0);

    blk_unref(blk);
    unlink(path);
}

int main(int argc, char **argv)
{
    bdrv_init();
    qemu_init_main_loop(&error_abort);
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/file-posix/quota", test_quota);
    return g_test_run();
}
