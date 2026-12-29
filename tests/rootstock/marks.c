/*
 * A disk that can't be marked, for a machine that is to go on: preloaded, this
 * fails the time that QEMU's process sets as the MARKS_FAIL-th.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>

int futimens(int fd, const struct timespec times[2])
{
    static int (*real)(int, const struct timespec *);
    static int calls;
    const char *fails = getenv("MARKS_FAIL");

    if (!real) {
        real = dlsym(RTLD_NEXT, "futimens");
    }
    if (!times && fails && ++calls == atoi(fails)) {
        errno = EIO;
        return -1;
    }
    return real(fd, times);
}
