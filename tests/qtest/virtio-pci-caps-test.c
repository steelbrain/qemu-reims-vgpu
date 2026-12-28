/*
 * QTest testcase for what macOS's virtio PCI driver needs of the devices
 *
 * x-ascending-capabilities: macOS 27's virtio PCI transport revisits PCI_CFG
 * and NOTIFY forever on a capability list whose links go down in address, so
 * vmapple turns the property on for virtio-net-pci, virtio-serial-pci and
 * virtio-sound-pci: each capability keeps its contents and offset, and the list
 * links them in address order.
 *
 * Queue sizes: the driver works out the used ring's place from the start of the
 * queue's memory in two ways, which part where that memory does not start on a
 * page. It gets pages of its own where twice its size is over a page, and an
 * arm64 guest's page is 16 KiB.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "qobject/qdict.h"
#include "hw/pci/pci_regs.h"

#define CAPS_MAX 48

typedef struct {
    const char *name;
    const char *options;
    int queues;
} CapsDevice;

/* The offsets of the device's capabilities at 05.0, in its list's order. */
static int caps(const CapsDevice *d, bool ascending, uint8_t *offsets)
{
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    uint8_t offset;
    int n = 0;

    qts = qtest_initf("-nodefaults -audiodev none,id=snd "
                      "-device %s%s,addr=05.0,x-ascending-capabilities=%s",
                      d->name, d->options, ascending ? "on" : "off");
    bus = qpci_new_pc(qts, NULL);
    dev = qpci_device_find(bus, QPCI_DEVFN(0x5, 0x0));
    g_assert(dev);
    g_assert(qpci_config_readw(dev, PCI_STATUS) & PCI_STATUS_CAP_LIST);
    for (offset = qpci_config_readb(dev, PCI_CAPABILITY_LIST); offset;
         offset = qpci_config_readb(dev, offset + PCI_CAP_LIST_NEXT)) {
        g_assert_cmpint(n, <, CAPS_MAX);
        offsets[n++] = offset;
    }
    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(qts);
    return n;
}

/*
 * With the property on, the list holds the capabilities it holds with it
 * off, each at its own offset, linked in address order.
 */
static void test_ascending(gconstpointer data)
{
    const CapsDevice *d = data;
    uint8_t on[CAPS_MAX], off[CAPS_MAX];
    int n_on, n_off, i, j;

    if (!qtest_has_device(d->name)) {
        g_test_skip("the device is not built");
        return;
    }
    n_on = caps(d, true, on);
    n_off = caps(d, false, off);
    g_assert_cmpint(n_on, >, 1);
    g_assert_cmpint(n_on, ==, n_off);
    for (i = 0; i < n_on; i++) {
        if (i) {
            g_assert_cmphex(on[i - 1], <, on[i]);
        }
        for (j = 0; j < n_off && off[j] != on[i]; j++) {
        }
        g_assert_cmpint(j, <, n_off);
    }
}

/* The bytes macOS's driver allocates for a queue of @num entries. */
static unsigned queue_memory(unsigned num)
{
    return QEMU_ALIGN_DOWN(num * 18 + 5 + 4096, 4096) + num * 8 + 6;
}

/* Each queue's memory is large enough to start on an arm64 guest's page. */
static void test_queue_sizes(gconstpointer data)
{
    const CapsDevice *d = data;
    QTestState *qts;
    int i;

    if (!qtest_has_device(d->name)) {
        g_test_skip("the device is not built");
        return;
    }
    qts = qtest_initf("-nodefaults -audiodev none,id=snd "
                      "-drive driver=null-co,if=none,id=disk "
                      "-device %s%s,id=dev", d->name, d->options);
    for (i = 0; i < d->queues; i++) {
        QDict *r = qtest_qmp(qts, "{'execute': 'x-query-virtio-queue-status',"
                             " 'arguments': {'path':"
                             " '/machine/peripheral/dev/virtio-backend',"
                             " 'queue': %d}}", i);
        int64_t num;

        g_assert(qdict_haskey(r, "return"));
        num = qdict_get_int(qdict_get_qdict(r, "return"), "vring-num");
        g_test_message("queue %d has %d entries", i, (int)num);
        g_assert_cmpuint(2 * queue_memory(num) + 16, >, 16 * KiB);
        qobject_unref(r);
    }
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    static const CapsDevice sound = { "virtio-sound-pci", ",audiodev=snd", 4 };
    static const CapsDevice net = { "virtio-net-pci", "", 2 };
    static const CapsDevice blk = { "virtio-blk-pci", ",drive=disk", 1 };
    /* Two queues for each port, and two for control */
    static const CapsDevice serial = { "virtio-serial-pci", ",max_ports=2", 6 };

    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/virtio-pci-caps/sound/ascending", &sound,
                        test_ascending);
    qtest_add_data_func("/virtio-pci-caps/net/ascending", &net,
                        test_ascending);
    qtest_add_data_func("/virtio-pci-caps/serial/ascending", &serial,
                        test_ascending);
    qtest_add_data_func("/virtio-pci-caps/sound/queue-sizes", &sound,
                        test_queue_sizes);
    /* The data queues: vmapple offers no control queue */
    qtest_add_data_func("/virtio-pci-caps/net/queue-sizes", &net,
                        test_queue_sizes);
    qtest_add_data_func("/virtio-pci-caps/blk/queue-sizes", &blk,
                        test_queue_sizes);
    qtest_add_data_func("/virtio-pci-caps/serial/queue-sizes", &serial,
                        test_queue_sizes);
    return g_test_run();
}
