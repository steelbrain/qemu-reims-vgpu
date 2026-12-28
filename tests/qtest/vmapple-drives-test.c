/*
 * A vmapple VM's two pflash drives, which its firmware reads through the
 * machine's backdoor interface: query-block names each by a device of its own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

static void test_names(const void *bios)
{
    QTestState *qts = qtest_initf(
        "-machine vmapple -m 64 -bios %s -nodefaults "
        "-drive if=pflash,unit=0,format=raw,file=null-co:// "
        "-drive if=pflash,unit=1,format=raw,file=null-co://",
        (const char *)bios);
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-block' }");
    QList *drives = qdict_get_qlist(rsp, "return");
    QDict *aux = qobject_to(QDict, qlist_pop(drives));
    QDict *root = qobject_to(QDict, qlist_pop(drives));

    g_assert_true(qlist_empty(drives));
    g_assert_cmpstr(qdict_get_str(aux, "qdev"), !=, "");
    g_assert_cmpstr(qdict_get_str(aux, "qdev"), !=,
                    qdict_get_str(root, "qdev"));

    qobject_unref(aux);
    qobject_unref(root);
    qobject_unref(rsp);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_autofree char *bios = NULL;
    int fd, ret;

    g_test_init(&argc, &argv, NULL);
    fd = g_file_open_tmp("qtest-vmapple-drives-XXXXXX", &bios, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, "", 1), ==, 1);
    close(fd);

    qtest_add_data_func("/vmapple/drives/names", bios, test_names);
    ret = g_test_run();

    unlink(bios);
    return ret;
}
