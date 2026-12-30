/*
 * Rootstock's translation file on Windows, on a disk that is slow
 *
 * ReadFile() is this file's own: what its disk hasn't given yet it waits for
 * before it returns, as Windows can with reads that are to be asynchronous.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/lockable.h"
#include "qemu/thread.h"
#include "qemu/units.h"

static BOOL read_slowly(HANDLE file, void *to, DWORD len, DWORD *n,
                        OVERLAPPED *io);

/* Its file is gone with this process, however that ends. */
static HANDLE open_for_once(const wchar_t *name, DWORD access, DWORD share,
                            SECURITY_ATTRIBUTES *security, DWORD how,
                            DWORD flags, HANDLE like)
{
    return CreateFileW(name, access | DELETE, share, security, how,
                       flags | FILE_FLAG_DELETE_ON_CLOSE, like);
}

#define CreateFileW open_for_once
#define ReadFile read_slowly
#ifndef STORE_WINDOWS
#define STORE_WINDOWS "../../accel/rootstock/store-windows.c"
#endif
#include STORE_WINDOWS
#undef CreateFileW
#undef ReadFile

#define FILE_SIZE (256 * MiB)
#define MEMORY    (4 * MiB)
#define READS_AT  4096
#define TO        MiB           /* where in memory what is read goes */
#define PIECE     (24 * KiB)

static MachineState machine = { .ram_size = GiB };
MachineState *current_machine = &machine;

void qemu_system_vmstop_request_prepare(void)
{
}

void qemu_system_vmstop_request(RunState reason)
{
    g_error("the store has stopped the machine");
}

void qemu_add_exit_notifier(Notifier *notify)
{
}

/* The disk serves one after the other. */
static struct {
    QemuMutex lock;
    int64_t seek;               /* us */
    int64_t rate;               /* bytes in a us */
    bool cached[FILE_SIZE / (64 * KiB)];
} disk;

static void use_disk(uint64_t len)
{
    int64_t takes = disk.seek + len / disk.rate, end;

    QEMU_LOCK_GUARD(&disk.lock);
    end = g_get_monotonic_time() + takes;
    /* Windows ends a sleep milliseconds late: a quick disk would be slow. */
    if (takes > 5000) {
        g_usleep(takes);
    }
    while (g_get_monotonic_time() < end) {
        /* what is left */
    }
}

static void set_disk(int64_t seek, int64_t rate)
{
    disk.seek = seek;
    disk.rate = rate;
    memset(disk.cached, 0, sizeof(disk.cached));
}

static BOOL read_slowly(HANDLE file, void *to, DWORD len, DWORD *n,
                        OVERLAPPED *io)
{
    uint64_t at = (uint64_t)io->OffsetHigh << 32 | io->Offset;

    for (uint64_t i = at / (64 * KiB); i * 64 * KiB < at + len; i++) {
        if (!qatomic_read(&disk.cached[i])) {
            use_disk(64 * KiB);
            qatomic_set(&disk.cached[i], true);
        }
    }
    return ReadFile(file, to, len, n, io);
}

static uint8_t *memory;

static bool need(uint64_t at, uint64_t len)
{
    return true;
}

static uint8_t byte_at(uint64_t at)
{
    return at / 4096 * 7 + at % 251;
}

static void open_store(void)
{
    static MonitorShared shared = { .reads_at = READS_AT };
    g_autofree char *path = NULL;
    g_autofree uint8_t *bytes = g_malloc(MiB);
    HANDLE event = CreateEvent(NULL, TRUE, FALSE, NULL);
    StoreMemory of = { .from = 4096, .to = MEMORY, .shared = &shared,
                       .need = need };
    int fd = g_file_open_tmp("rootstock-store-XXXXXX", &path, NULL);

    close(fd);
    of.low = memory = g_malloc0(MEMORY);
    qemu_mutex_init(&disk.lock);
    g_assert_cmpuint(store_open(path, FILE_SIZE, &of, &error_abort), ==,
                     FILE_SIZE);
    for (uint64_t at = 0; at < FILE_SIZE; at += MiB) {
        for (uint64_t i = 0; i < MiB; i++) {
            bytes[i] = byte_at(at + i);
        }
        g_assert_cmpuint(write_all(bytes, MiB, at, event), ==, 0);
    }
    CloseHandle(event);
    store_go_on();
}

/* Asks as a vCPU does until the piece is there. The longest call, in us */
static int64_t fetch(uint64_t at)
{
    MonitorItem *item = (MonitorItem *)(memory + READS_AT);
    int64_t longest = 0, end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    memset(memory + TO, 0, PIECE);
    for (;;) {
        int64_t begin = g_get_monotonic_time();

        *item = (MonitorItem) { .what = MONITOR_DO_READ, .at = TO, .to = at,
                                .len = PIECE };
        store_reads(0, 1);
        longest = MAX(longest, g_get_monotonic_time() - begin);
        if (item->done != 3) {
            break;
        }
        g_assert_cmpint(begin, <, end);
        g_usleep(1000);
    }
    g_assert_cmpuint(item->done, ==, 1);
    for (uint64_t i = 0; i < PIECE; i++) {
        g_assert_cmpuint(memory[TO + i], ==, byte_at(at + i));
    }
    return longest;
}

static int64_t fetch_some(unsigned int n)
{
    int64_t longest = 0;

    for (unsigned int i = 0; i < n; i++) {
        longest = MAX(longest, fetch(i * 37 % 200 * MiB + 128 * KiB));
    }
    return longest;
}

/* Asks once: whether it was there at once */
static bool is_at_once(uint64_t at)
{
    MonitorItem *item = (MonitorItem *)(memory + READS_AT);

    *item = (MonitorItem) { .what = MONITOR_DO_READ, .at = TO, .to = at,
                            .len = PIECE };
    store_reads(0, 1);
    return item->done == 1;
}

static bool is_there(unsigned int i)
{
    return is_at_once(i * 37 % 200 * MiB + 128 * KiB);
}

static void test_no_vcpu_waits_for_a_slow_disk(void)
{
    int64_t longest;

    set_disk(100000, 8);
    longest = fetch_some(20);
    g_test_message("a vCPU waited %.1f ms at most", longest / 1000.0);
    g_assert_cmpint(longest, <, 50000);
    /* And what is there it has at once. */
    set_disk(0, 1000);
    fetch_some(40);
    for (unsigned int i = 0; i < 20; i++) {
        g_assert_true(is_there(i));
    }
}

/* Asks once for two pieces: bit 0 and 1 say which was there at once. */
static unsigned int are_there(uint64_t a, uint64_t b)
{
    MonitorItem *items = (MonitorItem *)(memory + READS_AT);

    items[0] = (MonitorItem) { .what = MONITOR_DO_READ, .at = TO, .to = a,
                               .len = PIECE };
    items[1] = (MonitorItem) { .what = MONITOR_DO_READ, .at = TO + PIECE,
                               .to = b, .len = PIECE };
    store_reads(0, 2);
    return (items[0].done == 1) | (items[1].done == 1) << 1;
}

/* While the disk is slow, threads read all. */
static void stay_slow(void)
{
    QEMU_LOCK_GUARD(&store.fetch_lock);
    store.slow = true;
    store.quick = 0;
}

/*
 * What the monitor wants can lie in two parts, and it uses neither without the
 * other. If each were gone once it was taken, a call would have the one and
 * the next the other, for ever.
 */
static void test_two_parts_come_by_one_call(void)
{
    const uint64_t a = 210 * MiB, b = 211 * MiB;
    unsigned int calls = 1;

    set_disk(0, 1000);
    stay_slow();
    g_assert_false(is_at_once(a));
    g_usleep(100000);
    while (are_there(a, b) != 3) {
        g_assert_cmpuint(calls++, <, 20);
        g_usleep(50000);
        stay_slow();
    }
    g_test_message("both came by call %u", calls);
}

/* It takes longer than a second, and others are wanted meanwhile. */
static void test_a_slow_read_is_not_lost(void)
{
    const uint64_t a = 220 * MiB;
    unsigned int handed;

    set_disk(1500000, 1000);
    stay_slow();
    g_assert_false(is_at_once(a));
    g_usleep(2500000);
    set_disk(0, 1000);
    stay_slow();
    is_at_once(a + MiB);
    handed = store.handed;
    g_assert_true(is_at_once(a));
    g_assert_cmpuint(store.handed, ==, handed);
}

/* Windows has given the memory to something else: nobody can know. */
static void test_one_waits_when_the_cache_has_gone(void)
{
    unsigned int waited = 0;

    set_disk(0, 1000);
    fetch_some(40);
    set_disk(100000, 8);
    for (unsigned int i = 0; i < 20; i++) {
        waited += fetch(i * 37 % 200 * MiB + 128 * KiB) > 50000;
    }
    g_test_message("%u of 20 waited", waited);
    g_assert_cmpuint(waited, <=, 1);
}

/*
 * Another program has a vCPU's CPU now and then, and the disk isn't slow. True:
 * so it was. False: this host was busy by itself, and that can be too often.
 */
static bool try_a_busy_host(void)
{
    bool held;

    set_disk(0, 1000);
    fetch_some(40);
    /* It can have been so by now. */
    held = store.slow;
    for (unsigned int i = 0; i < 200; i++) {
        const bool ours = i % 40 == 39;
        int64_t took = -g_get_monotonic_time();
        bool there;

        if (ours) {
            /* This one takes 5 ms. */
            disk.seek = 5000;
            disk.cached[(i % 20 * 37 % 200 * MiB + 128 * KiB) / (64 * KiB)] =
                false;
        }
        there = is_there(i % 20);
        disk.seek = 0;
        took += g_get_monotonic_time();
        held |= took >= (ours ? ASK_LONG : ASK_SLOW);
        if (!there) {
            g_assert_true(held);
            return false;
        }
    }
    return true;
}

static void test_a_busy_host_is_no_slow_disk(void)
{
    for (unsigned int i = 0; i < 20; i++) {
        if (try_a_busy_host()) {
            return;
        }
    }
    g_test_skip("this host is too busy for it");
}

static void *read_as_the_guest(void *opaque)
{
    int64_t *end = opaque;
    uintptr_t n = 0;

    while (g_get_monotonic_time() < *end) {
        use_disk(MiB);
        n++;
    }
    return (void *)n;
}

/* So many MiB the guest gets of its disk in 12 s beside our reading ahead */
static unsigned int beside_us(int64_t rate)
{
    int64_t end = g_get_monotonic_time() + 12 * G_USEC_PER_SEC;
    QemuThread guest;
    unsigned int n;

    set_disk(0, rate);
    will_need(0, FILE_SIZE);
    qemu_thread_create(&guest, "guest", read_as_the_guest, &end,
                       QEMU_THREAD_JOINABLE);
    n = (uintptr_t)qemu_thread_join(&guest);
    g_test_message("at %d MB/s the guest had %u MiB in 12 s, and %u were read "
                   "ahead", (int)rate, n, (unsigned int)(store.read / MiB));
    tell_ahead();
    return n;
}

static void test_a_slow_disk_is_the_guests(void)
{
    g_assert_cmpuint(beside_us(8), >=, 12 * 8 * 3 / 4);
}

/*
 * `seen` is as long as the file. Behind it nothing can be read here, so that a
 * look there ends the test.
 */
static void guard_seen(void)
{
    const size_t is = FILE_SIZE / 4096 / 8;
    void *at = VirtualAlloc(NULL, SEEN / 4096 / 8 + MiB, MEM_RESERVE,
                            PAGE_READWRITE);

    g_assert_nonnull(at);
    g_assert_nonnull(VirtualAlloc(at, is, MEM_COMMIT, PAGE_READWRITE));
    memcpy(at, store.seen, is);
    store.seen = at;
}

/* No range that the monitor names wrongly may do more than fail. */
static void test_what_is_not_in_the_file_is_refused(void)
{
    static const uint64_t bad[][2] = {
        { FILE_SIZE, 4096 },
        { FILE_SIZE - 4096, 8192 },
        { SEEN - 8192, 8192 },
        { SEEN, 4096 },
        { UINT64_MAX - 4095, 4096 },
        { UINT64_MAX - 4095, 8192 },
    };
    static const uint32_t lists[] = {
        MONITOR_DO_WRITE, MONITOR_DO_GIVE_BACK, MONITOR_DO_READ_AHEAD
    };
    MonitorItem *item = (MonitorItem *)(memory + READS_AT);
    HANDLE event = CreateEvent(NULL, TRUE, FALSE, NULL);

    set_disk(0, 1000);
    for (unsigned int i = 0; i < ARRAY_SIZE(bad); i++) {
        *item = (MonitorItem) { .what = MONITOR_DO_READ, .at = TO,
                                .to = bad[i][0], .len = bad[i][1] };
        store_reads(0, 1);
        g_assert_cmpuint(item->done, ==, 2);
        for (unsigned int k = 0; k < ARRAY_SIZE(lists); k++) {
            const MonitorItem its = { .what = lists[k], .at = TO,
                                      .to = bad[i][0], .len = bad[i][1] };

            forget_fetches(&its);
            g_assert_false(item_do(&its, event));
        }
    }
    CloseHandle(event);
    /* The file's last bytes are still to be had. */
    fetch(FILE_SIZE - PIECE);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    open_store();
    g_test_add_func("/rootstock-store/slow",
                    test_no_vcpu_waits_for_a_slow_disk);
    g_test_add_func("/rootstock-store/busy", test_a_busy_host_is_no_slow_disk);
    g_test_add_func("/rootstock-store/gone",
                    test_one_waits_when_the_cache_has_gone);
    g_test_add_func("/rootstock-store/parts", test_two_parts_come_by_one_call);
    g_test_add_func("/rootstock-store/late", test_a_slow_read_is_not_lost);
    g_test_add_func("/rootstock-store/ahead", test_a_slow_disk_is_the_guests);
    guard_seen();
    g_test_add_func("/rootstock-store/outside",
                    test_what_is_not_in_the_file_is_refused);
    return g_test_run();
}
