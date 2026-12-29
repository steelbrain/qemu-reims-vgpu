/*
 * Preloaded, this makes the translation file's file system one that can't say
 * whether a read would wait, as bcachefs and NFS, and has every 400th read of
 * the file wait for half a second. The file's pages are in memory all the same.
 *
 * With LATE=ahead the file system can say it, but where a page is not there it
 * waits as long before it does, as one that begins to read ahead while memory is
 * short. After every 200th such read the host loses the file's pages.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static const struct timespec half_a_second = { .tv_nsec = 500000000 };

static bool ahead(void)
{
    const char *late = getenv("LATE");

    return late && !strcmp(late, "ahead");
}

static bool is_store(int fd)
{
    char link[64], path[4096];
    ssize_t len;

    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    len = readlink(link, path, sizeof(path) - 1);
    return len > 0 && (path[len] = 0, strstr(path, "/store"));
}

/* Whether the file's pages there are in memory, or on their way */
static bool is_there(int fd, uint64_t at, uint64_t len)
{
    const uint64_t page = sysconf(_SC_PAGESIZE);
    uint64_t from = at / page * page;
    uint64_t pages = (at + len + page - 1) / page - at / page;
    uint64_t range[2] = { from, pages * page }, is[5];

    return syscall(451 /* cachestat */, fd, range, is, 0) || is[0] >= pages;
}

static ssize_t late_read(int fd, void *to, size_t len, off64_t at)
{
    static __typeof__(pread64) *real;
    static atomic_uint reads;

    if (!real) {
        real = (__typeof__(real))dlsym(RTLD_NEXT, "pread64");
    }
    if (!ahead() && is_store(fd) && ++reads % 400 == 0) {
        nanosleep(&half_a_second, NULL);
    }
    return real(fd, to, len, at);
}

ssize_t pread64(int fd, void *to, size_t len, off64_t at)
{
    return late_read(fd, to, len, at);
}

ssize_t pread(int fd, void *to, size_t len, off_t at)
{
    return late_read(fd, to, len, at);
}

static ssize_t read_now(int fd, const struct iovec *to, int n, off64_t at,
                        int flags)
{
    static __typeof__(preadv64v2) *real;
    static atomic_uint reads;
    ssize_t got;

    if (!real) {
        real = (__typeof__(real))dlsym(RTLD_NEXT, "preadv64v2");
    }
    if (!(flags & RWF_NOWAIT) || !is_store(fd)) {
        return real(fd, to, n, at, flags);
    }
    if (!ahead()) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (!is_there(fd, at, to->iov_len)) {
        nanosleep(&half_a_second, NULL);
    }
    got = real(fd, to, n, at, flags);
    if (++reads % 200 == 0) {
        int was = errno;

        posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        errno = was;
    }
    return got;
}

ssize_t preadv64v2(int fd, const struct iovec *to, int n, off64_t at, int flags)
{
    return read_now(fd, to, n, at, flags);
}

ssize_t preadv2(int fd, const struct iovec *to, int n, off_t at, int flags)
{
    return read_now(fd, to, n, at, flags);
}
