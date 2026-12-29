/*
 * A saved VM's TSC over a load, and over the stop of a save that is given up:
 * KVM lets it run on while the guest stands still, on a busy host for a second
 * and more. The guest has to find its TSC where the save took it, the same on
 * every CPU. A pause it counts, but beside a device that has it set its clock.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define CPUS 4

/* How long the VM stands still before it runs */
#define STANDS_S 3

/* What the guest writes */
#define LATEST  0x9000  /* the latest TSC any CPU read */
#define GAP     0x9008  /* the most by which one read was past the one before */
#define BACK    0x9010  /* how many were before the one before */
#define STARTED 0x9018  /* the CPUs that run */

/*
 * The guest's boot sector, 16-bit code at 0x7c00. All its CPUs read their TSCs
 * by turns, for ever:
 *
 *          clear 0x9000 to 0x903f
 *          write "ljmp $0, $cpu" at 0x8000
 *          set IA32_APIC_BASE.EXTD
 *          write 0xc4500 and 0xc4608 to the x2APIC's ICR: INIT, and a SIPI to
 *          0x8000, for all CPUs but this one
 *   cpu:   lock incl STARTED
 *   next:  take the lock at 0x901c, by xchg
 *          lfence; rdtsc; lfence
 *          before LATEST: incl BACK
 *          else: GAP = max(GAP, it - LATEST), but for the first; LATEST = it
 *          let the lock go
 *          jmp next
 */
static const uint8_t boot_sector[] = {
    0xfa, 0x31, 0xc0, 0x8e, 0xd8, 0x8e, 0xc0, 0xfc, 0xbf, 0x00, 0x90, 0xb9,
    0x20, 0x00, 0xf3, 0xab, 0xc6, 0x06, 0x00, 0x80, 0xea, 0xc7, 0x06, 0x01,
    0x80, 0x47, 0x7c, 0xa3, 0x03, 0x80, 0x66, 0xb9, 0x1b, 0x00, 0x00, 0x00,
    0x0f, 0x32, 0x66, 0x0d, 0x00, 0x04, 0x00, 0x00, 0x0f, 0x30, 0x66, 0xb9,
    0x30, 0x08, 0x00, 0x00, 0x66, 0x31, 0xd2, 0x66, 0xb8, 0x00, 0x45, 0x0c,
    0x00, 0x0f, 0x30, 0x66, 0xb8, 0x08, 0x46, 0x0c, 0x00, 0x0f, 0x30, 0x31,
    0xc0, 0x8e, 0xd8, 0x66, 0xf0, 0xff, 0x06, 0x18, 0x90, 0x66, 0xb8, 0x01,
    0x00, 0x00, 0x00, 0x66, 0x87, 0x06, 0x1c, 0x90, 0x66, 0x85, 0xc0, 0x74,
    0x04, 0xf3, 0x90, 0xeb, 0xec, 0x0f, 0xae, 0xe8, 0x0f, 0x31, 0x0f, 0xae,
    0xe8, 0x66, 0x89, 0xc7, 0x66, 0x89, 0xd5, 0x66, 0x2b, 0x3e, 0x00, 0x90,
    0x66, 0x1b, 0x2e, 0x04, 0x90, 0x78, 0x31, 0x66, 0x8b, 0x1e, 0x00, 0x90,
    0x66, 0x0b, 0x1e, 0x04, 0x90, 0x74, 0x1a, 0x66, 0x3b, 0x2e, 0x0c, 0x90,
    0x72, 0x13, 0x77, 0x07, 0x66, 0x3b, 0x3e, 0x08, 0x90, 0x76, 0x0a, 0x66,
    0x89, 0x3e, 0x08, 0x90, 0x66, 0x89, 0x2e, 0x0c, 0x90, 0x66, 0xa3, 0x00,
    0x90, 0x66, 0x89, 0x16, 0x04, 0x90, 0xeb, 0x05, 0x66, 0xff, 0x06, 0x10,
    0x90, 0x66, 0xc7, 0x06, 0x1c, 0x90, 0x00, 0x00, 0x00, 0x00, 0xeb, 0x91,
};

static char *disk;

static QTestState *start(const char *more)
{
    return qtest_initf("-accel kvm -cpu host -smp %d -m 32 -nodefaults "
                       "-drive file=%s,format=raw,if=ide,snapshot=on %s",
                       CPUS, disk, more);
}

static void await_migration(QTestState *s, const char *wanted)
{
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(
            s, "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");
        bool is = !g_strcmp0(status, wanted);

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (is) {
            return;
        }
        g_usleep(10 * 1000);
    }
}

/* Waits until all of the guest's CPUs run: its TSCs' frequency. */
static uint64_t await_guest(QTestState *s)
{
    uint64_t tsc;
    int64_t began;

    while (qtest_readl(s, STARTED) != CPUS || !qtest_readq(s, LATEST)) {
        g_usleep(10 * 1000);
    }
    began = g_get_monotonic_time();
    tsc = qtest_readq(s, LATEST);
    g_usleep(G_USEC_PER_SEC / 2);
    return (qtest_readq(s, LATEST) - tsc) * G_USEC_PER_SEC /
           (g_get_monotonic_time() - began);
}

/*
 * Whether the TSCs of the stopped guest's CPUs have been in step so far. Where
 * the host's own are not, the case can't tell what a save or a stop does to
 * them: it is skipped, and the VM is gone.
 */
static bool in_step(QTestState *s)
{
    if (!qtest_readl(s, BACK)) {
        return true;
    }
    g_test_skip("the TSCs of this host's CPUs are not in step");
    qtest_quit(s);
    return false;
}

/* The guest runs again, its TSC at @saved: it goes on from there. */
static void check_goes_on(QTestState *s, uint64_t saved, uint64_t hz)
{
    uint64_t gap;

    while (qtest_readq(s, LATEST) == saved) {
        g_usleep(10 * 1000);
    }
    g_usleep(G_USEC_PER_SEC / 2);
    gap = qtest_readq(s, GAP);
    g_test_message("the guest's TSC, %.3f GHz, went on %.1f us past the save's",
                   hz / 1e9, gap * 1e6 / hz);
    g_assert_cmpuint(gap, <, hz * STANDS_S / 2);
    g_assert_cmpuint(qtest_readl(s, BACK), ==, 0);
}

static void test_load(void)
{
    g_autofree char *state = g_strdup_printf("%s.state", disk);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    g_autofree char *incoming = g_strdup_printf("-S -incoming %s", uri);
    QTestState *s = start("");
    uint64_t hz = await_guest(s), saved;

    /*
     * KVM leaves the TSC of the VM that loads as it is where the one it is
     * given is within a second of it (kvm_synchronize_tsc).
     */
    while (qtest_readq(s, LATEST) < 4 * hz) {
        g_usleep(100 * 1000);
    }
    qtest_qmp_assert_success(s, "{ 'execute': 'stop' }");
    saved = qtest_readq(s, LATEST);
    qtest_writeq(s, GAP, 0);
    if (!in_step(s)) {
        return;
    }
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", uri);
    await_migration(s, "completed");
    qtest_quit(s);

    s = start(incoming);
    await_migration(s, "completed");
    g_assert_cmphex(qtest_readq(s, LATEST), ==, saved);
    g_usleep(STANDS_S * G_USEC_PER_SEC);
    qtest_qmp_assert_success(s, "{ 'execute': 'cont' }");
    check_goes_on(s, saved, hz);
    qtest_quit(s);
    unlink(state);
}

/*
 * A save given up at its end: of a VM stopped for it, or, with @runs, of one
 * that QEMU stops there.
 */
static void test_save_given_up(gconstpointer runs)
{
    g_autofree char *state = g_strdup_printf("%s.state", disk);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    QTestState *s = start("");
    uint64_t hz = await_guest(s), saved;

    qtest_qmp_assert_success(s, "{ 'execute': 'migrate-set-capabilities',"
                             "  'arguments': { 'capabilities': [ {"
                             "    'capability': 'pause-before-switchover',"
                             "    'state': true } ] } }");
    if (!runs) {
        qtest_qmp_assert_success(s, "{ 'execute': 'stop' }");
        saved = qtest_readq(s, LATEST);
        qtest_writeq(s, GAP, 0);
        if (!in_step(s)) {
            return;
        }
        g_usleep(STANDS_S * G_USEC_PER_SEC);
    }
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", uri);
    await_migration(s, "pre-switchover");
    if (runs) {
        saved = qtest_readq(s, LATEST);
        qtest_writeq(s, GAP, 0);
        if (!in_step(s)) {
            unlink(state);
            return;
        }
        g_usleep(STANDS_S * G_USEC_PER_SEC);
    }
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate_cancel' }");
    if (!runs) {
        await_migration(s, "cancelled");
        qtest_qmp_assert_success(s, "{ 'execute': 'cont' }");
    }
    check_goes_on(s, saved, hz);
    qtest_quit(s);
    unlink(state);
}

/*
 * A pause with no save in it. The guest's TSC counts it, but for a VM with a
 * device whose driver has the guest set its time of day as it runs again.
 */
static void test_pause(gconstpointer device)
{
    g_autofree char *run = g_strdup_printf(
        "echo quit | '%s' -accel kvm -S -nodefaults -display none -m 32 %s"
        " -monitor stdio > /dev/null 2>&1", qtest_qemu_binary(NULL),
        (const char *)device);
    QTestState *s;
    uint64_t hz, saved;

    if (system(run) != 0) {
        g_test_skip("the device does not start here");
        return;
    }
    s = start(device);
    hz = await_guest(s);
    qtest_qmp_assert_success(s, "{ 'execute': 'stop' }");
    saved = qtest_readq(s, LATEST);
    qtest_writeq(s, GAP, 0);
    if (*(const char *)device && !in_step(s)) {
        return;
    }
    g_usleep(STANDS_S * G_USEC_PER_SEC);
    qtest_qmp_assert_success(s, "{ 'execute': 'cont' }");
    if (*(const char *)device) {
        check_goes_on(s, saved, hz);
    } else {
        while (qtest_readq(s, LATEST) == saved) {
            g_usleep(10 * 1000);
        }
        g_assert_cmpuint(qtest_readq(s, GAP), >=, hz * STANDS_S / 2);
    }
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    uint8_t image[1 * MiB] = {};
    int ret;

    g_test_init(&argc, &argv, NULL);
    if (!qtest_has_accel("kvm")) {
        g_test_skip("No KVM");
        return 0;
    }
    memcpy(image, boot_sector, sizeof(boot_sector));
    image[510] = 0x55;
    image[511] = 0xaa;
    ret = g_file_open_tmp("load-tsc-test-XXXXXX", &disk, NULL);
    g_assert_cmpint(ret, >=, 0);
    close(ret);
    g_assert_true(g_file_set_contents(disk, (char *)image, sizeof(image),
                                      NULL));
    qtest_add_func("/load-tsc/load", test_load);
    qtest_add_data_func("/load-tsc/save-given-up/stopped", NULL,
                        test_save_given_up);
    qtest_add_data_func("/load-tsc/save-given-up/runs", "",
                        test_save_given_up);
    qtest_add_data_func("/load-tsc/pause/counted", "", test_pause);
    if (qtest_has_device("reims-graphics-pci")) {
        qtest_add_data_func("/load-tsc/pause/held",
                            "-display none -device reims-graphics-pci",
                            test_pause);
    }
    ret = g_test_run();
    unlink(disk);
    g_free(disk);
    return ret;
}
