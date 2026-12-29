/*
 * Preloaded, this is a KVM that lets no mwait stay in the virtual machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/kvm.h>
#include <stdarg.h>
#include <sys/ioctl.h>

int ioctl(int fd, unsigned long what, ...)
{
    static __typeof__(ioctl) *real;
    va_list more;
    void *arg;

    if (!real) {
        real = (__typeof__(ioctl) *)dlsym(RTLD_NEXT, "ioctl");
    }
    va_start(more, what);
    arg = va_arg(more, void *);
    va_end(more);
    if (what == KVM_CHECK_EXTENSION &&
        (unsigned long)arg == KVM_CAP_X86_DISABLE_EXITS) {
        return 0;
    }
    return real(fd, what, arg);
}
