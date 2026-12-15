/*
 * QTest testcase for reims-wlan-pci, reims-vgpu's Wi-Fi chip model
 *
 * The device's PCI power management: version 1.2 of the capability, whose
 * state field the guest writes to move the chip between D0 and D3hot, with
 * No_Soft_Reset set, since a move back to D0 keeps the chip's state.
 *
 * Its ACPI node: Device (ARPT) under its root port's node, holding _ADR
 * alone, in place of QEMU's S<devfn>.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "libqos/fw_cfg.h"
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

/* An AML PkgLength at p: its value, and in *size the bytes it takes. */
static uint32_t pkg_length(const uint8_t *p, int *size)
{
    int n = p[0] >> 6, i;
    uint32_t len = n ? p[0] & 0x0f : p[0] & 0x3f;

    for (i = 1; i <= n; i++) {
        len |= (uint32_t)p[i] << (4 + 8 * (i - 1));
    }
    *size = n + 1;
    return len;
}

/*
 * Device (NAME) in the table: the offset of its DeviceOp, and in *end the
 * offset its package ends at; -1 where there is none.
 */
static int find_device(const uint8_t *aml, uint32_t len, const char *name,
                       uint32_t *end)
{
    uint32_t i;
    int size;

    for (i = 0; i + 8 <= len; i++) {
        if (aml[i] == 0x5b && aml[i + 1] == 0x82) {
            uint32_t pkg = pkg_length(aml + i + 2, &size);

            if (i + 2 + size + 4 <= len &&
                !memcmp(aml + i + 2 + size, name, 4)) {
                *end = i + 2 + pkg;
                return i;
            }
        }
    }
    return -1;
}

/*
 * Behind a root port at 1c.0, QEMU's DSDT gives the device Device (ARPT)
 * holding Name (_ADR, Zero) alone, inside the port's node, SE0_, and no node
 * of QEMU's name for it, S00_, there.
 */
static void test_acpi_name(void)
{
    static const uint8_t arpt[] = {
        0x5b, 0x82, 0x0b, 'A', 'R', 'P', 'T', 0x08, '_', 'A', 'D', 'R', 0x00,
    };
    QTestState *qts;
    QFWCFG *fw_cfg;
    uint8_t *tables, *dsdt = NULL;
    size_t size, i;
    uint32_t len = 0, port_end, end;
    int port, dev;

    if (!qtest_has_device(WLAN_DEVICE) ||
        !qtest_has_device("pcie-root-port")) {
        g_test_skip("the device or a root port is not built");
        return;
    }
    qts = qtest_init("-M q35 -nodefaults "
                     "-device pcie-root-port,id=rp,bus=pcie.0,addr=1c.0,"
                     "chassis=9,slot=9 "
                     "-device " WLAN_DEVICE ",bus=rp,"
                     "x-device-id=0x1234,x-chip-id=0x4364");
    fw_cfg = pc_fw_cfg_init(qts);
    tables = g_malloc0(1 << 20);
    size = qfw_cfg_get_file(fw_cfg, "etc/acpi/tables", tables, 1 << 20);
    g_assert_cmpuint(size, >, 0);
    g_assert_cmpuint(size, <=, 1 << 20);
    for (i = 0; i + 8 <= size; i++) {
        if (!memcmp(tables + i, "DSDT", 4)) {
            dsdt = tables + i;
            len = ldl_le_p(dsdt + 4);
            break;
        }
    }
    g_assert(dsdt);
    g_assert_cmpuint(len, >, 36);
    g_assert_cmpuint(dsdt - tables + len, <=, size);

    port = find_device(dsdt, len, "SE0_", &port_end);
    g_assert_cmpint(port, >=, 0);
    dev = find_device(dsdt, len, "ARPT", &end);
    g_assert_cmpint(dev, >, port);
    g_assert_cmpuint(end, <=, port_end);
    g_assert_cmpuint(end - dev, ==, sizeof(arpt));
    g_assert(!memcmp(dsdt + dev, arpt, sizeof(arpt)));
    for (i = port; i + 4 <= port_end; i++) {
        g_assert(memcmp(dsdt + i, "S00_", 4));
    }

    g_free(tables);
    pc_fw_cfg_uninit(fw_cfg);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-wlan-pci/power-management", test_power_management);
    qtest_add_func("/reims-wlan-pci/acpi-name", test_acpi_name);
    return g_test_run();
}
