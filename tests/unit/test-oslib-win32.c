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

/* How many of the @size bytes at @ptr are committed */
static size_t committed(uint8_t *ptr, size_t size)
{
    MEMORY_BASIC_INFORMATION run;
    size_t at = 0, n = 0;

    while (at < size) {
        size_t len;

        g_assert_cmpuint(VirtualQuery(ptr + at, &run, sizeof(run)), !=, 0);
        len = MIN(run.RegionSize, size - at);
        n += run.State == MEM_COMMIT ? len : 0;
        at += len;
    }
    return n;
}

/*
 * A touch commits the piece around it, up to the end of the memory it is told
 * of, and leaves what is committed as it is. What isn't reserved isn't its.
 */
static void test_commit_at(void)
{
    const size_t piece = QEMU_WIN32_COMMIT_PIECE, page = 4096;
    const size_t ram = 2 * piece + 3 * page, all = ram + piece;
    uint8_t *ptr = VirtualAlloc(NULL, all, MEM_RESERVE, PAGE_READWRITE);
    uint8_t *view;
    HANDLE section;

    g_assert_nonnull(ptr);
    g_assert_cmpuint(committed(ptr, all), ==, 0);
    g_assert_cmpint(qemu_win32_commit_at(ptr + piece + 77, ram - piece - 77),
                    ==, 1);
    g_assert_cmpuint(committed(ptr, all), ==, piece);
    g_assert_cmpuint(committed(ptr + piece, piece), ==, piece);
    ptr[piece + 77] = 5;
    g_assert_cmpint(qemu_win32_commit_at(ptr + piece, ram - piece), ==, 1);
    g_assert_cmpint(ptr[piece + 77], ==, 5);
    /* the last piece is cut where the memory ends */
    g_assert_cmpint(qemu_win32_commit_at(ptr + ram - 1, 1), ==, 1);
    g_assert_cmpuint(committed(ptr, all), ==, piece + 3 * page);
    g_assert_true(VirtualFree(ptr, 0, MEM_RELEASE));
    g_assert_cmpint(qemu_win32_commit_at(ptr, ram), ==, 0);

    section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                 65536, NULL);
    view = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    g_assert_nonnull(view);
    g_assert_cmpint(qemu_win32_commit_at(view, 65536), ==, 0);
    g_assert_true(UnmapViewOfFile(view));
    CloseHandle(section);
}

/* Windows refuses what this process may not commit, and changes nothing */
static void test_commit_refused(void)
{
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {
        .BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY,
        /* less than it has by now */
        .ProcessMemoryLimit = 65536,
    };
    HANDLE job = CreateJobObjectW(NULL, NULL);
    uint8_t *ptr = VirtualAlloc(NULL, QEMU_WIN32_COMMIT_PIECE, MEM_RESERVE,
                                PAGE_READWRITE);
    int refused;

    g_assert_nonnull(job);
    g_assert_nonnull(ptr);
    g_assert_true(AssignProcessToJobObject(job, GetCurrentProcess()));
    g_assert_true(SetInformationJobObject(job,
                                          JobObjectExtendedLimitInformation,
                                          &limit, sizeof(limit)));
    refused = qemu_win32_commit_at(ptr, QEMU_WIN32_COMMIT_PIECE);
    limit.BasicLimitInformation.LimitFlags = 0;
    g_assert_true(SetInformationJobObject(job,
                                          JobObjectExtendedLimitInformation,
                                          &limit, sizeof(limit)));
    g_assert_cmpint(refused, ==, -ENOMEM);
    g_assert_cmpuint(committed(ptr, QEMU_WIN32_COMMIT_PIECE), ==, 0);
    /* and the next touch finds what it needs */
    g_assert_cmpint(qemu_win32_commit_at(ptr, QEMU_WIN32_COMMIT_PIECE), ==, 1);
    g_assert_true(VirtualFree(ptr, 0, MEM_RELEASE));
    CloseHandle(job);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/oslib-win32/raise_low_threads", test_raise_low_threads);
    g_test_add_func("/oslib-win32/commit_at", test_commit_at);
    g_test_add_func("/oslib-win32/commit_refused", test_commit_refused);
    return g_test_run();
}
