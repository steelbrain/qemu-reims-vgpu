/*
 * No shared file that is a VM's memory is left to khugepaged while the VM
 * runs, on a host whose kernel may lose bytes of a file as it collapses its
 * pages into a huge one (qemu_ram_settled_advice(), Linux before 7.3.5). On a
 * later kernel each has the advice to use huge pages. Memory that is no file's
 * has that on both.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/mman.h>
#include "libqtest.h"
#include "qemu/madvise.h"
#include "qemu/units.h"
#include "qobject/qdict.h"

#define THP "/sys/kernel/mm/transparent_hugepage/enabled"
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif

/* The backends' size: no other mapping of QEMU's is likely to have it */
#define KIB (38 * 1024)
#define POSTCOPY_ON "{ 'execute': 'migrate-set-capabilities', 'arguments': {" \
                    "  'capabilities': [ { 'capability': 'postcopy-ram'," \
                    "                      'state': true } ] } }"
#define RAM(backend) "-nodefaults -m 16 -object " backend ",id=ram,size=38M"

/*
 * What QEMU's smaps says in its field @key of its mapping of @kib KiB with
 * @name, if it is set, in its first line; a space on either side.
 */
static char *field(QTestState *s, unsigned kib, const char *name,
                   const char *key)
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
        } else if (in && g_str_has_prefix(*l, key)) {
            return g_strdup_printf(" %s ", *l + strlen(key));
        }
    }
    return NULL;
}

static bool no_thp(void)
{
    if (access(THP, F_OK)) {
        g_test_skip("this kernel has no transparent huge pages");
        return true;
    }
    return false;
}

/* The advice of QEMU's mapping of @kib KiB, a shared file's or not */
static void check_mapping(QTestState *s, unsigned kib, const char *name,
                          bool shared_file)
{
    g_autofree char *flags = field(s, kib, name, "VmFlags:");
    bool kept = shared_file &&
                qemu_ram_shared_file_advice() == QEMU_MADV_NOHUGEPAGE;

    g_test_message("%s: %s", name ?: "anonymous", flags);
    g_assert_nonnull(flags);
    g_assert_cmpint(strstr(flags, " nh ") != NULL, ==, kept);
    g_assert_cmpint(strstr(flags, " hg ") != NULL, ==, !kept);
}

/* Whether this host makes a huge page of a memfd's pages when asked to */
static bool collapses(void)
{
    const size_t huge = 2 * MiB;
    int fd = memfd_create("ram-settle-test", MFD_CLOEXEC);
    char *res, *at;
    bool did = false;

    if (fd < 0 || ftruncate(fd, huge)) {
        return false;
    }
    res = mmap(NULL, 2 * huge, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_assert(res != MAP_FAILED);
    at = mmap((char *)QEMU_ALIGN_UP((uintptr_t)res, huge), huge,
              PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    if (at != MAP_FAILED && !madvise(at, huge, MADV_HUGEPAGE)) {
        *at = 1;
        did = !madvise(at, huge, MADV_COLLAPSE);
    }
    munmap(res, 2 * huge);
    close(fd);
    return did;
}

static void check(const char *args, unsigned kib, const char *name,
                  bool shared_file)
{
    QTestState *s;

    if (no_thp()) {
        return;
    }
    s = qtest_init(args);
    check_mapping(s, kib, name, shared_file);
    qtest_quit(s);
}

/* reims-ctl's VMs': its prealloc still makes huge pages */
static void test_memfd(void)
{
    g_autofree char *huge = NULL;
    QTestState *s;

    if (no_thp()) {
        return;
    }
    s = qtest_init(RAM("memory-backend-memfd,share=on,prealloc=on"));
    check_mapping(s, KIB, "memfd:", true);
    huge = field(s, KIB, "memfd:", "ShmemPmdMapped:");
    g_test_message("on huge pages: %s", huge);
    if (sysconf(_SC_PAGESIZE) == 4096 && collapses()) {
        g_assert_nonnull(huge);
        g_assert_cmpuint(strtoul(huge, NULL, 10), >, 0);
    }
    qtest_quit(s);
}

static void test_memfd_lazy(void)
{
    check(RAM("memory-backend-memfd,share=on"), KIB, "memfd:", true);
}

static void test_ram_shared(void)
{
    check(RAM("memory-backend-ram,share=on,prealloc=on"), KIB, "memfd:", true);
}

static void test_file(void)
{
    if (access("/dev/shm", W_OK)) {
        g_test_skip("no /dev/shm to write to");
        return;
    }
    check(RAM("memory-backend-file,mem-path=/dev/shm,share=on,prealloc=on"),
          KIB, "/dev/shm/", true);
}

/* A backend made while the VM runs, for memory plugged into it */
static void test_added(void)
{
    QTestState *s;

    if (no_thp()) {
        return;
    }
    s = qtest_init("-nodefaults -m 16");
    qtest_qmp_assert_success(s, "{ 'execute': 'object-add', 'arguments': {"
                             "  'qom-type': 'memory-backend-memfd',"
                             "  'id': 'more', 'size': %d, 'share': true,"
                             "  'prealloc': true } }", KIB * 1024);
    check_mapping(s, KIB, "memfd:", true);
    qtest_quit(s);
}

/* Memory of the machine's that no backend makes: a display's, a firmware's */
static void test_aux(void)
{
    if (!qtest_has_device("VGA")) {
        g_test_skip("no VGA device");
        return;
    }
    check("-nodefaults -m 16 -machine aux-ram-share=on "
          "-device VGA,vgamem_mb=32", 32 * 1024, "memfd:", true);
}

static void test_ram(void)
{
    check(RAM("memory-backend-ram,share=off,prealloc=on"), KIB, NULL, false);
}

static char *status(QTestState *s)
{
    QDict *r = qtest_qmp_assert_success_ref(s, "{ 'execute': 'query-migrate' }");
    char *is = g_strdup(qdict_get_try_str(r, "status") ?: "none");

    qobject_unref(r);
    return is;
}

/* Until @s says that its migration is @want, or 60 s are over */
static void wait_status(QTestState *s, const char *want)
{
    for (int i = 0; i < 6000; i++) {
        g_autofree char *is = status(s);

        if (g_str_equal(is, want)) {
            return;
        }
        g_assert_cmpstr(is, !=, "failed");
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

/*
 * The destination of a postcopy runs the guest before all of its memory is
 * there, and turns huge pages on again at the end.
 */
static void test_postcopy(void)
{
    const char *ram = "-nodefaults -m 38 -machine memory-backend=ram -object "
                      "memory-backend-memfd,id=ram,size=38M,share=on";
    g_autofree char *dir = NULL, *uri = NULL, *sock = NULL;
    QTestState *from, *to;
    QDict *r;

    if (no_thp()) {
        return;
    }
    to = qtest_initf("%s -incoming defer", ram);
    r = qtest_qmp(to, POSTCOPY_ON);
    if (qdict_haskey(r, "error")) {
        g_test_skip("this host takes no postcopy");
        qobject_unref(r);
        qtest_quit(to);
        return;
    }
    qobject_unref(r);
    from = qtest_init(ram);
    qtest_qmp_assert_success(from, POSTCOPY_ON);

    dir = g_dir_make_tmp("ram-settle-XXXXXX", NULL);
    g_assert_nonnull(dir);
    sock = g_strdup_printf("%s/m", dir);
    uri = g_strdup_printf("unix:%s", sock);
    /* So slow that the switch comes before the memory is over */
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate-set-parameters',"
                             "  'arguments': { 'max-bandwidth': 100000 } }");
    qtest_memset(from, 0x100000, 0x5a, 0x1000000);
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming',"
                             "  'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", uri);
    wait_status(from, "active");
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate-start-postcopy' }");
    wait_status(from, "completed");
    wait_status(to, "completed");
    g_assert_cmphex(qtest_readb(to, 0x10fffff), ==, 0x5a);
    check_mapping(to, KIB, "memfd:", true);

    qtest_quit(from);
    qtest_quit(to);
    unlink(sock);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/ram-settle/memfd", test_memfd);
    qtest_add_func("/ram-settle/memfd-lazy", test_memfd_lazy);
    qtest_add_func("/ram-settle/ram-shared", test_ram_shared);
    qtest_add_func("/ram-settle/file", test_file);
    qtest_add_func("/ram-settle/added", test_added);
    qtest_add_func("/ram-settle/aux", test_aux);
    qtest_add_func("/ram-settle/ram", test_ram);
    qtest_add_func("/ram-settle/postcopy", test_postcopy);
    return g_test_run();
}
