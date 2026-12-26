/*
 * reims-graphics-pci: the library's asks to map and unmap the pieces of the
 * guest's Shared pool, from its thread to the main loop
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An ask is made on the library's thread, which does the hypervisor's part of
 * it there and then, with no lock held, where the hypervisor takes it so
 * (@map_ahead, @unmap_ahead). It is then queued, and the main loop carries the
 * asks out in their order, under the BQL. Those at the head of the queue that
 * are of one kind, adds or removals, are a run, carried out in one memory
 * transaction, so the flat views are rendered once for the run. Each ask of a
 * run is answered once that transaction has committed.
 *
 * A hypervisor's change to its map waits for the pre-fault's call in flight
 * (reims-graphics-pci-prefault.h), so the pre-fault stands still over each. The
 * call can wait long for the host's memory, in a fault that no signal ends
 * (measured: 119 ms), so the library's thread waits for it, not the main loop:
 * a run whose asks are all done ahead changes nothing in the hypervisor, and
 * pauses nothing.
 */

#ifndef HW_DISPLAY_REIMS_POOL_ASKS_H
#define HW_DISPLAY_REIMS_POOL_ASKS_H

#include "qemu/lockable.h"
#include "qemu/queue.h"
#include "qemu/thread.h"
#include "qemu/timer.h"

typedef struct ReimsPoolAsk {
    bool add;         /* or a removal */
    uint64_t gpa;
    uint64_t size;
    void *host;       /* an add's memory */
    bool ahead;       /* the hypervisor's part is done */
    int64_t asked;    /* get_clock(), at the ask */
    int64_t ahead_ns; /* what the try at that part took */
    bool done;        /* its run added or took out its piece */
    QSIMPLEQ_ENTRY(ReimsPoolAsk) next;
} ReimsPoolAsk;

typedef struct ReimsPoolOps {
    /*
     * On the library's thread, with no lock held: the hypervisor's map of an
     * add's piece, or its unmap of a removal's. False, with nothing changed,
     * where it is left to the transaction.
     */
    bool (*map_ahead)(void *opaque, const ReimsPoolAsk *ask);
    bool (*unmap_ahead)(void *opaque, const ReimsPoolAsk *ask);
    /* Undoes the map of an add that is not carried out. Any thread. */
    void (*undo_map)(void *opaque, const ReimsPoolAsk *ask);
    /*
     * Any thread, around a change to the hypervisor's map: the pre-fault
     * stands still. The pause waits for the call in flight; false where there
     * is no pre-fault, and so nothing to resume.
     */
    bool (*pause)(void *opaque);
    void (*resume)(void *opaque);
    /* Has the main loop call reims_pool_asks_run. Any thread. */
    void (*schedule)(void *opaque);
    /* On the main loop, under the BQL: the memory transaction, */
    void (*begin)(void *opaque);
    /* inside it, one ask; false where it changed nothing; */
    bool (*carry_out)(void *opaque, const ReimsPoolAsk *ask);
    void (*commit)(void *opaque);
    /* and after it, the ask's answer. @held is the run's time, of @n asks. */
    void (*answer)(void *opaque, const ReimsPoolAsk *ask, unsigned n,
                   int64_t held);
} ReimsPoolOps;

typedef struct ReimsPoolAsks {
    const ReimsPoolOps *ops;
    void *opaque;
    QemuMutex lock;                      /* held over no op */
    QSIMPLEQ_HEAD(, ReimsPoolAsk) queue; /* lock */
    bool closed;                         /* lock: none is queued any more */
} ReimsPoolAsks;

static inline void reims_pool_asks_init(ReimsPoolAsks *asks,
                                        const ReimsPoolOps *ops, void *opaque)
{
    asks->ops = ops;
    asks->opaque = opaque;
    asks->closed = false;
    qemu_mutex_init(&asks->lock);
    QSIMPLEQ_INIT(&asks->queue);
}

static inline void reims_pool_asks_destroy(ReimsPoolAsks *asks)
{
    assert(QSIMPLEQ_EMPTY(&asks->queue));
    qemu_mutex_destroy(&asks->lock);
}

static inline bool reims_pool_asks_closed(ReimsPoolAsks *asks)
{
    QEMU_LOCK_GUARD(&asks->lock);
    return asks->closed;
}

/* Drops @ask, which is not carried out. */
static inline void reims_pool_ask_drop(ReimsPoolAsks *asks, ReimsPoolAsk *ask)
{
    if (ask->add && ask->ahead) {
        asks->ops->undo_map(asks->opaque, ask);
    }
    g_free(ask);
}

/*
 * On the library's thread: asks for the piece at @gpa, to be added over @host,
 * or removed. Once the asks are closed, it changes nothing.
 */
static inline void reims_pool_ask(ReimsPoolAsks *asks, bool add, uint64_t gpa,
                                  uint64_t size, void *host)
{
    const ReimsPoolOps *ops = asks->ops;
    ReimsPoolAsk *ask;
    bool paused, closed;

    if (reims_pool_asks_closed(asks)) {
        return;
    }
    ask = g_new0(ReimsPoolAsk, 1);
    ask->add = add;
    ask->gpa = gpa;
    ask->size = size;
    ask->host = host;
    ask->asked = get_clock();
    paused = ops->pause(asks->opaque);
    ask->ahead = add ? ops->map_ahead(asks->opaque, ask)
                     : ops->unmap_ahead(asks->opaque, ask);
    if (paused) {
        ops->resume(asks->opaque);
    }
    ask->ahead_ns = get_clock() - ask->asked;
    WITH_QEMU_LOCK_GUARD(&asks->lock) {
        closed = asks->closed;
        if (!closed) {
            QSIMPLEQ_INSERT_TAIL(&asks->queue, ask, next);
        }
    }
    if (closed) {
        reims_pool_ask_drop(asks, ask);
        return;
    }
    ops->schedule(asks->opaque);
}

/* On the main loop, under the BQL: carries out what is queued. */
static inline void reims_pool_asks_run(ReimsPoolAsks *asks)
{
    const ReimsPoolOps *ops = asks->ops;
    QSIMPLEQ_HEAD(, ReimsPoolAsk) run = QSIMPLEQ_HEAD_INITIALIZER(run);
    ReimsPoolAsk *ask;
    int64_t t0, held;
    unsigned n;
    bool add, paused, ahead;

    for (;;) {
        n = 0;
        ahead = true;
        WITH_QEMU_LOCK_GUARD(&asks->lock) {
            ask = QSIMPLEQ_FIRST(&asks->queue);
            add = ask && ask->add;
            while (ask && ask->add == add) {
                QSIMPLEQ_REMOVE_HEAD(&asks->queue, next);
                QSIMPLEQ_INSERT_TAIL(&run, ask, next);
                ahead &= ask->ahead;
                n++;
                ask = QSIMPLEQ_FIRST(&asks->queue);
            }
        }
        if (!n) {
            return;
        }
        t0 = get_clock();
        paused = !ahead && ops->pause(asks->opaque);
        ops->begin(asks->opaque);
        QSIMPLEQ_FOREACH(ask, &run, next) {
            ask->done = ops->carry_out(asks->opaque, ask);
        }
        ops->commit(asks->opaque);
        if (paused) {
            ops->resume(asks->opaque);
        }
        held = get_clock() - t0;
        while ((ask = QSIMPLEQ_FIRST(&run)) != NULL) {
            QSIMPLEQ_REMOVE_HEAD(&run, next);
            if (ask->done) {
                ops->answer(asks->opaque, ask, n, held);
            }
            g_free(ask);
        }
    }
}

/*
 * The teardown's part, under the BQL: what is queued is dropped, and nothing
 * is queued from here on.
 */
static inline void reims_pool_asks_close(ReimsPoolAsks *asks)
{
    QSIMPLEQ_HEAD(, ReimsPoolAsk) left = QSIMPLEQ_HEAD_INITIALIZER(left);
    ReimsPoolAsk *ask;

    WITH_QEMU_LOCK_GUARD(&asks->lock) {
        asks->closed = true;
        QSIMPLEQ_CONCAT(&left, &asks->queue);
    }
    while ((ask = QSIMPLEQ_FIRST(&left)) != NULL) {
        QSIMPLEQ_REMOVE_HEAD(&left, next);
        reims_pool_ask_drop(asks, ask);
    }
}

#endif
