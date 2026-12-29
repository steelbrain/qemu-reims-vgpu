/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A gate before the hypervisor's run call (system/vcpu-gate.h).
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "system/vcpu-gate.h"

/* The longest a hold waits for the vCPUs to leave the guest, in ms */
#define LEAVE_MAX_MS 100

/*
 * Where a vCPU has waited for so long, by holds that overlap or follow each
 * other before it gets in, no further hold begins. So each has at least the
 * rest of VCPU_GATE_WAIT_MAX_MS for itself.
 */
#define BEGIN_MAX_MS (VCPU_GATE_WAIT_MAX_MS / 2)

static struct {
    /* Whether vcpu_gate_init ran: the fields below are made */
    bool made;
    void (*kick)(void *opaque);
    /* Of the fields below, and of each change of holds */
    QemuMutex lock;
    /* The last vCPU in the guest left it while it is held */
    QemuCond out;
    /* The last hold ended */
    QemuCond go;
    /* The holds that last: read with no lock at the gate */
    unsigned int holds;
    /* One lasted too long: the guest goes on until all have ended */
    bool overrun;
    QLIST_HEAD(, VcpuGateSlot) slots;
} gate;

void vcpu_gate_init(void (*kick)(void *opaque))
{
    g_assert(!gate.made);
    qemu_mutex_init(&gate.lock);
    qemu_cond_init(&gate.out);
    qemu_cond_init(&gate.go);
    QLIST_INIT(&gate.slots);
    gate.kick = kick;
    qatomic_store_release(&gate.made, true);
}

void vcpu_gate_add(VcpuGateSlot *slot, void *opaque)
{
    slot->opaque = opaque;
    slot->in_guest = false;
    slot->waits_since = 0;
    qemu_mutex_lock(&gate.lock);
    QLIST_INSERT_HEAD(&gate.slots, slot, next);
    qemu_mutex_unlock(&gate.lock);
}

void vcpu_gate_remove(VcpuGateSlot *slot)
{
    qemu_mutex_lock(&gate.lock);
    QLIST_REMOVE(slot, next);
    qemu_mutex_unlock(&gate.lock);
}

/*
 * Waits until no hold lasts. True where one did for as long as a vCPU waits, from
 * when on none waits for it: then the thread counts as in the guest, by the
 * lock, so that a hold which begins once that one has ended sees it there.
 */
static bool vcpu_gate_wait(VcpuGateSlot *slot)
{
    int64_t left;
    int64_t end;
    bool goes;

    qemu_mutex_lock(&gate.lock);
    if (!slot->waits_since) {
        slot->waits_since = get_clock();
    }
    end = slot->waits_since + VCPU_GATE_WAIT_MAX_MS * SCALE_MS;
    while (gate.holds && !gate.overrun) {
        left = end - get_clock();
        if (left <= 0) {
            error_report_once("the guest was held for over %d ms, and runs "
                              "on: a write of its own may be lost",
                              VCPU_GATE_WAIT_MAX_MS);
            gate.overrun = true;
            qemu_cond_broadcast(&gate.go);
            break;
        }
        /* Rounded up: a wait of 0 ms would spin */
        qemu_cond_timedwait(&gate.go, &gate.lock,
                            DIV_ROUND_UP(left, SCALE_MS));
    }
    goes = gate.overrun;
    if (goes) {
        qatomic_set(&slot->in_guest, true);
    }
    qemu_mutex_unlock(&gate.lock);
    return goes;
}

void vcpu_gate_enter(VcpuGateSlot *slot)
{
    do {
        qatomic_set(&slot->in_guest, true);
        /*
         * Pairs with the barrier in vcpu_gate_hold: this thread sees the hold,
         * or the hold sees the thread in the guest and kicks it.
         */
        smp_mb();
        if (likely(!qatomic_read(&gate.holds))) {
            break;
        }
        vcpu_gate_leave(slot);
    } while (!vcpu_gate_wait(slot));

    if (unlikely(slot->waits_since)) {
        qemu_mutex_lock(&gate.lock);
        slot->waits_since = 0;
        qemu_mutex_unlock(&gate.lock);
    }
}

void vcpu_gate_leave(VcpuGateSlot *slot)
{
    qatomic_store_release(&slot->in_guest, false);
    /* As vcpu_gate_enter's: this thread sees the hold, or it sees this. */
    smp_mb();
    if (unlikely(qatomic_read(&gate.holds))) {
        qemu_mutex_lock(&gate.lock);
        qemu_cond_broadcast(&gate.out);
        qemu_mutex_unlock(&gate.lock);
    }
}

bool vcpu_gate_can_hold(void)
{
    return qatomic_load_acquire(&gate.made);
}

/* Ends a hold, with the lock held. */
static void vcpu_gate_end_hold(void)
{
    g_assert(gate.holds);
    qatomic_set(&gate.holds, gate.holds - 1);
    if (!gate.holds) {
        gate.overrun = false;
        qemu_cond_broadcast(&gate.go);
    }
}

bool vcpu_gate_hold(void)
{
    int64_t end = get_clock() + LEAVE_MAX_MS * SCALE_MS;
    VcpuGateSlot *slot;
    int64_t late = get_clock() - BEGIN_MAX_MS * SCALE_MS;
    bool inside;
    bool no;

    if (!vcpu_gate_can_hold()) {
        return false;
    }
    qemu_mutex_lock(&gate.lock);
    no = gate.overrun;
    QLIST_FOREACH(slot, &gate.slots, next) {
        no = no || (slot->waits_since && slot->waits_since < late);
    }
    if (no) {
        qemu_mutex_unlock(&gate.lock);
        return false;
    }
    qatomic_set(&gate.holds, gate.holds + 1);
    /* Pairs with the barriers in vcpu_gate_enter and vcpu_gate_leave. */
    smp_mb();
    for (;;) {
        inside = false;
        QLIST_FOREACH(slot, &gate.slots, next) {
            if (qatomic_load_acquire(&slot->in_guest)) {
                inside = true;
                gate.kick(slot->opaque);
            }
        }
        if (!inside || get_clock() >= end) {
            break;
        }
        qemu_cond_timedwait(&gate.out, &gate.lock, 1);
    }
    /* The vCPUs may go on beside another hold that ran out meanwhile. */
    no = inside || gate.overrun;
    if (no) {
        vcpu_gate_end_hold();
    }
    qemu_mutex_unlock(&gate.lock);
    return !no;
}

bool vcpu_gate_release(void)
{
    bool lasted;

    qemu_mutex_lock(&gate.lock);
    lasted = !gate.overrun;
    vcpu_gate_end_hold();
    qemu_mutex_unlock(&gate.lock);
    return lasted;
}
