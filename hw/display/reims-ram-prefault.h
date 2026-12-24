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
 *
 * Those changes below 1 MiB reach the RAM above it: each has QEMU take the
 * whole range of low RAM out of the hypervisor and map it again, a little
 * longer or shorter, and the new mapping has none of the pages the old one
 * was given. So the ranges follow the guest's address space, map by map: a
 * range mapped again is taken from its start, behind the ranges that wait.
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
/* The refusals after which the hypervisor is asked for no more. */
#define REIMS_RAM_PREFAULT_REFUSALS 8

/* The ranges the guest's address space has, in the order they were mapped. */
typedef struct ReimsRamPrefault {
    struct {
        uint64_t gpa;
        uint64_t size;
        uint64_t done; /* bytes from gpa that are taken, or left for good */
        uint64_t map;  /* which map it came with, from 1 */
    } ranges[REIMS_RAM_PREFAULT_RANGES];
    unsigned count;
    uint64_t maps;     /* the maps so far */
    unsigned refusals; /* the calls that failed on RAM still mapped */
    bool ended;        /* nothing more is taken, whatever is mapped */
} ReimsRamPrefault;

/* One call's worth, of the mapping it was handed out under. */
typedef struct ReimsRamPrefaultSlice {
    uint64_t gpa;
    uint64_t size;
    uint64_t map;
} ReimsRamPrefaultSlice;

/* The bytes of the ranges mapped, within the bounds above. */
static inline uint64_t reims_ram_prefault_mapped(const ReimsRamPrefault *ram)
{
    uint64_t bytes = 0;
    unsigned i;

    for (i = 0; i < ram->count; i++) {
        bytes += ram->ranges[i].size;
    }
    return bytes;
}

/*
 * The guest's address space has [@gpa, @gpa + @size) of the machine's RAM
 * from now on, with none of it taken.
 */
static inline void reims_ram_prefault_map(ReimsRamPrefault *ram, uint64_t gpa,
                                          uint64_t size)
{
    uint64_t end = gpa + size;

    gpa = MAX(gpa, REIMS_RAM_PREFAULT_FLOOR);
    if (ram->ended || gpa >= end || ram->count == REIMS_RAM_PREFAULT_RANGES) {
        return;
    }
    size = MIN(end - gpa,
               REIMS_RAM_PREFAULT_MAX - reims_ram_prefault_mapped(ram));
    if (size == 0) {
        return;
    }
    ram->ranges[ram->count].gpa = gpa;
    ram->ranges[ram->count].size = size;
    ram->ranges[ram->count].done = 0;
    ram->ranges[ram->count].map = ++ram->maps;
    ram->count++;
}

/*
 * The guest's address space loses [@gpa, @gpa + @size), and with it what was
 * taken there. A range goes whole, as it was mapped.
 */
static inline void reims_ram_prefault_unmap(ReimsRamPrefault *ram,
                                            uint64_t gpa, uint64_t size)
{
    unsigned i = 0;

    while (i < ram->count) {
        if (ram->ranges[i].gpa < gpa + size &&
            gpa < ram->ranges[i].gpa + ram->ranges[i].size) {
            ram->count--;
            memmove(&ram->ranges[i], &ram->ranges[i + 1],
                    (ram->count - i) * sizeof(ram->ranges[0]));
        } else {
            i++;
        }
    }
}

/* The next slice, in *@slice, or false where nothing is left. */
static inline bool reims_ram_prefault_next(const ReimsRamPrefault *ram,
                                           ReimsRamPrefaultSlice *slice)
{
    uint64_t gpa;
    unsigned i;

    for (i = 0; i < ram->count; i++) {
        if (ram->ranges[i].done == ram->ranges[i].size) {
            continue;
        }
        gpa = ram->ranges[i].gpa + ram->ranges[i].done;
        slice->gpa = gpa;
        slice->size = MIN(ram->ranges[i].size - ram->ranges[i].done,
                          REIMS_RAM_PREFAULT_SLICE -
                          gpa % REIMS_RAM_PREFAULT_SLICE);
        slice->map = ram->ranges[i].map;
        return true;
    }
    return false;
}

/*
 * @slice was taken: nothing where its mapping went, or an end came, while
 * the hypervisor had it.
 */
static inline void reims_ram_prefault_took(ReimsRamPrefault *ram,
                                           const ReimsRamPrefaultSlice *slice)
{
    unsigned i;

    for (i = 0; i < ram->count; i++) {
        if (ram->ranges[i].map == slice->map) {
            ram->ranges[i].done += slice->size;
        }
    }
}

/* Leaves all that is left, now and later, to the guest's own touch. */
static inline void reims_ram_prefault_end(ReimsRamPrefault *ram)
{
    ram->ended = true;
    ram->count = 0;
}

/*
 * The hypervisor refused @slice. True where its mapping still stands, which
 * is a refusal: the rest of the range is left to the guest until it is
 * mapped again, and the last refusal ends it all. False where the mapping
 * went while the hypervisor had the slice, which says nothing of the next.
 */
static inline bool reims_ram_prefault_refused(ReimsRamPrefault *ram,
                                        const ReimsRamPrefaultSlice *slice)
{
    unsigned i;

    for (i = 0; i < ram->count; i++) {
        if (ram->ranges[i].map == slice->map) {
            ram->ranges[i].done = ram->ranges[i].size;
            if (++ram->refusals == REIMS_RAM_PREFAULT_REFUSALS) {
                reims_ram_prefault_end(ram);
            }
            return true;
        }
    }
    return false;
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
