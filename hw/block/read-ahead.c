/*
 * Reading a guest's disk ahead by what its last start read
 *
 * A guest that starts reads its disk one piece after the other, and waits for
 * each. Where the host has none of it in memory, that is most of the start's
 * first seconds. Starts read much the same, so the pieces that one start read
 * are kept in a file, and are read before the guest asks for them at the next.
 * They go into a buffer that nobody looks at: the host's page cache keeps them.
 *
 * All of it but the list's making runs in a thread of its own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/aio-wait.h"
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/coroutine.h"
#include "qemu/crc32c.h"
#include "qemu/error-report.h"
#include "qemu/lockable.h"
#include "qemu/memalign.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "block/block_int.h"
#include "hw/block/read-ahead.h"
#include "read-ahead-pace.h"
#include "system/iothread.h"
#include "system/runstate.h"
#ifdef CONFIG_DARWIN
#include <mach/mach.h>
#endif

/* On Windows it takes no path in UTF-8, which all of QEMU's are: use g_stat() */
#undef stat
#pragma GCC poison stat

/* What the list counts in */
#define UNIT       (64 * KiB)
/* No list names more than this many */
#define UNITS_MAX  (2 * GiB / UNIT)
/*
 * The list is in the order of the guest's reads, which jump about. So many
 * units after one another are read in the order of the disk instead. With more
 * of them the guest's firmware, which is quick, waits for what comes last.
 */
#define GROUP      (16 * MiB / UNIT)
/* A gap of so many units is read along, which is quicker than a new request */
#define GAP        (256 * KiB / UNIT)
/* The longest request */
#define PIECE      (1 * MiB / UNIT)
/*
 * How far the reading is ahead of the guest. The host drops first what it has
 * read long ago and nobody has used since.
 */
#define WINDOW     (512 * MiB / UNIT)

#define LIST_MAGIC "RSREAD01"

/* The file: this, and @count times ListRange. Everything is little-endian */
typedef struct ListHead {
    char magic[8];
    uint64_t disk;              /* its size in bytes */
    uint32_t count;
    uint32_t crc;               /* CRC-32C of the ranges */
} ListHead;

typedef struct ListRange {
    uint32_t first;             /* in units, as all below */
    uint32_t count;
} ListRange;

QEMU_BUILD_BUG_ON(sizeof(ListHead) != 24 || sizeof(ListRange) != 8);

typedef struct Piece {
    uint32_t first;
    uint32_t count;
    uint32_t place;             /* what the list names before its group */
} Piece;

struct ReadAhead {
    BlockBackend *blk;
    char *path;
    uint64_t disk;
    uint32_t units;             /* of the disk */
    uint32_t seconds;
    IOThread *thread;
    bool stop;                  /* atomic: the device goes */
    bool noting;                /* atomic: the guest's reads are noted */
    unsigned coroutines;        /* atomic: not yet ended */

    QemuMutex lock;             /* of the fields below */
    int64_t first_read;         /* 0: none yet */
    unsigned long *seen;        /* the units that the guest has read */
    uint32_t *order;            /* and in which order it came to them */
    uint32_t ordered;
    unsigned long *listed;      /* the last start's units; NULL: no list */
    uint32_t covered;           /* those that the guest has read */
    uint64_t reads;
    uint64_t reads_listed;      /* those that the list had all of */

    /* Only for the thread */
    Piece *pieces;
    uint32_t n_pieces;
    uint32_t next;
    unsigned workers;
    unsigned under_way;         /* requests */
    ReadAheadPace pace;
    int64_t look_next;          /* at the host's memory */
    bool no_room;               /* it had too little: nothing more is read */
    uint64_t bytes;             /* read ahead so far */
    int64_t begun, ended;
    uint32_t n_listed;
};

void read_ahead_note(ReadAhead *ra, uint64_t offset, uint64_t bytes)
{
    uint32_t unit, last;
    bool listed;

    if (!ra || !qatomic_read(&ra->noting) || !bytes ||
        offset + bytes > ra->disk) {
        return;
    }
    last = (offset + bytes - 1) / UNIT;

    QEMU_LOCK_GUARD(&ra->lock);
    if (!qatomic_read(&ra->noting)) {
        return;
    }
    if (!ra->first_read) {
        ra->first_read = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
    listed = ra->listed;
    for (unit = offset / UNIT; unit <= last; unit++) {
        bool in_list = ra->listed && test_bit(unit, ra->listed);

        listed &= in_list;
        if (!test_and_set_bit(unit, ra->seen)) {
            ra->covered += in_list;
            if (ra->ordered < UNITS_MAX) {
                ra->order[ra->ordered++] = unit;
            }
        }
    }
    ra->reads++;
    ra->reads_listed += listed;
}

/* The ranges of the file, @count of them, or NULL if it isn't a list for us */
static ListRange *list_load(ReadAhead *ra, uint32_t *count)
{
    g_autofree char *data = NULL;
    const size_t largest = sizeof(ListHead) + UNITS_MAX * sizeof(ListRange);
    ListHead *head;
    ListRange *ranges;
    uint64_t total = 0;
    GStatBuf st;
    size_t size;

    if (g_stat(ra->path, &st) < 0 || !S_ISREG(st.st_mode) ||
        st.st_size > largest ||
        !g_file_get_contents(ra->path, &data, &size, NULL) ||
        size < sizeof(*head)) {
        return NULL;
    }
    head = (ListHead *)data;
    ranges = (ListRange *)(head + 1);
    *count = le32_to_cpu(head->count);
    if (memcmp(head->magic, LIST_MAGIC, sizeof(head->magic)) ||
        le64_to_cpu(head->disk) != ra->disk || !*count ||
        size != sizeof(*head) + (uint64_t)*count * sizeof(*ranges) ||
        le32_to_cpu(head->crc) != crc32c(0xffffffff, (uint8_t *)ranges,
                                         *count * sizeof(*ranges))) {
        return NULL;
    }
    for (uint32_t i = 0; i < *count; i++) {
        uint64_t first = le32_to_cpu(ranges[i].first);
        uint64_t n = le32_to_cpu(ranges[i].count);

        total += n;
        if (!n || first + n > ra->units || total > UNITS_MAX) {
            return NULL;
        }
        ranges[i] = (ListRange) { first, n };
    }
    return g_memdup2(ranges, *count * sizeof(*ranges));
}

static int unit_compare(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

    return x < y ? -1 : x > y;
}

/* Make the last start's list ours: what to read, in which order */
static void list_take(ReadAhead *ra)
{
    g_autofree ListRange *ranges = NULL;
    g_autofree uint32_t *units = g_new(uint32_t, UNITS_MAX);
    unsigned long *listed;
    uint32_t count = 0, n = 0;

    ranges = list_load(ra, &count);
    if (!ranges) {
        return;
    }
    listed = bitmap_new(ra->units);
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t k = 0; k < ranges[i].count; k++) {
            units[n++] = ranges[i].first + k;
        }
        bitmap_set(listed, ranges[i].first, ranges[i].count);
    }

    ra->pieces = g_new(Piece, n);
    for (uint32_t group = 0; group < n; group += GROUP) {
        uint32_t end = MIN(n, group + GROUP);
        Piece *p = NULL;

        qsort(units + group, end - group, sizeof(*units), unit_compare);
        for (uint32_t i = group; i < end; i++) {
            uint32_t to = units[i] + 1;

            if (p && to <= p->first + PIECE &&
                units[i] <= p->first + p->count + GAP) {
                p->count = MAX(p->count, to - p->first);
                continue;
            }
            p = &ra->pieces[ra->n_pieces++];
            *p = (Piece) { units[i], 1, group };
        }
    }

    QEMU_LOCK_GUARD(&ra->lock);
    ra->listed = listed;
    ra->n_listed = bitmap_count_one(listed, ra->units);
    for (uint32_t i = 0; i < ra->ordered; i++) {
        ra->covered += test_bit(ra->order[i], listed);
    }
}

/* Write what this start read; the MiB of it */
static uint64_t list_save(ReadAhead *ra)
{
    g_autofree char *data = g_malloc(sizeof(ListHead) +
                                     UNITS_MAX * sizeof(ListRange));
    g_autoptr(GError) err = NULL;
    ListHead *head = (ListHead *)data;
    ListRange *ranges = (ListRange *)(head + 1);
    uint32_t count = 0;

    /* Nobody adds to it any more */
    for (uint32_t i = 0; i < ra->ordered; i++) {
        if (i && ra->order[i] == ra->order[i - 1] + 1) {
            ranges[count - 1].count =
                cpu_to_le32(le32_to_cpu(ranges[count - 1].count) + 1);
        } else {
            ranges[count++] = (ListRange) { cpu_to_le32(ra->order[i]),
                                            cpu_to_le32(1) };
        }
    }
    memcpy(head->magic, LIST_MAGIC, sizeof(head->magic));
    head->disk = cpu_to_le64(ra->disk);
    head->count = cpu_to_le32(count);
    head->crc = cpu_to_le32(crc32c(0xffffffff, (uint8_t *)ranges,
                                   count * sizeof(*ranges)));
    /* It takes the old one's place once all of it is there */
    if (!g_file_set_contents(ra->path, data,
                             sizeof(*head) + count * sizeof(*ranges), &err)) {
        warn_report("read-ahead: %s", err->message);
        return 0;
    }
    return ra->ordered * (uint64_t)UNIT / MiB;
}

/*
 * A guest that went another way this time, such as into its recovery, or that
 * did not get far. The usual start's list is the better one for the next.
 */
static bool list_stays(ReadAhead *ra)
{
    return ra->ordered < ra->n_listed / 2 && ra->covered < ra->n_listed / 2;
}

static bool over(ReadAhead *ra)
{
    return qatomic_read(&ra->stop) || !qatomic_read(&ra->noting);
}

static uint32_t covered(ReadAhead *ra)
{
    QEMU_LOCK_GUARD(&ra->lock);
    return ra->covered;
}

/* What the host can still give, or UINT64_MAX where it does not say */
static uint64_t host_available(void)
{
#if defined(CONFIG_LINUX)
    g_autofree char *text = NULL;

    if (g_file_get_contents("/proc/meminfo", &text, NULL, NULL)) {
        return read_ahead_meminfo_available(text);
    }
#elif defined(_WIN32)
    MEMORYSTATUSEX host = { .dwLength = sizeof(host) };

    if (GlobalMemoryStatusEx(&host)) {
        return host.ullAvailPhys;
    }
#elif defined(CONFIG_DARWIN)
    vm_statistics64_data_t vm;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    mach_port_t host = mach_host_self();
    kern_return_t ret = host_statistics64(host, HOST_VM_INFO64,
                                          (host_info64_t)&vm, &count);

    mach_port_deallocate(mach_task_self(), host);
    if (ret == KERN_SUCCESS) {
        /* What is free, and what it has read of files */
        return ((uint64_t)vm.free_count + vm.external_page_count) *
               vm_kernel_page_size;
    }
#endif
    return UINT64_MAX;
}

static bool host_has_room(ReadAhead *ra, int64_t now)
{
    if (!ra->no_room && now >= ra->look_next) {
        ra->look_next = now + 50 * SCALE_MS;
        ra->no_room = !read_ahead_has_room(host_available());
    }
    return !ra->no_room;
}

static void coroutine_ended(ReadAhead *ra)
{
    qatomic_dec(&ra->coroutines);
    aio_wait_kick();
}

static void coroutine_fn worker_run(void *opaque)
{
    ReadAhead *ra = opaque;
    void *buffer = blk_try_blockalign(ra->blk, PIECE * UNIT);

    while (buffer && !over(ra) && ra->next < ra->n_pieces) {
        Piece *p = &ra->pieces[ra->next];
        int64_t at = p->first * (int64_t)UNIT;
        int64_t bytes = MIN(p->count * (int64_t)UNIT, ra->disk - at);
        int64_t begun = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        int ret;

        if (!host_has_room(ra, begun)) {
            break;
        }
        if (p->place > covered(ra) + WINDOW ||
            !read_ahead_pace_may(&ra->pace, begun, ra->under_way)) {
            qemu_co_sleep_ns(QEMU_CLOCK_REALTIME, 10 * SCALE_MS);
            continue;
        }
        ra->next++;
        ra->under_way++;
        ret = blk_co_pread(ra->blk, at, bytes, buffer, 0);
        ra->under_way--;
        read_ahead_pace_ended(&ra->pace, begun,
                              qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
        if (ret < 0) {
            /* The guest will hear of it if it wants the same */
            ra->next = ra->n_pieces;
            break;
        }
        ra->bytes += bytes;
    }
    qemu_vfree(buffer);
    ra->ended = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    ra->workers--;
    coroutine_ended(ra);
}

static bool guest_started(ReadAhead *ra)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    QEMU_LOCK_GUARD(&ra->lock);
    return ra->first_read &&
           now - ra->first_read >= ra->seconds * NANOSECONDS_PER_SECOND;
}

static void coroutine_fn read_ahead_run(void *opaque)
{
    ReadAhead *ra = opaque;

    list_take(ra);
    ra->begun = ra->ended = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    read_ahead_pace_start(&ra->pace);
    for (int i = 0; ra->n_pieces && i < READ_AHEAD_MOST; i++) {
        ra->workers++;
        qatomic_inc(&ra->coroutines);
        qemu_coroutine_enter(qemu_coroutine_create(worker_run, ra));
    }
    while (!qatomic_read(&ra->stop) && !guest_started(ra)) {
        qemu_co_sleep_ns(QEMU_CLOCK_REALTIME, 100 * SCALE_MS);
    }
    WITH_QEMU_LOCK_GUARD(&ra->lock) {
        qatomic_set(&ra->noting, false);
    }
    while (ra->workers) {
        qemu_co_sleep_ns(QEMU_CLOCK_REALTIME, 10 * SCALE_MS);
    }
    if (!qatomic_read(&ra->stop)) {
        const double s = NANOSECONDS_PER_SECOND;
        g_autofree char *next = list_stays(ra) ?
            g_strdup("the list stays as it is") :
            g_strdup_printf("the new one has %" PRIu64 " MiB", list_save(ra));

        info_report("read-ahead: %" PRIu64 " MiB in %.1f s; of the guest's "
                    "%" PRIu64 " reads in its first %u s %" PRIu64 " were in "
                    "the list; the first came after %.1f s; %s%s",
                    ra->bytes / MiB, (ra->ended - ra->begun) / s, ra->reads,
                    ra->seconds, ra->reads_listed,
                    (ra->first_read - ra->begun) / s, next,
                    ra->no_room ? "; it ended early, as the host is short of "
                    "memory" : "");
    }
    coroutine_ended(ra);
}

/* Does the host keep in memory what is read of the disk? */
static bool page_cache_used(BlockBackend *blk)
{
    GRAPH_RDLOCK_GUARD_MAINLOOP();

    for (BlockDriverState *bs = blk_bs(blk); bs; bs = bdrv_primary_bs(bs)) {
        if (bs->open_flags & BDRV_O_NOCACHE) {
            return false;
        }
    }
    return true;
}

ReadAhead *read_ahead_new(BlockBackend *blk, const char *path,
                          uint32_t seconds)
{
    int64_t disk = blk_getlength(blk);
    Error *err = NULL;
    ReadAhead *ra;
    IOThread *thread;

    /* A disk that comes by migration may not be read before the guest runs */
    if (disk <= 0 || disk / UNIT >= UINT32_MAX || !page_cache_used(blk) ||
        runstate_check(RUN_STATE_INMIGRATE)) {
        return NULL;
    }
    thread = iothread_create("read-ahead", &err);
    if (!thread) {
        warn_report_err(err);
        return NULL;
    }
    ra = g_new0(ReadAhead, 1);
    ra->blk = blk;
    ra->path = g_strdup(path);
    ra->disk = disk;
    ra->units = DIV_ROUND_UP(disk, UNIT);
    ra->seconds = seconds;
    ra->thread = thread;
    ra->noting = true;
    ra->seen = bitmap_new(ra->units);
    ra->order = g_new(uint32_t, UNITS_MAX);
    ra->coroutines = 1;
    qemu_mutex_init(&ra->lock);
    aio_co_enter(iothread_get_aio_context(thread),
                 qemu_coroutine_create(read_ahead_run, ra));
    return ra;
}

void read_ahead_free(ReadAhead *ra)
{
    if (!ra) {
        return;
    }
    qatomic_set(&ra->stop, true);
    AIO_WAIT_WHILE_UNLOCKED(NULL, qatomic_read(&ra->coroutines));
    iothread_destroy(ra->thread);
    qemu_mutex_destroy(&ra->lock);
    g_free(ra->path);
    g_free(ra->seen);
    g_free(ra->order);
    g_free(ra->listed);
    g_free(ra->pieces);
    g_free(ra);
}
