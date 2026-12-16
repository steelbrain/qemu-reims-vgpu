/*
 * QEMU reims-bt-uart device: the serial port of reims-vgpu's Bluetooth
 * controller model
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A low-power PCI serial port with a Bluetooth controller behind it, which
 * the guest's own Bluetooth stack drives over H4. The controller is
 * reims-vgpu's Bluetooth device (rvg_bluetooth_device_*, reims_vgpu.h); this
 * file is the port:
 *
 *  - BAR 0, 4 KiB of registers: QEMU's 16550 core (hw/char/serial.c), its
 *    registers 4 bytes apart from 0x00; the DesignWare UART's status, FIFO
 *    level, software reset, component parameter, version and type registers
 *    (0x7c to 0xfc); and the low-power port's private block (0x200 to 0x2ff),
 *    whose writes read back and whose last register, the capabilities, says
 *    a UART with no DMA engine. Every other offset reads 0 and drops writes.
 *    An access is of 1 to 4 bytes, naturally aligned. A 16550 register acts
 *    at its byte, the first of its 4: its other three read 0 and drop
 *    writes, so a byte access there reads no FIFO and writes no register.
 *    The other registers are 32 bits wide, and an access of fewer bytes
 *    reads or writes those bytes of them alone. Which register slots the
 *    guest read and wrote since the last time is logged with the library's
 *    counts, at most REIMS_BT_LOGGED_SLOTS slots of each, then how many
 *    more.
 *  - The 16550 core's line is an internal character device of this file's,
 *    chardev-reims-bt: what the guest's driver transmits goes to the library
 *    (rvg_bluetooth_device_write), and the controller's bytes come back from
 *    it (rvg_bluetooth_device_read) as the core's receive FIFO has room, at
 *    once after each write and each time the guest reads the FIFO. Its modem
 *    lines read CTS, DSR and DCD asserted, so the guest's flow control never
 *    holds the line; the line's speed and the guest's RTS and DTR are kept
 *    and change nothing, since bytes pass at once.
 *  - Where the host's own Bluetooth adapter is shared with the guest, the
 *    library links the controller to the Bluetooth sharing arbiter, and the
 *    controller's bytes also come on their own, from the arbiter: the
 *    library's link thread calls bytes_waiting, which schedules a bottom half
 *    that moves them into the receive FIFO on the main loop. The guest's LE
 *    identity, which the controller names to the arbiter, is the controller's
 *    address with its two top bits set, a static random address
 *    (reims_bt_identity).
 *  - The interrupt is INTx (pin A), the 16550 core's.
 *  - PCI config: every guest write at 0x40 and up goes on to the library,
 *    and the method registers RVG_BLUETOOTH_CONFIG_METHOD_ARGC to _NAME keep
 *    none of them: a read of them returns 0.
 *  - Once a minute, and at each write of x-write-counts (qom-set, before a
 *    harness stops the VM), the library logs its counts: every command by
 *    opcode, the vendor commands acknowledged without acting by opcode, the
 *    patch's blocks, the controller's restarts and the ACPI methods' calls.
 *
 * Its ACPI node, which QEMU builds under the PCI bus's node, is named URT0
 * in place of QEMU's S<devfn>: the guest's driver for this kind of port
 * matches the port by that name, and its Bluetooth family looks for the
 * controller's node at the port's node and address (00:1e.0 is where a VM
 * puts it). Beside _ADR the node holds a PCI_Config region over the method
 * registers, and a child, Device (BLTH) with _ADR 0 and the compatible ID
 * "apple-uart-blth", after which the guest's driver for the port names its
 * line (/dev/cu.BLTH, the line the guest's Bluetooth tools open; without the
 * ID the line takes the port's name). The node presents the ID twice, as
 * its _CID and as a "compatible" device property that its _DSM hands over
 * (reims_bt_uart_dsm): the line takes its name from the _CID, and the
 * property carries the same ID for a driver that reads a node's device
 * properties. The child also defines the methods the guest's Bluetooth
 * family evaluates there (reims_bt_acpi_methods). Each is a stub that
 * reports its call to the library through the region, as reims-wlan-pci's
 * stubs do: the argument count, the arguments, then the method's name, whose
 * write the library counts; a call of BTRS also resets the controller to its
 * state at power-on. A stub does nothing else and returns nothing.
 *
 * The node's name is fixed, so a bus holds one such port: realize refuses a
 * second on the same bus, whose node would take the same name in the same
 * scope.
 *
 * The controller's address is the address property's, in the usual
 * notation, most significant byte first. Where it is unset (all zeros), it
 * is QEMU's default for a NIC, 52:54:00:12:34:NN with NN the next of QEMU's
 * free NIC numbers, as qemu_macaddr_default_if_unset gives every NIC with no
 * mac; a Bluetooth address has no group bit, so any other value is taken as
 * it is. The device is not migratable.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qom/object.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "chardev/char.h"
#include "chardev/char-serial.h"
#include "hw/char/serial.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/pci/pci_device.h"
#include "hw/acpi/acpi_aml_interface.h"
#include <reims_vgpu.h>

#define TYPE_REIMS_BT_UART "reims-bt-uart"
OBJECT_DECLARE_SIMPLE_TYPE(ReimsBtUartState, REIMS_BT_UART)

#define TYPE_CHARDEV_REIMS_BT "chardev-reims-bt"
OBJECT_DECLARE_SIMPLE_TYPE(ReimsBtChardev, CHARDEV_REIMS_BT)

/* The size of BAR 0. */
#define REIMS_BT_REGISTERS_SIZE 0x1000

/* The 16550 core's eight registers, 4 bytes apart. */
#define REIMS_BT_16550_END (8 << 2)

/* The DesignWare UART's registers this port answers. */
#define REIMS_BT_USR 0x7c   /* status: TX FIFO not full, empty; RX not empty */
#define REIMS_BT_TFL 0x80   /* TX FIFO level */
#define REIMS_BT_RFL 0x84   /* RX FIFO level */
#define REIMS_BT_SRR 0x88   /* software reset: UART, RX FIFO, TX FIFO */
#define REIMS_BT_HTX 0xa4   /* halt TX, kept */
#define REIMS_BT_CPR 0xf4   /* component parameters */
#define REIMS_BT_UCV 0xf8   /* component version */
#define REIMS_BT_CTR 0xfc   /* component type */

/*
 * Component parameters: 32-bit APB data, automatic flow control, THRE mode,
 * the additional features, FIFO access and status, shadow registers, and a
 * 16-byte FIFO (QEMU's core's).
 */
#define REIMS_BT_CPR_VALUE 0x00010f32
#define REIMS_BT_UCV_VALUE 0x3332332a   /* "323*": version 3.23a */
#define REIMS_BT_CTR_VALUE 0x44570110   /* "DW", a UART */

/* The low-power port's private block, and its capability register. */
#define REIMS_BT_PRIVATE 0x200
#define REIMS_BT_PRIVATE_SIZE 0x100
#define REIMS_BT_CAPS (REIMS_BT_PRIVATE + 0xfc)
/* The port's kind, a UART (1, bits 7:4), and no DMA engine (bit 8). */
#define REIMS_BT_CAPS_VALUE ((1 << 4) | (1 << 8))

/* The 16550 bits this file reads: line status's data ready, FIFO enable. */
#define REIMS_BT_LSR_DR 0x01
#define REIMS_BT_FCR_FE 0x01
#define REIMS_BT_FCR_RX_CLEAR 0x02
#define REIMS_BT_FCR_TX_CLEAR 0x04

/* The name of the port's ACPI node, and of its controller's child node. */
#define REIMS_BT_ACPI_NAME "URT0"
#define REIMS_BT_ACPI_CHILD "BLTH"
#define REIMS_BT_ACPI_CHILD_COMPATIBLE "apple-uart-blth"
/* The UUID of the _DSM through which a node hands over device properties. */
#define REIMS_BT_ACPI_PROPS_UUID "A0B5B7C6-1318-441C-B0C9-FE695EAF949B"

/* A method of the controller's node: its name and its argument count. */
typedef struct ReimsBtAcpiMethod {
    const char *name;
    int args;
} ReimsBtAcpiMethod;

/*
 * The methods the guest's Bluetooth family evaluates on the controller's
 * node: the reset line, the radio's block and low-power lines (each set on
 * or off), and power up and down.
 */
static const ReimsBtAcpiMethod reims_bt_acpi_methods[] = {
    { "BTRS", 0 },
    { "BTRB", 1 },
    { "BTLP", 1 },
    { "BTPU", 0 },
    { "BTPD", 0 },
};

/* How often the library logs its counts. */
#define REIMS_BT_COUNTS_MS (60 * 1000)

/* The register slots of BAR 0 whose accesses are counted. */
#define REIMS_BT_SLOTS (REIMS_BT_REGISTERS_SIZE / 4)

/* The most slots of each kind, read and written, one log line names. */
#define REIMS_BT_LOGGED_SLOTS 16

struct ReimsBtChardev {
    Chardev parent_obj;

    ReimsBtUartState *port;
    /* The guest's RTS and DTR, as it last set them. */
    int tiocm;
};

struct ReimsBtUartState {
    PCIDevice parent_obj;

    SerialState serial;
    MemoryRegion registers;
    Chardev *line;
    RvgBluetoothDevice *device;
    QEMUTimer *counts;
    /* Moves the arbiter's bytes into the receive FIFO (bytes_waiting). */
    QEMUBH *waiting;

    uint32_t htx;
    uint32_t private_block[REIMS_BT_PRIVATE_SIZE / 4];
    /* The guest's reads and writes of each register slot since the last log. */
    uint32_t reads[REIMS_BT_SLOTS];
    uint32_t writes[REIMS_BT_SLOTS];
    bool accessed;

    MACAddr address;
};

/*
 * The controller's bytes into the 16550 core's receive FIFO, as many as it
 * has room for.
 */
static void reims_bt_pull(ReimsBtChardev *line)
{
    ReimsBtUartState *s = line->port;
    Chardev *chr = CHARDEV(line);
    uint8_t buf[64];
    int room;

    if (!s || !s->device) {
        return;
    }
    while ((room = qemu_chr_be_can_write(chr)) > 0) {
        size_t n = rvg_bluetooth_device_read(s->device, buf,
                                             MIN((size_t)room, sizeof(buf)));
        if (!n) {
            break;
        }
        qemu_chr_be_write(chr, buf, n);
    }
}

/*
 * The library's link thread: bytes came from the Bluetooth sharing arbiter.
 * It runs off QEMU's threads, so it schedules the bottom half and does
 * nothing else.
 */
static void reims_bt_bytes_waiting(void *ctx)
{
    ReimsBtUartState *s = ctx;

    qemu_bh_schedule(s->waiting);
}

/* The arbiter's bytes into the 16550 core's receive FIFO, on the main loop. */
static void reims_bt_waiting_bh(void *opaque)
{
    ReimsBtUartState *s = opaque;

    if (s->line) {
        reims_bt_pull(CHARDEV_REIMS_BT(s->line));
    }
}

/*
 * The guest's LE identity, which the controller names to the Bluetooth
 * sharing arbiter: `address` (least significant byte first) with the two top
 * bits of its last byte set, a static random address; none (all zeros) where
 * its other 46 bits are all zeros or all ones, which no such address has.
 */
static void reims_bt_identity(const uint8_t address[6], uint8_t identity[6])
{
    bool zeros = true;
    bool ones = true;
    int i;

    memcpy(identity, address, 6);
    identity[5] |= 0xc0;
    for (i = 0; i < 6; i++) {
        uint8_t mask = i == 5 ? 0x3f : 0xff;

        zeros = zeros && (identity[i] & mask) == 0;
        ones = ones && (identity[i] & mask) == mask;
    }
    if (zeros || ones) {
        memset(identity, 0, 6);
    }
}

/* What the guest transmitted: to the library, then its answers back. */
static int reims_bt_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    ReimsBtChardev *line = CHARDEV_REIMS_BT(chr);

    if (line->port && line->port->device && len > 0) {
        rvg_bluetooth_device_write(line->port->device, buf, len);
        reims_bt_pull(line);
    }
    return len;
}

/* The 16550 core has room again. */
static void reims_bt_chr_accept_input(Chardev *chr)
{
    reims_bt_pull(CHARDEV_REIMS_BT(chr));
}

/*
 * The modem lines: CTS, DSR and DCD asserted; the guest's RTS and DTR kept.
 * The line's speed changes nothing.
 */
static int reims_bt_chr_ioctl(Chardev *chr, int cmd, void *arg)
{
    ReimsBtChardev *line = CHARDEV_REIMS_BT(chr);

    switch (cmd) {
    case CHR_IOCTL_SERIAL_SET_PARAMS:
        return 0;
    case CHR_IOCTL_SERIAL_SET_TIOCM:
        line->tiocm = *(int *)arg & (CHR_TIOCM_RTS | CHR_TIOCM_DTR);
        return 0;
    case CHR_IOCTL_SERIAL_GET_TIOCM:
        *(int *)arg = line->tiocm | CHR_TIOCM_CTS | CHR_TIOCM_DSR |
                      CHR_TIOCM_CAR;
        return 0;
    default:
        return -ENOTSUP;
    }
}

static void reims_bt_chardev_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_write = reims_bt_chr_write;
    cc->chr_accept_input = reims_bt_chr_accept_input;
    cc->chr_ioctl = reims_bt_chr_ioctl;
}

/* The bytes of an access of size bytes at byte lane of a 32-bit register. */
static uint32_t reims_bt_lanes(unsigned lane, unsigned size)
{
    uint32_t bytes = size >= 4 ? UINT32_MAX : (1u << (size * 8)) - 1;

    return bytes << (lane * 8);
}

/* A 32-bit register's value, at its aligned offset addr. */
static uint32_t reims_bt_register(ReimsBtUartState *s, hwaddr addr)
{
    SerialState *u = &s->serial;
    uint32_t v = 0;

    switch (addr) {
    case REIMS_BT_USR:
        v = (1 << 1) | (1 << 2);
        if (u->lsr & REIMS_BT_LSR_DR) {
            v |= 1 << 3;
        }
        break;
    case REIMS_BT_RFL:
        if (u->fcr & REIMS_BT_FCR_FE) {
            v = fifo8_num_used(&u->recv_fifo);
        } else {
            v = !!(u->lsr & REIMS_BT_LSR_DR);
        }
        break;
    case REIMS_BT_HTX:
        v = s->htx;
        break;
    case REIMS_BT_CPR:
        v = REIMS_BT_CPR_VALUE;
        break;
    case REIMS_BT_UCV:
        v = REIMS_BT_UCV_VALUE;
        break;
    case REIMS_BT_CTR:
        v = REIMS_BT_CTR_VALUE;
        break;
    case REIMS_BT_CAPS:
        v = REIMS_BT_CAPS_VALUE;
        break;
    default:
        if (addr >= REIMS_BT_PRIVATE &&
            addr < REIMS_BT_PRIVATE + REIMS_BT_PRIVATE_SIZE) {
            v = s->private_block[(addr - REIMS_BT_PRIVATE) >> 2];
        }
        break;
    }
    return v;
}

static uint64_t reims_bt_registers_read(void *opaque, hwaddr addr,
                                        unsigned size)
{
    ReimsBtUartState *s = opaque;
    hwaddr reg = addr & ~3;
    unsigned lane = addr & 3;

    if (addr < REIMS_BT_REGISTERS_SIZE) {
        s->reads[addr >> 2]++;
        s->accessed = true;
    }
    if (reg < REIMS_BT_16550_END) {
        return lane ? 0 : serial_io_ops.read(&s->serial, reg >> 2, 1);
    }
    return (reims_bt_register(s, reg) & reims_bt_lanes(lane, size)) >>
           (lane * 8);
}

/*
 * The UART's own reset (the software reset register's bit 0): the 16550's
 * registers back to the values the serial core's reset gives them, written
 * through its registers, since that reset runs only at the machine's
 * (qemu_register_reset): interrupts off, both FIFOs cleared and off, the
 * divisor of 9600 baud, a line control of 0, OUT2 alone in the modem control
 * and the scratch register cleared; and the halt-TX register cleared.
 */
static void reims_bt_uart_soft_reset(ReimsBtUartState *s)
{
    static const uint8_t writes[][2] = {
        { 3, 0x00 },    /* LCR: the divisor latch closed */
        { 1, 0x00 },    /* IER */
        { 2, 0x06 },    /* FCR: both FIFOs cleared, and off */
        { 3, 0x80 },    /* LCR: the divisor latch open */
        { 0, 0x0c },    /* DLL */
        { 1, 0x00 },    /* DLM */
        { 3, 0x00 },    /* LCR */
        { 4, 0x08 },    /* MCR: OUT2 */
        { 7, 0x00 },    /* SCR */
    };
    size_t i;

    for (i = 0; i < ARRAY_SIZE(writes); i++) {
        serial_io_ops.write(&s->serial, writes[i][0], writes[i][1], 1);
    }
    s->htx = 0;
}

static void reims_bt_registers_write(void *opaque, hwaddr addr,
                                     uint64_t value, unsigned size)
{
    ReimsBtUartState *s = opaque;
    SerialState *u = &s->serial;
    hwaddr reg = addr & ~3;
    unsigned lane = addr & 3;
    uint32_t mask = reims_bt_lanes(lane, size);

    if (addr < REIMS_BT_REGISTERS_SIZE) {
        s->writes[addr >> 2]++;
        s->accessed = true;
    }
    if (reg < REIMS_BT_16550_END) {
        if (!lane) {
            serial_io_ops.write(u, reg >> 2, value & 0xff, 1);
        }
        return;
    }
    /*
     * The written bytes in place, the others 0: the SRR and HTX act on their
     * low byte alone, and the private block keeps the bytes written.
     */
    value = (value << (lane * 8)) & mask;
    switch (reg) {
    case REIMS_BT_SRR:
        if (value & 1) {
            reims_bt_uart_soft_reset(s);
        } else if (value & 6) {
            /* The FIFOs' clears, through the core's FIFO control. */
            serial_io_ops.write(u, 2,
                                (u->fcr & ~(REIMS_BT_FCR_RX_CLEAR |
                                            REIMS_BT_FCR_TX_CLEAR)) |
                                ((value & 2) ? REIMS_BT_FCR_RX_CLEAR : 0) |
                                ((value & 4) ? REIMS_BT_FCR_TX_CLEAR : 0), 1);
        }
        break;
    case REIMS_BT_HTX:
        if (mask & 1) {
            s->htx = value & 1;
        }
        break;
    default:
        if (reg >= REIMS_BT_PRIVATE && reg < REIMS_BT_CAPS) {
            uint32_t *word = &s->private_block[(reg - REIMS_BT_PRIVATE) >> 2];

            *word = (*word & ~mask) | value;
        }
        break;
    }
}

static const MemoryRegionOps reims_bt_registers_ops = {
    .read = reims_bt_registers_read,
    .write = reims_bt_registers_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/*
 * The slots of counts that are not 0, each with its count, at most
 * REIMS_BT_LOGGED_SLOTS of them and then how many more, or " none"; the
 * counts back to 0.
 */
static void reims_bt_slots(GString *out, uint32_t *counts)
{
    unsigned named = 0, more = 0;
    int i;

    for (i = 0; i < REIMS_BT_SLOTS; i++) {
        if (!counts[i]) {
            continue;
        }
        if (named < REIMS_BT_LOGGED_SLOTS) {
            g_string_append_printf(out, " 0x%03x x%u", i * 4, counts[i]);
            named++;
        } else {
            more++;
        }
        counts[i] = 0;
    }
    if (more) {
        g_string_append_printf(out, " and %u more", more);
    }
    if (!named) {
        g_string_append(out, " none");
    }
}

/* The register slots the guest read and wrote since the last time, if any. */
static void reims_bt_log_accesses(ReimsBtUartState *s)
{
    g_autoptr(GString) reads = g_string_new(NULL);
    g_autoptr(GString) writes = g_string_new(NULL);

    if (!s->accessed) {
        return;
    }
    s->accessed = false;
    reims_bt_slots(reads, s->reads);
    reims_bt_slots(writes, s->writes);
    info_report("%s: registers read:%s; written:%s", TYPE_REIMS_BT_UART,
                reads->str, writes->str);
}

static void reims_bt_write_counts(ReimsBtUartState *s)
{
    reims_bt_log_accesses(s);
    rvg_bluetooth_device_write_counts(s->device);
}

static void reims_bt_counts(void *opaque)
{
    ReimsBtUartState *s = opaque;

    reims_bt_write_counts(s);
    timer_mod(s->counts,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + REIMS_BT_COUNTS_MS);
}

static void reims_bt_write_counts_set(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    ReimsBtUartState *s = REIMS_BT_UART(obj);
    bool value;

    if (!visit_type_bool(v, name, &value, errp)) {
        return;
    }
    if (value && s->device) {
        reims_bt_write_counts(s);
    }
}

static void reims_bt_uart_write_config(PCIDevice *dev, uint32_t addr,
                                       uint32_t value, int len)
{
    ReimsBtUartState *s = REIMS_BT_UART(dev);

    pci_default_write_config(dev, addr, value, len);
    if (addr >= PCI_CONFIG_HEADER_SIZE && s->device) {
        rvg_bluetooth_device_config_write(s->device, addr, value, len);
    }
}

/* Counts, in *opaque, the devices of this type on a bus. */
static void reims_bt_uart_count_on_bus(PCIBus *bus, PCIDevice *d,
                                        void *opaque)
{
    if (object_dynamic_cast(OBJECT(d), TYPE_REIMS_BT_UART)) {
        (*(int *)opaque)++;
    }
}

/* Whether another reims-bt-uart sits on dev's bus (dev is on it already). */
static bool reims_bt_uart_bus_has_another(PCIDevice *dev)
{
    int n = 0;

    pci_for_each_device_under_bus(pci_get_bus(dev), reims_bt_uart_count_on_bus,
                                  &n);
    return n > 1;
}

static void reims_bt_uart_realize(PCIDevice *dev, Error **errp)
{
    ReimsBtUartState *s = REIMS_BT_UART(dev);
    RvgBluetoothCallbacks cb = {
        .struct_size = sizeof(cb),
        .ctx = s,
        .bytes_waiting = reims_bt_bytes_waiting,
    };
    RvgBluetoothDeviceConfig c = {
        .struct_size = sizeof(c),
        .callbacks = &cb,
    };
    RvgStatus status;
    int i;

    if (reims_bt_uart_bus_has_another(dev)) {
        error_setg(errp, "%s: a second one on bus %s: its ACPI node, %s, "
                   "would be named twice in the bus's scope",
                   TYPE_REIMS_BT_UART, BUS(pci_get_bus(dev))->name,
                   REIMS_BT_ACPI_NAME);
        return;
    }
    qemu_macaddr_default_if_unset(&s->address);
    /* The controller answers its address least significant byte first. */
    for (i = 0; i < 6; i++) {
        c.address[i] = s->address.a[5 - i];
    }
    reims_bt_identity(c.address, c.identity);
    /* Made first: the library may link, and call bytes_waiting, at once. */
    s->waiting = qemu_bh_new(reims_bt_waiting_bh, s);
    status = rvg_bluetooth_device_create(&c, &s->device);
    if (status != RVG_OK) {
        error_setg(errp, "%s: rvg_bluetooth_device_create: %s",
                   TYPE_REIMS_BT_UART, rvg_status_message(status));
        qemu_bh_delete(s->waiting);
        s->waiting = NULL;
        return;
    }

    s->line = qemu_chardev_new(NULL, TYPE_CHARDEV_REIMS_BT, NULL, NULL,
                               errp);
    if (!s->line) {
        goto fail;
    }
    CHARDEV_REIMS_BT(s->line)->port = s;
    qdev_prop_set_chr(DEVICE(&s->serial), "chardev", s->line);
    if (!qdev_realize(DEVICE(&s->serial), NULL, errp)) {
        goto fail;
    }
    dev->config[PCI_INTERRUPT_PIN] = 1;
    s->serial.irq = pci_allocate_irq(dev);

    /* The method registers keep no write (QEMU's default keeps every one). */
    memset(dev->wmask + RVG_BLUETOOTH_CONFIG_METHOD_ARGC, 0,
           RVG_BLUETOOTH_CONFIG_METHOD_NAME + 4 -
           RVG_BLUETOOTH_CONFIG_METHOD_ARGC);

    memory_region_init_io(&s->registers, OBJECT(s), &reims_bt_registers_ops,
                          s, "reims-bt-uart-registers",
                          REIMS_BT_REGISTERS_SIZE);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->registers);

    s->counts = timer_new_ms(QEMU_CLOCK_VIRTUAL, reims_bt_counts, s);
    timer_mod(s->counts,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + REIMS_BT_COUNTS_MS);
    return;

fail:
    /*
     * The core's frontend lets go of the line before the line goes, and the
     * line of the port, before the library's device goes.
     */
    qemu_chr_fe_deinit(&s->serial.chr, false);
    if (s->line) {
        CHARDEV_REIMS_BT(s->line)->port = NULL;
        object_unparent(OBJECT(s->line));
        s->line = NULL;
    }
    /* The release waits for the link's thread: no bytes_waiting after it. */
    rvg_bluetooth_device_release(s->device);
    s->device = NULL;
    qemu_bh_delete(s->waiting);
    s->waiting = NULL;
}

static void reims_bt_uart_exit(PCIDevice *dev)
{
    ReimsBtUartState *s = REIMS_BT_UART(dev);

    if (s->counts) {
        timer_free(s->counts);
        s->counts = NULL;
    }
    qdev_unrealize(DEVICE(&s->serial));
    qemu_free_irq(s->serial.irq);
    if (s->line) {
        CHARDEV_REIMS_BT(s->line)->port = NULL;
        object_unparent(OBJECT(s->line));
        s->line = NULL;
    }
    if (s->device) {
        reims_bt_write_counts(s);
        /* It waits for the link's thread: no bytes_waiting after it. */
        rvg_bluetooth_device_release(s->device);
        s->device = NULL;
    }
    if (s->waiting) {
        qemu_bh_delete(s->waiting);
        s->waiting = NULL;
    }
}

/*
 * The port's reset, at the machine's and at its bus's (a bridge's secondary
 * bus reset, a hot plug): the 16550 core's registers back to their values at
 * reset too, through the UART's own reset, as the core's own reset runs only
 * at the machine's.
 */
static void reims_bt_uart_reset(Object *obj, ResetType type)
{
    ReimsBtUartState *s = REIMS_BT_UART(obj);

    memset(s->private_block, 0, sizeof(s->private_block));
    if (s->device) {
        rvg_bluetooth_device_reset(s->device);
    }
    if (DEVICE(&s->serial)->realized) {
        reims_bt_uart_soft_reset(s);
    } else {
        s->htx = 0;
    }
}

static const char *reims_bt_uart_aml_name(AcpiDevAmlIf *adev)
{
    return REIMS_BT_ACPI_NAME;
}

/*
 * Method (_DSM, 4) of the controller's node. For the device-properties UUID,
 * function 0 answers a buffer of 3 (functions 0 and 1 are there), and any
 * other function the properties, a package of names and values in turn:
 * "compatible", and the compatible ID as a buffer, its NUL included. For
 * any other UUID it answers a buffer of 0, no function.
 */
static Aml *reims_bt_uart_dsm(void)
{
    uint8_t functions[] = { 0x03 }, none[] = { 0x00 };
    uint8_t compatible[] = REIMS_BT_ACPI_CHILD_COMPATIBLE;
    Aml *method, *uuid, *query, *props;

    method = aml_method("_DSM", 4, AML_NOTSERIALIZED);
    uuid = aml_if(aml_equal(aml_arg(0),
                            aml_touuid(REIMS_BT_ACPI_PROPS_UUID)));
    query = aml_if(aml_equal(aml_arg(2), aml_int(0)));
    aml_append(query, aml_return(aml_buffer(sizeof(functions), functions)));
    aml_append(uuid, query);
    props = aml_package(2);
    aml_append(props, aml_string("compatible"));
    aml_append(props, aml_buffer(sizeof(compatible), compatible));
    aml_append(uuid, aml_return(props));
    aml_append(method, uuid);
    aml_append(method, aml_return(aml_buffer(sizeof(none), none)));
    return method;
}

/*
 * In the port's node, the region over the library's method registers; and
 * the controller's node, Device (BLTH) with _ADR 0, its _CID and its _DSM,
 * holding per method a stub that stores its argument count, its arguments
 * and its name there, in that order, through the port's node (^^<field>: a
 * method's own scope is the method, whose parent is BLTH, whose parent is
 * the port's node).
 */
static void reims_bt_uart_build_aml(AcpiDevAmlIf *adev, Aml *scope)
{
    Aml *field, *child, *cid, *method;
    size_t i;
    int a;

    QEMU_BUILD_BUG_ON(RVG_BLUETOOTH_CONFIG_METHOD_ARGS !=
                      RVG_BLUETOOTH_CONFIG_METHOD_ARGC + 4);
    QEMU_BUILD_BUG_ON(RVG_BLUETOOTH_CONFIG_METHOD_RET !=
                      RVG_BLUETOOTH_CONFIG_METHOD_ARGS +
                      4 * RVG_BLUETOOTH_CONFIG_METHOD_MAX_ARGS);
    QEMU_BUILD_BUG_ON(RVG_BLUETOOTH_CONFIG_METHOD_NAME !=
                      RVG_BLUETOOTH_CONFIG_METHOD_RET + 4);
    aml_append(scope, aml_operation_region("BTMC", AML_PCI_CONFIG,
                      aml_int(RVG_BLUETOOTH_CONFIG_METHOD_ARGC),
                      RVG_BLUETOOTH_CONFIG_METHOD_NAME + 4 -
                      RVG_BLUETOOTH_CONFIG_METHOD_ARGC));
    field = aml_field("BTMC", AML_DWORD_ACC, AML_NOLOCK, AML_PRESERVE);
    aml_append(field, aml_named_field("MARC", 32));
    for (a = 0; a < RVG_BLUETOOTH_CONFIG_METHOD_MAX_ARGS; a++) {
        char arg[5];

        snprintf(arg, sizeof(arg), "MAR%d", a);
        aml_append(field, aml_named_field(arg, 32));
    }
    aml_append(field, aml_named_field("MRET", 32));
    aml_append(field, aml_named_field("MNAM", 32));
    aml_append(scope, field);

    child = aml_device(REIMS_BT_ACPI_CHILD);
    aml_append(child, aml_name_decl("_ADR", aml_int(0)));
    cid = aml_string(REIMS_BT_ACPI_CHILD_COMPATIBLE);
    aml_append(child, aml_name_decl("_CID", cid));
    aml_append(child, reims_bt_uart_dsm());
    for (i = 0; i < ARRAY_SIZE(reims_bt_acpi_methods); i++) {
        const ReimsBtAcpiMethod *m = &reims_bt_acpi_methods[i];

        assert(strlen(m->name) == 4 &&
               m->args <= RVG_BLUETOOTH_CONFIG_METHOD_MAX_ARGS);
        method = aml_method(m->name, m->args, AML_SERIALIZED);
        aml_append(method, aml_store(aml_int(m->args), aml_name("^^MARC")));
        for (a = 0; a < m->args; a++) {
            aml_append(method, aml_store(aml_arg(a),
                                         aml_name("^^MAR%d", a)));
        }
        aml_append(method, aml_store(aml_int(ldl_le_p(m->name)),
                                     aml_name("^^MNAM")));
        aml_append(child, method);
    }
    aml_append(scope, child);
}

static void reims_bt_uart_init(Object *obj)
{
    ReimsBtUartState *s = REIMS_BT_UART(obj);

    object_initialize_child(obj, "serial", &s->serial, TYPE_SERIAL);
}

static const VMStateDescription vmstate_reims_bt_uart = {
    .name = TYPE_REIMS_BT_UART,
    .unmigratable = 1,
};

static const Property reims_bt_uart_properties[] = {
    DEFINE_PROP_MACADDR("address", ReimsBtUartState, address),
};

static void reims_bt_uart_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    AcpiDevAmlIfClass *adevc = ACPI_DEV_AML_IF_CLASS(klass);

    rc->phases.hold = reims_bt_uart_reset;
    adevc->dev_aml_name = reims_bt_uart_aml_name;
    adevc->build_dev_aml = reims_bt_uart_build_aml;
    dc->desc = "reims-vgpu Bluetooth controller model on a serial port";
    dc->vmsd = &vmstate_reims_bt_uart;
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
    device_class_set_props(dc, reims_bt_uart_properties);
    object_class_property_add(klass, "x-write-counts", "bool",
                              &bool_type_info, NULL,
                              reims_bt_write_counts_set, NULL, NULL);

    pci->vendor_id = RVG_BLUETOOTH_PCI_VENDOR_ID;
    pci->device_id = RVG_BLUETOOTH_PCI_DEVICE_ID;
    pci->class_id = RVG_BLUETOOTH_PCI_CLASS >> 8;
    pci->realize = reims_bt_uart_realize;
    pci->exit = reims_bt_uart_exit;
    pci->config_write = reims_bt_uart_write_config;
}

static const TypeInfo reims_bt_uart_types[] = {
    {
        .name          = TYPE_REIMS_BT_UART,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(ReimsBtUartState),
        .instance_init = reims_bt_uart_init,
        .class_init    = reims_bt_uart_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { TYPE_ACPI_DEV_AML_IF },
            { },
        },
    },
    {
        .name          = TYPE_CHARDEV_REIMS_BT,
        .parent        = TYPE_CHARDEV,
        .instance_size = sizeof(ReimsBtChardev),
        .class_init    = reims_bt_chardev_class_init,
    },
};
DEFINE_TYPES(reims_bt_uart_types)
