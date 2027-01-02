/*
 * The reims-graphics device as a saved VM loads and first runs, one the
 * library refuses, and the GPU check's object beside a machine.
 *
 * The device needs a GPU, and Linux 7.2: where it does not start, its test is
 * skipped.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci_regs.h"
#include "qobject/qdict.h"

#define SLOT QPCI_DEVFN(4, 0)
#define DEVICE "-nodefaults -display none -m 64 -device reims-graphics-pci,addr=4"

/* Whether vector 0 is pending, which it stays while it is masked. */
static bool pending(QTestState *s, QPCIDevice *dev)
{
    uint32_t bar = qpci_config_readl(dev, PCI_BASE_ADDRESS_0) &
                   PCI_BASE_ADDRESS_MEM_MASK;
    uint8_t cap = qpci_find_capability(dev, PCI_CAP_ID_MSIX, 0);
    uint32_t pba = qpci_config_readl(dev, cap + PCI_MSIX_PBA);

    g_assert_cmpuint(bar, !=, 0);
    g_assert_cmpuint(pba & PCI_MSIX_PBA_BIR, ==, 0);
    return qtest_readl(s, bar + pba) & 1;
}

static void await_save(QTestState *s)
{
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(
            s, "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");
        bool done = !g_strcmp0(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10 * 1000);
    }
}

/* Whether the device starts on this host */
static bool device_starts(void)
{
    g_autofree char *run = g_strdup_printf(
        "echo quit | '%s' -accel qtest -S " DEVICE
        " -monitor stdio > /dev/null 2>&1", qtest_qemu_binary(NULL));

    return system(run) == 0;
}

/*
 * An interrupt the device raises while a load goes on can be lost, and it
 * raises no other until the guest has read what the first told of. So the
 * VM's first run after a load raises it once: here for a guest that has the
 * vector masked, where it shows as pending.
 */
static void test_first_run(void)
{
    g_autofree char *dir = g_dir_make_tmp("reims-graphics-load-XXXXXX", NULL);
    g_autofree char *state = g_build_filename(dir, "state", NULL);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    QTestState *s;
    QPCIBus *bus;
    QPCIDevice *dev;

    if (!device_starts()) {
        g_test_skip("the reims-graphics device does not start here");
        return;
    }
    s = qtest_init(DEVICE);
    bus = qpci_new_pc(s, NULL);
    dev = qpci_device_find(bus, SLOT);
    g_assert_nonnull(dev);
    qpci_device_enable(dev);
    qpci_iomap(dev, 0, NULL);
    qpci_msix_enable(dev);
    g_assert_true(qpci_msix_masked(dev, 0));
    g_assert_false(pending(s, dev));
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", uri);
    await_save(s);
    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(s);

    s = qtest_init(DEVICE " -S -incoming defer");
    bus = qpci_new_pc(s, NULL);
    qtest_qmp_assert_success(s, "{ 'execute': 'migrate-incoming',"
                             "  'arguments': { 'uri': %s } }", uri);
    await_save(s);
    dev = qpci_device_find(bus, SLOT);
    g_assert_nonnull(dev);
    g_assert_false(pending(s, dev));
    qtest_qmp_assert_success(s, "{ 'execute': 'cont' }");
    for (int i = 0; i < 50 && !pending(s, dev); i++) {
        g_usleep(100 * 1000);
    }
    g_assert_true(pending(s, dev));
    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(s);

    unlink(state);
    rmdir(dir);
}

/*
 * The GPU check ends QEMU, so one asked for once a machine is made, as over a
 * running VM's QMP, is refused, and the machine goes on.
 */
static void test_check_beside_machine(void)
{
    QTestState *s = qtest_init("-nodefaults -display none -M none");
    QDict *rsp = qtest_qmp(s, "{ 'execute': 'object-add', 'arguments':"
                           "  { 'qom-type': 'reims-gpu-check', 'id': 'c' } }");

    qmp_expect_error_and_unref(rsp, "GenericError");
    qtest_qmp_assert_success(s, "{ 'execute': 'query-status' }");
    qtest_quit(s);
}

/*
 * A device the library refuses ends QEMU, which quiesces the library first:
 * the exit goes on only where that answers that no GPU device is held, as a
 * GPU's driver can end the process in its exit handlers beside one. Refused
 * here with no Vulkan driver to find.
 */
static void test_refused_create(void)
{
#ifdef CONFIG_LINUX
    g_autofree char *dir = g_dir_make_tmp("reims-graphics-refused-XXXXXX",
                                          NULL);
    g_autofree char *log = g_build_filename(dir, "log", NULL);
    g_autofree char *run = g_strdup_printf(
        "VK_DRIVER_FILES='%s/none.json' VK_ICD_FILENAMES='%s/none.json'"
        " VK_ADD_DRIVER_FILES= '%s' -accel qtest -S " DEVICE
        " -trace 'reims_graphics_*' > '%s' 2>&1 < /dev/null", dir, dir,
        qtest_qemu_binary(NULL), log);
    g_autofree char *said = NULL;
    int status = system(run);
    const char *quiesced;

    g_assert_true(g_file_get_contents(log, &said, NULL, NULL));
    unlink(log);
    rmdir(dir);
    if (!strstr(said, "rvg_graphics_device_create: ")) {
        g_test_message("%s", said);
        g_test_skip("the library was not asked for a device here");
        return;
    }
    g_assert_true(WIFEXITED(status));
    g_assert_cmpint(WEXITSTATUS(status), ==, 1);
    quiesced = strstr(said, "at the refused realize: answered 1");
    if (!quiesced) {
        g_test_message("%s", said);
    }
    g_assert_nonnull(quiesced);
#else
    g_test_skip("the driver is found another way here");
#endif
}

static void test_clipboard(void)
{
    const char *path = "/machine/peripheral/gpu";
    QTestState *s;

    if (!device_starts()) {
        g_test_skip("the reims-graphics device does not start here");
        return;
    }
    s = qtest_init(DEVICE ",id=gpu");
    g_assert_true(qtest_qom_get_bool(s, path, "clipboard"));
    qtest_qom_set_bool(s, path, "clipboard", false);
    g_assert_false(qtest_qom_get_bool(s, path, "clipboard"));
    qtest_qom_set_bool(s, path, "clipboard", true);
    g_assert_true(qtest_qom_get_bool(s, path, "clipboard"));
    qtest_quit(s);

    s = qtest_init(DEVICE ",id=gpu,clipboard=off");
    g_assert_false(qtest_qom_get_bool(s, path, "clipboard"));
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    /* No window of the library's at the host */
    g_setenv("REIMS_VGPU_WINDOW", "0", true);
    qtest_add_func("/reims-graphics/clipboard", test_clipboard);
    qtest_add_func("/reims-graphics/load/first-run", test_first_run);
    qtest_add_func("/reims-graphics/check/beside-machine",
                   test_check_beside_machine);
    qtest_add_func("/reims-graphics/refused-create", test_refused_create);
    return g_test_run();
}
