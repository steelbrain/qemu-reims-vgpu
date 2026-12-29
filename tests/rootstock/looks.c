/*
 * Preloaded, this tells at QEMU's end how often it looked for the end of a run
 * of data in the translation file. A file system can go through all of the run
 * for one look.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static atomic_uint looks;

static off64_t look(int fd, off64_t at, int whence)
{
    static __typeof__(lseek64) *real;
    char link[64], path[4096];
    ssize_t len;

    if (!real) {
        real = (__typeof__(real))dlsym(RTLD_NEXT, "lseek64");
    }
    if (whence == SEEK_HOLE) {
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        len = readlink(link, path, sizeof(path) - 1);
        if (len > 0 && (path[len] = 0, strstr(path, "/store"))) {
            looks++;
        }
    }
    return real(fd, at, whence);
}

off64_t lseek64(int fd, off64_t at, int whence)
{
    return look(fd, at, whence);
}

off_t lseek(int fd, off_t at, int whence)
{
    return look(fd, at, whence);
}

static __attribute__((destructor)) void tell(void)
{
    fprintf(stderr, "looks: %u for the end of data\n", looks);
}
