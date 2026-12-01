/*
 * Block driver for RAW files (win32)
 *
 * Copyright (c) 2006 Fabrice Bellard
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
#include "block/block-io.h"
#include "block/block_int.h"
#include "qemu/aio.h"
#include "block/raw-aio.h"
#include "qemu/aiocb.h"
#include "qemu/error-report.h"
#include "qemu/iov.h"
#include "qemu/memalign.h"
#include "qemu/thread.h"
#include <windows.h>

enum {
    WIN32_AIO_KEY_IO = 1,
    WIN32_AIO_KEY_STOP,
};

struct QEMUWin32AIOState {
    HANDLE hIOCP;
    QemuThread waiter_thread;
    AioContext *aio_ctx;
    bool skip_iocp_on_success;
};

typedef struct QEMUWin32AIOCB {
    BlockAIOCB common;
    AioContext *req_ctx;
    DWORD nbytes;
    OVERLAPPED ov;
    QEMUIOVector *qiov;
    void *bounce_buf;
    bool is_read;
    int ret;
    DWORD win32_err;
    DWORD transferred;
} QEMUWin32AIOCB;

static int win32_error_to_errno(DWORD err)
{
    switch (err) {
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return -ENOSPC;
    case ERROR_ACCESS_DENIED:
        return -EACCES;
    case ERROR_INVALID_PARAMETER:
        return -EINVAL;
    case ERROR_OPERATION_ABORTED:
        return -ECANCELED;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return -ENOMEM;
    default:
        return -EIO;
    }
}

static void win32_aio_completion_cb_bh(void *opaque)
{
    QEMUWin32AIOCB *waiocb = opaque;
    int ret = waiocb->ret;

    if (ret == 0 && waiocb->win32_err != ERROR_SUCCESS &&
        !(waiocb->is_read && waiocb->win32_err == ERROR_HANDLE_EOF)) {
        ret = win32_error_to_errno(waiocb->win32_err);
    }
    if (ret == 0) {
        DWORD count = waiocb->transferred;
        QEMUIOVector *qiov = waiocb->qiov;

        if (count > waiocb->nbytes ||
            (!waiocb->is_read && count < waiocb->nbytes)) {
            ret = -EIO;
        } else if (waiocb->is_read) {
            if (waiocb->bounce_buf && count) {
                iov_from_buf(qiov->iov, qiov->niov, 0, waiocb->bounce_buf,
                             count);
            }
            if (count < waiocb->nbytes) {
                qemu_iovec_memset(qiov, count, 0, waiocb->nbytes - count);
            }
        }
    }

    if (waiocb->bounce_buf) {
        qemu_vfree(waiocb->bounce_buf);
    }
    waiocb->common.cb(waiocb->common.opaque, ret);
    aio_context_unref(waiocb->req_ctx);
    qemu_aio_unref(waiocb);
}

static void *win32_aio_waiter(void *opaque)
{
    QEMUWin32AIOState *s = opaque;

    for (;;) {
        DWORD count = 0;
        ULONG_PTR key;
        OVERLAPPED *ov;
        QEMUWin32AIOCB *waiocb;
        BOOL ok = GetQueuedCompletionStatus(s->hIOCP, &count, &key, &ov,
                                            INFINITE);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();

        if (!ov) {
            if (!ok) {
                error_report("GetQueuedCompletionStatus failed: %lu", err);
                abort();
            }
            assert(key == WIN32_AIO_KEY_STOP);
            break;
        }

        assert(key == WIN32_AIO_KEY_IO);
        waiocb = container_of(ov, QEMUWin32AIOCB, ov);
        waiocb->win32_err = err;
        waiocb->transferred = err == ERROR_HANDLE_EOF ? 0 : count;
        aio_bh_schedule_oneshot(waiocb->req_ctx, win32_aio_completion_cb_bh,
                                waiocb);
    }
    return NULL;
}

static const AIOCBInfo win32_aiocb_info = {
    .aiocb_size         = sizeof(QEMUWin32AIOCB),
};

BlockAIOCB *win32_aio_submit(BlockDriverState *bs,
        QEMUWin32AIOState *aio, HANDLE hfile,
        uint64_t offset, uint64_t bytes, QEMUIOVector *qiov,
        BlockCompletionFunc *cb, void *opaque, int type)
{
    QEMUWin32AIOCB *waiocb;
    BlockAIOCB *acb;
    void *buf;
    BOOL ok;
    DWORD err;
    bool direct = bs->open_flags & BDRV_O_NOCACHE;

    assert(aio->aio_ctx);
    waiocb = qemu_aio_get(&win32_aiocb_info, bs, cb, opaque);
    acb = &waiocb->common;
    waiocb->req_ctx = qemu_get_current_aio_context();
    waiocb->nbytes = 0;
    waiocb->qiov = qiov;
    waiocb->bounce_buf = NULL;
    waiocb->is_read = (type & QEMU_AIO_TYPE_MASK) == QEMU_AIO_READ;
    waiocb->ret = 0;
    waiocb->win32_err = ERROR_SUCCESS;
    waiocb->transferred = 0;
    waiocb->ov = (OVERLAPPED) {
        .Offset = (DWORD)offset,
        .OffsetHigh = (DWORD)(offset >> 32),
        .hEvent = NULL,
    };

    aio_context_ref(waiocb->req_ctx);

    if (bytes != qiov->size || bytes > BDRV_REQUEST_MAX_BYTES ||
        bytes > UINT32_MAX) {
        waiocb->ret = -EINVAL;
        goto complete;
    }
    waiocb->nbytes = (DWORD)bytes;
    if (bytes == 0) {
        goto complete;
    }
    if (direct && (!QEMU_IS_ALIGNED(offset, bs->bl.request_alignment) ||
                   !QEMU_IS_ALIGNED(bytes, bs->bl.request_alignment))) {
        waiocb->ret = -EINVAL;
        goto complete;
    }

    if (qiov->niov > 1 ||
        (direct && !QEMU_PTR_IS_ALIGNED(qiov->iov[0].iov_base,
                                       bdrv_min_mem_align(bs)))) {
        waiocb->bounce_buf = qemu_try_blockalign(bs, bytes);
        if (!waiocb->bounce_buf) {
            waiocb->ret = -ENOMEM;
            goto complete;
        }
        if (!waiocb->is_read) {
            iov_to_buf(qiov->iov, qiov->niov, 0, waiocb->bounce_buf, bytes);
        }
    }
    buf = waiocb->bounce_buf ? waiocb->bounce_buf : qiov->iov[0].iov_base;

    if (waiocb->is_read) {
        DWORD transferred = 0;

        ok = ReadFile(hfile, buf, waiocb->nbytes,
                      aio->skip_iocp_on_success ? &transferred : NULL,
                      &waiocb->ov);
        if (ok) {
            if (aio->skip_iocp_on_success) {
                waiocb->transferred = transferred;
                goto complete;
            }
            /* Synchronous success still queues a completion packet. */
            return acb;
        }
    } else {
        DWORD transferred = 0;

        ok = WriteFile(hfile, buf, waiocb->nbytes,
                       aio->skip_iocp_on_success ? &transferred : NULL,
                       &waiocb->ov);
        if (ok) {
            if (aio->skip_iocp_on_success) {
                waiocb->transferred = transferred;
                goto complete;
            }
            /* Synchronous success still queues a completion packet. */
            return acb;
        }
    }
    err = GetLastError();
    if (err == ERROR_IO_PENDING) {
        return acb;
    }
    waiocb->win32_err = err;
    if (!waiocb->is_read || err != ERROR_HANDLE_EOF) {
        waiocb->ret = win32_error_to_errno(err);
    }

complete:
    aio_bh_schedule_oneshot(waiocb->req_ctx, win32_aio_completion_cb_bh,
                            waiocb);
    return acb;
}

int win32_aio_attach(QEMUWin32AIOState *aio, HANDLE hfile)
{
    UCHAR modes = FILE_SKIP_COMPLETION_PORT_ON_SUCCESS |
                  FILE_SKIP_SET_EVENT_ON_HANDLE;

    if (!CreateIoCompletionPort(hfile, aio->hIOCP, WIN32_AIO_KEY_IO, 0)) {
        return win32_error_to_errno(GetLastError());
    }
    if (!aio->aio_ctx) {
        aio->skip_iocp_on_success =
            SetFileCompletionNotificationModes(hfile, modes) != 0;
    } else if (aio->skip_iocp_on_success) {
        if (!SetFileCompletionNotificationModes(hfile, modes)) {
            return win32_error_to_errno(GetLastError());
        }
    } else {
        SetFileCompletionNotificationModes(hfile,
                                           FILE_SKIP_SET_EVENT_ON_HANDLE);
    }
    return 0;
}

void win32_aio_detach_aio_context(QEMUWin32AIOState *aio,
                                  AioContext *old_context)
{
    assert(aio->aio_ctx == old_context);
    /* Block layer drain has waited for all request callbacks. */
    if (!PostQueuedCompletionStatus(aio->hIOCP, 0, WIN32_AIO_KEY_STOP, NULL)) {
        error_report("PostQueuedCompletionStatus failed: %lu", GetLastError());
        abort();
    }
    qemu_thread_join(&aio->waiter_thread);
    aio->aio_ctx = NULL;
}

void win32_aio_attach_aio_context(QEMUWin32AIOState *aio,
                                  AioContext *new_context)
{
    assert(!aio->aio_ctx);
    aio->aio_ctx = new_context;
    qemu_thread_create(&aio->waiter_thread, "win32-aio", win32_aio_waiter, aio,
                       QEMU_THREAD_JOINABLE);
}

QEMUWin32AIOState *win32_aio_init(void)
{
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    QEMUWin32AIOState *s;

    if (!port) {
        return NULL;
    }
    s = g_new0(QEMUWin32AIOState, 1);
    s->hIOCP = port;
    return s;
}

void win32_aio_cleanup(QEMUWin32AIOState *aio)
{
    assert(!aio->aio_ctx);
    CloseHandle(aio->hIOCP);
    g_free(aio);
}
