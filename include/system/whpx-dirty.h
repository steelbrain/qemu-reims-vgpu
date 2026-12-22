/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The bitmap WHvQueryGpaRangeDirtyBitmap answers: one bit a page, a page's
 * bit in word page / 64 at page % 64, set where the guest wrote the page.
 * Apart from whpx-common.c, which builds on Windows alone, so that every
 * host's unit tests hold it.
 */
#ifndef SYSTEM_WHPX_DIRTY_H
#define SYSTEM_WHPX_DIRTY_H

#include "qemu/host-utils.h"
#include "qemu/timer.h"

/* The first page from @from on, below @pages, whose bit is @set; else @pages */
static inline uint64_t whpx_dirty_find(const uint64_t *bitmap, uint64_t pages,
                                       uint64_t from, bool set)
{
    while (from < pages) {
        uint64_t word = set ? bitmap[from / 64] : ~bitmap[from / 64];

        word &= UINT64_MAX << (from % 64);
        if (word) {
            return MIN(pages, QEMU_ALIGN_DOWN(from, 64) + ctz64(word));
        }
        from = QEMU_ALIGN_DOWN(from, 64) + 64;
    }
    return pages;
}

/*
 * Finds the first run of written pages from page @from on in the @pages pages
 * of @bitmap: true, with the run in @first and @end, the page past its last.
 *
 * physical_memory_set_dirty_lebitmap, which KVM's log goes through, takes an
 * array of unsigned long and counts HOST_LONG_BITS pages for each: on a 64-bit
 * Windows host a long has 32 bits, and it would mark the wrong pages.
 */
static inline bool whpx_dirty_next_run(const uint64_t *bitmap, uint64_t pages,
                                       uint64_t from, uint64_t *first,
                                       uint64_t *end)
{
    *first = whpx_dirty_find(bitmap, pages, from, true);
    *end = whpx_dirty_find(bitmap, pages, *first, false);
    return *first < pages;
}

/*
 * A display's look at its screen queries Hyper-V on the main loop, under the
 * BQL, up to 60 times a second. A query is slow from half a refresh at 60 Hz
 * on: a screen that changes now and then has queries of 4 to 5 ms.
 */
#define WHPX_DIRTY_QUERY_SLOW_NS (8 * SCALE_MS)
/* One slow query may be the host's scheduler; a second this soon is not */
#define WHPX_DIRTY_QUERY_SPAN_NS (10LL * NANOSECONDS_PER_SECOND)

/*
 * Whether queries cost this host too much to go on with, after one that took
 * @took and ended at @now: it and one before it within the span were slow.
 * @last_slow is the last slow query's end, 0 before the first.
 */
static inline bool whpx_dirty_query_too_slow(int64_t *last_slow, int64_t now,
                                             int64_t took)
{
    int64_t before = *last_slow;

    if (took < WHPX_DIRTY_QUERY_SLOW_NS) {
        return false;
    }
    *last_slow = now;
    return before && now - before <= WHPX_DIRTY_QUERY_SPAN_NS;
}

#endif
