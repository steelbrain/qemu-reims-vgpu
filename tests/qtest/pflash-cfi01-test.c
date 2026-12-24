/*
 * QTest testcase for the CFI01 parallel flash: a host disk with no space, and
 * when the bytes a guest programs reach the drive
 *
 * The pc machine's firmware flash (pflash_cfi01, -drive if=pflash) over a
 * file of the flash's size, for the first of them on a blkdebug drive whose
 * first write fails with the errno a test names. -drive's default
 * werror=enospc applies.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "libqtest.h"
#include "qobject/qdict.h"

#define FLASH_SIZE (128 * 1024)
#define FLASH_BASE (0x100000000ULL - FLASH_SIZE)
/* A byte of the flash, in its first sector */
#define BYTE_OFF 0x1000

typedef struct Flash {
    QTestState *qts;
    char *path;
} Flash;

/* The VM with its flash; the drive's first write fails with err, if not 0. */
static Flash flash_start(int err)
{
    Flash f;
    g_autofree char *drive = NULL;
    g_autofree uint8_t *ones = g_malloc(FLASH_SIZE);
    int fd = g_file_open_tmp("pflash-cfi01-test-XXXXXX", &f.path, NULL);

    g_assert(fd >= 0);
    memset(ones, 0xff, FLASH_SIZE);
    g_assert_cmpint(write(fd, ones, FLASH_SIZE), ==, FLASH_SIZE);
    close(fd);

    if (err) {
        drive = g_strdup_printf("file.driver=blkdebug,"
                                "file.image.driver=file,"
                                "file.image.filename=%s,"
                                "file.inject-error.0.event=write_aio,"
                                "file.inject-error.0.errno=%d,"
                                "file.inject-error.0.once=on", f.path, err);
    } else {
        drive = g_strdup_printf("file=%s", f.path);
    }
    f.qts = qtest_initf("-machine pc -drive if=pflash,format=raw,%s", drive);
    return f;
}

static void flash_end(Flash *f)
{
    qtest_quit(f->qts);
    g_unlink(f->path);
    g_free(f->path);
}

static char *vm_status(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-status' }");
    char *status = g_strdup(qdict_get_str(qdict_get_qdict(rsp, "return"),
                                          "status"));

    qobject_unref(rsp);
    return status;
}

/* The status the VM reaches within 5 s other than running, or running. */
static char *vm_status_settled(QTestState *qts)
{
    for (int i = 0; i < 500; i++) {
        char *status = vm_status(qts);

        if (strcmp(status, "running")) {
            return status;
        }
        g_free(status);
        g_usleep(10 * 1000);
    }
    return vm_status(qts);
}

/* The byte at off in the flash's file */
static uint8_t file_byte_at(Flash *f, uint32_t off)
{
    uint8_t b = 0;
    int fd = open(f->path, O_RDONLY);

    g_assert(fd >= 0);
    g_assert_cmpint(pread(fd, &b, 1, off), ==, 1);
    close(fd);
    return b;
}

/* The byte at BYTE_OFF in the flash's file */
static uint8_t file_byte(Flash *f)
{
    return file_byte_at(f, BYTE_OFF);
}

/* Programs one byte through the flash's single byte program command. */
static void flash_program(Flash *f, uint8_t value)
{
    qtest_writeb(f->qts, FLASH_BASE + BYTE_OFF, 0x40);
    qtest_writeb(f->qts, FLASH_BASE + BYTE_OFF, value);
    qtest_writeb(f->qts, FLASH_BASE + BYTE_OFF, 0xff);
}

/*
 * A program whose write to the drive fails with ENOSPC, as a full host disk
 * fails it, pauses the VM (io-error) as the disks' devices do; the guest
 * reads the byte it wrote meanwhile, and cont writes the byte to the drive.
 */
static void test_enospc_pauses(void)
{
    Flash f = flash_start(ENOSPC);
    g_autofree char *status = NULL;
    g_autofree char *after = NULL;
    QDict *rsp;

    flash_program(&f, 0x5a);
    status = vm_status_settled(f.qts);
    g_assert_cmpstr(status, ==, "io-error");
    g_assert_cmphex(qtest_readb(f.qts, FLASH_BASE + BYTE_OFF), ==, 0x5a);
    g_assert_cmphex(file_byte(&f), ==, 0xff);

    rsp = qtest_qmp(f.qts, "{ 'execute': 'cont' }");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);

    after = vm_status_settled(f.qts);
    g_assert_cmpstr(after, ==, "running");
    g_assert_cmphex(file_byte(&f), ==, 0x5a);
    flash_end(&f);
}

/* A program whose write fails otherwise (EIO) leaves the VM running. */
static void test_eio_runs(void)
{
    Flash f = flash_start(EIO);
    g_autofree char *status = NULL;

    flash_program(&f, 0x5a);
    status = vm_status_settled(f.qts);
    g_assert_cmpstr(status, ==, "running");
    g_assert_cmphex(qtest_readb(f.qts, FLASH_BASE + BYTE_OFF), ==, 0x5a);
    g_assert_cmphex(file_byte(&f), ==, 0xff);
    flash_end(&f);
}

static void flash_command(Flash *f, uint32_t off, uint8_t command)
{
    qtest_writeb(f->qts, FLASH_BASE + off, command);
}

/*
 * Programs n bytes from off as edk2's firmware does, value, value + 1 and so
 * on, but for the command back to reading that ends a run.
 */
static void flash_program_run(Flash *f, uint32_t off, uint8_t value, int n)
{
    for (int i = 0; i < n; i++) {
        flash_command(f, off + i, 0x10);
        flash_command(f, off + i, value + i);
    }
}

/* Whether the file holds that run, or its 0xff of before: nothing between. */
static bool file_has_run(Flash *f, uint32_t off, uint8_t value, int n)
{
    bool has = file_byte_at(f, off) == value;

    for (int i = 0; i < n; i++) {
        g_assert_cmphex(file_byte_at(f, off + i), ==, has ? value + i : 0xff);
    }
    return has;
}

/*
 * A run of programs, over a sector's end here, reaches the drive in one piece
 * with the command back to reading, which is what tells firmware it is done.
 */
static void test_run_reaches_drive_at_its_end(void)
{
    Flash f = flash_start(0);
    uint32_t off = BYTE_OFF + 0x1f0;

    flash_program_run(&f, off, 0x20, 32);
    g_assert_false(file_has_run(&f, off, 0x20, 32));
    flash_command(&f, off + 31, 0xff);
    g_assert_true(file_has_run(&f, off, 0x20, 32));
    g_assert_cmphex(file_byte_at(&f, off - 1), ==, 0xff);
    g_assert_cmphex(file_byte_at(&f, off + 32), ==, 0xff);
    g_assert_cmphex(qtest_readb(f.qts, FLASH_BASE + off + 7), ==, 0x27);
    flash_end(&f);
}

/* The guest reads neither "ready" nor a byte before the drive has the run. */
static void test_read_finds_run_on_drive(void)
{
    Flash f = flash_start(0);

    flash_program_run(&f, BYTE_OFF, 0x20, 4);
    g_assert_false(file_has_run(&f, BYTE_OFF, 0x20, 4));
    /* The status, which a read gives while the flash programs */
    g_assert_cmphex(qtest_readb(f.qts, FLASH_BASE + BYTE_OFF) & 0x80, ==, 0x80);
    g_assert_true(file_has_run(&f, BYTE_OFF, 0x20, 4));

    flash_program_run(&f, BYTE_OFF + 4, 0x40, 4);
    flash_command(&f, BYTE_OFF, 0x70);
    g_assert_true(file_has_run(&f, BYTE_OFF + 4, 0x40, 4));
    flash_end(&f);
}

/*
 * The drive gets changes in the guest's order: a run before a program
 * elsewhere, one right before it and one over it among them, and before an
 * erase. Firmware marks what it wrote as whole by a byte programmed after it.
 */
static void test_drive_keeps_order(void)
{
    Flash f = flash_start(0);
    uint32_t mark = BYTE_OFF + 0x2000;

    flash_program_run(&f, BYTE_OFF, 0x20, 8);
    flash_program_run(&f, mark, 0x7e, 1);
    g_assert_true(file_has_run(&f, BYTE_OFF, 0x20, 8));
    g_assert_false(file_has_run(&f, mark, 0x7e, 1));

    flash_program_run(&f, mark - 1, 0x55, 1);
    g_assert_true(file_has_run(&f, mark, 0x7e, 1));
    g_assert_false(file_has_run(&f, mark - 1, 0x55, 1));

    flash_program_run(&f, mark - 1, 0x51, 1);
    g_assert_cmphex(file_byte_at(&f, mark - 1), ==, 0x55);

    flash_command(&f, BYTE_OFF, 0x20);
    g_assert_cmphex(file_byte_at(&f, mark - 1), ==, 0x51);
    flash_command(&f, BYTE_OFF, 0xd0);
    g_assert_false(file_has_run(&f, BYTE_OFF, 0x20, 8));
    g_assert_cmphex(file_byte_at(&f, mark), ==, 0x7e);
    flash_end(&f);
}

/* A stop of the VM and a reset in the middle of a run write what it has. */
static void test_stop_and_reset_write_run(void)
{
    Flash f = flash_start(0);

    flash_program_run(&f, BYTE_OFF, 0x20, 4);
    qtest_qmp_assert_success(f.qts, "{ 'execute': 'stop' }");
    g_assert_true(file_has_run(&f, BYTE_OFF, 0x20, 4));
    qtest_qmp_assert_success(f.qts, "{ 'execute': 'cont' }");

    /* The run goes on where it was. */
    flash_program_run(&f, BYTE_OFF + 4, 0x24, 4);
    g_assert_false(file_has_run(&f, BYTE_OFF + 4, 0x24, 4));
    qtest_system_reset(f.qts);
    g_assert_true(file_has_run(&f, BYTE_OFF, 0x20, 8));
    g_assert_cmphex(qtest_readb(f.qts, FLASH_BASE + BYTE_OFF + 5), ==, 0x25);
    flash_end(&f);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("pflash-cfi01/enospc-pauses", test_enospc_pauses);
    qtest_add_func("pflash-cfi01/eio-runs", test_eio_runs);

    qtest_add_func("pflash-cfi01/run-reaches-drive-at-its-end",
                   test_run_reaches_drive_at_its_end);
    qtest_add_func("pflash-cfi01/read-finds-run-on-drive",
                   test_read_finds_run_on_drive);
    qtest_add_func("pflash-cfi01/drive-keeps-order", test_drive_keeps_order);
    qtest_add_func("pflash-cfi01/stop-and-reset-write-run",
                   test_stop_and_reset_write_run);

    return g_test_run();
}
