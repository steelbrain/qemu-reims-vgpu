/*
 * QTest testcase for usb-host with a device that does not answer
 *
 * fake-libusb.c stands in for libusb and its device. A call that waits for
 * the device lasts until the test lets it go, and QEMU has to answer
 * meanwhile, and to keep the guest's order: what the guest asks during a call
 * reaches the device after it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "libqtest.h"
#include "libqos/libqos.h"
#include "libqos/libqos-pc.h"
#include "libqos/usb.h"
#include "hw/usb/uhci-regs.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

#define TOKEN_IN    0x69
#define TOKEN_OUT   0xe1
#define TOKEN_SETUP 0x2d

typedef struct Guest {
    QOSState *qs;
    struct qhc hc;
    uint64_t frames; /* the frame list */
    uint64_t mem;    /* a queue head, its descriptors from 0x100, data 0x800 */
    int tds;
    int64_t start;
} Guest;

static const uint8_t get_descriptor[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
static const uint8_t clear_halt[8] = { 0x02, 1, 0, 0, 0x81, 0, 0, 0 };
static const uint8_t set_config[8] = { 0x00, 9, 1, 0, 0, 0, 0, 0 };
static const uint8_t set_interface[8] = { 0x01, 11, 1, 0, 0, 0, 0, 0 };

static char *dir;

static void put(const char *name, const char *text)
{
    g_autofree char *file = g_build_filename(dir, name, NULL);

    g_assert(g_file_set_contents(file, text, -1, NULL));
}

static void drop(const char *name)
{
    g_autofree char *file = g_build_filename(dir, name, NULL);

    g_unlink(file);
}

static char *asked(void)
{
    g_autofree char *file = g_build_filename(dir, "log", NULL);
    char *text = NULL;

    g_file_get_contents(file, &text, NULL, NULL);
    return text ?: g_strdup("");
}

static void await_asked(const char *what)
{
    int64_t end = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    for (;;) {
        g_autofree char *text = asked();
        if (strstr(text, what)) {
            return;
        }
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
}

static void check_asked(const char *want)
{
    g_autofree char *text = asked();

    g_assert_cmpstr(text, ==, want);
}

static void write32(Guest *g, uint64_t addr, uint32_t val)
{
    val = cpu_to_le32(val);
    qtest_memwrite(g->qs->qts, addr, &val, 4);
}

/* Give the controller the queue, or nothing */
static void schedule(Guest *g, bool queue)
{
    uint32_t list[1024];

    for (int i = 0; i < ARRAY_SIZE(list); i++) {
        list[i] = cpu_to_le32(queue ? g->mem | 2 : 1);
    }
    qtest_memwrite(g->qs->qts, g->frames, list, sizeof(list));
}

static void port_write(Guest *g, uint16_t val)
{
    qpci_io_writew(g->hc.dev, g->hc.bar, UHCI_USBPORTSC1, val);
}

static void port_reset(Guest *g)
{
    port_write(g, UHCI_PORT_RESET);
    port_write(g, UHCI_PORT_EN);
}

static void end(Guest *g)
{
    uhci_deinit(&g->hc);
    qtest_shutdown(g->qs);
}

static void step(Guest *g, int frames)
{
    while (frames--) {
        qtest_clock_step(g->qs->qts, 1000000);
    }
}

static void add_td(Guest *g, int pid, uint64_t data, int len)
{
    uint64_t td = g->mem + 0x100 + 16 * g->tds++;

    write32(g, td, td + 16);
    write32(g, td + 4, TD_CTRL_ACTIVE);
    write32(g, td + 8, ((uint32_t)(len - 1) & 0x7ff) << 21 | pid);
    write32(g, td + 12, data);
}

static uint32_t td_ctrl(Guest *g, int td)
{
    return qtest_readl(g->qs->qts, g->mem + 0x100 + 16 * td + 4);
}

/* Queue a control request, and one behind it, on the device's endpoint 0 */
static void ask(Guest *g, const uint8_t *first, const uint8_t *second)
{
    const uint8_t *setup[] = { first, second };
    uint64_t data = g->mem + 0x800;

    g->tds = 0;
    for (int i = 0; i < 2 && setup[i]; i++, data += 64) {
        qtest_memwrite(g->qs->qts, data, setup[i], 8);
        add_td(g, TOKEN_SETUP, data, 8);
        if (setup[i][0] & 0x80) {
            add_td(g, TOKEN_IN, data + 8, setup[i][6]);
            add_td(g, TOKEN_OUT, 0, 0);
        } else {
            add_td(g, TOKEN_IN, 0, 0);
        }
    }
    write32(g, g->mem + 0x100 + 16 * (g->tds - 1), 1);
    write32(g, g->mem, 1);
    write32(g, g->mem + 4, g->mem + 0x100);
    schedule(g, true);
    step(g, 5);
}

static void check_answers(Guest *g)
{
    int64_t end = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (td_ctrl(g, g->tds - 1) & TD_CTRL_ACTIVE) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        step(g, 1);
        g_usleep(1000);
    }
    for (int i = 0; i < g->tds; i++) {
        /* no error of any kind */
        g_assert_cmphex(td_ctrl(g, i) & 0x7e0000, ==, 0);
    }
}

static void boot(Guest *g)
{
    drop("log");
    drop("hold");
    drop("fail");
    g_setenv("LD_PRELOAD", g_getenv("QTEST_FAKE_LIBUSB"), true);
    g->qs = qtest_pc_boot("-device piix3-usb-uhci,id=uhci,addr=1d.0 "
                          "-device usb-host,id=dev,bus=uhci.0,port=1,"
                          "hostbus=250,hostaddr=120,guest-resets-all=on");
    g_unsetenv("LD_PRELOAD");
    qusb_pci_init_one(g->qs->pcibus, &g->hc, QPCI_DEVFN(0x1d, 0), 4);
    g->frames = guest_alloc(&g->qs->alloc, 4096);
    g->mem = guest_alloc(&g->qs->alloc, 4096);
    schedule(g, false);
    qpci_io_writel(g->hc.dev, g->hc.bar, UHCI_USBFLBASEADD, g->frames);
    qpci_io_writew(g->hc.dev, g->hc.bar, UHCI_USBCMD, UHCI_CMD_RS);
    port_write(g, UHCI_PORT_EN);
    /* this is behind the resets of the machine's own start */
    ask(g, get_descriptor, NULL);
    check_answers(g);
    drop("log");
    g->start = g_get_monotonic_time();
}

/* QEMU has answered since the boot, though a call was held for ten seconds */
static void check_running(Guest *g)
{
    QDict *status = qtest_qmp(g->qs->qts, "{'execute': 'query-status'}");

    g_assert(qdict_haskey(status, "return"));
    qobject_unref(status);
    g_assert_cmpint(g_get_monotonic_time() - g->start, <,
                    5 * G_USEC_PER_SEC);
}

typedef struct Call {
    const char *path;
    const uint8_t *setup;
    const char *hold;
    const char *begun;
    const char *want;
} Call;

static const Call calls[] = {
    { "/usb-host/clear-halt", clear_halt, "clear_halt 10000", "clear_halt 81",
      "clear_halt 81\nclear_halt done\nsubmit 80 06\n" },
    { "/usb-host/set-configuration", set_config, "set_configuration 10000",
      "set_configuration 1",
      "set_configuration 1\nset_configuration done\nclaim 0\n"
      "submit 80 06\n" },
    { "/usb-host/set-interface", set_interface, "set_interface 10000",
      "set_interface 1",
      "set_interface 1\nset_interface done\nsubmit 80 06\n" },
};

/* A request that waits for the device keeps nothing but what is behind it */
static void test_call(const void *data)
{
    const Call *call = data;
    Guest g;

    boot(&g);
    put("hold", call->hold);
    ask(&g, call->setup, get_descriptor);
    await_asked(call->begun);
    check_running(&g);
    g_assert(td_ctrl(&g, 1) & TD_CTRL_ACTIVE);
    drop("hold");
    check_answers(&g);
    check_asked(call->want);
    end(&g);
}

/*
 * What the guest asks during a reset follows it, in order; a second reset
 * right after the first is the first.
 */
static void test_reset_order(void)
{
    Guest g;

    boot(&g);
    put("hold", "reset 10000");
    port_reset(&g);
    port_reset(&g);
    ask(&g, get_descriptor, clear_halt);
    await_asked("reset 0");
    check_running(&g);
    g_assert(td_ctrl(&g, 0) & TD_CTRL_ACTIVE);
    drop("hold");
    check_answers(&g);
    check_asked("reset 0\nreset done\nsubmit 80 06\n"
                "clear_halt 81\nclear_halt done\n");
    end(&g);
}

/* A request the guest takes back during a reset never reaches the device */
static void test_cancel(void)
{
    Guest g;

    boot(&g);
    put("hold", "reset 10000");
    port_reset(&g);
    ask(&g, clear_halt, NULL);
    schedule(&g, false);
    step(&g, 40); /* the controller drops a queue it has not met for 32 */
    check_running(&g);
    drop("hold");
    ask(&g, get_descriptor, NULL);
    check_answers(&g);
    check_asked("reset 0\nreset done\nsubmit 80 06\n");
    end(&g);
}

/*
 * The close that follows waits for the reset, drops the request behind it, and
 * resets the device as it always does.
 */
#define CLOSED "reset 0\nreset done\nreset 0\nreset done\nclose\n"

static void test_unplug(void)
{
    Guest g;

    boot(&g);
    put("hold", "reset 3000");
    port_reset(&g);
    ask(&g, clear_halt, NULL);
    qtest_qmp_device_del(g.qs->qts, "dev");
    check_asked(CLOSED);
    end(&g);
}

static void test_quit(void)
{
    Guest g;

    boot(&g);
    put("hold", "reset 3000");
    port_reset(&g);
    ask(&g, clear_halt, NULL);
    end(&g);
    check_asked(CLOSED);
}

/* A device whose reset fails is unplugged */
static void test_reset_fails(void)
{
    Guest g;

    boot(&g);
    put("fail", "");
    port_reset(&g);
    await_asked("close");
    check_asked(CLOSED);
    end(&g);
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    if (!g_getenv("QTEST_FAKE_LIBUSB") || !qtest_has_device("usb-host") ||
        !qtest_has_device("piix3-usb-uhci")) {
        g_test_skip("no usb-host, no UHCI, or no stand-in for libusb");
        return 0;
    }
    dir = g_dir_make_tmp("usb-host-test-XXXXXX", NULL);
    g_assert(dir);
    g_setenv("FAKE_LIBUSB_DIR", dir, true);

    for (int i = 0; i < ARRAY_SIZE(calls); i++) {
        qtest_add_data_func(calls[i].path, &calls[i], test_call);
    }
    qtest_add_func("/usb-host/reset-order", test_reset_order);
    qtest_add_func("/usb-host/cancel", test_cancel);
    qtest_add_func("/usb-host/unplug", test_unplug);
    qtest_add_func("/usb-host/quit", test_quit);
    qtest_add_func("/usb-host/reset-fails", test_reset_fails);
    ret = g_test_run();

    drop("log");
    drop("hold");
    drop("fail");
    g_rmdir(dir);
    g_free(dir);
    return ret;
}
