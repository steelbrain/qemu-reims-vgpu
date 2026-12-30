/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A gate before the hypervisor's run call, by which a device's thread keeps
 * the guest's vCPUs from running for a moment, without the BQL.
 *
 * The reims-graphics device needs it where a host graphics API writes pages
 * of the guest's back as it found them: a store of the guest's in between
 * would be lost. An accelerator whose vCPU threads call the hypervisor to run
 * the guest (WHPX, HVF) sets the gate up and marks each call; a vCPU between
 * two calls, one that carries out a device access for however long among them,
 * is not waited for, it only may not go back in. pause_all_vcpus() would need
 * the BQL and wait for that access; start_exclusive() waits for it too.
 */

#ifndef SYSTEM_VCPU_GATE_H
#define SYSTEM_VCPU_GATE_H

#include "qemu/queue.h"

/*
 * The longest a vCPU waits at the gate, in milliseconds: past it, all go on
 * though a hold lasts, reported once, so no fault of a holder hangs the guest.
 *
 * The guest's clocks go on meanwhile, and a kernel panics where a CPU waits too
 * long by them for another. An arm64 macOS does after 125 ms for a ticket lock,
 * which it doesn't stretch in a VM. So the limit is below that, unless the
 * accelerator says that its guests bear more (vcpu_gate_set_limit()), or that
 * it has their clocks leave out a long hold (vcpu_gate_set_clock()): then it is
 * the longer one.
 */
#define VCPU_GATE_WAIT_MAX_MS 90
#define VCPU_GATE_WAIT_LONG_MS 5000

/* From so many milliseconds on the guest's clocks leave a hold out */
#define VCPU_GATE_SEEN_MS 50

/* A vCPU at the gate, its thread's alone but for in_guest */
typedef struct VcpuGateSlot {
    /* What the kick is given */
    void *opaque;
    /* Whether the thread is in the hypervisor's run call, or about to call */
    bool in_guest;
    /* When it began to wait at the gate, or 0. Changed with the gate's lock */
    int64_t waits_since;
    /* What the guest's clocks were to leave out of that wait. With the lock */
    int64_t left_out;
#ifdef _WIN32
    /* The vCPU's thread, and its priority while a hold has it raised */
    void *thread;
    int priority;
    bool raised;
#endif
    QLIST_ENTRY(VcpuGateSlot) next;
} VcpuGateSlot;

/*
 * Sets the gate up, once, before the first vCPU: @kick has a vCPU's run call
 * return, or its next one return at once, on any thread. It is called again
 * until the call has returned, so one that is lost does no harm; it takes no
 * lock its caller or a vCPU's thread may hold.
 */
void vcpu_gate_init(void (*kick)(void *opaque));

/*
 * The guest bears it that its vCPUs wait for @ms with its clocks going on.
 * Before the first vCPU.
 */
void vcpu_gate_set_limit(int ms);

/*
 * The accelerator can have the guest's clocks leave out a hold, so the vCPUs
 * wait for VCPU_GATE_WAIT_LONG_MS at most. Before the first vCPU.
 *
 * The guest's time of day is then late by what was left out. A guest that says
 * that it sets its own (qemu_guest_sets_clock()) is told to by its device, by
 * vcpu_gate_left_out(). For one that has not said so, as macOS early in its
 * start, a hold is left out only once it, or a vCPU's wait that it is part of,
 * comes to VCPU_GATE_SEEN_MS: there are few, and a time of day that is late by
 * them does less harm than a lost write.
 *
 * @leave_out is called as a hold ends, or runs out, before any vCPU goes on:
 * every clock the guest reads or is woken by, on each vCPU, is to go on as if
 * the last @ns nanoseconds had not been. What the host compares with those
 * clocks, as to tell that it slept, moves by the same.
 *
 * Without @stop, @ns is the time since all vCPUs were seen outside, so no clock
 * goes back. It is not called where the hold took less than VCPU_GATE_SEEN_MS,
 * and no vCPU has waited for that long, by this hold and those before it
 * between which it did not get in.
 *
 * @stop is for a hypervisor that has to be told while its clocks are to stand.
 * It is called once the guest has stood still for @stop_after_ms, or as soon as
 * a vCPU has waited for VCPU_GATE_SEEN_MS, by holds before and for the others
 * to leave the guest too. That is on the thread of a vCPU that waits, with none
 * in the guest. True where the clocks stand:
 * @leave_out then has them go on, with the time since. False where they do not:
 * it is called again a millisecond later, and until it says yes the hold is
 * limited as if there were no such clock, and no @leave_out follows. The guest
 * sees the time until all vCPUs were outside, and that until they stood.
 *
 * Both are called with the gate's lock held, and take none that a holder or a
 * vCPU's thread may hold.
 */
void vcpu_gate_set_clock(int stop_after_ms, bool (*stop)(void),
                         void (*leave_out)(int64_t ns));

/*
 * The vCPU of @slot, which @opaque names to the kick, comes, on its own thread,
 * and goes.
 */
void vcpu_gate_add(VcpuGateSlot *slot, void *opaque);
void vcpu_gate_remove(VcpuGateSlot *slot);

/*
 * Around the run call, on the vCPU's thread, with no lock held that a holder
 * may wait for: enter waits while the guest is held. Outside the marks of
 * accel_cpu_ioctl_begin(), so that who holds those back waits for no holder.
 */
void vcpu_gate_enter(VcpuGateSlot *slot);
void vcpu_gate_leave(VcpuGateSlot *slot);

/*
 * Whether the accelerator has a gate: never where this says no can a hold
 * succeed. It is known once the accelerator is there, before any device.
 */
bool vcpu_gate_can_hold(void);

/*
 * Holds the guest: returns true once no vCPU runs, and none does until the
 * matching vcpu_gate_release, up to the vCPUs' longest wait. Holds nest and may
 * overlap, from any threads. On any thread, a vCPU's own among them outside
 * its run call, with the BQL or without it.
 *
 * False, with nothing held, where the accelerator has no gate, a vCPU does not
 * leave the guest within 50 ms, a vCPU has waited for a quarter of its longest
 * already by other holds, or the guest goes on beside a hold that lasts too
 * long. But for the first it is worth asking again, after some milliseconds in
 * which the vCPUs run.
 *
 * On Windows the thread runs at a raised priority until it releases the hold.
 */
bool G_GNUC_WARN_UNUSED_RESULT vcpu_gate_hold(void);

/*
 * Ends a hold, on the thread that began it. True where no vCPU ran from
 * vcpu_gate_hold() on. False where one had waited for too long and all went on:
 * what the holder did meanwhile was not alone with the guest's memory.
 */
bool G_GNUC_WARN_UNUSED_RESULT vcpu_gate_release(void);

/*
 * How long the guest's clocks have left out so far, in nanoseconds: its time of
 * day is late by that until it sets it. On any thread.
 */
int64_t vcpu_gate_left_out(void);

/*
 * Whether the guest's time of day has come to be half a second late since
 * @told, what vcpu_gate_left_out() was as the guest was last told to set it.
 * Never while it does not listen, as a macOS whose driver has not started: once
 * it does, all that was left out until then counts. On any thread.
 */
bool vcpu_gate_clock_is_late(const int64_t *told);

/*
 * Notes in @told that the guest is told now. False, with nothing noted, where
 * it does not listen. @told is one thread's to change, and any may read it.
 */
bool vcpu_gate_note_told(int64_t *told);

#endif /* SYSTEM_VCPU_GATE_H */
