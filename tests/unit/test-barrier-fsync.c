/*
 * qemu_fdatasync() on macOS: a barrier for the drive, fsync() only where the
 * file system has no barrier, and never after an error, which the next
 * fsync() would hide. fcntl() and fsync() are this file's own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"

static int barrier_errno, barriers, fsyncs;

int fcntl(int fd, int cmd, ...)
{
    g_assert_cmpint(cmd, ==, F_BARRIERFSYNC);
    barriers++;
    errno = barrier_errno;
    return barrier_errno ? -1 : 0;
}

int fsync(int fd)
{
    fsyncs++;
    return 0;
}

static void check(int err, int ret, int want_fsyncs)
{
    barrier_errno = err;
    barriers = fsyncs = 0;
    g_assert_cmpint(qemu_fdatasync(0), ==, ret);
    g_assert_cmpint(barriers, ==, 1);
    g_assert_cmpint(fsyncs, ==, want_fsyncs);
}

static void test_barrier(void)
{
    check(0, 0, 0);
    check(ENOTSUP, 0, 1);
    check(EINVAL, 0, 1);
    check(ENOTTY, 0, 1);
    check(EIO, -1, 0);
    g_assert_cmpint(errno, ==, EIO);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/osdep/fdatasync-barrier", test_barrier);
    return g_test_run();
}
