/*
 * Preloaded, this makes the translation file's file system one that can't say
 * whether a read would wait, as bcachefs and NFS. A read by a vCPU for pages
 * that aren't there waits for half a second, as does each 400th by another
 * thread, and meanwhile a vCPU's read of the same pages, which are on their way
 * then. And after each 200th read by a vCPU the host loses the file's pages.
 *
 * A vCPU's mincore() waits as long, as behind somebody who changes the process's
 * memory map, where the kernel has cachestat() to ask in its place.
 *
 * With LATE=there it can't say it either, but the host keeps all of the file.
 *
 * With LATE=blind it never says that a page is there: all reads go through a
 * thread, as with a file of which the host stores the time of access.
 *
 * With LATE=ahead the file system can say it, but where a page is not there it
 * waits as long before it does, as one that begins to read ahead while memory is
 * short.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static const struct timespec half_a_second = { .tv_nsec = 500000000 };

static _Atomic int store = -1;

/* What is on its way from the disk: one read at a time; no bytes: none */
static _Atomic uint64_t way_at = UINT64_MAX, way_end;

static bool late_is(const char *which)
{
    const char *late = getenv("LATE");

    return late && !strcmp(late, which);
}

static bool on_vcpu(void)
{
    char name[16] = "";

    return !pthread_getname_np(pthread_self(), name, sizeof(name)) &&
           !strncmp(name, "CPU ", 4);
}

static bool is_store(int fd)
{
    char link[64], path[4096];
    ssize_t len;

    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    len = readlink(link, path, sizeof(path) - 1);
    return len > 0 && (path[len] = 0, strstr(path, "/store"));
}

static bool has_cachestat(int fd)
{
    uint64_t range[2] = { 0, 4096 }, is[5];

    return !syscall(451 /* cachestat */, fd, range, is, 0);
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

int mincore(void *at, size_t len, unsigned char *is)
{
    static __typeof__(mincore) *real;
    const size_t page = sysconf(_SC_PAGESIZE);

    if (late_is("blind")) {
        memset(is, 0, (len + page - 1) / page);
        return 0;
    }
    if (!real) {
        real = (__typeof__(real))dlsym(RTLD_NEXT, "mincore");
    }
    if (on_vcpu() && has_cachestat(store)) {
        nanosleep(&half_a_second, NULL);
    }
    return real(at, len, is);
}

static ssize_t late_read(int fd, void *to, size_t len, off64_t at)
{
    static __typeof__(pread64) *real;
    static atomic_uint reads;
    uint64_t none = 0;
    ssize_t got;

    if (!real) {
        real = (__typeof__(real))dlsym(RTLD_NEXT, "pread64");
    }
    got = real(fd, to, len, at);
    if (late_is("any") && is_store(fd) && ++reads % 400 == 0) {
        bool first = atomic_compare_exchange_strong(&way_end, &none, at + len);

        if (first) {
            way_at = at;
        }
        nanosleep(&half_a_second, NULL);
        if (first) {
            way_at = UINT64_MAX;
            way_end = 0;
        }
    }
    return got;
}

ssize_t pread64(int fd, void *to, size_t len, off64_t at)
{
    return late_read(fd, to, len, at);
}

ssize_t pread(int fd, void *to, size_t len, off_t at)
{
    return late_read(fd, to, len, at);
}

static bool on_its_way(uint64_t at, const struct iovec *to)
{
    return has_cachestat(store) && way_at < at + to->iov_len && at < way_end;
}

static ssize_t vector_read(int fd, const struct iovec *to, int n, off64_t at,
                           int flags)
{
    static __typeof__(preadv64v2) *real;
    static atomic_uint reads;
    ssize_t got;

    if (!real) {
        real = (__typeof__(real))dlsym(RTLD_NEXT, "preadv64v2");
    }
    if (!is_store(fd)) {
        return real(fd, to, n, at, flags);
    }
    if (flags & RWF_NOWAIT && !late_is("ahead")) {
        errno = EOPNOTSUPP;
        return -1;
    }
    store = fd;
    if (on_vcpu() && (!is_there(fd, at, to->iov_len) || on_its_way(at, to))) {
        nanosleep(&half_a_second, NULL);
    }
    got = real(fd, to, n, at, flags);
    if (on_vcpu() && !late_is("there") && !late_is("blind") &&
        ++reads % 200 == 0) {
        int was = errno;

        posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        errno = was;
    }
    return got;
}

ssize_t preadv64v2(int fd, const struct iovec *to, int n, off64_t at, int flags)
{
    return vector_read(fd, to, n, at, flags);
}

ssize_t preadv2(int fd, const struct iovec *to, int n, off_t at, int flags)
{
    return vector_read(fd, to, n, at, flags);
}
