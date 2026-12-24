/*
 * BlockBackend tests
 *
 * Copyright (c) 2017 Kevin Wolf <kwolf@redhat.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "block/block.h"
#include "block/block_int.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"

static void test_drain_aio_error_flush_cb(void *opaque, int ret)
{
    bool *completed = opaque;

    g_assert(ret == -ENOMEDIUM);
    *completed = true;
}

static void test_drain_aio_error(void)
{
    BlockBackend *blk = blk_new(qemu_get_aio_context(),
                                BLK_PERM_ALL, BLK_PERM_ALL);
    BlockAIOCB *acb;
    bool completed = false;

    acb = blk_aio_flush(blk, test_drain_aio_error_flush_cb, &completed);
    g_assert(acb != NULL);
    g_assert(completed == false);

    blk_drain(blk);
    g_assert(completed == true);

    blk_unref(blk);
}

static void test_drain_all_aio_error(void)
{
    BlockBackend *blk = blk_new(qemu_get_aio_context(),
                                BLK_PERM_ALL, BLK_PERM_ALL);
    BlockAIOCB *acb;
    bool completed = false;

    acb = blk_aio_flush(blk, test_drain_aio_error_flush_cb, &completed);
    g_assert(acb != NULL);
    g_assert(completed == false);

    blk_drain_all();
    g_assert(completed == true);

    blk_unref(blk);
}

typedef struct BDRVBufState {
    int bufs;
    void *host;
    size_t size;
} BDRVBufState;

static bool buf_register_buf(BlockDriverState *bs, void *host, size_t size,
                             Error **errp)
{
    BDRVBufState *s = bs->opaque;

    s->bufs++;
    s->host = host;
    s->size = size;
    return true;
}

static void buf_unregister_buf(BlockDriverState *bs, void *host, size_t size)
{
    BDRVBufState *s = bs->opaque;

    g_assert(host == s->host);
    g_assert_cmpuint(size, ==, s->size);
    s->bufs--;
}

static BlockDriver bdrv_buf = {
    .format_name = "buf",
    .instance_size = sizeof(BDRVBufState),
    .bdrv_register_buf = buf_register_buf,
    .bdrv_unregister_buf = buf_unregister_buf,
};

typedef struct RegisterBufCo {
    BlockBackend *blk;
    BDRVBufState *s;
    bool done;
} RegisterBufCo;

static void coroutine_fn register_buf_co(void *opaque)
{
    RegisterBufCo *r = opaque;
    static char buf[2][4096];

    for (int i = 0; i < 2; i++) {
        g_assert(blk_register_buf(r->blk, buf[i], sizeof(buf[i]),
                                  &error_abort));
        g_assert_cmpint(r->s->bufs, ==, 1);
        g_assert(r->s->host == buf[i]);
        blk_unregister_buf(r->blk, buf[i], sizeof(buf[i]));
        g_assert_cmpint(r->s->bufs, ==, 0);
    }
    r->done = true;
}

/*
 * RAM added as a device's state is loaded is registered from the incoming
 * migration's coroutine, and the driver has it by the time the call returns.
 */
static void test_register_buf_in_coroutine(void)
{
    BlockBackend *blk = blk_new(qemu_get_aio_context(),
                                BLK_PERM_ALL, BLK_PERM_ALL);
    BlockDriverState *bs = bdrv_new_open_driver(&bdrv_buf, "buf", BDRV_O_RDWR,
                                                &error_abort);
    RegisterBufCo r = { .blk = blk, .s = bs->opaque };

    blk_insert_bs(blk, bs, &error_abort);
    qemu_coroutine_enter(qemu_coroutine_create(register_buf_co, &r));
    g_assert(r.done);

    bdrv_unref(bs);
    blk_unref(blk);
}

int main(int argc, char **argv)
{
    bdrv_init();
    qemu_init_main_loop(&error_abort);

    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/block-backend/drain_aio_error", test_drain_aio_error);
    g_test_add_func("/block-backend/drain_all_aio_error",
                    test_drain_all_aio_error);
    g_test_add_func("/block-backend/register_buf_in_coroutine",
                    test_register_buf_in_coroutine);

    return g_test_run();
}
