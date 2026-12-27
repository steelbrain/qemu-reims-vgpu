/*
 * QTest: a disk's interrupt beside a synchronous write from a vCPU's thread
 *
 * A guest starts a read of its disk and erases a block of its flash memory at
 * once, as firmware does that stores variables. The vCPU's thread waits itself
 * until the flash's file is written, and polls the main loop's AioContext
 * meanwhile, while the main loop sleeps in poll(). It clears the context's
 * notifier there, which the main loop needs as well: for the timer that ends
 * the read. If the main loop does not get another wakeup, the read never ends,
 * and the disk's interrupt never comes.
 *
 * Two things must happen for that, each a matter of microseconds, and the test
 * brings both about with ptrace(), as a busy host does now and then:
 *
 * - The main loop's thread does not run before the notifier is cleared. It is
 *   held from before the read until the block is erased.
 * - The write to the flash's file ends while the vCPU's thread sleeps in
 *   ppoll(). Then the same turn of aio_poll() runs the bottom half that ends
 *   the wait, with a wakeup of its own, and clears the notifier after it. So
 *   the thread that writes the file is held at its pwrite64() until the vCPU's
 *   thread sleeps.
 *
 * The test must not talk to QEMU after that, as this would wake the main loop:
 * the guest looks for the interrupt itself and says on its serial port what
 * became of it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "standard-headers/linux/virtio_blk.h"
#include "standard-headers/linux/virtio_config.h"
#include "standard-headers/linux/virtio_ids.h"
#include "standard-headers/linux/virtio_mmio.h"
#include "standard-headers/linux/virtio_ring.h"

/* The machine "virt" */
#define VIRTIO_MMIO     0x0a000000
#define VIRTIO_SLOTS    32
#define VIRTIO_SLOT     0x200
#define FLASH           0x04000000
#define FLASH_SIZE      (64 * MiB)

/* What the test and its guest share */
#define PARAMETERS      0x41000000
#define QUEUE           (PARAMETERS + 0x1000)
#define QUEUE_SIZE      8
#define HEADER          (PARAMETERS + 0x3000)
#define STATUS          (PARAMETERS + 0x3100)
#define DATA            (PARAMETERS + 0x4000)

static const uint32_t guest[] = {
    0xd2a82000, /*       mov x0, #0x41000000      parameters */
    0xd2a12002, /*       mov x2, #0x9000000       UART0 */
    0x52802029, /*       mov w9, #0x101           UARTEN and TXE */
    0xb9003049, /*       str w9, [x2, #0x30]      CR */
    0xb9400001, /* wait: ldr w1, [x0]             the disk, once set up */
    0x34ffffe1, /*       cbz w1, wait */
    0xd5033fbf, /*       dmb sy */
    0x91400804, /*       add x4, x0, #0x2000      used->idx */
    0x91000884, /*       add x4, x4, #2 */
    0xd2a08003, /*       mov x3, #0x4000000       the flash */
    0xd53be005, /*       mrs x5, cntfrq_el0 */
    0xd53be048, /*       mrs x8, cntvct_el0 */
    0x8b450508, /*       add x8, x8, x5, lsr #1   half a second for the test */
    0xd5033fdf, /* calm: isb */
    0xd53be049, /*       mrs x9, cntvct_el0 */
    0xeb08013f, /*       cmp x9, x8 */
    0x54ffffa3, /*       b.lo calm */
    0x52800e09, /*       mov w9, #0x70            "read the status" */
    0xb9000069, /*       str w9, [x3] */
    0x52800026, /*       mov w6, #1 */
    0x79210406, /*       strh w6, [x0, #0x1082]   avail->idx */
    0xd5033fbf, /*       dmb sy */
    0xb900503f, /*       str wzr, [x1, #0x50]     QueueNotify */
    0x52800409, /*       mov w9, #0x20            "erase a block" */
    0xb9000069, /*       str w9, [x3]             which goes to its file */
    0x52800ae9, /*       mov w9, #'W' */
    0xb9000049, /*       str w9, [x2]             "written" */
    0xd53be048, /*       mrs x8, cntvct_el0 */
    0x8b050d08, /*       add x8, x8, x5, lsl #3   8 seconds from now */
    0x79400089, /* look: ldrh w9, [x4] */
    0x350000e9, /*       cbnz w9, came */
    0xd5033fdf, /*       isb */
    0xd53be049, /*       mrs x9, cntvct_el0 */
    0xeb08013f, /*       cmp x9, x8 */
    0x54ffff63, /*       b.lo look */
    0x52800989, /*       mov w9, #'L'             lost */
    0x14000004, /*       b say */
    0xb9406029, /* came: ldr w9, [x1, #0x60]      InterruptStatus */
    0x34ffffe9, /*       cbz w9, came */
    0x52800889, /*       mov w9, #'D'             done */
    0xb9000049, /* say:  str w9, [x2] */
    0x14000000, /* stop: b stop */
};

static uint32_t find_disk(QTestState *qts)
{
    for (int i = 0; i < VIRTIO_SLOTS; i++) {
        uint32_t base = VIRTIO_MMIO + i * VIRTIO_SLOT;

        if (qtest_readl(qts, base + VIRTIO_MMIO_DEVICE_ID) ==
            VIRTIO_ID_BLOCK) {
            return base;
        }
    }
    g_assert_not_reached();
}

static void set_descriptor(QTestState *qts, int i, uint64_t address,
                           uint32_t length, uint16_t flags)
{
    uint64_t at = QUEUE + i * sizeof(struct vring_desc);

    qtest_writeq(qts, at, address);
    qtest_writel(qts, at + 8, length);
    qtest_writew(qts, at + 12, flags);
    qtest_writew(qts, at + 14, i + 1);
}

/* One read of a sector, which each entry of the available ring names */
static void set_up_disk(QTestState *qts, uint32_t disk)
{
    qtest_writel(qts, HEADER, VIRTIO_BLK_T_IN);
    set_descriptor(qts, 0, HEADER, sizeof(struct virtio_blk_outhdr),
                   VRING_DESC_F_NEXT);
    set_descriptor(qts, 1, DATA, 512, VRING_DESC_F_NEXT | VRING_DESC_F_WRITE);
    set_descriptor(qts, 2, STATUS, 1, VRING_DESC_F_WRITE);

    g_assert_cmpint(qtest_readl(qts, disk + VIRTIO_MMIO_VERSION), ==, 1);
    qtest_writel(qts, disk + VIRTIO_MMIO_STATUS, 0);
    qtest_writel(qts, disk + VIRTIO_MMIO_STATUS,
                 VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    qtest_writel(qts, disk + VIRTIO_MMIO_DRIVER_FEATURES, 0);
    qtest_writel(qts, disk + VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
    qtest_writel(qts, disk + VIRTIO_MMIO_QUEUE_SEL, 0);
    qtest_writel(qts, disk + VIRTIO_MMIO_QUEUE_NUM, QUEUE_SIZE);
    qtest_writel(qts, disk + VIRTIO_MMIO_QUEUE_ALIGN, 4096);
    qtest_writel(qts, disk + VIRTIO_MMIO_QUEUE_PFN, QUEUE / 4096);
    qtest_writel(qts, disk + VIRTIO_MMIO_STATUS,
                 VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                 VIRTIO_CONFIG_S_DRIVER_OK);
}

/* The guest's next word, without waking QEMU: 0 if it says nothing */
static char await_word(int fd)
{
    gint64 end = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    char word;

    while (g_get_monotonic_time() < end) {
        ssize_t n = read(fd, &word, 1);

        g_assert_cmpint(n, >=, 0);
        if (n == 1) {
            return word;
        }
        g_usleep(1000);
    }
    return 0;
}

/* The thread of @pid with a name that starts with @name */
static pid_t find_thread(pid_t pid, const char *name)
{
    g_autofree char *tasks = g_strdup_printf("/proc/%d/task", pid);
    g_autoptr(GDir) dir = g_dir_open(tasks, 0, NULL);
    const char *tid;

    g_assert_nonnull(dir);
    while ((tid = g_dir_read_name(dir))) {
        g_autofree char *path = g_build_filename(tasks, tid, "comm", NULL);
        g_autofree char *comm = NULL;

        if (g_file_get_contents(path, &comm, NULL, NULL) &&
            g_str_has_prefix(comm, name)) {
            return atoi(tid);
        }
    }
    g_assert_not_reached();
}

/* Whether the thread @tid sleeps in ppoll() */
static bool sleeps_in_ppoll(pid_t pid, pid_t tid)
{
    g_autofree char *path = g_strdup_printf("/proc/%d/task/%d/syscall",
                                            pid, tid);
    g_autofree char *call = NULL;

    /* It says "running" for a thread that does not sleep */
    g_assert_true(g_file_get_contents(path, &call, NULL, NULL));
    return g_ascii_isdigit(call[0]) && atoi(call) == SYS_ppoll;
}

static void hold(pid_t tid)
{
    int status;

    g_assert_cmpint(ptrace(PTRACE_INTERRUPT, tid, NULL, NULL), ==, 0);
    g_assert_cmpint(waitpid(tid, &status, __WALL), ==, tid);
    g_assert_true(WIFSTOPPED(status));
}

/* Lets @tid run on up to its next pwrite64(), and holds it there */
static void hold_at_write(pid_t tid)
{
    struct __ptrace_syscall_info info;
    int status;

    do {
        g_assert_cmpint(ptrace(PTRACE_SYSCALL, tid, NULL, NULL), ==, 0);
        g_assert_cmpint(waitpid(tid, &status, __WALL), ==, tid);
        g_assert_true(WIFSTOPPED(status));
        g_assert_cmpint(ptrace(PTRACE_GET_SYSCALL_INFO, tid, sizeof(info),
                               &info), >, 0);
    } while (info.op != PTRACE_SYSCALL_INFO_ENTRY ||
             info.entry.nr != SYS_pwrite64);
}

static void let_go(pid_t tid)
{
    g_assert_cmpint(ptrace(PTRACE_DETACH, tid, NULL, NULL), ==, 0);
}

static void test_read_beside_flash_write(void)
{
    g_autofree char *kernel = NULL, *flash = NULL, *serial = NULL;
    uint32_t code[ARRAY_SIZE(guest)];
    QTestState *qts;
    uint32_t disk;
    pid_t pid, vcpu, worker;
    gint64 end;
    int fd;

    for (int i = 0; i < ARRAY_SIZE(guest); i++) {
        code[i] = cpu_to_le32(guest[i]);
    }
    fd = g_file_open_tmp("qtest-sync-write-kernel-XXXXXX", &kernel, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, code, sizeof(code)), ==, sizeof(code));
    close(fd);
    fd = g_file_open_tmp("qtest-sync-write-flash-XXXXXX", &flash, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, FLASH_SIZE), ==, 0);
    close(fd);
    fd = g_file_open_tmp("qtest-sync-write-serial-XXXXXX", &serial, NULL);
    g_assert_cmpint(fd, >=, 0);

    /*
     * The disk's read takes 2 s, far longer than the write of the flash. For
     * the files' requests there is never a second thread, and the first stays.
     */
    qts = qtest_initf("-name sync-write,debug-threads=on "
                      "-object main-loop,id=main-loop,thread-pool-min=1,"
                      "thread-pool-max=1 "
                      "-accel tcg -machine virt,pflash1=flash -cpu cortex-a57 "
                      "-nodefaults -display none "
                      "-kernel %s "
                      "-chardev file,id=serial0,path=%s "
                      "-serial chardev:serial0 "
                      "-blockdev file,node-name=flash,filename=%s "
                      "-blockdev null-co,node-name=disk,size=1048576,"
                      "latency-ns=2000000000 "
                      "-global virtio-mmio.ioeventfd=off "
                      "-device virtio-blk-device,drive=disk",
                      kernel, serial, flash);
    /*
     * It comes with the first request that needs it. A read does not where the
     * host has the file in memory, but a write does: the erasure of a block,
     * which is confirmed after.
     */
    qtest_writel(qts, FLASH, 0x20);
    qtest_writel(qts, FLASH, 0xd0);
    pid = qtest_pid(qts);
    vcpu = find_thread(pid, "CPU 0/");
    worker = find_thread(pid, "worker");
    if (ptrace(PTRACE_SEIZE, pid, NULL, NULL) < 0 ||
        ptrace(PTRACE_SEIZE, worker, NULL, PTRACE_O_TRACESYSGOOD) < 0) {
        g_test_skip("ptrace() is not allowed here");
        goto out;
    }

    disk = find_disk(qts);
    set_up_disk(qts, disk);
    qtest_writel(qts, PARAMETERS, disk);

    /* The guest still waits, and the main loop has nothing left to do. */
    g_usleep(100 * 1000);
    hold(pid);
    hold(worker);
    hold_at_write(worker);
    end = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (!sleeps_in_ppoll(pid, vcpu)) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
    let_go(worker);
    g_assert_cmpint(await_word(fd), ==, 'W');
    let_go(pid);

    g_assert_cmpint(await_word(fd), ==, 'D');
out:
    qtest_quit(qts);
    close(fd);
    unlink(kernel);
    unlink(flash);
    unlink(serial);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg") && qtest_has_machine("virt")) {
        qtest_add_func("/sync-write/disk-interrupt",
                       test_read_beside_flash_write);
    }

    return g_test_run();
}
