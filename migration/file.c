/*
 * Copyright (c) 2021-2023 Oracle and/or its affiliates.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "system/ramblock.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "channel.h"
#include "file.h"
#include "migration.h"
#include "io/channel-file.h"
#include "io/channel-socket.h"
#include "io/channel-util.h"
#include "multifd.h"
#include "options.h"
#include "trace.h"

#define OFFSET_OPTION ",offset="

static struct FileOutgoingArgs {
    char *fname;
} outgoing_args;

/* Remove the offset option from @filespec and return it in @offsetp. */

int file_parse_offset(char *filespec, uint64_t *offsetp, Error **errp)
{
    char *option = strstr(filespec, OFFSET_OPTION);
    int ret;

    if (option) {
        *option = 0;
        option += sizeof(OFFSET_OPTION) - 1;
        ret = qemu_strtosz(option, NULL, offsetp);
        if (ret) {
            error_setg_errno(errp, -ret, "file URI has bad offset %s", option);
            return -1;
        }
    }
    return 0;
}

void file_cleanup_outgoing_migration(void)
{
    g_free(outgoing_args.fname);
    outgoing_args.fname = NULL;
}

static QIOChannelFile *file_open_channel(const char *path, int flags,
                                         bool direct_io, Error **errp)
{
    if (direct_io) {
        /*
         * Enable direct I/O for the secondary channels. These are used
         * for sending/receiving ram pages and I/O is aligned to page size.
         */
        return qio_channel_file_new_path_direct(path, flags, 0, errp);
    }
    return qio_channel_file_new_path(path, flags, 0, errp);
}

bool file_send_channel_create(gpointer opaque, Error **errp)
{
    QIOChannelFile *ioc;
    int flags = O_WRONLY;
    bool ret = true;

    ioc = file_open_channel(outgoing_args.fname, flags, migrate_direct_io(), errp);
    if (!ioc) {
        ret = false;
        goto out;
    }

    multifd_channel_connect(opaque, QIO_CHANNEL(ioc));

out:
    /*
     * File channel creation is synchronous. However posting this
     * semaphore here is simpler than adding a special case.
     */
    multifd_send_channel_created();

    return ret;
}

QIOChannel *file_connect_outgoing(MigrationState *s,
                                  FileMigrationArgs *file_args, Error **errp)
{
    QIOChannelFile *fioc = NULL;
    g_autofree char *filename = g_strdup(file_args->filename);
    uint64_t offset = file_args->offset;
    QIOChannel *ioc = NULL;

    trace_migration_file_outgoing(filename);

    fioc = qio_channel_file_new_path(filename, O_CREAT | O_WRONLY, 0600, errp);
    if (!fioc) {
        goto out;
    }

#ifdef WIN32
    if (_chsize_s(fioc->fd, (int64_t)offset) != 0) {
#else
    if (ftruncate(fioc->fd, offset)) {
#endif
        error_setg_errno(errp, errno,
                         "failed to truncate migration file to offset %" PRIx64,
                         offset);
        object_unref(OBJECT(fioc));
        goto out;
    }

    outgoing_args.fname = g_strdup(filename);

    ioc = QIO_CHANNEL(fioc);
    if (offset && qio_channel_io_seek(ioc, offset, SEEK_SET, errp) < 0) {
        object_unref(OBJECT(fioc));
        ioc = NULL;
        goto out;
    }
    qio_channel_set_name(ioc, "migration-file-outgoing");
out:
    return ioc;
}

static gboolean file_accept_incoming_migration(QIOChannel *ioc,
                                               GIOCondition condition,
                                               gpointer opaque)
{
    migration_channel_process_incoming(ioc);
    object_unref(OBJECT(ioc));
    return G_SOURCE_REMOVE;
}

static void file_create_incoming_channels(QIOChannel *ioc, char *filename,
                                          Error **errp)
{
    int i, channels = 1;
    g_autofree QIOChannel **iocs = NULL;
    int flags = O_RDONLY;

    bool direct_io = false;

    if (migrate_multifd()) {
        channels += migrate_multifd_channels();
        direct_io = migrate_direct_io();
    }

    iocs = g_new0(QIOChannel *, channels);
    iocs[0] = ioc;

    for (i = 1; i < channels; i++) {
        QIOChannelFile *fioc = file_open_channel(filename, flags, direct_io, errp);

        if (!fioc) {
            while (i) {
                object_unref(iocs[--i]);
            }
            return;
        }

        iocs[i] = QIO_CHANNEL(fioc);
    }

    for (i = 0; i < channels; i++) {
        qio_channel_set_name(iocs[i], "migration-file-incoming");
        qio_channel_add_watch_full(iocs[i], G_IO_IN,
                                   file_accept_incoming_migration,
                                   NULL, NULL,
                                   g_main_context_get_thread_default());
    }
}

void file_connect_incoming(FileMigrationArgs *file_args, Error **errp)
{
    g_autofree char *filename = g_strdup(file_args->filename);
    QIOChannelFile *fioc = NULL;
    uint64_t offset = file_args->offset;

    trace_migration_file_incoming(filename);

    fioc = qio_channel_file_new_path(filename, O_RDONLY, 0, errp);
    if (!fioc) {
        return;
    }

    if (offset &&
        qio_channel_io_seek(QIO_CHANNEL(fioc), offset, SEEK_SET, errp) < 0) {
        object_unref(OBJECT(fioc));
        return;
    }

    file_create_incoming_channels(QIO_CHANNEL(fioc), filename, errp);
}

#ifdef WIN32
/*
 * NTFS sparse files allocate in 64 KiB compression units. Coalescing a
 * contiguous multifd packet's non-zero pages into one 64 KiB-aligned write
 * within the packet's exclusive [pkt_min, pkt_max) span eliminates tiny
 * unaligned sparse writes without overlapping any other multifd thread or
 * changing the mapped-ram file format or file_bmap.
 */
static int file_write_ramblock_win32_coalesced(QIOChannel *ioc,
                                               int niov,
                                               MultiFDPages_t *pages,
                                               Error **errp)
{
    RAMBlock *block = pages->block;
    size_t page_size = multifd_ram_page_size();
    uint32_t total = pages->num;
    uint32_t norm_n = (uint32_t)niov;
    ram_addr_t pkt_min, pkt_max, norm_min, norm_max;

    if (niov <= 0 || total == 0 || norm_n != pages->normal_num ||
        norm_n > total || page_size == 0 || block->used_length < page_size) {
        return 1;
    }

    /* Verify strict ascending order within normal and zero partitions. */
    for (uint32_t k = 1; k < norm_n; k++) {
        if (pages->offset[k] <= pages->offset[k - 1]) {
            return 1;
        }
    }
    for (uint32_t k = norm_n + 1; k < total; k++) {
        if (pages->offset[k] <= pages->offset[k - 1]) {
            return 1;
        }
    }

    if (pages->offset[norm_n - 1] > block->used_length - page_size) {
        return 1;
    }
    norm_min = pages->offset[0];
    norm_max = pages->offset[norm_n - 1] + page_size;
    pkt_min = norm_min;
    pkt_max = norm_max;
    if (norm_n < total) {
        if (pages->offset[total - 1] > block->used_length - page_size) {
            return 1;
        }
        if (pages->offset[norm_n] < pkt_min) {
            pkt_min = pages->offset[norm_n];
        }
        if (pages->offset[total - 1] + page_size > pkt_max) {
            pkt_max = pages->offset[total - 1] + page_size;
        }
    }

    if ((pkt_max - pkt_min) != (ram_addr_t)total * page_size) {
        return 1;
    }

    const ram_addr_t unit = 64 * 1024;
    ram_addr_t start = QEMU_ALIGN_DOWN(norm_min, unit);
    ram_addr_t end = QEMU_ALIGN_UP(norm_max, unit);
    if (start < pkt_min) {
        start = pkt_min;
    }
    if (end > pkt_max) {
        end = pkt_max;
    }

    struct iovec single = {
        .iov_base = block->host + start,
        .iov_len = end - start,
    };
    return qio_channel_pwritev_all(ioc, &single, 1,
                                   block->pages_offset + start, errp);
}
#endif

int file_write_ramblock_iov(QIOChannel *ioc, const struct iovec *iov,
                            int niov, MultiFDPages_t *pages, Error **errp)
{
    int ret = 0;
    int i, slice_idx, slice_num;
    uintptr_t base, next, offset;
    size_t len;
    RAMBlock *block = pages->block;

#ifdef WIN32
    if (niov > 0) {
        int cret = file_write_ramblock_win32_coalesced(ioc, niov, pages, errp);
        if (cret <= 0) {
            return cret;
        }
    }
#endif

    slice_idx = 0;
    slice_num = 1;

    /*
     * If the iov array doesn't have contiguous elements, we need to
     * split it in slices because we only have one file offset for the
     * whole iov. Do this here so callers don't need to break the iov
     * array themselves.
     */
    for (i = 0; i < niov; i++, slice_num++) {
        base = (uintptr_t) iov[i].iov_base;

        if (i != niov - 1) {
            len = iov[i].iov_len;
            next = (uintptr_t) iov[i + 1].iov_base;

            if (base + len == next) {
                continue;
            }
        }

        /*
         * Use the offset of the first element of the segment that
         * we're sending.
         */
        offset = (uintptr_t) iov[slice_idx].iov_base - (uintptr_t) block->host;
        if (offset >= block->used_length) {
            error_setg(errp, "offset %" PRIxPTR
                       "outside of ramblock %s range", offset, block->idstr);
            ret = -1;
            break;
        }

        ret = qio_channel_pwritev_all(ioc, &iov[slice_idx], slice_num,
                                      block->pages_offset + offset, errp);
        if (ret < 0) {
            break;
        }

        slice_idx += slice_num;
        slice_num = 0;
    }

    return ret;
}

int multifd_file_recv_data(MultiFDRecvParams *p, Error **errp)
{
    ERRP_GUARD();
    MultiFDRecvData *data = p->data;
    int ret;

    ret = qio_channel_pread_all(p->c, (char *) data->opaque,
                                data->size, data->file_offset, errp);
    if (ret != 0) {
        error_prepend(errp,
                      "multifd recv (%u): ",
                      p->id);
        return -1;
    }

    return 0;
}
