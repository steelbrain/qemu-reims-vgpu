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
#include "qemu/coroutine.h"
#include "block/raw-aio.h"
#include "qemu/error-report.h"
#include "qemu/iov.h"
#include "qemu/lockable.h"
#include "qemu/memalign.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include <windows.h>

enum {
    WIN32_AIO_KEY_IO = 1,
    WIN32_AIO_KEY_STOP,
};

#define WIN32_AIO_BOUNCE_MAX_CACHED 16

static const struct {
    size_t size;
    unsigned int capacity;
} bounce_buckets[] = {
    { 64 * KiB, WIN32_AIO_BOUNCE_MAX_CACHED },
    { 256 * KiB, 8 },
    { MiB, 8 },
};

typedef struct Win32AioBounceBucket {
    void *buffers[WIN32_AIO_BOUNCE_MAX_CACHED];
    unsigned int count;
} Win32AioBounceBucket;

struct QEMUWin32AIOState {
    HANDLE hIOCP;
    QemuThread waiter_thread;
    AioContext *aio_ctx;
    bool skip_iocp_on_success;
    QemuMutex pool_lock;
    size_t pool_align;
    Win32AioBounceBucket pool[ARRAY_SIZE(bounce_buckets)];
};

typedef struct Win32AioCoReq {
    OVERLAPPED ov;
    Coroutine *co;
    AioContext *req_ctx;
    DWORD win32_err;
    DWORD transferred;
} Win32AioCoReq;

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

/*
 * ReadFile and WriteFile on an overlapped handle may refuse a request "whenever
 * there are too many outstanding asynchronous I/O requests"
 * (ERROR_INVALID_USER_BUFFER, ERROR_NOT_ENOUGH_MEMORY), and when "the calling
 * process's buffer could not be page-locked" (ERROR_NOT_ENOUGH_QUOTA), as
 * their Remarks say. Such a refusal is a shortage of the moment, and the
 * request never started: it is submitted again after a wait, doubling from
 * 1 ms to at most 100 ms, until WIN32_AIO_RETRY_NS have passed, and only then
 * fails.
 */
#define WIN32_AIO_RETRY_NS (10 * NANOSECONDS_PER_SECOND)

static bool win32_aio_refused_for_now(DWORD err)
{
    return err == ERROR_INVALID_USER_BUFFER || err == ERROR_NOT_ENOUGH_MEMORY ||
           err == ERROR_NOT_ENOUGH_QUOTA;
}

static void *win32_aio_bounce_alloc(QEMUWin32AIOState *aio,
                                    BlockDriverState *bs, size_t bytes,
                                    int *bucket_out)
{
    int bucket = 0;
    void *buf;

    while (bucket < ARRAY_SIZE(bounce_buckets) &&
           bytes > bounce_buckets[bucket].size) {
        bucket++;
    }
    if (bucket == ARRAY_SIZE(bounce_buckets) ||
        bdrv_min_mem_align(bs) > aio->pool_align) {
        *bucket_out = -1;
        return qemu_try_blockalign(bs, bytes);
    }

    WITH_QEMU_LOCK_GUARD(&aio->pool_lock) {
        Win32AioBounceBucket *pool = &aio->pool[bucket];

        if (pool->count) {
            *bucket_out = bucket;
            return pool->buffers[--pool->count];
        }
    }
    buf = qemu_try_memalign(aio->pool_align, bounce_buckets[bucket].size);
    if (buf) {
        *bucket_out = bucket;
    }
    return buf;
}

static void win32_aio_bounce_free(QEMUWin32AIOState *aio, void *buf, int bucket)
{
    if (!buf) {
        return;
    }
    if (bucket >= 0) {
        Win32AioBounceBucket *pool = &aio->pool[bucket];
        QEMU_LOCK_GUARD(&aio->pool_lock);

        if (pool->count < bounce_buckets[bucket].capacity) {
            pool->buffers[pool->count++] = buf;
            return;
        }
    }
    qemu_vfree(buf);
}

static void *win32_aio_waiter(void *opaque)
{
    QEMUWin32AIOState *s = opaque;

    for (;;) {
        DWORD count = 0;
        ULONG_PTR key;
        OVERLAPPED *ov;
        Win32AioCoReq *req;
        AioContext *ctx;
        Coroutine *co;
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
        req = container_of(ov, Win32AioCoReq, ov);
        ctx = req->req_ctx;
        co = req->co;
        req->win32_err = err;
        req->transferred = err == ERROR_HANDLE_EOF ? 0 : count;
        aio_co_schedule(ctx, co);
    }
    return NULL;
}

int coroutine_fn win32_aio_co_submit(BlockDriverState *bs,
        QEMUWin32AIOState *aio, HANDLE hfile,
        uint64_t offset, uint64_t bytes, QEMUIOVector *qiov, int type)
{
    Win32AioCoReq req;
    void *bounce_buf = NULL;
    int bucket = -1;
    void *buf;
    BOOL ok;
    DWORD sync_transferred = 0;
    DWORD transferred;
    DWORD win32_err;
    int64_t wait_ns = SCALE_MS, waited_ns = 0;
    int ret = 0;
    bool direct = bs->open_flags & BDRV_O_NOCACHE;
    bool is_read = (type & QEMU_AIO_TYPE_MASK) == QEMU_AIO_READ;

    assert(aio->aio_ctx);
    if (bytes != qiov->size || bytes > BDRV_REQUEST_MAX_BYTES ||
        bytes > UINT32_MAX) {
        return -EINVAL;
    }
    if (bytes == 0) {
        return 0;
    }
    if (direct && (!QEMU_IS_ALIGNED(offset, bs->bl.request_alignment) ||
                   !QEMU_IS_ALIGNED(bytes, bs->bl.request_alignment))) {
        return -EINVAL;
    }

    if (qiov->niov > 1 ||
        (direct && !QEMU_PTR_IS_ALIGNED(qiov->iov[0].iov_base,
                                       bdrv_min_mem_align(bs)))) {
        bounce_buf = win32_aio_bounce_alloc(aio, bs, bytes, &bucket);
        if (!bounce_buf) {
            return -ENOMEM;
        }
        if (!is_read) {
            iov_to_buf(qiov->iov, qiov->niov, 0, bounce_buf, bytes);
        }
    }
    buf = bounce_buf ? bounce_buf : qiov->iov[0].iov_base;

    for (;;) {
        /* The waiter can queue the coroutine before the system call returns. */
        req = (Win32AioCoReq) {
            .ov = {
                .Offset = (DWORD)offset,
                .OffsetHigh = (DWORD)(offset >> 32),
                .hEvent = NULL,
            },
            .co = qemu_coroutine_self(),
            .req_ctx = qemu_get_current_aio_context(),
        };
        if (is_read) {
            ok = ReadFile(hfile, buf, (DWORD)bytes,
                          aio->skip_iocp_on_success ? &sync_transferred : NULL,
                          &req.ov);
        } else {
            ok = WriteFile(hfile, buf, (DWORD)bytes,
                           aio->skip_iocp_on_success ? &sync_transferred : NULL,
                           &req.ov);
        }
        win32_err = ok ? ERROR_SUCCESS : GetLastError();
        if (!win32_aio_refused_for_now(win32_err) ||
            waited_ns >= WIN32_AIO_RETRY_NS) {
            break;
        }
        qemu_co_sleep_ns(QEMU_CLOCK_REALTIME, wait_ns);
        waited_ns += wait_ns;
        wait_ns = MIN(wait_ns * 2, 100 * SCALE_MS);
    }
    if (win32_aio_refused_for_now(win32_err)) {
        error_report_once("win32-aio: Windows still refused a %s of %" PRIu64
                          " bytes after %" PRId64 " ms (Win32 error %lu); it "
                          "fails", is_read ? "read" : "write", bytes,
                          waited_ns / SCALE_MS, (unsigned long)win32_err);
    }
    if (win32_err == ERROR_IO_PENDING || (ok && !aio->skip_iocp_on_success)) {
        qemu_coroutine_yield();
        win32_err = req.win32_err;
        transferred = req.transferred;
    } else {
        transferred = ok ? sync_transferred : 0;
    }

    if (win32_err != ERROR_SUCCESS &&
        !(is_read && win32_err == ERROR_HANDLE_EOF)) {
        ret = win32_error_to_errno(win32_err);
    } else if (transferred > bytes || (!is_read && transferred < bytes)) {
        ret = -EIO;
    } else if (is_read) {
        if (bounce_buf && transferred) {
            iov_from_buf(qiov->iov, qiov->niov, 0, bounce_buf, transferred);
        }
        if (transferred < bytes) {
            qemu_iovec_memset(qiov, transferred, 0, bytes - transferred);
        }
    }

    win32_aio_bounce_free(aio, bounce_buf, bucket);
    return ret;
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
    /* Block layer drain has waited for all requests to finish. */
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
    qemu_mutex_init(&s->pool_lock);
    s->pool_align = qemu_real_host_page_size();
    return s;
}

void win32_aio_cleanup(QEMUWin32AIOState *aio)
{
    assert(!aio->aio_ctx);
    for (int i = 0; i < ARRAY_SIZE(aio->pool); i++) {
        Win32AioBounceBucket *pool = &aio->pool[i];

        for (unsigned int j = 0; j < pool->count; j++) {
            qemu_vfree(pool->buffers[j]);
        }
    }
    qemu_mutex_destroy(&aio->pool_lock);
    CloseHandle(aio->hIOCP);
    g_free(aio);
}
