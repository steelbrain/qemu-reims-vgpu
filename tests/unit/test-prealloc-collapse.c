/*
 * A shared file's prealloc and its collapse into huge pages on the same
 * threads, a band each (util/oslib-posix.c, Linux's): qemu_prealloc_band()
 * and qemu_prealloc_mem_collapse().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/memfd.h"
#include "qemu/units.h"
#include "qapi/error.h"

#if defined(__x86_64__) || defined(__aarch64__)

/* The whole units of [s, e) on the grid of @unit. */
static uint64_t units_in(uintptr_t s, uintptr_t e, uint64_t unit)
{
    uintptr_t a = QEMU_ALIGN_UP(s, unit), b = QEMU_ALIGN_DOWN(e, unit);

    return a < b ? (b - a) / unit : 0;
}

/*
 * The bands of [@start, @start + @size) cover it in order with no gap or
 * overlap, every boundary between two of them is on the unit's grid, and the
 * whole units are dealt out evenly: no band holds two more than another.
 */
static void check_bands(uintptr_t start, uint64_t size, uint64_t unit,
                        unsigned threads)
{
    uintptr_t end = start + size, at = start;
    uint64_t units = units_in(start, end, unit), least = UINT64_MAX, most = 0;
    uint64_t dealt = 0;

    for (unsigned i = 0; i < threads; i++) {
        uintptr_t s, e;
        uint64_t n;

        qemu_prealloc_band(start, size, unit, threads, i, &s, &e);
        g_assert_cmphex(s, ==, at);
        g_assert_cmphex(e, >=, s);
        if (units && i + 1 < threads) {
            g_assert_cmphex(e % unit, ==, 0);
        }
        n = units_in(s, e, unit);
        least = MIN(least, n);
        most = MAX(most, n);
        dealt += n;
        at = e;
    }
    g_assert_cmphex(at, ==, end);
    g_assert_cmpuint(dealt, ==, units);
    g_assert_cmpuint(most - least, <=, 1);
}

static void test_bands(void)
{
    const uint64_t u = 2 * MiB;

    /* An 8 GiB guest's RAM: 4096 units on 6 threads, 682 or 683 each. */
    check_bands(0x7f0000000000, 8 * GiB, u, 6);
    check_bands(0x7f0000000000, 8 * GiB, u, 16);
    check_bands(0x7f0000000000, 8 * GiB, u, 32);
    check_bands(0x7f0000000000, 8 * GiB, u, 1);
    /* One unit and a half, on more threads than units. */
    check_bands(0x7f0000000000, 3 * MiB, u, 4);
    /* An area off the grid at both ends. */
    check_bands(0x7f0000e03000, 64 * MiB + 5 * 4096, u, 5);
    /* No whole unit: the first band is the area, the others are empty. */
    check_bands(0x7f0000e03000, 1 * MiB, u, 3);
}

/*
 * A 256 MiB memfd on 4 threads: every page of it is resident after, and the
 * collapse counts whole units, all of them where none failed. The host decides
 * whether shmem collapses at all (shmem_enabled deny refuses it) and whether a
 * free huge page is there, so a failure is the host's, not a test failure.
 */
static void test_collapse_memfd(void)
{
    const size_t sz = 256 * MiB, unit = 2 * MiB, page = 4096;
    g_autofree unsigned char *vec = g_new(unsigned char, sz / page);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    QemuPreallocCollapsed did;
    Error *err = NULL;
    char *res, *area;
    int fd, r;

    if (qemu_real_host_page_size() != page) {
        g_test_skip("not a host of 4 KiB pages");
        return;
    }
    fd = qemu_memfd_create("test-prealloc-collapse", sz, false, 0, 0, &err);
    if (fd < 0) {
        g_test_skip(error_get_pretty(err));
        error_free(err);
        return;
    }
    res = mmap(NULL, sz + unit, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    g_assert(res != MAP_FAILED);
    area = mmap((char *)QEMU_ALIGN_UP((uintptr_t)res, unit), sz,
                PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    g_assert(area != MAP_FAILED);

    r = qemu_prealloc_mem_collapse(area, sz, 4, unit, &did, &err);
    if (r == 1) {
        g_test_skip("this kernel takes no MADV_POPULATE_WRITE");
    } else {
        g_assert_null(err);
        g_assert_cmpint(r, ==, 0);
        g_assert_cmpint(did.threads, ==, MIN(4, cpus));
        g_assert_cmpint(mincore(area, sz, vec), ==, 0);
        for (size_t i = 0; i < sz / page; i++) {
            g_assert_cmpint(vec[i] & 1, ==, 1);
        }
        g_assert_cmpuint(did.collapsed % unit, ==, 0);
        g_assert_cmpuint(did.collapsed, <=, sz);
        if (!did.first_errno) {
            g_assert_cmpuint(did.collapsed, ==, sz);
        }
        g_test_message("collapsed %" PRIu64 " of %zu bytes on %d threads; "
                       "first failure %d", did.collapsed, sz, did.threads,
                       did.first_errno);
    }
    munmap(res, sz + unit);
    close(fd);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prealloc-collapse/bands", test_bands);
    g_test_add_func("/prealloc-collapse/memfd", test_collapse_memfd);
    return g_test_run();
}

#else

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    return g_test_run();
}

#endif
