/*
 * Whether this host's CPU reads and writes 8 bytes at once where Rootstock
 * counts on it.
 *
 * An ARM CPU does so for 8 bytes anywhere inside 16 aligned ones, and for each
 * half of a pair of registers at any multiple of 8. The monitor turns these
 * into plain x86 accesses of 8, 16 and 32 bytes, which goes beyond what the
 * makers promise for every CPU. So one thread stores bytes that are all alike,
 * other ones each time, and another looks for 8 of them that are not.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bitops.h"
#include "qemu/thread.h"
#include "whole.h"

#define PAGE 4096

typedef struct Look {
    uint8_t *at;
    int stored;                 /* bytes at once: 8, 16 or 32 */
    bool ready, stop;
} Look;

static void store(uint8_t *to, int size, uint8_t byte)
{
    uint64_t all[4];

    memset(all, byte, sizeof(all));
    if (size == 8) {
        asm volatile("movq %1, %0" : "=m"(*(uint8_t (*)[8])to) : "r"(all[0]));
    } else if (size == 16) {
        asm volatile("vmovdqu %1, %%xmm0; vmovdqu %%xmm0, %0"
                     : "=m"(*(uint8_t (*)[16])to)
                     : "m"(*(uint8_t (*)[16])all) : "xmm0");
    } else {
        asm volatile("vmovdqu %1, %%ymm0; vmovdqu %%ymm0, %0"
                     : "=m"(*(uint8_t (*)[32])to) : "m"(all) : "xmm0");
    }
}

/* True: one of the values of 8 bytes was made of two stores. */
static bool load_is_torn(const uint8_t *from, int size)
{
    uint64_t seen[4];

    if (size == 8) {
        asm volatile("movq %1, %0" : "=r"(seen[0])
                     : "m"(*(const uint8_t (*)[8])from));
    } else if (size == 16) {
        asm volatile("vmovdqu %1, %%xmm0; vmovdqu %%xmm0, %0"
                     : "=m"(*(uint8_t (*)[16])seen)
                     : "m"(*(const uint8_t (*)[16])from) : "xmm0");
    } else {
        asm volatile("vmovdqu %1, %%ymm0; vmovdqu %%ymm0, %0"
                     : "=m"(seen) : "m"(*(const uint8_t (*)[32])from) : "xmm0");
    }
    for (int i = 0; i < size / 8; i++) {
        if (seen[i] != rol64(seen[i], 8)) {
            return true;
        }
    }
    return false;
}

static void *store_thread(void *opaque)
{
    Look *look = opaque;

    qatomic_set(&look->ready, true);
    for (uint8_t byte = 0; !qatomic_read(&look->stop); ) {
        for (int i = 0; i < 1024; i++) {
            store(look->at, look->stored, ++byte);
        }
    }
    return NULL;
}

/* Looks for @ms. True: a value was torn. */
static bool torn(uint8_t *at, int stored, int loaded, int ms)
{
    Look look = { .at = at, .stored = stored };
    QemuThread thread;
    bool found = false;
    int64_t end;

    memset(at, 0, 32);
    qemu_thread_create(&thread, "whole", store_thread, &look,
                       QEMU_THREAD_JOINABLE);
    while (!qatomic_read(&look.ready)) {
        g_usleep(10);
    }
    end = g_get_monotonic_time() + ms * 1000;
    while (!found && g_get_monotonic_time() < end) {
        for (int i = 0; i < 4096; i++) {
            found |= load_is_torn(at, loaded);
        }
    }
    qatomic_set(&look.stop, true);
    qemu_thread_join(&thread);
    return found;
}

Whole whole_check(void)
{
    enum { EACH = 20, CONTROL = 500 };                  /* ms */
    /* Inside a cache line, over its end and over the end of a page */
    static const int places[] = { 8, 24, 40, 48, 56, PAGE - 16, PAGE - 8 };
    static const int sizes[] = { 16, 32 };
    g_autofree uint8_t *memory = g_malloc0(4 * PAGE);
    uint8_t *page = QEMU_ALIGN_PTR_UP(memory, PAGE);

    for (int at = 1; at < 8; at++) {
        if (torn(page + at, 8, 8, EACH)) {
            return WHOLE_TORN;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(places); i++) {
        for (int s = 0; s < 2; s++) {
            for (int l = 0; l < 2; l++) {
                if (torn(page + places[i], sizes[s], sizes[l], EACH)) {
                    return WHOLE_TORN;
                }
            }
        }
    }
    /* 8 bytes over the end of a line are not whole: that has to be seen. */
    return torn(page + 60, 8, 8, CONTROL) ? WHOLE : WHOLE_UNKNOWN;
}
