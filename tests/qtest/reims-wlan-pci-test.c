/*
 * QTest testcase for reims-wlan-pci, reims-vgpu's Wi-Fi chip model
 *
 * The device's PCI power management: version 1.2 of the capability, whose
 * state field the guest writes to move the chip between D0 and D3hot, with
 * No_Soft_Reset set, since a move back to D0 keeps the chip's state.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci_regs.h"

#define WLAN_DEVICE "reims-wlan-pci"
#define WLAN_SLOT 0x1c

/* The chip's identity has no default; any will do for its PCI side. */
#define WLAN_ARGS "-M q35 -nodefaults -device " WLAN_DEVICE ",addr=1c.0," \
                  "x-device-id=0x1234,x-chip-id=0x4364"

/* The offset of the device's capability of the given ID, or 0. */
static uint8_t find_capability(QPCIDevice *dev, uint8_t id)
{
    uint8_t offset;
    int n = 0;

    g_assert(qpci_config_readw(dev, PCI_STATUS) & PCI_STATUS_CAP_LIST);
    for (offset = qpci_config_readb(dev, PCI_CAPABILITY_LIST); offset;
         offset = qpci_config_readb(dev, offset + PCI_CAP_LIST_NEXT)) {
        g_assert_cmpint(++n, <, 48);
        if (qpci_config_readb(dev, offset + PCI_CAP_LIST_ID) == id) {
            return offset;
        }
    }
    return 0;
}

/*
 * The capability says version 1.2, comes up in D0 with No_Soft_Reset set,
 * and takes the guest's moves to D3hot and back to D0, No_Soft_Reset staying
 * set; PME enable takes a write and its clearing.
 */
static void test_power_management(void)
{
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    uint8_t pm;
    uint16_t pmcsr;

    if (!qtest_has_device(WLAN_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    qts = qtest_init(WLAN_ARGS);
    bus = qpci_new_pc(qts, NULL);
    dev = qpci_device_find(bus, QPCI_DEVFN(WLAN_SLOT, 0));
    g_assert(dev);

    pm = find_capability(dev, PCI_CAP_ID_PM);
    g_assert_cmphex(pm, !=, 0);
    g_assert_cmphex(qpci_config_readw(dev, pm + PCI_PM_PMC) &
                    PCI_PM_CAP_VER_MASK, ==, PCI_PM_CAP_VER_1_2);

    pmcsr = qpci_config_readw(dev, pm + PCI_PM_CTRL);
    g_assert_cmphex(pmcsr & PCI_PM_CTRL_STATE_MASK, ==, 0);
    g_assert_cmphex(pmcsr & PCI_PM_CTRL_NO_SOFT_RESET, ==,
                    PCI_PM_CTRL_NO_SOFT_RESET);

    qpci_config_writew(dev, pm + PCI_PM_CTRL, 3);
    pmcsr = qpci_config_readw(dev, pm + PCI_PM_CTRL);
    g_assert_cmphex(pmcsr & PCI_PM_CTRL_STATE_MASK, ==, 3);
    g_assert_cmphex(pmcsr & PCI_PM_CTRL_NO_SOFT_RESET, ==,
                    PCI_PM_CTRL_NO_SOFT_RESET);

    qpci_config_writew(dev, pm + PCI_PM_CTRL, 0);
    pmcsr = qpci_config_readw(dev, pm + PCI_PM_CTRL);
    g_assert_cmphex(pmcsr & PCI_PM_CTRL_STATE_MASK, ==, 0);
    g_assert_cmphex(pmcsr & PCI_PM_CTRL_NO_SOFT_RESET, ==,
                    PCI_PM_CTRL_NO_SOFT_RESET);

    qpci_config_writew(dev, pm + PCI_PM_CTRL, PCI_PM_CTRL_PME_ENABLE);
    g_assert_cmphex(qpci_config_readw(dev, pm + PCI_PM_CTRL) &
                    PCI_PM_CTRL_PME_ENABLE, ==, PCI_PM_CTRL_PME_ENABLE);
    qpci_config_writew(dev, pm + PCI_PM_CTRL, 0);
    g_assert_cmphex(qpci_config_readw(dev, pm + PCI_PM_CTRL) &
                    PCI_PM_CTRL_PME_ENABLE, ==, 0);

    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-wlan-pci/power-management", test_power_management);
    return g_test_run();
}
