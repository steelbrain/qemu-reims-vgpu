/*
 * WFE after a load-exclusive waits for the location to change
 *
 * A guest's lock waits with a load-exclusive and a WFE in a loop. A WFE that
 * returned at once made that loop a busy one, each turn of it through QEMU's
 * main loop. Nothing changes the location here, so each WFE lasts its longest,
 * about 2 microseconds.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <minilib.h>

static uint64_t lock[2] __attribute__((aligned(16)));

static uint64_t now(void)
{
    uint64_t t;

    asm volatile("isb; mrs %0, cntvct_el0" : "=r" (t));
    return t;
}

/* The turns that fit into 20 ms. */
#define TURNS(load) ({                                                  \
    uint64_t __hz, __end, __x, __n = 0;                                 \
    asm volatile("mrs %0, cntfrq_el0" : "=r" (__hz));                   \
    __end = now() + __hz / 50;                                          \
    do {                                                                \
        asm volatile(load "\n\twfe" : "=&r" (__x) : "r" (lock)          \
                     : "x9", "memory");                                 \
        __n++;                                                          \
    } while (now() < __end);                                            \
    asm volatile("clrex");                                              \
    __n;                                                                \
})

static int check(const char *what, uint64_t turns)
{
    /* 10,000 of 2 us; one that didn't wait makes several times 20,000. */
    int bad = turns > 20000;

    ml_printf("%s%s: %d turns in 20 ms\n", bad ? "FAIL: " : "", what,
              (int)turns);
    return bad;
}

int main(void)
{
    int errors = 0;

    errors += check("ldxrb", TURNS("ldxrb %w0, [%1]"));
    errors += check("ldaxrh", TURNS("ldaxrh %w0, [%1]"));
    errors += check("ldxr, 32 bits", TURNS("ldxr %w0, [%1]"));
    errors += check("ldaxr, 64 bits", TURNS("ldaxr %0, [%1]"));
    errors += check("ldxp", TURNS("ldxp %0, x9, [%1]"));
    ml_printf(errors ? "FAIL\n" : "OK\n");
    return errors != 0;
}
