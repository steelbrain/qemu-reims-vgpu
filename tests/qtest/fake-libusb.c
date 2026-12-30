/*
 * A stand-in for libusb with one device, for usb-host-test: loaded before the
 * real one (LD_PRELOAD). It writes what QEMU asks of the device to the file
 * log in $FAKE_LIBUSB_DIR, and a call that waits for the device, as each does
 * for a device that does not answer, returns only once the test lets it: the
 * file hold there names the call and the milliseconds it lasts at most.
 *
 * As Linux's usbfs, it holds one lock of the device through each call. A
 * caller that finds it held writes BLOCKED: QEMU's main loop would have stood
 * still there.
 *
 * Where the file devices is there, the host has the devices of its lines
 * instead, each a port, an address, a product ID and a serial number, "-" for
 * none, "?" for one that can't be read. Each look at them writes which of them
 * QEMU has open.
 *
 * Where the file bulk is there, the device's bulk endpoints answer. Its line
 * has the bytes that one transfer may hold, beyond which the host refuses it
 * for want of memory, as Linux's usbfs; the bytes that the device moves; what
 * it does then, "short", "stall", or "silent", or "reset": nothing until the
 * device is reset, as which it moves the transfer whole, or "stuck": nothing,
 * not as it is canceled either, until QEMU looks at the host's devices with the
 * file let-go there; and the packets of its endpoints' bursts, less one. The
 * byte at offset n of what an endpoint moves is fake_byte(n). Each transfer is
 * logged with its length.
 *
 * Where the file iso is there, libusb has no file descriptors, as on Windows,
 * and each look for transfers that are done is logged as "poll". The device's
 * endpoints are isochronous then. They take as many transfers as the file's
 * line says, after which the device is gone. A transfer is done at once, or,
 * where the line says "held" too, once the file let-go is there. Where it says
 * "fast", the device is a high speed one, and each transfer out is logged with
 * its packets and its length. Its packets lie back to back, and the byte at
 * offset n of all of them is fake_byte(n). Where it says "stuck", a transfer is
 * done as for "held", and to cancel it does nothing.
 *
 * libusb forgets the transfers in flight of a device that is closed, and then
 * writes to address 0 where one of them had completed already, unseen by QEMU.
 * Here a close with any in flight ends QEMU at once, as does one from a
 * callback, after which libusb goes on with the handle.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <poll.h>
#include <libusb.h>

struct libusb_device {
    int port, addr, product;
    char serial[32];
    struct libusb_device_handle *open; /* of one in the file devices */
};
struct libusb_device_handle { libusb_device *dev; };

static struct libusb_device device = { .port = 1, .addr = 120 };
static struct libusb_device plugged[16];
static struct libusb_device_handle handle = { &device };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int wake[2] = { -1, -1 };
static struct libusb_pollfd pollfd;
static GQueue done = G_QUEUE_INIT;
static struct libusb_transfer *silent; /* the bulk IN endpoint's */

/* the file bulk */
static struct {
    bool on;
    int64_t memory, moves;
    char then[16];
    unsigned int burst;
} bulk;
static uint64_t moved;

/* the file iso */
static struct {
    bool on;
    int takes;
    bool held;
    bool fast;
    bool stuck;
} iso;
static GQueue held = G_QUEUE_INIT;
static int inflight; /* the device's transfers whose callback is to run */
static bool in_callback;

static const uint8_t device_desc[18] = {
    18, LIBUSB_DT_DEVICE, 0x00, 0x02, 0xff, 0, 0, 64,
    0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, /* bNumConfigurations */ 2,
};
static struct libusb_endpoint_descriptor eps[] = {
    { .bLength = 7, .bDescriptorType = LIBUSB_DT_ENDPOINT,
      .bEndpointAddress = 0x81, .bmAttributes = 2, .wMaxPacketSize = 64 },
    { .bLength = 7, .bDescriptorType = LIBUSB_DT_ENDPOINT,
      .bEndpointAddress = 0x02, .bmAttributes = 2, .wMaxPacketSize = 64 },
};
static struct libusb_interface_descriptor alts[] = {
    { .bInterfaceClass = 0xff, .bNumEndpoints = 2, .endpoint = eps },
    { .bInterfaceClass = 0xff, .bNumEndpoints = 2, .endpoint = eps,
      .bAlternateSetting = 1 },
};
static struct libusb_interface intf = { alts, ARRAY_SIZE(alts) };
static struct libusb_config_descriptor conf = {
    .bNumInterfaces = 1, .bConfigurationValue = 1, .interface = &intf,
};

static void complete(struct libusb_transfer *xfer,
                     enum libusb_transfer_status status);

static char *path(const char *name)
{
    return g_build_filename(getenv("FAKE_LIBUSB_DIR"), name, NULL);
}

static void G_GNUC_PRINTF(1, 2) say(const char *fmt, ...)
{
    g_autofree char *file = path("log");
    FILE *f = fopen(file, "a");
    va_list ap;

    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

static void enter(void)
{
    if (pthread_mutex_trylock(&lock) != 0) {
        say("BLOCKED\n");
        pthread_mutex_lock(&lock);
    }
}

static void leave(void)
{
    pthread_mutex_unlock(&lock);
}

/* A call that waits for the device */
static void waits(const char *name, int arg)
{
    g_autofree char *file = path("hold");
    g_autofree char *held = NULL;
    char what[32];
    int ms;

    enter();
    say("%s %x\n", name, arg);
    if (g_file_get_contents(file, &held, NULL, NULL) &&
        sscanf(held, "%31s %d", what, &ms) == 2 && !strcmp(what, name)) {
        while (ms-- > 0 && g_file_test(file, G_FILE_TEST_EXISTS)) {
            g_usleep(1000);
        }
        unlink(file);
    }
    say("%s done\n", name);
    leave();
}

int libusb_init(libusb_context **ctx)
{
    g_autofree char *file = path("bulk");
    g_autofree char *iso_file = path("iso");
    g_autofree char *text = NULL;
    g_autofree char *iso_text = NULL;
    char then[16];

    *ctx = NULL;
    if (pipe(wake) != 0) {
        return LIBUSB_ERROR_OTHER;
    }
    if (g_file_get_contents(file, &text, NULL, NULL)) {
        g_assert(sscanf(text, "%" SCNd64 " %" SCNd64 " %15s %u", &bulk.memory,
                        &bulk.moves, bulk.then, &bulk.burst) == 4);
        bulk.on = true;
    }
    if (g_file_get_contents(iso_file, &iso_text, NULL, NULL)) {
        g_assert(sscanf(iso_text, "%d %15s", &iso.takes, then) == 2);
        iso.on = true;
        iso.stuck = !strcmp(then, "stuck");
        iso.held = iso.stuck || !strcmp(then, "held");
        iso.fast = !strcmp(then, "fast");
        for (int i = 0; i < ARRAY_SIZE(eps); i++) {
            eps[i].bmAttributes = LIBUSB_TRANSFER_TYPE_ISOCHRONOUS;
        }
    }
    pollfd = (struct libusb_pollfd) { .fd = wake[0], .events = POLLIN };
    return 0;
}

int libusb_set_option(libusb_context *ctx, enum libusb_option option, ...)
{
    return 0;
}

const struct libusb_pollfd **libusb_get_pollfds(libusb_context *ctx)
{
    const struct libusb_pollfd **fds;

    if (iso.on) {
        return NULL;
    }
    fds = calloc(2, sizeof(*fds));
    fds[0] = &pollfd;
    return fds;
}

void libusb_set_pollfd_notifiers(libusb_context *ctx,
                                 libusb_pollfd_added_cb added,
                                 libusb_pollfd_removed_cb removed, void *data)
{
}

/* One device is one struct for as long as it is plugged in, as in libusb */
static libusb_device *plug(int port, int addr, int product, const char *serial)
{
    libusb_device *unused = NULL;

    for (int i = 0; i < ARRAY_SIZE(plugged); i++) {
        libusb_device *dev = &plugged[i];

        if (dev->addr == addr && dev->port == port) {
            return dev;
        }
        if (!unused && !dev->addr) {
            unused = dev;
        }
    }
    g_assert(unused);
    unused->port = port;
    unused->addr = addr;
    unused->product = product;
    g_strlcpy(unused->serial, serial, sizeof(unused->serial));
    return unused;
}

ssize_t libusb_get_device_list(libusb_context *ctx, libusb_device ***list)
{
    g_autofree char *file = path("devices");
    g_autofree char *text = NULL;
    g_autoptr(GString) opened = g_string_new("look");
    g_auto(GStrv) lines = NULL;
    g_autofree char *let_go = path("let-go");
    int n = 0;

    if (silent && !strcmp(bulk.then, "stuck") &&
        g_file_test(let_go, G_FILE_TEST_EXISTS)) {
        complete(silent, LIBUSB_TRANSFER_CANCELLED);
        silent = NULL;
    }
    *list = calloc(ARRAY_SIZE(plugged) + 1, sizeof(**list));
    if (!g_file_get_contents(file, &text, NULL, NULL)) {
        (*list)[0] = &device;
        return 1;
    }
    lines = g_strsplit(text, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        int port, addr, product;
        char serial[32];

        if (sscanf(lines[i], "%d %d %x %31s", &port, &addr, &product,
                   serial) == 4) {
            (*list)[n++] = plug(port, addr, product, serial);
        }
    }
    for (int i = 0; i < ARRAY_SIZE(plugged); i++) {
        if (plugged[i].open) {
            g_string_append_printf(opened, " %d:%d", plugged[i].port,
                                   plugged[i].addr);
        }
    }
    say("%s\n", opened->str);
    return n;
}

void libusb_free_device_list(libusb_device **list, int unref)
{
    free(list);
}

libusb_device *libusb_ref_device(libusb_device *dev)
{
    return dev;
}

void libusb_unref_device(libusb_device *dev)
{
}

/* No host has such a bus and address: the real libusb would find nothing */
uint8_t libusb_get_bus_number(libusb_device *dev)
{
    return 250;
}

uint8_t libusb_get_device_address(libusb_device *dev)
{
    return dev->addr;
}

int libusb_get_port_numbers(libusb_device *dev, uint8_t *ports, int len)
{
    ports[0] = dev->port;
    return 1;
}

int libusb_get_device_speed(libusb_device *dev)
{
    return iso.fast ? LIBUSB_SPEED_HIGH : LIBUSB_SPEED_FULL;
}

int libusb_get_device_descriptor(libusb_device *dev,
                                 struct libusb_device_descriptor *desc)
{
    memset(desc, 0, sizeof(*desc));
    desc->bDeviceClass = 0xff;
    desc->bNumConfigurations = 2;
    if (dev != &device) {
        desc->idVendor = 0x1234;
        desc->idProduct = dev->product;
        desc->iSerialNumber = strcmp(dev->serial, "-") ? 3 : 0;
    }
    return 0;
}

int libusb_get_string_descriptor_ascii(libusb_device_handle *dh, uint8_t index,
                                       unsigned char *data, int length)
{
    if (index != 3 || !strcmp(dh->dev->serial, "?")) {
        return LIBUSB_ERROR_PIPE;
    }
    g_strlcpy((char *)data, dh->dev->serial, length);
    return strlen((char *)data);
}

int libusb_get_active_config_descriptor(libusb_device *dev,
                                        struct libusb_config_descriptor **c)
{
    *c = &conf;
    return 0;
}

int libusb_get_config_descriptor(libusb_device *dev, uint8_t index,
                                 struct libusb_config_descriptor **c)
{
    *c = &conf;
    return index == 0 ? 0 : LIBUSB_ERROR_NOT_FOUND;
}

void libusb_free_config_descriptor(struct libusb_config_descriptor *c)
{
}

int libusb_get_ss_endpoint_companion_descriptor(libusb_context *ctx,
    const struct libusb_endpoint_descriptor *ep,
    struct libusb_ss_endpoint_companion_descriptor **comp)
{
    static struct libusb_ss_endpoint_companion_descriptor companion;

    if (!bulk.burst) {
        return LIBUSB_ERROR_NOT_FOUND;
    }
    companion.bMaxBurst = bulk.burst;
    *comp = &companion;
    return 0;
}

void libusb_free_ss_endpoint_companion_descriptor(
    struct libusb_ss_endpoint_companion_descriptor *comp)
{
}

int libusb_open(libusb_device *dev, libusb_device_handle **dh)
{
    if (dev == &device) {
        *dh = &handle;
        return 0;
    }
    g_assert(!dev->open); /* QEMU has no use for a second */
    *dh = dev->open = g_new0(libusb_device_handle, 1);
    dev->open->dev = dev;
    return 0;
}

void libusb_close(libusb_device_handle *dh)
{
    enter();
    g_assert(!in_callback);
    if (dh == &handle) {
        g_assert_cmpint(inflight, ==, 0);
        say("close\n");
    } else {
        dh->dev->open = NULL;
        g_free(dh);
    }
    leave();
}

int libusb_kernel_driver_active(libusb_device_handle *dh, int i)
{
    enter();
    leave();
    return 0;
}

int libusb_attach_kernel_driver(libusb_device_handle *dh, int i)
{
    enter();
    leave();
    return 0;
}

int libusb_claim_interface(libusb_device_handle *dh, int i)
{
    enter();
    say("claim %d\n", i);
    leave();
    return 0;
}

int libusb_release_interface(libusb_device_handle *dh, int i)
{
    enter();
    say("release %d\n", i);
    leave();
    return 0;
}

int libusb_reset_device(libusb_device_handle *dh)
{
    g_autofree char *file = path("fail");

    waits("reset", 0);
    if (silent && !strcmp(bulk.then, "reset")) {
        silent->actual_length = silent->length;
        complete(silent, LIBUSB_TRANSFER_COMPLETED);
        silent = NULL;
    }
    return g_file_test(file, G_FILE_TEST_EXISTS) ? LIBUSB_ERROR_NOT_FOUND : 0;
}

int libusb_set_configuration(libusb_device_handle *dh, int configuration)
{
    waits("set_configuration", configuration);
    return 0;
}

int libusb_set_interface_alt_setting(libusb_device_handle *dh, int i, int alt)
{
    waits("set_interface", alt);
    return 0;
}

int libusb_clear_halt(libusb_device_handle *dh, unsigned char endpoint)
{
    waits("clear_halt", endpoint);
    return 0;
}

struct libusb_transfer *libusb_alloc_transfer(int iso_packets)
{
    return calloc(1, sizeof(struct libusb_transfer) + iso_packets *
                     sizeof(struct libusb_iso_packet_descriptor));
}

void libusb_free_transfer(struct libusb_transfer *xfer)
{
    free(xfer);
}

static void complete(struct libusb_transfer *xfer,
                     enum libusb_transfer_status status)
{
    xfer->status = status;
    g_queue_push_tail(&done, xfer);
    g_assert(write(wake[1], "", 1) == 1);
}

/* The byte at offset n of what a bulk endpoint moves */
static uint8_t fake_byte(uint64_t n)
{
    return n ^ n >> 8 ^ n >> 16;
}

/* A transfer of a bulk endpoint, where they answer */
static int submit_bulk(struct libusb_transfer *xfer)
{
    int64_t size = MIN(xfer->length, bulk.moves - (int64_t)moved);

    if (xfer->length > bulk.memory) {
        say("bulk %02x %d refused\n", xfer->endpoint, xfer->length);
        return LIBUSB_ERROR_NO_MEM;
    }
    say("bulk %02x %d\n", xfer->endpoint, xfer->length);
    g_assert(xfer->type == LIBUSB_TRANSFER_TYPE_BULK && xfer->flags == 0);
    if (size < xfer->length && (!strcmp(bulk.then, "silent") ||
                                !strcmp(bulk.then, "stuck") ||
                                !strcmp(bulk.then, "reset"))) {
        silent = xfer;
        return 0;
    }
    for (int64_t i = 0; i < size; i++, moved++) {
        if (xfer->endpoint & LIBUSB_ENDPOINT_IN) {
            xfer->buffer[i] = fake_byte(moved);
        } else if (xfer->buffer[i] != fake_byte(moved)) {
            say("wrong byte at %" PRIu64 "\n", moved);
            break;
        }
    }
    xfer->actual_length = size;
    if (size == xfer->length || !strcmp(bulk.then, "short")) {
        complete(xfer, LIBUSB_TRANSFER_COMPLETED);
    } else {
        complete(xfer, LIBUSB_TRANSFER_STALL);
    }
    return 0;
}

/* A transfer of an isochronous endpoint, each of its packets full */
static int submit_iso(struct libusb_transfer *xfer)
{
    int size = 0;

    if (!iso.takes) {
        return LIBUSB_ERROR_NO_DEVICE;
    }
    iso.takes--;
    for (int i = 0; i < xfer->num_iso_packets; i++) {
        struct libusb_iso_packet_descriptor *packet = &xfer->iso_packet_desc[i];

        packet->status = LIBUSB_TRANSFER_COMPLETED;
        packet->actual_length = packet->length;
        size += packet->length;
    }
    if (iso.fast && !(xfer->endpoint & LIBUSB_ENDPOINT_IN)) {
        say("iso %02x %d %d\n", xfer->endpoint, xfer->num_iso_packets, size);
        for (int i = 0; i < size; i++, moved++) {
            if (xfer->buffer[i] != fake_byte(moved)) {
                say("wrong byte at %" PRIu64 "\n", moved);
                moved += size - i;
                break;
            }
        }
    }
    if (iso.held) {
        g_queue_push_tail(&held, xfer);
    } else {
        complete(xfer, LIBUSB_TRANSFER_COMPLETED);
    }
    return 0;
}

int libusb_submit_transfer(struct libusb_transfer *xfer)
{
    int rc = 0;

    enter();
    if (xfer->type == LIBUSB_TRANSFER_TYPE_CONTROL) {
        say("submit %02x %02x\n", xfer->buffer[0], xfer->buffer[1]);
        xfer->actual_length = MIN(sizeof(device_desc),
                                  (size_t)xfer->length - 8);
        memcpy(xfer->buffer + 8, device_desc, xfer->actual_length);
        complete(xfer, LIBUSB_TRANSFER_COMPLETED);
    } else if (iso.on) {
        rc = submit_iso(xfer);
    } else if (bulk.on) {
        rc = submit_bulk(xfer);
    } else {
        say("submit ep %02x\n", xfer->endpoint);
        silent = xfer;
    }
    inflight += rc == 0;
    leave();
    return rc;
}

int libusb_cancel_transfer(struct libusb_transfer *xfer)
{
    enter();
    say("cancel\n");
    if (xfer == silent && strcmp(bulk.then, "stuck")) {
        silent = NULL;
        xfer->actual_length = 0;
        complete(xfer, LIBUSB_TRANSFER_CANCELLED);
    } else if (!iso.stuck && g_queue_remove(&held, xfer)) {
        complete(xfer, LIBUSB_TRANSFER_CANCELLED);
    }
    leave();
    return 0;
}

int libusb_handle_events_timeout(libusb_context *ctx, struct timeval *tv)
{
    struct libusb_transfer *xfer;
    char byte;

    enter();
    if (iso.on) {
        g_autofree char *file = path("let-go");

        say("poll\n");
        while (g_file_test(file, G_FILE_TEST_EXISTS) &&
               (xfer = g_queue_pop_head(&held)) != NULL) {
            complete(xfer, LIBUSB_TRANSFER_COMPLETED);
        }
    }
    leave();
    while ((xfer = g_queue_pop_head(&done)) != NULL) {
        g_assert(read(wake[0], &byte, 1) == 1);
        inflight--;
        in_callback = true;
        xfer->callback(xfer);
        in_callback = false;
    }
    return 0;
}
