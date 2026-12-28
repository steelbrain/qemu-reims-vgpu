/*
 * A VM's RAM in a memfd is kept from khugepaged once it is preallocated, on a
 * host whose kernel may lose bytes of a file as it collapses its pages into a
 * huge one (qemu_ram_settled_advice(), Linux before 7.3.5). On a later kernel
 * it keeps the advice to use huge pages. RAM that is no file's keeps it on
 * both.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/utsname.h>
#include "libqtest.h"
#include "qemu/madvise.h"

#define THP "/sys/kernel/mm/transparent_hugepage/enabled"

/*
 * The flags in QEMU's smaps of its mapping of @kib KiB, a size only the
 * backend under test has; @name in the mapping's first line if it is set.
 */
static char *flags_of(QTestState *s, unsigned kib, const char *name)
{
    g_autofree char *path = g_strdup_printf("/proc/%d/smaps", qtest_pid(s));
    g_autofree char *smaps = NULL;
    g_auto(GStrv) lines = NULL;
    bool in = false;

    g_assert_true(g_file_get_contents(path, &smaps, NULL, NULL));
    lines = g_strsplit(smaps, "\n", -1);
    for (char **l = lines; *l; l++) {
        unsigned long from, to;

        if (sscanf(*l, "%lx-%lx ", &from, &to) == 2) {
            in = to - from == kib * 1024ul && (!name || strstr(*l, name));
        } else if (in && g_str_has_prefix(*l, "VmFlags:")) {
            return g_strdup_printf("%s ", *l);
        }
    }
    return NULL;
}

static void check(const char *backend, const char *name, bool shared_file)
{
    /* No other mapping of QEMU's is likely to have this size */
    const unsigned kib = 38 * 1024;
    g_autofree char *flags = NULL;
    struct utsname uts;
    QTestState *s;
    bool kept;

    if (access(THP, F_OK)) {
        g_test_skip("this kernel has no transparent huge pages");
        return;
    }
    g_assert_cmpint(uname(&uts), ==, 0);
    kept = qemu_ram_settled_advice(uts.release, shared_file) ==
           QEMU_MADV_NOHUGEPAGE;

    s = qtest_initf("-nodefaults -m 16 -object %s,id=ram,size=%uK,prealloc=on",
                    backend, kib);
    flags = flags_of(s, kib, name);
    qtest_quit(s);

    g_test_message("Linux %s: %s", uts.release, flags);
    g_assert_nonnull(flags);
    g_assert_cmpint(strstr(flags, " nh ") != NULL, ==, kept);
    g_assert_cmpint(strstr(flags, " hg ") != NULL, ==, !kept);
}

static void test_memfd(void)
{
    check("memory-backend-memfd,share=on", "memfd:", true);
}

static void test_ram(void)
{
    check("memory-backend-ram,share=off", NULL, false);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/ram-settle/memfd", test_memfd);
    qtest_add_func("/ram-settle/ram", test_ram);
    return g_test_run();
}
