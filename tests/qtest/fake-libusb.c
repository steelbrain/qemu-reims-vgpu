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
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <poll.h>
#include <libusb.h>

struct libusb_device { int refs; };
struct libusb_device_handle { int open; };

static struct libusb_device device;
static struct libusb_device_handle handle;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int wake[2] = { -1, -1 };
static struct libusb_pollfd pollfd;
static GQueue done = G_QUEUE_INIT;
static struct libusb_transfer *silent; /* the bulk IN endpoint's */

static const uint8_t device_desc[18] = {
    18, LIBUSB_DT_DEVICE, 0x00, 0x02, 0xff, 0, 0, 64,
    0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, /* bNumConfigurations */ 2,
};
static struct libusb_endpoint_descriptor eps[] = {
    { .bLength = 7, .bDescriptorType = LIBUSB_DT_ENDPOINT,
      .bEndpointAddress = 0x81, .bmAttributes = 2, .wMaxPacketSize = 64 },
};
static struct libusb_interface_descriptor alts[] = {
    { .bInterfaceClass = 0xff, .bNumEndpoints = 1, .endpoint = eps },
    { .bInterfaceClass = 0xff, .bNumEndpoints = 1, .endpoint = eps,
      .bAlternateSetting = 1 },
};
static struct libusb_interface intf = { alts, ARRAY_SIZE(alts) };
static struct libusb_config_descriptor conf = {
    .bNumInterfaces = 1, .bConfigurationValue = 1, .interface = &intf,
};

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
    *ctx = NULL;
    if (pipe(wake) != 0) {
        return LIBUSB_ERROR_OTHER;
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
    const struct libusb_pollfd **fds = calloc(2, sizeof(*fds));

    fds[0] = &pollfd;
    return fds;
}

void libusb_set_pollfd_notifiers(libusb_context *ctx,
                                 libusb_pollfd_added_cb added,
                                 libusb_pollfd_removed_cb removed, void *data)
{
}

ssize_t libusb_get_device_list(libusb_context *ctx, libusb_device ***list)
{
    *list = calloc(2, sizeof(**list));
    (*list)[0] = &device;
    return 1;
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
    return 120;
}

int libusb_get_port_numbers(libusb_device *dev, uint8_t *ports, int len)
{
    ports[0] = 1;
    return 1;
}

int libusb_get_device_speed(libusb_device *dev)
{
    return LIBUSB_SPEED_FULL;
}

int libusb_get_device_descriptor(libusb_device *dev,
                                 struct libusb_device_descriptor *desc)
{
    memset(desc, 0, sizeof(*desc));
    desc->bDeviceClass = 0xff;
    desc->bNumConfigurations = 2;
    return 0;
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
    return LIBUSB_ERROR_NOT_FOUND;
}

int libusb_open(libusb_device *dev, libusb_device_handle **dh)
{
    *dh = &handle;
    return 0;
}

void libusb_close(libusb_device_handle *dh)
{
    enter();
    say("close\n");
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
    return calloc(1, sizeof(struct libusb_transfer));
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

int libusb_submit_transfer(struct libusb_transfer *xfer)
{
    enter();
    if (xfer->type == LIBUSB_TRANSFER_TYPE_CONTROL) {
        say("submit %02x %02x\n", xfer->buffer[0], xfer->buffer[1]);
        xfer->actual_length = MIN(sizeof(device_desc),
                                  (size_t)xfer->length - 8);
        memcpy(xfer->buffer + 8, device_desc, xfer->actual_length);
        complete(xfer, LIBUSB_TRANSFER_COMPLETED);
    } else {
        say("submit ep %02x\n", xfer->endpoint);
        silent = xfer;
    }
    leave();
    return 0;
}

int libusb_cancel_transfer(struct libusb_transfer *xfer)
{
    enter();
    say("cancel\n");
    if (xfer == silent) {
        silent = NULL;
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
    leave();
    while ((xfer = g_queue_pop_head(&done)) != NULL) {
        g_assert(read(wake[0], &byte, 1) == 1);
        xfer->callback(xfer);
    }
    return 0;
}
