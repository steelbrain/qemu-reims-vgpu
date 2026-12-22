/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Tests of the walk over WHPX's bitmap of the pages the guest wrote
 * (include/system/whpx-dirty.h), which whpx-common.c builds with on Windows
 * alone.
 */

#include "qemu/osdep.h"
#include "system/whpx-dirty.h"

#define WORDS 4

/* Sets the bits of pages [first, end) */
static void set_pages(uint64_t *bitmap, uint64_t first, uint64_t end)
{
    for (; first < end; first++) {
        bitmap[first / 64] |= UINT64_C(1) << (first % 64);
    }
}

/* Walks @bitmap and checks that its runs mark exactly the pages it sets */
static unsigned int check_walk(const uint64_t *bitmap, uint64_t pages)
{
    uint64_t marked[WORDS] = { 0 };
    uint64_t first, end = 0, last = 0;
    unsigned int runs = 0;

    while (whpx_dirty_next_run(bitmap, pages, end, &first, &end)) {
        g_assert_cmpuint(first, <, end);
        g_assert_cmpuint(end, <=, pages);
        /* A run goes on for as long as its pages are written. */
        g_assert_true(!runs || first > last);
        last = end;
        set_pages(marked, first, end);
        runs++;
    }
    for (uint64_t page = 0; page < pages; page++) {
        g_assert_cmpuint(marked[page / 64] >> (page % 64) & 1, ==,
                         bitmap[page / 64] >> (page % 64) & 1);
    }
    return runs;
}

/* An unchanged screen marks no page */
static void test_none(void)
{
    uint64_t bitmap[WORDS] = { 0 };

    g_assert_cmpuint(check_walk(bitmap, WORDS * 64), ==, 0);
    g_assert_cmpuint(check_walk(bitmap, 1), ==, 0);
    g_assert_cmpuint(check_walk(bitmap, 0), ==, 0);
}

/*
 * Pages in either half of a word: a walk by unsigned long, 32 bits on
 * Windows, would find the upper half's 32 pages too early or not at all
 */
static void test_one_page(void)
{
    static const uint64_t pages[] = { 0, 31, 32, 63, 64, 95, 96, 200, 255 };

    for (int i = 0; i < ARRAY_SIZE(pages); i++) {
        uint64_t bitmap[WORDS] = { 0 };
        uint64_t first, end;

        set_pages(bitmap, pages[i], pages[i] + 1);
        g_assert_true(whpx_dirty_next_run(bitmap, WORDS * 64, 0, &first,
                                          &end));
        g_assert_cmpuint(first, ==, pages[i]);
        g_assert_cmpuint(end, ==, pages[i] + 1);
        g_assert_cmpuint(check_walk(bitmap, WORDS * 64), ==, 1);
    }
}

/* Runs that start, end or lie across the words' bounds */
static void test_runs(void)
{
    uint64_t bitmap[WORDS] = { 0 };

    set_pages(bitmap, 0, 3);
    set_pages(bitmap, 30, 34);
    set_pages(bitmap, 60, 130);
    set_pages(bitmap, 191, 192);
    set_pages(bitmap, 193, 256);
    g_assert_cmpuint(check_walk(bitmap, WORDS * 64), ==, 5);

    memset(bitmap, 0xff, sizeof(bitmap));
    g_assert_cmpuint(check_walk(bitmap, WORDS * 64), ==, 1);
}

/* Bits past the range's last page, in its last word, are not its pages */
static void test_last_word(void)
{
    uint64_t bitmap[WORDS] = { 0 };
    uint64_t first, end;

    memset(bitmap, 0xff, sizeof(bitmap));
    g_assert_true(whpx_dirty_next_run(bitmap, 70, 0, &first, &end));
    g_assert_cmpuint(first, ==, 0);
    g_assert_cmpuint(end, ==, 70);

    memset(bitmap, 0, sizeof(bitmap));
    set_pages(bitmap, 70, 80);
    g_assert_false(whpx_dirty_next_run(bitmap, 70, 0, &first, &end));
}

/* Two slow queries within the span end the queries; fast ones never do */
static void test_slow(void)
{
    const int64_t slow = WHPX_DIRTY_QUERY_SLOW_NS;
    const int64_t span = WHPX_DIRTY_QUERY_SPAN_NS;
    int64_t last = 0, now = 5;

    for (int i = 0; i < 1000; i++) {
        now += 1000;
        g_assert_false(whpx_dirty_query_too_slow(&last, now, slow - 1));
    }

    /* The first slow one, then one each time the span has passed */
    for (int i = 0; i < 3; i++) {
        now += span + 1;
        g_assert_false(whpx_dirty_query_too_slow(&last, now, 200 * slow));
    }

    /* Fast ones between two slow ones do not part them */
    g_assert_false(whpx_dirty_query_too_slow(&last, now + 1, 1));
    g_assert_true(whpx_dirty_query_too_slow(&last, now + span, slow));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/whpx-dirty/none", test_none);
    g_test_add_func("/whpx-dirty/one-page", test_one_page);
    g_test_add_func("/whpx-dirty/runs", test_runs);
    g_test_add_func("/whpx-dirty/last-word", test_last_word);
    g_test_add_func("/whpx-dirty/slow", test_slow);
    return g_test_run();
}
