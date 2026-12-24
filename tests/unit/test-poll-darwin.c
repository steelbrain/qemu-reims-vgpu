/*
 * How the event loops wait on macOS (qemu_poll_ns)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include <sys/resource.h>

#define WAITS 21

static int compare(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;

    return (x > y) - (x < y);
}

/*
 * macOS holds back a background program's timers most: a wait of 10 ms that
 * select() makes took 44 ms at the median on one Mac (macOS 26.7.3) and over
 * 100 ms on another, and poll()'s took 12 ms.
 */
static void test_on_time(void)
{
    int64_t us[WAITS];
    int i;

    g_assert_cmpint(setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG), ==,
                    0);
    for (i = 0; i < WAITS; i++) {
        int64_t begin = g_get_monotonic_time();

        g_assert_cmpint(qemu_poll_ns(NULL, 0, 10 * SCALE_MS), ==, 0);
        us[i] = g_get_monotonic_time() - begin;
        g_assert_cmpint(us[i], >=, 9 * 1000);
    }
    setpriority(PRIO_DARWIN_PROCESS, 0, 0);
    qsort(us, WAITS, sizeof(us[0]), compare);
    g_test_message("a wait of 10 ms took %" PRId64 " us at the median",
                   us[WAITS / 2]);
    g_assert_cmpint(us[WAITS / 2], <, 25 * 1000);
}

/* poll() has no answer for this one, beside one it knows. */
static void test_device(void)
{
    int null = open("/dev/null", O_RDWR), ends[2];
    GPollFD fds[2] = {{ .fd = null, .events = G_IO_IN }};

    g_assert_cmpint(null, !=, -1);
    g_assert_cmpint(pipe(ends), ==, 0);
    fds[1] = (GPollFD) { .fd = ends[0], .events = G_IO_IN };

    g_assert_cmpint(qemu_poll_ns(fds, 2, 0), ==, 1);
    g_assert_cmpint(fds[0].revents, ==, G_IO_IN);
    g_assert_cmpint(fds[1].revents, ==, 0);

    g_assert_cmpint(write(ends[1], "", 1), ==, 1);
    g_assert_cmpint(qemu_poll_ns(fds, 2, -1), ==, 2);
    g_assert_cmpint(fds[1].revents, ==, G_IO_IN);
    g_assert_cmpint(qemu_poll_ns(fds + 1, 1, -1), ==, 1);
    g_assert_cmpint(fds[1].revents, ==, G_IO_IN);

    close(null);
    close(ends[0]);
    close(ends[1]);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/poll-darwin/on-time", test_on_time);
    g_test_add_func("/poll-darwin/device", test_device);
    return g_test_run();
}
