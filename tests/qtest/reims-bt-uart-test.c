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
 * Its probe of the vendor command 0xfcfe's answer: x-fcfe-returns is 1 at
 * the start, and the answer carries as many zero bytes after its status as
 * the property says; a number past 251 is refused and changes nothing; 0
 * answers with the command's parameter byte echoed and three zeros first.
 *
 * The machine's probe x-pci0-adr: q35's Device (PCI0) holds no _ADR until
 * it is on, and Name (_ADR, 0) then.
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
 * the _DSM answers function 0 with a buffer of 3 and any other function
 * with the package of "compatible" and that string as a buffer, its NUL
 * included; for any other UUID, a buffer of 0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "libqos/fw_cfg.h"
#include "hw/pci/pci_regs.h"

#define BT_DEVICE "reims-bt-uart"
#define BT_SLOT 0x1e
#define BT_ARGS "-M q35 -nodefaults -device " BT_DEVICE ",id=bt0,addr=1e.0"
#define BT_PATH "/machine/peripheral/bt0"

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

/* x-fcfe-returns's value. */
static int64_t bt_fcfe_returns(BtPort *p)
{
    QDict *resp;
    int64_t v;

    resp = qtest_qmp(p->qts, "{'execute': 'qom-get', 'arguments':"
                     " {'path': '" BT_PATH "', 'property': 'x-fcfe-returns'}}");
    g_assert(qdict_haskey(resp, "return"));
    v = qdict_get_int(resp, "return");
    qobject_unref(resp);
    return v;
}

/* Sets x-fcfe-returns to value; whether QEMU took it. */
static bool bt_set_fcfe_returns(BtPort *p, int64_t value)
{
    QDict *resp;
    bool ok;

    resp = qtest_qmp(p->qts, "{'execute': 'qom-set', 'arguments':"
                     " {'path': '" BT_PATH "', 'property': 'x-fcfe-returns',"
                     " 'value': %" PRId64 "}}", value);
    ok = qdict_haskey(resp, "return");
    qobject_unref(resp);
    return ok;
}

/*
 * The answer to the vendor command 0xfcfe: one zero byte after the status at
 * the start, then as many as x-fcfe-returns says; at 0, the parameter byte
 * echoed and three zeros.
 */
static void test_fcfe_returns(void)
{
    static const uint8_t fcfe[] = { 0x01, 0xfe, 0xfc, 0x01, 0x01 };
    static const uint8_t one[] = {
        0x04, 0x0e, 0x05, 0x01, 0xfe, 0xfc, 0x00, 0x00,
    };
    static const uint8_t four[] = {
        0x04, 0x0e, 0x08, 0x01, 0xfe, 0xfc, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    static const uint8_t walked[] = {
        0x04, 0x0e, 0x08, 0x01, 0xfe, 0xfc, 0x00, 0x01, 0x00, 0x00, 0x00,
    };
    BtPort p;

    if (!bt_port_open(&p)) {
        return;
    }
    g_assert_cmpint(bt_fcfe_returns(&p), ==, 1);
    bt_send(&p, fcfe, sizeof(fcfe));
    bt_expect(&p, one, sizeof(one));
    g_assert(bt_set_fcfe_returns(&p, 4));
    g_assert_cmpint(bt_fcfe_returns(&p), ==, 4);
    bt_send(&p, fcfe, sizeof(fcfe));
    bt_expect(&p, four, sizeof(four));
    g_assert(!bt_set_fcfe_returns(&p, 252));
    g_assert_cmpint(bt_fcfe_returns(&p), ==, 4);
    bt_send(&p, fcfe, sizeof(fcfe));
    bt_expect(&p, four, sizeof(four));
    g_assert(bt_set_fcfe_returns(&p, 0));
    g_assert_cmpint(bt_fcfe_returns(&p), ==, 0);
    bt_send(&p, fcfe, sizeof(fcfe));
    bt_expect(&p, walked, sizeof(walked));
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

/* q35's Device (PCI0): no _ADR by default, Name (_ADR, 0) at x-pci0-adr. */
static void test_pci0_adr(void)
{
    static const uint8_t adr[] = { 0x08, '_', 'A', 'D', 'R', 0x00 };
    static const char *const args[] = { BT_ARGS, BT_ARGS " -M x-pci0-adr=on" };
    QTestState *qts;
    uint8_t *tables, *dsdt;
    uint32_t len = 0, body = 0, end = 0;
    size_t i;

    if (!qtest_has_device(BT_DEVICE)) {
        g_test_skip("the device is not built");
        return;
    }
    for (i = 0; i < ARRAY_SIZE(args); i++) {
        qts = qtest_init(args[i]);
        dsdt = bt_dsdt(qts, &tables, &len);
        g_assert_cmpint(find_device(dsdt, 36, len, "PCI0", &body, &end), >=,
                        36);
        g_assert_cmpuint(end, <=, len);
        g_assert(holds(dsdt, body, end, adr, sizeof(adr)) == (i == 1));
        g_free(tables);
        qtest_quit(qts);
    }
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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-bt-uart/identity", test_identity);
    qtest_add_func("/reims-bt-uart/registers", test_registers);
    qtest_add_func("/reims-bt-uart/reset-over-the-line",
                   test_reset_over_the_line);
    qtest_add_func("/reims-bt-uart/uart-reset", test_uart_reset);
    qtest_add_func("/reims-bt-uart/config-space", test_config_space);
    qtest_add_func("/reims-bt-uart/fcfe-returns", test_fcfe_returns);
    qtest_add_func("/reims-bt-uart/acpi", test_acpi);
    qtest_add_func("/reims-bt-uart/pci0-adr", test_pci0_adr);
    return g_test_run();
}
