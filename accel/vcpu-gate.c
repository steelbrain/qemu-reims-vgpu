/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A gate before the hypervisor's run call (system/vcpu-gate.h).
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "system/guest-clock.h"
#include "system/vcpu-gate.h"

/*
 * The longest a hold waits for the vCPUs to leave the guest, in ms. The guest's
 * clocks show it always, so who asks again lets the vCPUs run before.
 */
#define LEAVE_MAX_MS 50

/*
 * The longest a vCPU waits by the host's clock, where the guest's leave a hold
 * out. In ns
 */
#define WAIT_LONG_NS (VCPU_GATE_WAIT_LONG_MS * (int64_t)SCALE_MS)

/* So late the guest's time of day may be by what its clocks left out. In ns */
#define CLOCK_LATE_MAX (NANOSECONDS_PER_SECOND / 2)

/* So many holds that ran out are said, each */
#define RAN_OUT_SAID_MAX 16

static struct {
    /* Whether vcpu_gate_init ran: the fields below are made */
    bool made;
    void (*kick)(void *opaque);
    /* The longest a vCPU waits by the guest's clocks, in ns */
    int64_t limit;
    /* As vcpu_gate_set_clock(), @stop_after in ns */
    int64_t stop_after;
    bool (*stop)(void);
    void (*leave_out)(int64_t ns);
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
    /* When the guest was seen still by the holds that last, or 0 */
    int64_t still_since;
    /* When @stop had the clocks stand since then, or 0 */
    int64_t stopped_since;
    /* Whether it failed the last time, and when it is asked again */
    bool stop_failed;
    int64_t stop_again;
    /* All that @leave_out was told of */
    int64_t left_out;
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
    vcpu_gate_set_limit(VCPU_GATE_WAIT_MAX_MS);
    qatomic_store_release(&gate.made, true);
}

void vcpu_gate_set_limit(int ms)
{
    gate.limit = ms * (int64_t)SCALE_MS;
}

void vcpu_gate_set_clock(int stop_after_ms, bool (*stop)(void),
                         void (*leave_out)(int64_t ns))
{
    gate.stop_after = stop_after_ms * (int64_t)SCALE_MS;
    gate.stop = stop;
    gate.leave_out = leave_out;
}

/*
 * Windows gives a thread that is ready to run a CPU late where all are taken: a
 * vCPU's that was kicked to leave the guest, and the holder's, for whose whole
 * hold the guest stands still. Both run at a raised priority meanwhile. Where
 * a vCPU's thread is to call @stop in time, the vCPUs' do for the whole hold.
 */
#ifdef _WIN32
static __thread unsigned int holder_depth;
static __thread int holder_priority;

static void raise_holder(void)
{
    if (!holder_depth++) {
        holder_priority = GetThreadPriority(GetCurrentThread());
        if (holder_priority < THREAD_PRIORITY_TIME_CRITICAL) {
            SetThreadPriority(GetCurrentThread(),
                              THREAD_PRIORITY_TIME_CRITICAL);
        }
    }
}

static void put_back_holder(void)
{
    if (holder_depth && !--holder_depth &&
        holder_priority < THREAD_PRIORITY_TIME_CRITICAL) {
        SetThreadPriority(GetCurrentThread(), holder_priority);
    }
}

/* With the lock held, as put_back_vcpus */
static void raise_vcpu(VcpuGateSlot *slot)
{
    if (!slot->raised && slot->thread) {
        slot->priority = GetThreadPriority(slot->thread);
        slot->raised = slot->priority < THREAD_PRIORITY_TIME_CRITICAL &&
            SetThreadPriority(slot->thread, THREAD_PRIORITY_TIME_CRITICAL);
    }
}

static void put_back_vcpus(void)
{
    VcpuGateSlot *slot;

    QLIST_FOREACH(slot, &gate.slots, next) {
        if (slot->raised) {
            SetThreadPriority(slot->thread, slot->priority);
            slot->raised = false;
        }
    }
}
#else
static void raise_holder(void) { }
static void put_back_holder(void) { }
static void raise_vcpu(VcpuGateSlot *slot) { }
static void put_back_vcpus(void) { }
#endif

void vcpu_gate_add(VcpuGateSlot *slot, void *opaque)
{
    slot->opaque = opaque;
    slot->in_guest = false;
    slot->waits_since = 0;
    slot->left_out = 0;
#ifdef _WIN32
    slot->raised = false;
    slot->thread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION,
                              FALSE, GetCurrentThreadId());
#endif
    qemu_mutex_lock(&gate.lock);
    QLIST_INSERT_HEAD(&gate.slots, slot, next);
    qemu_mutex_unlock(&gate.lock);
}

void vcpu_gate_remove(VcpuGateSlot *slot)
{
    qemu_mutex_lock(&gate.lock);
    QLIST_REMOVE(slot, next);
    qemu_mutex_unlock(&gate.lock);
#ifdef _WIN32
    if (slot->thread) {
        CloseHandle(slot->thread);
        slot->thread = NULL;
    }
#endif
}

/* How long @slot has waited by the guest's clocks, or 0. With the lock held */
static int64_t vcpu_gate_seen(const VcpuGateSlot *slot, int64_t now)
{
    return slot->waits_since ? now - slot->waits_since - slot->left_out : 0;
}

/* Whether the guest's clocks can leave out a hold. With the lock held */
static bool vcpu_gate_has_clock(void)
{
    return gate.stopped_since || (gate.leave_out && !gate.stop_failed);
}

/*
 * How long the guest stands still before its clocks do, in ns. Where nothing
 * puts its time of day right, only a hold its kernel might not bear is left out
 */
static int64_t vcpu_gate_stop_after(void)
{
    return qemu_guest_sets_clock() ? gate.stop_after :
        MAX(gate.stop_after, VCPU_GATE_SEEN_MS * SCALE_MS);
}

/*
 * When the clocks of the guest, which stands still, are to stand. A vCPU has
 * waited already: by holds before, and for the last one to leave the guest. So
 * the one that has seen the most counts, and not this hold alone.
 */
static int64_t vcpu_gate_stop_at(void)
{
    int64_t at = gate.still_since + vcpu_gate_stop_after();
    VcpuGateSlot *slot;

    QLIST_FOREACH(slot, &gate.slots, next) {
        if (slot->waits_since) {
            at = MIN(at, slot->waits_since + slot->left_out +
                     VCPU_GATE_SEEN_MS * SCALE_MS);
        }
    }
    return MAX(at, gate.stop_again);
}

/*
 * Whether clocks that nothing has stand are to leave out what the guest stood
 * still for until @now: it, or what a vCPU has seen with it, is long. With the
 * lock held
 */
static bool vcpu_gate_is_long(int64_t now)
{
    VcpuGateSlot *slot;

    if (now - gate.still_since >= VCPU_GATE_SEEN_MS * SCALE_MS) {
        return true;
    }
    QLIST_FOREACH(slot, &gate.slots, next) {
        if (vcpu_gate_seen(slot, now) >= VCPU_GATE_SEEN_MS * SCALE_MS) {
            return true;
        }
    }
    return false;
}

/* Since when a hold has the guest's clocks stand, or @now where none does */
static int64_t vcpu_gate_clocks_stand(int64_t now)
{
    if (!gate.still_since || !vcpu_gate_has_clock()) {
        return now;
    }
    if (gate.stop) {
        return gate.stopped_since ? gate.stopped_since : now;
    }
    return vcpu_gate_is_long(now) ? gate.still_since : now;
}

/* The guest, which stood still, is about to go on. With the lock held */
static void vcpu_gate_goes_on(void)
{
    int64_t now = get_clock();
    int64_t from = gate.stop ? gate.stopped_since : gate.still_since;
    bool has_clock = vcpu_gate_has_clock();
    VcpuGateSlot *slot;
    bool tell;

    if (!gate.still_since) {
        return;
    }
    tell = gate.stop || vcpu_gate_is_long(now);
    gate.still_since = 0;
    gate.stopped_since = 0;
    gate.stop_failed = false;
    gate.stop_again = 0;
    if (!has_clock || !from || !tell) {
        return;
    }
    gate.leave_out(now - from);
    gate.left_out += now - from;
    QLIST_FOREACH(slot, &gate.slots, next) {
        /* One that came to the gate during the hold waited for less */
        slot->left_out += MIN(now - from, vcpu_gate_seen(slot, now));
    }
}

/*
 * Waits until no hold lasts. True where one did for as long as a vCPU waits,
 * from when on none waits for it: then the thread counts as in the guest, by
 * the lock, so that a hold which begins once that one has ended sees it there.
 */
static bool vcpu_gate_wait(VcpuGateSlot *slot)
{
    static unsigned int said;
    int64_t left, now, stop_in, ran_out = 0;
    const char *clocks = "";
    bool goes, say = false;

    qemu_mutex_lock(&gate.lock);
    if (!slot->waits_since) {
        slot->waits_since = get_clock();
        slot->left_out = 0;
    }
    while (gate.holds && !gate.overrun) {
        now = get_clock();
        if (vcpu_gate_has_clock()) {
            left = slot->waits_since + WAIT_LONG_NS - now;
        } else {
            left = gate.limit - vcpu_gate_seen(slot, now);
        }
        if (left <= 0) {
            ran_out = now - slot->waits_since;
            clocks = vcpu_gate_has_clock() ? "" : gate.stop_failed ?
                " while its clocks do not stop" : " while its clocks go on";
            say = said < RAN_OUT_SAID_MAX;
            said += say;
            vcpu_gate_goes_on();
            put_back_vcpus();
            gate.overrun = true;
            qemu_cond_broadcast(&gate.go);
            break;
        }
        if (gate.stop && !gate.stopped_since) {
            /* Where a vCPU is still in the guest: look again soon. */
            stop_in = gate.still_since ? vcpu_gate_stop_at() - now : SCALE_MS;
            if (stop_in <= 0) {
                gate.stop_failed = !gate.stop();
                if (gate.stop_failed) {
                    gate.stop_again = get_clock() + SCALE_MS;
                } else {
                    gate.stopped_since = get_clock();
                }
                continue;
            }
            left = MIN(left, stop_in);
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
    /* Without the lock: this blocks where the log's disk or reader is late. */
    if (say) {
        error_report("the guest was held for %" PRId64 " ms, the most it can be"
                     "%s, and runs on: a write of its own may be lost",
                     ran_out / SCALE_MS, clocks);
    }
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
        if (likely(!qatomic_load_acquire(&gate.holds))) {
            break;
        }
        vcpu_gate_leave(slot);
    } while (!vcpu_gate_wait(slot));

    if (unlikely(slot->waits_since)) {
        qemu_mutex_lock(&gate.lock);
        slot->waits_since = 0;
        slot->left_out = 0;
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
    if (gate.holds == 1) {
        vcpu_gate_goes_on();
        put_back_vcpus();
    }
    /* A vCPU that goes in sees what the clocks were to leave out. */
    qatomic_store_release(&gate.holds, gate.holds - 1);
    if (!gate.holds) {
        gate.overrun = false;
        qemu_cond_broadcast(&gate.go);
    }
}

bool vcpu_gate_hold(void)
{
    VcpuGateSlot *slot;
    int64_t now, stand, end;
    bool inside;
    bool no;

    if (!vcpu_gate_can_hold()) {
        return false;
    }
    raise_holder();
    qemu_mutex_lock(&gate.lock);
    now = get_clock();
    stand = vcpu_gate_clocks_stand(now);
    end = now + LEAVE_MAX_MS * SCALE_MS;
    no = gate.overrun;
    QLIST_FOREACH(slot, &gate.slots, next) {
        /*
         * One has waited, by holds that overlap or follow each other before it
         * gets in. So this one has the rest of the vCPUs' wait for itself.
         */
        no = no || (slot->waits_since &&
                    (now - slot->waits_since > WAIT_LONG_NS / 4 ||
                     vcpu_gate_seen(slot, stand) > gate.limit / 4));
    }
    if (no) {
        goto out;
    }
    qatomic_set(&gate.holds, gate.holds + 1);
    /* Pairs with the barriers in vcpu_gate_enter and vcpu_gate_leave. */
    smp_mb();
    for (;;) {
        inside = false;
        QLIST_FOREACH(slot, &gate.slots, next) {
            if (qatomic_load_acquire(&slot->in_guest)) {
                inside = true;
                raise_vcpu(slot);
                gate.kick(slot->opaque);
            }
        }
        if (!inside || get_clock() >= end) {
            break;
        }
        qemu_cond_timedwait(&gate.out, &gate.lock, 1);
    }
    if (!gate.stop || gate.overrun) {
        put_back_vcpus();
    }
    /* The vCPUs may go on beside another hold that ran out meanwhile. */
    no = inside || gate.overrun;
    if (no) {
        vcpu_gate_end_hold();
    } else if (!gate.still_since) {
        gate.still_since = get_clock();
    }
out:
    qemu_mutex_unlock(&gate.lock);
    if (no) {
        put_back_holder();
    }
    return !no;
}

bool vcpu_gate_release(void)
{
    bool lasted;

    qemu_mutex_lock(&gate.lock);
    lasted = !gate.overrun;
    vcpu_gate_end_hold();
    qemu_mutex_unlock(&gate.lock);
    put_back_holder();
    return lasted;
}

int64_t vcpu_gate_left_out(void)
{
    int64_t ns;

    if (!vcpu_gate_can_hold()) {
        return 0;
    }
    qemu_mutex_lock(&gate.lock);
    ns = gate.left_out;
    qemu_mutex_unlock(&gate.lock);
    return ns;
}

bool vcpu_gate_clock_is_late(const int64_t *told)
{
    return qemu_guest_sets_clock() &&
        vcpu_gate_left_out() - qatomic_read(told) >= CLOCK_LATE_MAX;
}

bool vcpu_gate_note_told(int64_t *told)
{
    if (!qemu_guest_sets_clock()) {
        return false;
    }
    qatomic_set(told, vcpu_gate_left_out());
    return true;
}
