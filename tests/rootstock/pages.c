/*
 * What a program asks of the host's kernel for its memory, one line for each on
 * its error output, and a host that it can't choose: preloaded.
 * TAKEN: how many times MADV_POPULATE_WRITE works before the host has none left.
 * DEFRAG: what /sys/kernel/mm/transparent_hugepage/defrag says.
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

int madvise(void *at, size_t size, int advice)
{
    static int (*real)(void *, size_t, int);
    static int taken;
    const char *most = getenv("TAKEN");
    char line[100];
    int ret, was;

    if (!real) {
        real = next("madvise");
    }
    if (advice == MADV_POPULATE_WRITE && most && taken++ >= atoi(most)) {
        errno = ENOMEM;
        ret = -1;
    } else {
        ret = real(at, size, advice);
    }
    was = errno;
    ret = write(2, line, snprintf(line, sizeof(line),
                                  "madvise %d 0x%lx 0x%zx %d: %d\n", advice,
                                  (unsigned long)at, size, gettid(), ret)) < 0
          ? -1 : ret;
    errno = was;
    return ret;
}

static int opened(const char *name, const char *path, int flags, mode_t mode)
{
    int (*real)(const char *, int, ...) = next(name);
    const char *defrag = getenv("DEFRAG");

    if (defrag && strstr(path, "transparent_hugepage/defrag")) {
        path = defrag;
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
