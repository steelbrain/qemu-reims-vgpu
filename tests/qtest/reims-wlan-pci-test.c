/*
 * QTest testcase for reims-wlan-pci, reims-vgpu's Wi-Fi chip model
 *
 * The device's PCI power management: version 1.2 of the capability, whose
 * state field the guest writes to move the chip between D0 and D3hot, with
 * No_Soft_Reset set, since a move back to D0 keeps the chip's state.
 *
 * Its config space: the capabilities end below the library's method
 * registers, 0xe8 to 0xff, which read zero.
 *
 * Its PCI Express capability: an endpoint's on a PCIe bus, first in the
 * capability list, and none on a conventional bus.
 *
 * Its ACPI node: Device (ARPT) under its root port's node, in place of QEMU's
 * S<devfn>, holding _ADR and a PCI_Config region over the method registers,
 * and defining in the port's node the stubs DPWR and DISO, which return their
 * argument, and DWAK.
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
#include "hw/pci/pcie_regs.h"

#define WLAN_DEVICE "reims-wlan-pci"
#define WLAN_SLOT 0x1c

/*
 * The library's method registers, RVG_WIRELESS_CONFIG_METHOD_ARGC to
 * RVG_WIRELESS_CONFIG_METHOD_NAME's last byte, where the node's stubs write.
 */
#define WLAN_METHOD_REGS 0xe8
#define WLAN_METHOD_REGS_END 0x100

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

/*
 * The bytes the capability at offset takes in QEMU's config space, by its
 * ID; 0 for an ID this test does not know, which a new capability teaches it.
 */
static uint8_t capability_size(QPCIDevice *dev, uint8_t offset)
{
    uint16_t flags;

    switch (qpci_config_readb(dev, offset + PCI_CAP_LIST_ID)) {
    case PCI_CAP_ID_PM:
        return PCI_PM_SIZEOF;
    case PCI_CAP_ID_MSI:
        flags = qpci_config_readw(dev, offset + PCI_MSI_FLAGS);
        if (flags & PCI_MSI_FLAGS_MASKBIT) {
            return (flags & PCI_MSI_FLAGS_64BIT ? PCI_MSI_PENDING_64 :
                    PCI_MSI_PENDING_32) + 4;
        }
        return (flags & PCI_MSI_FLAGS_64BIT ? PCI_MSI_DATA_64 :
                PCI_MSI_DATA_32) + 2;
    case PCI_CAP_ID_EXP:
        return PCI_EXP_VER2_SIZEOF;
    }
    return 0;
}

/*
 * Every capability lies between the header and the method registers, so the
 * stubs' writes reach no capability; the method registers read zero, and
 * still read zero after a write, since the library takes the writes and
 * config space keeps none of them.
 */
static void test_config_space(void)
{
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    uint8_t offset, size;
    uint32_t reg;
    int n = 0;

    if (!qtest_has_device(WLAN_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    qts = qtest_init(WLAN_ARGS);
    bus = qpci_new_pc(qts, NULL);
    dev = qpci_device_find(bus, QPCI_DEVFN(WLAN_SLOT, 0));
    g_assert(dev);

    g_assert(qpci_config_readw(dev, PCI_STATUS) & PCI_STATUS_CAP_LIST);
    for (offset = qpci_config_readb(dev, PCI_CAPABILITY_LIST); offset;
         offset = qpci_config_readb(dev, offset + PCI_CAP_LIST_NEXT)) {
        g_assert_cmpint(++n, <, 48);
        size = capability_size(dev, offset);
        g_assert_cmpuint(size, !=, 0);
        g_assert_cmphex(offset, >=, PCI_STD_HEADER_SIZEOF);
        g_assert_cmphex(offset + size, <=, WLAN_METHOD_REGS);
    }
    /* PM, MSI and PCIe: q35's root complex is a PCIe bus. */
    g_assert_cmpint(n, ==, 3);

    for (reg = WLAN_METHOD_REGS; reg < WLAN_METHOD_REGS_END; reg += 4) {
        g_assert_cmphex(qpci_config_readl(dev, reg), ==, 0);
        qpci_config_writel(dev, reg, 0xffffffff);
        g_assert_cmphex(qpci_config_readl(dev, reg), ==, 0);
    }

    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(qts);
}

/* The device's capability list holds the offsets of want, 0-ended, in order. */
static void assert_capability_list(QPCIDevice *dev, const uint8_t *want)
{
    uint8_t offset = qpci_config_readb(dev, PCI_CAPABILITY_LIST);
    int i;

    for (i = 0; want[i]; i++) {
        g_assert_cmphex(offset, ==, want[i]);
        offset = qpci_config_readb(dev, offset + PCI_CAP_LIST_NEXT);
    }
    g_assert_cmphex(offset, ==, 0);
}

/* The Device/Port type of the device's PCI Express capability at exp. */
static uint16_t pcie_type(QPCIDevice *dev, uint8_t exp)
{
    return (qpci_config_readw(dev, exp + PCI_EXP_FLAGS) &
            PCI_EXP_FLAGS_TYPE) >> 4;
}

/*
 * Behind a root port the device has the PCI Express capability of an
 * endpoint at 0xac, and on q35's root complex that of an integrated
 * endpoint, the list running 0xac, 0x58, 0x48 on both; on a conventional bus
 * it has none, the list running 0x58, 0x48.
 */
static void test_pcie(void)
{
    static const uint8_t express[] = { 0xac, 0x58, 0x48, 0 };
    static const uint8_t conventional[] = { 0x58, 0x48, 0 };
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *port, *dev;

    if (!qtest_has_device(WLAN_DEVICE) ||
        !qtest_has_device("pcie-root-port") || !qtest_has_machine("pc")) {
        g_test_skip("the device, a root port or the pc machine is not built");
        return;
    }

    /* Behind a root port, whose secondary bus the test numbers 1. */
    qts = qtest_init("-M q35 -nodefaults "
                     "-device pcie-root-port,id=rp,bus=pcie.0,addr=1c.0,"
                     "chassis=9,slot=9 "
                     "-device " WLAN_DEVICE ",bus=rp,"
                     "x-device-id=0x1234,x-chip-id=0x4364");
    bus = qpci_new_pc(qts, NULL);
    port = qpci_device_find(bus, QPCI_DEVFN(WLAN_SLOT, 0));
    g_assert(port);
    qpci_config_writeb(port, PCI_SECONDARY_BUS, 1);
    qpci_config_writeb(port, PCI_SUBORDINATE_BUS, 1);
    /* Bus 1, device 0, function 0: libqos puts devfn's high bits in the bus. */
    dev = qpci_device_find(bus, 1 << 8);
    g_assert(dev);
    assert_capability_list(dev, express);
    g_assert_cmphex(find_capability(dev, PCI_CAP_ID_EXP), ==, 0xac);
    g_assert_cmphex(pcie_type(dev, 0xac), ==, PCI_EXP_TYPE_ENDPOINT);
    g_free(dev);
    g_free(port);
    qpci_free_pc(bus);
    qtest_quit(qts);

    /* On the root complex. */
    qts = qtest_init(WLAN_ARGS);
    bus = qpci_new_pc(qts, NULL);
    dev = qpci_device_find(bus, QPCI_DEVFN(WLAN_SLOT, 0));
    g_assert(dev);
    assert_capability_list(dev, express);
    g_assert_cmphex(pcie_type(dev, 0xac), ==, PCI_EXP_TYPE_RC_END);
    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(qts);

    /* On the pc machine's conventional PCI bus. */
    qts = qtest_init("-M pc -nodefaults -device " WLAN_DEVICE ",addr=04.0,"
                     "x-device-id=0x1234,x-chip-id=0x4364");
    bus = qpci_new_pc(qts, NULL);
    dev = qpci_device_find(bus, QPCI_DEVFN(4, 0));
    g_assert(dev);
    assert_capability_list(dev, conventional);
    g_assert_cmphex(find_capability(dev, PCI_CAP_ID_EXP), ==, 0);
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
 * Device (NAME) in the table: the offset of its DeviceOp, in *body the offset
 * of what it holds, after its name, and in *end the offset its package ends
 * at; -1 where there is none.
 */
static int find_device(const uint8_t *aml, uint32_t len, const char *name,
                       uint32_t *body, uint32_t *end)
{
    uint32_t i;
    int size;

    for (i = 0; i + 8 <= len; i++) {
        if (aml[i] == 0x5b && aml[i + 1] == 0x82) {
            uint32_t pkg = pkg_length(aml + i + 2, &size);

            if (i + 2 + size + 4 <= len &&
                !memcmp(aml + i + 2 + size, name, 4)) {
                *body = i + 2 + size + 4;
                *end = i + 2 + pkg;
                return i;
            }
        }
    }
    return -1;
}

/*
 * Method (NAME) between start and end, NAME as its NameString's bytes (a
 * parent prefix included): its MethodFlags byte (its argument count, and
 * 0x08 where it is serialized), or -1 where there is none; in *body the
 * offset of its terms and in *mend the offset its package ends at.
 */
static int find_method(const uint8_t *aml, uint32_t start, uint32_t end,
                       const char *name, uint32_t *body, uint32_t *mend)
{
    size_t n = strlen(name);
    uint32_t i, pkg;
    int size;

    for (i = start; i + 3 + n <= end; i++) {
        if (aml[i] == 0x14) {
            pkg = pkg_length(aml + i + 1, &size);
            if (i + 1 + size + n + 1 <= end &&
                !memcmp(aml + i + 1 + size, name, n)) {
                *body = i + 1 + size + n + 1;
                *mend = i + 1 + pkg;
                return aml[i + 1 + size + n];
            }
        }
    }
    return -1;
}

/* Whether the bytes of what lie between start and end. */
static bool holds(const uint8_t *aml, uint32_t start, uint32_t end,
                  const uint8_t *what, size_t size)
{
    uint32_t i;

    for (i = start; i + size <= end; i++) {
        if (!memcmp(aml + i, what, size)) {
            return true;
        }
    }
    return false;
}

/*
 * Behind a root port at 1c.0, QEMU's DSDT gives the device Device (ARPT)
 * inside the port's node, SE0_, and no node of QEMU's name for it, S00_,
 * there. ARPT holds Name (_ADR, Zero) first, then OperationRegion (WLMC,
 * PCI_Config, 0xe8, 0x18) over the method registers, its field naming the
 * returned value's register MRET. Its package defines, with the parent
 * prefix, so in SE0_, the serialized stubs DPWR and DISO of one argument and
 * DWAK of none, and no method of its own. Each stub stores its name through
 * ^ARPT.MNAM; DPWR and DISO store Arg0 through ^ARPT.MRET and return Arg0,
 * DWAK does neither.
 */
static void test_acpi_name(void)
{
    static const uint8_t adr[] = { 0x08, '_', 'A', 'D', 'R', 0x00 };
    static const uint8_t region[] = {
        0x5b, 0x80, 'W', 'L', 'M', 'C', 0x02, 0x0a, WLAN_METHOD_REGS,
        0x0a, WLAN_METHOD_REGS_END - WLAN_METHOD_REGS,
    };
    static const uint8_t mret_field[] = { 'M', 'R', 'E', 'T', 0x20 };
    /* Store (Arg0, ^ARPT.MRET), Return (Arg0), and ^ARPT.MNAM. */
    static const uint8_t echo_store[] = {
        0x70, 0x68, '^', 0x2e, 'A', 'R', 'P', 'T', 'M', 'R', 'E', 'T',
    };
    static const uint8_t echo_return[] = { 0xa4, 0x68 };
    static const uint8_t mnam[] = {
        '^', 0x2e, 'A', 'R', 'P', 'T', 'M', 'N', 'A', 'M',
    };
    static const struct {
        const char *name;
        int flags;
        bool echo;
    } stubs[] = {
        { "DPWR", 0x09, true }, { "DISO", 0x09, true }, { "DWAK", 0x08, false },
    };
    QTestState *qts;
    QFWCFG *fw_cfg;
    uint8_t *tables, *dsdt = NULL;
    size_t size, i;
    uint32_t len = 0, port_body, port_end, body, end, mbody, mend;
    int port, dev;
    char prefixed[6];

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

    port = find_device(dsdt, len, "SE0_", &port_body, &port_end);
    g_assert_cmpint(port, >=, 0);
    dev = find_device(dsdt, len, "ARPT", &body, &end);
    g_assert_cmpint(dev, >, port);
    g_assert_cmpuint(end, <=, port_end);
    g_assert_cmpuint(body + sizeof(adr), <=, end);
    g_assert(!memcmp(dsdt + body, adr, sizeof(adr)));
    g_assert(holds(dsdt, body, end, region, sizeof(region)));
    g_assert(holds(dsdt, body, end, mret_field, sizeof(mret_field)));
    for (i = 0; i < ARRAY_SIZE(stubs); i++) {
        snprintf(prefixed, sizeof(prefixed), "^%s", stubs[i].name);
        g_assert_cmpint(find_method(dsdt, body, end, prefixed, &mbody, &mend),
                        ==, stubs[i].flags);
        g_assert_cmpuint(mend, <=, end);
        g_assert_cmpint(find_method(dsdt, port_body, port_end, stubs[i].name,
                                    &mbody, &mend), ==, -1);
        /* A failed search sets nothing: mbody and mend are the stub's. */
        g_assert(holds(dsdt, mbody, mend, mnam, sizeof(mnam)));
        g_assert(holds(dsdt, mbody, mend, echo_store, sizeof(echo_store)) ==
                 stubs[i].echo);
        g_assert(holds(dsdt, mbody, mend, echo_return, sizeof(echo_return)) ==
                 stubs[i].echo);
    }
    g_assert(!holds(dsdt, port_body, port_end, (const uint8_t *)"S00_", 4));

    g_free(tables);
    pc_fw_cfg_uninit(fw_cfg);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-wlan-pci/power-management", test_power_management);
    qtest_add_func("/reims-wlan-pci/config-space", test_config_space);
    qtest_add_func("/reims-wlan-pci/pcie", test_pcie);
    qtest_add_func("/reims-wlan-pci/acpi-name", test_acpi_name);
    return g_test_run();
}
