/*
 * reims-graphics-pci: the order in which the pieces of the guest's Shared
 * pool are mapped and unmapped, between the library's thread and the main
 * loop (hw/display/reims-pool-asks.h).
 *
 * The pool here has no guest and no hypervisor: each step writes its name
 * down, and whether the main loop made it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/display/reims-pool-asks.h"

#define PIECE 0x1000000

typedef struct Pool {
    ReimsPoolAsks asks;
    GString *steps;
    bool refuse;      /* the hypervisor takes nothing ahead */
    bool no_prefault;
    int paused;
    bool in_run;
} Pool;

/* Upper case for the main loop's steps */
static void step(Pool *pool, const char *name, const ReimsPoolAsk *ask)
{
    g_autofree char *up = g_ascii_strup(name, -1);

    g_string_append_printf(pool->steps, "%s%s",
                           pool->steps->len ? " " : "",
                           pool->in_run ? up : name);
    if (ask) {
        g_string_append_printf(pool->steps, "%d", (int)(ask->gpa / PIECE));
    }
}

static bool fake_map_ahead(void *opaque, const ReimsPoolAsk *ask)
{
    step(opaque, "map", ask);
    return !((Pool *)opaque)->refuse;
}

static bool fake_unmap_ahead(void *opaque, const ReimsPoolAsk *ask)
{
    step(opaque, "unmap", ask);
    return !((Pool *)opaque)->refuse;
}

static void fake_undo_map(void *opaque, const ReimsPoolAsk *ask)
{
    step(opaque, "undo", ask);
}

static bool fake_pause(void *opaque)
{
    Pool *pool = opaque;

    if (pool->no_prefault) {
        return false;
    }
    step(pool, "pause", NULL);
    pool->paused++;
    return true;
}

static void fake_resume(void *opaque)
{
    Pool *pool = opaque;

    step(pool, "resume", NULL);
    g_assert_cmpint(pool->paused--, >, 0);
}

static void fake_schedule(void *opaque)
{
}

static void fake_begin(void *opaque)
{
    step(opaque, "begin", NULL);
}

static bool fake_carry_out(void *opaque, const ReimsPoolAsk *ask)
{
    step(opaque, ask->add ? "add" : "remove", ask);
    return true;
}

static void fake_commit(void *opaque)
{
    step(opaque, "commit", NULL);
}

static void fake_answer(void *opaque, const ReimsPoolAsk *ask, unsigned n,
                        int64_t held)
{
    step(opaque, "answer", ask);
}

static const ReimsPoolOps fake_ops = {
    .map_ahead = fake_map_ahead,
    .unmap_ahead = fake_unmap_ahead,
    .undo_map = fake_undo_map,
    .pause = fake_pause,
    .resume = fake_resume,
    .schedule = fake_schedule,
    .begin = fake_begin,
    .carry_out = fake_carry_out,
    .commit = fake_commit,
    .answer = fake_answer,
};

static void pool_init(Pool *pool)
{
    *pool = (Pool) { .steps = g_string_new(NULL) };
    reims_pool_asks_init(&pool->asks, &fake_ops, pool);
}

static void pool_end(Pool *pool)
{
    g_assert_cmpint(pool->paused, ==, 0);
    reims_pool_asks_destroy(&pool->asks);
    g_string_free(pool->steps, true);
}

/* The library's ask for the piece @n */
static void ask(Pool *pool, bool add, int n)
{
    reims_pool_ask(&pool->asks, add, (uint64_t)n * PIECE, PIECE,
                   add ? pool : NULL);
}

static void run(Pool *pool)
{
    pool->in_run = true;
    reims_pool_asks_run(&pool->asks);
    pool->in_run = false;
}

/* The steps since the last call */
static void assert_steps(Pool *pool, const char *steps)
{
    g_assert_cmpstr(pool->steps->str, ==, steps);
    g_string_truncate(pool->steps, 0);
}

/*
 * What the hypervisor leaves to the transaction is changed inside it, with the
 * pre-fault still: one run for the asks of one kind, each answered after it.
 */
static void test_left_to_the_run(void)
{
    Pool pool;

    pool_init(&pool);
    pool.refuse = true;
    ask(&pool, true, 1);
    ask(&pool, true, 2);
    ask(&pool, false, 1);
    assert_steps(&pool, "pause map1 resume pause map2 resume "
                 "pause unmap1 resume");
    run(&pool);
    assert_steps(&pool, "PAUSE BEGIN ADD1 ADD2 COMMIT RESUME ANSWER1 ANSWER2 "
                 "PAUSE BEGIN REMOVE1 COMMIT RESUME ANSWER1");
    run(&pool);
    assert_steps(&pool, "");
    pool_end(&pool);
}

/*
 * What the hypervisor took on the library's thread leaves the main loop
 * nothing to wait for: it pauses no pre-fault, whose call in flight can take
 * a tenth of a second to end, with the BQL held. Before the main loop's turn,
 * no ask is answered: the guest has no word of a piece until its address space
 * has it.
 */
static void test_ahead(void)
{
    Pool pool;

    pool_init(&pool);
    ask(&pool, true, 1);
    ask(&pool, true, 2);
    ask(&pool, false, 1);
    assert_steps(&pool, "pause map1 resume pause map2 resume "
                 "pause unmap1 resume");
    run(&pool);
    assert_steps(&pool, "BEGIN ADD1 ADD2 COMMIT ANSWER1 ANSWER2 "
                 "BEGIN REMOVE1 COMMIT ANSWER1");
    pool_end(&pool);
}

/* One ask the hypervisor refused ahead: its run changes it, and pauses. */
static void test_one_left(void)
{
    Pool pool;

    pool_init(&pool);
    ask(&pool, true, 1);
    pool.refuse = true;
    ask(&pool, true, 2);
    g_string_truncate(pool.steps, 0);
    run(&pool);
    assert_steps(&pool, "PAUSE BEGIN ADD1 ADD2 COMMIT RESUME "
                 "ANSWER1 ANSWER2");
    pool_end(&pool);
}

/* With no pre-fault, as under TCG, nothing is resumed. */
static void test_no_prefault(void)
{
    Pool pool;

    pool_init(&pool);
    pool.refuse = pool.no_prefault = true;
    ask(&pool, true, 1);
    run(&pool);
    assert_steps(&pool, "map1 BEGIN ADD1 COMMIT ANSWER1");
    pool_end(&pool);
}

/*
 * The teardown: an add that was mapped ahead and never carried out is undone,
 * and an ask after it changes nothing.
 */
static void test_close(void)
{
    Pool pool;

    pool_init(&pool);
    ask(&pool, true, 1);
    ask(&pool, false, 2);
    pool.refuse = true;
    ask(&pool, true, 3);
    g_string_truncate(pool.steps, 0);
    reims_pool_asks_close(&pool.asks);
    assert_steps(&pool, "undo1");
    ask(&pool, true, 4);
    ask(&pool, false, 1);
    run(&pool);
    assert_steps(&pool, "");
    pool_end(&pool);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/reims-pool-asks/left-to-the-run", test_left_to_the_run);
    g_test_add_func("/reims-pool-asks/ahead", test_ahead);
    g_test_add_func("/reims-pool-asks/one-left", test_one_left);
    g_test_add_func("/reims-pool-asks/no-prefault", test_no_prefault);
    g_test_add_func("/reims-pool-asks/close", test_close);
    return g_test_run();
}
