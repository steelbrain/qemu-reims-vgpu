/*
 * The translation file on Windows
 *
 * The monitor keeps translated code in a file of its own, one for each VM. The
 * file has its length from the start, and is sparse. The monitor says which
 * bytes go where, which it needs no more, and which it wants to read. This side
 * does that and never looks into the file. Whatever goes wrong with it costs
 * the guest time only. The part on Linux is in rootstock-all.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <winioctl.h>
/* Windows has it as an empty word, and the monitor as a register. */
#undef far

#include "qemu/bitmap.h"
#include "qemu/error-report.h"
#include "qemu/lockable.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "system/runstate.h"
#include "system/system.h"
#include "ahead-pace.h"
#include "ahead-room.h"
#include "store-windows.h"

/* Of the file so much is looked at for `seen`. */
#define SEEN TiB
/* Reads that are under way or that the monitor has not taken yet */
#define FETCHES 128
/*
 * So long what was read is kept for the monitor, if nothing else needs the
 * place. In ms. A machine at rest may take a second and more to call for it.
 */
#define FETCH_KEEPS 60000
#define AHEADS (64 * KiB)       /* asks to read ahead that can wait */
/* One read ahead. A slow disk takes as long for a small one. */
#define AHEAD_PIECE MiB
/* In us for such a piece: 25 MB/s. ahead-pace.h has the reckoning. */
#define AHEAD_SLOW 40000
/* Threads that ask Windows for what a vCPU might have to wait for */
#define FETCHERS 8
/*
 * In us. If a vCPU waits so long for Windows to begin a read it is the disk, or
 * another program had its CPU. That is over with the next read, and a slow disk
 * is not: so it takes two of them, less than ASKS_NEAR apart, or a long one.
 */
#define ASK_SLOW 2000
#define ASK_LONG 50000
#define ASKS_NEAR 16
/* So many quick ones in a row, and the vCPUs ask by themselves again */
#define ASKS_QUICK 32

typedef enum FetchState {
    FETCH_NONE,
    FETCH_WANTED,               /* a thread is to ask Windows for it */
    FETCH_BEGUN,                /* somebody is about to */
    FETCH_ASKED,                /* `io` says whether it is over */
} FetchState;

/* A read of the file into a buffer of its own */
typedef struct Fetch {
    OVERLAPPED io;
    FetchState state;
    bool stale;                 /* the file has changed there since */
    uint64_t at, len;
    int64_t when;               /* it was asked for, or taken last; ms */
    DWORD err;                  /* Windows did not begin it */
    uint8_t *buffer;
} Fetch;

typedef struct Span {
    uint64_t at, end;
} Span;

static struct {
    StoreMemory memory;
    char *path;
    HANDLE file;
    uint64_t size;
    bool full;                  /* a write failed, and the user was told */
    bool unread;                /* and so did a read */
    /*
     * The pages of 4 KiB that Windows' cache has had, and may have still. Bits
     * are set one by one, without a lock: it is only a guess. Of the first TiB.
     */
    unsigned long *seen;

    HANDLE call;                /* an event: there may be a list */
    QemuMutex lock;             /* of the fields below */
    QemuCond cond;
    bool writes;                /* a list is being done */
    bool held;                  /* atomic: no more lists, the machine stands */
    MonitorItem items[MONITOR_ITEMS];

    QemuMutex fetch_lock;       /* not held during a read */
    Fetch fetches[FETCHES];
    QemuCond fetch_cond;        /* there is one that is FETCH_WANTED */
    bool slow;                  /* threads ask, and no vCPU */
    unsigned int quick;         /* asks in a row meanwhile */
    unsigned int last_slow;     /* what `asks` was then, by a vCPU */
    unsigned int spells;        /* so often `slow` */
    unsigned int asks, handed;  /* reads that vCPUs asked for, and threads */
    int64_t longest;            /* that a vCPU waited, in us */

    QemuMutex ahead_lock;       /* of the fields below */
    QemuCond ahead_cond;
    Span aheads[AHEADS];        /* a ring, oldest first */
    unsigned int first, n;
    unsigned int start;         /* counts resets */
    uint64_t asked, read, limit; /* bytes in this start */
    int64_t took;               /* us for those that were read */
} store;

/* ------------------------------------------------------------- Windows --- */

/* An @io for the file's offset @at, which ends with an event of its own */
static OVERLAPPED at_offset(uint64_t at, HANDLE event)
{
    return (OVERLAPPED) { .Offset = at, .OffsetHigh = at >> 32,
                          .hEvent = event };
}

/* The end of what was begun with @io and @ok: 0 or an error, and its bytes */
static DWORD await(BOOL ok, OVERLAPPED *io, DWORD *n)
{
    if (!ok && GetLastError() != ERROR_IO_PENDING) {
        return GetLastError();
    }
    return GetOverlappedResult(store.file, io, n, TRUE) ? 0 : GetLastError();
}

static DWORD control(DWORD code, void *in, DWORD in_len, void *out,
                     DWORD out_len, DWORD *n, HANDLE event)
{
    OVERLAPPED io = at_offset(0, event);

    return await(DeviceIoControl(store.file, code, in, in_len, out, out_len,
                                 NULL, &io), &io, n);
}

/* All of @len bytes at @p to the file's offset @to */
static DWORD write_all(const uint8_t *p, uint64_t len, uint64_t to,
                       HANDLE event)
{
    while (len) {
        OVERLAPPED io = at_offset(to, event);
        DWORD n = 0;
        DWORD err = await(WriteFile(store.file, p, MIN(len, 16 * MiB), NULL,
                                    &io), &io, &n);

        if (err || !n) {
            return err ?: ERROR_DISK_FULL;
        }
        p += n;
        to += n;
        len -= n;
    }
    return 0;
}

/* Has the file read as zeros there, and gives its room back. */
static DWORD give_back(uint64_t at, uint64_t len, HANDLE event)
{
    FILE_ZERO_DATA_INFORMATION hole = {
        .FileOffset.QuadPart = at,
        .BeyondFinalZero.QuadPart = at + len,
    };
    DWORD n;

    return control(FSCTL_SET_ZERO_DATA, &hole, sizeof(hole), NULL, 0, &n,
                   event);
}

/* The state of what the two sides share cannot be told any more. */
static void store_broken(const char *what, uint64_t is)
{
    error_report("rootstock: the monitor's %s for the translation file cannot "
                 "be: 0x%" PRIx64, what, is);
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_INTERNAL_ERROR);
    qatomic_set(&store.held, true);
}

/* The bytes that @item names in memory are the monitor's to give or to take. */
static bool monitors_own(const MonitorItem *item)
{
    return item->at >= store.memory.from && item->at <= store.memory.to &&
           item->len <= store.memory.to - item->at;
}

/* And the monitor has written there. */
static bool monitors_words(const MonitorItem *item)
{
    return monitors_own(item) && store.memory.need(item->at, item->len);
}

/* The pages that the range touches are in Windows' cache now. */
static void mark(uint64_t at, uint64_t len)
{
    uint64_t from = at / 4096, n = DIV_ROUND_UP(at + len, 4096) - from;

    if (at + len > SEEN) {
        return;
    }
    bitmap_set_atomic(store.seen, from, n);
}

/*
 * All of them have been there, as far as this side has seen. The range is the
 * file's: `seen` ends with it.
 */
static bool were_there(uint64_t at, uint64_t len)
{
    uint64_t end = DIV_ROUND_UP(at + len, 4096);

    return at + len <= SEEN &&
           find_next_zero_bit(store.seen, end, at / 4096) >= end;
}

/* ----------------------------------------------------- reading ahead --- */

/*
 * Reads [@at, @end) into Windows' cache, but for the holes, as far as the limit
 * goes: what comes behind it is read when it is wanted.
 *
 * The guest reads its own disk at the same time, and what is not here can be
 * translated again. So a disk that is too slow for both is left to the guest:
 * ahead-pace.h.
 */
static void read_ahead(Span ask, unsigned int start, uint8_t *buffer,
                       Span *run, int64_t *mean, HANDLE event)
{
    while (ask.at < ask.end) {
        OVERLAPPED io;
        DWORD n = 0, len;
        int64_t took;

        if (ask.at < run->at || ask.at >= run->end) {
            /* The next piece that has data. Later asks go by its end too. */
            FILE_ALLOCATED_RANGE_BUFFER all = {
                .FileOffset.QuadPart = ask.at,
                .Length.QuadPart = store.size - ask.at,
            }, next;
            DWORD err = control(FSCTL_QUERY_ALLOCATED_RANGES, &all, sizeof(all),
                                &next, sizeof(next), &n, event);

            if ((err && err != ERROR_MORE_DATA) || n < sizeof(next)) {
                return;
            }
            run->at = next.FileOffset.QuadPart;
            run->end = run->at + next.Length.QuadPart;
            ask.at = MAX(ask.at, run->at);
            continue;
        }
        len = MIN(MIN(run->end, ask.end) - ask.at, AHEAD_PIECE);
        WITH_QEMU_LOCK_GUARD(&store.ahead_lock) {
            if (store.start != start || store.read >= store.limit) {
                return;
            }
            store.read += len;
        }
        io = at_offset(ask.at, event);
        took = -g_get_monotonic_time();
        if (await(ReadFile(store.file, buffer, len, NULL, &io), &io, &n)) {
            return;
        }
        took += g_get_monotonic_time();
        WITH_QEMU_LOCK_GUARD(&store.ahead_lock) {
            if (store.start == start) {
                store.took += took;
            }
        }
        mark(ask.at, len);
        ask.at += len;
        g_usleep(ahead_rest(mean, took, AHEAD_SLOW));
    }
}

static void *ahead_thread(void *arg)
{
    HANDLE event = CreateEvent(NULL, TRUE, FALSE, NULL);
    uint8_t *buffer = g_malloc(AHEAD_PIECE);
    Span run = { 0 };
    int64_t mean = 0;
    unsigned int of = 0;

    qemu_mutex_lock(&store.ahead_lock);
    for (;;) {
        Span ask;
        unsigned int start;

        while (!store.n) {
            qemu_cond_wait(&store.ahead_cond, &store.ahead_lock);
        }
        ask = store.aheads[store.first];
        store.first = (store.first + 1) % AHEADS;
        store.n--;
        start = store.start;
        qemu_mutex_unlock(&store.ahead_lock);
        if (of != start) {
            run = (Span) { 0 };
            of = start;
        }
        read_ahead(ask, start, buffer, &run, &mean, event);
        qemu_mutex_lock(&store.ahead_lock);
    }
    return NULL;
}

static void will_need(uint64_t at, uint64_t end)
{
    QEMU_LOCK_GUARD(&store.ahead_lock);
    if (!store.asked) {
        MEMORYSTATUSEX is = { .dwLength = sizeof(is) };

        GlobalMemoryStatusEx(&is);
        /* How much of the guest's RAM is there already nobody says. */
        store.limit = ahead_room(is.ullAvailPhys, is.ullTotalPhys,
                                 current_machine->ram_size, 0);
    }
    store.asked += end - at;
    if (store.n < AHEADS) {
        store.aheads[(store.first + store.n++) % AHEADS] = (Span) { at, end };
        qemu_cond_signal(&store.ahead_cond);
    }
}

/* For the end of the log and for a reset, which drops what is left to do */
static void tell_ahead(void)
{
    QEMU_LOCK_GUARD(&store.ahead_lock);
    if (store.asked) {
        info_report("rootstock: the monitor asked for %" PRIu64 " MiB of the "
                    "translation file ahead: %" PRIu64 " MiB were read, of %"
                    PRIu64 " MiB at most, in %" PRId64 " ms",
                    store.asked / MiB, store.read / MiB, store.limit / MiB,
                    store.took / 1000);
    }
    store.start++;
    store.n = 0;
    store.asked = store.read = 0;
    store.took = 0;
}

/* ------------------------------------------------------------- reading --- */

/*
 * No vCPU is to wait for the disk. A read goes into a buffer of this side. The
 * vCPU goes on meanwhile, asks again later, and takes the bytes then. So nobody
 * but a vCPU in its call ever writes to the monitor's memory.
 *
 * What Windows has in its cache a vCPU asks for on its own thread, and has it
 * at once. But of all else Windows may bring in some before it says that a read
 * has begun, asynchronous or not: a vCPU stood still for a second that way, and
 * the others for it. Nothing tells beforehand what is in the cache. So a vCPU
 * asks by itself only for what this side has seen there. The rest threads ask
 * for, and everything for a while once that guess was wrong.
 */

static bool fetch_is_over(const Fetch *f)
{
    return f->state == FETCH_ASKED &&
           (f->err || HasOverlappedIoCompleted(&f->io));
}

/* Under fetch_lock. Windows writes no more to the buffer of @f. */
static void drop_fetch(Fetch *f)
{
    g_free(f->buffer);
    *f = (Fetch) { };
}

/*
 * The list that @item is of may have changed what the file has there. What was
 * read, or is being read, may be from before.
 */
static void forget_fetches(const MonitorItem *item)
{
    if (item->what != MONITOR_DO_WRITE && item->what != MONITOR_DO_GIVE_BACK) {
        return;
    }
    QEMU_LOCK_GUARD(&store.fetch_lock);
    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &store.fetches[i];

        if (f->state != FETCH_NONE && f->at < item->to + item->len &&
            item->to < f->at + f->len) {
            f->stale = true;
        }
    }
}

/* Under fetch_lock: the read of just that range that isn't stale, or NULL */
static Fetch *find_fetch(uint64_t at, uint64_t len)
{
    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &store.fetches[i];

        if (f->state != FETCH_NONE && !f->stale && f->at == at &&
            f->len == len) {
            return f;
        }
    }
    return NULL;
}

/* What one call of the monitor's has taken of the fetches, by their numbers */
typedef struct Taken {
    DECLARE_BITMAP(of, FETCHES);
    int64_t last;               /* when; 0: none */
} Taken;

/*
 * Under fetch_lock: a free place, or NULL. Nobody comes for what is old, and
 * what was used longest ago gives its place to another.
 */
static Fetch *free_fetch(void)
{
    int64_t now = g_get_monotonic_time() / 1000;
    Fetch *place = NULL, *oldest = NULL;

    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &store.fetches[i];

        if (fetch_is_over(f) && (f->stale || now - f->when > FETCH_KEEPS)) {
            drop_fetch(f);
        }
        if (f->state == FETCH_NONE) {
            place = f;
        } else if (fetch_is_over(f) && (!oldest || f->when < oldest->when)) {
            oldest = f;
        }
    }
    if (!place && oldest) {
        drop_fetch(oldest);
        place = oldest;
    }
    return place;
}

/* Under fetch_lock: copies what @f has read. As read_one() */
static uint32_t take_fetch(Fetch *f, const MonitorItem *item, Taken *taken)
{
    DWORD n = 0, err = 0;

    if (!fetch_is_over(f)) {
        return 3;
    }
    if (f->err) {
        err = f->err;
    } else if (!GetOverlappedResult(store.file, &f->io, &n, FALSE)) {
        err = GetLastError();
    }
    if (f->stale) {
        drop_fetch(f);
        return 3;
    }
    if (err || n != f->len) {
        drop_fetch(f);
        if (!qatomic_xchg(&store.unread, true)) {
            warn_report("rootstock: the translation file '%s' could not be "
                        "read: error %lu. What is missing is translated again",
                        store.path, (unsigned long)err);
        }
        return 2;
    }
    mark(item->to, item->len);
    memcpy(store.memory.low + item->at, f->buffer, item->len);
    f->when = taken->last = g_get_monotonic_time() / 1000;
    set_bit(f - store.fetches, taken->of);
    return 1;
}

/*
 * Behind a call that brought all it was for: the monitor calls for all that
 * belongs together at once, and uses none of it before one call has brought all.
 * So what this one took is used up now, and had to be kept until now.
 */
static void drop_taken(const Taken *taken)
{
    if (!taken->last) {
        return;
    }
    QEMU_LOCK_GUARD(&store.fetch_lock);
    for (unsigned long i = find_first_bit(taken->of, FETCHES); i < FETCHES;
         i = find_next_bit(taken->of, FETCHES, i + 1)) {
        Fetch *f = &store.fetches[i];

        /* Not what was read there since */
        if (fetch_is_over(f) && f->when <= taken->last) {
            drop_fetch(f);
        }
    }
}

/*
 * Asks Windows for @f, which is FETCH_BEGUN: nobody else touches it then, but
 * for `stale`. Returns with fetch_lock, and how long it took, in us.
 */
static int64_t ask_for(Fetch *f)
{
    int64_t took = -g_get_monotonic_time();
    BOOL ok = ReadFile(store.file, f->buffer, f->len, NULL, &f->io);
    DWORD err = ok ? 0 : GetLastError();

    took += g_get_monotonic_time();
    qemu_mutex_lock(&store.fetch_lock);
    f->err = err == ERROR_IO_PENDING ? 0 : err;
    f->state = FETCH_ASKED;
    return took;
}

/* Under fetch_lock: the one that waits longest for a thread, or NULL */
static Fetch *next_fetch(void)
{
    Fetch *next = NULL;

    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &store.fetches[i];

        if (f->state == FETCH_WANTED && (!next || f->when < next->when)) {
            next = f;
        }
    }
    return next;
}

static void *fetch_thread(void *arg)
{
    qemu_mutex_lock(&store.fetch_lock);
    for (;;) {
        Fetch *f = next_fetch();

        if (!f) {
            qemu_cond_wait(&store.fetch_cond, &store.fetch_lock);
            continue;
        }
        f->state = FETCH_BEGUN;
        qemu_mutex_unlock(&store.fetch_lock);
        store.quick = ask_for(f) < ASK_SLOW ? store.quick + 1 : 0;
        if (store.quick >= ASKS_QUICK) {
            store.slow = false;
        }
    }
    return NULL;
}

/* For the end of the log */
static void tell_fetches(void)
{
    QEMU_LOCK_GUARD(&store.fetch_lock);
    if (store.asks || store.handed) {
        info_report("rootstock: vCPUs began %u reads of the translation file "
                    "by themselves, %.1f ms at the longest, and threads %u. "
                    "%u times a vCPU's took too long", store.asks,
                    store.longest / 1000.0, store.handed, store.spells);
    }
}

/* 1: it is there. 2: it never will be. 3: the monitor may ask again. */
static uint32_t read_one(const MonitorItem *item, Taken *taken)
{
    Fetch *f;
    int64_t took;
    uint32_t is;
    bool now;

    if (!item->len || item->len > MiB || item->to > store.size ||
        item->len > store.size - item->to || !monitors_own(item)) {
        warn_report("rootstock: the monitor asked to read 0x%" PRIx64
                    " bytes at 0x%" PRIx64 " of the translation file to 0x%"
                    PRIx64, item->len, item->to, item->at);
        return 2;
    }
    if (!store.memory.need(item->at, item->len)) {
        return 3;
    }
    WITH_QEMU_LOCK_GUARD(&store.fetch_lock) {
        f = find_fetch(item->to, item->len);
        if (f) {
            return take_fetch(f, item, taken);
        }
        f = free_fetch();
        if (!f) {
            return 3;
        }
        now = !store.slow && were_there(item->to, item->len);
        *f = (Fetch) {
            .io = at_offset(item->to, NULL),
            .state = now ? FETCH_BEGUN : FETCH_WANTED,
            .at = item->to,
            .len = item->len,
            .when = g_get_monotonic_time() / 1000,
            .buffer = g_malloc(item->len),
        };
        if (!now) {
            store.handed++;
            qemu_cond_signal(&store.fetch_cond);
            return 3;
        }
    }
    took = ask_for(f);
    store.asks++;
    store.longest = MAX(store.longest, took);
    if (took >= ASK_SLOW) {
        if (took >= ASK_LONG || (store.last_slow &&
                                 store.asks - store.last_slow < ASKS_NEAR)) {
            store.spells += !store.slow;
            store.slow = true;
            store.quick = 0;
        }
        store.last_slow = store.asks;
    }
    is = take_fetch(f, item, taken);
    qemu_mutex_unlock(&store.fetch_lock);
    return is;
}

void store_reads(uint32_t place, uint32_t count)
{
    uint64_t at = qatomic_load_acquire(&store.memory.shared->reads_at);
    const MonitorItem all = { .at = at, .len = MONITOR_ITEMS * sizeof(all) };
    MonitorItem *items, used;
    Taken taken = { };
    bool late = false;

    if (!store.size || at % 8 || !monitors_own(&all)) {
        store_broken("place of reads", at);
        return;
    }
    if (!count || count > MONITOR_ITEMS || place > MONITOR_ITEMS - count) {
        store_broken("call for reads", (uint64_t)count << 16 | place);
        return;
    }
    /*
     * The monitor has written these, so there is memory for them. For the rest
     * of the array there may be none yet, and none to be had.
     */
    used.at = at + place * sizeof(used);
    used.len = count * sizeof(used);
    if (!monitors_words(&used)) {
        store_broken("place of reads", used.at);
        return;
    }
    items = (MonitorItem *)(store.memory.low + at) + place;
    for (uint32_t i = 0; i < count; i++) {
        const MonitorItem item = items[i];
        uint32_t is;

        if (item.what != MONITOR_DO_READ) {
            store_broken("read that it calls for", item.what);
            return;
        }
        is = read_one(&item, &taken);
        late |= is == 3;
        /* The place is the monitor's again as soon as `done` says so. */
        qatomic_store_release(&items[i].done, is);
    }
    if (!late) {
        drop_taken(&taken);
    }
}

/* ------------------------------------------------------------- writing --- */

/* False: it was not done */
static bool item_do(const MonitorItem *item, HANDLE event)
{
    DWORD err = 0;

    if ((item->to | item->len) % 4096 || item->to > store.size ||
        item->len > store.size - item->to ||
        item->what < MONITOR_DO_WRITE || item->what > MONITOR_DO_READ_AHEAD ||
        (item->what == MONITOR_DO_WRITE && !monitors_words(item))) {
        warn_report("rootstock: the monitor asked for %u with 0x%" PRIx64
                    " bytes at 0x%" PRIx64 " for 0x%" PRIx64 " of the "
                    "translation file", item->what, item->len, item->at,
                    item->to);
        return false;
    }
    if (!item->len) {
        return true;
    }
    switch (item->what) {
    case MONITOR_DO_WRITE:
        err = write_all(store.memory.low + item->at, item->len, item->to,
                        event);
        if (!err) {
            mark(item->to, item->len);
        }
        break;
    case MONITOR_DO_GIVE_BACK:
        err = give_back(item->to, item->len, event);
        break;
    case MONITOR_DO_READ_AHEAD:
        will_need(item->to, item->to + item->len);
        break;
    }
    if (err && !store.full) {
        store.full = true;
        warn_report("rootstock: the translation file '%s' could not %s: error "
                    "%lu. What is translated is partly translated again at the "
                    "next start", store.path,
                    item->what == MONITOR_DO_WRITE ? "be written" :
                    "give room back", (unsigned long)err);
    }
    return !err;
}

/* Under the lock: the list that the monitor has given is still to be done. */
static bool list_waits(void)
{
    MonitorShared *s = store.memory.shared;

    return !qatomic_read(&store.held) &&
           qatomic_load_acquire(&s->given) != s->saved;
}

/* Does the lists of what is to be written, one after the other. */
static void *list_thread(void *arg)
{
    HANDLE event = CreateEvent(NULL, TRUE, FALSE, NULL);

    for (;;) {
        WaitForSingleObject(store.call, INFINITE);
        QEMU_LOCK_GUARD(&store.lock);
        while (list_waits()) {
            MonitorShared *s = store.memory.shared;
            uint64_t given = qatomic_read(&s->given);
            uint64_t n = qatomic_read(&s->save_len);
            MonitorItem all = { .at = qatomic_read(&s->save_at) };
            MonitorItem *list = (MonitorItem *)(store.memory.low + all.at);

            if (given != s->saved + 1) {
                store_broken("count of lists", given);
                break;
            }
            all.len = n * sizeof(*list);
            if (!n || n > MONITOR_ITEMS || all.at % 8 ||
                !monitors_words(&all)) {
                store_broken("list", all.at);
                break;
            }
            memcpy(store.items, list, all.len);
            store.writes = true;
            qemu_mutex_unlock(&store.lock);
            for (unsigned int i = 0; i < n; i++) {
                bool good = item_do(&store.items[i], event);

                forget_fetches(&store.items[i]);
                qatomic_set(&list[i].done, good ? 1 : 2);
            }
            qemu_mutex_lock(&store.lock);
            store.writes = false;
            qatomic_store_release(&s->saved, given);
        }
        qemu_cond_broadcast(&store.cond);
    }
    return NULL;
}

void store_call(void)
{
    if (store.size) {
        SetEvent(store.call);
    }
}

bool store_hold(int ms)
{
    int64_t end = g_get_monotonic_time() / 1000 + ms;

    if (!store.size) {
        return true;
    }
    WITH_QEMU_LOCK_GUARD(&store.lock) {
        /* The vCPU may have been stopped before it could make the call. */
        SetEvent(store.call);
        while (store.writes || list_waits()) {
            int64_t left = end - g_get_monotonic_time() / 1000;

            if (left <= 0) {
                return false;
            }
            qemu_cond_timedwait(&store.cond, &store.lock, left);
        }
        qatomic_set(&store.held, true);
    }
    tell_ahead();
    return true;
}

void store_go_on(void)
{
    qatomic_set(&store.held, false);
}

static void store_exit(Notifier *n, void *data)
{
    /*
     * What is written is Windows' to bring to the disk, as after any other
     * write. What is lost with the power, or is left here because the disk is
     * slow, the monitor finds missing.
     */
    if (!store_hold(3000)) {
        warn_report("rootstock: the disk of '%s' is too slow to wait for. "
                    "What was translated last is translated again", store.path);
    }
    tell_fetches();
}

/* ------------------------------------------------------------- opening --- */

/*
 * Gives the file the length that it keeps. It is as long as the user allows, or
 * 64 GiB but not more than a tenth of what the disk has free, and never cut.
 */
static bool set_length(uint64_t limit, Error **errp)
{
    LARGE_INTEGER is, to;
    HANDLE event = CreateEvent(NULL, TRUE, FALSE, NULL);
    DWORD n, err = control(FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &n, event);

    CloseHandle(event);
    if (err) {
        error_setg(errp, "the file system of '%s' has no sparse files: error "
                   "%lu", store.path, (unsigned long)err);
        return false;
    }
    limit = QEMU_ALIGN_DOWN(limit, 4096);
    if (!limit) {
        g_autofree char *dir = g_path_get_dirname(store.path);
        g_autofree wchar_t *wide = g_utf8_to_utf16(dir, -1, NULL, NULL, NULL);
        ULARGE_INTEGER free;

        limit = 64 * GiB;
        if (GetDiskFreeSpaceExW(wide, &free, NULL, NULL)) {
            limit = MIN(limit, QEMU_ALIGN_DOWN(free.QuadPart / 10, 4096));
        }
        if (limit < 64 * MiB) {
            error_setg(errp, "the disk of '%s' has too little room",
                       store.path);
            return false;
        }
    }
    if (!GetFileSizeEx(store.file, &is)) {
        error_setg_win32(errp, GetLastError(), "'%s'", store.path);
        return false;
    }
    to.QuadPart = MAX(limit, ROUND_UP(is.QuadPart, 4096));
    if (to.QuadPart != is.QuadPart &&
        (!SetFilePointerEx(store.file, to, NULL, FILE_BEGIN) ||
         !SetEndOfFile(store.file))) {
        error_setg_win32(errp, GetLastError(), "'%s' cannot have 0x%" PRIx64
                         " bytes", store.path, (uint64_t)to.QuadPart);
        return false;
    }
    store.size = to.QuadPart;
    store.seen = bitmap_new(DIV_ROUND_UP(MIN(store.size, SEEN), 4096));
    return true;
}

uint64_t store_open(const char *path, uint64_t limit, const StoreMemory *memory,
                    Error **errp)
{
    static Notifier notifier = { .notify = store_exit };
    g_autofree wchar_t *wide = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
    QemuThread thread;

    if (!wide) {
        error_setg(errp, "'%s' is no name of a file", path);
        return 0;
    }
    store.path = g_strdup(path);
    store.memory = *memory;
    /*
     * Nobody else may open it meanwhile. That of a machine that has just ended,
     * or that a virus scanner looks at, is there again a little later.
     */
    for (int tries = 0; tries < 20; tries++) {
        store.file = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL |
                                 FILE_FLAG_OVERLAPPED |
                                 FILE_FLAG_RANDOM_ACCESS, NULL);
        if (store.file != INVALID_HANDLE_VALUE ||
            GetLastError() != ERROR_SHARING_VIOLATION) {
            break;
        }
        g_usleep(25 * 1000);
    }
    if (store.file == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_SHARING_VIOLATION) {
            error_setg(errp, "'%s' is in use, by another running VM or by a "
                       "program that looks through files", path);
        } else {
            error_setg_win32(errp, GetLastError(), "'%s'", path);
        }
        return 0;
    }
    if (!set_length(limit, errp)) {
        CloseHandle(store.file);
        return 0;
    }
    store.call = CreateEvent(NULL, FALSE, FALSE, NULL);
    store.held = true;          /* until the machine's first reset */
    qemu_mutex_init(&store.lock);
    qemu_cond_init(&store.cond);
    qemu_mutex_init(&store.fetch_lock);
    qemu_cond_init(&store.fetch_cond);
    qemu_mutex_init(&store.ahead_lock);
    qemu_cond_init(&store.ahead_cond);
    qemu_thread_create(&thread, "rootstock-store", list_thread, NULL,
                       QEMU_THREAD_DETACHED);
    qemu_thread_create(&thread, "rootstock-ahead", ahead_thread, NULL,
                       QEMU_THREAD_DETACHED);
    for (int i = 0; i < FETCHERS; i++) {
        qemu_thread_create(&thread, "rootstock-read", fetch_thread, NULL,
                           QEMU_THREAD_DETACHED);
    }
    qemu_add_exit_notifier(&notifier);
    return store.size;
}
