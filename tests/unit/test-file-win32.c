/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Tests of the space block/file-win32.c gives back to the host: its discard
 * and its writes of zeros that may unmap, on a file of the temporary
 * directory's volume. TMP names another volume to test, whose file system
 * may differ.
 */

#include "qemu/osdep.h"
#include <windows.h>
#include "block/block.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qobject/qdict.h"
#include "system/block-backend.h"

#define FILE_BYTES (8 * MiB)
#define DATA 0xa5

typedef struct TestFile {
    char *path;
    BlockBackend *blk;
    uint8_t *buf;
    bool sparse_volume;
} TestFile;

/* The space the file takes on its volume, its holes left out */
static uint64_t allocated(TestFile *f)
{
    DWORD high = 0, low;

    SetLastError(NO_ERROR);
    low = GetCompressedFileSizeA(f->path, &high);
    g_assert_true(low != INVALID_FILE_SIZE || GetLastError() == NO_ERROR);
    return ((uint64_t)high << 32) | low;
}

static bool is_sparse(TestFile *f)
{
    DWORD attributes = GetFileAttributesA(f->path);

    g_assert_cmpuint(attributes, !=, INVALID_FILE_ATTRIBUTES);
    return attributes & FILE_ATTRIBUTE_SPARSE_FILE;
}

/*
 * A file of FILE_BYTES of data that is not sparse, as a copy of an image is,
 * opened as reims-ctl's QEMU opens an image's (@aio: threads or native)
 */
static void open_file(TestFile *f, const char *aio)
{
    QDict *options = qdict_new();
    char root[MAX_PATH];
    DWORD fs_flags = 0;
    int fd;

    fd = g_file_open_tmp("qemu-test-file-win32.XXXXXX", &f->path, NULL);
    g_assert_cmpint(fd, >=, 0);
    f->buf = g_malloc(FILE_BYTES);
    memset(f->buf, DATA, FILE_BYTES);
    g_assert_cmpint(write(fd, f->buf, FILE_BYTES), ==, FILE_BYTES);
    close(fd);
    g_assert_false(is_sparse(f));

    g_assert_true(GetVolumePathNameA(f->path, root, sizeof(root)));
    g_assert_true(GetVolumeInformationA(root, NULL, 0, NULL, NULL, &fs_flags,
                                        NULL, 0));
    f->sparse_volume = fs_flags & FILE_SUPPORTS_SPARSE_FILES;

    qdict_put_str(options, "driver", "file");
    qdict_put_str(options, "aio", aio);
    f->blk = blk_new_open(f->path, NULL, options,
                          BDRV_O_RDWR | BDRV_O_RESIZE | BDRV_O_UNMAP,
                          &error_abort);
    blk_set_allow_write_beyond_eof(f->blk, true);
}

static void close_file(TestFile *f)
{
    blk_unref(f->blk);
    g_assert_cmpint(unlink(f->path), ==, 0);
    g_free(f->path);
    g_free(f->buf);
}

/* [from, end) reads as zeros, and the rest of the first FILE_BYTES as data */
static void check_zeros(TestFile *f, uint64_t from, uint64_t end)
{
    g_assert_cmpint(blk_pread(f->blk, 0, FILE_BYTES, f->buf, 0), >=, 0);
    for (uint64_t i = 0; i < FILE_BYTES; i++) {
        uint8_t want = i >= from && i < end ? 0 : DATA;

        if (f->buf[i] != want) {
            g_error("byte %" PRIu64 " reads 0x%02x, not 0x%02x", i, f->buf[i],
                    want);
        }
    }
}

/* A discard frees its range, and the file keeps its length and its data */
static void test_discard(const void *aio)
{
    TestFile f;
    uint64_t before;

    open_file(&f, aio);
    before = allocated(&f);
    g_assert_cmpint(blk_pdiscard(f.blk, 2 * MiB, 4 * MiB, 0), ==, 0);
    g_assert_cmpint(blk_getlength(f.blk), ==, FILE_BYTES);
    if (f.sparse_volume) {
        g_assert_true(is_sparse(&f));
        check_zeros(&f, 2 * MiB, 6 * MiB);
        g_assert_cmpuint(allocated(&f), <=, before - 4 * MiB);
    } else {
        check_zeros(&f, 0, 0);
    }

    /* The guest writes the range again. */
    memset(f.buf, DATA, MiB);
    g_assert_cmpint(blk_pwrite(f.blk, 2 * MiB, MiB, f.buf, 0), >=, 0);
    if (f.sparse_volume) {
        check_zeros(&f, 3 * MiB, 6 * MiB);
    }
    close_file(&f);
}

/* A discard within one unit of the file system keeps the bytes beside it */
static void test_discard_unaligned(const void *aio)
{
    TestFile f;

    open_file(&f, aio);
    g_assert_cmpint(blk_pdiscard(f.blk, MiB + 1000, 200001, 0), ==, 0);
    if (f.sparse_volume) {
        check_zeros(&f, MiB + 1000, MiB + 201001);
    }
    close_file(&f);
}

/* Zeros that may unmap free the range; the others are written */
static void test_write_zeroes(const void *aio)
{
    TestFile f;
    uint64_t before;

    open_file(&f, aio);
    before = allocated(&f);
    g_assert_cmpint(blk_pwrite_zeroes(f.blk, 2 * MiB, 4 * MiB, 0), >=, 0);
    check_zeros(&f, 2 * MiB, 6 * MiB);
    g_assert_cmpuint(allocated(&f), >=, before);
    g_assert_cmpint(blk_pwrite_zeroes(f.blk, MiB, 6 * MiB,
                                      BDRV_REQ_MAY_UNMAP), >=, 0);
    check_zeros(&f, MiB, 7 * MiB);
    if (f.sparse_volume) {
        g_assert_cmpuint(allocated(&f), <=, before - 6 * MiB);
    }
    close_file(&f);
}

/* Zeros past the file's end extend it, whether or not they may unmap */
static void test_write_zeroes_past_end(const void *aio)
{
    TestFile f;

    open_file(&f, aio);
    g_assert_cmpint(blk_pwrite_zeroes(f.blk, FILE_BYTES - 64 * KiB, MiB,
                                      BDRV_REQ_MAY_UNMAP), >=, 0);
    g_assert_cmpint(blk_getlength(f.blk), ==, FILE_BYTES - 64 * KiB + MiB);
    check_zeros(&f, FILE_BYTES - 64 * KiB, FILE_BYTES);
    close_file(&f);
}

int main(int argc, char **argv)
{
    static const char *const aios[] = { "threads", "native" };

    qemu_init_main_loop(&error_abort);
    bdrv_init();
    g_test_init(&argc, &argv, NULL);
    for (int i = 0; i < ARRAY_SIZE(aios); i++) {
        g_autofree char *discard =
            g_strdup_printf("/file-win32/%s/discard", aios[i]);
        g_autofree char *unaligned =
            g_strdup_printf("/file-win32/%s/discard-unaligned", aios[i]);
        g_autofree char *zeroes =
            g_strdup_printf("/file-win32/%s/write-zeroes", aios[i]);
        g_autofree char *past_end =
            g_strdup_printf("/file-win32/%s/write-zeroes-past-end", aios[i]);

        g_test_add_data_func(discard, aios[i], test_discard);
        g_test_add_data_func(unaligned, aios[i], test_discard_unaligned);
        g_test_add_data_func(zeroes, aios[i], test_write_zeroes);
        g_test_add_data_func(past_end, aios[i], test_write_zeroes_past_end);
    }
    return g_test_run();
}
