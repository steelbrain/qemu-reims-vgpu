/*
 * qemu_thread_create() on macOS: a thread has 8 MiB of stack, as on Linux,
 * and not the 512 KiB macOS gives one that asks for no size.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/units.h"

static void *stack_size(void *opaque)
{
    *(size_t *)opaque = pthread_get_stacksize_np(pthread_self());
    return NULL;
}

static void test_stack_size(void)
{
    QemuThread thread;
    size_t size = 0;

    qemu_thread_create(&thread, "stack", stack_size, &size,
                       QEMU_THREAD_JOINABLE);
    qemu_thread_join(&thread);
    g_assert_cmpuint(size, >=, 8 * MiB);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/thread/stack-size", test_stack_size);
    return g_test_run();
}
