/*
 * What a vCPU's thread can meet with on its host, as far as the program that
 * runs it can see: preloaded. From 1 s after its first KVM_RUN on, whatever
 * signal comes,
 *  - the thread STUCK does not come out of the kernel and works there,
 *  - the thread STARVED gets no CPU, though it wants one.
 * The thread SELDOM gets one so seldom that it adds up to nothing. The thread
 * OPENS takes interrupts again once somebody has asked where it is.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/kvm.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

static atomic_int starved;      /* the number of such a thread, or of SELDOM */

/* Whether this is the thread that the variable @role names */
static bool plays(const char *role)
{
    const char *who = getenv(role);
    char name[16] = "";

    prctl(PR_GET_NAME, name);
    return who && !strcmp(name, who);
}

/* /proc/.../schedstat: its thread has only waited since the first look. */
ssize_t pread64(int fd, void *to, size_t size, off64_t at)
{
    static ssize_t (*real)(int, void *, size_t, off64_t);
    static long long then;
    int tid = atomic_load(&starved);
    char link[32], file[64], is[64];
    struct timespec now;
    ssize_t n, length;
    long long ran;

    if (!real) {
        real = dlsym(RTLD_NEXT, "pread64");
    }
    n = real(fd, to, size, at);
    if (!tid || n <= 0 || n >= (ssize_t)size) {
        return n;
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    snprintf(file, sizeof(file), "/task/%d/schedstat", tid);
    length = readlink(link, is, sizeof(is) - 1);
    is[length > 0 ? length : 0] = 0;
    ((char *)to)[n] = 0;
    if (!strstr(is, file) || sscanf(to, "%lld", &ran) != 1) {
        return n;
    }
    then = then ?: ran;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return snprintf(to, size, "%lld %lld 1\n", then,
                    now.tv_sec * 1000000000LL + now.tv_nsec);
}

int ioctl(int fd, unsigned long request, ...)
{
    static int (*real)(int, unsigned long, ...);
    static __thread time_t first;
    static __thread bool asked;
    struct timespec now;
    va_list list;
    void *arg;
    int ret;

    va_start(list, request);
    arg = va_arg(list, void *);
    va_end(list);
    if (!real) {
        real = dlsym(RTLD_NEXT, "ioctl");
    }
    if (request == KVM_RUN) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        first = first ?: now.tv_sec;
        if (plays("SELDOM")) {
            atomic_store(&starved, gettid());
        }
        while (now.tv_sec > first + 1 && plays("STUCK")) {
        }
        while (now.tv_sec > first + 1 && plays("STARVED")) {
            atomic_store(&starved, gettid());
            pause();
        }
    }
    ret = real(fd, request, arg);
    if (request == KVM_GET_REGS && !ret && plays("OPENS")) {
        if (asked) {
            ((struct kvm_regs *)arg)->rflags |= 1 << 9;
        }
        asked = true;
    }
    return ret;
}
