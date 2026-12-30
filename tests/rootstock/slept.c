/*
 * A host that sleeps, for a program that is stopped by SIGSTOP for as long:
 * preloaded, this gives it the clocks and vCPUs that Linux would.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>

/* In the file $SLEPT, which sleep.py writes while the program is stopped */
static volatile struct {
    int64_t slept;              /* all of it so far, in ns */
    int64_t anew;               /* of it, for KVM to take off the offsets */
    int64_t hold;               /* vCPUs wait before they go in */
    int64_t held;               /* so many do */
} *host;

static int vcpus[64];
static const volatile struct kvm_run *runs[64];
static unsigned int n_vcpus;
static int khz;                 /* of the counter */

static void __attribute__((constructor)) begin(void)
{
    int fd = open(getenv("SLEPT"), O_RDWR);

    host = mmap(NULL, sizeof(*host), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd < 0 || host == MAP_FAILED) {
        abort();
    }
}

/* These two stand still while the host sleeps, CLOCK_BOOTTIME doesn't. */
int clock_gettime(clockid_t clock, struct timespec *now)
{
    static int (*real)(clockid_t, struct timespec *);
    int ret;

    if (!real) {
        real = dlsym(RTLD_NEXT, "clock_gettime");
    }
    ret = real(clock, now);
    if (host && (clock == CLOCK_MONOTONIC || clock == CLOCK_MONOTONIC_RAW)) {
        int64_t ns = now->tv_sec * 1000000000LL + now->tv_nsec - host->slept;

        now->tv_sec = ns / 1000000000;
        now->tv_nsec = ns % 1000000000;
    }
    return ret;
}

/*
 * Behind its last look for a sleep, as a thread can be when one begins. One that
 * is to come back at once, as it was wanted out, goes on and is here again.
 */
static void at_the_door(int fd)
{
    for (unsigned int i = 0; i < __atomic_load_n(&n_vcpus, __ATOMIC_ACQUIRE);
         i++) {
        if (vcpus[i] == fd && !runs[i]->immediate_exit) {
            __atomic_add_fetch(&host->held, 1, __ATOMIC_ACQ_REL);
            while (host->hold) {
                __builtin_ia32_pause();
            }
            __atomic_sub_fetch(&host->held, 1, __ATOMIC_ACQ_REL);
        }
    }
}

/*
 * Where the CPU's counter begins anew, KVM moves each vCPU's offset at the wake
 * so that the guest's doesn't go back. Here it is before the first request.
 */
int ioctl(int fd, unsigned long request, ...)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static int (*real)(int, unsigned long, void *);
    void *argument;
    va_list list;
    int ret;

    va_start(list, request);
    argument = va_arg(list, void *);
    va_end(list);
    if (!real) {
        real = dlsym(RTLD_NEXT, "ioctl");
    }
    if (host->anew) {
        pthread_mutex_lock(&lock);
        for (unsigned int i = 0; host->anew && i < n_vcpus; i++) {
            uint64_t offset;
            struct kvm_device_attr attr = {
                .group = KVM_VCPU_TSC_CTRL,
                .attr = KVM_VCPU_TSC_OFFSET,
                .addr = (uintptr_t)&offset,
            };

            if (real(vcpus[i], KVM_GET_DEVICE_ATTR, &attr)) {
                abort();
            }
            offset -= host->anew / 1000 * khz / 1000;
            if (real(vcpus[i], KVM_SET_DEVICE_ATTR, &attr)) {
                abort();
            }
        }
        host->anew = 0;
        pthread_mutex_unlock(&lock);
    }
    if (request == KVM_RUN && host->hold) {
        at_the_door(fd);
    }
    ret = real(fd, request, argument);
    if (request == KVM_GET_TSC_KHZ) {
        khz = ret;
    }
    if (request == KVM_CREATE_VCPU && ret >= 0) {
        pthread_mutex_lock(&lock);
        vcpus[n_vcpus] = ret;
        runs[n_vcpus] = mmap(NULL, sizeof(struct kvm_run), PROT_READ,
                             MAP_SHARED, ret, 0);
        if (runs[n_vcpus] == MAP_FAILED) {
            abort();
        }
        __atomic_add_fetch(&n_vcpus, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&lock);
    }
    return ret;
}
