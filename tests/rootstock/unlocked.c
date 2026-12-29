/*
 * Preloaded, this ends QEMU where a vCPU asks for the time of day while it
 * holds a lock, for which it may have had to wait.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static __thread int held;
static atomic_int asked;

#define REAL(name) ((__typeof__(name) *)dlsym(RTLD_NEXT, #name))

int pthread_mutex_lock(pthread_mutex_t *lock)
{
    static __typeof__(pthread_mutex_lock) *real;
    int ret;

    if (!real) {
        real = REAL(pthread_mutex_lock);
    }
    ret = real(lock);
    held += !ret;
    return ret;
}

int pthread_mutex_trylock(pthread_mutex_t *lock)
{
    static __typeof__(pthread_mutex_trylock) *real;
    int ret;

    if (!real) {
        real = REAL(pthread_mutex_trylock);
    }
    ret = real(lock);
    held += !ret;
    return ret;
}

int pthread_mutex_unlock(pthread_mutex_t *lock)
{
    static __typeof__(pthread_mutex_unlock) *real;
    int ret;

    if (!real) {
        real = REAL(pthread_mutex_unlock);
    }
    ret = real(lock);
    held -= !ret;
    return ret;
}

/* What QEMU's clock of the host asks, unlike its log */
int gettimeofday(struct timeval *restrict now, void *restrict zone)
{
    static __typeof__(gettimeofday) *real;
    char name[16] = "";

    if (!real) {
        real = REAL(gettimeofday);
    }
    if (!pthread_getname_np(pthread_self(), name, sizeof(name)) &&
        !strncmp(name, "CPU ", 4)) {
        if (held) {
            fprintf(stderr, "a vCPU asks for the time of day with a lock\n");
            abort();
        }
        if (atomic_fetch_add(&asked, 1) + 1 == 20000) {
            fprintf(stderr, "a vCPU asked for the time of day 20000 times "
                    "without a lock\n");
        }
    }
    return real(now, zone);
}
