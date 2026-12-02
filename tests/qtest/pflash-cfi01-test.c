/*
 * QTest testcase for the CFI01 parallel flash on a host disk with no space
 *
 * The pc machine's firmware flash (pflash_cfi01, -drive if=pflash) on a
 * blkdebug drive whose first write fails with the errno a test names, over a
 * file of the flash's size. -drive's default werror=enospc applies.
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

static Flash flash_start(int err)
{
    Flash f;
    g_autofree uint8_t *ones = g_malloc(FLASH_SIZE);
    int fd = g_file_open_tmp("pflash-cfi01-test-XXXXXX", &f.path, NULL);

    g_assert(fd >= 0);
    memset(ones, 0xff, FLASH_SIZE);
    g_assert_cmpint(write(fd, ones, FLASH_SIZE), ==, FLASH_SIZE);
    close(fd);

    f.qts = qtest_initf("-machine pc "
                        "-drive if=pflash,format=raw,file.driver=blkdebug,"
                        "file.image.driver=file,file.image.filename=%s,"
                        "file.inject-error.0.event=write_aio,"
                        "file.inject-error.0.errno=%d,"
                        "file.inject-error.0.once=on",
                        f.path, err);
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

/* The byte at BYTE_OFF in the flash's file */
static uint8_t file_byte(Flash *f)
{
    uint8_t b = 0;
    int fd = open(f->path, O_RDONLY);

    g_assert(fd >= 0);
    g_assert_cmpint(pread(fd, &b, 1, BYTE_OFF), ==, 1);
    close(fd);
    return b;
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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("pflash-cfi01/enospc-pauses", test_enospc_pauses);
    qtest_add_func("pflash-cfi01/eio-runs", test_eio_runs);

    return g_test_run();
}
