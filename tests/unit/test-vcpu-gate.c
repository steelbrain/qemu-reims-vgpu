/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The gate before the hypervisor's run call (accel/vcpu-gate.c), with threads
 * that stand for vCPUs: a run call returns when kicked, or by itself as at an
 * exit of the guest's.
 */

#include "qemu/osdep.h"
#ifndef _WIN32
#include <glib-unix.h>
#endif
#include "qemu/atomic.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "system/guest-clock.h"
#include "system/vcpu-gate.h"

#define VCPUS 16
#define ROUNDS 200
#define RUNS 100

/* The vCPUs' longest wait in the tests, more than a real one's: a busy host */
#define WAIT_MS 250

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
    /* Whether it stays in its run call, whatever kicks it, and does now */
    bool stuck;
    bool stays;
    /* Whether it is asked something, as by run_on_cpu(). By big_lock */
    bool asked;
    /* What its clock showed last */
    int64_t clock;
} Vcpu;

static Vcpu vcpus[VCPUS];
static bool stop;
/* Stands for the BQL, and for what an answer is waited for with */
static QemuMutex big_lock;
static QemuCond answered;
/* What the guest's clocks were told to leave out, how often, and the last */
static int64_t left_out;
static unsigned int left_out_times;
static int64_t left_out_last;
/* How often they were told to stand, and when last */
static unsigned int stops;
static int64_t stopped_at;
/* Whether the guest sets its time of day itself */
static bool sets_clock = true;

bool qemu_guest_sets_clock(void)
{
    return qatomic_read(&sets_clock);
}

static void kick(void *opaque)
{
    Vcpu *vcpu = opaque;

    if (qatomic_read(&vcpu->lost)) {
        qatomic_dec(&vcpu->lost);
        return;
    }
    qatomic_set(&vcpu->kicked, true);
}

/* The guest's clock on @vcpu, which never goes back */
static void read_clock(Vcpu *vcpu)
{
    int64_t now = get_clock() - qatomic_read(&left_out);

    g_assert_cmpint(now, >=, vcpu->clock);
    vcpu->clock = now;
}

/* The hypervisor's run call: the guest stores until an exit or a kick. */
static void run(Vcpu *vcpu, int exit_after)
{
    int i;

    read_clock(vcpu);
    for (i = 0; i < exit_after; i++) {
        if (qatomic_xchg(&vcpu->kicked, false)) {
            break;
        }
        qatomic_set(&vcpu->stores, vcpu->stores + 1);
        cpu_relax();
    }
    read_clock(vcpu);
    while (qatomic_read(&vcpu->stuck)) {
        qatomic_set(&vcpu->stays, true);
        g_usleep(100);
    }
    qatomic_set(&vcpu->stays, false);
}

static void *vcpu_thread(void *opaque)
{
    Vcpu *vcpu = opaque;
    int ms, turn = 0;

    vcpu_gate_add(&vcpu->slot, vcpu);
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
        qemu_thread_create(&vcpus[i].thread, "vcpu", vcpu_thread, &vcpus[i],
                           QEMU_THREAD_JOINABLE);
    }
    /* Until all are at the gate */
    for (i = 0; i < VCPUS; i++) {
        while (!qatomic_read(&vcpus[i].runs)) {
            g_usleep(100);
        }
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
 * WAIT_MS. Kicks end the run calls that last.
 */
static void all_go_on(int but)
{
    int64_t end = get_clock() +
        (int64_t)RUNS * WAIT_MS * SCALE_MS * 3 / 4;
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
 * On a host with more to do a thread may be without a CPU for longer than the
 * gate waits for it. Then a hold says no, or runs out and says so, which is no
 * fault of the gate's: the tests ask again, for as long as this in all.
 */
#define PATIENCE_MS 60000

/* Holds the guest. Returns when that hold was asked for. */
static int64_t hold(void)
{
    int64_t end = get_clock() + (int64_t)PATIENCE_MS * SCALE_MS;
    int64_t since;

    for (;;) {
        since = get_clock();
        if (vcpu_gate_hold()) {
            return since;
        }
        g_assert_cmpint(since, <, end);
        g_usleep(1000);
    }
}

/*
 * Ends the hold that was asked for at @since. True where it lasted. One that
 * did not took half of the vCPUs' wait at least.
 */
static bool release(int64_t since)
{
    bool lasted = vcpu_gate_release();

    if (!lasted) {
        g_assert_cmpint(get_clock() - since, >=,
                        WAIT_MS / 2 * SCALE_MS);
    }
    return lasted;
}

/* The same after @us, in which no vCPU stores where the hold lasts. */
static bool release_after(int64_t since, int us)
{
    uint64_t before[VCPUS], after[VCPUS];
    bool lasted;

    read_stores(before);
    g_usleep(us);
    read_stores(after);
    lasted = release(since);
    if (lasted) {
        g_assert_cmpmem(before, sizeof(before), after, sizeof(after));
    }
    return lasted;
}

/* Holds the guest twice. Returns when the first hold was asked for. */
static int64_t hold_twice(void)
{
    int64_t since;

    for (;;) {
        since = hold();
        if (vcpu_gate_hold()) {
            return since;
        }
        release(since);
    }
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
    int i, round, lasted = 0;

    start();
    for (round = 0; round < ROUNDS; round++) {
        for (i = 0; i < VCPUS; i++) {
            qatomic_set(&vcpus[i].lost, (round + i) % 3);
        }
        lasted += release_after(hold(), 200);
        g_usleep(100);
    }
    g_assert_cmpint(lasted, >, ROUNDS / 2);
    all_go_on(-1);
    finish();
}

/* A second hold keeps the guest held as the first ends. */
static void test_holds_nest(void)
{
    int64_t since;

    start();
    do {
        since = hold_twice();
        release(since);
    } while (!release_after(since, 2000));
    finish();
}

/* A vCPU in a long exit is not waited for, and does not go in while held. */
static void test_a_long_exit(void)
{
    uint64_t stores;
    int64_t since;
    bool in_exit, out, still;

    start();
    do {
        qatomic_set(&vcpus[3].long_exit_ms, 60);
        while (!qatomic_read(&vcpus[3].in_long_exit)) {
            g_usleep(100);
        }
        since = hold();
        in_exit = qatomic_read(&vcpus[3].in_long_exit);
        stores = qatomic_read(&vcpus[3].stores);
        g_usleep(100000);
        out = !qatomic_read(&vcpus[3].in_long_exit);
        still = qatomic_read(&vcpus[3].stores) == stores;
        /* The host may have had too much to do for so short an exit. */
    } while (!release(since) || !in_exit || !out);
    g_assert_true(still);
    finish();
}

/* Where a vCPU does not leave the guest the hold says no, and all go on. */
static void test_a_vcpu_that_stays(void)
{
    start();
    qatomic_set(&vcpus[5].stuck, true);
    /* Until it is in its run call for good, a hold may still succeed. */
    while (vcpu_gate_hold()) {
        (void)!vcpu_gate_release();
        g_usleep(1000);
    }
    all_go_on(5);
    qatomic_set(&vcpus[5].stuck, false);
    all_go_on(-1);
    release(hold());
    finish();
}

/*
 * A hold that nothing ends does not hang the guest: from when the first vCPU
 * has waited too long none waits, at its next run calls neither, and another
 * hold says no. Its holder learns of it. Once it ends the gate holds again.
 */
static void test_a_hold_that_lasts(void)
{
    start();
    hold_twice();
    g_usleep((WAIT_MS + 500) * 1000);
    g_assert_false(vcpu_gate_hold());
    all_go_on(-1);
    /* Each of those who held it learns that the guest ran. */
    g_assert_false(vcpu_gate_release());
    g_assert_false(vcpu_gate_release());
    while (!release_after(hold(), 2000)) {
        /* on a busy host */
    }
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
    int64_t since;

    start();
    since = hold();
    qemu_thread_create(&asker, "asker", ask_all, NULL, QEMU_THREAD_JOINABLE);
    g_usleep(20000);
    release(since);
    qemu_thread_join(&asker);

    do {
        hold();
        ask_all(NULL);
        /* One that lasted: all were on their way to the gate, and answered */
    } while (vcpu_gate_release());
    finish();
}

/* What the holders of the tests below saw */
typedef struct Holder {
    QemuThread thread;
    bool holds;                 /* the first hold has begun */
    bool ended;                 /* and is over */
    unsigned int held;          /* so many holds that lasted */
} Holder;

/* Holds the guest once, for @us, unless the gate says no. */
static void hold_and_look(Holder *holder, int us)
{
    int64_t since = get_clock();

    if (!vcpu_gate_hold()) {
        g_usleep(100);
        return;
    }
    holder->held += release_after(since, us);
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
    g_usleep(WAIT_MS * 2 * 1000);
    (void)!vcpu_gate_release();
    qatomic_set(&holder->ended, true);
    return NULL;
}

#ifndef _WIN32
/*
 * The rest of the guest goes on after a hold that ran out, though the line that
 * says so can't be written: standard error is a full pipe. In a process of its
 * own, as it is said once.
 */
static void test_a_log_that_blocks(void)
{
    uint64_t before[VCPUS];
    char bytes[4096] = { };
    int i, went = 0, err, fds[2];
    bool lasted;

    if (!g_test_subprocess()) {
        g_test_trap_subprocess(NULL, PATIENCE_MS * (uint64_t)1000, 0);
        g_test_trap_assert_passed();
        return;
    }
    err = dup(STDERR_FILENO);
    g_assert_cmpint(err, >=, 0);
    g_assert_cmpint(pipe(fds), ==, 0);
    g_assert_true(g_unix_set_fd_nonblocking(fds[1], true, NULL));
    while (write(fds[1], bytes, sizeof(bytes)) > 0 ||
           write(fds[1], bytes, 1) > 0) {
        /* Until not a byte more goes in */
    }
    g_assert_true(g_unix_set_fd_nonblocking(fds[1], false, NULL));
    g_assert_cmpint(dup2(fds[1], STDERR_FILENO), >=, 0);

    start();
    hold();
    g_usleep(WAIT_MS * 4 * 1000);
    for (i = 0; i < VCPUS; i++) {
        before[i] = qatomic_read(&vcpus[i].runs);
        kick(&vcpus[i]);
    }
    g_usleep(WAIT_MS * 4 * 1000);
    for (i = 0; i < VCPUS; i++) {
        went += qatomic_read(&vcpus[i].runs) != before[i];
    }

    g_assert_true(g_unix_set_fd_nonblocking(fds[0], true, NULL));
    while (read(fds[0], bytes, sizeof(bytes)) > 0) {
        /* Until it is empty, and the line gets written */
    }
    lasted = vcpu_gate_release();
    all_go_on(-1);
    finish();
    /* Only now: macOS ends a write that a dup2() onto its file meets. */
    g_assert_cmpint(dup2(err, STDERR_FILENO), >=, 0);
    /* All but the one that says so */
    g_assert_cmpint(went, >=, VCPUS - 1);
    g_assert_false(lasted);
}
#endif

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
        while (!qatomic_read(&longer.ended)) {
            hold_and_look(&other, 200);
        }
        qemu_thread_join(&longer.thread);
        finish();
    }
}

/* With the longest wait a hold of some hundred ms is far from running out. */
static void test_the_longest_wait(void)
{
    vcpu_gate_set_limit(VCPU_GATE_WAIT_LONG_MS);
    start();
    g_assert_true(release_after(hold(), 300000));
    all_go_on(-1);
    finish();
    vcpu_gate_set_limit(WAIT_MS);
}

/* No thread keeps the priority that a hold gives it. */
static void look_at_priorities(void)
{
#ifdef _WIN32
    int i;

    g_assert_cmpint(GetThreadPriority(GetCurrentThread()), ==,
                    THREAD_PRIORITY_NORMAL);
    for (i = 0; i < VCPUS; i++) {
        g_assert_cmpint(GetThreadPriority(vcpus[i].slot.thread), ==,
                        THREAD_PRIORITY_NORMAL);
    }
#endif
}

/* After a hold, two of them, one that ran out and one that was refused. */
static void test_priorities_are_put_back(void)
{
    int64_t since;
    int i;

    start();
    for (i = 0; i < 100; i++) {
        release(hold());
        look_at_priorities();
    }
    since = hold_twice();
    release(since);
    release(since);
    look_at_priorities();

    hold();
    g_usleep(WAIT_MS * 2 * 1000);
    /* Refused, as the guest runs beside the first */
    g_assert_false(vcpu_gate_hold());
    g_assert_false(vcpu_gate_release());
    look_at_priorities();

    /* Refused, as a vCPU does not leave */
    qatomic_set(&vcpus[5].stuck, true);
    while (vcpu_gate_hold()) {
        (void)!vcpu_gate_release();
        g_usleep(1000);
    }
    look_at_priorities();
    qatomic_set(&vcpus[5].stuck, false);
    all_go_on(-1);
    finish();
}

static bool clocks_stop(void)
{
    stops++;
    qatomic_set(&stopped_at, get_clock());
    return true;
}

static bool clocks_do_not_stop(void)
{
    stops++;
    return false;
}

/* The hypervisor says no three times at each hold, and then yes. */
static bool clocks_stop_late(void)
{
    return !(++stops % 4);
}

static void clocks_leave_out(int64_t ns)
{
    left_out_last = ns;
    left_out_times++;
    qatomic_set(&left_out, left_out + ns);
}

/*
 * The guest's clocks leave out a long hold, from when it stood still, or from
 * when they were told to stand, to before it goes on. They show a short one,
 * but where the vCPUs waited for others before it. None goes back, which
 * read_clock() looks at.
 */
static void leave_out_a_long_hold(bool with_stop)
{
    int64_t before = vcpu_gate_left_out() - left_out;
    int64_t since, held, took;
    unsigned int times, stopped, shorts = 0, told = 0;
    int i;

    vcpu_gate_set_clock(10, with_stop ? clocks_stop : NULL, clocks_leave_out);
    start();
    for (i = 0; i < 3; i++) {
        since = hold();
        held = get_clock();
        times = left_out_times;
        stopped = stops;
        g_usleep(300000);
        took = get_clock() - held;
        g_assert_true(vcpu_gate_release());
        g_assert_cmpuint(left_out_times, ==, times + 1);
        g_assert_cmpuint(stops, ==, stopped + with_stop);
        g_assert_cmpint(left_out_last, <=, get_clock() - since);
        look_at_priorities();
        if (!with_stop) {
            g_assert_cmpint(left_out_last, >=, took);
        }
        g_usleep(20000);
    }
    for (i = 0; i < 50; i++) {
        times = left_out_times;
        since = hold();
        g_assert_true(vcpu_gate_release());
        if (get_clock() - since < 10 * SCALE_MS) {
            shorts++;
            told += left_out_times - times;
        }
        g_usleep(5000);
    }
    /* A vCPU whose thread got no CPU after the hold before still waits. */
    g_assert_cmpuint(told, <=, shorts / 2);
    all_go_on(-1);
    g_assert_cmpint(vcpu_gate_left_out() - left_out, ==, before);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
}

static void test_clocks_leave_out_a_long_hold(void)
{
    leave_out_a_long_hold(false);
}

static void test_clocks_that_are_told_to_stand(void)
{
    leave_out_a_long_hold(true);
}

/* One that runs out leaves out what it took until then, and once. */
static void test_clocks_leave_out_one_that_runs_out(void)
{
    int64_t since, took;
    unsigned int times;

    vcpu_gate_set_clock(0, NULL, clocks_leave_out);
    start();
    since = hold();
    times = left_out_times;
    /* So a failure tells a hold that ran out late from one that never did. */
    do {
        g_usleep(1000);
        took = get_clock() - since;
    } while (qatomic_read(&left_out_times) == times &&
             took < PATIENCE_MS * (int64_t)SCALE_MS);
    g_assert_cmpuint(qatomic_read(&left_out_times), ==, times + 1);
    if (took > (VCPU_GATE_WAIT_LONG_MS + 500) * (int64_t)SCALE_MS) {
        g_test_message("the hold ran out late, after %" PRId64 " ms",
                       took / SCALE_MS);
    }
    all_go_on(-1);
    g_assert_false(vcpu_gate_release());
    g_assert_cmpuint(left_out_times, ==, times + 1);
    g_assert_cmpint(left_out_last, >, WAIT_MS * 2 * (int64_t)SCALE_MS);
    all_go_on(-1);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
}

/*
 * Where the clocks do not stand a hold runs out as without them, and they are
 * asked for again until then.
 */
static void test_clocks_that_do_not_stand(void)
{
    unsigned int times, stopped;

    vcpu_gate_set_clock(10, clocks_do_not_stop, clocks_leave_out);
    start();
    hold();
    times = left_out_times;
    stopped = stops;
    g_usleep(WAIT_MS * 2 * 1000);
    g_assert_false(vcpu_gate_release());
    g_assert_cmpuint(stops, >, stopped + 1);
    g_assert_cmpuint(left_out_times, ==, times);
    look_at_priorities();
    all_go_on(-1);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
}

/* A hold past the shorter wait lasts, and the guest's clocks leave it out. */
static void a_long_hold_lasts(bool (*stop)(void))
{
    unsigned int times;

    vcpu_gate_set_clock(10, stop, clocks_leave_out);
    stops = 0;
    start();
    hold();
    times = left_out_times;
    g_usleep(WAIT_MS * 2 * 1000);
    g_assert_true(vcpu_gate_release());
    g_assert_cmpuint(left_out_times, ==, times + 1);
    all_go_on(-1);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
}

/* One no of the hypervisor's does not cut a hold short. */
static void test_clocks_that_stand_late(void)
{
    a_long_hold_lasts(clocks_stop_late);
}

/*
 * Nor does a guest that has not said, or not yet, that it sets its time of day:
 * a new macOS on Windows lost a hold that way. Its clocks show what it bears.
 */
static void test_a_guest_that_does_not_set_its_clock(void)
{
    unsigned int times, shorts = 0, told = 0;
    int64_t since;
    int i;

    qatomic_set(&sets_clock, false);
    a_long_hold_lasts(clocks_stop);
    a_long_hold_lasts(NULL);

    vcpu_gate_set_clock(10, clocks_stop, clocks_leave_out);
    start();
    for (i = 0; i < 50; i++) {
        times = left_out_times;
        since = hold();
        g_usleep(20000);
        g_assert_true(vcpu_gate_release());
        if (get_clock() - since < 40 * SCALE_MS) {
            shorts++;
            told += left_out_times - times;
        }
        g_usleep(5000);
    }
    /* As for a guest that does: a vCPU may still wait for the hold before. */
    g_assert_cmpuint(told, <=, shorts / 2);
    all_go_on(-1);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
    qatomic_set(&sets_clock, true);
}

static void *lets_go(void *opaque)
{
    g_usleep(30000);
    qatomic_set(&vcpus[5].stuck, false);
    return NULL;
}

/*
 * Holds the guest, which a vCPU leaves 30 ms later than the others, or later
 * still: those wait meanwhile. Returns when the hold was asked for.
 */
static int64_t hold_that_one_leaves_late(void)
{
    QemuThread thread;
    int64_t since;

    for (;;) {
        qatomic_set(&vcpus[5].stuck, true);
        while (!qatomic_read(&vcpus[5].stays)) {
            kick(&vcpus[5]);
            g_usleep(100);
        }
        qemu_thread_create(&thread, "lets-go", lets_go, NULL,
                           QEMU_THREAD_JOINABLE);
        since = hold();
        qemu_thread_join(&thread);
        if (get_clock() - since >= 30 * SCALE_MS) {
            return since;
        }
        /* The first was refused, and another began later. */
        release(since);
        g_usleep(1000);
    }
}

/*
 * The guest's kernel sees its CPUs wait for 50 ms and no more: what they waited
 * for before the last of them left the guest counts. So the clocks stand sooner
 * than 50 ms after that.
 */
static void test_clocks_stand_in_time(void)
{
    int64_t held, since, stood, least = INT64_MAX;
    unsigned int stopped;
    int i;

    qatomic_set(&sets_clock, false);
    vcpu_gate_set_clock(10, clocks_stop, clocks_leave_out);
    start();
    for (i = 0; i < 20; i++) {
        since = hold_that_one_leaves_late();
        held = get_clock();
        stopped = qatomic_read(&stops);
        g_usleep(100000);
        /* On a busy host they may have been told before this looked. */
        stood = qatomic_read(&stopped_at);
        if (release(since) && qatomic_read(&stops) == stopped + 1) {
            least = MIN(least, stood - held);
        }
        g_usleep(5000);
    }
    /* 20 ms, and what the host takes to have a thread run */
    g_assert_cmpint(least, <, 40 * SCALE_MS);
    all_go_on(-1);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
    qatomic_set(&sets_clock, true);
}

/*
 * What the clocks are to leave out of a hold that lasts is no wait to a hold
 * that joins it, also where only the vCPUs' wait before makes it a long one.
 */
static void test_a_hold_joins_one_that_is_left_out(void)
{
    int64_t held, since;
    int i, asked = 0, joined = 0;
    bool joins;

    vcpu_gate_set_clock(10, NULL, clocks_leave_out);
    start();
    for (i = 0; i < 200 && asked < 20; i++) {
        since = hold_that_one_leaves_late();
        held = get_clock();
        /* The vCPUs have seen more than a quarter of WAIT_MS then. */
        while (get_clock() - since < 70 * SCALE_MS) {
            g_usleep(500);
        }
        joins = vcpu_gate_hold();
        if (get_clock() - held < 48 * SCALE_MS) {
            asked++;
            joined += joins;
        }
        if (joins) {
            release(since);
        }
        release(since);
        g_usleep(5000);
    }
    /* A vCPU whose thread got no CPU may still wait for a hold before. */
    g_assert_cmpint(joined, >, asked / 2);
    all_go_on(-1);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
}

/*
 * A guest that does not set its time of day yet is not told to, and not noted
 * as told: the first hold after it does tells it of all that was left out.
 */
static void test_a_late_clock_is_told_to_who_listens(void)
{
    int64_t told = vcpu_gate_left_out(), before = told;

    qatomic_set(&sets_clock, false);
    vcpu_gate_set_clock(10, NULL, clocks_leave_out);
    start();
    while (vcpu_gate_left_out() - before < NANOSECONDS_PER_SECOND / 2) {
        release_after(hold(), 200000);
        g_assert_false(vcpu_gate_clock_is_late(&told));
        g_assert_false(vcpu_gate_note_told(&told));
        g_assert_cmpint(told, ==, before);
        g_usleep(5000);
    }
    qatomic_set(&sets_clock, true);
    g_assert_true(vcpu_gate_clock_is_late(&told));
    g_assert_true(vcpu_gate_note_told(&told));
    g_assert_cmpint(told, ==, vcpu_gate_left_out());
    g_assert_false(vcpu_gate_clock_is_late(&told));
    all_go_on(-1);
    finish();
    vcpu_gate_set_clock(0, NULL, NULL);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qemu_mutex_init(&big_lock);
    qemu_cond_init(&answered);
    test_without_a_gate();
    vcpu_gate_init(kick);
    vcpu_gate_set_limit(WAIT_MS);
    g_assert_true(vcpu_gate_can_hold());
    g_test_add_func("/vcpu-gate/holds", test_holds);
    g_test_add_func("/vcpu-gate/holds-nest", test_holds_nest);
    g_test_add_func("/vcpu-gate/a-long-exit", test_a_long_exit);
    g_test_add_func("/vcpu-gate/a-vcpu-that-stays", test_a_vcpu_that_stays);
    g_test_add_func("/vcpu-gate/a-hold-that-lasts", test_a_hold_that_lasts);
    g_test_add_func("/vcpu-gate/asked-while-held", test_asked_while_held);
    g_test_add_func("/vcpu-gate/short-holds-in-a-row",
                    test_short_holds_in_a_row);
#ifndef _WIN32
    g_test_add_func("/vcpu-gate/a-log-that-blocks", test_a_log_that_blocks);
#endif
    g_test_add_func("/vcpu-gate/a-hold-as-one-runs-out",
                    test_a_hold_as_one_runs_out);
    g_test_add_func("/vcpu-gate/the-longest-wait", test_the_longest_wait);
    g_test_add_func("/vcpu-gate/priorities-are-put-back",
                    test_priorities_are_put_back);
    g_test_add_func("/vcpu-gate/clocks-leave-out-a-long-hold",
                    test_clocks_leave_out_a_long_hold);
    g_test_add_func("/vcpu-gate/clocks-that-are-told-to-stand",
                    test_clocks_that_are_told_to_stand);
    g_test_add_func("/vcpu-gate/clocks-leave-out-one-that-runs-out",
                    test_clocks_leave_out_one_that_runs_out);
    g_test_add_func("/vcpu-gate/clocks-that-do-not-stand",
                    test_clocks_that_do_not_stand);
    g_test_add_func("/vcpu-gate/clocks-that-stand-late",
                    test_clocks_that_stand_late);
    g_test_add_func("/vcpu-gate/a-guest-that-does-not-set-its-clock",
                    test_a_guest_that_does_not_set_its_clock);
    g_test_add_func("/vcpu-gate/clocks-stand-in-time",
                    test_clocks_stand_in_time);
    g_test_add_func("/vcpu-gate/a-hold-joins-one-that-is-left-out",
                    test_a_hold_joins_one_that_is_left_out);
    g_test_add_func("/vcpu-gate/a-late-clock-is-told-to-who-listens",
                    test_a_late_clock_is_told_to_who_listens);
    return g_test_run();
}
