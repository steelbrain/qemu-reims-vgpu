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
 */
#define VCPU_GATE_WAIT_MAX_MS 250

/* A vCPU at the gate, its thread's alone but for in_guest */
typedef struct VcpuGateSlot {
    /* What the kick is given */
    void *opaque;
    /* Whether the thread is in the hypervisor's run call, or about to call */
    bool in_guest;
    /* When it began to wait at the gate, or 0. Changed with the gate's lock */
    int64_t waits_since;
    QLIST_ENTRY(VcpuGateSlot) next;
} VcpuGateSlot;

/*
 * Sets the gate up, once, before the first vCPU: @kick has a vCPU's run call
 * return, or its next one return at once, on any thread. It is called again
 * until the call has returned, so one that is lost does no harm; it takes no
 * lock its caller or a vCPU's thread may hold.
 */
void vcpu_gate_init(void (*kick)(void *opaque));

/* The vCPU of @slot, which @opaque names to the kick, comes and goes. */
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
 * matching vcpu_gate_release, up to VCPU_GATE_WAIT_MAX_MS. Holds nest and may
 * overlap, from any threads. On any thread, a vCPU's own among them outside
 * its run call, with the BQL or without it. The guest's clocks go on. False,
 * with nothing held, where the accelerator has no gate, a vCPU does not leave
 * the guest within 100 ms, a vCPU has waited for half of the limit already by
 * other holds, or the guest goes on beside a hold that lasts too long.
 */
bool G_GNUC_WARN_UNUSED_RESULT vcpu_gate_hold(void);

/*
 * Ends a hold. True where no vCPU ran from vcpu_gate_hold() on. False where one
 * had waited for VCPU_GATE_WAIT_MAX_MS and all went on: what the holder did
 * meanwhile was not alone with the guest's memory.
 */
bool G_GNUC_WARN_UNUSED_RESULT vcpu_gate_release(void);

#endif /* SYSTEM_VCPU_GATE_H */
