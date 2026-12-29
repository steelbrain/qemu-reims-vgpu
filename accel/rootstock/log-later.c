/*
 * Lines of the log that nobody waits for.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/lockable.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "log-later.h"

/* The most that waits to be printed, in bytes: a line more, at the most */
#define LINES_LEN (256 * KiB)

static QemuMutex lock;          /* of all below */
static QemuCond cond;
static GString *lines;          /* those that the thread is to print */
static unsigned int lost;       /* from before these, for want of room */
static bool busy;               /* the thread is printing some */
/* Atomic: `lines` or `busy`, for a signal's handler */
static bool pending;

static void *print_lines(void *arg)
{
    GString *now = g_string_new(NULL);

    qemu_mutex_lock(&lock);
    for (;;) {
        while (!lines->len) {
            busy = false;
            qatomic_set(&pending, false);
            qemu_cond_broadcast(&cond);
            qemu_cond_wait(&cond, &lock);
        }
        busy = true;
        if (lost) {
            g_string_append_printf(now, "%u lines of the log are lost here, as "
                                   "they came faster than they could be "
                                   "printed\n", lost);
            lost = 0;
        }
        g_string_append_len(now, lines->str, lines->len);
        g_string_truncate(lines, 0);
        qemu_mutex_unlock(&lock);
        /* Not by stdio, whose lock on stderr others would wait for. */
        if (qemu_write_full(STDERR_FILENO, now->str, now->len) < 0) {
            /* There is no other place to say it. */
        }
        g_string_truncate(now, 0);
        qemu_mutex_lock(&lock);
    }
    return NULL;
}

#ifndef _WIN32
/*
 * QEMU has crashed. What it last said tells most, so the thread, which nothing
 * has stopped yet, gets time to print it. Where the crash was amid the lock,
 * it can't, and the lines are printed from here.
 */
static void crashed(int signal)
{
    const struct timespec some = { .tv_nsec = 10 * SCALE_MS };

    for (int i = 0; i < 300 && qatomic_read(&pending); i++) {
        nanosleep(&some, NULL);
    }
    if (qatomic_read(&pending) &&
        write(STDERR_FILENO, lines->str, lines->len) < 0) {
        /* There is no other place to say it. */
    }
    /* Its default action again, which follows as this returns. */
    raise(signal);
}

static void catch_crashes(void)
{
    static const int signals[] = { SIGSEGV, SIGABRT, SIGILL, SIGFPE };
    struct sigaction ours = { .sa_handler = crashed, .sa_flags = SA_RESETHAND };

    sigemptyset(&ours.sa_mask);
    for (int i = 0; i < ARRAY_SIZE(signals); i++) {
        struct sigaction old;

        if (!sigaction(signals[i], NULL, &old) && old.sa_handler == SIG_DFL) {
            sigaction(signals[i], &ours, NULL);
        }
    }
}

#else
static void catch_crashes(void)
{
    /* Windows ends a program without a signal. */
}
#endif

static void start(void)
{
    static gsize started;
    QemuThread thread;

    if (g_once_init_enter(&started)) {
        qemu_mutex_init(&lock);
        qemu_cond_init(&cond);
        lines = g_string_new(NULL);
        qemu_thread_create(&thread, "log-later", print_lines, NULL,
                           QEMU_THREAD_DETACHED);
        atexit(log_later_finish);
        catch_crashes();
        g_once_init_leave(&started, 1);
    }
}

/* Makes room in `lines`: the last lines before an end say the most. */
static void lose_lines(void)
{
    const char *all = lines->str, *p = all;

    while (p - all < LINES_LEN / 4) {
        p = strchr(p, '\n') + 1;
        lost++;
    }
    g_string_erase(lines, 0, p - all);
}

void log_later(const char *fmt, ...)
{
    va_list ap;

    start();
    QEMU_LOCK_GUARD(&lock);
    if (lines->len > LINES_LEN) {
        lose_lines();
    }
    if (message_with_timestamp) {
        g_autofree char *now = real_time_iso8601();

        g_string_append_printf(lines, "%s ", now);
    }
    va_start(ap, fmt);
    g_string_append_vprintf(lines, fmt, ap);
    va_end(ap);
    g_string_append_c(lines, '\n');
    qatomic_set(&pending, true);
    qemu_cond_broadcast(&cond);
}

void log_later_finish(void)
{
    start();
    QEMU_LOCK_GUARD(&lock);
    while (lines->len || busy) {
        qemu_cond_wait(&cond, &lock);
    }
}
