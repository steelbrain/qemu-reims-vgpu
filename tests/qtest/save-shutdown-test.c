/*
 * A shutdown asked for while a VM is saved: QEMU's exit would drop the save,
 * and what the guest had not written to its disk with it, so the shutdown
 * waits for the save's end. The close of the reims-graphics device's own
 * window, which QEMU ignores meanwhile, is not held here: it comes from the
 * library, with a window and a GPU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

/* A VM whose save has begun, into a pipe that takes it only as drain() runs */
static QTestState *begin_save(int *from)
{
    QTestState *s = qtest_init("-nodefaults -m 16");
    int fds[2];

    g_assert_true(g_unix_open_pipe(fds, FD_CLOEXEC, NULL));
    qtest_qmp_fds_assert_success(s, &fds[1], 1, "{ 'execute': 'getfd',"
                                 "  'arguments': { 'fdname': 'save' } }");
    close(fds[1]);
    /* More than the pipe holds, so the save cannot end */
    qtest_memset(s, 0x100000, 0x5a, 0x100000);
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': 'fd:save' } }");
    *from = fds[0];
    return s;
}

static gpointer drain(gpointer fd)
{
    char buf[4096];

    while (read(GPOINTER_TO_INT(fd), buf, sizeof(buf)) > 0) {
    }
    return NULL;
}

static bool save_is(QTestState *s, const char *status)
{
    QDict *rsp = qtest_qmp_assert_success_ref(
        s, "{ 'execute': 'query-migrate' }");
    bool is = !g_strcmp0(qdict_get_try_str(rsp, "status"), status);

    qobject_unref(rsp);
    return is;
}

/* QEMU answers for a second, and the save is where it was. */
static void stays(QTestState *s, const char *status)
{
    for (int i = 0; i < 10; i++) {
        g_usleep(100 * 1000);
        g_assert_true(save_is(s, status));
    }
}

static void await_active(QTestState *s)
{
    while (!save_is(s, "active")) {
        g_usleep(10 * 1000);
    }
}

/* The save ends whole, and QEMU waits for the quit of whoever asked for it. */
static void test_whole(void)
{
    int from;
    QTestState *s = begin_save(&from);
    GThread *reader;

    await_active(s);
    kill(qtest_pid(s), SIGTERM);
    stays(s, "active");

    reader = g_thread_new("reader", drain, GINT_TO_POINTER(from));
    while (!save_is(s, "completed")) {
        g_usleep(10 * 1000);
    }
    stays(s, "completed");
    qtest_qmp_assert_success(s, "{ 'execute': 'quit' }");
    qtest_wait_qemu(s);
    qtest_quit(s);
    g_thread_join(reader);
    close(from);
}

/* The save is given up, and the shutdown is carried out then. */
static void test_cancelled(void)
{
    int from;
    QTestState *s = begin_save(&from);
    GThread *reader;
    QDict *event;

    await_active(s);
    kill(qtest_pid(s), SIGTERM);
    stays(s, "active");

    qtest_qmp_assert_success(s, "{ 'execute': 'migrate_cancel' }");
    reader = g_thread_new("reader", drain, GINT_TO_POINTER(from));
    event = qtest_qmp_eventwait_ref(s, "SHUTDOWN");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(event, "data"), "reason"),
                    ==, "host-signal");
    qobject_unref(event);
    qtest_wait_qemu(s);
    qtest_quit(s);
    g_thread_join(reader);
    close(from);
}

/* QMP's quit waits for nothing: its client chose to end the save with it. */
static void test_quit(void)
{
    int from;
    QTestState *s = begin_save(&from);
    GThread *reader;
    QDict *event;

    await_active(s);
    qtest_qmp_assert_success(s, "{ 'execute': 'quit' }");
    reader = g_thread_new("reader", drain, GINT_TO_POINTER(from));
    event = qtest_qmp_eventwait_ref(s, "SHUTDOWN");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(event, "data"), "reason"),
                    ==, "host-qmp-quit");
    qobject_unref(event);
    qtest_wait_qemu(s);
    qtest_quit(s);
    g_thread_join(reader);
    close(from);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    /* A reader that has gone is no end of the test. */
    signal(SIGPIPE, SIG_IGN);
    qtest_add_func("/save-shutdown/whole", test_whole);
    qtest_add_func("/save-shutdown/cancelled", test_cancelled);
    qtest_add_func("/save-shutdown/quit", test_quit);
    return g_test_run();
}
