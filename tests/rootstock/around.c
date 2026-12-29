/*
 * Preloaded, this tells at QEMU's end in what pieces it had the translation
 * file read around what was wanted.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>

static atomic_uint blocks, less;

static int advise(int fd, off64_t at, off64_t len, int advice)
{
    static __typeof__(posix_fadvise64) *real;

    if (!real) {
        real = (__typeof__(real))dlsym(RTLD_NEXT, "posix_fadvise64");
    }
    if (advice == POSIX_FADV_WILLNEED) {
        atomic_fetch_add(len >= 128 << 10 ? &blocks : &less, 1);
    }
    return real(fd, at, len, advice);
}

int posix_fadvise64(int fd, off64_t at, off64_t len, int advice)
{
    return advise(fd, at, len, advice);
}

int posix_fadvise(int fd, off_t at, off_t len, int advice)
{
    return advise(fd, at, len, advice);
}

static __attribute__((destructor)) void tell(void)
{
    if (blocks || less) {
        fprintf(stderr, "read around: %u whole blocks and %u times less\n",
                blocks, less);
    }
}
