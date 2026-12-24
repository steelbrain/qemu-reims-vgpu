/*
 * QTest testcase for a request to a vCPU that runs under HVF
 *
 * QEMU asks a vCPU to leave the guest with hv_vcpus_exit(). The guest here
 * reads a device's register without end, so most requests come while an exit
 * of the guest's own is on its way to QEMU. With the vGIC, hv_vcpu_run() takes
 * such a request as answered by that exit. Every one must still be served:
 * where one was not, QEMU's main loop waited for it for good.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define REQUESTS 20000
#define LIMIT_S 60

static const uint32_t reads_uart[] = {
    0xd2a12000,     /*    movz x0, #0x900, lsl #16    the PL011 */
    0xb9401801,     /* 1: ldr  w1, [x0, #0x18]        its flags */
    0x17ffffff,     /*    b    1b */
};

static int asked;

/* abort() has libqtest end QEMU, whose main loop answers nothing. */
static void too_late(int sig)
{
    static const char why[] = "# a request to the vCPU was never served\n";

    if (write(STDERR_FILENO, why, sizeof(why) - 1) < 0) {
        /* The abort says it too. */
    }
    abort();
}

static void test_requests(gconstpointer irqchip)
{
    struct sigaction act = { .sa_handler = too_late };
    g_autofree char *kernel = NULL;
    int64_t begin, us, most = 0;
    QTestState *qts;
    int fd;

    fd = g_file_open_tmp("qtest-hvf-exit-XXXXXX", &kernel, NULL);
    g_assert(fd != -1);
    g_assert(write(fd, reads_uart, sizeof(reads_uart)) == sizeof(reads_uart));
    close(fd);

    qts = qtest_initf("-machine virt,gic-version=3 -cpu host -accel hvf%s "
                      "-kernel %s", (const char *)irqchip, kernel);
    unlink(kernel);

    sigaction(SIGALRM, &act, NULL);
    alarm(LIMIT_S);
    for (asked = 0; asked < REQUESTS; asked++) {
        begin = g_get_monotonic_time();
        /* The monitor reads the vCPU's registers before the memory. */
        g_free(qtest_hmp(qts, "xp /1wx 0x40000000"));
        us = g_get_monotonic_time() - begin;
        most = MAX(most, us);
    }
    alarm(0);
    g_test_message("%d requests, the longest took %" PRId64 " us", asked,
                   most);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (!qtest_has_accel("hvf")) {
        g_test_skip("HVF is not available");
        return 0;
    }
    if (__builtin_available(macOS 15.0, *)) {
        qtest_add_data_func("/hvf/vcpu-exit/vgic", ",kernel-irqchip=on",
                            test_requests);
    }
    qtest_add_data_func("/hvf/vcpu-exit/gic-in-qemu", ",kernel-irqchip=off",
                        test_requests);
    return g_test_run();
}
