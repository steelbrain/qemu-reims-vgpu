/*
 * QEMU reims-graphics device: which of the guest's RAM the pre-fault takes
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Under WHPX the first touch of a guest page costs the vCPU that makes it
 * about 21 us, on Windows 10.0.26300: an exit to the hypervisor's fault path,
 * which has the host give the page. A guest of 8 GiB touches nearly all its
 * RAM between its start and its first half minute at the desktop, 2 million
 * pages. The pool's pre-fault thread (reims-graphics-pci-prefault.h) asks the
 * hypervisor for those pages ahead of the guest, beside its vCPUs, a slice a
 * call, and only while no piece of the pool waits.
 *
 * What it takes stays within what the guest takes by itself:
 * - no page outside the machine's RAM, and no more than
 *   REIMS_RAM_PREFAULT_MAX of a larger guest's, which touches less of it;
 * - nothing below 1 MiB, whose mapping the chipset changes as the firmware
 *   starts;
 * - nothing once the host has less than a quarter of its memory available,
 *   which is asked before each slice. The rest is then left to the guest's
 *   own touch.
 */

#ifndef HW_DISPLAY_REIMS_RAM_PREFAULT_H
#define HW_DISPLAY_REIMS_RAM_PREFAULT_H

#include "qemu/units.h"

/* The most a call takes, at an address of its multiple. */
#define REIMS_RAM_PREFAULT_SLICE (2 * MiB)
/* The most of a guest's RAM that is taken. */
#define REIMS_RAM_PREFAULT_MAX (8 * GiB)
/* Where the RAM taken starts. */
#define REIMS_RAM_PREFAULT_FLOOR (1 * MiB)
/* A PC has two ranges of RAM; a machine with more has the first ones taken. */
#define REIMS_RAM_PREFAULT_RANGES 8

/* The ranges left to take, in the order they were added. */
typedef struct ReimsRamPrefault {
    struct {
        uint64_t gpa;
        uint64_t size;
    } ranges[REIMS_RAM_PREFAULT_RANGES];
    unsigned count;
    uint64_t added; /* bytes, of all the ranges added */
} ReimsRamPrefault;

/* Adds [@gpa, @gpa + @size) of the machine's RAM, within the bounds above. */
static inline void reims_ram_prefault_add(ReimsRamPrefault *ram, uint64_t gpa,
                                          uint64_t size)
{
    uint64_t end = gpa + size;

    gpa = MAX(gpa, REIMS_RAM_PREFAULT_FLOOR);
    if (gpa >= end || ram->count == REIMS_RAM_PREFAULT_RANGES) {
        return;
    }
    size = MIN(end - gpa, REIMS_RAM_PREFAULT_MAX - ram->added);
    if (size == 0) {
        return;
    }
    ram->ranges[ram->count].gpa = gpa;
    ram->ranges[ram->count].size = size;
    ram->count++;
    ram->added += size;
}

/* The next slice, from *@gpa: its bytes, or 0 where nothing is left. */
static inline uint64_t reims_ram_prefault_next(const ReimsRamPrefault *ram,
                                               uint64_t *gpa)
{
    if (ram->count == 0) {
        return 0;
    }
    *gpa = ram->ranges[0].gpa;
    return MIN(ram->ranges[0].size,
               REIMS_RAM_PREFAULT_SLICE - *gpa % REIMS_RAM_PREFAULT_SLICE);
}

/*
 * The first @size bytes of what is left are done, at most the next slice's:
 * nothing where an end came meanwhile.
 */
static inline void reims_ram_prefault_took(ReimsRamPrefault *ram,
                                           uint64_t size)
{
    if (ram->count == 0) {
        return;
    }
    ram->ranges[0].gpa += size;
    ram->ranges[0].size -= size;
    if (ram->ranges[0].size == 0) {
        ram->count--;
        memmove(&ram->ranges[0], &ram->ranges[1],
                ram->count * sizeof(ram->ranges[0]));
    }
}

/* Leaves the rest to the guest's own touch. */
static inline void reims_ram_prefault_end(ReimsRamPrefault *ram)
{
    ram->count = 0;
}

/*
 * Whether a host with @total bytes of memory, @available of them free or
 * freed at once, has a slice to spare.
 */
static inline bool reims_ram_prefault_spares(uint64_t total,
                                             uint64_t available)
{
    return available >= total / 4 + REIMS_RAM_PREFAULT_SLICE;
}

#endif
