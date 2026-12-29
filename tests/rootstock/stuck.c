/*
 * A vCPU that does not come out of the host's kernel, as far as the program
 * that runs it can see, and works there: preloaded. The thread STUCK stays in
 * KVM_RUN from 1 s after its first one on, whatever signal comes.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/kvm.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <time.h>

int ioctl(int fd, unsigned long request, ...)
{
    static int (*real)(int, unsigned long, ...);
    static __thread time_t first;
    struct timespec now;
    char name[16] = "";
    va_list list;
    void *arg;

    va_start(list, request);
    arg = va_arg(list, void *);
    va_end(list);
    if (!real) {
        real = dlsym(RTLD_NEXT, "ioctl");
    }
    if (request == KVM_RUN) {
        prctl(PR_GET_NAME, name);
        clock_gettime(CLOCK_MONOTONIC, &now);
        first = first ?: now.tv_sec;
        while (now.tv_sec > first + 1 && !strcmp(name, getenv("STUCK"))) {
        }
    }
    return real(fd, request, arg);
}
