/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The gate before the hypervisor's run call (accel/vcpu-gate.c), with threads
 * that stand for vCPUs: a run call returns when kicked, or by itself as at an
 * exit of the guest's.
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "system/vcpu-gate.h"

#define VCPUS 16
#define ROUNDS 200
#define RUNS 100

typedef struct Vcpu {
    VcpuGateSlot slot;
    QemuThread thread;
    /* Whether a kick awaits the run call, or its next one */
    bool kicked;
    /* The kicks still to be lost, as HVF loses one beside an exit */
    unsigned int lost;
    /* The guest's stores */
    uint64_t stores;
    /* How often its run call has returned */
    uint64_t runs;
    /* How long one exit of the vCPU's takes from now, in ms, once */
    int long_exit_ms;
    bool in_long_exit;
    /* Whether it stays in its run call, whatever kicks it */
    bool stuck;
    /* Whether it is asked something, as by run_on_cpu(). By big_lock */
    bool asked;
} Vcpu;

static Vcpu vcpus[VCPUS];
static bool stop;
/* Stands for the BQL, and for what an answer is waited for with */
static QemuMutex big_lock;
static QemuCond answered;

static void kick(void *opaque)
{
    Vcpu *vcpu = opaque;

    if (qatomic_read(&vcpu->lost)) {
        qatomic_dec(&vcpu->lost);
        return;
    }
    qatomic_set(&vcpu->kicked, true);
}

/* The hypervisor's run call: the guest stores until an exit or a kick. */
static void run(Vcpu *vcpu, int exit_after)
{
    int i;

    for (i = 0; i < exit_after; i++) {
        if (qatomic_xchg(&vcpu->kicked, false)) {
            break;
        }
        qatomic_set(&vcpu->stores, vcpu->stores + 1);
        cpu_relax();
    }
    while (qatomic_read(&vcpu->stuck)) {
        g_usleep(100);
    }
}

static void *vcpu_thread(void *opaque)
{
    Vcpu *vcpu = opaque;
    int ms, turn = 0;

    while (!qatomic_read(&stop)) {
        vcpu_gate_enter(&vcpu->slot);
        /* Now and then no exit of its own for long, as a busy guest's */
        run(vcpu, ++turn % 64 ? 2000 : 50000000);
        vcpu_gate_leave(&vcpu->slot);
        qatomic_inc(&vcpu->runs);
        qemu_mutex_lock(&big_lock);
        if (vcpu->asked) {
            vcpu->asked = false;
            qemu_cond_broadcast(&answered);
        }
        qemu_mutex_unlock(&big_lock);
        ms = qatomic_xchg(&vcpu->long_exit_ms, 0);
        if (ms) {
            qatomic_set(&vcpu->in_long_exit, true);
            g_usleep(ms * 1000);
            qatomic_set(&vcpu->in_long_exit, false);
        }
    }
    return NULL;
}

static void start(void)
{
    int i;

    qatomic_set(&stop, false);
    for (i = 0; i < VCPUS; i++) {
        vcpus[i] = (Vcpu) { };
        vcpu_gate_add(&vcpus[i].slot, &vcpus[i]);
        qemu_thread_create(&vcpus[i].thread, "vcpu", vcpu_thread, &vcpus[i],
                           QEMU_THREAD_JOINABLE);
    }
}

static void finish(void)
{
    int i;

    qatomic_set(&stop, true);
    for (i = 0; i < VCPUS; i++) {
        kick(&vcpus[i]);
    }
    for (i = 0; i < VCPUS; i++) {
        qemu_thread_join(&vcpus[i].thread);
        vcpu_gate_remove(&vcpus[i].slot);
    }
}

static void read_stores(uint64_t *stores)
{
    int i;

    for (i = 0; i < VCPUS; i++) {
        stores[i] = qatomic_read(&vcpus[i].stores);
    }
}

/*
 * Every vCPU but @but goes in and out RUNS times. It has as long as a host with
 * more to do may take, and less than if each time it waited at the gate for
 * VCPU_GATE_WAIT_MAX_MS. Kicks end the run calls that last.
 */
static void all_go_on(int but)
{
    int64_t end = get_clock() +
        (int64_t)RUNS * VCPU_GATE_WAIT_MAX_MS * SCALE_MS * 3 / 4;
    uint64_t before[VCPUS];
    int i;

    for (i = 0; i < VCPUS; i++) {
        before[i] = qatomic_read(&vcpus[i].runs);
    }
    for (i = 0; i < VCPUS; i++) {
        while (i != but && qatomic_read(&vcpus[i].runs) - before[i] < RUNS) {
            g_assert_cmpint(get_clock(), <, end);
            kick(&vcpus[i]);
            g_usleep(1000);
        }
    }
}

/*
 * Holds the guest. On a host with more to do a thread may be without a CPU for
 * longer than a hold waits for its vCPU: that is no fault of the gate's.
 */
static void hold(void)
{
    int tries = 0;

    while (!vcpu_gate_hold()) {
        g_assert_cmpint(++tries, <, 100);
    }
}

/* Ends a hold that was short enough: no vCPU ran in it. */
static void release(void)
{
    g_assert_true(vcpu_gate_release());
}

/* An accelerator that sets no gate up holds nothing, and says so. */
static void test_without_a_gate(void)
{
    g_assert_false(vcpu_gate_can_hold());
    g_assert_false(vcpu_gate_hold());
}

/*
 * No vCPU stores while the guest is held, whichever of its kicks are lost,
 * and every one goes on after.
 */
static void test_holds(void)
{
    uint64_t before[VCPUS], after[VCPUS];
    int i, round;

    start();
    for (round = 0; round < ROUNDS; round++) {
        for (i = 0; i < VCPUS; i++) {
            qatomic_set(&vcpus[i].lost, (round + i) % 3);
        }
        hold();
        read_stores(before);
        g_usleep(200);
        read_stores(after);
        release();
        g_assert_cmpmem(before, sizeof(before), after, sizeof(after));
        g_usleep(100);
    }
    all_go_on(-1);
    finish();
}

/* A second hold keeps the guest held as the first ends. */
static void test_holds_nest(void)
{
    uint64_t before[VCPUS], after[VCPUS];

    start();
    hold();
    hold();
    release();
    read_stores(before);
    g_usleep(2000);
    read_stores(after);
    g_assert_cmpmem(before, sizeof(before), after, sizeof(after));
    release();
    finish();
}

/* A vCPU in a long exit is not waited for, and does not go in while held. */
static void test_a_long_exit(void)
{
    uint64_t stores;
    int tries = 0;

    start();
    for (;;) {
        qatomic_set(&vcpus[3].long_exit_ms, 60);
        while (!qatomic_read(&vcpus[3].in_long_exit)) {
            g_usleep(100);
        }
        hold();
        if (qatomic_read(&vcpus[3].in_long_exit)) {
            break;
        }
        /* The host had too much to do for so short an exit. */
        release();
        g_assert_cmpint(++tries, <, 100);
    }
    stores = qatomic_read(&vcpus[3].stores);
    g_usleep(100000);
    g_assert_false(qatomic_read(&vcpus[3].in_long_exit));
    g_assert_cmpuint(qatomic_read(&vcpus[3].stores), ==, stores);
    release();
    finish();
}

/* Where a vCPU does not leave the guest the hold says no, and all go on. */
static void test_a_vcpu_that_stays(void)
{
    start();
    qatomic_set(&vcpus[5].stuck, true);
    /* Until it is in its run call for good, a hold may still succeed. */
    while (vcpu_gate_hold()) {
        release();
        g_usleep(1000);
    }
    all_go_on(5);
    qatomic_set(&vcpus[5].stuck, false);
    all_go_on(-1);
    hold();
    release();
    finish();
}

/*
 * A hold that nothing ends does not hang the guest: from when the first vCPU
 * has waited too long none waits, at its next run calls neither, and another
 * hold says no. Its holder learns of it. Once it ends the gate holds again.
 */
static void test_a_hold_that_lasts(void)
{
    uint64_t before[VCPUS], after[VCPUS];

    start();
    hold();
    hold();
    g_usleep((VCPU_GATE_WAIT_MAX_MS + 500) * 1000);
    g_assert_false(vcpu_gate_hold());
    all_go_on(-1);
    /* Each of those who held it learns that the guest ran. */
    g_assert_false(vcpu_gate_release());
    g_assert_false(vcpu_gate_release());
    hold();
    read_stores(before);
    g_usleep(2000);
    read_stores(after);
    g_assert_cmpmem(before, sizeof(before), after, sizeof(after));
    release();
    finish();
}

/*
 * As run_on_cpu(), pause_all_vcpus() and a reset do: with the big lock held,
 * has every vCPU come out of its run call and take that lock.
 */
static void *ask_all(void *opaque)
{
    int i;

    qemu_mutex_lock(&big_lock);
    for (i = 0; i < VCPUS; i++) {
        vcpus[i].asked = true;
        kick(&vcpus[i]);
    }
    for (i = 0; i < VCPUS; i++) {
        while (vcpus[i].asked) {
            qemu_cond_wait(&answered, &big_lock);
        }
    }
    qemu_mutex_unlock(&big_lock);
    return NULL;
}

/*
 * vCPUs that wait at the gate answer once the hold ends, and do so too where
 * its holder waits for the answer itself, by the limit.
 */
static void test_asked_while_held(void)
{
    QemuThread asker;

    start();
    hold();
    qemu_thread_create(&asker, "asker", ask_all, NULL, QEMU_THREAD_JOINABLE);
    g_usleep(20000);
    /* On a busy host this may take longer than the limit. */
    if (!vcpu_gate_release()) {
        g_test_message("the hold ran out");
    }
    qemu_thread_join(&asker);

    hold();
    ask_all(NULL);
    g_assert_false(vcpu_gate_release());
    finish();
}

/* What the holders of the tests below saw */
typedef struct Holder {
    QemuThread thread;
    bool holds;                 /* the first hold has begun */
    bool ran;                   /* a vCPU ran while it was held */
    bool ran_out;               /* a release said so */
    unsigned int held;
} Holder;

/* Holds the guest once, for @us, unless the gate says no. */
static void hold_and_look(Holder *holder, int us)
{
    uint64_t before[VCPUS], after[VCPUS];

    if (!vcpu_gate_hold()) {
        g_usleep(100);
        return;
    }
    holder->held++;
    read_stores(before);
    g_usleep(us);
    read_stores(after);
    holder->ran |= memcmp(before, after, sizeof(before)) != 0;
    holder->ran_out |= !vcpu_gate_release();
}

static void *holds_in_a_row(void *opaque)
{
    int i;

    for (i = 0; i < 400; i++) {
        hold_and_look(opaque, 2000);
    }
    return NULL;
}

/*
 * Short holds of two threads, which overlap and leave the vCPUs no moment, do
 * not add up to one that runs out: the gate says no in time.
 */
static void test_short_holds_in_a_row(void)
{
    Holder holders[2] = { };
    int i;

    start();
    for (i = 0; i < 2; i++) {
        qemu_thread_create(&holders[i].thread, "holder", holds_in_a_row,
                           &holders[i], QEMU_THREAD_JOINABLE);
    }
    for (i = 0; i < 2; i++) {
        qemu_thread_join(&holders[i].thread);
        g_assert_false(holders[i].ran);
        g_assert_false(holders[i].ran_out);
        g_assert_cmpuint(holders[i].held, >, 0);
    }
    all_go_on(-1);
    finish();
}

static void *hold_too_long(void *opaque)
{
    Holder *holder = opaque;

    hold();
    qatomic_set(&holder->holds, true);
    g_usleep(VCPU_GATE_WAIT_MAX_MS * 2 * 1000);
    qatomic_set(&holder->ran_out, !vcpu_gate_release());
    return NULL;
}

/* One that is asked for just as the guest goes on beside another says no. */
static void test_a_hold_as_one_runs_out(void)
{
    Holder longer, other = { };
    int round;

    for (round = 0; round < 8; round++) {
        longer = (Holder) { };
        start();
        qemu_thread_create(&longer.thread, "holder", hold_too_long, &longer,
                           QEMU_THREAD_JOINABLE);
        while (!qatomic_read(&longer.holds)) {
            g_usleep(100);
        }
        while (!qatomic_read(&longer.ran_out)) {
            hold_and_look(&other, 200);
        }
        qemu_thread_join(&longer.thread);
        finish();
        g_assert_false(other.ran);
        g_assert_false(other.ran_out);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qemu_mutex_init(&big_lock);
    qemu_cond_init(&answered);
    test_without_a_gate();
    vcpu_gate_init(kick);
    g_assert_true(vcpu_gate_can_hold());
    g_test_add_func("/vcpu-gate/holds", test_holds);
    g_test_add_func("/vcpu-gate/holds-nest", test_holds_nest);
    g_test_add_func("/vcpu-gate/a-long-exit", test_a_long_exit);
    g_test_add_func("/vcpu-gate/a-vcpu-that-stays", test_a_vcpu_that_stays);
    g_test_add_func("/vcpu-gate/a-hold-that-lasts", test_a_hold_that_lasts);
    g_test_add_func("/vcpu-gate/asked-while-held", test_asked_while_held);
    g_test_add_func("/vcpu-gate/short-holds-in-a-row",
                    test_short_holds_in_a_row);
    g_test_add_func("/vcpu-gate/a-hold-as-one-runs-out",
                    test_a_hold_as_one_runs_out);
    return g_test_run();
}
