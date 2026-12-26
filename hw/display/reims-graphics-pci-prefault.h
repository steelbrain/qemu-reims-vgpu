/*
 * QEMU reims-graphics device: the pre-fault of the pool and the guest's RAM
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A pool piece's first touch by the guest takes one second-level fault a
 * 4 KiB page: 140,289 of them for a 548 MiB piece, about 180-260 ms on KVM
 * and 1.3 s on WHPX. Once the piece is in the guest and its add answered,
 * one thread of the VM's fills the second-level tables for it ahead of the
 * guest's touch, so the guest's first touch takes no fault: the populate.
 * The answer never waits for it.
 *
 * The thread takes the pieces lowest address first, each in 2 MiB slices,
 * one call a slice, and stops a piece between slices at its removal. Each
 * call holds what a slot change waits for (KVM's SRCU, WHPX's partition
 * map), so a slice bounds that wait, but for a fault that waits: a fault on
 * the GPU's memory waits while its driver allocates, which held a call for
 * 119 ms as the host compacted its memory. The accelerator's part, the call,
 * is a ReimsGraphicsPrefaultOps: KVM's KVM_PRE_FAULT_MEMORY on a vCPU of the
 * thread's own that never runs (reims-graphics-pci-kvm.c), or WHPX's
 * WHvAdviseGpaRange populate (whpx_populate).
 *
 * A pool piece's map and unmap run on the library's thread, outside the BQL:
 * on KVM its slot's making and delete (kvm_map_ahead, kvm_unmap_before_del),
 * on WHPX its map and unmap (whpx_map_ahead, whpx_unmap_before_del). On KVM
 * each pauses the populate first, so that no further call starts: the pause
 * signals the call in flight, which ends once the fault it is in does, and the
 * slot change waits for no more than that. On WHPX a map or unmap waits for the
 * slice in flight, and the populate takes no pause.
 *
 * On WHPX the thread also takes the guest's own RAM, slice by slice, while no
 * piece of the pool is queued (reims-ram-prefault.h says how much, and what
 * it leaves alone): a slice more is the most a piece waits for it. KVM's
 * guest has its RAM made before it starts (reims-ctl's prealloc), so the
 * thread takes none there.
 */

#ifndef HW_DISPLAY_REIMS_GRAPHICS_PCI_PREFAULT_H
#define HW_DISPLAY_REIMS_GRAPHICS_PCI_PREFAULT_H

#include "exec/hwaddr.h"
#include "qemu/units.h"

/* The most a call populates: what a slot change waits for, at most. */
#define REIMS_GRAPHICS_PREFAULT_SLICE (2 * MiB)

typedef struct ReimsGraphicsPrefaultOps {
    /*
     * On the populate thread, once, before any call: false, with @errp
     * set, where it cannot populate.
     */
    bool (*start)(Error **errp);
    /*
     * On the populate thread: populates [@gpa, @gpa + @size), at most one
     * slice. The bytes done from @gpa (> 0), or a negative errno where
     * none were. *@cut is set where the call ran into its time limit.
     */
    int64_t (*populate)(hwaddr gpa, uint64_t size, bool *cut);
    /*
     * Any thread: signals the populate thread, so that the call it is in
     * ends after the page it is at, with what it has done (-EINTR where it did
     * nothing). NULL where a slot change waits for at most the slice in
     * flight: a pause and its resume then do nothing.
     */
    void (*kick)(void);
    /*
     * On the populate thread, before each slice of the guest's RAM: whether
     * the host has the memory to spare. NULL where the thread takes none of
     * the guest's RAM.
     */
    bool (*ram_spared)(void);
} ReimsGraphicsPrefaultOps;

typedef struct ReimsGraphicsPrefault ReimsGraphicsPrefault;

/*
 * The VM's populate thread, under the BQL: made at the first call, which
 * waits for its start. NULL where the accelerator has no populate or its
 * start failed (a warning says why).
 */
ReimsGraphicsPrefault *reims_graphics_prefault_get(void);

/*
 * Queues [@gpa, @gpa + @size) for the populate, once the guest's address
 * space has it and its add was answered. Any thread.
 */
void reims_graphics_prefault_add(ReimsGraphicsPrefault *pf, hwaddr gpa,
                                 uint64_t size);

/*
 * Drops what is queued of [@gpa, @gpa + @size), and stops the piece in
 * flight there before its next slice. Any thread; it waits for no call.
 */
void reims_graphics_prefault_stop(ReimsGraphicsPrefault *pf, hwaddr gpa,
                                  uint64_t size);

/*
 * Any thread, before a slot change: no call starts until the matching
 * resume, and the call in flight is signalled; returns once none is. A call
 * in a fault that waits ends no sooner than the fault, so the BQL's holder
 * avoids it (reims-pool-asks.h). Pauses nest.
 */
void reims_graphics_prefault_pause(ReimsGraphicsPrefault *pf);
void reims_graphics_prefault_resume(ReimsGraphicsPrefault *pf);

/* Whether the accelerator's part takes the guest's RAM. */
bool reims_graphics_prefault_takes_ram(ReimsGraphicsPrefault *pf);

/*
 * The guest's address space has, or loses, [@gpa, @gpa + @size) of the
 * machine's RAM: behind the accelerator's own map of it, and ahead of its
 * unmap. What is mapped is taken when no piece is queued. Both return at
 * once.
 */
void reims_graphics_prefault_map_ram(ReimsGraphicsPrefault *pf, hwaddr gpa,
                                     uint64_t size);
void reims_graphics_prefault_unmap_ram(ReimsGraphicsPrefault *pf, hwaddr gpa,
                                       uint64_t size);

/*
 * At a quit: the rest of the guest's RAM is left alone. Any thread; it waits
 * for no call, and at most the slice in flight still ends.
 */
void reims_graphics_prefault_stop_ram(ReimsGraphicsPrefault *pf);

/* Traces the thread's totals so far. */
void reims_graphics_prefault_report(ReimsGraphicsPrefault *pf);

#endif
