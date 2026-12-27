/*
 * vmapple-virtio-blk-pci's barrier: macOS asks for it where the order of its
 * writes matters, with writes under way. The device flushes for it once every
 * write before it is done, and it ends as that flush ends.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/pci/pci_regs.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "libqos/generic-pcihost.h"
#include "libqos/libqos-malloc.h"
#include "libqos/virtio.h"
#include "libqos/virtio-pci.h"
#include "standard-headers/linux/virtio_blk.h"

#define VIRTIO_BLK_T_APPLE_BARRIER 0x10000

#define RAM_BASE   0x40000000
#define RAM_SIZE   0x20000000
#define SLOT       4
#define TIMEOUT_US (30 * 1000 * 1000)
#define NO_STATUS  0xff

typedef struct Disk {
    QTestState *qts;
    QGuestAllocator alloc;
    QGenericPCIHost host;
    QVirtioPCIDevice *dev;
    QVirtQueue *vq;
} Disk;

/* A QEMU whose disk is a blkdebug node, with @blkdebug's options, over none */
static QTestState *qemu_start(const char *blkdebug, const char *args)
{
    return qtest_initf("-M virt -cpu max -m 512 -blockdev driver=blkdebug,"
                       "node-name=disk,image.driver=null-co%s "
                       "-device vmapple-virtio-blk-pci,id=blk,variant=root,"
                       "drive=disk,addr=%d %s", blkdebug, SLOT, args);
}

/* The guest's driver from the device's reset on */
static void driver_start(Disk *d)
{
    uint64_t features;

    qvirtio_start_device(&d->dev->vdev);
    features = qvirtio_get_features(&d->dev->vdev);
    qvirtio_set_features(&d->dev->vdev,
                         features & ~(QVIRTIO_F_BAD_FEATURE |
                                      (1u << VIRTIO_RING_F_INDIRECT_DESC) |
                                      (1u << VIRTIO_RING_F_EVENT_IDX)));
    d->vq = qvirtqueue_setup(&d->dev->vdev, &d->alloc, 0);
    qvirtio_set_driver_ok(&d->dev->vdev);
}

static void disk_find(Disk *d)
{
    QPCIAddress addr = { .devfn = QPCI_DEVFN(SLOT, 0) };

    alloc_init(&d->alloc, 0, RAM_BASE, RAM_BASE + RAM_SIZE, 4096);
    qos_create_generic_pcihost(&d->host, d->qts, &d->alloc);
    d->dev = virtio_pci_new(&d->host.pci.bus, &addr);
    g_assert_nonnull(d->dev);
    g_assert_cmphex(qpci_config_readw(d->dev->pdev, PCI_VENDOR_ID), ==, 0x106b);

    qvirtio_pci_device_enable(d->dev);
    driver_start(d);
}

static void disk_start(Disk *d, const char *blkdebug)
{
    d->qts = qemu_start(blkdebug, "");
    disk_find(d);
}

static void disk_end(Disk *d)
{
    qvirtqueue_cleanup(d->dev->vdev.bus, d->vq, &d->alloc);
    qvirtio_pci_destructor(&d->dev->obj);
    g_free(d->dev);
    alloc_destroy(&d->alloc);
    qtest_quit(d->qts);
}

/*
 * Send a request with @len bytes of data to the disk's sector @sector, and give
 * the address of its status, which is NO_STATUS until the device answers.
 */
static uint64_t request_send_at(Disk *d, uint32_t type, uint64_t sector,
                                uint32_t len)
{
    struct virtio_blk_outhdr hdr = { .type = cpu_to_le32(type),
                                     .sector = cpu_to_le64(sector) };
    uint64_t addr = guest_alloc(&d->alloc, sizeof(hdr) + len + 1);
    uint64_t status = addr + sizeof(hdr) + len;
    uint32_t head;

    qtest_memset(d->qts, addr, 0, sizeof(hdr) + len);
    qtest_memwrite(d->qts, addr, &hdr, sizeof(hdr));
    qtest_writeb(d->qts, status, NO_STATUS);
    head = qvirtqueue_add(d->qts, d->vq, addr, sizeof(hdr), false, true);
    if (len) {
        qvirtqueue_add(d->qts, d->vq, addr + sizeof(hdr), len,
                       type == VIRTIO_BLK_T_IN, true);
    }
    qvirtqueue_add(d->qts, d->vq, status, 1, true, false);
    qvirtqueue_kick(d->qts, &d->dev->vdev, d->vq, head);
    return status;
}

static uint64_t request_send(Disk *d, uint32_t type, uint32_t len)
{
    return request_send_at(d, type, 0, len);
}

/* The answer to the request with its status at @status */
static uint8_t request_wait(QTestState *qts, uint64_t status)
{
    gint64 start = g_get_monotonic_time();
    uint8_t ret;

    while ((ret = qtest_readb(qts, status)) == NO_STATUS) {
        g_assert_cmpint(g_get_monotonic_time() - start, <, TIMEOUT_US);
        g_usleep(1000);
    }
    return ret;
}

static uint8_t request(Disk *d, uint32_t type, uint32_t len)
{
    return request_wait(d->qts, request_send(d, type, len));
}

/*
 * Hold the next write as it reaches the disk, or let the held one go on. The
 * command goes to the device's own backend: one made for the command would
 * wait for the held write.
 */
static void hold_write(QTestState *qts, bool hold)
{
    g_autofree char *out = qtest_hmp(qts, "qemu-io -d blk/virtio-backend \"%s\"",
                                     hold ? "break pwritev w" : "resume w");

    g_assert_cmpstr(out, ==, "");
}

/* The flushes that the disk has done, by QEMU's count */
static int64_t flushes(QTestState *qts)
{
    QDict *reply = qtest_qmp(qts, "{'execute': 'query-blockstats'}");
    QListEntry *e;
    int64_t n = 0;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(reply, "return"), e) {
        QDict *drive = qobject_to(QDict, qlist_entry_obj(e));

        n += qdict_get_int(qdict_get_qdict(drive, "stats"),
                           "flush_operations");
    }
    qobject_unref(reply);
    return n;
}

static void test_barrier(void)
{
    Disk d = {};

    disk_start(&d, "");
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_OUT, 512), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(flushes(d.qts), ==, 0);
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_APPLE_BARRIER, 0), ==,
                    VIRTIO_BLK_S_OK);
    g_assert_cmpint(flushes(d.qts), ==, 1);
    disk_end(&d);
}

static void test_barrier_error(void)
{
    Disk d = {};

    /* The first flush fails, and the next goes through */
    disk_start(&d, ",inject-error.0.event=none,inject-error.0.iotype=flush,"
                   "inject-error.0.errno=5,inject-error.0.once=on");
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_OUT, 512), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_APPLE_BARRIER, 0), ==,
                    VIRTIO_BLK_S_IOERR);
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_APPLE_BARRIER, 0), ==,
                    VIRTIO_BLK_S_OK);
    disk_end(&d);
}

/* A barrier waits for the writes before it, and nothing waits for a barrier */
static void test_barrier_behind_write(void)
{
    Disk d = {};
    uint64_t write, barrier, barrier2;

    disk_start(&d, "");
    hold_write(d.qts, true);
    write = request_send(&d, VIRTIO_BLK_T_OUT, 512);
    barrier = request_send(&d, VIRTIO_BLK_T_APPLE_BARRIER, 0);
    barrier2 = request_send(&d, VIRTIO_BLK_T_APPLE_BARRIER, 0);
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_IN, 512), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_OUT, 512), ==, VIRTIO_BLK_S_OK);
    g_assert_cmphex(qtest_readb(d.qts, write), ==, NO_STATUS);
    g_assert_cmphex(qtest_readb(d.qts, barrier), ==, NO_STATUS);
    g_assert_cmphex(qtest_readb(d.qts, barrier2), ==, NO_STATUS);
    g_assert_cmpint(flushes(d.qts), ==, 0);

    hold_write(d.qts, false);
    g_assert_cmpint(request_wait(d.qts, barrier), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(qtest_readb(d.qts, write), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(request_wait(d.qts, barrier2), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(flushes(d.qts), ==, 2);
    disk_end(&d);
}

/*
 * The host's disk is full at a write: the VM stops with the write to try
 * again, and a barrier behind it.
 */
static void stop_at_write(Disk *d, uint64_t *write, uint64_t *barrier)
{
    disk_start(d, ",inject-error.0.event=none,inject-error.0.iotype=write,"
                  "inject-error.0.errno=28,inject-error.0.once=on");
    hold_write(d->qts, true);
    *write = request_send(d, VIRTIO_BLK_T_OUT, 512);
    *barrier = request_send(d, VIRTIO_BLK_T_APPLE_BARRIER, 0);
    hold_write(d->qts, false);
    qtest_qmp_eventwait(d->qts, "STOP");
    g_assert_cmphex(qtest_readb(d->qts, *write), ==, NO_STATUS);
    g_assert_cmphex(qtest_readb(d->qts, *barrier), ==, NO_STATUS);
    g_assert_cmpint(flushes(d->qts), ==, 0);
}

static void test_barrier_behind_stop(void)
{
    Disk d = {};
    uint64_t write, barrier;

    stop_at_write(&d, &write, &barrier);
    hold_write(d.qts, true);
    qtest_qmp_assert_success(d.qts, "{'execute': 'cont'}");
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_IN, 512), ==, VIRTIO_BLK_S_OK);
    g_assert_cmphex(qtest_readb(d.qts, barrier), ==, NO_STATUS);
    hold_write(d.qts, false);
    g_assert_cmpint(request_wait(d.qts, barrier), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(qtest_readb(d.qts, write), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(flushes(d.qts), ==, 1);
    disk_end(&d);
}

/* A reset gives up the write and the barrier, and the disk works on. */
static void test_barrier_reset(void)
{
    Disk d = {};
    uint64_t write, barrier;

    stop_at_write(&d, &write, &barrier);
    qvirtqueue_cleanup(d.dev->vdev.bus, d.vq, &d.alloc);
    driver_start(&d);
    qtest_qmp_assert_success(d.qts, "{'execute': 'cont'}");
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_OUT, 512), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(request(&d, VIRTIO_BLK_T_APPLE_BARRIER, 0), ==,
                    VIRTIO_BLK_S_OK);
    g_assert_cmpint(flushes(d.qts), ==, 1);
    g_assert_cmphex(qtest_readb(d.qts, write), ==, NO_STATUS);
    g_assert_cmphex(qtest_readb(d.qts, barrier), ==, NO_STATUS);
    disk_end(&d);
}

static void migration_wait(QTestState *qts)
{
    gint64 start = g_get_monotonic_time();

    for (;;) {
        QDict *reply = qtest_qmp_assert_success_ref(
            qts, "{'execute': 'query-migrate'}");
        const char *status = qdict_get_try_str(reply, "status");
        bool done = !g_strcmp0(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(reply);
        if (done) {
            return;
        }
        g_assert_cmpint(g_get_monotonic_time() - start, <, TIMEOUT_US);
        g_usleep(1000);
    }
}

/* A VM saved with a write to try again keeps the barrier behind the write. */
static void test_barrier_saved(void)
{
    g_autofree char *path = g_strdup_printf("%s/vmapple-blk-%d",
                                            g_get_tmp_dir(), getpid());
    g_autofree char *uri = g_strdup_printf("file:%s", path);
    Disk d = {};
    QTestState *to;
    uint64_t write, barrier;

    stop_at_write(&d, &write, &barrier);
    qtest_qmp_assert_success(d.qts, "{'execute': 'migrate', 'arguments': "
                             "{'uri': %s}}", uri);
    migration_wait(d.qts);

    to = qemu_start("", "-incoming defer");
    qtest_qmp_assert_success(to, "{'execute': 'migrate-incoming', "
                             "'arguments': {'uri': %s}}", uri);
    migration_wait(to);
    unlink(path);

    hold_write(to, true);
    qtest_qmp_assert_success(to, "{'execute': 'cont'}");
    g_usleep(100 * 1000);
    g_assert_cmphex(qtest_readb(to, write), ==, NO_STATUS);
    g_assert_cmphex(qtest_readb(to, barrier), ==, NO_STATUS);
    g_assert_cmpint(flushes(to), ==, 0);
    hold_write(to, false);
    g_assert_cmpint(request_wait(to, barrier), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(qtest_readb(to, write), ==, VIRTIO_BLK_S_OK);
    g_assert_cmpint(flushes(to), ==, 1);
    qtest_quit(to);
    disk_end(&d);
}

/*
 * Reading ahead. The disk is a file of @mib MiB; the guest reads it at each of
 * @reads, in KiB, up to a negative one. What the device says when the guest's
 * first second is over tells what was read ahead and what the guest read.
 */
typedef struct Start {
    unsigned ahead;     /* MiB */
    unsigned reads;
    unsigned listed;
    unsigned saved;     /* MiB */
    bool stays;         /* the list */
    bool said;
} Start;

static Start start_reading(const char *dir, unsigned mib, const char *cache,
                           const int *reads)
{
    g_autofree char *disk = g_strdup_printf("%s/disk", dir);
    g_autofree char *log = g_strdup_printf("%s/log", dir);
    g_autofree char *text = NULL;
    gint64 begin;
    const char *said = NULL;
    Start start = {};
    Disk d = {};
    int fd = open(disk, O_RDWR | O_CREAT, 0600);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, (off_t)mib << 20), ==, 0);
    close(fd);
    d.qts = qtest_initf("-M virt -cpu max -m 512 -drive file=%s,format=raw,"
                        "if=none,id=disk,%s -device vmapple-virtio-blk-pci,"
                        "id=blk,variant=root,drive=disk,addr=%d,"
                        "read-ahead=%s/list,x-read-ahead-seconds=1 2>%s",
                        disk, cache, SLOT, dir, log);
    disk_find(&d);
    for (; *reads >= 0; reads++) {
        uint64_t status = request_send_at(&d, VIRTIO_BLK_T_IN,
                                          *reads * 2ull, 4096);

        g_assert_cmpint(request_wait(d.qts, status), ==, VIRTIO_BLK_S_OK);
    }
    /* Without a page cache it says nothing */
    begin = g_get_monotonic_time();
    while (!said && g_get_monotonic_time() - begin < 3 * G_USEC_PER_SEC) {
        g_usleep(20 * 1000);
        g_free(text);
        g_assert_true(g_file_get_contents(log, &text, NULL, NULL));
        said = strstr(text, "read-ahead: ");
        said = said && strchr(said, '\n') ? said : NULL;
    }
    if (said) {
        int n = sscanf(said, "read-ahead: %u MiB in %*f s; of the guest's %u "
                       "reads in its first 1 s %u were in the list; the first "
                       "came after %*f s; the new one has %u MiB",
                       &start.ahead, &start.reads, &start.listed, &start.saved);

        start.said = true;
        start.stays = strstr(said, "the list stays as it is");
        g_assert_cmpint(n, ==, start.stays ? 3 : 4);
    }
    disk_end(&d);
    return start;
}

static char *read_ahead_dir(void)
{
    char *dir = g_dir_make_tmp("read-ahead-XXXXXX", NULL);

    g_assert_nonnull(dir);
    return dir;
}

static void read_ahead_dir_end(char *dir)
{
    const char *files[] = { "disk", "list", "log" };

    for (int i = 0; i < G_N_ELEMENTS(files); i++) {
        g_autofree char *path = g_strdup_printf("%s/%s", dir, files[i]);

        unlink(path);
    }
    /* Nothing else was left there */
    g_assert_cmpint(rmdir(dir), ==, 0);
    g_free(dir);
}

/* 32 pieces of 64 KiB, 1 MiB apart from the disk's end down, and one again */
static const int *far_reads(void)
{
    static int reads[34];

    for (int i = 0; i < 32; i++) {
        reads[i] = (63 - i) * 1024;
    }
    reads[32] = reads[0] + 4;
    reads[33] = -1;
    return reads;
}

/* What a start reads, the next has in memory before */
static void test_read_ahead(void)
{
    int near[33];
    char *dir = read_ahead_dir();
    Start s = start_reading(dir, 64, "cache=writeback", far_reads());

    for (int i = 0; i < 32; i++) {
        near[i] = i * 1024 + 512;
    }
    near[32] = -1;
    g_assert_true(s.said);
    g_assert_cmpint(s.ahead, ==, 0);
    g_assert_cmpint(s.reads, ==, 33);
    g_assert_cmpint(s.listed, ==, 0);
    g_assert_cmpint(s.saved, ==, 2);

    s = start_reading(dir, 64, "cache=writeback", far_reads());
    g_assert_cmpint(s.ahead, ==, 2);
    g_assert_cmpint(s.reads, ==, 33);
    g_assert_cmpint(s.listed, ==, 33);
    g_assert_cmpint(s.saved, ==, 2);

    /* A guest that reads little and something else is not the usual start */
    s = start_reading(dir, 64, "cache=writeback", (int[]) { 0, 60, -1 });
    g_assert_cmpint(s.listed, ==, 0);
    g_assert_true(s.stays);
    /* One that reads as much of something else is */
    s = start_reading(dir, 64, "cache=writeback", near);
    g_assert_cmpint(s.ahead, ==, 2);
    g_assert_cmpint(s.listed, ==, 0);
    g_assert_false(s.stays);
    s = start_reading(dir, 64, "cache=writeback", near);
    g_assert_cmpint(s.listed, ==, 32);
    read_ahead_dir_end(dir);
}

/* A list of another disk, or one that is damaged, is as none */
static void test_read_ahead_bad_list(void)
{
    char *dir = read_ahead_dir();
    g_autofree char *list = g_strdup_printf("%s/list", dir);
    g_autofree char *good = NULL;
    gsize size;
    Start s;

    start_reading(dir, 64, "cache=writeback", far_reads());
    g_assert_true(g_file_get_contents(list, &good, &size, NULL));

    s = start_reading(dir, 32, "cache=writeback", (int[]) { 0, -1 });
    g_assert_true(s.said);
    g_assert_cmpint(s.ahead + s.listed, ==, 0);

    for (int how = 0; how < 4; how++) {
        g_autofree char *bad = g_memdup2(good, size);
        gsize n = how == 0 ? size - 8 : how == 1 ? 10 : how == 2 ? 0 : size;

        if (how == 3) {
            bad[size - 3] ^= 4;
        }
        g_assert_true(g_file_set_contents(list, bad, n, NULL));
        s = start_reading(dir, 64, "cache=writeback", far_reads());
        g_assert_true(s.said);
        g_assert_cmpint(s.ahead + s.listed, ==, 0);
        g_assert_cmpint(s.saved, ==, 2);
    }
    read_ahead_dir_end(dir);
}

/* Without the host's page cache there is no use in it */
static void test_read_ahead_no_cache(void)
{
    char *dir = read_ahead_dir();
    g_autofree char *list = g_strdup_printf("%s/list", dir);
    Start s = start_reading(dir, 64, "cache=none", (int[]) { 0, -1 });

    g_assert_false(s.said);
    g_assert_false(g_file_test(list, G_FILE_TEST_EXISTS));
    read_ahead_dir_end(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (!qtest_has_machine("virt") ||
        !qtest_has_device("vmapple-virtio-blk-pci")) {
        g_test_skip("no virt machine or no vmapple-virtio-blk-pci");
        return 0;
    }
    qtest_add_func("/vmapple-virtio-blk/read-ahead", test_read_ahead);
    qtest_add_func("/vmapple-virtio-blk/read-ahead-bad-list",
                   test_read_ahead_bad_list);
    qtest_add_func("/vmapple-virtio-blk/read-ahead-no-cache",
                   test_read_ahead_no_cache);
    qtest_add_func("/vmapple-virtio-blk/barrier", test_barrier);
    qtest_add_func("/vmapple-virtio-blk/barrier-error", test_barrier_error);
    qtest_add_func("/vmapple-virtio-blk/barrier-behind-write",
                   test_barrier_behind_write);
    qtest_add_func("/vmapple-virtio-blk/barrier-behind-stop",
                   test_barrier_behind_stop);
    qtest_add_func("/vmapple-virtio-blk/barrier-reset", test_barrier_reset);
    qtest_add_func("/vmapple-virtio-blk/barrier-saved", test_barrier_saved);
    return g_test_run();
}
