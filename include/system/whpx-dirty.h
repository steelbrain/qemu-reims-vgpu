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

#endif
