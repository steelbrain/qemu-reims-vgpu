/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Tests of util/oslib-win32.c.
 */

#include "qemu/osdep.h"
#include <windows.h>

static DWORD WINAPI wait_for(void *event)
{
    WaitForSingleObject(event, INFINITE);
    return 0;
}

/* The threads below the normal priority get it, and the others keep theirs */
static void test_raise_low_threads(void)
{
    static const int before[] = {
        THREAD_PRIORITY_IDLE, THREAD_PRIORITY_LOWEST,
        THREAD_PRIORITY_BELOW_NORMAL, THREAD_PRIORITY_NORMAL,
        THREAD_PRIORITY_ABOVE_NORMAL,
    };
    HANDLE thread[ARRAY_SIZE(before)];
    HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);

    g_assert_nonnull(event);
    for (int i = 0; i < ARRAY_SIZE(before); i++) {
        thread[i] = CreateThread(NULL, 0, wait_for, event, 0, NULL);
        g_assert_nonnull(thread[i]);
        g_assert_true(SetThreadPriority(thread[i], before[i]));
    }

    /* the C library or GLib may have low threads of their own */
    g_assert_cmpint(qemu_win32_raise_low_threads(), >=, 3);
    for (int i = 0; i < ARRAY_SIZE(before); i++) {
        g_assert_cmpint(GetThreadPriority(thread[i]), ==,
                        MAX(before[i], THREAD_PRIORITY_NORMAL));
    }
    g_assert_cmpint(qemu_win32_raise_low_threads(), ==, 0);

    SetEvent(event);
    for (int i = 0; i < ARRAY_SIZE(before); i++) {
        WaitForSingleObject(thread[i], INFINITE);
        CloseHandle(thread[i]);
    }
    CloseHandle(event);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/oslib-win32/raise_low_threads", test_raise_low_threads);
    return g_test_run();
}
