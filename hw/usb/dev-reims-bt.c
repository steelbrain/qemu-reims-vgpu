/*
 * QEMU usb-reims-bt device: a USB Bluetooth adapter whose controller is
 * reims-vgpu's Bluetooth controller model
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A full-speed USB device of the class the Bluetooth Core specification
 * gives an adapter (volume 4, part B): wireless controller, radio frequency,
 * Bluetooth programming interface. Its transport is that part's:
 *
 *  - interface 0: HCI commands as class requests on the control endpoint,
 *    HCI events on an interrupt endpoint, ACL data on two bulk endpoints;
 *  - interface 1: synchronous (SCO) data on two isochronous endpoints, whose
 *    alternate settings 0 to 5 give it no bandwidth to 49 bytes a frame.
 *
 * The controller is reims-vgpu's Bluetooth device (rvg_bluetooth_device_*,
 * reims_vgpu.h), which takes and gives H4 packets: each HCI packet after one
 * byte that names its kind. This file moves whole packets between the two.
 * Where the host's own adapter is shared with the guest, the library links
 * the controller to the Bluetooth sharing arbiter, and the controller's bytes
 * also come on their own: a thread of the library's calls bytes_waiting,
 * which schedules a bottom half that takes them on the main loop.
 *
 * An IN transfer carries bytes of one packet and ends at the packet's end,
 * whatever the endpoint's packet size: a guest's driver finds each packet's
 * length in its header, and an early end reads as a short transfer.
 *
 * Events and data come on endpoints of their own, which a guest reads each at
 * its own pace, so the controller's order is kept here: ACL data waits until
 * the guest has read every event the controller gave before it, each to its
 * last byte, and no later one. An event says what the data after it is: that
 * its link is there, or that it is encrypted. macOS 26.7.2 fails a pairing
 * whose first key it reads before the event that encrypted the link
 * (measured). Data that waits for a guest that reads no events goes with the
 * adapter's reset, as the events do.
 *
 * The address property is the VM's own, most significant byte first; unset,
 * it is QEMU's next default for a NIC. The guest's LE identity, which the
 * controller names to the arbiter, is that address with its two top bits set,
 * a static random address. The controller has the VM's own address too, but
 * where the host-address-file property names a file that holds the address of
 * the host's adapter: a guest that shares it reads that one once it is linked,
 * and macOS deletes its pairings where it starts under another, so the guest
 * reads it from its first start on, linked or not. The device is not
 * migratable.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qom/object.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/usb/usb.h"
#include "desc.h"
#include <reims_vgpu.h>

#define TYPE_USB_REIMS_BT "usb-reims-bt"
OBJECT_DECLARE_SIMPLE_TYPE(USBReimsBtState, USB_REIMS_BT)

/* The kinds of H4 packet (Core specification, volume 4, part A, 2). */
#define H4_COMMAND 0x01
#define H4_ACL     0x02
#define H4_SCO     0x03
#define H4_EVENT   0x04

/* The endpoints, by number. */
#define EP_EVENT 1
#define EP_ACL   2
#define EP_SCO   3

/*
 * The request an HCI command comes as (volume 4, part B, 2.2.2): a class
 * request to the device or the interface. Its bRequest is 0 there, and 0xe0 as
 * the USB transports of macOS 11 and 12 send it (measured).
 */
#define ClassDeviceOutRequest \
        ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_DEVICE) << 8)
#define REQ_COMMAND_OLD 0xe0

/* The most of the controller's bytes this file holds for the guest. */
#define WAITING_MAX (128 * KiB)

/* How often the library logs its counts. */
#define COUNTS_MS (60 * 1000)

/* One packet for the guest, its kind's byte left out. */
typedef struct BtPacket {
    QSIMPLEQ_ENTRY(BtPacket) next;
    /* It waits until the guest has read this many events (events_read). */
    uint64_t after;
    uint32_t len;
    uint32_t sent;
    uint8_t data[];
} BtPacket;

typedef QSIMPLEQ_HEAD(BtQueue, BtPacket) BtQueue;

struct USBReimsBtState {
    USBDevice dev;

    RvgBluetoothDevice *device;
    QEMUTimer *counts;
    /* Takes the arbiter's bytes on the main loop (bytes_waiting). */
    QEMUBH *waiting;

    /* The controller's bytes, up to the end of the packet they start. */
    GByteArray *in;
    /* Its whole packets the guest has not read yet, and their bytes. */
    BtQueue events;
    BtQueue acl;
    BtQueue sco;
    size_t held;
    /*
     * The events queued since the adapter's last reset, and how many of them
     * the guest has read whole.
     */
    uint64_t events_queued;
    uint64_t events_read;

    /* The guest's data, up to the end of the packet it starts. */
    GByteArray *acl_out;
    GByteArray *sco_out;

    MACAddr address;
    char *host_address_file;
};

enum {
    STR_MANUFACTURER = 1,
    STR_PRODUCT,
};

static const USBDescStrings reims_bt_strings = {
    [STR_MANUFACTURER] = "reims-vgpu",
    [STR_PRODUCT]      = "Bluetooth Adapter",
};

/* An alternate setting of interface 1, whose endpoints take `size` bytes. */
#define REIMS_BT_SCO_IFACE(alt, size) {                                   \
        .bInterfaceNumber              = 1,                               \
        .bAlternateSetting             = (alt),                           \
        .bNumEndpoints                 = 2,                               \
        .bInterfaceClass               = 0xe0,                            \
        .bInterfaceSubClass            = 0x01,                            \
        .bInterfaceProtocol            = 0x01,                            \
        .eps = (USBDescEndpoint[]) {                                      \
            {                                                             \
                .bEndpointAddress      = USB_DIR_IN | EP_SCO,             \
                .bmAttributes          = USB_ENDPOINT_XFER_ISOC,          \
                .wMaxPacketSize        = (size),                          \
                .bInterval             = 1,                               \
            }, {                                                          \
                .bEndpointAddress      = USB_DIR_OUT | EP_SCO,            \
                .bmAttributes          = USB_ENDPOINT_XFER_ISOC,          \
                .wMaxPacketSize        = (size),                          \
                .bInterval             = 1,                               \
            },                                                            \
        },                                                                \
    }

static const USBDescIface reims_bt_ifaces[] = {
    {
        .bInterfaceNumber              = 0,
        .bNumEndpoints                 = 3,
        .bInterfaceClass               = 0xe0,
        .bInterfaceSubClass            = 0x01,
        .bInterfaceProtocol            = 0x01,
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress      = USB_DIR_IN | EP_EVENT,
                .bmAttributes          = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize        = 16,
                .bInterval             = 1,
            }, {
                .bEndpointAddress      = USB_DIR_IN | EP_ACL,
                .bmAttributes          = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize        = 64,
            }, {
                .bEndpointAddress      = USB_DIR_OUT | EP_ACL,
                .bmAttributes          = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize        = 64,
            },
        },
    },
    REIMS_BT_SCO_IFACE(0, 0),
    REIMS_BT_SCO_IFACE(1, 9),
    REIMS_BT_SCO_IFACE(2, 17),
    REIMS_BT_SCO_IFACE(3, 25),
    REIMS_BT_SCO_IFACE(4, 33),
    REIMS_BT_SCO_IFACE(5, 49),
};

static const USBDescDevice reims_bt_device = {
    .bcdUSB                        = 0x0200,
    .bDeviceClass                  = 0xe0,
    .bDeviceSubClass               = 0x01,
    .bDeviceProtocol               = 0x01,
    .bMaxPacketSize0               = 64,
    .bNumConfigurations            = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces        = 2,
            .bConfigurationValue   = 1,
            .bmAttributes          = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER,
            .bMaxPower             = 0,
            .nif                   = ARRAY_SIZE(reims_bt_ifaces),
            .ifs                   = reims_bt_ifaces,
        },
    },
};

/*
 * The adapter's IDs: a vendor whose adapters the guest's Bluetooth service
 * takes on USB, and a generic Bluetooth 4 adapter of that vendor's.
 */
static const USBDesc reims_bt_desc = {
    .id = {
        .idVendor                  = 0x0a5c,
        .idProduct                 = 0x21e8,
        .bcdDevice                 = 0x0112,
        .iManufacturer             = STR_MANUFACTURER,
        .iProduct                  = STR_PRODUCT,
    },
    .full = &reims_bt_device,
    .str  = reims_bt_strings,
};

static void reims_bt_drop_queue(USBReimsBtState *s, BtQueue *queue)
{
    BtPacket *packet;

    while ((packet = QSIMPLEQ_FIRST(queue))) {
        QSIMPLEQ_REMOVE_HEAD(queue, next);
        s->held -= packet->len;
        g_free(packet);
    }
}

static void reims_bt_drop_all(USBReimsBtState *s)
{
    reims_bt_drop_queue(s, &s->events);
    reims_bt_drop_queue(s, &s->acl);
    reims_bt_drop_queue(s, &s->sco);
    s->events_queued = 0;
    s->events_read = 0;
    g_byte_array_set_size(s->in, 0);
    g_byte_array_set_size(s->acl_out, 0);
    g_byte_array_set_size(s->sco_out, 0);
}

/*
 * The length of the H4 packet `in` starts, its kind's byte included; 0 where
 * its header is not whole yet, or -1 for a kind no controller sends.
 */
static ssize_t reims_bt_packet_len(const GByteArray *in)
{
    if (in->len < 1) {
        return 0;
    }
    switch (in->data[0]) {
    case H4_EVENT:
        return in->len < 3 ? 0 : 3 + in->data[2];
    case H4_ACL:
        return in->len < 5 ? 0 : 5 + lduw_le_p(in->data + 3);
    case H4_SCO:
        return in->len < 4 ? 0 : 4 + in->data[3];
    default:
        return -1;
    }
}

/* The first packet of `in`, `len` bytes with its kind's, to its queue. */
static void reims_bt_queue_packet(USBReimsBtState *s, size_t len)
{
    uint8_t kind = s->in->data[0];
    BtPacket *packet = g_malloc(sizeof(*packet) + len - 1);

    packet->after = 0;
    packet->len = len - 1;
    packet->sent = 0;
    memcpy(packet->data, s->in->data + 1, len - 1);
    s->held += packet->len;
    switch (kind) {
    case H4_EVENT:
        QSIMPLEQ_INSERT_TAIL(&s->events, packet, next);
        s->events_queued++;
        break;
    case H4_ACL:
        packet->after = s->events_queued;
        QSIMPLEQ_INSERT_TAIL(&s->acl, packet, next);
        break;
    default:
        QSIMPLEQ_INSERT_TAIL(&s->sco, packet, next);
        break;
    }
    g_byte_array_remove_range(s->in, 0, len);
}

/* The controller's bytes into packets, while there is room for them. */
static void reims_bt_pull(USBReimsBtState *s)
{
    uint8_t buf[1024];
    size_t n;

    while (s->held < WAITING_MAX &&
           (n = rvg_bluetooth_device_read(s->device, buf, sizeof(buf)))) {
        ssize_t len;

        g_byte_array_append(s->in, buf, n);
        while ((len = reims_bt_packet_len(s->in)) > 0 && len <= s->in->len) {
            reims_bt_queue_packet(s, len);
        }
        if (len < 0) {
            /* Nothing after a byte that names no packet can be read. */
            g_byte_array_set_size(s->in, 0);
        }
    }
    if (!s->dev.attached) {
        return;
    }
    if (!QSIMPLEQ_EMPTY(&s->events)) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, EP_EVENT), 0);
    }
    if (!QSIMPLEQ_EMPTY(&s->acl)) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, EP_ACL), 0);
    }
}

/*
 * A thread of the library's: bytes came from the Bluetooth sharing arbiter,
 * or the controller ended an inquiry. It runs off QEMU's threads, so it
 * schedules the bottom half and does nothing else.
 */
static void reims_bt_bytes_waiting(void *ctx)
{
    USBReimsBtState *s = ctx;

    qemu_bh_schedule(s->waiting);
}

static void reims_bt_waiting_bh(void *opaque)
{
    reims_bt_pull(opaque);
}

/*
 * One packet of the guest's to the controller. The controller answers inside
 * the write; its answer is taken from the bottom half, as an endpoint must
 * not be woken while a packet of the guest's is being handled.
 */
static void reims_bt_send(USBReimsBtState *s, uint8_t kind,
                          const uint8_t *data, size_t len)
{
    g_autofree uint8_t *packet = g_malloc(len + 1);

    packet[0] = kind;
    memcpy(packet + 1, data, len);
    rvg_bluetooth_device_write(s->device, packet, len + 1);
    qemu_bh_schedule(s->waiting);
}

static void reims_bt_handle_reset(USBDevice *dev)
{
    USBReimsBtState *s = USB_REIMS_BT(dev);

    reims_bt_drop_all(s);
    rvg_bluetooth_device_reset(s->device);
}

static void reims_bt_handle_control(USBDevice *dev, USBPacket *p, int request,
                                    int value, int index, int length,
                                    uint8_t *data)
{
    USBReimsBtState *s = USB_REIMS_BT(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length,
                                data) >= 0) {
        return;
    }
    switch (request) {
    case ClassDeviceOutRequest:
    case ClassInterfaceOutRequest:
    case ClassDeviceOutRequest | REQ_COMMAND_OLD:
    case ClassInterfaceOutRequest | REQ_COMMAND_OLD:
        /* An HCI command: its opcode, its length, then its parameters. */
        if (length < 3 || length != 3 + data[2]) {
            p->status = USB_RET_STALL;
            return;
        }
        reims_bt_send(s, H4_COMMAND, data, length);
        return;
    case EndpointOutRequest | USB_REQ_CLEAR_FEATURE:
        return;
    default:
        p->status = USB_RET_STALL;
        return;
    }
}

/*
 * The next bytes of `queue`'s first packet, or a NAK where it has none or the
 * packet waits for an event the guest has not read, which reims_bt_pull ends
 * once there is one to read. An isochronous endpoint has no NAK: its frame ends
 * empty, so the guest's transfers go on at the bus's pace, and it takes at most
 * one USB packet a frame.
 */
static void reims_bt_packet_in(USBReimsBtState *s, BtQueue *queue,
                               USBPacket *p)
{
    BtPacket *packet = QSIMPLEQ_FIRST(queue);
    size_t n;

    if (!packet || packet->after > s->events_read) {
        if (p->ep->nr != EP_SCO) {
            p->status = USB_RET_NAK;
        }
        return;
    }
    n = MIN(packet->len - packet->sent, p->iov.size - p->actual_length);
    if (p->ep->nr == EP_SCO) {
        n = MIN(n, p->ep->max_packet_size);
    }
    usb_packet_copy(p, packet->data + packet->sent, n);
    packet->sent += n;
    if (packet->sent < packet->len) {
        return;
    }
    QSIMPLEQ_REMOVE_HEAD(queue, next);
    s->held -= packet->len;
    g_free(packet);
    if (p->ep->nr == EP_EVENT) {
        s->events_read++;
    }
    /* Room for what the controller still holds, and data that waited. */
    qemu_bh_schedule(s->waiting);
}

/*
 * The guest's data on an OUT endpoint, whose packets have a header of
 * `header` bytes that ends in a length of `field` bytes: each whole packet
 * goes to the controller, and what is left of one waits for the next transfer.
 * The guest chooses a transfer's size, up to gigabytes over the same few
 * pages. A guest's driver sends each packet in a transfer of its own, so one
 * longer than the longest packet stalls, before any of it is taken: `out`
 * never holds more than two packets, and a transfer holds the main loop for
 * no longer than one packet's bytes take.
 */
static void reims_bt_data_out(USBReimsBtState *s, GByteArray *out,
                              uint8_t kind, size_t header, size_t field,
                              USBPacket *p)
{
    size_t max = header + (field == 2 ? UINT16_MAX : UINT8_MAX);
    size_t size = p->iov.size - p->actual_length;
    size_t had = out->len;
    size_t taken = 0;

    if (size > max) {
        g_byte_array_set_size(out, 0);
        p->status = USB_RET_STALL;
        return;
    }
    if (!size) {
        return;
    }
    g_byte_array_set_size(out, had + size);
    usb_packet_copy(p, out->data + had, size);
    while (out->len - taken >= header) {
        const uint8_t *packet = out->data + taken;
        const uint8_t *length = packet + header - field;
        size_t len = header + (field == 2 ? lduw_le_p(length) : *length);

        if (out->len - taken < len) {
            break;
        }
        reims_bt_send(s, kind, packet, len);
        taken += len;
    }
    if (taken) {
        g_byte_array_remove_range(out, 0, taken);
    }
}

static void reims_bt_handle_data(USBDevice *dev, USBPacket *p)
{
    USBReimsBtState *s = USB_REIMS_BT(dev);

    if (p->pid == USB_TOKEN_IN) {
        switch (p->ep->nr) {
        case EP_EVENT:
            reims_bt_packet_in(s, &s->events, p);
            return;
        case EP_ACL:
            reims_bt_packet_in(s, &s->acl, p);
            return;
        case EP_SCO:
            reims_bt_packet_in(s, &s->sco, p);
            return;
        }
    } else if (p->pid == USB_TOKEN_OUT) {
        switch (p->ep->nr) {
        case EP_ACL:
            reims_bt_data_out(s, s->acl_out, H4_ACL, 4, 2, p);
            return;
        case EP_SCO:
            reims_bt_data_out(s, s->sco_out, H4_SCO, 3, 1, p);
            return;
        }
    }
    p->status = USB_RET_STALL;
}

/* A new alternate setting of the synchronous interface starts empty. */
static void reims_bt_set_interface(USBDevice *dev, int interface, int old,
                                   int new)
{
    USBReimsBtState *s = USB_REIMS_BT(dev);

    if (interface == 1) {
        reims_bt_drop_queue(s, &s->sco);
        g_byte_array_set_size(s->sco_out, 0);
    }
}

static void reims_bt_counts(void *opaque)
{
    USBReimsBtState *s = opaque;

    rvg_bluetooth_device_write_counts(s->device);
    timer_mod(s->counts,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + COUNTS_MS);
}

/* x-write-counts: the library logs its counts now. */
static void reims_bt_write_counts_set(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    USBReimsBtState *s = USB_REIMS_BT(obj);
    bool value;

    if (visit_type_bool(v, name, &value, errp) && value && s->device) {
        rvg_bluetooth_device_write_counts(s->device);
    }
}

/*
 * The guest's LE identity: `address` (least significant byte first) with the
 * two top bits of its last byte set; none (all zeros) where its other 46 bits
 * are all zeros or all ones, which no static random address has.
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

/*
 * The address the file at `path` holds, least significant byte first: six
 * bytes in lower-case hexadecimal, the most significant first, with colons
 * between them and a newline after, and neither all zeros nor all ones. False
 * where the file cannot be read or holds anything else; what it holds is not
 * printed.
 */
static bool reims_bt_read_address(const char *path, uint8_t address[6])
{
    static const uint8_t zeros[6];
    static const uint8_t ones[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    g_autoptr(GError) err = NULL;
    g_autofree char *text = NULL;
    uint8_t read[6] = { 0 };
    gsize len;
    int i;

    if (!g_file_get_contents(path, &text, &len, &err)) {
        warn_report("%s: host-address-file: %s", TYPE_USB_REIMS_BT,
                    err->message);
        return false;
    }
    if (len != 18) {
        goto malformed;
    }
    for (i = 0; i < 18; i++) {
        char c = text[i];

        if (i % 3 == 2) {
            if (c != (i == 17 ? '\n' : ':')) {
                goto malformed;
            }
        } else if (g_ascii_isxdigit(c) && !g_ascii_isupper(c)) {
            read[5 - i / 3] = read[5 - i / 3] << 4 | g_ascii_xdigit_value(c);
        } else {
            goto malformed;
        }
    }
    if (!memcmp(read, zeros, 6) || !memcmp(read, ones, 6)) {
        goto malformed;
    }
    memcpy(address, read, 6);
    return true;

malformed:
    warn_report("%s: host-address-file: %s holds no Bluetooth address",
                TYPE_USB_REIMS_BT, path);
    return false;
}

static void reims_bt_realize(USBDevice *dev, Error **errp)
{
    USBReimsBtState *s = USB_REIMS_BT(dev);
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

    usb_desc_init(dev);
    QSIMPLEQ_INIT(&s->events);
    QSIMPLEQ_INIT(&s->acl);
    QSIMPLEQ_INIT(&s->sco);
    qemu_macaddr_default_if_unset(&s->address);
    /* The controller answers its address least significant byte first. */
    for (i = 0; i < 6; i++) {
        c.address[i] = s->address.a[5 - i];
    }
    reims_bt_identity(c.address, c.identity);
    if (s->host_address_file) {
        /* Where it gives none, the controller keeps the VM's own. */
        reims_bt_read_address(s->host_address_file, c.address);
    }
    /* Made first: the library may link, and call bytes_waiting, at once. */
    s->waiting = qemu_bh_new(reims_bt_waiting_bh, s);
    status = rvg_bluetooth_device_create(&c, &s->device);
    if (status != RVG_OK) {
        error_setg(errp, "%s: rvg_bluetooth_device_create: %s",
                   TYPE_USB_REIMS_BT, rvg_status_message(status));
        qemu_bh_delete(s->waiting);
        s->waiting = NULL;
        return;
    }
    s->in = g_byte_array_new();
    s->acl_out = g_byte_array_new();
    s->sco_out = g_byte_array_new();
    s->counts = timer_new_ms(QEMU_CLOCK_VIRTUAL, reims_bt_counts, s);
    timer_mod(s->counts,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + COUNTS_MS);
}

static void reims_bt_unrealize(USBDevice *dev)
{
    USBReimsBtState *s = USB_REIMS_BT(dev);

    timer_free(s->counts);
    rvg_bluetooth_device_write_counts(s->device);
    /* It waits for the link's thread: no bytes_waiting after it. */
    rvg_bluetooth_device_release(s->device);
    s->device = NULL;
    qemu_bh_delete(s->waiting);
    reims_bt_drop_all(s);
    g_byte_array_unref(s->in);
    g_byte_array_unref(s->acl_out);
    g_byte_array_unref(s->sco_out);
}

static const VMStateDescription vmstate_reims_bt = {
    .name = TYPE_USB_REIMS_BT,
    .unmigratable = 1,
};

static const Property reims_bt_properties[] = {
    DEFINE_PROP_MACADDR("address", USBReimsBtState, address),
    DEFINE_PROP_STRING("host-address-file", USBReimsBtState,
                       host_address_file),
};

static void reims_bt_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc   = "reims-vgpu Bluetooth adapter";
    uc->usb_desc       = &reims_bt_desc;
    uc->realize        = reims_bt_realize;
    uc->unrealize      = reims_bt_unrealize;
    uc->handle_reset   = reims_bt_handle_reset;
    uc->handle_control = reims_bt_handle_control;
    uc->handle_data    = reims_bt_handle_data;
    uc->set_interface  = reims_bt_set_interface;
    uc->handle_attach  = usb_desc_attach;
    dc->desc = "reims-vgpu Bluetooth adapter";
    dc->vmsd = &vmstate_reims_bt;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_props(dc, reims_bt_properties);
    object_class_property_add(klass, "x-write-counts", "bool",
                              &bool_type_info, NULL,
                              reims_bt_write_counts_set, NULL, NULL);
}

static const TypeInfo reims_bt_types[] = {
    {
        .name          = TYPE_USB_REIMS_BT,
        .parent        = TYPE_USB_DEVICE,
        .instance_size = sizeof(USBReimsBtState),
        .class_init    = reims_bt_class_init,
    },
};
DEFINE_TYPES(reims_bt_types)
