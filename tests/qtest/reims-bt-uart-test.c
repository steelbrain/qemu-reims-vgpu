/*
 * QTest testcase for reims-bt-uart, the serial port of reims-vgpu's
 * Bluetooth controller model
 *
 * Its PCI identity: a low-power serial port's IDs, a communication
 * controller of the "other" kind, interrupt pin A, and BAR 0 of memory.
 *
 * Its registers: the DesignWare UART's component type, version and
 * parameters, the port's capability register, and its private block, whose
 * writes read back.
 *
 * Its line: an HCI Reset the guest transmits through the 16550 core reaches
 * the library, and the controller's Command Complete comes back through the
 * core's receive FIFO, byte by byte, with the status register's "receive
 * FIFO not empty" bit while any is left.
 *
 * Its answer to the vendor command 0xfcfe, three bytes past the status: for
 * kind 4, the kind, a zero and mode 2; for any other kind, the kind and two
 * zeros.
 *
 * The machine's table: q35's Device (PCI0) holds Name (_ADR, 0). Without the
 * port it holds none, which bios-tables-test checks.
 *
 * Its config space: the method registers, 0xe8 to 0xff, read zero after a
 * write.
 *
 * Its ACPI node: Device (URT0) under PCI0 with _ADR 0x001E0000 at 1e.0, in
 * place of QEMU's SF0_, holding a PCI_Config region over the method
 * registers and Device (BLTH), with _ADR 0, a _CID of the string
 * "apple-uart-blth", a _DSM of four arguments, not serialized, and the
 * serialized stubs BTRS, BTPU and BTPD of no argument and BTRB and BTLP of
 * one, each storing its name through ^^MNAM. For the device-properties UUID
 * the _DSM answers function 0 with a buffer of 3 and any other function with
 * the package of "compatible" and that string as a buffer, its NUL included;
 * for any other UUID, a buffer of 0.
 *
 * Its byte lanes: a 16550 register acts at its first byte alone, the other
 * three reading 0 and dropping writes, so a byte read there pops no FIFO;
 * the other registers read and write the bytes accessed.
 *
 * Its reset at its bus's: a bridge's secondary bus reset puts the 16550's
 * registers back as the machine's reset does, and empties the FIFOs.
 *
 * One per bus: realize refuses a second port on a bus, whose ACPI node would
 * take the first's name, and takes a second behind a bridge.
 *
 * Its register log: the slots read and written since the last log, at most
 * 16 of each with how many more, logged at x-write-counts.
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

#define BT_DEVICE "reims-bt-uart"
#define BT_SLOT 0x1e
#define BT_ARGS "-M q35 -nodefaults -device " BT_DEVICE ",addr=1e.0"

/* The library's method registers, where the stubs write. */
#define BT_METHOD_REGS 0xe8
#define BT_METHOD_REGS_END 0x100

/* The 16550 core's registers, 4 bytes apart. */
#define BT_RBR 0x00
#define BT_THR 0x00
#define BT_IER 0x04
#define BT_IIR 0x08
#define BT_FCR 0x08
#define BT_LCR 0x0c
#define BT_MCR 0x10
#define BT_LSR 0x14
#define BT_SCR 0x1c
#define BT_LSR_DR 0x01
#define BT_LSR_THRE 0x20

/* The DesignWare UART's and the port's own registers. */
#define BT_USR 0x7c
#define BT_USR_RFNE 0x08
#define BT_SRR 0x88
#define BT_HTX 0xa4
#define BT_CPR 0xf4
#define BT_UCV 0xf8
#define BT_CTR 0xfc
#define BT_PRIVATE 0x200
#define BT_CAPS 0x2fc

typedef struct BtPort {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
} BtPort;

static bool bt_port_open(BtPort *p)
{
    if (!qtest_has_device(BT_DEVICE)) {
        g_test_skip("the device is not built");
        return false;
    }
    p->qts = qtest_init(BT_ARGS);
    p->bus = qpci_new_pc(p->qts, NULL);
    p->dev = qpci_device_find(p->bus, QPCI_DEVFN(BT_SLOT, 0));
    g_assert(p->dev);
    qpci_device_enable(p->dev);
    p->bar = qpci_iomap(p->dev, 0, NULL);
    return true;
}

static void bt_port_close(BtPort *p)
{
    qpci_iounmap(p->dev, p->bar);
    g_free(p->dev);
    qpci_free_pc(p->bus);
    qtest_quit(p->qts);
}

/* The PCI identity a VM's port presents. */
static void test_identity(void)
{
    BtPort p;
    uint64_t size = 0;

    if (!bt_port_open(&p)) {
        return;
    }
    g_assert_cmphex(qpci_config_readw(p.dev, PCI_VENDOR_ID), ==, 0x8086);
    g_assert_cmphex(qpci_config_readw(p.dev, PCI_DEVICE_ID), ==, 0x06a8);
    g_assert_cmphex(qpci_config_readw(p.dev, PCI_CLASS_DEVICE), ==, 0x0780);
    g_assert_cmphex(qpci_config_readb(p.dev, PCI_CLASS_PROG), ==, 0);
    g_assert_cmphex(qpci_config_readb(p.dev, PCI_INTERRUPT_PIN), ==, 1);
    g_assert_cmphex(qpci_config_readl(p.dev, PCI_BASE_ADDRESS_0) &
                    PCI_BASE_ADDRESS_SPACE, ==, PCI_BASE_ADDRESS_SPACE_MEMORY);
    /* The port maps BAR 0 at its opening: mapped again, for its size. */
    qpci_iounmap(p.dev, p.bar);
    p.bar = qpci_iomap(p.dev, 0, &size);
    g_assert_cmpuint(size, ==, 0x1000);
    bt_port_close(&p);
}

/* The DesignWare and port registers answer, and the private block keeps. */
static void test_registers(void)
{
    BtPort p;

    if (!bt_port_open(&p)) {
        return;
    }
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_CTR), ==, 0x44570110);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_UCV), ==, 0x3332332a);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_CPR), ==, 0x00010f32);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_CAPS), ==, 0x110);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_USR) & 0x0f, ==, 0x06);
    qpci_io_writel(p.dev, p.bar, BT_PRIVATE + 4, 0x7);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_PRIVATE + 4), ==, 0x7);
    qpci_io_writel(p.dev, p.bar, BT_CAPS, 0);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_CAPS), ==, 0x110);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, 0x400), ==, 0);
    bt_port_close(&p);
}

/*
 * An HCI Reset through the transmitter comes back as its Command Complete
 * through the receive FIFO: 04 0e 04 01 03 0c 00.
 */
static void test_reset_over_the_line(void)
{
    static const uint8_t reset[] = { 0x01, 0x03, 0x0c, 0x00 };
    static const uint8_t complete[] = {
        0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00,
    };
    BtPort p;
    size_t i;

    if (!bt_port_open(&p)) {
        return;
    }
    /* FIFOs on and cleared. */
    qpci_io_writel(p.dev, p.bar, BT_FCR, 0x07);
    for (i = 0; i < ARRAY_SIZE(reset); i++) {
        g_assert(qpci_io_readl(p.dev, p.bar, BT_LSR) & BT_LSR_THRE);
        qpci_io_writel(p.dev, p.bar, BT_THR, reset[i]);
    }
    for (i = 0; i < ARRAY_SIZE(complete); i++) {
        g_assert(qpci_io_readl(p.dev, p.bar, BT_LSR) & BT_LSR_DR);
        g_assert(qpci_io_readl(p.dev, p.bar, BT_USR) & BT_USR_RFNE);
        g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_RBR) & 0xff, ==,
                        complete[i]);
    }
    g_assert(!(qpci_io_readl(p.dev, p.bar, BT_LSR) & BT_LSR_DR));
    g_assert(!(qpci_io_readl(p.dev, p.bar, BT_USR) & BT_USR_RFNE));
    bt_port_close(&p);
}

/*
 * The UART's own reset (SRR bit 0) puts the 16550's registers back at the
 * values the machine's reset gives them, and clears the halt-TX register.
 */
static void test_uart_reset(void)
{
    BtPort p;

    if (!bt_port_open(&p)) {
        return;
    }
    qpci_io_writel(p.dev, p.bar, BT_LCR, 0x80);
    qpci_io_writel(p.dev, p.bar, BT_RBR, 0x01);
    qpci_io_writel(p.dev, p.bar, BT_IER, 0x02);
    qpci_io_writel(p.dev, p.bar, BT_LCR, 0x1b);
    qpci_io_writel(p.dev, p.bar, BT_IER, 0x05);
    qpci_io_writel(p.dev, p.bar, BT_FCR, 0xc1);
    qpci_io_writel(p.dev, p.bar, BT_MCR, 0x03);
    qpci_io_writel(p.dev, p.bar, BT_SCR, 0x5a);
    qpci_io_writel(p.dev, p.bar, BT_HTX, 0x01);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_IER), ==, 0x05);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_LCR), ==, 0x1b);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_MCR), ==, 0x03);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_SCR), ==, 0x5a);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_IIR) & 0xc0, ==, 0xc0);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_HTX), ==, 0x01);

    qpci_io_writel(p.dev, p.bar, BT_SRR, 0x01);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_IER), ==, 0);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_LCR), ==, 0);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_MCR), ==, 0x08);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_SCR), ==, 0);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_IIR), ==, 0x01);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_LSR) & 0x61, ==, 0x60);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_HTX), ==, 0);
    qpci_io_writel(p.dev, p.bar, BT_LCR, 0x80);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_RBR), ==, 0x0c);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_IER), ==, 0);
    qpci_io_writel(p.dev, p.bar, BT_LCR, 0);
    bt_port_close(&p);
}

/* The method registers read zero, before a write and after one. */
static void test_config_space(void)
{
    BtPort p;
    unsigned int reg;

    if (!bt_port_open(&p)) {
        return;
    }
    for (reg = BT_METHOD_REGS; reg < BT_METHOD_REGS_END; reg += 4) {
        g_assert_cmphex(qpci_config_readl(p.dev, reg), ==, 0);
        qpci_config_writel(p.dev, reg, 0xffffffff);
        g_assert_cmphex(qpci_config_readl(p.dev, reg), ==, 0);
    }
    bt_port_close(&p);
}

/* The bytes of what through the transmitter, FIFOs on and cleared first. */
static void bt_send(BtPort *p, const uint8_t *what, size_t size)
{
    size_t i;

    qpci_io_writel(p->dev, p->bar, BT_FCR, 0x07);
    for (i = 0; i < size; i++) {
        g_assert(qpci_io_readl(p->dev, p->bar, BT_LSR) & BT_LSR_THRE);
        qpci_io_writel(p->dev, p->bar, BT_THR, what[i]);
    }
}

/* The receive FIFO holds exactly the bytes of what. */
static void bt_expect(BtPort *p, const uint8_t *what, size_t size)
{
    size_t i;

    for (i = 0; i < size; i++) {
        g_assert(qpci_io_readl(p->dev, p->bar, BT_LSR) & BT_LSR_DR);
        g_assert_cmphex(qpci_io_readl(p->dev, p->bar, BT_RBR) & 0xff, ==,
                        what[i]);
    }
    g_assert(!(qpci_io_readl(p->dev, p->bar, BT_LSR) & BT_LSR_DR));
}

/*
 * The answer to the vendor command 0xfcfe, three bytes past the status: for
 * kind 4, the controller's mode, the kind, a zero and mode 2; for any other
 * kind, the kind and two zeros.
 */
static void test_fcfe(void)
{
    static const uint8_t mode[] = { 0x01, 0xfe, 0xfc, 0x01, 0x04 };
    static const uint8_t other[] = { 0x01, 0xfe, 0xfc, 0x01, 0x01 };
    static const uint8_t mode_answer[] = {
        0x04, 0x0e, 0x07, 0x01, 0xfe, 0xfc, 0x00, 0x04, 0x00, 0x02,
    };
    static const uint8_t other_answer[] = {
        0x04, 0x0e, 0x07, 0x01, 0xfe, 0xfc, 0x00, 0x01, 0x00, 0x00,
    };
    BtPort p;

    if (!bt_port_open(&p)) {
        return;
    }
    bt_send(&p, mode, sizeof(mode));
    bt_expect(&p, mode_answer, sizeof(mode_answer));
    bt_send(&p, other, sizeof(other));
    bt_expect(&p, other_answer, sizeof(other_answer));
    bt_port_close(&p);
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
 * Device (NAME) between start and end: the offset of its DeviceOp, in *body
 * the offset of what it holds, after its name, and in *end the offset its
 * package ends at; -1 where there is none.
 */
static int find_device(const uint8_t *aml, uint32_t start, uint32_t stop,
                       const char *name, uint32_t *body, uint32_t *end)
{
    uint32_t i;
    int size;

    for (i = start; i + 8 <= stop; i++) {
        if (aml[i] == 0x5b && aml[i + 1] == 0x82) {
            uint32_t pkg = pkg_length(aml + i + 2, &size);

            if (i + 2 + size + 4 <= stop &&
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
 * Method (NAME) between start and end: its MethodFlags byte (its argument
 * count, and 0x08 where it is serialized), or -1 where there is none; in
 * *body the offset of its terms and in *mend the offset its package ends at.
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
 * The DSDT of the machine qts runs, in a buffer of its ACPI tables that
 * *tables holds for the caller to free; its length in *len.
 */
static uint8_t *bt_dsdt(QTestState *qts, uint8_t **tables, uint32_t *len)
{
    QFWCFG *fw_cfg = pc_fw_cfg_init(qts);
    uint8_t *dsdt = NULL;
    size_t size, i;

    *tables = g_malloc0(1 << 20);
    size = qfw_cfg_get_file(fw_cfg, "etc/acpi/tables", *tables, 1 << 20);
    g_assert_cmpuint(size, >, 0);
    g_assert_cmpuint(size, <=, 1 << 20);
    for (i = 0; i + 8 <= size; i++) {
        if (!memcmp(*tables + i, "DSDT", 4)) {
            dsdt = *tables + i;
            *len = ldl_le_p(dsdt + 4);
            break;
        }
    }
    g_assert(dsdt);
    g_assert_cmpuint(*len, >, 36);
    g_assert_cmpuint(dsdt - *tables + *len, <=, size);
    pc_fw_cfg_uninit(fw_cfg);
    return dsdt;
}

/* With the port, q35's Device (PCI0) holds Name (_ADR, 0). */
static void test_pci0_adr(void)
{
    static const uint8_t adr[] = { 0x08, '_', 'A', 'D', 'R', 0x00 };
    QTestState *qts;
    uint8_t *tables, *dsdt;
    uint32_t len = 0, body = 0, end = 0;

    if (!qtest_has_device(BT_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    qts = qtest_init(BT_ARGS);
    dsdt = bt_dsdt(qts, &tables, &len);
    g_assert_cmpint(find_device(dsdt, 36, len, "PCI0", &body, &end), >=, 36);
    g_assert_cmpuint(end, <=, len);
    g_assert(holds(dsdt, body, end, adr, sizeof(adr)));
    g_free(tables);
    qtest_quit(qts);
}

/* The port's node and its controller's node, as the file's header says. */
static void test_acpi(void)
{
    /* Name (_ADR, 0x001E0000), a DWordConst. */
    static const uint8_t port_adr[] = {
        0x08, '_', 'A', 'D', 'R', 0x0c, 0x00, 0x00, 0x1e, 0x00,
    };
    static const uint8_t child_adr[] = { 0x08, '_', 'A', 'D', 'R', 0x00 };
    /* Name (_CID, "apple-uart-blth"), a String. */
    static const uint8_t child_cid[] = {
        0x08, '_', 'C', 'I', 'D', 0x0d, 'a', 'p', 'p', 'l', 'e', '-', 'u',
        'a', 'r', 't', '-', 'b', 'l', 't', 'h', 0x00,
    };
    /* If (Arg0 == ToUUID (the device-properties UUID)). */
    static const uint8_t dsm_uuid[] = {
        0x93, 0x68, 0x11, 0x13, 0x0a, 0x10, 0xc6, 0xb7, 0xb5, 0xa0, 0x18,
        0x13, 0x1c, 0x44, 0xb0, 0xc9, 0xfe, 0x69, 0x5e, 0xaf, 0x94, 0x9b,
    };
    /* If (Arg2 == 0) { Return (Buffer (One) { 0x03 }) }. */
    static const uint8_t dsm_query[] = {
        0x93, 0x6a, 0x00, 0xa4, 0x11, 0x03, 0x01, 0x03,
    };
    /* Return (Package (2) { "compatible", Buffer (16) { the string } }). */
    static const uint8_t dsm_props[] = {
        0xa4, 0x12, 0x22, 0x02, 0x0d, 'c', 'o', 'm', 'p', 'a', 't', 'i',
        'b', 'l', 'e', 0x00, 0x11, 0x13, 0x0a, 0x10, 'a', 'p', 'p', 'l',
        'e', '-', 'u', 'a', 'r', 't', '-', 'b', 'l', 't', 'h', 0x00,
    };
    /* Return (Buffer (One) { 0x00 }), the method's last term. */
    static const uint8_t dsm_none[] = { 0xa4, 0x11, 0x03, 0x01, 0x00 };
    static const uint8_t region[] = {
        0x5b, 0x80, 'B', 'T', 'M', 'C', 0x02, 0x0a, BT_METHOD_REGS,
        0x0a, BT_METHOD_REGS_END - BT_METHOD_REGS,
    };
    static const uint8_t mnam[] = { '^', '^', 'M', 'N', 'A', 'M' };
    /* Store (Arg0, ^^MAR0). */
    static const uint8_t arg0[] = { 0x70, 0x68, '^', '^', 'M', 'A', 'R', '0' };
    static const struct {
        const char *name;
        int flags;
    } stubs[] = {
        { "BTRS", 0x08 }, { "BTRB", 0x09 }, { "BTLP", 0x09 },
        { "BTPU", 0x08 }, { "BTPD", 0x08 },
    };
    QTestState *qts;
    uint8_t *tables, *dsdt;
    size_t i;
    uint32_t len = 0, body = 0, end = 0;
    uint32_t cbody = 0, cend = 0, mbody = 0, mend = 0;
    int port, child;

    if (!qtest_has_device(BT_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    qts = qtest_init(BT_ARGS);
    dsdt = bt_dsdt(qts, &tables, &len);

    /*
     * The root bus's devices are built into a Scope(PCI0) of their own, apart
     * from Device(PCI0): the port's node is looked for in the whole table,
     * and the name QEMU gives a node at 1e.0 by default is nowhere in it.
     */
    port = find_device(dsdt, 36, len, "URT0", &body, &end);
    g_assert_cmpint(port, >=, 36);
    g_assert_cmpuint(end, <=, len);
    g_assert_cmpuint(body + sizeof(port_adr), <=, end);
    g_assert(!memcmp(dsdt + body, port_adr, sizeof(port_adr)));
    g_assert(holds(dsdt, body, end, region, sizeof(region)));
    g_assert(!holds(dsdt, 36, len, (const uint8_t *)"SF0_", 4));

    child = find_device(dsdt, body, end, "BLTH", &cbody, &cend);
    g_assert_cmpint(child, >, port);
    g_assert_cmpuint(cend, <=, end);
    g_assert(!memcmp(dsdt + cbody, child_adr, sizeof(child_adr)));
    g_assert(holds(dsdt, cbody, cend, child_cid, sizeof(child_cid)));
    g_assert_cmpint(find_method(dsdt, cbody, cend, "_DSM", &mbody, &mend),
                    ==, 0x04);
    g_assert_cmpuint(mend, <=, cend);
    g_assert(holds(dsdt, mbody, mend, dsm_uuid, sizeof(dsm_uuid)));
    g_assert(holds(dsdt, mbody, mend, dsm_query, sizeof(dsm_query)));
    g_assert(holds(dsdt, mbody, mend, dsm_props, sizeof(dsm_props)));
    g_assert_cmpuint(mend, >=, mbody + sizeof(dsm_none));
    g_assert(!memcmp(dsdt + mend - sizeof(dsm_none), dsm_none,
                     sizeof(dsm_none)));
    for (i = 0; i < ARRAY_SIZE(stubs); i++) {
        g_assert_cmpint(find_method(dsdt, cbody, cend, stubs[i].name, &mbody,
                                    &mend), ==, stubs[i].flags);
        g_assert_cmpuint(mend, <=, cend);
        g_assert(holds(dsdt, mbody, mend, mnam, sizeof(mnam)));
        g_assert(holds(dsdt, mbody, mend, arg0, sizeof(arg0)) ==
                 ((stubs[i].flags & 7) == 1));
    }

    g_free(tables);
    qtest_quit(qts);
}

/*
 * A byte or word access to a 16550 register past its first byte reads 0 and
 * writes nothing, a FIFO's byte included; the other registers' bytes read
 * and write alone, and the UART's reset and halt-TX act at their low byte
 * alone.
 */
static void test_byte_lanes(void)
{
    static const uint8_t reset[] = { 0x01, 0x03, 0x0c, 0x00 };
    static const uint8_t complete[] = {
        0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00,
    };
    BtPort p;
    int lane;

    if (!bt_port_open(&p)) {
        return;
    }
    qpci_io_writel(p.dev, p.bar, BT_SCR, 0x5a);
    for (lane = 1; lane < 4; lane++) {
        qpci_io_writeb(p.dev, p.bar, BT_SCR + lane, 0x77);
        g_assert_cmphex(qpci_io_readb(p.dev, p.bar, BT_SCR + lane), ==, 0);
    }
    g_assert_cmphex(qpci_io_readw(p.dev, p.bar, BT_SCR + 2), ==, 0);
    g_assert_cmphex(qpci_io_readb(p.dev, p.bar, BT_SCR), ==, 0x5a);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_SCR), ==, 0x5a);

    /* A byte read past RBR's first pops nothing. */
    bt_send(&p, reset, sizeof(reset));
    for (lane = 1; lane < 4; lane++) {
        g_assert_cmphex(qpci_io_readb(p.dev, p.bar, BT_RBR + lane), ==, 0);
    }
    g_assert_cmphex(qpci_io_readw(p.dev, p.bar, BT_RBR + 2), ==, 0);
    bt_expect(&p, complete, sizeof(complete));

    g_assert_cmphex(qpci_io_readb(p.dev, p.bar, BT_CTR), ==, 0x10);
    g_assert_cmphex(qpci_io_readb(p.dev, p.bar, BT_CTR + 3), ==, 0x44);
    g_assert_cmphex(qpci_io_readw(p.dev, p.bar, BT_CTR + 2), ==, 0x4457);
    g_assert_cmphex(qpci_io_readb(p.dev, p.bar, BT_CAPS + 1), ==, 0x01);

    qpci_io_writel(p.dev, p.bar, BT_PRIVATE + 8, 0x11223344);
    qpci_io_writeb(p.dev, p.bar, BT_PRIVATE + 9, 0xaa);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_PRIVATE + 8), ==,
                    0x1122aa44);
    qpci_io_writew(p.dev, p.bar, BT_PRIVATE + 10, 0xbbcc);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_PRIVATE + 8), ==,
                    0xbbccaa44);
    g_assert_cmphex(qpci_io_readb(p.dev, p.bar, BT_PRIVATE + 9), ==, 0xaa);
    g_assert_cmphex(qpci_io_readw(p.dev, p.bar, BT_PRIVATE + 10), ==,
                    0xbbcc);

    qpci_io_writeb(p.dev, p.bar, BT_HTX + 1, 0x01);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_HTX), ==, 0);
    qpci_io_writeb(p.dev, p.bar, BT_HTX, 0x01);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_HTX), ==, 1);

    /* The UART's reset by its low byte alone. */
    qpci_io_writeb(p.dev, p.bar, BT_SRR + 1, 0x01);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_SCR), ==, 0x5a);
    qpci_io_writeb(p.dev, p.bar, BT_SRR, 0x01);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_SCR), ==, 0);
    g_assert_cmphex(qpci_io_readl(p.dev, p.bar, BT_HTX), ==, 0);
    bt_port_close(&p);
}

/* Config space through the host bridge's ports, on any bus. */
static uint32_t cfg_address(int bus, int devfn, int offset)
{
    return 0x80000000u | (bus << 16) | (devfn << 8) | (offset & 0xfc);
}

static uint32_t cfg_readl(QTestState *qts, int bus, int devfn, int offset)
{
    qtest_outl(qts, 0xcf8, cfg_address(bus, devfn, offset));
    return qtest_inl(qts, 0xcfc);
}

static void cfg_writel(QTestState *qts, int bus, int devfn, int offset,
                       uint32_t value)
{
    qtest_outl(qts, 0xcf8, cfg_address(bus, devfn, offset));
    qtest_outl(qts, 0xcfc, value);
}

static void cfg_writew(QTestState *qts, int bus, int devfn, int offset,
                       uint16_t value)
{
    qtest_outl(qts, 0xcf8, cfg_address(bus, devfn, offset));
    qtest_outw(qts, 0xcfc + (offset & 2), value);
}

/* The bridge at 1c.0 of bus 0, the port at 02.0 behind it, its BAR here. */
#define BT_BRIDGE_DEVFN QPCI_DEVFN(0x1c, 0)
#define BT_BEHIND_DEVFN QPCI_DEVFN(0x02, 0)
#define BT_BEHIND_BAR 0xe1000000u

/* The port behind the bridge: its BAR 0 mapped, memory decoding on. */
static void bt_behind_map(QTestState *qts)
{
    cfg_writel(qts, 1, BT_BEHIND_DEVFN, PCI_BASE_ADDRESS_0, BT_BEHIND_BAR);
    cfg_writew(qts, 1, BT_BEHIND_DEVFN, PCI_COMMAND,
               PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
}

static uint8_t bt_behind_read(QTestState *qts, int reg)
{
    return qtest_readl(qts, BT_BEHIND_BAR + reg) & 0xff;
}

static void bt_behind_write(QTestState *qts, int reg, uint8_t value)
{
    qtest_writel(qts, BT_BEHIND_BAR + reg, value);
}

/*
 * A port behind a PCIe-to-PCI bridge, its 16550 programmed and its receive
 * FIFO holding the controller's answer: the bridge's secondary bus reset
 * puts the 16550's registers back at the values the machine's reset gives
 * them, empties the FIFO and clears the halt-TX register.
 */
static void test_bus_reset(void)
{
    static const uint8_t reset[] = { 0x01, 0x03, 0x0c, 0x00 };
    QTestState *qts;
    size_t i;

    if (!qtest_has_device(BT_DEVICE) ||
        !qtest_has_device("pcie-pci-bridge")) {
        g_test_skip("the device or a PCIe-to-PCI bridge is not built");
        return;
    }
    qts = qtest_init("-M q35 -nodefaults "
                     "-device pcie-pci-bridge,id=br,bus=pcie.0,addr=1c.0 "
                     "-device " BT_DEVICE ",bus=br,addr=02.0");
    /* The bridge: bus 1 behind it, its memory window over the port's BAR. */
    cfg_writel(qts, 0, BT_BRIDGE_DEVFN, PCI_PRIMARY_BUS, 0x00010100);
    cfg_writel(qts, 0, BT_BRIDGE_DEVFN, PCI_MEMORY_BASE,
               ((BT_BEHIND_BAR >> 16) << 16) | (BT_BEHIND_BAR >> 16));
    cfg_writew(qts, 0, BT_BRIDGE_DEVFN, PCI_COMMAND,
               PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    g_assert_cmphex(cfg_readl(qts, 1, BT_BEHIND_DEVFN, PCI_VENDOR_ID), ==,
                    0x06a88086);
    bt_behind_map(qts);

    bt_behind_write(qts, BT_LCR, 0x1b);
    bt_behind_write(qts, BT_IER, 0x05);
    bt_behind_write(qts, BT_MCR, 0x03);
    bt_behind_write(qts, BT_SCR, 0x5a);
    bt_behind_write(qts, BT_HTX, 0x01);
    bt_behind_write(qts, BT_FCR, 0x07);
    for (i = 0; i < ARRAY_SIZE(reset); i++) {
        bt_behind_write(qts, BT_THR, reset[i]);
    }
    g_assert_cmphex(bt_behind_read(qts, BT_SCR), ==, 0x5a);
    g_assert(bt_behind_read(qts, BT_LSR) & BT_LSR_DR);

    cfg_writew(qts, 0, BT_BRIDGE_DEVFN, PCI_BRIDGE_CONTROL,
               PCI_BRIDGE_CTL_BUS_RESET);
    cfg_writew(qts, 0, BT_BRIDGE_DEVFN, PCI_BRIDGE_CONTROL, 0);
    /* The port's own config went back too: map it again. */
    g_assert_cmphex(cfg_readl(qts, 1, BT_BEHIND_DEVFN, PCI_BASE_ADDRESS_0),
                    ==, 0);
    bt_behind_map(qts);

    g_assert_cmphex(bt_behind_read(qts, BT_IER), ==, 0);
    g_assert_cmphex(bt_behind_read(qts, BT_LCR), ==, 0);
    g_assert_cmphex(bt_behind_read(qts, BT_MCR), ==, 0x08);
    g_assert_cmphex(bt_behind_read(qts, BT_SCR), ==, 0);
    g_assert_cmphex(bt_behind_read(qts, BT_IIR), ==, 0x01);
    g_assert_cmphex(bt_behind_read(qts, BT_LSR) & 0x61, ==, 0x60);
    g_assert_cmphex(qtest_readl(qts, BT_BEHIND_BAR + BT_HTX), ==, 0);
    qtest_quit(qts);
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
 * A second port on the bus of a first is refused; a second behind a bridge,
 * the bridge's bus's only one, is taken.
 */
static void test_one_per_bus(void)
{
    QTestState *qts;

    if (!qtest_has_device(BT_DEVICE) ||
        !qtest_has_device("pcie-pci-bridge")) {
        g_test_skip("the device or a PCIe-to-PCI bridge is not built");
        return;
    }
    assert_refused("-M q35 -nodefaults -device " BT_DEVICE ",addr=1e.0 "
                   "-device " BT_DEVICE ",addr=1d.0");
    qts = qtest_init(BT_ARGS " "
                     "-device pcie-pci-bridge,id=br,bus=pcie.0,addr=1c.0 "
                     "-device " BT_DEVICE ",bus=br,addr=02.0");
    qtest_quit(qts);
}

/*
 * The register log at x-write-counts names at most 16 slots of each kind,
 * then how many more, and counts from the last log: after one, the next
 * names only what came since, and with nothing since, there is no line. The
 * log goes to QEMU's stderr, here into a file through the shell's
 * redirection, which a Windows host's QEMU start has not.
 */
static void test_slot_log(void)
{
#ifdef _WIN32
    g_test_skip("the stderr redirection is a POSIX shell's");
#else
    g_autofree char *dir = NULL;
    g_autofree char *log_path = NULL;
    g_autofree char *args = NULL;
    g_autofree char *log = NULL;
    g_autoptr(GString) first = g_string_new("registers read:");
    const char *at;
    BtPort p;
    int slot, lines = 0;

    if (!qtest_has_device(BT_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    dir = g_dir_make_tmp("reims-bt-uart-test-XXXXXX", NULL);
    g_assert(dir);
    log_path = g_build_filename(dir, "stderr.log", NULL);
    args = g_strdup_printf("-M q35 -nodefaults -device " BT_DEVICE
                           ",id=bt,addr=1e.0 2> %s", log_path);
    p.qts = qtest_init(args);
    p.bus = qpci_new_pc(p.qts, NULL);
    p.dev = qpci_device_find(p.bus, QPCI_DEVFN(BT_SLOT, 0));
    g_assert(p.dev);
    qpci_device_enable(p.dev);
    p.bar = qpci_iomap(p.dev, 0, NULL);

    for (slot = 0; slot < 0x1000 / 4; slot++) {
        qpci_io_readl(p.dev, p.bar, slot * 4);
    }
    qtest_qom_set_bool(p.qts, "/machine/peripheral/bt", "x-write-counts",
                       true);
    qtest_qom_set_bool(p.qts, "/machine/peripheral/bt", "x-write-counts",
                       true);
    qpci_io_readl(p.dev, p.bar, BT_USR);
    qtest_qom_set_bool(p.qts, "/machine/peripheral/bt", "x-write-counts",
                       true);
    bt_port_close(&p);

    g_assert(g_file_get_contents(log_path, &log, NULL, NULL));
    for (slot = 0; slot < 16; slot++) {
        g_string_append_printf(first, " 0x%03x x1", slot * 4);
    }
    g_string_append(first, " and 1008 more; written: none\n");
    for (at = strstr(log, "registers read:"); at;
         at = strstr(at + 1, "registers read:")) {
        lines++;
    }
    g_assert_cmpint(lines, ==, 2);
    g_assert(strstr(log, first->str));
    g_assert(strstr(log, "registers read: 0x07c x1; written: none\n"));
    unlink(log_path);
    rmdir(dir);
#endif
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-bt-uart/identity", test_identity);
    qtest_add_func("/reims-bt-uart/registers", test_registers);
    qtest_add_func("/reims-bt-uart/reset-over-the-line",
                   test_reset_over_the_line);
    qtest_add_func("/reims-bt-uart/uart-reset", test_uart_reset);
    qtest_add_func("/reims-bt-uart/config-space", test_config_space);
    qtest_add_func("/reims-bt-uart/fcfe", test_fcfe);
    qtest_add_func("/reims-bt-uart/acpi", test_acpi);
    qtest_add_func("/reims-bt-uart/pci0-adr", test_pci0_adr);
    qtest_add_func("/reims-bt-uart/byte-lanes", test_byte_lanes);
    qtest_add_func("/reims-bt-uart/bus-reset", test_bus_reset);
    qtest_add_func("/reims-bt-uart/one-per-bus", test_one_per_bus);
    qtest_add_func("/reims-bt-uart/slot-log", test_slot_log);
    return g_test_run();
}
