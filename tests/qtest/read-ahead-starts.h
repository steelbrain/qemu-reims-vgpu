/*
 * What the tests of the disks' read-ahead share (hw/block/read-ahead.h)
 *
 * A test starts QEMUs one after the other on a disk that is a file, with the
 * list and QEMU's messages beside it, and x-read-ahead-seconds=1. What the
 * device says when the guest's first second is over tells what was read ahead
 * and what the guest read.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TESTS_READ_AHEAD_STARTS_H
#define TESTS_READ_AHEAD_STARTS_H

/* The list. On Windows only GLib's functions find a file with such a name */
#define READ_AHEAD_LIST "list-\303\274-\345\210\227"

typedef struct Start {
    unsigned ahead;     /* MiB */
    unsigned reads;
    unsigned listed;
    unsigned saved;     /* MiB */
    bool stays;         /* the list */
    bool said;
} Start;

static inline char *read_ahead_dir(void)
{
    char *dir = g_dir_make_tmp("read-ahead-XXXXXX", NULL);

    g_assert_nonnull(dir);
    return dir;
}

static inline void read_ahead_dir_end(char *dir)
{
    const char *files[] = { "disk", READ_AHEAD_LIST, "log" };

    for (int i = 0; i < G_N_ELEMENTS(files); i++) {
        g_autofree char *path = g_strdup_printf("%s/%s", dir, files[i]);

        unlink(path);
    }
    /* Nothing else was left there */
    g_assert_cmpint(rmdir(dir), ==, 0);
    g_free(dir);
}

/* The disk's path, for a disk of @mib MiB */
static inline char *read_ahead_disk(const char *dir, unsigned mib)
{
    char *disk = g_strdup_printf("%s/disk", dir);
    int fd = open(disk, O_RDWR | O_CREAT, 0600);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, (off_t)mib << 20), ==, 0);
    close(fd);
    return disk;
}

/*
 * With a page cache it says something, once the new list is in its file, for
 * which a busy host's disk takes its time; without one, where @cache is a
 * drive's options, it says nothing.
 */
static inline Start read_ahead_said(const char *dir, const char *cache)
{
    g_autofree char *log = g_strdup_printf("%s/log", dir);
    g_autofree char *text = NULL;
    int most = strstr(cache, "cache=none") ? 3 : 60;
    gint64 begin = g_get_monotonic_time();
    const char *said = NULL;
    Start start = {};

    while (!said && g_get_monotonic_time() - begin < most * G_USEC_PER_SEC) {
        g_usleep(20 * 1000);
        g_free(text);
        g_assert_true(g_file_get_contents(log, &text, NULL, NULL));
        said = strstr(text, "read-ahead: ");
        said = said && strchr(said, '\n') ? said : NULL;
    }
    if (said) {
        int n = sscanf(said, "read-ahead: %u MiB in %*f s; of the guest's %u "
                       "reads in its first 1 s %u were in the list; the first "
                       "came after %*f s; the new one has %u MiB",
                       &start.ahead, &start.reads, &start.listed, &start.saved);

        start.said = true;
        start.stays = strstr(said, "the list stays as it is");
        g_assert_cmpint(n, ==, start.stays ? 3 : 4);
    }
    return start;
}

/* 32 pieces of 64 KiB, 1 MiB apart from the disk's end down, and one again */
static inline const int *far_reads(void)
{
    static int reads[34];

    for (int i = 0; i < 32; i++) {
        reads[i] = (63 - i) * 1024;
    }
    reads[32] = reads[0] + 4;
    reads[33] = -1;
    return reads;
}

#endif
