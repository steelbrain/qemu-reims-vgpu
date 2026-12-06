/*
 * QEMU I/O channels files driver
 *
 * Copyright (c) 2015 Red Hat, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "qemu/osdep.h"
#include "io/channel-file.h"
#include "io/channel-util.h"
#include "io/channel-watch.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/sockets.h"
#include "trace.h"
#ifdef WIN32
#include <winioctl.h>
#endif

QIOChannelFile *
qio_channel_file_new_fd(int fd)
{
    QIOChannelFile *ioc;

    if (fd <= STDERR_FILENO) {
        warn_report("potential bug: creating a channel from stdio fd %d; "
                    "the fd will be closed when the channel is destroyed", fd);
    }

    ioc = QIO_CHANNEL_FILE(object_new(TYPE_QIO_CHANNEL_FILE));

    ioc->fd = fd;

    if (lseek(fd, 0, SEEK_CUR) != (int64_t)-1) {
        qio_channel_set_feature(QIO_CHANNEL(ioc), QIO_CHANNEL_FEATURE_SEEKABLE);
    }

    trace_qio_channel_file_new_fd(ioc, fd);

    return ioc;
}

QIOChannelFile *
qio_channel_file_new_dupfd(int fd, Error **errp)
{
    int newfd = dup(fd);

    if (newfd < 0) {
        error_setg_errno(errp, errno, "Could not dup FD %d", fd);
        return NULL;
    }

    return qio_channel_file_new_fd(newfd);
}

QIOChannelFile *
qio_channel_file_new_path(const char *path,
                          int flags,
                          mode_t mode,
                          Error **errp)
{
    QIOChannelFile *ioc;

    ioc = QIO_CHANNEL_FILE(object_new(TYPE_QIO_CHANNEL_FILE));

#ifdef O_BINARY
    flags |= O_BINARY;
#endif
    if (flags & O_CREAT) {
        ioc->fd = qemu_create(path, flags & ~O_CREAT, mode, errp);
    } else {
        ioc->fd = qemu_open(path, flags, errp);
    }
    if (ioc->fd < 0) {
        object_unref(OBJECT(ioc));
        return NULL;
    }

    if (lseek(ioc->fd, 0, SEEK_CUR) != (int64_t)-1) {
        qio_channel_set_feature(QIO_CHANNEL(ioc), QIO_CHANNEL_FEATURE_SEEKABLE);
    }
#ifdef WIN32
    if (flags & O_CREAT) {
        HANDLE h = (HANDLE)_get_osfhandle(ioc->fd);
        if (h != INVALID_HANDLE_VALUE && GetFileType(h) == FILE_TYPE_DISK) {
            DWORD br = 0;
            DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &br, NULL);
        }
    }
#endif

    trace_qio_channel_file_new_path(ioc, path, flags, mode, ioc->fd);

    return ioc;
}

QIOChannelFile *
qio_channel_file_new_path_direct(const char *path,
                                 int flags,
                                 mode_t mode,
                                 Error **errp)
{
#ifdef O_DIRECT
    return qio_channel_file_new_path(path, flags | O_DIRECT, mode, errp);
#elif defined(WIN32)
    QIOChannelFile *ioc;
    g_autofree gunichar2 *wpath = NULL;
    DWORD access = 0;
    DWORD disp = (flags & O_CREAT) ? OPEN_ALWAYS : OPEN_EXISTING;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    int accmode = flags & O_ACCMODE;
    int crt_flags = _O_BINARY;
    HANDLE h;
    int fd;

    if (accmode == O_RDONLY) {
        access = GENERIC_READ;
        crt_flags |= _O_RDONLY;
    } else if (accmode == O_WRONLY) {
        access = GENERIC_WRITE;
    } else {
        access = GENERIC_READ | GENERIC_WRITE;
    }

    wpath = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
    if (!wpath) {
        error_setg(errp, "Invalid UTF-8 path for direct I/O: %s", path);
        return NULL;
    }

    h = CreateFileW((LPCWSTR)wpath, access, share, NULL, disp,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        error_setg_win32(errp, GetLastError(),
                         "Unable to open '%s' with direct I/O", path);
        return NULL;
    }

    if ((flags & O_CREAT) && GetFileType(h) == FILE_TYPE_DISK) {
        DWORD br = 0;
        DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &br, NULL);
    }

    fd = _open_osfhandle((intptr_t)h, crt_flags);
    if (fd < 0) {
        CloseHandle(h);
        error_setg_errno(errp, errno,
                         "Unable to wrap direct I/O handle for '%s'", path);
        return NULL;
    }

    ioc = QIO_CHANNEL_FILE(object_new(TYPE_QIO_CHANNEL_FILE));
    ioc->fd = fd;
    ioc->direct_io = true;
    if (lseek(ioc->fd, 0, SEEK_CUR) != (int64_t)-1) {
        qio_channel_set_feature(QIO_CHANNEL(ioc), QIO_CHANNEL_FEATURE_SEEKABLE);
    }
    trace_qio_channel_file_new_path(ioc, path, flags, mode, ioc->fd);
    return ioc;
#else
    error_setg(errp, "Direct I/O is not supported on this platform");
    return NULL;
#endif
}


static void qio_channel_file_init(Object *obj)
{
    QIOChannelFile *ioc = QIO_CHANNEL_FILE(obj);
    ioc->fd = -1;
}

static void qio_channel_file_finalize(Object *obj)
{
    QIOChannelFile *ioc = QIO_CHANNEL_FILE(obj);
    if (ioc->fd != -1) {
        qemu_close(ioc->fd);
        ioc->fd = -1;
    }
}


static ssize_t qio_channel_file_readv(QIOChannel *ioc,
                                      const struct iovec *iov,
                                      size_t niov,
                                      int **fds,
                                      size_t *nfds,
                                      int flags,
                                      Error **errp)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    ssize_t ret;

 retry:
    ret = readv(fioc->fd, iov, niov);
    if (ret < 0) {
        if (errno == EAGAIN) {
            return QIO_CHANNEL_ERR_BLOCK;
        }
        if (errno == EINTR) {
            goto retry;
        }

        error_setg_errno(errp, errno,
                         "Unable to read from file");
        return -1;
    }

    return ret;
}

static ssize_t qio_channel_file_writev(QIOChannel *ioc,
                                       const struct iovec *iov,
                                       size_t niov,
                                       int *fds,
                                       size_t nfds,
                                       int flags,
                                       Error **errp)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    ssize_t ret;

 retry:
    ret = writev(fioc->fd, iov, niov);
    if (ret <= 0) {
        if (errno == EAGAIN) {
            return QIO_CHANNEL_ERR_BLOCK;
        }
        if (errno == EINTR) {
            goto retry;
        }
        error_setg_errno(errp, errno,
                         "Unable to write to file");
        return -1;
    }
    return ret;
}

#ifdef CONFIG_PREADV
static ssize_t qio_channel_file_preadv(QIOChannel *ioc,
                                       const struct iovec *iov,
                                       size_t niov,
                                       int64_t offset,
                                       Error **errp)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    ssize_t ret;

 retry:
    ret = preadv(fioc->fd, iov, niov, offset);
    if (ret < 0) {
        if (errno == EAGAIN) {
            return QIO_CHANNEL_ERR_BLOCK;
        }
        if (errno == EINTR) {
            goto retry;
        }

        error_setg_errno(errp, errno, "Unable to read from file");
        return -1;
    }

    return ret;
}

static ssize_t qio_channel_file_pwritev(QIOChannel *ioc,
                                        const struct iovec *iov,
                                        size_t niov,
                                        int64_t offset,
                                        Error **errp)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    ssize_t ret;

 retry:
    ret = pwritev(fioc->fd, iov, niov, offset);
    if (ret <= 0) {
        if (errno == EAGAIN) {
            return QIO_CHANNEL_ERR_BLOCK;
        }
        if (errno == EINTR) {
            goto retry;
        }
        error_setg_errno(errp, errno, "Unable to write to file");
        return -1;
    }
    return ret;
}
#elif defined(WIN32)
static ssize_t qio_channel_file_prw_win32(QIOChannel *ioc,
                                          const struct iovec *iov,
                                          size_t niov,
                                          int64_t offset,
                                          bool is_write,
                                          Error **errp)
{
    static const size_t max_chunk = 16U * 1024U * 1024U;
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    HANDLE h = (HANDLE)_get_osfhandle(fioc->fd);
    LARGE_INTEGER zero = { .QuadPart = 0 };
    LARGE_INTEGER saved = { .QuadPart = 0 };
    bool have_saved = false;
    uint64_t cur;
    ssize_t total = 0;
    ssize_t ret = -1;
    size_t i = 0;

    if (offset < 0) {
        error_setg_errno(errp, EINVAL, "Invalid negative offset for %s",
                         is_write ? "pwritev" : "preadv");
        return -1;
    }
    if (h == INVALID_HANDLE_VALUE) {
        error_setg_errno(errp, EBADF, "Invalid file handle for %s",
                         is_write ? "pwritev" : "preadv");
        return -1;
    }

    cur = (uint64_t)offset;
    have_saved = SetFilePointerEx(h, zero, &saved, FILE_CURRENT);

    while (i < niov) {
        uint8_t *base = (uint8_t *)iov[i].iov_base;
        size_t run = iov[i].iov_len;
        size_t j = i + 1;

        while (j < niov && (uint8_t *)iov[j].iov_base == base + run &&
               run < max_chunk && iov[j].iov_len <= max_chunk - run) {
            run += iov[j].iov_len;
            j++;
        }
        if (run == 0) {
            i = j;
            continue;
        }

        size_t done = 0;
        while (done < run) {
            DWORD chunk = (DWORD)MIN(run - done, max_chunk);
            DWORD xfer = 0;
            OVERLAPPED ov;
            BOOL ok;

            memset(&ov, 0, sizeof(ov));
            ov.Offset = (DWORD)(cur & 0xFFFFFFFFULL);
            ov.OffsetHigh = (DWORD)(cur >> 32);
            if (is_write) {
                ok = WriteFile(h, base + done, chunk, &xfer, &ov);
            } else {
                ok = ReadFile(h, base + done, chunk, &xfer, &ov);
            }
            if (!ok) {
                DWORD err = GetLastError();
                const char *msg = is_write ? "Unable to pwritev to file"
                                           : "Unable to preadv from file";

                if (!is_write && err == ERROR_HANDLE_EOF) {
                    ret = total;
                    goto out;
                }
                /*
                 * A volume can accept the handle and reject an unbuffered
                 * write. Keep this distinct from disk or media failures
                 * so the caller can retry with buffering.
                 */
                if (is_write && fioc->direct_io &&
                    (err == ERROR_INVALID_PARAMETER ||
                     err == ERROR_INVALID_FUNCTION ||
                     err == ERROR_NOT_SUPPORTED)) {
                    msg = "Unable to pwritev to file with direct I/O";
                }
                error_setg_win32(errp, err, "%s", msg);
                goto out;
            }
            if (xfer == 0) {
                if (!is_write || total > 0) {
                    ret = total;
                    goto out;
                }
                error_setg_errno(errp, EIO, "pwritev made no progress");
                goto out;
            }
            done += xfer;
            cur += xfer;
            total += xfer;
            if (is_write && xfer < chunk) {
                /* Preserve short-write semantics for caller retry/error handling. */
                ret = total;
                goto out;
            }
        }
        i = j;
    }

    ret = total;
out:
    if (have_saved) {
        SetFilePointerEx(h, saved, NULL, FILE_BEGIN);
    }
    return ret;
}

static ssize_t qio_channel_file_preadv(QIOChannel *ioc,
                                       const struct iovec *iov,
                                       size_t niov,
                                       int64_t offset,
                                       Error **errp)
{
    return qio_channel_file_prw_win32(ioc, iov, niov, offset, false, errp);
}

static ssize_t qio_channel_file_pwritev(QIOChannel *ioc,
                                        const struct iovec *iov,
                                        size_t niov,
                                        int64_t offset,
                                        Error **errp)
{
    return qio_channel_file_prw_win32(ioc, iov, niov, offset, true, errp);
}
#endif /* CONFIG_PREADV || WIN32 */

static int qio_channel_file_set_blocking(QIOChannel *ioc,
                                         bool enabled,
                                         Error **errp)
{
#ifdef WIN32
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    if (enabled ||
        GetFileType((HANDLE)_get_osfhandle(fioc->fd)) == FILE_TYPE_DISK) {
        return 0;
    }
    error_setg_errno(errp, errno, "Failed to set FD nonblocking");
    return -1;
#else
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);

    if (!qemu_set_blocking(fioc->fd, enabled, errp)) {
        return -1;
    }
    return 0;
#endif
}


static int64_t qio_channel_file_seek(QIOChannel *ioc,
                                   int64_t offset,
                                   int whence,
                                   Error **errp)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    int64_t ret;

#ifdef WIN32
    ret = (int64_t)_lseeki64(fioc->fd, (int64_t)offset, whence);
#else
    ret = lseek(fioc->fd, offset, whence);
#endif
    if (ret == (int64_t)-1) {
        error_setg_errno(errp, errno,
                         "Unable to seek to offset %lld whence %d in file",
                         (long long int)offset, whence);
        return -1;
    }
    return ret;
}


static int qio_channel_file_close(QIOChannel *ioc,
                                  Error **errp)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);

    int ret = qemu_close(fioc->fd);
    /*
     * Set fioc->fd to -1, to prevent qio_channel_file_finalize() from
     * closing it again.
     *
     * POSIX.1-2024 specifies that the fd is closed even when close()
     * returns an error, except when the error is EINTR.  The systems that
     * QEMU supports however violate the standard and always close the fd,
     * even when returning EINTR.  If the fd was actually closed, we must not
     * try to close it a second time as we could accidentally close someone
     * else's fd. 
     */
    fioc->fd = -1;
    if (ret < 0) {
        error_setg_errno(errp, errno,
                         "Got an error while closing file");
        return -1;
    }
    return 0;
}


static void qio_channel_file_set_aio_fd_handler(QIOChannel *ioc,
                                                AioContext *read_ctx,
                                                IOHandler *io_read,
                                                AioContext *write_ctx,
                                                IOHandler *io_write,
                                                void *opaque)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);

    qio_channel_util_set_aio_fd_handler(fioc->fd, read_ctx, io_read,
                                        fioc->fd, write_ctx, io_write,
                                        opaque);
}

static GSource *qio_channel_file_create_watch(QIOChannel *ioc,
                                              GIOCondition condition)
{
    QIOChannelFile *fioc = QIO_CHANNEL_FILE(ioc);
    return qio_channel_create_fd_watch(ioc,
                                       fioc->fd,
                                       condition);
}

static void qio_channel_file_class_init(ObjectClass *klass,
                                        const void *class_data G_GNUC_UNUSED)
{
    QIOChannelClass *ioc_klass = QIO_CHANNEL_CLASS(klass);

    ioc_klass->io_writev = qio_channel_file_writev;
    ioc_klass->io_readv = qio_channel_file_readv;
    ioc_klass->io_set_blocking = qio_channel_file_set_blocking;
#if defined(CONFIG_PREADV) || defined(WIN32)
    ioc_klass->io_pwritev = qio_channel_file_pwritev;
    ioc_klass->io_preadv = qio_channel_file_preadv;
#endif
    ioc_klass->io_seek = qio_channel_file_seek;
    ioc_klass->io_close = qio_channel_file_close;
    ioc_klass->io_create_watch = qio_channel_file_create_watch;
    ioc_klass->io_set_aio_fd_handler = qio_channel_file_set_aio_fd_handler;
}

static const TypeInfo qio_channel_file_info = {
    .parent = TYPE_QIO_CHANNEL,
    .name = TYPE_QIO_CHANNEL_FILE,
    .instance_size = sizeof(QIOChannelFile),
    .instance_init = qio_channel_file_init,
    .instance_finalize = qio_channel_file_finalize,
    .class_init = qio_channel_file_class_init,
};

static void qio_channel_file_register_types(void)
{
    type_register_static(&qio_channel_file_info);
}

type_init(qio_channel_file_register_types);
