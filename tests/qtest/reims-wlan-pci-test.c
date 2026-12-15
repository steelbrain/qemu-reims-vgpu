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
 * Its interrupt: once the chip's firmware is up and its mailbox interrupt
 * unmasked, the driver's mailbox data raises it, and its write-1-to-clear
 * lowers it. MSI off, it is INTx at its level; MSI on, an MSI at its rise and
 * INTx low. Turning MSI on while it is raised lowers INTx, and turning MSI
 * off while it is raised raises INTx again.
 *
 * One per bus: realize refuses a second device on a bus, whose ACPI node
 * would take the first's name, and takes two behind two ports.
 *
 * Its MAC: realize refuses a group address.
 *
 * The ACPI methods' calls: a stub's writes to the method registers, the
 * count, the arguments, the returned value and the name, reach the library,
 * which reports each call by name and arguments in its counts.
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
#define WLAN_IDENTITY "x-device-id=0x1234,x-chip-id=0x4364"
#define WLAN_ARGS "-M q35 -nodefaults -device " WLAN_DEVICE ",addr=1c.0," \
                  WLAN_IDENTITY

/*
 * The chip's bring-up, as reims-vgpu-wireless's tests make it: the first
 * register window on the ARM core's wrapper, the core halted, a 64-byte
 * image and its last RAM word written, then the core released.
 */
#define WLAN_CONFIG_WINDOW_A 0x80
#define WLAN_ARM_WRAPPER 0x18102000
#define WLAN_IO_CONTROL 0x408
#define WLAN_RESET_CONTROL 0x800
#define WLAN_RAM_BASE 0x160000
#define WLAN_RAM_LAST_WORD 0x31fffc

/* The PCIe core's mailbox, at BAR 0's 0x2000, and the driver's data word. */
#define WLAN_MAILBOX_STATUS 0x2048
#define WLAN_MAILBOX_MASK 0x204c
#define WLAN_DOORBELL_1 0x2144
#define WLAN_MAILBOX_UNMASKED 0x00ff0300
#define WLAN_STATUS_MAILBOX_DATA 0x100
#define WLAN_HOST_MAILBOX_DATA 0x1700a0

/* The MSI capability, 64-bit, one vector. */
#define WLAN_MSI 0x58
/* Guest RAM the MSI message is aimed at, so the test reads what it wrote. */
#define WLAN_MSI_TARGET 0x100000
#define WLAN_MSI_DATA 0x4567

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

typedef struct WlanChip {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar regs;
    QPCIBar mem;
} WlanChip;

/*
 * The chip at 1c.0 with its BARs mapped, its firmware up and its mailbox
 * interrupt unmasked, MSI aimed at WLAN_MSI_TARGET and off.
 */
static bool wlan_chip_up(WlanChip *c)
{
    int i;

    if (!qtest_has_device(WLAN_DEVICE)) {
        g_test_skip("the device is not built");
        return false;
    }
    c->qts = qtest_init(WLAN_ARGS);
    c->bus = qpci_new_pc(c->qts, NULL);
    c->dev = qpci_device_find(c->bus, QPCI_DEVFN(WLAN_SLOT, 0));
    g_assert(c->dev);
    qpci_device_enable(c->dev);
    c->regs = qpci_iomap(c->dev, 0, NULL);
    c->mem = qpci_iomap(c->dev, 2, NULL);

    qpci_config_writel(c->dev, WLAN_CONFIG_WINDOW_A, WLAN_ARM_WRAPPER);
    qpci_io_writel(c->dev, c->regs, WLAN_IO_CONTROL, 0x23);
    qpci_io_writel(c->dev, c->regs, WLAN_RESET_CONTROL, 1);
    for (i = 0; i < 16; i++) {
        qpci_io_writel(c->dev, c->mem, WLAN_RAM_BASE + i * 4, 0xdeadbeef);
    }
    qpci_io_writel(c->dev, c->mem, WLAN_RAM_LAST_WORD, 0xffff0000);
    qpci_io_writel(c->dev, c->regs, WLAN_IO_CONTROL, 0x3);
    qpci_io_writel(c->dev, c->regs, WLAN_RESET_CONTROL, 0);
    qpci_io_writel(c->dev, c->regs, WLAN_IO_CONTROL, 0x1);
    qpci_io_writel(c->dev, c->regs, WLAN_MAILBOX_MASK, WLAN_MAILBOX_UNMASKED);

    g_assert(qpci_config_readw(c->dev, WLAN_MSI + PCI_MSI_FLAGS) &
             PCI_MSI_FLAGS_64BIT);
    qpci_config_writel(c->dev, WLAN_MSI + PCI_MSI_ADDRESS_LO,
                       WLAN_MSI_TARGET);
    qpci_config_writel(c->dev, WLAN_MSI + PCI_MSI_ADDRESS_HI, 0);
    qpci_config_writew(c->dev, WLAN_MSI + PCI_MSI_DATA_64, WLAN_MSI_DATA);
    qtest_writel(c->qts, WLAN_MSI_TARGET, 0);
    return true;
}

static void wlan_chip_down(WlanChip *c)
{
    qpci_iounmap(c->dev, c->regs);
    qpci_iounmap(c->dev, c->mem);
    g_free(c->dev);
    qpci_free_pc(c->bus);
    qtest_quit(c->qts);
}

/* The driver's mailbox data, which raises the chip's interrupt. */
static void wlan_raise(WlanChip *c)
{
    qpci_io_writel(c->dev, c->mem, WLAN_HOST_MAILBOX_DATA, 1);
    qpci_io_writel(c->dev, c->regs, WLAN_DOORBELL_1, 1);
    g_assert_cmphex(qpci_io_readl(c->dev, c->regs, WLAN_MAILBOX_STATUS) &
                    WLAN_STATUS_MAILBOX_DATA, ==, WLAN_STATUS_MAILBOX_DATA);
}

/* The driver's write-1-to-clear, which lowers it. */
static void wlan_lower(WlanChip *c)
{
    qpci_io_writel(c->dev, c->regs, WLAN_MAILBOX_STATUS,
                   WLAN_STATUS_MAILBOX_DATA);
    g_assert_cmphex(qpci_io_readl(c->dev, c->regs, WLAN_MAILBOX_STATUS) &
                    WLAN_STATUS_MAILBOX_DATA, ==, 0);
}

/* MSI on or off, as the guest's driver writes the enable bit. */
static void wlan_msi(WlanChip *c, bool on)
{
    uint16_t flags = qpci_config_readw(c->dev, WLAN_MSI + PCI_MSI_FLAGS);

    flags = on ? flags | PCI_MSI_FLAGS_ENABLE : flags & ~PCI_MSI_FLAGS_ENABLE;
    qpci_config_writew(c->dev, WLAN_MSI + PCI_MSI_FLAGS, flags);
}

/* INTx's level, as the config status's interrupt bit shows it. */
static bool wlan_intx(WlanChip *c)
{
    return qpci_config_readw(c->dev, PCI_STATUS) & PCI_STATUS_INTERRUPT;
}

/* What the MSI target holds: the message's data after an MSI, else 0. */
static uint32_t wlan_msi_sent(WlanChip *c)
{
    uint32_t v = qtest_readl(c->qts, WLAN_MSI_TARGET);

    qtest_writel(c->qts, WLAN_MSI_TARGET, 0);
    return v;
}

/*
 * The interrupt raised with MSI off, then MSI on: INTx goes low, and stays
 * low through the lowering and MSI's turning off; with MSI on, a rise sends
 * the MSI and leaves INTx low.
 */
static void test_msi_on_while_asserted(void)
{
    WlanChip c;

    if (!wlan_chip_up(&c)) {
        return;
    }
    g_assert(!wlan_intx(&c));
    wlan_raise(&c);
    g_assert(wlan_intx(&c));
    g_assert_cmphex(wlan_msi_sent(&c), ==, 0);
    wlan_msi(&c, true);
    g_assert(!wlan_intx(&c));
    wlan_lower(&c);
    g_assert(!wlan_intx(&c));
    wlan_raise(&c);
    g_assert_cmphex(wlan_msi_sent(&c), ==, WLAN_MSI_DATA);
    g_assert(!wlan_intx(&c));
    wlan_lower(&c);
    wlan_msi(&c, false);
    g_assert(!wlan_intx(&c));
    g_assert_cmphex(wlan_msi_sent(&c), ==, 0);
    wlan_chip_down(&c);
}

/*
 * MSI turned off while the interrupt is raised raises INTx, whether the
 * interrupt rose with MSI on or before MSI was turned on; the lowering then
 * lowers INTx.
 */
static void test_msi_off_while_asserted(void)
{
    WlanChip c;

    if (!wlan_chip_up(&c)) {
        return;
    }
    wlan_msi(&c, true);
    wlan_raise(&c);
    g_assert_cmphex(wlan_msi_sent(&c), ==, WLAN_MSI_DATA);
    g_assert(!wlan_intx(&c));
    wlan_msi(&c, false);
    g_assert(wlan_intx(&c));
    wlan_lower(&c);
    g_assert(!wlan_intx(&c));

    wlan_raise(&c);
    g_assert(wlan_intx(&c));
    wlan_msi(&c, true);
    g_assert(!wlan_intx(&c));
    wlan_msi(&c, false);
    g_assert(wlan_intx(&c));
    wlan_lower(&c);
    g_assert(!wlan_intx(&c));
    g_assert_cmphex(wlan_msi_sent(&c), ==, 0);
    wlan_chip_down(&c);
}

/* QEMU started with args refuses to: it exits with status 1. */
static void assert_refused(const char *args)
{
    QTestState *qts = qtest_init_ext(NULL, args, NULL, false);
    int i;

    for (i = 0; i < 300 && qtest_probe_child(qts); i++) {
        g_usleep(100 * 1000);
    }
    qtest_set_expected_status(qts, 1);
    qtest_quit(qts);
}

/*
 * A second device on the bus of a first is refused; two behind two root
 * ports, each its port's only one, are taken.
 */
static void test_one_per_bus(void)
{
    QTestState *qts;

    if (!qtest_has_device(WLAN_DEVICE) ||
        !qtest_has_device("pcie-root-port")) {
        g_test_skip("the device or a root port is not built");
        return;
    }
    assert_refused("-M q35 -nodefaults "
                   "-device " WLAN_DEVICE ",addr=1c.0," WLAN_IDENTITY " "
                   "-device " WLAN_DEVICE ",addr=1d.0," WLAN_IDENTITY);
    qts = qtest_init("-M q35 -nodefaults "
                     "-device pcie-root-port,id=rp1,bus=pcie.0,addr=1c.0,"
                     "chassis=9,slot=9 "
                     "-device pcie-root-port,id=rp2,bus=pcie.0,addr=1d.0,"
                     "chassis=10,slot=10 "
                     "-device " WLAN_DEVICE ",bus=rp1," WLAN_IDENTITY " "
                     "-device " WLAN_DEVICE ",bus=rp2," WLAN_IDENTITY);
    qtest_quit(qts);
}

/* A group address as the chip's MAC is refused. */
static void test_multicast_mac(void)
{
    if (!qtest_has_device(WLAN_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    assert_refused("-M q35 -nodefaults -device " WLAN_DEVICE ",addr=1c.0,"
                   "mac=01:00:5e:00:00:01," WLAN_IDENTITY);
}

/*
 * The stubs' writes for DPWR(1), which echoes, and DWAK(), through the
 * method registers, reach the library's count of the ACPI methods' calls,
 * which it logs at x-write-counts: the line a boot's log is read for. Its
 * log goes to stderr with REIMS_VGPU_LOG set, here into a file through the
 * shell's redirection, which a Windows host's QEMU start has not.
 */
static void test_acpi_method_count(void)
{
#ifdef _WIN32
    g_test_skip("the stderr redirection is a POSIX shell's");
#else
    g_autofree char *dir = NULL;
    g_autofree char *log_path = NULL;
    g_autofree char *args = NULL;
    g_autofree char *log = NULL;
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;

    if (!qtest_has_device(WLAN_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    dir = g_dir_make_tmp("reims-wlan-pci-test-XXXXXX", NULL);
    g_assert(dir);
    log_path = g_build_filename(dir, "stderr.log", NULL);
    args = g_strdup_printf("-M q35 -nodefaults -device " WLAN_DEVICE
                           ",id=wlan,addr=1c.0," WLAN_IDENTITY " 2> %s",
                           log_path);
    g_setenv("REIMS_VGPU_LOG", "info", true);
    qts = qtest_init(args);
    g_unsetenv("REIMS_VGPU_LOG");
    bus = qpci_new_pc(qts, NULL);
    dev = qpci_device_find(bus, QPCI_DEVFN(WLAN_SLOT, 0));
    g_assert(dev);

    /* DPWR(1): the count, the argument, the echoed value, the name. */
    qpci_config_writel(dev, WLAN_METHOD_REGS, 1);
    qpci_config_writel(dev, WLAN_METHOD_REGS + 4, 1);
    qpci_config_writel(dev, WLAN_METHOD_REGS + 16, 1);
    qpci_config_writel(dev, WLAN_METHOD_REGS + 20, ldl_le_p("DPWR"));
    /* DWAK(): the count, the name. */
    qpci_config_writel(dev, WLAN_METHOD_REGS, 0);
    qpci_config_writel(dev, WLAN_METHOD_REGS + 20, ldl_le_p("DWAK"));
    qtest_qom_set_bool(qts, "/machine/peripheral/wlan", "x-write-counts",
                       true);

    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(qts);
    g_assert(g_file_get_contents(log_path, &log, NULL, NULL));
    g_assert(strstr(log, "wireless: ACPI methods: DPWR called with (0x1) "
                    "returned 0x1 x1, DWAK called x1"));
    unlink(log_path);
    rmdir(dir);
#endif
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-wlan-pci/power-management", test_power_management);
    qtest_add_func("/reims-wlan-pci/config-space", test_config_space);
    qtest_add_func("/reims-wlan-pci/pcie", test_pcie);
    qtest_add_func("/reims-wlan-pci/acpi-name", test_acpi_name);
    qtest_add_func("/reims-wlan-pci/msi-on-while-asserted",
                   test_msi_on_while_asserted);
    qtest_add_func("/reims-wlan-pci/msi-off-while-asserted",
                   test_msi_off_while_asserted);
    qtest_add_func("/reims-wlan-pci/one-per-bus", test_one_per_bus);
    qtest_add_func("/reims-wlan-pci/multicast-mac", test_multicast_mac);
    qtest_add_func("/reims-wlan-pci/acpi-method-count",
                   test_acpi_method_count);
    return g_test_run();
}
