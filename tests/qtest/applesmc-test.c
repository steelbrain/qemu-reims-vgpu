/*
 * A VM saved in the middle of a read of one of isa-applesmc's keys: the guest
 * goes on with it once the VM is loaded.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define MACHINE "-machine q35 -nodefaults -m 16 " \
                "-device isa-applesmc,osk=any64characterfakeoskisenough" \
                "topreventinvalidkeywarningsonstderr"

#define SMC_DATA    0x300
#define SMC_CMD     0x304

#define SMC_READ    0x10

/* The VM of @s, saved to @uri and loaded in a QEMU of its own */
static QTestState *moved(QTestState *s, const char *uri)
{
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", uri);
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(
            s, "{ 'execute': 'query-migrate' }");
        bool done = !g_strcmp0(qdict_get_try_str(rsp, "status"), "completed");

        g_assert_cmpstr(qdict_get_try_str(rsp, "status"), !=, "failed");
        qobject_unref(rsp);
        if (done) {
            break;
        }
        g_usleep(1000);
    }
    /* A saved VM waits 10 s for its quit before it heeds qtest_quit()'s signal */
    qtest_qmp_assert_success(s, "{ 'execute': 'quit' }");
    qtest_wait_qemu(s);
    qtest_quit(s);

    s = qtest_init(MACHINE " -incoming defer");
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate-incoming',"
                             "  'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(s, "RESUME");
    return s;
}

/* Saved after the command, after each byte sent and before each one read */
static void test_read_saved(void)
{
    static const uint8_t sent[] = { 'R', 'E', 'V', ' ', 6 };
    static const uint8_t rev[] = { 0x01, 0x13, 0x0f, 0x00, 0x00, 0x03 };
    g_autofree char *dir = g_dir_make_tmp("applesmc-test-XXXXXX", NULL);
    g_autofree char *state = g_build_filename(dir, "state", NULL);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    QTestState *s = qtest_init(MACHINE);

    qtest_outb(s, SMC_CMD, SMC_READ);
    for (int i = 0; i < ARRAY_SIZE(sent); i++) {
        s = moved(s, uri);
        qtest_outb(s, SMC_DATA, sent[i]);
    }
    for (int i = 0; i < ARRAY_SIZE(rev); i++) {
        s = moved(s, uri);
        g_assert_cmphex(qtest_inb(s, SMC_CMD), ==, 0x05);
        g_assert_cmphex(qtest_inb(s, SMC_DATA), ==, rev[i]);
    }
    g_assert_cmphex(qtest_inb(s, SMC_CMD), ==, 0);
    qtest_quit(s);
    unlink(state);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/applesmc/read-saved", test_read_saved);
    return g_test_run();
}
