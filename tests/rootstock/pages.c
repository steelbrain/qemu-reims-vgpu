/*
 * What a program asks of the host's kernel for its memory, one line for each on
 * its error output, and a host that it can't choose: preloaded.
 * TAKEN: how many large pages the host finds before it has none left. Whoever
 * advises 2 MiB to be in one and asks mincore() then sees one small page there.
 * DEFRAG: what /sys/kernel/mm/transparent_hugepage/defrag says.
 * BUDDYINFO_FIRST: what /proc/buddyinfo says to the first thread, which begins
 * before the guest has its memory.
 * LIMIT: what each memory.max says once the first large page was asked for, as
 * where somebody sets a limit for a program that runs already.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void *next(const char *name)
{
    return dlsym(RTLD_NEXT, name);
}

static __thread void *advised;  /* 2 MiB that are to be in a large page */
static int asked;               /* for the first of them */

int madvise(void *at, size_t size, int advice)
{
    static int (*real)(void *, size_t, int);
    char line[100];
    int ret, was;

    if (!real) {
        real = next("madvise");
    }
    ret = real(at, size, advice);
    advised = advice == MADV_HUGEPAGE && size == 2 << 20 ? at : NULL;
    asked |= !!advised;
    was = errno;
    ret = write(2, line, snprintf(line, sizeof(line),
                                  "madvise %d 0x%lx 0x%zx %d: %d\n", advice,
                                  (unsigned long)at, size, gettid(), ret)) < 0
          ? -1 : ret;
    errno = was;
    return ret;
}

int mincore(void *at, size_t size, unsigned char *is)
{
    static int (*real)(void *, size_t, unsigned char *);
    static unsigned char small[1 << 15];        /* blocks of 2 MiB */
    static int taken;
    const char *most = getenv("TAKEN");
    unsigned char *block =
        &small[(unsigned long)at >> 21 & (sizeof(small) - 1)];
    size_t pages = size / sysconf(_SC_PAGESIZE), n = 0;
    int new = at == advised, ret;
    char line[100];

    if (!real) {
        real = next("mincore");
    }
    if (new && most && taken++ >= atoi(most)) {
        *block = 1;
    }
    ret = real(at, size, is);
    if (ret == 0 && size == 2 << 20 && *block) {
        memset(is + 1, 0, pages - 1);
    }
    if (new) {
        for (size_t i = 0; ret == 0 && i < pages; i++) {
            n += is[i] & 1;
        }
        advised = NULL;
        if (write(2, line, snprintf(line, sizeof(line),
                                    "mincore 0x%lx 0x%zx %d: %d\n",
                                    (unsigned long)at, size, gettid(),
                                    n == pages)) < 0) {
            return -1;
        }
    }
    return ret;
}

static int opened(const char *name, const char *path, int flags, mode_t mode)
{
    int (*real)(const char *, int, ...) = next(name);
    const char *defrag = getenv("DEFRAG"), *limit = getenv("LIMIT");
    const char *buddy = getenv("BUDDYINFO_FIRST");

    if (defrag && strstr(path, "transparent_hugepage/defrag")) {
        path = defrag;
    } else if (buddy && gettid() == getpid() &&
               !strcmp(path, "/proc/buddyinfo")) {
        path = buddy;
    } else if (limit && asked && strstr(path, "/memory.max")) {
        path = limit;
    }
    return real(path, flags, mode);
}

int open(const char *path, int flags, ...)
{
    va_list list;
    mode_t mode;

    va_start(list, flags);
    mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(list, mode_t) : 0;
    va_end(list);
    return opened("open", path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
    va_list list;
    mode_t mode;

    va_start(list, flags);
    mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(list, mode_t) : 0;
    va_end(list);
    return opened("open64", path, flags, mode);
}
