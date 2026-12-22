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
#include "qapi/error.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/memalign.h"
#include "block/block-io.h"
#include "block/block_int.h"
#include "qemu/module.h"
#include "qemu/option.h"
#include "block/raw-aio.h"
#include "trace.h"
#include "block/thread-pool.h"
#include "qemu/iov.h"
#include "qobject/qdict.h"
#include "qobject/qstring.h"
#include <windows.h>
#include <winioctl.h>

#define FTYPE_FILE 0
#define FTYPE_CD     1
#define FTYPE_HARDDISK 2

typedef struct RawWin32AIOData {
    HANDLE hfile;
    QEMUIOVector *qiov;
    void *bounce_buf;
    size_t aio_nbytes;
    int64_t aio_offset;
    int aio_type;
    bool overlapped;
} RawWin32AIOData;

typedef struct BDRVRawState {
    HANDLE hfile;
    int type;
    char drive_path[16]; /* format: "d:\" */
    QEMUWin32AIOState *aio;
    bool overlapped_threads;
    bool needs_alignment;
    bool sparse;    /* the file was marked sparse, so its ranges can be freed */
    bool no_holes;  /* its file system refused to */
    uint32_t probed_req_align;
    uint32_t probed_mem_align;
} BDRVRawState;

typedef struct BDRVRawReopenState {
    HANDLE hfile;
    bool needs_alignment;
    uint32_t probed_req_align;
    uint32_t probed_mem_align;
} BDRVRawReopenState;

#define WIN32_BOUNCE_MAX_BYTES (2 * 1024 * 1024)
#define WIN32_BOUNCE_ALIGN     4096
/*
 * What a worker keeps between requests: a buffer a larger request grew is
 * freed after it, so up to the pool's 64 idle workers don't each hold
 * WIN32_BOUNCE_MAX_BYTES until they exit.
 */
#define WIN32_BOUNCE_KEEP_BYTES (256 * 1024)

typedef struct Win32WorkerState {
    HANDLE io_event;
    void *bounce_buf;
    size_t bounce_cap;
} Win32WorkerState;

static void win32_worker_state_destroy(gpointer data)
{
    Win32WorkerState *st = data;
    if (!st) {
        return;
    }
    if (st->io_event) {
        CloseHandle(st->io_event);
    }
    qemu_vfree(st->bounce_buf);
    g_free(st);
}

static GPrivate worker_io_state = G_PRIVATE_INIT(win32_worker_state_destroy);

static Win32WorkerState *get_worker_io_state(bool need_event)
{
    Win32WorkerState *st = g_private_get(&worker_io_state);
    if (!st) {
        st = g_new0(Win32WorkerState, 1);
        g_private_set(&worker_io_state, st);
    }
    if (need_event && !st->io_event) {
        st->io_event = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!st->io_event) {
            return NULL;
        }
    }
    return st;
}

static void *get_worker_bounce_buf(Win32WorkerState *st, size_t needed)
{
    size_t target;
    void *buf;

    if (st->bounce_cap >= needed) {
        return st->bounce_buf;
    }
    target = QEMU_ALIGN_UP(needed, 64 * 1024);
    if (target > WIN32_BOUNCE_MAX_BYTES) {
        target = WIN32_BOUNCE_MAX_BYTES;
    }
    buf = qemu_try_memalign(WIN32_BOUNCE_ALIGN, target);
    if (!buf) {
        return NULL;
    }
    qemu_vfree(st->bounce_buf);
    st->bounce_buf = buf;
    st->bounce_cap = target;
    return buf;
}

static void put_worker_bounce_buf(Win32WorkerState *st)
{
    if (st->bounce_cap > WIN32_BOUNCE_KEEP_BYTES) {
        qemu_vfree(st->bounce_buf);
        st->bounce_buf = NULL;
        st->bounce_cap = 0;
    }
}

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
 * request never started: a worker submits it again after a wait, doubling
 * from 1 ms to at most 100 ms, until WIN32_RETRY_MS have passed, and only then
 * fails it.
 */
#define WIN32_RETRY_MS 10000

static bool win32_refused_for_now(DWORD err)
{
    return err == ERROR_INVALID_USER_BUFFER || err == ERROR_NOT_ENOUGH_MEMORY ||
           err == ERROR_NOT_ENOUGH_QUOTA;
}

static int win32_rw_chunk(HANDLE hfile, bool is_read, bool overlapped,
                          HANDLE ev, uint64_t file_offset, void *buf,
                          DWORD len, DWORD *count_out)
{
    OVERLAPPED ov;
    DWORD count, err, wait_ms = 1, waited_ms = 0;
    BOOL ok;

    for (;;) {
        ov = (OVERLAPPED) {
            .Offset = (DWORD)file_offset,
            .OffsetHigh = (DWORD)(file_offset >> 32),
            .hEvent = ev,
        };
        count = 0;
        if (is_read) {
            ok = ReadFile(hfile, buf, len, overlapped ? NULL : &count, &ov);
        } else {
            ok = WriteFile(hfile, buf, len, overlapped ? NULL : &count, &ov);
        }
        err = ok ? ERROR_SUCCESS : GetLastError();
        if (!win32_refused_for_now(err) || waited_ms >= WIN32_RETRY_MS) {
            break;
        }
        Sleep(wait_ms);
        waited_ms += wait_ms;
        wait_ms = MIN(wait_ms * 2, 100);
    }
    if (win32_refused_for_now(err)) {
        error_report_once("file-win32: Windows still refused a %s of %lu bytes "
                          "after %lu ms (Win32 error %lu); it fails",
                          is_read ? "read" : "write", (unsigned long)len,
                          (unsigned long)waited_ms, (unsigned long)err);
    }

    if (overlapped) {
        if (!ok && err != ERROR_IO_PENDING) {
            if (is_read && err == ERROR_HANDLE_EOF) {
                *count_out = 0;
                return 0;
            }
            return win32_error_to_errno(err);
        }
        if (!GetOverlappedResult(hfile, &ov, &count, TRUE)) {
            err = GetLastError();
            if (is_read && err == ERROR_HANDLE_EOF) {
                if (count > len) {
                    return -EIO;
                }
                *count_out = count;
                return 0;
            }
            return win32_error_to_errno(err);
        }
    } else if (!ok) {
        if (is_read && err == ERROR_HANDLE_EOF) {
            *count_out = 0;
            return 0;
        }
        return win32_error_to_errno(err);
    }

    if (count > len) {
        return -EIO;
    }
    *count_out = count;
    return 0;
}

static int handle_aiocb_rw(RawWin32AIOData *aiocb, size_t *transferred)
{
    QEMUIOVector *qiov = aiocb->qiov;
    struct iovec bounce_iov = {
        .iov_base = aiocb->bounce_buf,
        .iov_len = aiocb->aio_nbytes,
    };
    const struct iovec *iov = aiocb->bounce_buf ? &bounce_iov : qiov->iov;
    int niov = aiocb->bounce_buf ? 1 : qiov->niov;
    bool is_read = (aiocb->aio_type & QEMU_AIO_TYPE_MASK) == QEMU_AIO_READ;
    Win32WorkerState *st;
    HANDLE ev = NULL;

    *transferred = 0;
    if (niov <= 0 || aiocb->aio_nbytes == 0) {
        return 0;
    }

    st = get_worker_io_state(aiocb->overlapped);
    if (aiocb->overlapped) {
        if (!st) {
            return -ENOMEM;
        }
        ev = st->io_event;
    }

    /*
     * Windows has no preadv/pwritev. Coalesce multi-segment guest
     * scatter-gather requests (such as NVMe 4 KiB PRP lists) into a per-worker
     * linear bounce buffer so each large guest transfer becomes one
     * ReadFile/WriteFile instead of dozens or hundreds of serial 4 KiB
     * syscalls.
     */
    if (!aiocb->bounce_buf && niov > 1 && st) {
        size_t need = MIN(aiocb->aio_nbytes, (size_t)WIN32_BOUNCE_MAX_BYTES);
        void *bounce = get_worker_bounce_buf(st, need);
        if (bounce) {
            while (*transferred < aiocb->aio_nbytes) {
                DWORD chunk = (DWORD)MIN(aiocb->aio_nbytes - *transferred,
                                         st->bounce_cap);
                DWORD count = 0;
                int ret;

                if (!is_read) {
                    iov_to_buf(qiov->iov, qiov->niov, *transferred,
                               bounce, chunk);
                }
                ret = win32_rw_chunk(aiocb->hfile, is_read, aiocb->overlapped,
                                     ev, aiocb->aio_offset + *transferred,
                                     bounce, chunk, &count);
                if (ret < 0) {
                    put_worker_bounce_buf(st);
                    return ret;
                }
                if (is_read && count > 0) {
                    iov_from_buf(qiov->iov, qiov->niov, *transferred,
                                 bounce, count);
                }
                *transferred += count;
                if (count < chunk) {
                    break;
                }
            }
            put_worker_bounce_buf(st);
            return 0;
        }
    }

    for (int i = 0; i < niov; i++) {
        uint64_t offset = aiocb->aio_offset + *transferred;
        DWORD len = (DWORD)iov[i].iov_len;
        DWORD count = 0;
        int ret;

        if (len == 0) {
            continue;
        }
        ret = win32_rw_chunk(aiocb->hfile, is_read, aiocb->overlapped, ev,
                             offset, iov[i].iov_base, len, &count);
        if (ret < 0) {
            return ret;
        }
        *transferred += count;
        if (count < len) {
            break;
        }
    }

    return 0;
}

static int aio_worker(void *arg)
{
    RawWin32AIOData *aiocb = arg;
    int ret = 0;
    size_t count;
    QEMUIOVector *qiov = aiocb->qiov;

    switch (aiocb->aio_type & QEMU_AIO_TYPE_MASK) {
    case QEMU_AIO_READ:
        ret = handle_aiocb_rw(aiocb, &count);
        if (ret < 0) {
            break;
        }
        if (aiocb->bounce_buf && count) {
            iov_from_buf(qiov->iov, qiov->niov, 0, aiocb->bounce_buf, count);
        }
        if (count < aiocb->aio_nbytes) {
            qemu_iovec_memset(qiov, count, 0, aiocb->aio_nbytes - count);
        }
        break;
    case QEMU_AIO_WRITE:
        ret = handle_aiocb_rw(aiocb, &count);
        if (ret == 0 && count < aiocb->aio_nbytes) {
            ret = -EIO;
        }
        break;
    case QEMU_AIO_FLUSH:
        if (!FlushFileBuffers(aiocb->hfile)) {
            ret = win32_error_to_errno(GetLastError());
        }
        break;
    default:
        fprintf(stderr, "invalid aio request (0x%x)\n", aiocb->aio_type);
        ret = -EINVAL;
        break;
    }

    return ret;
}

static int coroutine_fn paio_co_submit(BlockDriverState *bs, HANDLE hfile,
        int64_t offset, QEMUIOVector *qiov, int64_t bytes, int type)
{
    BDRVRawState *s = bs->opaque;
    RawWin32AIOData acb = {
        .hfile = hfile,
        .aio_type = type,
        .aio_offset = offset,
        .qiov = qiov,
        .overlapped = s->overlapped_threads,
    };
    int ret;

    /*
     * win32_rw_chunk picks its overlapped or synchronous branch by
     * acb.overlapped, which matches the handle only because reads and writes
     * of a handle on native AIO never come here: only its flushes do.
     */
    assert(!s->aio || (type & QEMU_AIO_TYPE_MASK) == QEMU_AIO_FLUSH);

    if (bytes < 0 || bytes > BDRV_REQUEST_MAX_BYTES ||
        (qiov && qiov->size != (uint64_t)bytes)) {
        return -EINVAL;
    }
    acb.aio_nbytes = bytes;
    if (bytes && (bs->open_flags & BDRV_O_NOCACHE)) {
        if (!QEMU_IS_ALIGNED(offset, bs->bl.request_alignment) ||
            !QEMU_IS_ALIGNED(bytes, bs->bl.request_alignment)) {
            return -EINVAL;
        }
        if (qiov->niov > 1 ||
            !QEMU_PTR_IS_ALIGNED(qiov->iov[0].iov_base,
                                 bdrv_min_mem_align(bs))) {
            acb.bounce_buf = qemu_try_blockalign(bs, bytes);
            if (!acb.bounce_buf) {
                return -ENOMEM;
            }
            if (type & QEMU_AIO_WRITE) {
                iov_to_buf(qiov->iov, qiov->niov, 0, acb.bounce_buf, bytes);
            }
        }
    }

    trace_file_paio_submit(&acb, NULL, offset, (int)acb.aio_nbytes, type);
    ret = thread_pool_submit_co(aio_worker, &acb);
    qemu_vfree(acb.bounce_buf);
    return ret;
}

/*
 * Sends @hfile, an overlapped handle, a file system control that answers no
 * data, and waits for it. -ENOTSUP where its file system has no such control.
 */
static int win32_fsctl(HANDLE hfile, DWORD code, void *in, DWORD in_size)
{
    Win32WorkerState *st = get_worker_io_state(true);
    OVERLAPPED ov = { 0 };
    DWORD returned = 0, err;

    if (!st) {
        return -ENOMEM;
    }
    /*
     * The event's low-order bit keeps the completion off the port a handle on
     * native AIO is attached to, whose waiter knows only its own requests
     * (GetQueuedCompletionStatus, "lpOverlapped").
     */
    ov.hEvent = (HANDLE)((ULONG_PTR)st->io_event | 1);
    if (DeviceIoControl(hfile, code, in, in_size, NULL, 0, &returned, &ov)) {
        return 0;
    }
    err = GetLastError();
    if (err == ERROR_IO_PENDING) {
        if (GetOverlappedResult(hfile, &ov, &returned, TRUE)) {
            return 0;
        }
        err = GetLastError();
    }
    switch (err) {
    case ERROR_INVALID_FUNCTION:
    case ERROR_NOT_SUPPORTED:
    case ERROR_CALL_NOT_IMPLEMENTED:
        return -ENOTSUP;
    default:
        return win32_error_to_errno(err);
    }
}

typedef struct RawWin32FreeData {
    BDRVRawState *s;
    int64_t offset;
    int64_t bytes;
    bool write_zeroes;
} RawWin32FreeData;

/*
 * Frees a range of the file: it reads as zeros from then on, and the file
 * system takes back the space of each whole unit of its in the range (64 KiB
 * on NTFS with clusters of 4 KiB). The file keeps its length.
 *
 * FSCTL_SET_ZERO_DATA frees space in a sparse file alone, and in any other
 * writes the zeros, so the file is marked sparse first. One QEMU created is
 * (raw_co_create), but a copy of it need not be. A file system with no sparse
 * files, such as exFAT, refuses the mark: -ENOTSUP, then and from then on.
 */
static int win32_free_worker(void *opaque)
{
    RawWin32FreeData *data = opaque;
    BDRVRawState *s = data->s;
    FILE_ZERO_DATA_INFORMATION range = {
        .FileOffset.QuadPart = data->offset,
        .BeyondFinalZero.QuadPart = data->offset + data->bytes,
    };
    LARGE_INTEGER size;
    int ret = 0;

    if (qatomic_read(&s->no_holes)) {
        return -ENOTSUP;
    }
    /* A write of zeros past the file's end extends it, which this would not. */
    if (data->write_zeroes &&
        (!GetFileSizeEx(s->hfile, &size) ||
         size.QuadPart < range.BeyondFinalZero.QuadPart)) {
        return -ENOTSUP;
    }
    if (!qatomic_read(&s->sparse)) {
        ret = win32_fsctl(s->hfile, FSCTL_SET_SPARSE, NULL, 0);
        if (ret == 0) {
            qatomic_set(&s->sparse, true);
        }
    }
    if (ret == 0) {
        ret = win32_fsctl(s->hfile, FSCTL_SET_ZERO_DATA, &range,
                          sizeof(range));
    }
    if (ret == -ENOTSUP) {
        qatomic_set(&s->no_holes, true);
    }
    /*
     * The block layer writes the zeros where this can't, and that write says
     * what is wrong with the file, if anything is.
     */
    return ret < 0 && data->write_zeroes ? -ENOTSUP : ret;
}

static int coroutine_fn raw_co_pdiscard(BlockDriverState *bs,
                                        int64_t offset, int64_t bytes)
{
    RawWin32FreeData data = {
        .s = bs->opaque,
        .offset = offset,
        .bytes = bytes,
    };

    trace_file_paio_submit(&data, NULL, offset, bytes, QEMU_AIO_DISCARD);
    return thread_pool_submit_co(win32_free_worker, &data);
}

static int coroutine_fn raw_co_pwrite_zeroes(BlockDriverState *bs,
                                             int64_t offset, int64_t bytes,
                                             BdrvRequestFlags flags)
{
    RawWin32FreeData data = {
        .s = bs->opaque,
        .offset = offset,
        .bytes = bytes,
        .write_zeroes = true,
    };

    /* The caller wants the range to keep its space: its zeros are written. */
    if (!(flags & BDRV_REQ_MAY_UNMAP)) {
        return -ENOTSUP;
    }
    trace_file_paio_submit(&data, NULL, offset, bytes, QEMU_AIO_WRITE_ZEROES);
    return thread_pool_submit_co(win32_free_worker, &data);
}

static int set_sparse(int fd)
{
    DWORD returned;
    return (int) DeviceIoControl((HANDLE)_get_osfhandle(fd), FSCTL_SET_SPARSE,
                                 NULL, 0, NULL, 0, &returned, NULL);
}

static void raw_detach_aio_context(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;

    if (s->aio) {
        win32_aio_detach_aio_context(s->aio, bdrv_get_aio_context(bs));
    }
}

static void raw_attach_aio_context(BlockDriverState *bs,
                                   AioContext *new_context)
{
    BDRVRawState *s = bs->opaque;

    if (s->aio) {
        win32_aio_attach_aio_context(s->aio, new_context);
    }
}

typedef struct RawIoStatusBlock {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} RawIoStatusBlock;

typedef struct RawFileFsSizeInfo {
    LARGE_INTEGER TotalAllocationUnits;
    LARGE_INTEGER AvailableAllocationUnits;
    ULONG SectorsPerAllocationUnit;
    ULONG BytesPerSector;
} RawFileFsSizeInfo;

typedef LONG (NTAPI * nt_query_volume_info_file_t)(HANDLE, RawIoStatusBlock *,
                                                   PVOID, ULONG, ULONG);

static bool raw_query_fs_sector_size(HANDLE hfile, uint32_t *logical)
{
    enum { RAW_FILE_FS_SIZE_INFORMATION = 3 };
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    nt_query_volume_info_file_t query_vol;
    RawIoStatusBlock iosb = { 0 };
    RawFileFsSizeInfo info = { 0 };
    LONG status;

    if (!ntdll) {
        return false;
    }
    query_vol = (nt_query_volume_info_file_t)
        GetProcAddress(ntdll, "NtQueryVolumeInformationFile");
    if (!query_vol) {
        return false;
    }
    /* Called before hfile is attached to an IOCP. */
    status = query_vol(hfile, &iosb, &info, sizeof(info),
                       RAW_FILE_FS_SIZE_INFORMATION);
    if (status == (LONG)STATUS_PENDING) {
        if (WaitForSingleObject(hfile, INFINITE) != WAIT_OBJECT_0) {
            return false;
        }
        status = iosb.Status;
    }
    if (status < 0 || iosb.Information < sizeof(info)) {
        return false;
    }
    *logical = info.BytesPerSector;
    return true;
}

static int raw_probe_volume_alignment(HANDLE hfile, const char *filename,
                                      uint32_t *logical, uint32_t *physical,
                                      Error **errp)
{
    DWORD path_size = GetFinalPathNameByHandleW(hfile, NULL, 0,
                                                VOLUME_NAME_GUID);

    if (path_size > 0) {
        g_autofree wchar_t *path = g_new(wchar_t, path_size);
        DWORD length = GetFinalPathNameByHandleW(hfile, path, path_size,
                                                 VOLUME_NAME_GUID);
        wchar_t *slash = (length > 4 && length < path_size)
            ? wcschr(path + 4, L'\\') : NULL;

        if (slash) {
            HANDLE volume_handle;

            *slash = L'\0';
            volume_handle = CreateFileW(path, 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        NULL, OPEN_EXISTING, 0, NULL);
            if (volume_handle != INVALID_HANDLE_VALUE) {
                STORAGE_PROPERTY_QUERY query = {
                    .PropertyId = StorageAccessAlignmentProperty,
                    .QueryType = PropertyStandardQuery,
                };
                STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR info;
                DWORD returned;
                BOOL ok = DeviceIoControl(volume_handle,
                                          IOCTL_STORAGE_QUERY_PROPERTY,
                                          &query, sizeof(query),
                                          &info, sizeof(info),
                                          &returned, NULL);

                CloseHandle(volume_handle);
                if (ok && returned >= sizeof(info) &&
                    info.Size >= sizeof(info) &&
                    info.BytesPerLogicalSector >= BDRV_SECTOR_SIZE &&
                    info.BytesPerLogicalSector <= BDRV_MAX_ALIGNMENT &&
                    is_power_of_2(info.BytesPerLogicalSector)) {
                    *logical = info.BytesPerLogicalSector;
                    *physical = info.BytesPerPhysicalSector;
                    return 0;
                }
            }
        }
    }

    if (raw_query_fs_sector_size(hfile, logical)) {
        *physical = 0;
        return 0;
    }

    error_setg(errp, "Could not query sector size for '%s'", filename);
    return -EINVAL;
}

static int raw_probe_direct_alignment(HANDLE hfile, const char *drive_path,
                                      uint32_t *req_align, uint32_t *mem_align,
                                      Error **errp)
{
    FILE_STORAGE_INFO fsi;
    FILE_ALIGNMENT_INFO fai;
    uint32_t logical, physical;
    uint64_t file_align = 0;
    bool have_storage_info;

    have_storage_info = GetFileInformationByHandleEx(hfile, FileStorageInfo,
                                                    &fsi, sizeof(fsi));
    if (have_storage_info) {
        logical = fsi.LogicalBytesPerSector;
        physical = 0;
        if (is_power_of_2(fsi.PhysicalBytesPerSectorForAtomicity) &&
            fsi.PhysicalBytesPerSectorForAtomicity <= BDRV_MAX_ALIGNMENT) {
            physical = fsi.PhysicalBytesPerSectorForAtomicity;
        }
    } else {
        int ret = raw_probe_volume_alignment(hfile, drive_path, &logical,
                                             &physical, errp);

        if (ret < 0) {
            return ret;
        }
        if (!is_power_of_2(physical) || physical > BDRV_MAX_ALIGNMENT) {
            physical = 0;
        }
    }

    if (GetFileInformationByHandleEx(hfile, FileAlignmentInfo,
                                     &fai, sizeof(fai))) {
        file_align = (uint64_t)fai.AlignmentRequirement + 1;
        if (!is_power_of_2(file_align) || file_align > BDRV_MAX_ALIGNMENT) {
            error_setg(errp, "Unsupported buffer alignment for '%s'",
                       drive_path);
            return -EINVAL;
        }
    }
    if (logical < BDRV_SECTOR_SIZE || logical > BDRV_MAX_ALIGNMENT ||
        !is_power_of_2(logical)) {
        error_setg(errp, "Unsupported logical sector size %" PRIu32
                   " for '%s'", logical, drive_path);
        return -EINVAL;
    }
    if (!have_storage_info && !physical) {
        if (!file_align) {
            error_setg(errp, "Could not determine direct I/O buffer alignment "
                       "for '%s'", drive_path);
            return -EINVAL;
        }
        physical = qemu_real_host_page_size();
    }

    *req_align = logical;
    *mem_align = MAX(logical, MAX(physical, (uint32_t)file_align));
    return 0;
}

static void raw_probe_alignment(BlockDriverState *bs, Error **errp)
{
    BDRVRawState *s = bs->opaque;

    bs->bl.request_alignment = s->needs_alignment ? s->probed_req_align : 1;
    if (s->needs_alignment) {
        bs->bl.min_mem_alignment = s->probed_mem_align;
        bs->bl.opt_mem_alignment = MAX(s->probed_mem_align,
                                      qemu_real_host_page_size());
    }
}

static void raw_parse_flags(int flags, bool use_aio, int *access_flags,
                            DWORD *overlapped)
{
    assert(access_flags != NULL);
    assert(overlapped != NULL);

    if (flags & BDRV_O_RDWR) {
        *access_flags = GENERIC_READ | GENERIC_WRITE;
    } else {
        *access_flags = GENERIC_READ;
    }

    *overlapped = FILE_ATTRIBUTE_NORMAL;
    if (use_aio) {
        *overlapped |= FILE_FLAG_OVERLAPPED;
    }
    if (flags & BDRV_O_NOCACHE) {
        *overlapped |= FILE_FLAG_NO_BUFFERING;
    }
}

static void raw_parse_filename(const char *filename, QDict *options,
                               Error **errp)
{
    bdrv_parse_filename_strip_prefix(filename, "file:", options);
}

static QemuOptsList raw_runtime_opts = {
    .name = "raw",
    .head = QTAILQ_HEAD_INITIALIZER(raw_runtime_opts.head),
    .desc = {
        {
            .name = "filename",
            .type = QEMU_OPT_STRING,
            .help = "File name of the image",
        },
        {
            .name = "aio",
            .type = QEMU_OPT_STRING,
            .help = "host AIO implementation (threads, native)",
        },
        {
            .name = "locking",
            .type = QEMU_OPT_STRING,
            .help = "file locking mode (on/off/auto, default: auto)",
        },
        { /* end of list */ }
    },
};

static bool get_aio_option(QemuOpts *opts, int flags, Error **errp)
{
    BlockdevAioOptions aio, aio_default;

    aio_default = (flags & BDRV_O_NATIVE_AIO) ? BLOCKDEV_AIO_OPTIONS_NATIVE
                                              : BLOCKDEV_AIO_OPTIONS_THREADS;
    aio = qapi_enum_parse(&BlockdevAioOptions_lookup, qemu_opt_get(opts, "aio"),
                          aio_default, errp);

    switch (aio) {
    case BLOCKDEV_AIO_OPTIONS_NATIVE:
        return true;
    case BLOCKDEV_AIO_OPTIONS_THREADS:
        return false;
    default:
        error_setg(errp, "Invalid AIO option");
    }
    return false;
}

static int raw_open(BlockDriverState *bs, QDict *options, int flags,
                    Error **errp)
{
    BDRVRawState *s = bs->opaque;
    int access_flags;
    DWORD overlapped;
    QemuOpts *opts;
    Error *local_err = NULL;
    const char *filename;
    bool use_aio;
    OnOffAuto locking;
    int ret;

    s->type = FTYPE_FILE;

    opts = qemu_opts_create(&raw_runtime_opts, NULL, 0, &error_abort);
    if (!qemu_opts_absorb_qdict(opts, options, errp)) {
        ret = -EINVAL;
        goto fail;
    }

    locking = qapi_enum_parse(&OnOffAuto_lookup,
                              qemu_opt_get(opts, "locking"),
                              ON_OFF_AUTO_AUTO, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        ret = -EINVAL;
        goto fail;
    }
    switch (locking) {
    case ON_OFF_AUTO_ON:
        error_setg(errp, "locking=on is not supported on Windows");
        ret = -EINVAL;
        goto fail;
    case ON_OFF_AUTO_OFF:
    case ON_OFF_AUTO_AUTO:
        break;
    default:
        g_assert_not_reached();
    }

    filename = qemu_opt_get(opts, "filename");

    use_aio = get_aio_option(opts, flags, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        ret = -EINVAL;
        goto fail;
    }

    s->overlapped_threads = !use_aio;
    raw_parse_flags(flags, use_aio || s->overlapped_threads,
                    &access_flags, &overlapped);

    s->hfile = CreateFile(filename, access_flags,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                          OPEN_EXISTING, overlapped, NULL);
    if (s->hfile == INVALID_HANDLE_VALUE) {
        int err = GetLastError();

        error_setg_win32(errp, err, "Could not open '%s'", filename);
        if (err == ERROR_ACCESS_DENIED) {
            ret = -EACCES;
        } else {
            ret = -EINVAL;
        }
        goto fail;
    }

    s->needs_alignment = flags & BDRV_O_NOCACHE;
    if (s->needs_alignment) {
        ret = raw_probe_direct_alignment(s->hfile, filename,
                                          &s->probed_req_align,
                                          &s->probed_mem_align, errp);
        if (ret < 0) {
            goto fail_handle;
        }
    }

    if (use_aio) {
        s->aio = win32_aio_init();
        if (s->aio == NULL) {
            DWORD err = GetLastError();

            error_setg_win32(errp, err, "Could not initialize AIO");
            ret = win32_error_to_errno(err);
            goto fail_handle;
        }

        ret = win32_aio_attach(s->aio, s->hfile);
        if (ret < 0) {
            error_setg_win32(errp, GetLastError(), "Could not enable AIO");
            goto fail_handle;
        }

        win32_aio_attach_aio_context(s->aio, bdrv_get_aio_context(bs));
    }

    /* When extending regular files, we get zeros from the OS */
    bs->supported_truncate_flags = BDRV_REQ_ZERO_WRITE;
    bs->supported_zero_flags = BDRV_REQ_MAY_UNMAP;

    qemu_opts_del(opts);
    return 0;

fail_handle:
    CloseHandle(s->hfile);
    s->hfile = INVALID_HANDLE_VALUE;
    if (s->aio) {
        win32_aio_cleanup(s->aio);
        s->aio = NULL;
    }
fail:
    qemu_opts_del(opts);
    return ret;
}

static int coroutine_fn raw_co_preadv(BlockDriverState *bs,
                                       int64_t offset, int64_t bytes,
                                       QEMUIOVector *qiov,
                                       BdrvRequestFlags flags)
{
    BDRVRawState *s = bs->opaque;

    if (s->aio) {
        return win32_aio_co_submit(bs, s->aio, s->hfile, offset, bytes, qiov,
                                   QEMU_AIO_READ);
    }
    return paio_co_submit(bs, s->hfile, offset, qiov, bytes, QEMU_AIO_READ);
}

static int coroutine_fn raw_co_pwritev(BlockDriverState *bs,
                                        int64_t offset, int64_t bytes,
                                        QEMUIOVector *qiov,
                                        BdrvRequestFlags flags)
{
    BDRVRawState *s = bs->opaque;

    if (s->aio) {
        return win32_aio_co_submit(bs, s->aio, s->hfile, offset, bytes, qiov,
                                   QEMU_AIO_WRITE);
    }
    return paio_co_submit(bs, s->hfile, offset, qiov, bytes, QEMU_AIO_WRITE);
}

static int coroutine_fn raw_co_flush_to_disk(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;

    return paio_co_submit(bs, s->hfile, 0, NULL, 0, QEMU_AIO_FLUSH);
}

static void raw_close(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;

    if (s->aio) {
        win32_aio_detach_aio_context(s->aio, bdrv_get_aio_context(bs));
    }
    CloseHandle(s->hfile);
    if (s->aio) {
        win32_aio_cleanup(s->aio);
        s->aio = NULL;
    }
    if (bs->open_flags & BDRV_O_TEMPORARY) {
        unlink(bs->filename);
    }
}

static int coroutine_fn raw_co_truncate(BlockDriverState *bs, int64_t offset,
                                        bool exact, PreallocMode prealloc,
                                        BdrvRequestFlags flags, Error **errp)
{
    BDRVRawState *s = bs->opaque;
    FILE_END_OF_FILE_INFO info = { .EndOfFile.QuadPart = offset };

    if (prealloc != PREALLOC_MODE_OFF) {
        error_setg(errp, "Unsupported preallocation mode '%s'",
                   PreallocMode_str(prealloc));
        return -ENOTSUP;
    }

    if (!SetFileInformationByHandle(s->hfile, FileEndOfFileInfo,
                                    &info, sizeof(info))) {
        DWORD err = GetLastError();

        error_setg_win32(errp, err, "Could not set end of file");
        return win32_error_to_errno(err);
    }
    return 0;
}

static int64_t coroutine_fn raw_co_getlength(BlockDriverState *bs)
{
    BDRVRawState *s = bs->opaque;
    LARGE_INTEGER l;
    ULARGE_INTEGER available, total, total_free;
    DISK_GEOMETRY_EX dg;
    DWORD count;
    BOOL status;

    switch(s->type) {
    case FTYPE_FILE:
        l.LowPart = GetFileSize(s->hfile, (PDWORD)&l.HighPart);
        if (l.LowPart == 0xffffffffUL && GetLastError() != NO_ERROR)
            return -EIO;
        break;
    case FTYPE_CD:
        if (!GetDiskFreeSpaceEx(s->drive_path, &available, &total, &total_free))
            return -EIO;
        l.QuadPart = total.QuadPart;
        break;
    case FTYPE_HARDDISK:
        status = DeviceIoControl(s->hfile, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
                                 NULL, 0, &dg, sizeof(dg), &count, NULL);
        if (status != 0) {
            l = dg.DiskSize;
        }
        break;
    default:
        return -EIO;
    }
    return l.QuadPart;
}

static int64_t coroutine_fn raw_co_get_allocated_file_size(BlockDriverState *bs)
{
    typedef DWORD (WINAPI * get_compressed_t)(const char *filename,
                                              DWORD * high);
    get_compressed_t get_compressed;
    struct _stati64 st;
    const char *filename = bs->filename;
    /* WinNT support GetCompressedFileSize to determine allocate size */
    get_compressed =
        (get_compressed_t) GetProcAddress(GetModuleHandle("kernel32"),
                                            "GetCompressedFileSizeA");
    if (get_compressed) {
        DWORD high, low;
        low = get_compressed(filename, &high);
        if (low != 0xFFFFFFFFlu || GetLastError() == NO_ERROR) {
            return (((int64_t) high) << 32) + low;
        }
    }

    if (_stati64(filename, &st) < 0) {
        return -1;
    }
    return st.st_size;
}

static int raw_co_create(BlockdevCreateOptions *options, Error **errp)
{
    BlockdevCreateOptionsFile *file_opts;
    int fd;

    assert(options->driver == BLOCKDEV_DRIVER_FILE);
    file_opts = &options->u.file;

    if (file_opts->has_preallocation) {
        error_setg(errp, "Preallocation is not supported on Windows");
        return -EINVAL;
    }
    if (file_opts->has_nocow) {
        error_setg(errp, "nocow is not supported on Windows");
        return -EINVAL;
    }

    fd = qemu_create(file_opts->filename, O_WRONLY | O_TRUNC | O_BINARY,
                     0644, errp);
    if (fd < 0) {
        return -EIO;
    }
    set_sparse(fd);
    ftruncate(fd, file_opts->size);
    qemu_close(fd);

    return 0;
}

static int coroutine_fn GRAPH_RDLOCK
raw_co_create_opts(BlockDriver *drv, const char *filename,
                   QemuOpts *opts, Error **errp)
{
    BlockdevCreateOptions options;
    int64_t total_size = 0;

    strstart(filename, "file:", &filename);

    /* Read out options */
    total_size = ROUND_UP(qemu_opt_get_size_del(opts, BLOCK_OPT_SIZE, 0),
                          BDRV_SECTOR_SIZE);

    options = (BlockdevCreateOptions) {
        .driver     = BLOCKDEV_DRIVER_FILE,
        .u.file     = {
            .filename           = (char *) filename,
            .size               = total_size,
            .has_preallocation  = false,
            .has_nocow          = false,
        },
    };
    return raw_co_create(&options, errp);
}

static int raw_reopen_prepare(BDRVReopenState *state,
                              BlockReopenQueue *queue, Error **errp)
{
    BDRVRawState *s = state->bs->opaque;
    BDRVRawReopenState *rs;
    int access_flags;
    DWORD overlapped;
    int ret;

    if (s->type != FTYPE_FILE) {
        error_setg(errp, "Can only reopen files");
        return -EINVAL;
    }

    rs = g_new0(BDRVRawReopenState, 1);

    /*
     * We do not support changing any options (only flags). By leaving
     * all options in state->options, we tell the generic reopen code
     * that we do not support changing any of them, so it will verify
     * that their values did not change.
     */

    raw_parse_flags(state->flags, s->aio != NULL || s->overlapped_threads,
                    &access_flags, &overlapped);
    rs->hfile = CreateFile(state->bs->filename, access_flags,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, overlapped, NULL);

    if (rs->hfile == INVALID_HANDLE_VALUE) {
        int err = GetLastError();

        error_setg_win32(errp, err, "Could not reopen '%s'",
                         state->bs->filename);
        if (err == ERROR_ACCESS_DENIED) {
            ret = -EACCES;
        } else {
            ret = -EINVAL;
        }
        goto fail;
    }

    rs->needs_alignment = state->flags & BDRV_O_NOCACHE;
    if (rs->needs_alignment) {
        ret = raw_probe_direct_alignment(rs->hfile, state->bs->filename,
                                          &rs->probed_req_align,
                                          &rs->probed_mem_align, errp);
        if (ret < 0) {
            goto fail_handle;
        }
    }

    if (s->aio) {
        ret = win32_aio_attach(s->aio, rs->hfile);
        if (ret < 0) {
            error_setg_win32(errp, GetLastError(), "Could not enable AIO");
            goto fail_handle;
        }
    }

    state->opaque = rs;

    return 0;

fail_handle:
    CloseHandle(rs->hfile);
fail:
    g_free(rs);
    state->opaque = NULL;

    return ret;
}

static void raw_reopen_commit(BDRVReopenState *state)
{
    BDRVRawState *s = state->bs->opaque;
    BDRVRawReopenState *rs = state->opaque;

    assert(rs != NULL);

    CloseHandle(s->hfile);
    s->hfile = rs->hfile;
    s->needs_alignment = rs->needs_alignment;
    s->probed_req_align = rs->probed_req_align;
    s->probed_mem_align = rs->probed_mem_align;

    g_free(rs);
    state->opaque = NULL;
}

static void raw_reopen_abort(BDRVReopenState *state)
{
    BDRVRawReopenState *rs = state->opaque;

    if (!rs) {
        return;
    }

    CloseHandle(rs->hfile);

    g_free(rs);
    state->opaque = NULL;
}

static QemuOptsList raw_create_opts = {
    .name = "raw-create-opts",
    .head = QTAILQ_HEAD_INITIALIZER(raw_create_opts.head),
    .desc = {
        {
            .name = BLOCK_OPT_SIZE,
            .type = QEMU_OPT_SIZE,
            .help = "Virtual disk size"
        },
        { /* end of list */ }
    }
};

BlockDriver bdrv_file = {
    .format_name            = "file",
    .protocol_name          = "file",
    .instance_size          = sizeof(BDRVRawState),
    .bdrv_needs_filename    = true,
    .bdrv_parse_filename    = raw_parse_filename,
    .bdrv_open              = raw_open,
    .bdrv_refresh_limits    = raw_probe_alignment,
    .bdrv_close             = raw_close,
    .bdrv_co_create_opts    = raw_co_create_opts,
    .bdrv_has_zero_init     = bdrv_has_zero_init_1,

    .bdrv_reopen_prepare = raw_reopen_prepare,
    .bdrv_reopen_commit  = raw_reopen_commit,
    .bdrv_reopen_abort   = raw_reopen_abort,

    .bdrv_co_preadv          = raw_co_preadv,
    .bdrv_co_pwritev         = raw_co_pwritev,
    .bdrv_co_flush_to_disk   = raw_co_flush_to_disk,
    .bdrv_co_pdiscard        = raw_co_pdiscard,
    .bdrv_co_pwrite_zeroes   = raw_co_pwrite_zeroes,

    .bdrv_detach_aio_context = raw_detach_aio_context,
    .bdrv_attach_aio_context = raw_attach_aio_context,

    .bdrv_co_truncate   = raw_co_truncate,
    .bdrv_co_getlength  = raw_co_getlength,
    .bdrv_co_get_allocated_file_size
                        = raw_co_get_allocated_file_size,

    .create_opts        = &raw_create_opts,
};

/***********************************************/
/* host device */

static int find_cdrom(char *cdrom_name, int cdrom_name_size)
{
    char drives[256], *pdrv = drives;
    UINT type;

    memset(drives, 0, sizeof(drives));
    GetLogicalDriveStrings(sizeof(drives), drives);
    while(pdrv[0] != '\0') {
        type = GetDriveType(pdrv);
        switch(type) {
        case DRIVE_CDROM:
            snprintf(cdrom_name, cdrom_name_size, "\\\\.\\%c:", pdrv[0]);
            return 0;
            break;
        }
        pdrv += lstrlen(pdrv) + 1;
    }
    return -1;
}

static int find_device_type(BlockDriverState *bs, const char *filename)
{
    BDRVRawState *s = bs->opaque;
    UINT type;
    const char *p;

    if (strstart(filename, "\\\\.\\", &p) ||
        strstart(filename, "//./", &p)) {
        if (stristart(p, "PhysicalDrive", NULL))
            return FTYPE_HARDDISK;
        snprintf(s->drive_path, sizeof(s->drive_path), "%c:\\", p[0]);
        type = GetDriveType(s->drive_path);
        switch (type) {
        case DRIVE_REMOVABLE:
        case DRIVE_FIXED:
            return FTYPE_HARDDISK;
        case DRIVE_CDROM:
            return FTYPE_CD;
        default:
            return FTYPE_FILE;
        }
    } else {
        return FTYPE_FILE;
    }
}

static int hdev_probe_device(const char *filename)
{
    if (strstart(filename, "/dev/cdrom", NULL))
        return 100;
    if (is_windows_drive(filename))
        return 100;
    return 0;
}

static void hdev_parse_filename(const char *filename, QDict *options,
                                Error **errp)
{
    bdrv_parse_filename_strip_prefix(filename, "host_device:", options);
}

static void hdev_refresh_limits(BlockDriverState *bs, Error **errp)
{
    /* XXX Does Windows support AIO on less than 512-byte alignment? */
    bs->bl.request_alignment = 512;
    bs->bl.has_variable_length = true;
}

static int hdev_open(BlockDriverState *bs, QDict *options, int flags,
                     Error **errp)
{
    BDRVRawState *s = bs->opaque;
    int access_flags, create_flags;
    int ret = 0;
    DWORD overlapped;
    char device_name[64];

    Error *local_err = NULL;
    const char *filename;
    bool use_aio;

    QemuOpts *opts = qemu_opts_create(&raw_runtime_opts, NULL, 0,
                                      &error_abort);
    if (!qemu_opts_absorb_qdict(opts, options, errp)) {
        ret = -EINVAL;
        goto done;
    }

    filename = qemu_opt_get(opts, "filename");

    use_aio = get_aio_option(opts, flags, &local_err);
    if (!local_err && use_aio) {
        error_setg(&local_err, "AIO is not supported on Windows host devices");
    }
    if (local_err) {
        error_propagate(errp, local_err);
        ret = -EINVAL;
        goto done;
    }

    if (strstart(filename, "/dev/cdrom", NULL)) {
        if (find_cdrom(device_name, sizeof(device_name)) < 0) {
            error_setg(errp, "Could not open CD-ROM drive");
            ret = -ENOENT;
            goto done;
        }
        filename = device_name;
    } else {
        /* transform drive letters into device name */
        if (((filename[0] >= 'a' && filename[0] <= 'z') ||
             (filename[0] >= 'A' && filename[0] <= 'Z')) &&
            filename[1] == ':' && filename[2] == '\0') {
            snprintf(device_name, sizeof(device_name), "\\\\.\\%c:", filename[0]);
            filename = device_name;
        }
    }
    s->type = find_device_type(bs, filename);

    raw_parse_flags(flags, use_aio, &access_flags, &overlapped);

    create_flags = OPEN_EXISTING;

    s->hfile = CreateFile(filename, access_flags,
                          FILE_SHARE_READ, NULL,
                          create_flags, overlapped, NULL);
    if (s->hfile == INVALID_HANDLE_VALUE) {
        int err = GetLastError();

        if (err == ERROR_ACCESS_DENIED) {
            ret = -EACCES;
        } else {
            ret = -EINVAL;
        }
        error_setg_win32(errp, err, "Could not open device");
        goto done;
    }

done:
    qemu_opts_del(opts);
    return ret;
}

static BlockDriver bdrv_host_device = {
    .format_name            = "host_device",
    .protocol_name          = "host_device",
    .instance_size          = sizeof(BDRVRawState),
    .bdrv_needs_filename    = true,
    .bdrv_parse_filename    = hdev_parse_filename,
    .bdrv_probe_device      = hdev_probe_device,
    .bdrv_open              = hdev_open,
    .bdrv_close             = raw_close,
    .bdrv_refresh_limits    = hdev_refresh_limits,

    .bdrv_co_preadv          = raw_co_preadv,
    .bdrv_co_pwritev         = raw_co_pwritev,
    .bdrv_co_flush_to_disk   = raw_co_flush_to_disk,

    .bdrv_detach_aio_context = raw_detach_aio_context,
    .bdrv_attach_aio_context = raw_attach_aio_context,

    .bdrv_co_getlength                = raw_co_getlength,
    .bdrv_co_get_allocated_file_size  = raw_co_get_allocated_file_size,
};

static void bdrv_file_init(void)
{
    bdrv_register(&bdrv_file);
    bdrv_register(&bdrv_host_device);
}

block_init(bdrv_file_init);
