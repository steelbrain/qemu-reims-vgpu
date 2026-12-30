/*
 * QTest testcase for USB xHCI controller
 *
 * Copyright (c) 2014 HUAWEI TECHNOLOGIES CO., LTD.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "libqtest-single.h"
#include "libqos/usb.h"
#include "libqos/malloc-pc.h"
#include "qobject/qdict.h"
#include <math.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#ifdef CONFIG_LINUX
#include <sched.h>
#include <sys/mount.h>
#endif
#endif

/* capability registers */
#define XHCI_CAPLENGTH          0x00
#define XHCI_HCSPARAMS1         0x04
#define XHCI_HCCPARAMS1         0x10
#define XHCI_DBOFF              0x14
#define XHCI_RTSOFF             0x18
/* operational registers */
#define XHCI_USBCMD             0x00
#define XHCI_USBSTS             0x04
#define XHCI_CRCR               0x18
#define XHCI_DCBAAP             0x30
#define XHCI_CONFIG             0x38
#define XHCI_PORTSC(n)          (0x400 + 0x10 * (n))
/* relative to the runtime registers */
#define XHCI_MFINDEX            0x00
/* interrupter 0, relative to the runtime registers */
#define XHCI_IMAN               0x20
#define XHCI_IMOD               0x24
#define XHCI_ERSTSZ             0x28
#define XHCI_ERSTBA             0x30
#define XHCI_ERDP               0x38

#define USBCMD_RS               (1 << 0)
#define USBCMD_HCRST            (1 << 1)
#define USBCMD_EWE              (1 << 10)
#define USBSTS_HCH              (1 << 0)
#define USBSTS_HCE              (1 << 12)
#define PORTSC_CCS              (1 << 0)
#define PORTSC_PR               (1 << 4)
#define PORTSC_PP               (1 << 9)
#define CRCR_RCS                (1 << 0)
#define ERDP_EHB                (1 << 3)
#define IMAN_IP                 (1 << 0)
#define HCCP1_LTC               (1 << 6)

#define TRB_C                   (1 << 0)
#define TRB_TR_ISP              (1 << 2)
#define TRB_TR_CH               (1 << 4)
#define TRB_TR_IOC              (1 << 5)
#define TRB_TR_IDT              (1 << 6)
#define TRB_TR_BEI              (1 << 9)
#define TRB_TR_SIA              (1U << 31)
#define TRB_TR_DIR_IN           (1 << 16)
#define TRB_TR_TRT_OUT          (2 << 16)
#define TRB_TR_TRT_IN           (3 << 16)
#define TRB_TR_FRAMEID(f)       ((f) << 20)
#define TRB_TYPE(t)             ((t) << 10)
#define TRB_GET_TYPE(control)   (((control) >> 10) & 0x3f)
#define TRB_GET_CCODE(status)   ((status) >> 24)
#define TRB_GET_SLOT(control)   ((control) >> 24)
#define TRB_GET_VF(control)     (((control) >> 16) & 0xff)
#define TRB_GET_PARAM(status)   ((status) & 0xffffff)
#define TRB_CR_SLOT(s)          ((uint32_t)(s) << 24)
#define TRB_CR_EPID(e)          ((e) << 16)
#define TRB_CR_DEV_SPEED(s)     ((s) << 16)

#define TR_NORMAL              1
#define TR_SETUP                2
#define TR_DATA                 3
#define TR_STATUS               4
#define TR_ISOCH                5
#define TR_LINK                 6
#define CR_ENABLE_SLOT          9
#define CR_ADDRESS_DEVICE       11
#define CR_CONFIGURE_ENDPOINT   12
#define CR_STOP_ENDPOINT        15
#define CR_SET_TR_DEQUEUE       16
#define CR_RESET_DEVICE         17
#define CR_SET_LATENCY_TOLERANCE 20
#define CR_GET_PORT_BANDWIDTH   21
#define CR_FORCE_HEADER         22
#define CR_NOOP                 23
#define ER_TRANSFER             32
#define ER_COMMAND_COMPLETE     33
#define ER_MFINDEX_WRAP         39
#define ER_NEC_REPLY            48
#define CR_NEC_FIRMWARE_REVISION 49
#define CR_NEC_CHALLENGE_RESPONSE 50
#define CC_SUCCESS              1
#define CC_USB_TRANSACTION_ERROR 4
#define CC_TRB_ERROR            5
#define CC_STALL_ERROR          6
#define CC_SLOT_NOT_ENABLED     11
#define CC_SHORT_PACKET         13
#define CC_RING_UNDERRUN        14
#define CC_RING_OVERRUN         15
#define CC_STOPPED              26

#define SPEED_ID_HIGH           3

#define EP_TYPE_ISOCH_OUT       1
#define EP_TYPE_BULK_OUT        2
#define EP_TYPE_CONTROL         4
#define EP_TYPE_ISOCH_IN        5
#define EP_TYPE_BULK_IN         6
#define EP_TYPE_INTR_IN         7

#define EP_STATE_MASK           0x7
#define EP_STATE_RUNNING        1
#define EP_STATE_STOPPED        3

#define XHCI_RING_TRBS          256
#define XHCI_MICROFRAME_NS      125000
#define MS                      (8 * XHCI_MICROFRAME_NS)
/* in the PCI hole of the pc machine, nothing is mapped there */
#define XHCI_UNASSIGNED_ADDR    0xf0000000

typedef struct XHCITest {
    QTestState *qts;
    QGuestAllocator alloc;
    QPCIBus *bus;
    struct qhc hc;
    uint32_t oper, runtime, doorbell;
    uint64_t dcbaa, cmd_ring, event_ring, input_ctx, dev_ctx;
    unsigned int cmd_idx, event_idx;
    unsigned int port, slot;
} XHCITest;

static void wait_device_deleted_event(QTestState *qtest, const char *id)
{
    QDict *resp, *data;
    const char *device;

    /*
     * Other devices might get removed along with the removed device. Skip
     * these. The device of interest will be the last one.
     */
    for (;;) {
        resp = qtest_qmp_eventwait_ref(qtest, "DEVICE_DELETED");
        data = qdict_get_qdict(resp, "data");
        device = data ? qdict_get_try_str(data, "device") : NULL;
        if (device && !strcmp(device, id)) {
            qobject_unref(resp);
            break;
        }
        qobject_unref(resp);
    }
}

/*
 * Regression test for the xHCI-PCI "host" strong-link reference cycle.
 *
 * The xHCI PCI wrapper embeds an xhci-core child whose strong "host" link
 * points back at the PCI device, forming a refcount cycle. If
 * usb_xhci_pci_exit() does not break that cycle, the device's refcount never
 * reaches 0 on unplug, device_finalize() never runs, and therefore the
 * DEVICE_DELETED event (emitted from device_finalize()) is never sent.
 *
 * This test hot-plugs an xHCI controller into an ACPI-hotpluggable bus,
 * requests its removal and waits for DEVICE_DELETED. Without the fix the event
 * is never delivered (device_finalize() is blocked), so the test would
 * hang/time out.
 */
static void test_xhci_unplug_finalize(void)
{
    QTestState *qtest;
    const char *arch = qtest_get_arch();

    if (strcmp(arch, "i386") != 0 && strcmp(arch, "x86_64") != 0) {
        g_test_skip("Test only runs on x86 (ACPI PCI hotplug)");
        return;
    }
    if (!qtest_has_device("nec-usb-xhci")) {
        g_test_skip("Device nec-usb-xhci not available");
        return;
    }

    qtest = qtest_initf("-machine pc");

    qtest_qmp_device_add(qtest, "nec-usb-xhci", "xhci-finalize", "{}");

    /*
     * Request device removal. As the guest is not running, the unplug request
     * won't be processed until the next system reset, which performs the
     * removal and triggers device_finalize() (and thus DEVICE_DELETED).
     */
    qtest_qmp_device_del_send(qtest, "xhci-finalize");
    qtest_system_reset_nowait(qtest);
    wait_device_deleted_event(qtest, "xhci-finalize");

    qtest_quit(qtest);
}

static void test_xhci_hotplug(void)
{
    usb_test_hotplug(global_qtest, "xhci", "1", NULL);
}

static void test_usb_uas_hotplug(void)
{
    QTestState *qts = global_qtest;

    qtest_qmp_device_add(qts, "usb-uas", "uas", "{}");
    qtest_qmp_device_add(qts, "scsi-hd", "scsihd", "{'drive': 'drive0'}");

    /* TODO:
        UAS HBA driver in libqos, to check that
        added disk is visible after BUS rescan
    */

    qtest_qmp_device_del(qts, "scsihd");
    qtest_qmp_device_del(qts, "uas");
}

static void test_usb_ccid_hotplug(void)
{
    QTestState *qts = global_qtest;

    qtest_qmp_device_add(qts, "usb-ccid", "ccid", "{}");
    qtest_qmp_device_del(qts, "ccid");
    /* check the device can be added again */
    qtest_qmp_device_add(qts, "usb-ccid", "ccid", "{}");
    qtest_qmp_device_del(qts, "ccid");
}

static uint32_t xhci_readl(XHCITest *x, uint32_t off)
{
    return qpci_io_readl(x->hc.dev, x->hc.bar, off);
}

static void xhci_writel(XHCITest *x, uint32_t off, uint32_t val)
{
    qpci_io_writel(x->hc.dev, x->hc.bar, off, val);
}

static void xhci_writeq(XHCITest *x, uint32_t off, uint64_t val)
{
    xhci_writel(x, off, val);
    xhci_writel(x, off + 4, val >> 32);
}

static uint64_t xhci_alloc_page(XHCITest *x)
{
    uint64_t addr = guest_alloc(&x->alloc, 0x1000);

    qtest_memset(x->qts, addr, 0, 0x1000);
    return addr;
}

static void xhci_write_trb(XHCITest *x, uint64_t addr, uint64_t parameter,
                           uint32_t status, uint32_t control)
{
    qtest_writeq(x->qts, addr, parameter);
    qtest_writel(x->qts, addr + 8, status);
    qtest_writel(x->qts, addr + 12, control);
}

/* Fetch the next event if there is one. Does not advance the clock. */
static bool xhci_next_event(XHCITest *x, uint32_t *status, uint32_t *control)
{
    uint64_t addr = x->event_ring + 16 * x->event_idx;
    uint32_t c = qtest_readl(x->qts, addr + 12);

    if (!(c & TRB_C)) {
        return false;
    }
    if (status) {
        *status = qtest_readl(x->qts, addr + 8);
    }
    if (control) {
        *control = c;
    }
    x->event_idx++;
    g_assert_cmpuint(x->event_idx, <, XHCI_RING_TRBS);
    xhci_writeq(x, x->runtime + XHCI_ERDP, (addr + 16) | ERDP_EHB);
    return true;
}

/* Submit a command and return its completion code. */
static unsigned int xhci_submit_command(XHCITest *x, uint64_t parameter,
                                        uint32_t control, unsigned int *slot)
{
    uint32_t status;

    g_assert_cmpuint(x->cmd_idx, <, XHCI_RING_TRBS);
    xhci_write_trb(x, x->cmd_ring + 16 * x->cmd_idx++, parameter, 0,
                   control | TRB_C);
    xhci_writel(x, x->doorbell, 0);

    g_assert_true(xhci_next_event(x, &status, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_COMMAND_COMPLETE);
    if (slot) {
        *slot = TRB_GET_SLOT(control);
    }
    return TRB_GET_CCODE(status);
}

/* Submit a command that has to succeed and return the slot ID. */
static unsigned int xhci_command(XHCITest *x, uint64_t parameter,
                                 uint32_t control)
{
    unsigned int slot;

    g_assert_cmpuint(xhci_submit_command(x, parameter, control, &slot), ==,
                     CC_SUCCESS);
    return slot;
}

/* Fill in the input context for Address Device, with a new ring for ep0. */
static void xhci_fill_address_ctx(XHCITest *x)
{
    uint64_t ep0_ring;

    qtest_memset(x->qts, x->input_ctx, 0, 0x1000);
    /* input control context: add slot and ep0 */
    qtest_writel(x->qts, x->input_ctx + 0x04, 0x3);
    /* slot context: one context entry, root hub port */
    qtest_writel(x->qts, x->input_ctx + 0x20, 1 << 27);
    qtest_writel(x->qts, x->input_ctx + 0x24, (x->port + 1) << 16);
    /* ep0 context */
    ep0_ring = xhci_alloc_page(x);
    qtest_writel(x->qts, x->input_ctx + 0x44,
                 (64 << 16) | (EP_TYPE_CONTROL << 3));
    qtest_writeq(x->qts, x->input_ctx + 0x48, ep0_ring | 1);
}

/*
 * Start xHC hc with one USB device, run the controller, enable a slot for
 * the device and fill in the input context for Address Device.
 */
static void xhci_test_init_hc(XHCITest *x, const char *machine,
                              const char *hc, const char *usb_device)
{
    uint64_t erst;
    unsigned int maxports;

    memset(x, 0, sizeof(*x));
    /* pit=off: a long clock step would run the i8254 timer all the way */
    x->qts = qtest_initf("-machine %s,pit=off -nodefaults "
                         "-device %s,id=xhci,addr=04.0 %s",
                         machine, hc, usb_device);
    pc_alloc_init(&x->alloc, x->qts, ALLOC_NO_FLAGS);
    x->bus = qpci_new_pc(x->qts, NULL);
    qusb_pci_init_one(x->bus, &x->hc, QPCI_DEVFN(4, 0), 0);

    x->oper = qpci_io_readb(x->hc.dev, x->hc.bar, XHCI_CAPLENGTH);
    x->runtime = xhci_readl(x, XHCI_RTSOFF) & ~0x1f;
    x->doorbell = xhci_readl(x, XHCI_DBOFF) & ~0x3;
    maxports = xhci_readl(x, XHCI_HCSPARAMS1) >> 24;

    xhci_writel(x, x->oper + XHCI_USBCMD, USBCMD_HCRST);
    g_assert_false(xhci_readl(x, x->oper + XHCI_USBCMD) & USBCMD_HCRST);

    x->dcbaa = xhci_alloc_page(x);
    erst = xhci_alloc_page(x);
    x->cmd_ring = xhci_alloc_page(x);
    x->event_ring = xhci_alloc_page(x);
    x->input_ctx = xhci_alloc_page(x);

    xhci_writel(x, x->oper + XHCI_CONFIG, 1);
    xhci_writeq(x, x->oper + XHCI_DCBAAP, x->dcbaa);
    qtest_writeq(x->qts, erst, x->event_ring);
    qtest_writel(x->qts, erst + 8, XHCI_RING_TRBS);
    xhci_writel(x, x->runtime + XHCI_ERSTSZ, 1);
    xhci_writeq(x, x->runtime + XHCI_ERSTBA, erst);
    xhci_writeq(x, x->runtime + XHCI_ERDP, x->event_ring | ERDP_EHB);
    xhci_writeq(x, x->oper + XHCI_CRCR, x->cmd_ring | CRCR_RCS);
    xhci_writel(x, x->oper + XHCI_USBCMD, USBCMD_RS);
    g_assert_false(xhci_readl(x, x->oper + XHCI_USBSTS) & USBSTS_HCH);

    for (x->port = 0; x->port < maxports; x->port++) {
        if (xhci_readl(x, x->oper + XHCI_PORTSC(x->port)) & PORTSC_CCS) {
            break;
        }
    }
    g_assert_cmpuint(x->port, <, maxports);
    xhci_writel(x, x->oper + XHCI_PORTSC(x->port), PORTSC_PP | PORTSC_PR);
    while (xhci_next_event(x, NULL, NULL)) {
        /* drop the port status change events */
    }

    x->slot = xhci_command(x, 0, TRB_TYPE(CR_ENABLE_SLOT));
    x->dev_ctx = xhci_alloc_page(x);
    qtest_writeq(x->qts, x->dcbaa + 8 * x->slot, x->dev_ctx);

    xhci_fill_address_ctx(x);
}

static void xhci_test_init(XHCITest *x, const char *usb_device)
{
    xhci_test_init_hc(x, "pc", "qemu-xhci", usb_device);
}

/* xhci_test_init_hc(), then bring the device to the Addressed state. */
static void xhci_test_start_hc(XHCITest *x, const char *machine,
                               const char *hc, const char *usb_device)
{
    xhci_test_init_hc(x, machine, hc, usb_device);
    xhci_command(x, x->input_ctx,
                 TRB_TYPE(CR_ADDRESS_DEVICE) | (x->slot << 24));
}

static void xhci_test_start_on(XHCITest *x, const char *machine,
                               const char *usb_device)
{
    xhci_test_start_hc(x, machine, "qemu-xhci", usb_device);
}

static void xhci_test_start(XHCITest *x, const char *usb_device)
{
    xhci_test_start_on(x, "pc", usb_device);
}

/* Returns the address of the transfer ring. */
static uint64_t xhci_configure_ep(XHCITest *x, unsigned int epid,
                                  unsigned int type, unsigned int interval,
                                  unsigned int max_packet)
{
    uint64_t ring = xhci_alloc_page(x);
    uint64_t epctx = x->input_ctx + 0x20 * (epid + 1);

    qtest_memset(x->qts, x->input_ctx, 0, 0x1000);
    qtest_writel(x->qts, x->input_ctx + 0x04, (1 << epid) | 1);
    qtest_writel(x->qts, x->input_ctx + 0x20, epid << 27);
    qtest_writel(x->qts, x->input_ctx + 0x24, (x->port + 1) << 16);
    qtest_writel(x->qts, epctx + 0x00, interval << 16);
    qtest_writel(x->qts, epctx + 0x04, (max_packet << 16) | (type << 3));
    qtest_writeq(x->qts, epctx + 0x08, ring | 1);
    xhci_command(x, x->input_ctx,
                 TRB_TYPE(CR_CONFIGURE_ENDPOINT) | (x->slot << 24));
    return ring;
}

static void xhci_test_end(XHCITest *x)
{
    g_free(x->hc.dev);
    qpci_free_pc(x->bus);
    alloc_destroy(&x->alloc);
    qtest_quit(x->qts);
}

static bool xhci_test_supported(const char *usb_device)
{
    const char *arch = qtest_get_arch();

    if (strcmp(arch, "i386") != 0 && strcmp(arch, "x86_64") != 0) {
        g_test_skip("Test only runs on x86 (pc machine)");
        return false;
    }
    if (!qtest_has_device("qemu-xhci") || !qtest_has_device(usb_device)) {
        g_test_skip("Devices not available");
        return false;
    }
    return true;
}

/*
 * Address Device reads the output context pointer from the DCBAA. Point
 * DCBAAP at unassigned memory: the command has to fail instead of carrying
 * on with the zero the failed read leaves behind, which used to put the
 * contexts at guest address 0 and still report Success.
 */
static void test_xhci_address_device_dcbaa_read_error(void)
{
    uint8_t fill[64], low_mem[sizeof(fill)];
    unsigned int ccode;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_init(&x, "-device usb-kbd");
    memset(fill, 0xaa, sizeof(fill));
    qtest_memwrite(x.qts, 0, fill, sizeof(fill));
    xhci_writeq(&x, x.oper + XHCI_DCBAAP, XHCI_UNASSIGNED_ADDR);

    ccode = xhci_submit_command(&x, x.input_ctx,
                                TRB_TYPE(CR_ADDRESS_DEVICE) | (x.slot << 24),
                                NULL);
    g_assert_cmpuint(ccode, ==, CC_TRB_ERROR);
    g_assert_cmphex(xhci_readl(&x, x.oper + XHCI_USBSTS) & USBSTS_HCE, ==,
                    USBSTS_HCE);
    qtest_memread(x.qts, 0, low_mem, sizeof(low_mem));
    g_assert_cmpmem(low_mem, sizeof(low_mem), fill, sizeof(fill));

    /* The failed command left the slot usable. */
    xhci_writeq(&x, x.oper + XHCI_DCBAAP, x.dcbaa);
    xhci_command(&x, x.input_ctx,
                 TRB_TYPE(CR_ADDRESS_DEVICE) | (x.slot << 24));

    xhci_test_end(&x);
}

/*
 * An isoch TD with SIA set is run at the next interval boundary. That has to
 * hold once the microframe index no longer fits in 32 bits as well.
 */
static void test_xhci_isoch_mfindex_32bit(void)
{
    const unsigned int interval = 6;
    uint32_t control;
    uint64_t ring;
    XHCITest x;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }

    xhci_test_start(&x, "-audiodev none,id=snd0 "
                        "-device usb-audio,audiodev=snd0");
    ring = xhci_configure_ep(&x, 2, EP_TYPE_ISOCH_OUT, interval, 64);

    /* Go past 2^32 microframes and stop off an interval boundary. */
    qtest_clock_step(x.qts, (1ULL << 32) * XHCI_MICROFRAME_NS);
    qtest_clock_step(x.qts, 5 * XHCI_MICROFRAME_NS);

    xhci_write_trb(&x, ring, xhci_alloc_page(&x), 64,
                   TRB_TYPE(TR_ISOCH) | TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    /*
     * The streaming interface has not been enabled, so usb-audio stalls the
     * TD. What matters is when that happens.
     */
    qtest_clock_step(x.qts, XHCI_MICROFRAME_NS << interval);
    g_assert_true(xhci_next_event(&x, NULL, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);

    xhci_test_end(&x);
}

static void test_xhci_intr_mfindex_32bit(void)
{
    const unsigned int interval = 6;
    const uint8_t expected[] = { 0, 0, 4, 0, 0, 0, 0, 0 };
    uint8_t report[sizeof(expected)];
    uint32_t status, control;
    uint64_t ring, data;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, interval, 8);
    data = xhci_alloc_page(&x);

    qtest_clock_step(x.qts, ((1ULL << 32) + 5) * XHCI_MICROFRAME_NS);
    /* A ready report makes an early transfer observable. */
    qtest_qmp_assert_success(x.qts,
        "{'execute': 'input-send-event', 'arguments': {'events': ["
        "{'type': 'key', 'data': {'down': true, "
        "'key': {'type': 'qcode', 'data': 'a'}}}]}}");

    xhci_write_trb(&x, ring, data, sizeof(report),
                   TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    qtest_clock_step(x.qts,
                     ((1U << interval) - 5) * XHCI_MICROFRAME_NS - 1);
    g_assert_false(xhci_next_event(&x, NULL, NULL));
    qtest_clock_step(x.qts, 1);
    g_assert_true(xhci_next_event(&x, &status, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
    qtest_memread(x.qts, data, report, sizeof(report));
    g_assert_cmpmem(report, sizeof(report), expected, sizeof(expected));

    xhci_test_end(&x);
}

/*
 * The endpoint type in the endpoint context is whatever the guest says. Tell
 * the controller that the interrupt endpoint of usb-kbd is isoch. The idle
 * keyboard NAKs, and the TD has to stay pending when first the kick timer and
 * then a doorbell retry it.
 */
static void test_xhci_isoch_ep_type_mismatch(void)
{
    uint64_t ring;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    ring = xhci_configure_ep(&x, 3, EP_TYPE_ISOCH_IN, 0, 8);

    xhci_write_trb(&x, ring, xhci_alloc_page(&x), 8,
                   TRB_TYPE(TR_ISOCH) | TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    qtest_clock_step(x.qts, 2 * XHCI_MICROFRAME_NS);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);

    g_assert_false(xhci_next_event(&x, NULL, NULL));
    g_assert_cmphex(xhci_readl(&x, x.oper + XHCI_USBSTS) &
                    (USBSTS_HCH | USBSTS_HCE), ==, 0);

    xhci_test_end(&x);
}

/*
 * A TD's Frame ID holds the low 11 bits of its frame. One behind the current
 * frame is late and runs at once, one ahead waits for its frame, across the
 * 2048-frame wrap as well. A TD one frame late just after the wrap, or 100
 * frames late, used to wait 2048 frames.
 */
static void test_xhci_isoch_late_frame_id(void)
{
    static const struct {
        unsigned int now, frame, wait;  /* frames */
    } cases[] = {
        { 0, 2047, 0 },
        { 1000, 900, 0 },
        { 1000, 1100, 100 },
        { 2000, 50, 98 },
    };
    uint32_t status, control, mfindex;
    uint64_t ring;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        xhci_test_start(&x, "-audiodev none,id=snd0 "
                            "-device usb-audio,audiodev=snd0");
        ring = xhci_configure_ep(&x, 2, EP_TYPE_ISOCH_OUT, 0, 64);

        /* to microframe 1 of frame cases[i].now in the next window */
        mfindex = xhci_readl(&x, x.runtime + XHCI_MFINDEX) & 0x3fff;
        qtest_clock_step(x.qts, (0x4000 - mfindex + (cases[i].now << 3) + 1) *
                         XHCI_MICROFRAME_NS);
        g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                         (cases[i].now << 3) + 1);

        /* usb-audio stalls the TD: its streaming interface is not enabled */
        xhci_write_trb(&x, ring, xhci_alloc_page(&x), 64,
                       TRB_TYPE(TR_ISOCH) | TRB_TR_FRAMEID(cases[i].frame) |
                       TRB_TR_IOC | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
        if (cases[i].wait) {
            qtest_clock_step(x.qts, ((cases[i].wait << 3) - 2) *
                             XHCI_MICROFRAME_NS);
            g_assert_false(xhci_next_event(&x, NULL, NULL));
        }
        qtest_clock_step(x.qts, 2 * XHCI_MICROFRAME_NS);
        g_assert_true(xhci_next_event(&x, &status, &control));
        g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_STALL_ERROR);

        xhci_test_end(&x);
    }
}

static unsigned int xhci_isoch_done(XHCITest *x)
{
    uint32_t status, control;
    unsigned int done = 0;

    while (xhci_next_event(x, &status, &control)) {
        g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
        done += TRB_GET_CCODE(status) == CC_STALL_ERROR;
    }
    return done;
}

/*
 * Isoch TDs with SIA queued one after the other are for one interval each. A
 * main loop that comes late runs those whose intervals have gone, and the
 * next at its own: with timers a few milliseconds late, as on Windows, the
 * stream ran at a quarter of its rate, since each late timer had it start over
 * from the current microframe. After a second's stop the stream does start
 * over, and so it does once the ring has been empty.
 */
static void test_xhci_isoch_late_sia(void)
{
    /* a stop of a second is not caught up on: the TD that waited, and one */
    static const struct {
        unsigned int microframes, done;
    } late[] = {
        { 16, 16 }, { 30, 30 }, { 3, 3 }, { 80, 80 }, { 8000, 2 }, { 5, 5 },
    };
    unsigned int i, queued = 0;
    uint64_t ring, data;
    uint32_t mfindex;
    XHCITest x;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }

    xhci_test_start(&x, "-audiodev none,id=snd0 "
                        "-device usb-audio,audiodev=snd0");
    ring = xhci_configure_ep(&x, 2, EP_TYPE_ISOCH_OUT, 0, 64);
    data = xhci_alloc_page(&x);
    /* to within a microsecond after the start of a microframe */
    mfindex = xhci_readl(&x, x.runtime + XHCI_MFINDEX);
    while (xhci_readl(&x, x.runtime + XHCI_MFINDEX) == mfindex) {
        qtest_clock_step(x.qts, 1000);
    }

    /* usb-audio stalls the TDs: its streaming interface is not enabled */
    for (; queued < 150; queued++) {
        xhci_write_trb(&x, ring + 16 * queued, data, 64, TRB_TYPE(TR_ISOCH) |
                       TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    qtest_clock_step(x.qts, XHCI_MICROFRAME_NS);
    xhci_isoch_done(&x);

    for (i = 0; i < ARRAY_SIZE(late); i++) {
        qtest_qmp_assert_success(x.qts, "{ 'execute': 'stop' }");
        qtest_clock_step(x.qts, late[i].microframes * XHCI_MICROFRAME_NS);
        qtest_qmp_assert_success(x.qts, "{ 'execute': 'cont' }");
        qtest_clock_step(x.qts, 1000);
        g_assert_cmpuint(xhci_isoch_done(&x), ==, late[i].done);
        qtest_clock_step(x.qts, XHCI_MICROFRAME_NS - 3000);
        g_assert_cmpuint(xhci_isoch_done(&x), ==, 0);
        qtest_clock_step(x.qts, 2000);
        g_assert_cmpuint(xhci_isoch_done(&x), ==, 1);
    }

    /* the rest, and the ring is empty for a while */
    qtest_clock_step(x.qts, 100 * XHCI_MICROFRAME_NS);
    xhci_isoch_done(&x);
    for (i = 0; i < 3; i++, queued++) {
        xhci_write_trb(&x, ring + 16 * queued, data, 64, TRB_TYPE(TR_ISOCH) |
                       TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    g_assert_cmpuint(xhci_isoch_done(&x), <=, 1);
    qtest_clock_step(x.qts, 2 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_isoch_done(&x), >=, 2);

    xhci_test_end(&x);
}

/*
 * Isoch TDs wait while the event ring has no room for their events, and none
 * is lost: macOS waited for good for a transfer whose event was.
 */
static void test_xhci_isoch_event_ring_full(void)
{
    uint64_t ring, data;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }

    xhci_test_start(&x, "-audiodev none,id=snd0 "
                        "-device usb-audio,audiodev=snd0");
    ring = xhci_configure_ep(&x, 2, EP_TYPE_ISOCH_OUT, 0, 64);
    data = xhci_alloc_page(&x);
    g_assert_cmpuint(x.event_idx + 20, <, XHCI_RING_TRBS);

    /* a guest that has all but 20 of the ring's events yet to read */
    xhci_writeq(&x, x.runtime + XHCI_ERDP,
                (x.event_ring + 16 * (x.event_idx + 20)) | ERDP_EHB);
    /* usb-audio stalls the TDs: its streaming interface is not enabled */
    for (i = 0; i < 30; i++) {
        xhci_write_trb(&x, ring + 16 * i, data, 64, TRB_TYPE(TR_ISOCH) |
                       TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    qtest_clock_step(x.qts, 40 * XHCI_MICROFRAME_NS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    /* it has read them */
    xhci_writeq(&x, x.runtime + XHCI_ERDP,
                (x.event_ring + 16 * x.event_idx) | ERDP_EHB);
    qtest_clock_step(x.qts, 9 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_isoch_done(&x), ==, 30);

    xhci_test_end(&x);
}

static void xhci_one_underrun(XHCITest *x)
{
    uint32_t status, control;

    g_assert_true(xhci_next_event(x, &status, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_RING_UNDERRUN);
    g_assert_false(xhci_next_event(x, NULL, NULL));
}

/*
 * An isoch endpoint whose ring has no TD at its next interval is reported
 * (Ring Underrun for OUT) and leaves the schedule, which its doorbell puts it
 * back in (xHCI 4.10.3.1): one event for a doorbell, or for all of an interval,
 * and none without. macOS rings the doorbell of a ring that ran dry with its
 * next TDs there but the first one's cycle bit, and sets that on the event.
 * There was none where the empty ring had been reported before, and its sound
 * stopped for good.
 */
static void test_xhci_isoch_underrun(void)
{
    uint32_t status, control;
    uint64_t ring, data;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }

    xhci_test_start(&x, "-audiodev none,id=snd0 "
                        "-device usb-audio,audiodev=snd0");
    ring = xhci_configure_ep(&x, 2, EP_TYPE_ISOCH_OUT, 0, 64);
    data = xhci_alloc_page(&x);

    for (i = 0; i < 2; i++) {
        xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
        g_assert_false(xhci_next_event(&x, NULL, NULL));
        qtest_clock_step(x.qts, XHCI_MICROFRAME_NS);
        xhci_one_underrun(&x);
        qtest_clock_step(x.qts, 100 * XHCI_MICROFRAME_NS);
        g_assert_false(xhci_next_event(&x, NULL, NULL));
    }

    /* usb-audio stalls the TDs: its streaming interface is not enabled */
    for (i = 0; i < 2; i++) {
        xhci_write_trb(&x, ring + 16 * i, data, 64, TRB_TYPE(TR_ISOCH) |
                       TRB_TR_SIA | TRB_TR_IOC | (i ? TRB_C : 0));
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    qtest_clock_step(x.qts, XHCI_MICROFRAME_NS);
    xhci_one_underrun(&x);
    xhci_write_trb(&x, ring, data, 64, TRB_TYPE(TR_ISOCH) |
                   TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    for (i = 0; i < 2; i++) {
        while (!xhci_next_event(&x, &status, &control)) {
            qtest_clock_step(x.qts, XHCI_MICROFRAME_NS / 4);
        }
        g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_STALL_ERROR);
        g_assert_false(xhci_next_event(&x, NULL, NULL));
    }
    qtest_clock_step(x.qts, XHCI_MICROFRAME_NS);
    xhci_one_underrun(&x);
    qtest_clock_step(x.qts, 100 * XHCI_MICROFRAME_NS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));
    g_assert_cmphex(xhci_readl(&x, x.oper + XHCI_USBSTS) &
                    (USBSTS_HCH | USBSTS_HCE), ==, 0);

    xhci_test_end(&x);
}

/*
 * A halted controller runs no isoch TD and reports no empty ring, however long
 * their timers have been due: a guest that halted it may use the rings' memory
 * for something else. Both come once the controller runs again.
 */
static void test_xhci_isoch_halted(void)
{
    uint64_t ring, data;
    unsigned int done;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }

    xhci_test_start(&x, "-audiodev none,id=snd0 "
                        "-device usb-audio,audiodev=snd0");
    ring = xhci_configure_ep(&x, 2, EP_TYPE_ISOCH_OUT, 0, 64);
    data = xhci_alloc_page(&x);
    /* the TDs below are then for microframes long after those of a new start */
    qtest_clock_step(x.qts, 8000 * XHCI_MICROFRAME_NS);

    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    xhci_writel(&x, x.oper + XHCI_USBCMD, 0);
    qtest_clock_step(x.qts, 100 * XHCI_MICROFRAME_NS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS);
    qtest_clock_step(x.qts, 2 * XHCI_MICROFRAME_NS);
    xhci_one_underrun(&x);

    /* usb-audio stalls the TDs: its streaming interface is not enabled */
    for (i = 0; i < 20; i++) {
        xhci_write_trb(&x, ring + 16 * i, data, 64, TRB_TYPE(TR_ISOCH) |
                       TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
    qtest_clock_step(x.qts, 4 * XHCI_MICROFRAME_NS);
    done = xhci_isoch_done(&x);
    g_assert_cmpuint(done, <, 10);
    /* for long, and for less than the next TD's timer */
    for (i = 0; i < 2; i++) {
        xhci_writel(&x, x.oper + XHCI_USBCMD, 0);
        qtest_clock_step(x.qts, i ? 1000 : 100 * XHCI_MICROFRAME_NS);
        g_assert_cmpuint(xhci_isoch_done(&x), ==, 0);
        xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS);
        qtest_clock_step(x.qts, 3 * XHCI_MICROFRAME_NS);
        done += xhci_isoch_done(&x);
        g_assert_cmpuint(done, >=, 3 * (i + 2));
        g_assert_cmpuint(done, <, 20);
    }

    xhci_test_end(&x);
}

static unsigned int xhci_ep_state(XHCITest *x, unsigned int epid)
{
    return qtest_readl(x->qts, x->dev_ctx + 0x20 * epid) & EP_STATE_MASK;
}

/*
 * Only a doorbell restarts a stopped endpoint. A key pressed after Stop
 * Endpoint wakes the interrupt endpoint of usb-kbd, which has to stay
 * stopped, its TD not run, until the doorbell: macOS reads the endpoint
 * context once the command completes, and gives up on an endpoint it finds
 * running again.
 */
static void test_xhci_stopped_ep_wakeup(void)
{
    uint32_t status, control;
    uint64_t ring;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 8);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    xhci_command(&x, 0, TRB_TYPE(CR_STOP_ENDPOINT) | (3 << 16) |
                 (x.slot << 24));
    g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_STOPPED);

    xhci_write_trb(&x, ring, xhci_alloc_page(&x), 8,
                   TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    qtest_qmp_assert_success(x.qts, "{'execute': 'send-key', 'arguments': "
                             "{'keys': [{'type': 'qcode', 'data': 'a'}]}}");
    qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));
    g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_STOPPED);

    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
    g_assert_true(xhci_next_event(&x, &status, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);

    xhci_test_end(&x);
}

/*
 * A keyboard goes on after the guest has halted the controller and run it
 * again. A key pressed while it is halted wakes the endpoint, whose TD waits
 * for the run. The next TD is for an interval later, not for as long after the
 * start as the controller had run before.
 */
static void test_xhci_halted_keyboard(void)
{
    uint32_t status, control;
    bool in_halt = false;
    uint64_t ring, data;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    do {
        in_halt = !in_halt;
        xhci_test_start(&x, "-device usb-kbd");
        ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 8);
        data = xhci_alloc_page(&x);
        qtest_clock_step(x.qts, 8000 * XHCI_MICROFRAME_NS);
        /* a TD that waits for its interval first, and then for a key */
        while (xhci_readl(&x, x.runtime + XHCI_MFINDEX) % 8 != 3) {
            qtest_clock_step(x.qts, XHCI_MICROFRAME_NS / 4);
        }
        for (i = 0; i < 2; i++) {
            xhci_write_trb(&x, ring + 16 * i, data, 8,
                           TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
        }
        xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        xhci_writel(&x, x.oper + XHCI_USBCMD, 0);
        if (in_halt) {
            qtest_qmp_assert_success(x.qts, "{'execute': 'send-key', "
                "'arguments': {'keys': [{'type': 'qcode', 'data': 'a'}]}}");
            qtest_clock_step(x.qts, 100 * XHCI_MICROFRAME_NS);
            g_assert_false(xhci_next_event(&x, NULL, NULL));
        }
        xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS);
        if (!in_halt) {
            qtest_qmp_assert_success(x.qts, "{'execute': 'send-key', "
                "'arguments': {'keys': [{'type': 'qcode', 'data': 'a'}]}}");
        }

        /* the key goes down, and comes up 10 ms later */
        qtest_clock_step(x.qts, 200 * XHCI_MICROFRAME_NS);
        for (i = 0; i < 2; i++) {
            g_assert_true(xhci_next_event(&x, &status, &control));
            g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
            g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
        }
        g_assert_false(xhci_next_event(&x, NULL, NULL));
        xhci_test_end(&x);
    } while (in_halt);
}

/*
 * A TD with Block Event Interrupt set completes with its event written and
 * no interrupt asserted; the next TD without it asserts the interrupt.
 * usb-kbd completes a TD on its interrupt endpoint when a key goes down and
 * when it comes up again.
 */
static void test_xhci_bei(void)
{
    uint32_t status, control;
    uint64_t ring;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 8);
    xhci_writel(&x, x.runtime + XHCI_IMAN, IMAN_IP);
    g_assert_cmphex(xhci_readl(&x, x.runtime + XHCI_IMAN) & IMAN_IP, ==, 0);

    xhci_write_trb(&x, ring, xhci_alloc_page(&x), 8,
                   TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_TR_BEI | TRB_C);
    xhci_write_trb(&x, ring + 16, xhci_alloc_page(&x), 8,
                   TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    /* the key goes down: the first TD completes */
    qtest_qmp_assert_success(x.qts, "{'execute': 'send-key', 'arguments': "
                             "{'keys': [{'type': 'qcode', 'data': 'a'}]}}");
    qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
    g_assert_cmphex(xhci_readl(&x, x.runtime + XHCI_IMAN) & IMAN_IP, ==, 0);
    g_assert_true(xhci_next_event(&x, &status, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    /* send-key releases the key 100 ms later: the second TD completes */
    qtest_clock_step(x.qts, 200 * 1000 * 1000);
    g_assert_cmphex(xhci_readl(&x, x.runtime + XHCI_IMAN) & IMAN_IP, ==,
                    IMAN_IP);
    g_assert_true(xhci_next_event(&x, &status, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);

    xhci_test_end(&x);
}

/* Queue a command and ring the doorbell, leaving its event on the ring */
static void xhci_post_command(XHCITest *x, uint32_t control)
{
    g_assert_cmpuint(x->cmd_idx, <, XHCI_RING_TRBS);
    xhci_write_trb(x, x->cmd_ring + 16 * x->cmd_idx++, 0, 0, control | TRB_C);
    xhci_writel(x, x->doorbell, 0);
}

static bool xhci_ip(XHCITest *x)
{
    return xhci_readl(x, x->runtime + XHCI_IMAN) & IMAN_IP;
}

static void xhci_clear_ip(XHCITest *x)
{
    xhci_writel(x, x->runtime + XHCI_IMAN, IMAN_IP);
    g_assert_false(xhci_ip(x));
}

/*
 * Fetch the next event, which has to be a Transfer Event, and return its
 * TRB pointer. Does not advance the clock.
 */
static uint64_t xhci_transfer_event(XHCITest *x, uint32_t *status)
{
    uint64_t trb = qtest_readq(x->qts, x->event_ring + 16 * x->event_idx);
    uint32_t control;

    g_assert_true(xhci_next_event(x, status, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
    return trb;
}

/*
 * A Short Packet ends a TD's data on the TRB it meets, which reports it if
 * it has ISP or IOC, and each later TRB of the TD with IOC reports it again
 * with the same residue (xHCI 4.10.1.1.2): software takes the TD as
 * complete only at the event of its last TRB. macOS queues an isoch IN TD
 * that crosses a page as an Isoch TRB with ISP chained to a Normal TRB with
 * ISP and IOC, and waits for the second event. Without it, it took each
 * later event of the endpoint as mismatched and a camera's stream stopped.
 * The idle usb-kbd NAKs a TD on its interrupt endpoint, and answers it with
 * an 8-byte report when a key goes down; typed isoch, the endpoint takes an
 * Isoch TRB, and its ring, empty after the TD, is reported.
 */
static void test_xhci_short_packet(void)
{
    static const struct {
        unsigned int ep_type, interval;
        uint32_t len[2], control[2];
        bool ip;
        struct {
            unsigned int trb, ccode, length;
        } events[2];
        unsigned int nr_events;
    } cases[] = {
        /* ISP on the first TRB and IOC on the last: two events, no IRQ */
        { EP_TYPE_INTR_IN, 3, { 16, 8 },
          { TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_CH | TRB_TR_BEI,
            TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_TR_BEI },
          false, { { 0, CC_SHORT_PACKET, 8 }, { 1, CC_SHORT_PACKET, 8 } }, 2 },
        /* ISP and IOC on the first TRB: one event for it, one for the last */
        { EP_TYPE_INTR_IN, 3, { 16, 8 },
          { TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_TR_CH,
            TRB_TYPE(TR_NORMAL) | TRB_TR_IOC },
          true, { { 0, CC_SHORT_PACKET, 8 }, { 1, CC_SHORT_PACKET, 8 } }, 2 },
        /* IOC on a TRB filled before the short one */
        { EP_TYPE_INTR_IN, 3, { 8, 8 },
          { TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_TR_CH,
            TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC },
          true, { { 0, CC_SUCCESS, 0 }, { 1, CC_SHORT_PACKET, 8 } }, 2 },
        /* no Short Packet: the last TRB's event alone */
        { EP_TYPE_INTR_IN, 3, { 4, 4 },
          { TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_CH,
            TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC },
          true, { { 1, CC_SUCCESS, 0 } }, 1 },
        /* macOS's isoch IN TD */
        { EP_TYPE_ISOCH_IN, 0, { 16, 8 },
          { TRB_TYPE(TR_ISOCH) | TRB_TR_SIA | TRB_TR_ISP | TRB_TR_CH |
            TRB_TR_BEI,
            TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_TR_BEI },
          true, { { 0, CC_SHORT_PACKET, 8 }, { 1, CC_SHORT_PACKET, 8 } }, 2 },
    };
    uint32_t status;
    uint64_t ring;
    XHCITest x;
    int i, j;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        xhci_test_start(&x, "-device usb-kbd");
        ring = xhci_configure_ep(&x, 3, cases[i].ep_type, cases[i].interval,
                                 8);
        for (j = 0; j < 2; j++) {
            xhci_write_trb(&x, ring + 16 * j, xhci_alloc_page(&x),
                           cases[i].len[j], cases[i].control[j] | TRB_C);
        }
        xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        /* the key goes down: the TD completes */
        xhci_clear_ip(&x);
        qtest_qmp_assert_success(x.qts,
            "{'execute': 'send-key', 'arguments': "
            "{'keys': [{'type': 'qcode', 'data': 'a'}]}}");
        qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);

        g_assert_cmpuint(xhci_ip(&x), ==, cases[i].ip);
        for (j = 0; j < cases[i].nr_events; j++) {
            g_assert_cmphex(xhci_transfer_event(&x, &status), ==,
                            ring + 16 * cases[i].events[j].trb);
            g_assert_cmpuint(TRB_GET_CCODE(status), ==,
                             cases[i].events[j].ccode);
            g_assert_cmpuint(TRB_GET_PARAM(status), ==,
                             cases[i].events[j].length);
        }
        if (cases[i].ep_type == EP_TYPE_ISOCH_IN) {
            g_assert_cmphex(xhci_transfer_event(&x, &status), ==, ring + 32);
            g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_RING_OVERRUN);
        }
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        xhci_test_end(&x);
    }
}

/*
 * Interrupt moderation (xHCI 4.17.2): IMODI defaults to 4000 (1 ms). Once
 * the interrupter asserts, IMODC counts IMODI down, and an event posted
 * meanwhile asserts it only when IMODC reaches 0. An event posted after the
 * count ran out asserts it at once, as every event does with IMODI at 0.
 */
static void test_xhci_imod(void)
{
    XHCITest x;
    uint32_t imod;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    g_assert_cmphex(xhci_readl(&x, x.runtime + XHCI_IMOD) & 0xffff, ==, 4000);

    /* 250 us, and IMODC at 0 */
    xhci_writel(&x, x.runtime + XHCI_IMOD, 1000);
    xhci_clear_ip(&x);
    xhci_post_command(&x, TRB_TYPE(CR_NOOP));
    g_assert_true(xhci_ip(&x));
    imod = xhci_readl(&x, x.runtime + XHCI_IMOD);
    g_assert_cmpuint(imod & 0xffff, ==, 1000);
    g_assert_cmpuint(imod >> 16, ==, 1000);
    g_assert_true(xhci_next_event(&x, NULL, NULL));
    xhci_clear_ip(&x);

    /* moderated until IMODC reaches 0 */
    xhci_post_command(&x, TRB_TYPE(CR_NOOP));
    g_assert_false(xhci_ip(&x));
    qtest_clock_step(x.qts, 100 * 1000);
    g_assert_false(xhci_ip(&x));
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_IMOD) >> 16, ==, 600);
    qtest_clock_step(x.qts, 150 * 1000);
    g_assert_true(xhci_ip(&x));
    g_assert_true(xhci_next_event(&x, NULL, NULL));
    xhci_clear_ip(&x);

    /* the count runs out with no event waiting: the next one asserts at once */
    qtest_clock_step(x.qts, 1000 * 1000);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_IMOD) >> 16, ==, 0);
    xhci_post_command(&x, TRB_TYPE(CR_NOOP));
    g_assert_true(xhci_ip(&x));
    g_assert_true(xhci_next_event(&x, NULL, NULL));
    xhci_clear_ip(&x);

    /* IMODI 0: no moderation */
    xhci_writel(&x, x.runtime + XHCI_IMOD, 0);
    xhci_post_command(&x, TRB_TYPE(CR_NOOP));
    g_assert_true(xhci_ip(&x));
    g_assert_true(xhci_next_event(&x, NULL, NULL));
    xhci_clear_ip(&x);
    xhci_post_command(&x, TRB_TYPE(CR_NOOP));
    g_assert_true(xhci_ip(&x));
    g_assert_true(xhci_next_event(&x, NULL, NULL));

    xhci_test_end(&x);
}

/*
 * Set Latency Tolerance Value (xHCI 4.6.14) completes with Success on an xHC
 * with LTC set, which qemu-xhci has on PCI Express, and with TRB Error on one
 * without it, which it is on conventional PCI.
 */
static void test_xhci_set_ltv(void)
{
    static const struct {
        const char *machine;
        bool ltc;
    } cases[] = {
        { "q35", true },
        { "pc", false },
    };
    uint32_t status, control;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        xhci_test_start_on(&x, cases[i].machine, "-device usb-kbd");
        g_assert_cmphex(xhci_readl(&x, XHCI_HCCPARAMS1) & HCCP1_LTC, ==,
                        cases[i].ltc ? HCCP1_LTC : 0);
        xhci_post_command(&x, TRB_TYPE(CR_SET_LATENCY_TOLERANCE) |
                          (0x401 << 16));
        g_assert_true(xhci_next_event(&x, &status, &control));
        g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_COMMAND_COMPLETE);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==,
                         cases[i].ltc ? CC_SUCCESS : CC_TRB_ERROR);
        g_assert_cmpuint(TRB_GET_SLOT(control), ==, 0);
        xhci_test_end(&x);
    }
}

typedef struct XHCICommandCase {
    uint64_t parameter;
    uint32_t control;
    /* what its Command Completion Event TRB holds */
    unsigned int type;
    unsigned int ccode;
    uint32_t param;     /* Command Completion Parameter */
    unsigned int vf;
    unsigned int slot;
    bool vendor;        /* a vendor defined reply: check its type alone */
} XHCICommandCase;

/*
 * Queue cases[] on the Command Ring, ring its doorbell once, and check that
 * each command's completion holds what that command alone gives it.
 */
static void xhci_check_commands(XHCITest *x, const XHCICommandCase *cases,
                                int n)
{
    uint64_t trb[8];
    uint32_t status, control;
    int i;

    g_assert_cmpint(n, <=, ARRAY_SIZE(trb));
    g_assert_cmpuint(x->cmd_idx + n, <=, XHCI_RING_TRBS);
    for (i = 0; i < n; i++) {
        trb[i] = x->cmd_ring + 16 * x->cmd_idx++;
        xhci_write_trb(x, trb[i], cases[i].parameter, 0,
                       cases[i].control | TRB_C);
    }
    xhci_writel(x, x->doorbell, 0);

    for (i = 0; i < n; i++) {
        uint64_t ptr = qtest_readq(x->qts, x->event_ring + 16 * x->event_idx);

        g_assert_true(xhci_next_event(x, &status, &control));
        g_assert_cmphex(ptr, ==, trb[i]);
        g_assert_cmpuint(TRB_GET_TYPE(control), ==, cases[i].type);
        if (cases[i].vendor) {
            continue;
        }
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, cases[i].ccode);
        g_assert_cmphex(TRB_GET_PARAM(status), ==, cases[i].param);
        g_assert_cmpuint(TRB_GET_VF(control), ==, cases[i].vf);
        g_assert_cmpuint(TRB_GET_SLOT(control), ==, cases[i].slot);
    }
    g_assert_false(xhci_next_event(x, NULL, NULL));
}

/*
 * Commands taken at one doorbell complete with their own fields (xHCI
 * 6.4.2.2): a command that is not for a slot has Slot ID 0 after one that
 * is, an NEC reply has Success after a command that failed, and a Command
 * Completion Event after an NEC reply holds none of the reply's fields.
 */
static void test_xhci_command_completion_fields(void)
{
    XHCITest x;
    uint64_t bw, deq;
    uint32_t ep0;

    if (!xhci_test_supported("usb-kbd") ||
        !qtest_has_device("nec-usb-xhci")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    bw = xhci_alloc_page(&x);
    deq = xhci_alloc_page(&x) | 1;
    ep0 = TRB_CR_SLOT(x.slot) | TRB_CR_EPID(1);
    {
        const XHCICommandCase cases[] = {
            { 0, TRB_TYPE(CR_STOP_ENDPOINT) | ep0,
              ER_COMMAND_COMPLETE, CC_SUCCESS, 0, 0, x.slot },
            { 0, TRB_TYPE(CR_NOOP), ER_COMMAND_COMPLETE, CC_SUCCESS },
            { deq, TRB_TYPE(CR_SET_TR_DEQUEUE) | ep0,
              ER_COMMAND_COMPLETE, CC_SUCCESS, 0, 0, x.slot },
            { bw, TRB_TYPE(CR_GET_PORT_BANDWIDTH) |
              TRB_CR_DEV_SPEED(SPEED_ID_HIGH),
              ER_COMMAND_COMPLETE, CC_SUCCESS },
            { deq, TRB_TYPE(CR_SET_TR_DEQUEUE) | ep0,
              ER_COMMAND_COMPLETE, CC_SUCCESS, 0, 0, x.slot },
            /* no NEC commands on qemu-xhci */
            { 0, TRB_TYPE(CR_NEC_FIRMWARE_REVISION),
              ER_COMMAND_COMPLETE, CC_TRB_ERROR },
            { deq, TRB_TYPE(CR_SET_TR_DEQUEUE) | ep0,
              ER_COMMAND_COMPLETE, CC_SUCCESS, 0, 0, x.slot },
            /* a command it does not support */
            { 0, TRB_TYPE(CR_FORCE_HEADER),
              ER_COMMAND_COMPLETE, CC_TRB_ERROR },
        };

        xhci_check_commands(&x, cases, ARRAY_SIZE(cases));
    }
    xhci_test_end(&x);

    xhci_test_start_hc(&x, "pc", "nec-usb-xhci", "-device usb-kbd");
    {
        const XHCICommandCase cases[] = {
            { 0, TRB_TYPE(CR_NEC_FIRMWARE_REVISION),
              ER_NEC_REPLY, CC_SUCCESS, 0x3034 },
            { 0, TRB_TYPE(CR_NOOP), ER_COMMAND_COMPLETE, CC_SUCCESS },
            /* slot 5 is not enabled */
            { 0, TRB_TYPE(CR_STOP_ENDPOINT) | TRB_CR_SLOT(5) | TRB_CR_EPID(1),
              ER_COMMAND_COMPLETE, CC_SLOT_NOT_ENABLED, 0, 0, 5 },
            { 0, TRB_TYPE(CR_NEC_FIRMWARE_REVISION),
              ER_NEC_REPLY, CC_SUCCESS, 0x3034 },
            /* its reply's Slot ID and VF ID fields are not 0 */
            { 0x0102030405060708ULL, TRB_TYPE(CR_NEC_CHALLENGE_RESPONSE),
              ER_NEC_REPLY, .vendor = true },
            { 0, TRB_TYPE(CR_NOOP), ER_COMMAND_COMPLETE, CC_SUCCESS },
        };

        xhci_check_commands(&x, cases, ARRAY_SIZE(cases));
    }
    xhci_test_end(&x);
}

typedef struct TabletReport {
    uint8_t buttons;
    uint16_t x, y;
    int8_t wheel;
    /* usb-vmapple-tablet's, of a smooth scroll */
    uint16_t phases;
} TabletReport;

/* An event as the window gives it: both axes, a button's change, one sync */
typedef struct TabletEvent {
    enum { TABLET_MOVE, TABLET_PRESS, TABLET_RELEASE, TABLET_RELEASE_IN_PLACE,
           TABLET_WHEEL_UP, TABLET_WHEEL_DOWN,
           /* A smooth scroll of @y pixels up, a gesture's first, next, last */
           TABLET_SCROLL_BEGAN, TABLET_SCROLL_CHANGED, TABLET_SCROLL_ENDED
    } kind;
    uint16_t x, y;
} TabletEvent;

static void tablet_send_scroll(XHCITest *x, const TabletEvent *e)
{
    const char *phase = e->kind == TABLET_SCROLL_BEGAN ? "began" :
                        e->kind == TABLET_SCROLL_CHANGED ? "changed" : "ended";

    qtest_qmp_assert_success(x->qts,
        "{'execute': 'input-send-event', 'arguments': {'events': ["
        "{'type': 'scroll', 'data': {'axis': 'y', 'value': %d,"
        " 'phase': %s, 'momentum': 'none'}}]}}",
        e->y * 256, phase);
}

static void tablet_send(XHCITest *x, const TabletEvent *e)
{
    const char *wheel = e->kind == TABLET_WHEEL_UP ? "wheel-up" : "wheel-down";

    switch (e->kind) {
    case TABLET_MOVE:
        qtest_qmp_assert_success(x->qts,
            "{'execute': 'input-send-event', 'arguments': {'events': ["
            "{'type': 'abs', 'data': {'axis': 'x', 'value': %d}},"
            "{'type': 'abs', 'data': {'axis': 'y', 'value': %d}}]}}",
            e->x, e->y);
        break;
    case TABLET_PRESS:
    case TABLET_RELEASE:
        qtest_qmp_assert_success(x->qts,
            "{'execute': 'input-send-event', 'arguments': {'events': ["
            "{'type': 'abs', 'data': {'axis': 'x', 'value': %d}},"
            "{'type': 'abs', 'data': {'axis': 'y', 'value': %d}},"
            "{'type': 'btn', 'data': {'button': 'left', 'down': %i}}]}}",
            e->x, e->y, e->kind == TABLET_PRESS);
        break;
    case TABLET_SCROLL_BEGAN:
    case TABLET_SCROLL_CHANGED:
    case TABLET_SCROLL_ENDED:
        tablet_send_scroll(x, e);
        break;
    case TABLET_RELEASE_IN_PLACE:
        qtest_qmp_assert_success(x->qts,
            "{'execute': 'input-send-event', 'arguments': {'events': ["
            "{'type': 'btn', 'data': {'button': 'left', 'down': false}}]}}");
        break;
    default:
        qtest_qmp_assert_success(x->qts,
            "{'execute': 'input-send-event', 'arguments': {'events': ["
            "{'type': 'btn', 'data': {'button': %s, 'down': true}},"
            "{'type': 'btn', 'data': {'button': %s, 'down': false}}]}}",
            wheel, wheel);
        break;
    }
}

/*
 * What usb-tablet reports, a read at a time, of the events that came between
 * two of the guest's reads. A press goes with the next read, at its own place,
 * unless another change still waits; a release comes behind the drag's last
 * place, at its own; each keeps its turn. The moves in between leave the last
 * place alone, and wheel steps add up.
 */
static void test_xhci_tablet_events_between_reads(void)
{
    static const struct {
        const char *what;
        TabletEvent events[8];
        unsigned int nr_events;
        TabletReport reports[6];
        unsigned int nr_reports;
    } cases[] = {
        { "moves: the last place",
          { { TABLET_MOVE, 100, 200 }, { TABLET_MOVE, 110, 210 },
            { TABLET_MOVE, 120, 220 } }, 3,
          { { 0, 120, 220, 0 } }, 1 },
        { "a press after a move goes with the next read",
          { { TABLET_MOVE, 100, 200 }, { TABLET_PRESS, 110, 210 } }, 2,
          { { 1, 110, 210, 0 } }, 1 },
        { "a drag's end: its last place, then the release at its own",
          { { TABLET_MOVE, 500, 600 }, { TABLET_MOVE, 510, 610 },
            { TABLET_RELEASE, 520, 620 }, { TABLET_MOVE, 900, 901 } }, 4,
          { { 1, 510, 610, 0 }, { 0, 520, 620, 0 }, { 0, 900, 901, 0 } }, 3 },
        { "a press keeps its place when the pointer moves on",
          { { TABLET_PRESS, 300, 400 }, { TABLET_MOVE, 310, 410 },
            { TABLET_MOVE, 320, 420 } }, 3,
          { { 1, 300, 400, 0 }, { 1, 320, 420, 0 } }, 2 },
        { "a release that names no place is at the drag's last",
          { { TABLET_MOVE, 700, 800 }, { TABLET_MOVE, 710, 810 },
            { TABLET_RELEASE_IN_PLACE } }, 3,
          { { 1, 710, 810, 0 }, { 0, 710, 810, 0 } }, 2 },
        { "a double click: four changes in order",
          { { TABLET_MOVE, 100, 100 }, { TABLET_PRESS, 101, 102 },
            { TABLET_RELEASE, 103, 104 }, { TABLET_MOVE, 104, 104 },
            { TABLET_PRESS, 105, 106 }, { TABLET_RELEASE, 107, 108 } }, 6,
          { { 1, 101, 102, 0 }, { 0, 103, 104, 0 }, { 1, 105, 106, 0 },
            { 0, 107, 108, 0 } }, 4 },
        { "a double click in one place",
          { { TABLET_PRESS, 50, 60 }, { TABLET_RELEASE, 50, 60 },
            { TABLET_PRESS, 50, 60 }, { TABLET_RELEASE, 50, 60 } }, 4,
          { { 1, 50, 60, 0 }, { 0, 50, 60, 0 }, { 1, 50, 60, 0 },
            { 0, 50, 60, 0 } }, 4 },
        { "wheel steps add up, each way",
          { { TABLET_MOVE, 40, 41 }, { TABLET_WHEEL_UP }, { TABLET_WHEEL_UP },
            { TABLET_WHEEL_UP }, { TABLET_WHEEL_DOWN } }, 5,
          { { 0, 40, 41, 2 } }, 1 },
        { "a wheel step before a press and one after stay there",
          { { TABLET_WHEEL_DOWN }, { TABLET_PRESS, 70, 71 },
            { TABLET_WHEEL_UP }, { TABLET_RELEASE, 72, 73 } }, 4,
          { { 0, 9, 9, -1 }, { 1, 70, 71, 0 }, { 1, 70, 71, 1 },
            { 0, 72, 73, 0 } }, 4 },
    };
    /* a read each 2 ms */
    const unsigned int interval = 4, max_tds = 40;
    const TabletEvent first = { TABLET_MOVE, 9, 9 };
    uint64_t ring, data;
    uint32_t status;
    uint8_t r[6];
    unsigned int td = 0;
    XHCITest x;
    int i, j;

    if (!xhci_test_supported("usb-tablet")) {
        return;
    }

    xhci_test_start(&x, "-device usb-tablet");
    ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, interval, 8);
    data = xhci_alloc_page(&x);
    for (i = 0; i < max_tds; i++) {
        xhci_write_trb(&x, ring + 16 * i, data + 8 * i, sizeof(r),
                       TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    }
    /*
     * The first read makes the tablet the pointer. The test then stands
     * between the interval's boundaries, where the reads are.
     */
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    qtest_clock_step(x.qts, ((1U << interval) + 3) * XHCI_MICROFRAME_NS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        g_test_message("%s", cases[i].what);
        /*
         * A tablet with nothing to say answers the waiting read with the
         * next event at once; the read after it waits for its time. A drag
         * goes on where the case before pressed.
         */
        tablet_send(&x, &first);
        g_assert_cmpuint(xhci_transfer_event(&x, &status), ==, ring + 16 * td);
        qtest_memread(x.qts, data + 8 * td++, r, sizeof(r));
        g_assert_cmpuint(r[1] | r[2] << 8, ==, first.x);

        for (j = 0; j < cases[i].nr_events; j++) {
            tablet_send(&x, &cases[i].events[j]);
        }
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        for (j = 0; j < cases[i].nr_reports; j++) {
            const TabletReport *want = &cases[i].reports[j];

            qtest_clock_step(x.qts, XHCI_MICROFRAME_NS << interval);
            g_assert_cmpuint(xhci_transfer_event(&x, &status), ==,
                             ring + 16 * td);
            g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
            qtest_memread(x.qts, data + 8 * td++, r, sizeof(r));
            g_assert_cmpuint(r[0], ==, want->buttons);
            g_assert_cmpuint(r[1] | r[2] << 8, ==, want->x);
            g_assert_cmpuint(r[3] | r[4] << 8, ==, want->y);
            g_assert_cmpint((int8_t)r[5], ==, want->wheel);
            g_assert_false(xhci_next_event(&x, NULL, NULL));
        }
        /* nothing is left */
        qtest_clock_step(x.qts, (XHCI_MICROFRAME_NS << interval) * 2);
        g_assert_false(xhci_next_event(&x, NULL, NULL));
        g_assert_cmpuint(td, <, max_tds);
    }

    xhci_test_end(&x);
}

/* The guest's next read of usb-vmapple-tablet */
static void vmapple_tablet_next(XHCITest *x, uint64_t trb, uint64_t buf,
                                const TabletReport *want)
{
    uint32_t status;
    uint8_t r[20];

    g_assert_cmpuint(xhci_transfer_event(x, &status), ==, trb);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
    qtest_memread(x->qts, buf, r, sizeof(r));
    g_assert_cmpuint(r[1], ==, want->buttons);
    g_assert_cmpuint(lduw_le_p(&r[2]), ==, want->x);
    g_assert_cmpuint(lduw_le_p(&r[4]), ==, want->y);
    g_assert_cmpint(ldsw_le_p(&r[6]), ==, want->wheel);
    g_assert_cmpuint(lduw_le_p(&r[18]), ==, want->phases);
}

/* The same, and that no other comes */
static void vmapple_tablet_read(XHCITest *x, uint64_t trb, uint64_t buf,
                                const TabletReport *want)
{
    vmapple_tablet_next(x, trb, buf, want);
    g_assert_false(xhci_next_event(x, NULL, NULL));
}

#define VMAPPLE_TABLET_HOLDS "-device usb-vmapple-tablet,move-hold-us=4000"

/*
 * The same of usb-vmapple-tablet, Virtualization.framework's, which gives a
 * scroll step a report of its own and then, before the pointer moves again,
 * one that returns the scroll fields to 0. However many moves come between
 * two reads, they are one report. Changes of the buttons still fill the queue:
 * the guest then reads those it holds, in order, and after them the pointer as
 * it is. With hold, a move with nothing behind it comes 4 ms after the last
 * read, and without, the guest's next read has it.
 */
static void vmapple_tablet_events_between_reads(bool hold)
{
    static const struct {
        const char *what;
        struct {
            /* so many moves of 10 pixels each, up to the event's own place */
            unsigned int moves;
            TabletEvent event;
        } events[6];
        unsigned int nr_events;
        TabletReport reports[6];
        unsigned int nr_reports;
    } cases[] = {
        { "moves: the last place",
          { { 40, { TABLET_MOVE, 1100, 1200 } } }, 1,
          { { 0, 1100, 1200, 0 } }, 1 },
        { "a press after moves goes with the next read, where it was made",
          { { 40, { TABLET_PRESS, 1300, 1400 } },
            { 40, { TABLET_MOVE, 2300, 2400 } } }, 2,
          { { 1, 1300, 1400, 0 }, { 1, 2300, 2400, 0 } }, 2 },
        { "a drag's end: its last place, then the release at its own",
          { { 40, { TABLET_MOVE, 1500, 1600 } },
            { 0, { TABLET_RELEASE, 1520, 1620 } },
            { 40, { TABLET_MOVE, 2900, 2901 } } }, 3,
          { { 1, 1500, 1600, 0 }, { 0, 1520, 1620, 0 },
            { 0, 2900, 2901, 0 } }, 3 },
        { "a double click between moves: four changes in order",
          { { 40, { TABLET_PRESS, 1101, 1102 } },
            { 0, { TABLET_RELEASE, 1103, 1104 } },
            { 0, { TABLET_PRESS, 1105, 1106 } },
            { 0, { TABLET_RELEASE, 1107, 1108 } } }, 4,
          { { 1, 1101, 1102, 0 }, { 0, 1103, 1104, 0 }, { 1, 1105, 1106, 0 },
            { 0, 1107, 1108, 0 } }, 4 },
        { "scroll steps stay apart from the moves around them",
          { { 40, { TABLET_MOVE, 1700, 1800 } }, { 0, { TABLET_WHEEL_UP } },
            { 0, { TABLET_WHEEL_DOWN } },
            { 40, { TABLET_MOVE, 1900, 2000 } } }, 4,
          { { 0, 1700, 1800, 0 }, { 0, 1700, 1800, 1 }, { 0, 1700, 1800, -1 },
            { 0, 1700, 1800, 0 }, { 0, 1900, 2000, 0 } }, 5 },
        { "so do a gesture's reports, each with its phase",
          { { 40, { TABLET_MOVE, 2000, 2100 } },
            { 0, { TABLET_SCROLL_BEGAN, .y = 20 } },
            { 0, { TABLET_SCROLL_CHANGED, .y = 40 } },
            { 0, { TABLET_SCROLL_ENDED } },
            { 40, { TABLET_MOVE, 2200, 2300 } } }, 5,
          { { 0, 2000, 2100, 0 }, { 0, 2000, 2100, 1, 2 << 2 },
            { 0, 2000, 2100, 2, 3 << 2 }, { 0, 2000, 2100, 0, 4 << 2 },
            { 0, 2000, 2100, 0 }, { 0, 2200, 2300, 0 } }, 6 },
    };
    /* a read each 1 ms */
    const unsigned int interval = 3, max_tds = 60, queue = 16;
    const TabletEvent first = { TABLET_MOVE, 9, 9 };
    TabletReport first_report = { 0, 9, 9, 0 };
    const TabletReport last_report = { 0, 2500, 2600, 0 };
    const unsigned int held = hold ? 4 : 1; /* reads until a plain move comes */
    uint64_t ring, data;
    uint32_t status;
    uint8_t r[20];
    unsigned int td = 0;
    XHCITest x;
    int i, j, k;

    if (!xhci_test_supported("usb-vmapple-tablet")) {
        return;
    }

    xhci_test_start(&x, hold ? VMAPPLE_TABLET_HOLDS ",x-queue-length=16" :
                               "-device usb-vmapple-tablet,x-queue-length=16");
    ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, interval, sizeof(r));
    data = xhci_alloc_page(&x);
    for (i = 0; i < max_tds; i++) {
        xhci_write_trb(&x, ring + 16 * i, data + 32 * i, sizeof(r),
                       TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    }
    /* The first read makes the tablet the pointer, and has nothing. */
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    qtest_clock_step(x.qts, ((2U << interval) + 3) * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_transfer_event(&x, &status), ==, ring);
    qtest_memread(x.qts, data + 32 * td++, r, sizeof(r));
    for (i = 1; i < sizeof(r); i++) {
        g_assert_cmpuint(r[i], ==, 0);
    }
    g_assert_false(xhci_next_event(&x, NULL, NULL));
    if (hold) {
        qtest_clock_step(x.qts, (XHCI_MICROFRAME_NS << interval) * held);
    }

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        g_test_message("%s", cases[i].what);
        /*
         * The waiting read takes this at once, and the next has its time. A
         * drag goes on where the case before pressed.
         */
        tablet_send(&x, &first);
        vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td, &first_report);
        td++;

        for (j = 0; j < cases[i].nr_events; j++) {
            const TabletEvent *event = &cases[i].events[j].event;

            for (k = cases[i].events[j].moves; k; k--) {
                const TabletEvent move = {
                    TABLET_MOVE, event->x - 10 * k, event->y - 10 * k
                };

                tablet_send(&x, &move);
            }
            tablet_send(&x, event);
        }
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        for (j = 0; j < cases[i].nr_reports; j++) {
            qtest_clock_step(x.qts, XHCI_MICROFRAME_NS << interval);
            if (hold && j == cases[i].nr_reports - 1 &&
                cases[i].events[cases[i].nr_events - 1].event.kind ==
                TABLET_MOVE) {
                g_assert_false(xhci_next_event(&x, NULL, NULL));
                qtest_clock_step(x.qts, (XHCI_MICROFRAME_NS << interval) *
                                        (held - 1));
            }
            vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td,
                                &cases[i].reports[j]);
            td++;
        }
        first_report.buttons = cases[i].reports[j - 1].buttons;
        /* nothing is left */
        qtest_clock_step(x.qts, (XHCI_MICROFRAME_NS << interval) * (held + 1));
        g_assert_false(xhci_next_event(&x, NULL, NULL));
        g_assert_cmpuint(td, <, max_tds);
    }

    g_test_message("a full queue: its changes, and then the pointer as it is");
    tablet_send(&x, &first);
    vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td, &first_report);
    td++;
    for (i = 0; i < queue + 2; i++) {
        const TabletEvent click = {
            i % 2 ? TABLET_RELEASE : TABLET_PRESS, 100 + i, 200 + i
        };

        tablet_send(&x, &click);
    }
    for (k = 40; k >= 0; k--) {
        const TabletEvent move = {
            TABLET_MOVE, last_report.x - 10 * k, last_report.y - 10 * k
        };

        tablet_send(&x, &move);
    }
    for (i = 0; i < queue; i++) {
        const TabletReport change = { !(i % 2), 100 + i, 200 + i, 0 };

        qtest_clock_step(x.qts, XHCI_MICROFRAME_NS << interval);
        vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td, &change);
        td++;
    }
    qtest_clock_step(x.qts, (XHCI_MICROFRAME_NS << interval) * held);
    vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td, &last_report);
    td++;
    qtest_clock_step(x.qts, (XHCI_MICROFRAME_NS << interval) * (held + 1));
    g_assert_false(xhci_next_event(&x, NULL, NULL));
    g_assert_cmpuint(td, <, max_tds);

    xhci_test_end(&x);
}

static void test_xhci_vmapple_tablet_events_between_reads(void)
{
    vmapple_tablet_events_between_reads(false);
}

static void test_xhci_vmapple_tablet_held_between_reads(void)
{
    vmapple_tablet_events_between_reads(true);
}

static void xhci_wait_migrated(QTestState *qts)
{
    for (;;) {
        QDict *info = qtest_qmp_assert_success_ref(qts,
            "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(info, "status");
        bool done = status && !strcmp(status, "completed");

        g_assert_true(!status || strcmp(status, "failed"));
        qobject_unref(info);
        if (done) {
            return;
        }
        g_usleep(1000);
    }
}

/* Save the machine of xhci_test_start(), and go on with it in another QEMU. */
static void xhci_save_and_load(XHCITest *x, const char *usb_device)
{
    g_autofree char *path = NULL, *uri = NULL;
    QTestState *to;
    int fd = g_file_open_tmp("qtest-xhci.XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    qtest_qmp_assert_success(x->qts, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    xhci_wait_migrated(x->qts);
    to = qtest_initf("-machine pc,pit=off -nodefaults "
                     "-device qemu-xhci,id=xhci,addr=04.0 %s -incoming defer",
                     usb_device);
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming',"
                             " 'arguments': { 'uri': %s } }", uri);
    xhci_wait_migrated(to);
    unlink(path);
    qtest_quit(x->qts);
    x->qts = to;
    x->bus->qts = to;
}

/*
 * A doorbell that the guest rings after Stop Endpoint has ended, but before it
 * has read that, leaves the endpoint stopped until a while after it read it,
 * and for good where a command for the endpoint comes first. macOS rings one
 * where it is late to read its events, and gives up on the controller if it
 * finds the endpoint running. No TD is lost, one that never reads the event
 * gets its endpoint back too, also where the machine is saved and loaded in
 * between, and a doorbell rung after the event was read restarts the endpoint
 * at once.
 */
static void test_xhci_stopped_ep_doorbell(void)
{
    enum { READ, COMMAND, NEVER_READ, SAVED, READ_SAVED, READ_FIRST, CASES };
    uint32_t status, control;
    unsigned int i, n = 0;
    uint64_t ring;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 8);
    for (i = 0; i < CASES; i++) {
        xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        qtest_clock_step(x.qts, MS);
        g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_RUNNING);
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        xhci_post_command(&x, TRB_TYPE(CR_STOP_ENDPOINT) | (3 << 16) |
                          (x.slot << 24));
        if (i == READ_FIRST) {
            g_assert_true(xhci_next_event(&x, NULL, &control));
            g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_COMMAND_COMPLETE);
        }
        g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_STOPPED);
        xhci_write_trb(&x, ring + 16 * n, xhci_alloc_page(&x), 8,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        if (i != READ_FIRST) {
            g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_STOPPED);
            qtest_clock_step(x.qts, 90 * MS);
            g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_STOPPED);
        }
        if (i == SAVED) {
            xhci_save_and_load(&x, "-device usb-kbd");
        }
        if (i != NEVER_READ && i != READ_FIRST) {
            g_assert_true(xhci_next_event(&x, NULL, &control));
            g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_COMMAND_COMPLETE);
            if (i == READ_SAVED) {
                xhci_save_and_load(&x, "-device usb-kbd");
            }
            qtest_clock_step(x.qts, 90 * MS);
            g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_STOPPED);
        }
        if (i == COMMAND) {
            xhci_command(&x, (ring + 16 * n) | 1,
                         TRB_TYPE(CR_SET_TR_DEQUEUE) | (3 << 16) |
                         (x.slot << 24));
            qtest_clock_step(x.qts, 2000 * MS);
            g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_STOPPED);
            xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        } else if (i != READ_FIRST) {
            qtest_clock_step(x.qts, i == NEVER_READ ? 1000 * MS : 20 * MS);
        }
        g_assert_cmpuint(xhci_ep_state(&x, 3), ==, EP_STATE_RUNNING);
        if (i == NEVER_READ) {
            g_assert_true(xhci_next_event(&x, NULL, &control));
            g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_COMMAND_COMPLETE);
        }

        qtest_qmp_assert_success(x.qts, "{'execute': 'send-key', 'arguments': "
                                 "{'keys': [{'type': 'qcode', 'data': 'a'}],"
                                 " 'hold-time': 1}}");
        qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
        g_assert_true(xhci_next_event(&x, &status, &control));
        g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
        n++;
        /* the key going up */
        qtest_clock_step(x.qts, 50 * MS);
        xhci_write_trb(&x, ring + 16 * n++, xhci_alloc_page(&x), 8,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS);
        g_assert_true(xhci_next_event(&x, &status, &control));
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
    }

    xhci_test_end(&x);
}

static uint64_t vmapple_tablet_reads(XHCITest *x, uint64_t data)
{
    uint64_t ring = xhci_configure_ep(x, 3, EP_TYPE_INTR_IN, 3, 20);
    uint32_t status;
    int i;

    for (i = 0; i < 32; i++) {
        xhci_write_trb(x, ring + 16 * i, data + 32 * i, 20,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    }
    /* The first read makes the tablet the pointer, and has nothing. */
    xhci_writel(x, x->doorbell + 4 * x->slot, 3);
    qtest_clock_step(x->qts, 19 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_transfer_event(x, &status), ==, ring);
    return ring;
}

/*
 * As the tablet is by default, no move is held: the guest's next read has it,
 * so 1000 moves a second are as many reports.
 */
static void test_xhci_vmapple_tablet_moves_at_once(void)
{
    const int ms = 1000 * 1000;
    uint64_t ring, data;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-vmapple-tablet")) {
        return;
    }
    xhci_test_start(&x, "-device usb-vmapple-tablet");
    data = xhci_alloc_page(&x);
    ring = vmapple_tablet_reads(&x, data);
    for (i = 1; i < 32; i++) {
        const TabletEvent move = { TABLET_MOVE, 100 + i, 200 + i };
        const TabletReport at = { 0, 100 + i, 200 + i };

        tablet_send(&x, &move);
        qtest_clock_step(x.qts, ms);
        vmapple_tablet_read(&x, ring + 16 * i, data + 32 * i, &at);
    }
    xhci_test_end(&x);
}

/*
 * With move-hold-us=4000 a move of the pointer with nothing behind it is held
 * until 4 ms after the guest's last read, and then it comes with no other
 * input: also when the machine was stopped meanwhile, and when it was saved and
 * loaded. A press, a release or a scroll step isn't held, and takes the move
 * before it along. A reset drops what is held.
 */
static void test_xhci_vmapple_tablet_held_move(void)
{
    enum { RUNS, STOPPED, SAVED, RESET, CASES };
    static const struct {
        TabletEvent event;
        TabletReport first, then;
    } changes[] = {
        /* a press is at its own place, so the move needs no report */
        { { TABLET_PRESS, 410, 411 }, { 1, 410, 411 } },
        { { TABLET_RELEASE, 420, 421 }, { 1, 400, 401 }, { 0, 420, 421 } },
        { { TABLET_SCROLL_CHANGED, .y = 20 }, { 0, 400, 401 },
          { 0, 400, 401, 1, 3 << 2 } },
    };
    const TabletEvent a = { TABLET_MOVE, 100, 101 };
    const TabletEvent b = { TABLET_MOVE, 200, 201 };
    const TabletEvent c = { TABLET_MOVE, 300, 301 };
    const TabletEvent d = { TABLET_MOVE, 400, 401 };
    const TabletReport at_a = { 0, 100, 101 }, at_c = { 0, 300, 301 };
    const int ms = 1000 * 1000;
    int how, i;

    if (!xhci_test_supported("usb-vmapple-tablet")) {
        return;
    }
    for (how = RUNS; how < CASES; how++) {
        unsigned int td = 1;
        uint64_t ring, data;
        XHCITest x;

        xhci_test_start(&x, VMAPPLE_TABLET_HOLDS);
        data = xhci_alloc_page(&x);
        ring = vmapple_tablet_reads(&x, data);
        qtest_clock_step(x.qts, 10 * ms);

        /* After a rest it comes at once, and the next is held. */
        tablet_send(&x, &a);
        vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td, &at_a);
        td++;
        qtest_clock_step(x.qts, ms);
        tablet_send(&x, &b);
        qtest_clock_step(x.qts, ms);
        tablet_send(&x, &c);
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        switch (how) {
        case RUNS:
            qtest_clock_step(x.qts, 2 * ms - 1000);
            g_assert_false(xhci_next_event(&x, NULL, NULL));
            qtest_clock_step(x.qts, 1000);
            break;
        case STOPPED:
            qtest_qmp_assert_success(x.qts, "{ 'execute': 'stop' }");
            qtest_qmp_assert_success(x.qts, "{ 'execute': 'cont' }");
            qtest_clock_step(x.qts, 2 * ms);
            break;
        case SAVED:
            xhci_save_and_load(&x, VMAPPLE_TABLET_HOLDS);
            qtest_clock_step(x.qts, 5 * ms);
            break;
        case RESET:
            qtest_system_reset(x.qts);
            qtest_clock_step(x.qts, 10 * ms);
            /* The guest's reads are gone too: it writes none of them. */
            for (i = td; i < 32; i++) {
                g_assert_cmpuint(qtest_readl(x.qts, data + 32 * i), ==, 0);
            }
            xhci_test_end(&x);
            continue;
        }
        vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td, &at_c);
        td++;

        qtest_clock_step(x.qts, 10 * ms);
        tablet_send(&x, &a);
        vmapple_tablet_read(&x, ring + 16 * td, data + 32 * td, &at_a);
        td++;
        for (i = 0; i < ARRAY_SIZE(changes); i++) {
            qtest_clock_step(x.qts, ms);
            tablet_send(&x, &d);
            g_assert_false(xhci_next_event(&x, NULL, NULL));
            tablet_send(&x, &changes[i].event);
            vmapple_tablet_next(&x, ring + 16 * td, data + 32 * td,
                                &changes[i].first);
            td++;
            qtest_clock_step(x.qts, ms);
            if (changes[i].event.kind != TABLET_PRESS) {
                vmapple_tablet_next(&x, ring + 16 * td, data + 32 * td,
                                    &changes[i].then);
                td++;
            }
            g_assert_false(xhci_next_event(&x, NULL, NULL));
        }
        qtest_clock_step(x.qts, 10 * ms);
        g_assert_false(xhci_next_event(&x, NULL, NULL));
        xhci_test_end(&x);
    }
}

/* Smooth scrolling without a gesture, by @value 1/256 pixel */
static void tablet_send_distance(XHCITest *x, int64_t value)
{
    qtest_qmp_assert_success(x->qts,
        "{'execute': 'input-send-event', 'arguments': {'events': ["
        "{'type': 'scroll', 'data': {'axis': 'y', 'value': %" PRId64 ","
        " 'phase': 'none', 'momentum': 'none'}}]}}", value);
}

/*
 * The wheel turns and the pointer moves, faster than the guest reads, and in
 * the middle of it a button is pressed and released. The guest is told of both,
 * each at its own place, and of every step, on its side of them. It reads
 * nothing meanwhile, or now and then, or nothing while it scrolls by distances
 * whose sum is past a report's fields.
 */
enum { TABLET_UNREAD, TABLET_READ_SLOWLY, TABLET_FAR };

static void test_xhci_vmapple_tablet_scroll_click(const void *data_)
{
    enum { MOVES = 60, PRESS = 20, RELEASE = 40 };
    int how = GPOINTER_TO_INT(data_);
    /*
     * 1562.5 steps, 204800000 of the smooth field's units, of which 20 are
     * past the field and take two reports; a tenth of it from the press
     * on, so that the queue holds them all
     */
    const int64_t far[3] = { 8000000, 800000, 800000 };
    /* before the press, with the button held, and after the release */
    int64_t wheel[3] = { 0 }, smooth[3] = { 0 };
    unsigned int td = 1, part = 0;
    uint64_t ring, data;
    int empty = 0;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-vmapple-tablet")) {
        return;
    }
    xhci_test_start(&x, "-device usb-vmapple-tablet");
    data = xhci_alloc_page(&x);
    ring = vmapple_tablet_reads(&x, data);
    for (i = 0; i < MOVES; i++) {
        const TabletEvent up = { TABLET_WHEEL_UP };
        const TabletEvent at = {
            i == PRESS ? TABLET_PRESS :
            i == RELEASE ? TABLET_RELEASE : TABLET_MOVE, 100 + i, 200 + i
        };

        tablet_send(&x, &at);
        if (how == TABLET_FAR) {
            tablet_send_distance(&x, far[(i >= PRESS) + (i >= RELEASE)]);
        } else {
            tablet_send(&x, &up);
        }
        if (how == TABLET_READ_SLOWLY && i % 5 == 4) {
            qtest_clock_step(x.qts, 1000 * 1000);
        }
    }
    while (empty < 3) {
        uint64_t trb = qtest_readq(x.qts, x.event_ring + 16 * x.event_idx);
        uint8_t r[20];

        if (!xhci_next_event(&x, NULL, NULL)) {
            qtest_clock_step(x.qts, 1000 * 1000);
            empty++;
            continue;
        }
        empty = 0;
        g_assert_cmpuint(td, <, 32);
        g_assert_cmpuint(trb, ==, ring + 16 * td);
        qtest_memread(x.qts, data + 32 * td, r, sizeof(r));
        td++;
        if ((r[1] & 1) != part % 2) {
            part++;
            g_assert_cmpuint(part, <, 3);
            i = part == 1 ? PRESS : RELEASE;
            g_assert_cmpuint(lduw_le_p(&r[2]), ==, 100 + i);
            g_assert_cmpuint(lduw_le_p(&r[4]), ==, 200 + i);
        }
        wheel[part] += ldsw_le_p(&r[6]);
        smooth[part] += (int32_t)ldl_le_p(&r[10]);
        i = lduw_le_p(&r[2]) - 100;
    }
    g_assert_cmpuint(part, ==, 2);
    g_assert_cmpint(i, ==, MOVES - 1);
    for (i = 0; i < 3; i++) {
        /* a step is 20 pixels, or 2 lines of the smooth field */
        g_assert_cmpint(wheel[i], ==,
                        how == TABLET_FAR ? 20 * far[i] / 5120 : 20);
        g_assert_cmpint(smooth[i], ==,
                        how == TABLET_FAR ? 20 * far[i] * 256 / 10 :
                                            20 * 2 * 65536);
    }
    xhci_test_end(&x);
}

/* What of a person's clicks and steps of the wheel came to a guest */
typedef struct TabletHeard {
    unsigned int clicks, places, steps, reports, ms;
} TabletHeard;

/*
 * A guest stands still for @ms, in which somebody moves the mouse 1000 times a
 * second, clicks 8 times and, with @wheel, turns the wheel by 20 steps, and
 * then reads on, once a millisecond.  With @saved, that is behind a save of the
 * machine.
 */
static TabletHeard vmapple_tablet_stands(const char *device, unsigned int ms,
                                         bool wheel, bool saved)
{
    unsigned int at = 0, clicks = 0, steps = 0, td = 1, read = 0, i;
    TabletHeard heard = { 0 };
    uint64_t ring, data;
    bool down = false, pressed = false;
    uint32_t status;
    XHCITest x;
    int empty = 0;

    xhci_test_start(&x, device);
    ring = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 20);
    data = guest_alloc(&x.alloc, 32 * XHCI_RING_TRBS);
    for (i = 0; i < XHCI_RING_TRBS - 1; i++) {
        xhci_write_trb(&x, ring + 16 * i, data + 32 * i, 20,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    }
    /* The first read makes the tablet the pointer, and has nothing. */
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    qtest_clock_step(x.qts, 19 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_transfer_event(&x, &status), ==, ring);

    for (i = 0; i < ms; i++) {
        const TabletEvent up = { TABLET_WHEEL_UP };
        const TabletEvent press = { TABLET_PRESS, 1000 + i, 2000 + i };
        const TabletEvent release = { TABLET_RELEASE, 1000 + i, 2000 + i };
        const TabletEvent move = { TABLET_MOVE, 1000 + i, 2000 + i };

        tablet_send(&x, i % 125 == 20 ? &press : i % 125 == 60 ? &release :
                        &move);
        clicks += i % 125 == 60;
        pressed = i % 125 >= 20 && i % 125 < 60;
        if (wheel && i % 50 == 10) {
            tablet_send(&x, &up);
            steps++;
        }
    }
    if (saved) {
        xhci_save_and_load(&x, device);
    }
    while (empty < 3) {
        uint8_t r[20];

        qtest_clock_step(x.qts, 1000 * 1000);
        read++;
        if (!xhci_next_event(&x, NULL, NULL)) {
            empty++;
            continue;
        }
        empty = 0;
        heard.ms = read;
        qtest_memread(x.qts, data + 32 * td++, r, sizeof(r));
        g_assert_cmpuint(td, <, XHCI_RING_TRBS);
        heard.reports++;
        heard.steps += ldsw_le_p(&r[6]);
        if ((r[1] & 1) != down) {
            down = r[1] & 1;
            at = lduw_le_p(&r[2]) - 1000;
            heard.places += at % 125 == (down ? 20 : 60);
            heard.clicks += !down;
        }
        at = lduw_le_p(&r[2]) - 1000;
    }
    g_test_message("%s stood for %u ms: %u of %u clicks and %u of %u steps "
                   "came, in %u reports and %u ms", device, ms, heard.clicks,
                   clicks, heard.steps, steps, heard.reports, heard.ms);
    /* The last report has the pointer's last place in any case. */
    g_assert_cmpuint(at, ==, ms - 1);
    g_assert_cmpint(down, ==, pressed);
    heard.clicks -= clicks;
    heard.places -= 2 * clicks + pressed;
    heard.steps -= steps;
    xhci_test_end(&x);
    return heard;
}

/*
 * It loses no click and no step, each change of the button has its place, and
 * the pointer has caught up within a fraction of a second.
 */
static void test_xhci_vmapple_tablet_stands_still(void)
{
    static const unsigned int times[] = { 100, 300, 1000, 4000 };

    if (!xhci_test_supported("usb-vmapple-tablet")) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(times); i++) {
        for (int how = 0; how < 4; how++) {
            bool wheel = how & 1, saved = how & 2;
            TabletHeard heard = vmapple_tablet_stands(
                "-device usb-vmapple-tablet", times[i], wheel, saved);

            g_assert_cmpint(heard.clicks, ==, 0);
            g_assert_cmpint(heard.places, ==, 0);
            g_assert_cmpint(heard.steps, ==, 0);
            g_assert_cmpuint(heard.ms, <=, wheel ? 250 : 100);
        }
        /* What a queue of 16 loses, for the log */
        vmapple_tablet_stands("-device usb-vmapple-tablet,x-queue-length=16",
                              times[i], true, false);
    }
}

/*
 * 32 clicks with moves between them take 96 places.  A queue of 72 loses drags
 * for them, and no change of the button.
 */
static void test_xhci_vmapple_tablet_full(void)
{
    TabletHeard heard;

    if (!xhci_test_supported("usb-vmapple-tablet")) {
        return;
    }
    heard = vmapple_tablet_stands(
        "-device usb-vmapple-tablet,x-queue-length=72", 4000, false, false);
    g_assert_cmpint(heard.clicks, ==, 0);
    g_assert_cmpint(heard.places, ==, 0);
}

/*
 * A step of the wheel comes to a full queue whose last report is a move.  macOS
 * ignores the pointer of a scroll report, so the queue keeps that move, and the
 * guest's pointer ends where the person's is.
 */
static void test_xhci_vmapple_tablet_full_scroll(void)
{
    /* The guest reads the first at once, or the press takes it over. */
    static const TabletEvent events[] = {
        { TABLET_MOVE, 900, 1900 }, { TABLET_PRESS, 1000, 2000 },
        { TABLET_RELEASE, 1100, 2100 }, { TABLET_MOVE, 3000, 4000 },
        { TABLET_WHEEL_UP },
    };
    bool scrolled = false;
    unsigned int at = 0;
    int td = 1, empty = 0, i;
    uint64_t data;
    XHCITest x;

    if (!xhci_test_supported("usb-vmapple-tablet")) {
        return;
    }
    xhci_test_start(&x, "-device usb-vmapple-tablet,x-queue-length=3");
    data = xhci_alloc_page(&x);
    vmapple_tablet_reads(&x, data);
    for (i = 0; i < ARRAY_SIZE(events); i++) {
        tablet_send(&x, &events[i]);
    }
    while (empty < 3) {
        uint8_t r[20];
        bool scrolls;

        qtest_clock_step(x.qts, MS);
        if (!xhci_next_event(&x, NULL, NULL)) {
            empty++;
            continue;
        }
        empty = 0;
        g_assert_cmpint(td, <, 32);
        qtest_memread(x.qts, data + 32 * td++, r, sizeof(r));
        scrolls = lduw_le_p(&r[6]);
        /* Nor does macOS take the one that returns the scroll fields to 0. */
        if (!scrolls && !scrolled) {
            at = lduw_le_p(&r[2]);
        }
        scrolled = scrolls;
    }
    g_assert_cmpuint(at, ==, 3000);
    xhci_test_end(&x);
}

typedef struct BtControl {
    uint64_t ring;
    unsigned int trb;
} BtControl;

/*
 * A control request with no answer: `setup` as the bus carries it, then the
 * `len` bytes at `data`.
 */
static void bt_control(XHCITest *x, BtControl *c, const uint8_t setup[8],
                       const uint8_t *data, unsigned int len)
{
    uint32_t status;

    xhci_write_trb(x, c->ring + 16 * c->trb++, ldq_le_p(setup), 8,
                   TRB_TYPE(TR_SETUP) | (len ? TRB_TR_TRT_OUT : 0) |
                   TRB_TR_IDT | TRB_C);
    if (len) {
        uint64_t buf = xhci_alloc_page(x);

        qtest_memwrite(x->qts, buf, data, len);
        xhci_write_trb(x, c->ring + 16 * c->trb++, buf, len,
                       TRB_TYPE(TR_DATA) | TRB_C);
    }
    xhci_write_trb(x, c->ring + 16 * c->trb++, 0, 0,
                   TRB_TYPE(TR_STATUS) | TRB_TR_DIR_IN | TRB_TR_IOC | TRB_C);
    xhci_writel(x, x->doorbell + 4 * x->slot, 1);
    xhci_transfer_event(x, &status);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
}

/* The bytes of a read of events, and the time between two, in microframes. */
#define BT_READ  64
#define BT_FRAME 8

/*
 * The HCI command `command` by `request` (bmRequestType, bRequest). Its event
 * ends the read at `trb`, whose buffer is at `data`, and is copied to `event`,
 * at most `size` bytes of it. Returns its length.
 */
static unsigned int bt_command(XHCITest *x, BtControl *c,
                               const uint8_t request[2],
                               const uint8_t *command, unsigned int len,
                               uint64_t trb, uint64_t data,
                               uint8_t *event, unsigned int size)
{
    const uint8_t setup[8] = { request[0], request[1], [6] = len };
    uint32_t status;
    unsigned int got;
    int i;

    bt_control(x, c, setup, command, len);
    for (i = 0; i < 100 && !(qtest_readl(x->qts, x->event_ring +
                                         16 * x->event_idx + 12) & TRB_C);
         i++) {
        qtest_clock_step(x->qts, BT_FRAME * XHCI_MICROFRAME_NS);
    }
    g_assert_cmphex(xhci_transfer_event(x, &status), ==, trb);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SHORT_PACKET);
    got = BT_READ - TRB_GET_PARAM(status);
    qtest_memread(x->qts, data, event, MIN(got, size));
    return got;
}

/* A control request that reads: the bytes the device gave */
static unsigned int xhci_control_in(XHCITest *x, BtControl *c,
                                    const uint8_t setup[8], uint8_t *data,
                                    unsigned int len)
{
    uint64_t buf = xhci_alloc_page(x);
    uint32_t status;

    xhci_write_trb(x, c->ring + 16 * c->trb++, ldq_le_p(setup), 8,
                   TRB_TYPE(TR_SETUP) | TRB_TR_TRT_IN | TRB_TR_IDT | TRB_C);
    xhci_write_trb(x, c->ring + 16 * c->trb++, buf, len,
                   TRB_TYPE(TR_DATA) | TRB_TR_DIR_IN | TRB_TR_IOC | TRB_C);
    xhci_write_trb(x, c->ring + 16 * c->trb++, 0, 0,
                   TRB_TYPE(TR_STATUS) | TRB_C);
    xhci_writel(x, x->doorbell + 4 * x->slot, 1);
    xhci_transfer_event(x, &status);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SHORT_PACKET);
    len -= TRB_GET_PARAM(status);
    qtest_memread(x->qts, buf, data, len);
    return len;
}

/* A HID report descriptor's Logical item, signed (HID 1.11, 6.2.2.7) */
static int32_t hid_item_signed(const uint8_t *data, unsigned int size)
{
    switch (size) {
    case 0:
        return 0;
    case 1:
        return (int8_t)data[0];
    case 2:
        return (int16_t)lduw_le_p(data);
    default:
        return ldl_le_p(data);
    }
}

/*
 * The keyboard's report descriptor lets a key be any usage it names: read as
 * HID says, the key array's Logical Maximum is its Usage Maximum. macOS drops
 * the usages from 0x80 on, volume, Yen and Kana among them, where it is -1.
 */
static void test_xhci_kbd_report_descriptor(void)
{
    /* GET_DESCRIPTOR: the configuration's, then the interface's HID report's */
    static const uint8_t get_config[8] = { 0x80, 0x06, 0, 0x02, 0, 0, 0, 1 };
    static const uint8_t get_report[8] = { 0x81, 0x06, 0, 0x22, 0, 0, 0, 1 };
    uint8_t config[256], report[256];
    unsigned int config_len, report_len, hid_len = 0, i, size;
    int32_t logical_min = 0, logical_max = 0;
    uint32_t usage_page = 0, usage_max = 0;
    BtControl control = { 0 };
    bool keys = false;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    xhci_test_start(&x, "-device usb-kbd");
    control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
    config_len = xhci_control_in(&x, &control, get_config, config,
                                 sizeof(config));
    report_len = xhci_control_in(&x, &control, get_report, report,
                                 sizeof(report));

    /* a guest reads as much as the HID descriptor says there is */
    for (i = 0; i + 9 <= config_len && config[i]; i += config[i]) {
        if (config[i + 1] == 0x21) {
            hid_len = lduw_le_p(&config[i + 7]);
        }
    }
    g_assert_cmpuint(hid_len, ==, report_len);

    for (i = 0; i < report_len; i += 1 + size) {
        const uint8_t *item = &report[i];

        size = (item[0] & 3) == 3 ? 4 : item[0] & 3;
        g_assert_cmpuint(i + size, <, report_len);
        switch (item[0] & ~3) {
        case 0x04: /* Usage Page */
            usage_page = item[1];
            break;
        case 0x14: /* Logical Minimum */
            logical_min = hid_item_signed(item + 1, size);
            break;
        case 0x24: /* Logical Maximum */
            logical_max = hid_item_signed(item + 1, size);
            break;
        case 0x28: /* Usage Maximum */
            usage_max = item[1];
            break;
        case 0x80: /* Input */
            if (usage_page == 0x07 && !(item[1] & 3)) { /* a data array */
                keys = true;
                g_assert_cmpint(logical_min, ==, 0);
                g_assert_cmpuint(usage_max, ==, 0xff);
                g_assert_cmpint(logical_max, ==, usage_max);
            }
            break;
        }
    }
    g_assert_true(keys);

    xhci_test_end(&x);
}

/*
 * The keyboard says what kind the user's is, its layout property, in its device
 * version, at either USB version, and 0 without the property. A guest's driver
 * reads it there (guest/rgfxgate/src/rgfx_keyboard.h).
 */
static void test_xhci_kbd_layout(void)
{
    static const uint8_t get_device[8] = { 0x80, 0x06, 0, 0x01, 0, 0, 0, 1 };
    static const struct {
        const char *args;
        uint16_t version;
    } cases[] = {
        { "-device usb-kbd", 0 },
        { "-device usb-kbd,layout=ansi", 1 },
        { "-device usb-kbd,layout=iso", 3 },
        { "-device usb-kbd,layout=jis", 5 },
        { "-device usb-kbd,layout=iso,usb_version=1", 3 },
        { "-device usb-kbd -global usb-kbd.layout=iso", 3 },
    };
    unsigned int i;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        BtControl control = { 0 };
        uint8_t device[256];
        XHCITest x;

        xhci_test_start(&x, cases[i].args);
        control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
        g_assert_cmpuint(xhci_control_in(&x, &control, get_device, device,
                                         sizeof(device)), ==, 18);
        g_assert_cmphex(lduw_le_p(&device[8]), ==, 0x0627);
        g_assert_cmphex(lduw_le_p(&device[12]), ==, cases[i].version);
        xhci_test_end(&x);
    }
}

/* The socket of the service that shares the host's adapter (reims-vgpu). */
#define BT_SERVICE_DIR "/run/reims-vgpu-bt-arbiter"
#define BT_SERVICE     BT_SERVICE_DIR "/guests"

/*
 * Whether a test may start the Bluetooth adapter.  It links to the service at
 * the guest's first packet, which starts the service where the host has it:
 * the guest would then have the host's own adapter, and its address.
 * own_run() gives the tests a /run without it.
 */
static bool bt_test_supported(void)
{
    if (!xhci_test_supported("usb-reims-bt")) {
        return false;
    }
    if (!access(BT_SERVICE_DIR, F_OK)) {
        g_test_skip("The host's own Bluetooth would answer");
        return false;
    }
    return true;
}

/*
 * A Bluetooth adapter's transport (Core specification, volume 4, part B): an
 * HCI command goes in as a class request to the device or the interface, by
 * request 0 or macOS 11's and 12's 0xe0, and its Command Complete event ends
 * the read that waits on the interrupt endpoint, each event in a transfer of
 * its own. The controller answers with the device's address and refuses a
 * vendor's command. With no synchronous data, a frame of the isochronous
 * endpoint ends empty and in its time.
 */
static void test_xhci_reims_bt(void)
{
    static const uint8_t set_configuration[8] = { 0x00, 0x09, 1 };
    /* interface 1's alternate setting 2: 17 bytes a frame */
    static const uint8_t set_interface[8] = { 0x01, 0x0b, 2, 0, 1 };
    static const struct {
        uint8_t request[2]; /* bmRequestType, bRequest */
        uint8_t command[8];
        uint8_t command_len;
        uint8_t event[12];
        uint8_t event_len;
    } cases[] = {
        /* Reset */
        { { 0x20, 0x00 }, { 0x03, 0x0c, 0 }, 3,
          { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 }, 6 },
        /* Reset, as macOS 11 and as macOS 12 send it */
        { { 0x20, 0xe0 }, { 0x03, 0x0c, 0 }, 3,
          { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 }, 6 },
        { { 0x21, 0xe0 }, { 0x03, 0x0c, 0 }, 3,
          { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 }, 6 },
        /* Read BD_ADDR */
        { { 0x21, 0x00 }, { 0x09, 0x10, 0 }, 3,
          { 0x0e, 0x0a, 0x01, 0x09, 0x10, 0x00,
            0x66, 0x55, 0x44, 0x33, 0x22, 0x00 }, 12 },
        /* a vendor's command: Unknown HCI Command */
        { { 0x20, 0x00 }, { 0x18, 0xfc, 2, 0xaa, 0xbb }, 5,
          { 0x0e, 0x04, 0x01, 0x18, 0xfc, 0x01 }, 6 },
    };
    uint64_t events, sco, data;
    BtControl control = { 0 };
    uint32_t status;
    XHCITest x;
    int i;

    if (!bt_test_supported()) {
        return;
    }

    xhci_test_start(&x, "-device usb-reims-bt,address=00:22:33:44:55:66");
    control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
    bt_control(&x, &control, set_configuration, NULL, 0);

    events = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 16);
    data = xhci_alloc_page(&x);
    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        xhci_write_trb(&x, events + 16 * i, data + BT_READ * i, BT_READ,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    qtest_clock_step(x.qts, 2 * BT_FRAME * XHCI_MICROFRAME_NS);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        uint8_t got[12];
        unsigned int len = bt_command(&x, &control, cases[i].request,
                                      cases[i].command, cases[i].command_len,
                                      events + 16 * i, data + BT_READ * i,
                                      got, sizeof(got));

        g_assert_cmpuint(len, ==, cases[i].event_len);
        g_assert_cmpmem(got, len, cases[i].event, len);
    }

    bt_control(&x, &control, set_interface, NULL, 0);
    sco = xhci_configure_ep(&x, 7, EP_TYPE_ISOCH_IN, 3, 17);
    for (i = 0; i < 2; i++) {
        xhci_write_trb(&x, sco + 16 * i, data, 17,
                       TRB_TYPE(TR_ISOCH) | TRB_TR_SIA | TRB_TR_ISP |
                       TRB_TR_IOC | TRB_C);
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 7);
    qtest_clock_step(x.qts, 4 * BT_FRAME * XHCI_MICROFRAME_NS);
    for (i = 0; i < 2; i++) {
        g_assert_cmphex(xhci_transfer_event(&x, &status), ==, sco + 16 * i);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SHORT_PACKET);
        g_assert_cmpuint(TRB_GET_PARAM(status), ==, 17);
    }

    xhci_test_end(&x);
}

/*
 * The address the guest reads where host-address-file names a file: the
 * file's, or the address property's where the file is missing or holds
 * anything but one address in its one form.
 */
static void test_xhci_reims_bt_host_address(void)
{
    static const uint8_t set_configuration[8] = { 0x00, 0x09, 1 };
    static const uint8_t request[2] = { 0x20, 0x00 };
    static const uint8_t read_bd_addr[3] = { 0x09, 0x10, 0 };
    static const uint8_t own[6] = { 0x66, 0x55, 0x44, 0x33, 0x22, 0x00 };
    static const uint8_t hosts[6] = { 0xff, 0x0e, 0x0d, 0x0c, 0x0b, 0x02 };
    static const struct {
        const char *text; /* NULL: no file */
        const uint8_t *address;
    } cases[] = {
        { "02:0b:0c:0d:0e:ff\n", hosts },
        { NULL, own },
        { "", own },
        { "02:0b:0c:0d:0e:ff", own },
        { "02:0b:0c:0d:0e:ff\n\n", own },
        { "02:0B:0C:0D:0E:FF\n", own },
        { "02-0b-0c-0d-0e-ff\n", own },
        { "02:0b:0c:0d:0e:fg\n", own },
        { "00:00:00:00:00:00\n", own },
        { "ff:ff:ff:ff:ff:ff\n", own },
    };
    g_autofree char *dir = NULL;
    g_autofree char *path = NULL;
    int i;

    if (!bt_test_supported()) {
        return;
    }

    dir = g_dir_make_tmp("reims-bt-XXXXXX", NULL);
    g_assert_nonnull(dir);
    path = g_build_filename(dir, "address", NULL);
    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autofree char *args = g_strdup_printf(
            "-device usb-reims-bt,address=00:22:33:44:55:66,"
            "host-address-file=%s", path);
        BtControl control = { 0 };
        uint64_t events, data;
        uint8_t got[12];
        XHCITest x;

        g_test_message("case %d", i);
        if (cases[i].text) {
            g_assert_true(g_file_set_contents(path, cases[i].text, -1, NULL));
        } else {
            g_unlink(path);
        }
        xhci_test_start(&x, args);
        control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
        bt_control(&x, &control, set_configuration, NULL, 0);
        events = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 16);
        data = xhci_alloc_page(&x);
        xhci_write_trb(&x, events, data, BT_READ,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        g_assert_cmpuint(bt_command(&x, &control, request, read_bd_addr,
                                    sizeof(read_bd_addr), events, data, got,
                                    sizeof(got)), ==, sizeof(got));
        g_assert_cmpmem(got + 6, 6, cases[i].address, 6);
        xhci_test_end(&x);
    }
    g_unlink(path);
    g_rmdir(dir);
}

/*
 * The guest chooses the size of an ACL transfer. One of the longest packet's
 * size, all of it headers of empty packets, is taken; one longer stalls, and
 * so does one of more than 4 GiB, whose TRBs all name the same memory: its
 * size must be neither cut to 32 bits nor allocated. The adapter answers
 * commands after them all.
 */
static void test_xhci_reims_bt_long_transfers(void)
{
    static const uint8_t set_configuration[8] = { 0x00, 0x09, 1 };
    static const uint8_t request[2] = { 0x20, 0x00 };
    static const uint8_t reset[3] = { 0x03, 0x0c, 0 };
    enum { TRB_BYTES = 0x1ffff, TRBS = 0x8001, LONGEST = 4 + 0xffff };
    static const struct {
        unsigned int trbs; /* of the transfer */
        uint32_t bytes; /* of each TRB */
        unsigned int ccode;
    } cases[] = {
        { 1, LONGEST, CC_SUCCESS },
        { 1, LONGEST + 1, CC_STALL_ERROR },
        { TRBS, TRB_BYTES, CC_STALL_ERROR },
    };
    int i;

    QEMU_BUILD_BUG_ON((uint64_t)TRBS * TRB_BYTES <= UINT32_MAX);
    if (!bt_test_supported()) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autofree uint32_t *td = g_new0(uint32_t, 4 * cases[i].trbs);
        BtControl control = { 0 };
        uint64_t events, acl, data, zeros, ring;
        uint32_t status;
        uint8_t got[6];
        unsigned int j;
        XHCITest x;

        g_test_message("case %d", i);
        xhci_test_start(&x, "-device usb-reims-bt,address=00:22:33:44:55:66");
        control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
        bt_control(&x, &control, set_configuration, NULL, 0);

        zeros = guest_alloc(&x.alloc, TRB_BYTES + 1);
        qtest_memset(x.qts, zeros, 0, TRB_BYTES + 1);
        ring = guest_alloc(&x.alloc, 16 * cases[i].trbs);
        for (j = 0; j < cases[i].trbs; j++) {
            bool last = j + 1 == cases[i].trbs;

            stq_le_p(&td[4 * j], zeros);
            stl_le_p(&td[4 * j + 2], cases[i].bytes);
            stl_le_p(&td[4 * j + 3], TRB_TYPE(TR_NORMAL) | TRB_C |
                                     (last ? TRB_TR_IOC : TRB_TR_CH));
        }
        qtest_memwrite(x.qts, ring, td, 16 * cases[i].trbs);
        acl = xhci_configure_ep(&x, 4, EP_TYPE_BULK_OUT, 0, 64);
        xhci_write_trb(&x, acl, ring, 0, TRB_TYPE(TR_LINK) | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 4);
        xhci_transfer_event(&x, &status);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, cases[i].ccode);
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        events = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 16);
        data = xhci_alloc_page(&x);
        xhci_write_trb(&x, events, data, BT_READ,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
        g_assert_cmpuint(bt_command(&x, &control, request, reset,
                                    sizeof(reset), events, data, got,
                                    sizeof(got)), ==, sizeof(got));
        xhci_test_end(&x);
    }
}

#ifndef _WIN32
/*
 * An address a host made up for its machine (locally administered). With an
 * adapter's own, the device first asks the service whether it has that one.
 */
#define BT_OWN_ADDRESS "02:22:33:44:55:66"

/*
 * Listens where the service does, so that the test gives the adapter its
 * packets, in their order. -1, and the test is skipped, where the directory
 * cannot be made: it needs the /run of the tests' own.
 */
static int bt_service_listen(void)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = BT_SERVICE };
    int fd;

    if (mkdir(BT_SERVICE_DIR, 0700) < 0) {
        g_test_skip("No directory for the service's socket");
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(bind(fd, (struct sockaddr *)&addr, sizeof(addr)), ==, 0);
    g_assert_cmpint(listen(fd, 4), ==, 0);
    return fd;
}

static void bt_service_end(int listener)
{
    close(listener);
    g_unlink(BT_SERVICE);
    g_rmdir(BT_SERVICE_DIR);
}

/*
 * The guest sends HCI Reset, at which the adapter links to the service: the
 * link, once the guest's name and its Reset came on it.
 */
static int bt_service_link(XHCITest *x, BtControl *c, int listener)
{
    static const uint8_t request[8] = { 0x20, 0x00, [6] = 3 };
    static const uint8_t reset[] = { 0x01, 0x03, 0x0c, 0 };
    struct pollfd waits = { .fd = listener, .events = POLLIN };
    uint8_t got[11 + sizeof(reset)];
    int link;

    bt_control(x, c, request, reset + 1, 3);
    g_assert_cmpint(poll(&waits, 1, 10000), ==, 1);
    link = accept(listener, NULL, NULL);
    g_assert_cmpint(link, >=, 0);
    g_assert_cmpint(recv(link, got, sizeof(got), MSG_WAITALL), ==,
                    sizeof(got));
    g_assert_cmpmem(got + 11, sizeof(reset), reset, sizeof(reset));
    return link;
}

/*
 * The service's bytes reach the adapter on a thread of its own: up to `ms`
 * milliseconds for the next event of the controller's, a frame of the bus in
 * each. Whether one came.
 */
static bool bt_wait(XHCITest *x, int ms)
{
    while (!(qtest_readl(x->qts, x->event_ring + 16 * x->event_idx + 12) &
             TRB_C)) {
        if (ms-- == 0) {
            return false;
        }
        g_usleep(1000);
        qtest_clock_step(x->qts, BT_FRAME * XHCI_MICROFRAME_NS);
    }
    return true;
}

/* The next read to end is the one at `trb`, of `size` bytes, with `want`. */
static void bt_expect(XHCITest *x, uint64_t trb, uint64_t data,
                      unsigned int size, const uint8_t *want, unsigned int len)
{
    uint8_t got[BT_READ];
    uint32_t status;

    g_assert_true(bt_wait(x, 10000));
    g_assert_cmphex(xhci_transfer_event(x, &status), ==, trb);
    g_assert_cmpuint(size - TRB_GET_PARAM(status), ==, len);
    qtest_memread(x->qts, data, got, len);
    g_assert_cmpmem(got, len, want, len);
}

/* Two packets of data, each after its kind's byte. */
static const uint8_t bt_data[2][9] = {
    { 0x02, 0x40, 0x20, 4, 0, 0xa0, 0xa1, 0xa2, 0xa3 },
    { 0x02, 0x40, 0x20, 4, 0, 0xb0, 0xb1, 0xb2, 0xb3 },
};

/* The answer to the guest's Reset, after its kind's byte. */
static const uint8_t bt_reset_done[] = {
    0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00
};

/*
 * Data comes after the events the controller gave before it, though the guest
 * reads both endpoints at once: here an answer and an event that takes three
 * reads. An event the controller gave after data does not hold it.
 */
static void test_xhci_reims_bt_data_after_events(void)
{
    static const uint8_t set_configuration[8] = { 0x00, 0x09, 1 };
    enum { READ = 16, LONG = 40, EVENTS = 4 };
    uint8_t packets[sizeof(bt_reset_done) + 1 + LONG + sizeof(bt_data[0])];
    /* an LE Meta event, after its kind's byte */
    uint8_t event[1 + LONG] = { 0x04, 0x3e, LONG - 2 };
    uint64_t events, acl, data, acl_data;
    BtControl control = { 0 };
    int listener, link, i;
    XHCITest x;

    if (!bt_test_supported()) {
        return;
    }
    listener = bt_service_listen();
    if (listener < 0) {
        return;
    }

    xhci_test_start(&x, "-device usb-reims-bt,address=" BT_OWN_ADDRESS);
    control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
    bt_control(&x, &control, set_configuration, NULL, 0);
    events = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 16);
    acl = xhci_configure_ep(&x, 5, EP_TYPE_BULK_IN, 0, 64);
    data = xhci_alloc_page(&x);
    acl_data = xhci_alloc_page(&x);
    for (i = 0; i < EVENTS; i++) {
        xhci_write_trb(&x, events + 16 * i, data + READ * i, READ,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
    }
    for (i = 0; i < 2; i++) {
        xhci_write_trb(&x, acl + 16 * i, acl_data + BT_READ * i, BT_READ,
                       TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 5);
    link = bt_service_link(&x, &control, listener);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    for (i = 2; i < LONG; i++) {
        event[1 + i] = i;
    }
    memcpy(packets, bt_reset_done, sizeof(bt_reset_done));
    memcpy(packets + sizeof(bt_reset_done), event, sizeof(event));
    memcpy(packets + sizeof(bt_reset_done) + sizeof(event), bt_data[0],
           sizeof(bt_data[0]));
    g_assert_cmpint(send(link, packets, sizeof(packets), 0), ==,
                    sizeof(packets));
    bt_expect(&x, events, data, READ, bt_reset_done + 1,
              sizeof(bt_reset_done) - 1);
    for (i = 0; i < 3; i++) {
        bt_expect(&x, events + 16 * (1 + i), data + READ * (1 + i), READ,
                  event + 1 + READ * i, MIN(READ, LONG - READ * i));
    }
    bt_expect(&x, acl, acl_data, BT_READ, bt_data[0] + 1,
              sizeof(bt_data[0]) - 1);

    /* No read of events is left. */
    memcpy(packets, bt_data[1], sizeof(bt_data[1]));
    memcpy(packets + sizeof(bt_data[1]), event, sizeof(event));
    g_assert_cmpint(send(link, packets, sizeof(bt_data[1]) + sizeof(event), 0),
                    ==, sizeof(bt_data[1]) + sizeof(event));
    bt_expect(&x, acl + 16, acl_data + BT_READ, BT_READ, bt_data[1] + 1,
              sizeof(bt_data[1]) - 1);

    close(link);
    xhci_test_end(&x);
    bt_service_end(listener);
}

/*
 * A guest that reads no events gets no data that came after one, and the
 * adapter's reset drops both: once the guest has addressed the adapter and set
 * up its endpoints again, the data after the reset comes, and that alone.
 */
static void test_xhci_reims_bt_reset_ends_wait(void)
{
    static const uint8_t set_configuration[8] = { 0x00, 0x09, 1 };
    uint8_t packets[sizeof(bt_reset_done) + sizeof(bt_data[0])];
    uint64_t events, acl, data;
    BtControl control = { 0 };
    int listener, link;
    uint32_t event;
    uint8_t end;
    XHCITest x;

    if (!bt_test_supported()) {
        return;
    }
    listener = bt_service_listen();
    if (listener < 0) {
        return;
    }

    xhci_test_start(&x, "-device usb-reims-bt,address=" BT_OWN_ADDRESS);
    control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
    bt_control(&x, &control, set_configuration, NULL, 0);
    xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 16);
    acl = xhci_configure_ep(&x, 5, EP_TYPE_BULK_IN, 0, 64);
    data = xhci_alloc_page(&x);
    xhci_write_trb(&x, acl, data, BT_READ,
                   TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 5);
    link = bt_service_link(&x, &control, listener);
    memcpy(packets, bt_reset_done, sizeof(bt_reset_done));
    memcpy(packets + sizeof(bt_reset_done), bt_data[0], sizeof(bt_data[0]));
    g_assert_cmpint(send(link, packets, sizeof(packets), 0), ==,
                    sizeof(packets));
    g_assert_false(bt_wait(&x, 200));

    xhci_writel(&x, x.oper + XHCI_PORTSC(x.port), PORTSC_PP | PORTSC_PR);
    while (xhci_next_event(&x, NULL, &event)) {
        g_assert_cmpuint(TRB_GET_TYPE(event), !=, ER_TRANSFER);
    }
    g_assert_cmpint(recv(link, &end, 1, 0), ==, 0);
    close(link);
    xhci_command(&x, 0, TRB_TYPE(CR_RESET_DEVICE) | (x.slot << 24));
    xhci_fill_address_ctx(&x);
    xhci_command(&x, x.input_ctx,
                 TRB_TYPE(CR_ADDRESS_DEVICE) | (x.slot << 24));
    control.ring = qtest_readq(x.qts, x.input_ctx + 0x48) & ~0xfULL;
    control.trb = 0;
    bt_control(&x, &control, set_configuration, NULL, 0);
    events = xhci_configure_ep(&x, 3, EP_TYPE_INTR_IN, 3, 16);
    acl = xhci_configure_ep(&x, 5, EP_TYPE_BULK_IN, 0, 64);
    xhci_write_trb(&x, acl, data, BT_READ,
                   TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 5);

    link = bt_service_link(&x, &control, listener);
    g_assert_cmpint(send(link, bt_data[1], sizeof(bt_data[1]), 0), ==,
                    sizeof(bt_data[1]));
    bt_expect(&x, acl, data, BT_READ, bt_data[1] + 1, sizeof(bt_data[1]) - 1);

    xhci_write_trb(&x, events, data, BT_READ,
                   TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_TR_IOC | TRB_C);
    xhci_writel(&x, x.doorbell + 4 * x.slot, 3);
    g_assert_cmpint(send(link, bt_reset_done, sizeof(bt_reset_done), 0), ==,
                    sizeof(bt_reset_done));
    bt_expect(&x, events, data, BT_READ, bt_reset_done + 1,
              sizeof(bt_reset_done) - 1);

    close(link);
    xhci_test_end(&x);
    bt_service_end(listener);
}
#endif

/* Wait for an event that the host's I/O brings, not the guest's clock. */
static void xhci_wait_event(XHCITest *x)
{
    int64_t end = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (!(qtest_readl(x->qts, x->event_ring + 16 * x->event_idx + 12) &
             TRB_C)) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
}

/* qtest reads its commands by the line: long ones take it long */
#define QTEST_CHUNK (32 * KiB)

static void xhci_write_mem(XHCITest *x, uint64_t addr, const uint8_t *data,
                           size_t size)
{
    size_t at;

    for (at = 0; at < size; at += QTEST_CHUNK) {
        qtest_bufwrite(x->qts, addr + at, data + at,
                       MIN(QTEST_CHUNK, size - at));
    }
}

static void xhci_read_mem(XHCITest *x, uint64_t addr, uint8_t *data,
                          size_t size)
{
    size_t at;

    for (at = 0; at < size; at += QTEST_CHUNK) {
        qtest_bufread(x->qts, addr + at, data + at,
                      MIN(QTEST_CHUNK, size - at));
    }
}

typedef struct XHCIRingEnd {
    uint64_t ring;
    unsigned int trb; /* the next to write */
} XHCIRingEnd;

/*
 * Queue a TD of size bytes at data, each TRB of it, of up to trb_bytes, in a
 * ring segment of its own that a Link TRB leads on from. Returns the address
 * of its first TRB: each other is 32 bytes below the one before.
 */
static uint64_t xhci_queue_long_td(XHCITest *x, XHCIRingEnd *r, uint64_t data,
                                   uint32_t size, uint32_t trb_bytes)
{
    unsigned int i, nr = DIV_ROUND_UP(size, trb_bytes);
    g_autofree uint8_t *segs = g_new0(uint8_t, 32 * nr);
    uint64_t table = guest_alloc(&x->alloc, 32 * nr);
    uint64_t first = table + 32 * (nr - 1);

    for (i = 0; i < nr; i++) {
        uint8_t *seg = segs + 32 * (nr - 1 - i);
        bool last = i == nr - 1;

        stq_le_p(seg, data + (uint64_t)i * trb_bytes);
        stl_le_p(seg + 8, MIN(trb_bytes, size - i * trb_bytes));
        stl_le_p(seg + 12, TRB_TYPE(TR_NORMAL) | TRB_TR_ISP | TRB_C |
                           (last ? TRB_TR_IOC : TRB_TR_CH));
        stq_le_p(seg + 16, last ? r->ring + 16 * (r->trb + 1) :
                                  first - 32 * (i + 1));
        stl_le_p(seg + 28, TRB_TYPE(TR_LINK) | TRB_C |
                           (last ? 0 : TRB_TR_CH));
    }
    xhci_write_mem(x, table, segs, 32 * nr);
    xhci_write_trb(x, r->ring + 16 * r->trb++, first, 0,
                   TRB_TYPE(TR_LINK) | TRB_C);
    return first;
}

/* Bulk-Only Transport, on usb-storage's two bulk endpoints */
#define BOT_EPID_IN     3
#define BOT_EPID_OUT    4
#define BOT_CBW_BYTES   31
#define BOT_CSW_BYTES   13

typedef struct Bot {
    XHCIRingEnd in, out;
    uint64_t block; /* the CBW's and the CSW's */
} Bot;

static void bot_start(XHCITest *x, Bot *b, const char *disk)
{
    static const uint8_t set_configuration[8] = { 0x00, 0x09, 1 };
    g_autofree char *args =
        g_strdup_printf("-drive if=none,id=disk,format=raw,file=%s "
                        "-device usb-storage,drive=disk", disk);
    BtControl control = { 0 };

    xhci_test_start(x, args);
    control.ring = qtest_readq(x->qts, x->input_ctx + 0x48) & ~0xfULL;
    bt_control(x, &control, set_configuration, NULL, 0);
    *b = (Bot) {
        .in.ring = xhci_configure_ep(x, BOT_EPID_IN, EP_TYPE_BULK_IN, 0, 1024),
        .out.ring = xhci_configure_ep(x, BOT_EPID_OUT, EP_TYPE_BULK_OUT, 0,
                                      1024),
        .block = xhci_alloc_page(x),
    };
}

/* A TD of size bytes, in ring segments of trb_bytes, that has to succeed */
static void bot_move(XHCITest *x, Bot *b, bool in, uint64_t data,
                     uint32_t size, uint32_t trb_bytes)
{
    uint32_t status;

    xhci_queue_long_td(x, in ? &b->in : &b->out, data, size, trb_bytes);
    xhci_writel(x, x->doorbell + 4 * x->slot,
                in ? BOT_EPID_IN : BOT_EPID_OUT);
    xhci_wait_event(x);
    xhci_transfer_event(x, &status);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
    g_assert_cmpuint(TRB_GET_PARAM(status), ==, 0);
}

static void bot_fill_cbw(uint8_t cbw[BOT_CBW_BYTES], const uint8_t cdb[10],
                         uint32_t size, bool in)
{
    memset(cbw, 0, BOT_CBW_BYTES);
    memcpy(cbw, "USBC", 4);
    stl_le_p(cbw + 8, size);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = 10;
    memcpy(cbw + 15, cdb, 10);
}

/* A SCSI command, its data in one TD. Returns the CSW's status. */
static unsigned int bot_command(XHCITest *x, Bot *b, const uint8_t cdb[10],
                                bool in, uint64_t data, uint32_t size,
                                uint32_t trb_bytes)
{
    uint8_t cbw[BOT_CBW_BYTES], csw[BOT_CSW_BYTES];

    bot_fill_cbw(cbw, cdb, size, in);
    qtest_memwrite(x->qts, b->block, cbw, sizeof(cbw));
    bot_move(x, b, false, b->block, sizeof(cbw), sizeof(cbw));
    if (size) {
        bot_move(x, b, in, data, size, trb_bytes);
    }
    bot_move(x, b, true, b->block, sizeof(csw), sizeof(csw));
    qtest_memread(x->qts, b->block, csw, sizeof(csw));
    g_assert_cmpint(memcmp(csw, "USBS", 4), ==, 0);
    g_assert_cmpuint(ldl_le_p(csw + 8), ==, 0);
    return csw[12];
}

/*
 * One TD over hundreds of ring segments, as macOS reads a phone's video with:
 * a disk is written with one and read back with another. Past the 32nd Link
 * TRB the TD used to stand on its ring for good, with no event.
 */
static void test_xhci_long_td(void)
{
    enum { SEGMENTS = 441, BYTES = 4096, SIZE = SEGMENTS * BYTES };
    static const uint8_t test_unit_ready[10] = { 0x00 };
    uint8_t cdb[10] = { 0 };
    g_autofree uint8_t *sent = g_malloc(SIZE);
    g_autofree uint8_t *got = g_malloc0(SIZE);
    g_autofree char *disk = NULL;
    uint64_t data;
    XHCITest x;
    Bot b;
    int fd, i;

    if (!xhci_test_supported("usb-storage")) {
        return;
    }

    fd = g_file_open_tmp("usb-hcd-xhci-test-XXXXXX", &disk, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, SIZE), ==, 0);
    close(fd);
    for (i = 0; i < SIZE; i++) {
        sent[i] = i ^ i >> 8 ^ i >> 16;
    }

    bot_start(&x, &b, disk);
    /* the first command hears of the disk's power-on instead */
    bot_command(&x, &b, test_unit_ready, false, 0, 0, 0);
    g_assert_cmpuint(bot_command(&x, &b, test_unit_ready, false, 0, 0, 0), ==,
                     0);
    stw_be_p(cdb + 7, SIZE / 512);

    data = guest_alloc(&x.alloc, SIZE);
    xhci_write_mem(&x, data, sent, SIZE);
    cdb[0] = 0x2a; /* WRITE(10) */
    g_assert_cmpuint(bot_command(&x, &b, cdb, false, data, SIZE, BYTES), ==,
                     0);
    data = guest_alloc(&x.alloc, SIZE);
    cdb[0] = 0x28; /* READ(10) */
    g_assert_cmpuint(bot_command(&x, &b, cdb, true, data, SIZE, BYTES), ==, 0);
    xhci_read_mem(&x, data, got, SIZE);
    g_assert_cmpint(memcmp(got, sent, SIZE), ==, 0);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    xhci_test_end(&x);
    unlink(disk);
}

/*
 * A ring that leads nowhere, or a TD that never ends, runs nothing and holds
 * the controller up for no one: it takes commands, and the endpoint runs once
 * the guest puts a TD there.
 */
static void test_xhci_endless_ring(void)
{
    static const struct {
        const char *what;
        struct {
            unsigned int type, to; /* a Link TRB's: a TRB of the ring */
            uint32_t flags;
        } trbs[2];
    } cases[] = {
        { "a link to itself", { { TR_LINK, 0 } } },
        { "two links", { { TR_LINK, 1 }, { TR_LINK, 0 } } },
        { "a TD into a link to itself",
          { { TR_NORMAL, 0, TRB_TR_CH }, { TR_LINK, 1, TRB_TR_CH } } },
        { "a TD into itself",
          { { TR_NORMAL, 0, TRB_TR_CH }, { TR_LINK, 0, TRB_TR_CH } } },
    };
    static const uint8_t test_unit_ready[10] = { 0x00 };
    uint8_t cbw[BOT_CBW_BYTES];
    uint32_t status;
    XHCITest x;
    Bot b;
    int i, j;

    if (!xhci_test_supported("usb-storage")) {
        return;
    }

    bot_fill_cbw(cbw, test_unit_ready, 0, false);
    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        g_test_message("%s", cases[i].what);
        bot_start(&x, &b, "null-co://");
        qtest_memwrite(x.qts, b.block, cbw, sizeof(cbw));
        for (j = ARRAY_SIZE(cases[i].trbs) - 1; j >= 0; j--) {
            bool link = cases[i].trbs[j].type == TR_LINK;

            if (!cases[i].trbs[j].type) {
                continue;
            }
            xhci_write_trb(&x, b.out.ring + 16 * j,
                           link ? b.out.ring + 16 * cases[i].trbs[j].to :
                                  b.block,
                           link ? 0 : sizeof(cbw),
                           TRB_TYPE(cases[i].trbs[j].type) |
                           cases[i].trbs[j].flags | TRB_C);
        }
        xhci_writel(&x, x.doorbell + 4 * x.slot, BOT_EPID_OUT);
        g_assert_false(xhci_next_event(&x, NULL, NULL));
        g_assert_cmphex(xhci_readl(&x, x.oper + XHCI_USBSTS) &
                        (USBSTS_HCH | USBSTS_HCE), ==, 0);
        xhci_command(&x, 0, TRB_TYPE(CR_NOOP));

        xhci_write_trb(&x, b.out.ring, b.block, sizeof(cbw),
                       TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, BOT_EPID_OUT);
        xhci_wait_event(&x);
        xhci_transfer_event(&x, &status);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
        xhci_test_end(&x);
    }
}

#ifdef CONFIG_LINUX
/*
 * A passed-through device's bulk transfers, against fake-libusb.c: what the
 * host is given of a transfer larger than it can hold, and what the guest
 * hears of it.
 */
#define HOST_TRB_BYTES  (64 * KiB)

static char *fake_dir;

static char *fake_path(const char *name)
{
    return g_build_filename(fake_dir, name, NULL);
}

/* The bulk transfers, and the cancels, the device was asked for */
static char *fake_log(void)
{
    g_autofree char *file = fake_path("log");
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;
    GString *bulk = g_string_new("");
    int i;

    g_file_get_contents(file, &text, NULL, NULL);
    lines = g_strsplit(text ?: "", "\n", -1);
    for (i = 0; lines[i]; i++) {
        if (g_str_has_prefix(lines[i], "bulk") ||
            g_str_has_prefix(lines[i], "wrong") ||
            g_str_has_prefix(lines[i], "cancel")) {
            g_string_append_printf(bulk, "%s\n", lines[i]);
        }
    }
    return g_string_free(bulk, false);
}

static void fake_await(const char *want)
{
    int64_t end = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    for (;;) {
        g_autofree char *text = fake_log();

        if (!strcmp(text, want)) {
            return;
        }
        if (g_get_monotonic_time() > end) {
            g_assert_cmpstr(text, ==, want);
        }
        g_usleep(1000);
    }
}

/* As fake-libusb.c has it */
static uint8_t fake_byte(uint64_t n)
{
    return n ^ n >> 8 ^ n >> 16;
}

/* Start with the device, whose endpoints the file `name`'s line describes. */
static bool host_start(XHCITest *x, const char *name, const char *line)
{
    g_autofree char *file = NULL;
    g_autofree char *log = NULL;

    if (!g_getenv("QTEST_FAKE_LIBUSB")) {
        g_test_skip("no stand-in for libusb");
        return false;
    }
    if (!xhci_test_supported("usb-host")) {
        return false;
    }
    if (!fake_dir) {
        fake_dir = g_dir_make_tmp("usb-hcd-xhci-test-XXXXXX", NULL);
        g_assert(fake_dir);
        g_setenv("FAKE_LIBUSB_DIR", fake_dir, true);
    }
    file = fake_path(name);
    log = fake_path("log");
    g_assert(g_file_set_contents(file, line, -1, NULL));
    unlink(log);

    g_setenv("LD_PRELOAD", g_getenv("QTEST_FAKE_LIBUSB"), true);
    xhci_test_start(x, "-device usb-host,id=dev,hostbus=250,hostaddr=120,"
                       "guest-resets-all=on");
    g_unsetenv("LD_PRELOAD");
    return true;
}

static void host_end(XHCITest *x, const char *name)
{
    g_autofree char *file = fake_path(name);
    g_autofree char *log = fake_path("log");

    xhci_test_end(x);
    unlink(file);
    unlink(log);
}

typedef struct HostBulk {
    XHCITest x;
    XHCIRingEnd ring;
    unsigned int epid;
    uint64_t data, first;
    uint32_t size;
} HostBulk;

/* Start with the device, and queue its transfer without the doorbell. */
static bool host_bulk_start(HostBulk *h, const char *bulk, bool in,
                            uint32_t size)
{
    if (!host_start(&h->x, "bulk", bulk)) {
        return false;
    }
    h->epid = in ? 3 : 4;
    h->size = size;
    h->ring = (XHCIRingEnd) {
        xhci_configure_ep(&h->x, h->epid,
                          in ? EP_TYPE_BULK_IN : EP_TYPE_BULK_OUT, 0, 64)
    };
    h->data = guest_alloc(&h->x.alloc, size);
    if (!in) {
        g_autofree uint8_t *sent = g_malloc(size);
        uint32_t i;

        for (i = 0; i < size; i++) {
            sent[i] = fake_byte(i);
        }
        xhci_write_mem(&h->x, h->data, sent, size);
    }
    return true;
}

static void host_bulk_run(HostBulk *h)
{
    xhci_writel(&h->x, h->x.doorbell + 4 * h->x.slot, h->epid);
}

/* The transfer's next event: its completion code, and the bytes it tells of */
static unsigned int host_bulk_event(HostBulk *h, uint32_t *moved)
{
    uint32_t status, i;
    uint64_t trb;

    xhci_wait_event(&h->x);
    trb = xhci_transfer_event(&h->x, &status);
    i = (h->first - trb) / 32;
    g_assert_cmpuint(i, <, DIV_ROUND_UP(h->size, HOST_TRB_BYTES));
    *moved = MIN((i + 1) * HOST_TRB_BYTES, h->size) - TRB_GET_PARAM(status);
    return TRB_GET_CCODE(status);
}

static void host_bulk_end(HostBulk *h)
{
    host_end(&h->x, "bulk");
}

#define MOVES_ALL "99999999999 short 0"

static void test_xhci_host_long_transfers(void)
{
    static const struct {
        const char *what;
        bool in;
        uint32_t size;
        const char *bulk;
        const char *want;
        unsigned int ccode;
        uint32_t moved;
    } cases[] = {
        { "more than usbfs holds, in", true, 28 * MiB + 100,
          "16777216 " MOVES_ALL,
          "bulk 81 4194304\nbulk 81 4194304\nbulk 81 4194304\n"
          "bulk 81 4194304\nbulk 81 4194304\nbulk 81 4194304\n"
          "bulk 81 4194304\nbulk 81 100\n",
          CC_SUCCESS, 28 * MiB + 100 },
        { "more than usbfs holds, out", false, 28 * MiB + 100,
          "16777216 " MOVES_ALL,
          "bulk 02 4194304\nbulk 02 4194304\nbulk 02 4194304\n"
          "bulk 02 4194304\nbulk 02 4194304\nbulk 02 4194304\n"
          "bulk 02 4194304\nbulk 02 100\n",
          CC_SUCCESS, 28 * MiB + 100 },
        { "a piece's bytes: nothing follows it", false, 4 * MiB,
          "16777216 " MOVES_ALL, "bulk 02 4194304\n", CC_SUCCESS, 4 * MiB },
        { "a short packet in the second piece", true, 28 * MiB,
          "16777216 6291466 short 0",
          "bulk 81 4194304\nbulk 81 4194304\n",
          CC_SHORT_PACKET, 6 * MiB + 10 },
        { "a stall in the second piece, in", true, 28 * MiB,
          "16777216 6291466 stall 0",
          "bulk 81 4194304\nbulk 81 4194304\n",
          CC_STALL_ERROR, 6 * MiB + 10 },
        { "a stall in the second piece, out", false, 28 * MiB,
          "16777216 6291466 stall 0",
          "bulk 02 4194304\nbulk 02 4194304\n",
          CC_STALL_ERROR, 6 * MiB + 10 },
        { "a host with less memory", true, 3 * MiB,
          "1048576 " MOVES_ALL,
          "bulk 81 3145728 refused\nbulk 81 1572864 refused\n"
          "bulk 81 786432\nbulk 81 786432\nbulk 81 786432\nbulk 81 786432\n",
          CC_SUCCESS, 3 * MiB },
        { "a host with none", true, 256, "0 " MOVES_ALL,
          "bulk 81 256 refused\nbulk 81 128 refused\nbulk 81 64 refused\n",
          CC_USB_TRANSACTION_ERROR, 0 },
        { "bursts of three packets", true, 9 * MiB,
          "16777216 99999999999 short 2",
          "bulk 81 4194240\nbulk 81 4194240\nbulk 81 1048704\n",
          CC_SUCCESS, 9 * MiB },
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autofree char *text = NULL;
        uint32_t moved, at;
        HostBulk h;

        g_test_message("%s", cases[i].what);
        if (!host_bulk_start(&h, cases[i].bulk, cases[i].in, cases[i].size)) {
            return;
        }
        h.first = xhci_queue_long_td(&h.x, &h.ring, h.data, h.size,
                                     HOST_TRB_BYTES);
        host_bulk_run(&h);
        g_assert_cmpuint(host_bulk_event(&h, &moved), ==, cases[i].ccode);
        g_assert_cmpuint(moved, ==, cases[i].moved);
        if (cases[i].ccode == CC_SHORT_PACKET) {
            /* the TD's last TRB asks for an event too */
            g_assert_cmpuint(host_bulk_event(&h, &moved), ==,
                             CC_SHORT_PACKET);
        }
        g_assert_false(xhci_next_event(&h.x, NULL, NULL));
        text = fake_log();
        g_assert_cmpstr(text, ==, cases[i].want);

        /* the bytes on both sides of each piece's end, and the last ones */
        for (at = 4 * MiB; cases[i].in && cases[i].moved; at += 4 * MiB) {
            uint32_t end = MIN(at + 128, cases[i].moved);
            uint8_t got[256];
            uint32_t j;

            qtest_memread(h.x.qts, h.data + end - sizeof(got), got,
                          sizeof(got));
            for (j = 0; j < sizeof(got); j++) {
                g_assert_cmphex(got[j], ==, fake_byte(end - sizeof(got) + j));
            }
            if (end == cases[i].moved) {
                break;
            }
        }
        host_bulk_end(&h);
    }
}

/* What the guest queued behind a transfer goes after its last piece. */
static void test_xhci_host_long_transfer_order(void)
{
    uint32_t moved;
    HostBulk h;

    if (!host_bulk_start(&h, "16777216 " MOVES_ALL, false, 5 * MiB + 100)) {
        return;
    }
    h.first = xhci_queue_long_td(&h.x, &h.ring, h.data, 5 * MiB,
                                 HOST_TRB_BYTES);
    xhci_write_trb(&h.x, h.ring.ring + 16 * h.ring.trb, h.data + 5 * MiB, 100,
                   TRB_TYPE(TR_NORMAL) | TRB_TR_IOC | TRB_C);
    host_bulk_run(&h);
    g_assert_cmpuint(host_bulk_event(&h, &moved), ==, CC_SUCCESS);
    g_assert_cmpuint(moved, ==, 5 * MiB);
    xhci_wait_event(&h.x);
    g_assert_cmphex(xhci_transfer_event(&h.x, NULL), ==,
                    h.ring.ring + 16 * h.ring.trb);
    fake_await("bulk 02 4194304\nbulk 02 1048576\nbulk 02 100\n");
    host_bulk_end(&h);
}

#define TWO_PIECES "bulk 81 4194304\nbulk 81 4194304\n"

/* The guest stops the endpoint, or the device leaves, in the second piece. */
static void test_xhci_host_long_transfer_cancel(void)
{
    uint32_t status, control, moved;
    int unplug;
    HostBulk h;

    for (unplug = 0; unplug < 2; unplug++) {
        if (!host_bulk_start(&h, "16777216 6291456 silent 0", true,
                             28 * MiB)) {
            return;
        }
        h.first = xhci_queue_long_td(&h.x, &h.ring, h.data, h.size,
                                     HOST_TRB_BYTES);
        host_bulk_run(&h);
        fake_await(TWO_PIECES);
        if (unplug) {
            qtest_qmp_device_del(h.x.qts, "dev");
        } else {
            xhci_post_command(&h.x, TRB_TYPE(CR_STOP_ENDPOINT) |
                                    (h.epid << 16) | (h.x.slot << 24));
            g_assert_cmpuint(host_bulk_event(&h, &moved), ==, CC_STOPPED);
            g_assert_cmpuint(moved, ==, 4 * MiB);
            g_assert_true(xhci_next_event(&h.x, &status, &control));
            g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_COMMAND_COMPLETE);
            g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
        }
        fake_await(TWO_PIECES "cancel\n");
        host_bulk_end(&h);
    }
}

/*
 * The guest resets the device just as a piece has moved: the transfer ends
 * there, and none of it goes to the device after its reset.
 */
static void test_xhci_host_long_transfer_reset(void)
{
    uint32_t moved;
    HostBulk h;

    if (!host_bulk_start(&h, "16777216 6291456 reset 0", true, 28 * MiB)) {
        return;
    }
    h.first = xhci_queue_long_td(&h.x, &h.ring, h.data, h.size,
                                 HOST_TRB_BYTES);
    host_bulk_run(&h);
    fake_await(TWO_PIECES);
    xhci_writel(&h.x, h.x.oper + XHCI_PORTSC(h.x.port),
                PORTSC_PP | PORTSC_PR);
    /* the port's change bit stands since its first reset: no event tells */
    g_assert_cmpuint(host_bulk_event(&h, &moved), ==,
                     CC_USB_TRANSACTION_ERROR);
    g_assert_cmpuint(moved, ==, 8 * MiB);
    fake_await(TWO_PIECES);
    host_bulk_end(&h);
}

/*
 * Go on until QEMU looks for transfers that are done from `min` to `max` times
 * in 100 ms. What a call on the device has begun ends in the host's time, not
 * the guest's, so not each 100 ms count.
 */
static void await_polls(XHCITest *x, unsigned int min, unsigned int max)
{
    int64_t end = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    g_autofree char *file = fake_path("log");
    unsigned int n;

    do {
        g_autofree char *text = NULL;
        const char *at;

        g_assert_cmpint(g_get_monotonic_time(), <, end);
        unlink(file);
        qtest_clock_step(x->qts, 100 * MS);
        g_file_get_contents(file, &text, NULL, NULL);
        for (n = 0, at = text; at && (at = strstr(at, "poll\n")); at++) {
            n++;
        }
    } while (n < min || n > max);
}

/*
 * A control request with no data. It goes to the device after the calls made
 * on it before, the reset of its port among them.
 */
static void host_control(XHCITest *x, BtControl *c, const uint8_t setup[8])
{
    int64_t end = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    uint32_t status;

    xhci_write_trb(x, c->ring + 16 * c->trb++, ldq_le_p(setup), 8,
                   TRB_TYPE(TR_SETUP) | TRB_TR_IDT | TRB_C);
    xhci_write_trb(x, c->ring + 16 * c->trb++, 0, 0, TRB_TYPE(TR_STATUS) |
                   TRB_TR_DIR_IN | TRB_TR_IOC | TRB_C);
    xhci_writel(x, x->doorbell + 4 * x->slot, 1);
    while (!(qtest_readl(x->qts, x->event_ring + 16 * x->event_idx + 12) &
             TRB_C)) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        qtest_clock_step(x->qts, MS);
        g_usleep(1000);
    }
    xhci_transfer_event(x, &status);
    g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
}

/* Start with the device, its alternate setting 1 set. */
static bool host_iso_start(XHCITest *x, BtControl *c, uint64_t *ring,
                           const char *iso)
{
    static const uint8_t set_interface[8] = { 0x01, 11, 1, 0, 0, 0, 0, 0 };

    if (!host_start(x, "iso", iso)) {
        return false;
    }
    *c = (BtControl) { qtest_readq(x->qts, x->dev_ctx + 0x28) & ~0xfull };
    host_control(x, c, set_interface);
    *ring = xhci_configure_ep(x, 3, EP_TYPE_ISOCH_IN, 3, 64);
    return true;
}

static void host_iso_queue(XHCITest *x, uint64_t trb)
{
    xhci_write_trb(x, trb, xhci_alloc_page(x), 64, TRB_TYPE(TR_ISOCH) |
                   TRB_TR_SIA | TRB_TR_IOC | TRB_C);
    xhci_writel(x, x->doorbell + 4 * x->slot, 3);
}

/*
 * Where libusb has no file descriptors, QEMU looks for a device's
 * isochronous transfers each millisecond while there are any, as for others,
 * and each second once there are none. It looked each second for them alone,
 * while what it holds of a high speed stream lasts 16 ms.
 */
static void test_xhci_host_iso_polled(void)
{
    uint32_t status;
    uint64_t ring;
    BtControl c;
    XHCITest x;
    int i;

    if (!host_iso_start(&x, &c, &ring, "1000000 now")) {
        return;
    }
    await_polls(&x, 0, 1);
    for (i = 0; i < 4; i++) {
        host_iso_queue(&x, ring + 16 * i);
        qtest_clock_step(x.qts, 3 * MS);
        g_assert_cmphex(xhci_transfer_event(&x, &status), ==, ring + 16 * i);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_SUCCESS);
        g_assert_cmpuint(TRB_GET_PARAM(status), ==, 0);
        /* the ring is empty again */
        g_assert_true(xhci_next_event(&x, &status, NULL));
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_RING_OVERRUN);
    }
    await_polls(&x, 0, 1);
    host_end(&x, "iso");
}

/*
 * It stops looking each millisecond as well after transfers whose stream the
 * guest has ended before they are done, and after those of a device that is
 * gone, of which no more is heard.
 */
static void test_xhci_host_iso_polled_end(void)
{
    static const uint8_t set_interface[8] = { 0x01, 11, 0, 0, 0, 0, 0, 0 };
    uint64_t ring;
    BtControl c;
    XHCITest x;
    int gone;

    for (gone = 0; gone < 2; gone++) {
        g_autofree char *let_go = NULL;

        if (!host_iso_start(&x, &c, &ring, gone ? "2 held" : "999999 held")) {
            return;
        }
        let_go = fake_path("let-go");
        host_iso_queue(&x, ring);
        if (!gone) {
            await_polls(&x, 90, 110);
            host_control(&x, &c, set_interface);
            g_assert(g_file_set_contents(let_go, "", -1, NULL));
        }
        await_polls(&x, 0, 1);
        unlink(let_go);
        host_end(&x, "iso");
    }
}

/* How often a line is in the log */
static unsigned int fake_count(const char *line)
{
    g_autofree char *file = fake_path("log");
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;
    unsigned int n = 0;

    g_file_get_contents(file, &text, NULL, NULL);
    lines = g_strsplit(text ?: "", "\n", -1);
    for (int i = 0; lines[i]; i++) {
        n += !strcmp(lines[i], line);
    }
    return n;
}

/*
 * A device that is taken out while it records, or whose VM ends, is closed
 * only once each of its transfers is done: the stand-in for libusb ends QEMU
 * otherwise. They are canceled for that.
 */
static void test_xhci_host_iso_close(void)
{
    uint64_t ring;
    BtControl c;
    XHCITest x;
    int quit;

    for (quit = 0; quit < 2; quit++) {
        if (!host_iso_start(&x, &c, &ring, "1000000 held")) {
            return;
        }
        host_iso_queue(&x, ring);
        await_polls(&x, 90, 110);
        if (quit) {
            qtest_qmp_assert_success(x.qts, "{'execute': 'quit'}");
            qtest_wait_qemu(x.qts);
        } else {
            qtest_qmp_device_del(x.qts, "dev");
        }
        g_assert_cmpuint(fake_count("cancel"), >, 0);
        g_assert_cmpuint(fake_count("close"), ==, 1);
        host_end(&x, "iso");
    }
}

#define HOST_ADD "{'execute': 'device_add', 'arguments': {"          \
                 "'driver': 'usb-host', 'id': 'dev', "               \
                 "'hostbus': 250, 'hostaddr': 120}}"

/*
 * Transfers that don't end as they are canceled keep the device open, and QEMU
 * goes on without it. As the last one ends, the device is closed, and the
 * guest can have it again.
 */
static void test_xhci_host_iso_close_late(void)
{
    g_autofree char *let_go = NULL;
    uint64_t ring;
    BtControl c;
    XHCITest x;
    QDict *answer;

    if (!host_iso_start(&x, &c, &ring, "1000000 stuck")) {
        return;
    }
    host_iso_queue(&x, ring);
    await_polls(&x, 90, 110);
    qtest_qmp_device_del(x.qts, "dev");
    g_assert_cmpuint(fake_count("cancel"), >, 0);
    await_polls(&x, 0, 1);
    g_assert_cmpuint(fake_count("close"), ==, 0);
    answer = qtest_qmp(x.qts, HOST_ADD);
    g_assert_true(qdict_haskey(answer, "error"));
    qobject_unref(answer);

    let_go = fake_path("let-go");
    g_assert(g_file_set_contents(let_go, "", -1, NULL));
    qtest_clock_step(x.qts, 1100 * MS);
    qtest_qmp_assert_success(x.qts, "{'execute': 'query-status'}");
    g_assert_cmpuint(fake_count("close"), ==, 1);
    qtest_qmp_assert_success(x.qts, HOST_ADD);
    unlink(let_go);
    host_end(&x, "iso");
}

/* The same for a transfer that the guest waits for: it hears of it at once. */
static void test_xhci_host_bulk_close_late(void)
{
    int64_t end = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    g_autofree char *let_go = NULL;
    HostBulk h;

    if (!host_bulk_start(&h, "16777216 6291456 stuck 0", true, 28 * MiB)) {
        return;
    }
    h.first = xhci_queue_long_td(&h.x, &h.ring, h.data, h.size,
                                 HOST_TRB_BYTES);
    host_bulk_run(&h);
    fake_await(TWO_PIECES);
    qtest_qmp_device_del(h.x.qts, "dev");
    fake_await(TWO_PIECES "cancel\n");
    qtest_qmp_assert_success(h.x.qts, "{'execute': 'stop'}");
    qtest_qmp_assert_success(h.x.qts, "{'execute': 'cont'}");
    g_assert_cmpuint(fake_count("close"), ==, 0);

    let_go = fake_path("let-go");
    g_assert(g_file_set_contents(let_go, "", -1, NULL));
    qtest_qmp_assert_success(h.x.qts, "{'execute': 'stop'}");
    qtest_qmp_assert_success(h.x.qts, "{'execute': 'cont'}");
    while (!fake_count("close")) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
    unlink(let_go);
    qtest_qmp_assert_success(h.x.qts, HOST_ADD);
    host_bulk_end(&h);
}

/*
 * The packets of a transfer out lie back to back where their lengths differ,
 * as those of a sound stream at 44.1 kHz do: 5 or 6 frames each. Each was put
 * where it would be were all as long as the first.
 */
static void test_xhci_host_iso_uneven(void)
{
    g_autofree char *file = NULL;
    g_autofree char *text = NULL;
    uint64_t ring, data, offset = 0;
    const char *at;
    BtControl c;
    XHCITest x;
    int i;

    if (!host_iso_start(&x, &c, &ring, "1000000 fast")) {
        return;
    }
    ring = xhci_configure_ep(&x, 4, EP_TYPE_ISOCH_OUT, 0, 64);
    data = xhci_alloc_page(&x);
    /* nine transfers of eight packets: the first goes once eight are there */
    for (i = 0; i < 73; i++) {
        uint32_t size = i % 8 % 3 ? 48 : 40;
        uint8_t packet[48];

        for (int j = 0; j < size; j++) {
            packet[j] = fake_byte(offset + j);
        }
        g_assert_cmpuint((i + 1) * 48, <, 4096);
        qtest_memwrite(x.qts, data + 48 * i, packet, size);
        xhci_write_trb(&x, ring + 16 * i, data + 48 * i, size,
                       TRB_TYPE(TR_ISOCH) | TRB_TR_SIA | TRB_TR_IOC | TRB_C);
        offset += size;
    }
    xhci_writel(&x, x.doorbell + 4 * x.slot, 4);
    qtest_clock_step(x.qts, 100 * XHCI_MICROFRAME_NS);
    file = fake_path("log");
    g_assert_true(g_file_get_contents(file, &text, NULL, NULL));
    at = strstr(text, "iso ");
    g_assert_nonnull(at);
    g_assert_null(strstr(text, "wrong byte"));
    for (i = 0; at; i++, at = strstr(at + 1, "iso ")) {
        g_assert_true(g_str_has_prefix(at, "iso 02 8 360\n"));
    }
    g_assert_cmpint(i, ==, 9);
    host_end(&x, "iso");
}
#endif

/* The next event is a wrap's, and the only one. */
static void xhci_one_wrap_event(XHCITest *x)
{
    uint32_t control;

    g_assert_true(xhci_next_event(x, NULL, &control));
    g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_MFINDEX_WRAP);
    g_assert_false(xhci_next_event(x, NULL, NULL));
}

/*
 * macOS numbers a frame by MFINDEX and the wrap events it has had. An index
 * past the wrap must not be there to read before the wrap's event is: also
 * where the guest asked for the events, and got the last, amid a microframe,
 * after a load, and where the main loop is late. The timers of a stopped
 * machine don't run while its clock is stepped, which makes them late.
 */
static void test_xhci_mfindex_wrap(void)
{
    enum { AGAIN, LOADED, LATE, LATER, CASES };
    const int64_t wrap = 0x4000 * (int64_t)XHCI_MICROFRAME_NS;
    const int64_t amid = XHCI_MICROFRAME_NS / 2;
    int64_t now, late;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }
    xhci_test_start(&x, "-device usb-kbd");

    xhci_writel(&x, x.oper + XHCI_USBCMD, 0);
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS);
    qtest_clock_step(x.qts, amid);
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS | USBCMD_EWE);
    qtest_clock_step(x.qts, wrap - amid - 1);
    for (i = AGAIN; i < CASES; i++) {
        g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==, 0x3fff);
        g_assert_false(xhci_next_event(&x, NULL, NULL));
        qtest_clock_step(x.qts, 1);
        g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==, 0);
        xhci_one_wrap_event(&x);

        now = qtest_clock_step(x.qts, amid);
        switch (i) {
        case AGAIN:
            xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS | USBCMD_EWE);
            break;
        case LOADED:
            xhci_save_and_load(&x, "-device usb-kbd");
            qtest_clock_set(x.qts, now);
            break;
        case LATE:
        case LATER:
            late = (i == LATE ? 7 : 40) * XHCI_MICROFRAME_NS;
            qtest_qmp_assert_success(x.qts, "{ 'execute': 'stop' }");
            qtest_clock_step(x.qts, wrap - amid + late);
            g_assert_false(xhci_next_event(&x, NULL, NULL));
            /* below 16 for a millisecond, and then what it would be */
            g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                             i == LATE ? 7 : 8);
            xhci_one_wrap_event(&x);
            qtest_qmp_assert_success(x.qts, "{ 'execute': 'cont' }");
            qtest_clock_step(x.qts, 7 * XHCI_MICROFRAME_NS);
            g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                             i == LATE ? 14 : 15);
            qtest_clock_step(x.qts, XHCI_MICROFRAME_NS);
            g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                             i == LATE ? 15 : 48);
            /* the next wrap is where it would have been too */
            qtest_clock_step(x.qts,
                             wrap - late - 8 * XHCI_MICROFRAME_NS - 1);
            continue;
        }
        qtest_clock_step(x.qts, wrap - amid - 1);
    }

    /* none for a guest that didn't ask */
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS);
    qtest_clock_step(x.qts, 2 * wrap);
    g_assert_false(xhci_next_event(&x, NULL, NULL));

    xhci_test_end(&x);
}

/*
 * A TD for a frame past a wrap is run at that frame, or at once if the frame
 * has gone, when the main loop is 5 ms late for the wrap's event: neither those
 * 5 ms later nor in the next window, two seconds on.
 */
static void test_xhci_isoch_late_wrap(void)
{
    const int64_t late = 40 * XHCI_MICROFRAME_NS;
    static const unsigned int frames[] = { 10, 2 };
    uint32_t mfindex, status, control;
    uint64_t ring;
    XHCITest x;
    int i;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(frames); i++) {
        xhci_test_start(&x, "-audiodev none,id=snd0 "
                            "-device usb-audio,audiodev=snd0");
        ring = xhci_configure_ep(&x, 2, EP_TYPE_ISOCH_OUT, 0, 64);
        xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS | USBCMD_EWE);

        /* to 2 frames before the wrap */
        mfindex = xhci_readl(&x, x.runtime + XHCI_MFINDEX);
        qtest_clock_step(x.qts, (0x4000 - 16 - mfindex) * XHCI_MICROFRAME_NS);
        xhci_write_trb(&x, ring, xhci_alloc_page(&x), 64,
                       TRB_TYPE(TR_ISOCH) | TRB_TR_FRAMEID(frames[i]) |
                       TRB_TR_IOC | TRB_C);
        xhci_writel(&x, x.doorbell + 4 * x.slot, 2);
        g_assert_false(xhci_next_event(&x, NULL, NULL));

        qtest_qmp_assert_success(x.qts, "{ 'execute': 'stop' }");
        qtest_clock_step(x.qts, 16 * XHCI_MICROFRAME_NS + late);
        g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==, 8);
        xhci_one_wrap_event(&x);
        qtest_qmp_assert_success(x.qts, "{ 'execute': 'cont' }");
        if (frames[i] == 10) {
            qtest_clock_step(x.qts, 39 * XHCI_MICROFRAME_NS);
            g_assert_false(xhci_next_event(&x, NULL, NULL));
        }
        qtest_clock_step(x.qts, XHCI_MICROFRAME_NS);

        /* usb-audio stalls the TD: its streaming interface is not enabled */
        g_assert_true(xhci_next_event(&x, &status, &control));
        g_assert_cmpuint(TRB_GET_TYPE(control), ==, ER_TRANSFER);
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_STALL_ERROR);

        xhci_test_end(&x);
    }
}

/*
 * MFINDEX, which a vCPU reads without the big lock: it counts microframes
 * whether the controller runs or not, 14 bits of them, from 0 at a run and at
 * a reset, and a write changes nothing. What is beside it reads as before.
 */
static void test_xhci_mfindex(void)
{
    uint32_t before;
    XHCITest x;

    if (!xhci_test_supported("usb-kbd")) {
        return;
    }
    xhci_test_start(&x, "-device usb-kbd");

    before = xhci_readl(&x, x.runtime + XHCI_MFINDEX);
    qtest_clock_step(x.qts, 100 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                     (before + 100) & 0x3fff);
    xhci_writel(&x, x.runtime + XHCI_MFINDEX, 0x1234);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                     (before + 100) & 0x3fff);
    qtest_clock_step(x.qts, 0x4000 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                     (before + 100) & 0x3fff);

    /* 64 bits at once, over the end of the register's own region */
    g_assert_cmphex(qpci_io_readq(x.hc.dev, x.hc.bar,
                                  x.runtime + XHCI_MFINDEX), ==,
                    (before + 100) & 0x3fff);
    g_assert_cmphex(xhci_readl(&x, x.runtime + XHCI_ERSTSZ), ==, 1);

    /* stopped, and in a reset */
    xhci_writel(&x, x.oper + XHCI_USBCMD, 0);
    g_assert_true(xhci_readl(&x, x.oper + XHCI_USBSTS) & USBSTS_HCH);
    qtest_clock_step(x.qts, 10 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==,
                     (before + 110) & 0x3fff);
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_HCRST);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==, 0);
    qtest_clock_step(x.qts, 7 * XHCI_MICROFRAME_NS);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==, 7);
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS);
    g_assert_cmpuint(xhci_readl(&x, x.runtime + XHCI_MFINDEX), ==, 0);

    xhci_test_end(&x);
}

/*
 * A firmware whose one vCPU reads MFINDEX for good. Where an index is below the
 * last, it looks for the next wrap's event in the event ring.
 */
static const uint8_t mfindex_reader[] = {
    0xfa, /* cli */
    0x2e, 0x66, 0x0f, 0x01, 0x16, 0x4f, 0x00, /* lgdtl %cs:gdtr */
    0x0f, 0x20, 0xc0, /* mov %cr0, %eax */
    0x0c, 0x01, /* or $1, %al */
    0x0f, 0x22, 0xc0, /* mov %eax, %cr0 */
    0x66, 0xea, 0x18, 0x00, 0x0f, 0x00, 0x08, 0x00, /* ljmpl $8, $flat */
    0xb8, 0x10, 0x00, 0x00, 0x00, /* flat: mov $16, %eax */
    0x8e, 0xd8, /* mov %eax, %ds */
    0xbf, 0x00, 0x80, 0x00, 0x00, /* mov $words, %edi */
    0x8b, 0x37, /* mov (%edi), %esi */
    0x8b, 0x5f, 0x04, /* mov 4(%edi), %ebx */
    0x31, 0xd2, /* xor %edx, %edx */
    0x8b, 0x06, /* next: mov (%esi), %eax */
    0xff, 0x47, 0x08, /* incl 8(%edi) */
    0x3b, 0x47, 0x14, /* cmp 20(%edi), %eax */
    0x76, 0x03, /* jbe 1f */
    0x89, 0x47, 0x14, /* mov %eax, 20(%edi) */
    0x39, 0xd0, /* 1: cmp %edx, %eax */
    0x73, 0x0f, /* jae 3f */
    0xf6, 0x43, 0x0c, 0x01, /* testb $TRB_C, 12(%ebx) */
    0x75, 0x03, /* jnz 2f */
    0xff, 0x47, 0x10, /* incl 16(%edi) */
    0xff, 0x47, 0x0c, /* 2: incl 12(%edi) */
    0x83, 0xc3, 0x10, /* add $16, %ebx */
    0x89, 0xc2, /* 3: mov %eax, %edx */
    0xeb, 0xdc, /* jmp next */
    0x17, 0x00, /* gdtr: .word 23 */
    0x58, 0x00, 0x0f, 0x00, /* .long gdt */
    0x0f, 0x1f, 0x00,
    /*
     * gdt: none, code, data. Both are marked as accessed: a CPU under KVM
     * would try for good to mark them in the ROM.
     */
    0, 0, 0, 0, 0, 0, 0, 0,
    0xff, 0xff, 0, 0, 0, 0x9b, 0xcf, 0,
    0xff, 0xff, 0, 0, 0, 0x93, 0xcf, 0,
};

#define READER_WORDS    0x8000
#define READER_MFINDEX  (READER_WORDS + 0)
#define READER_EVENT    (READER_WORDS + 4)
#define READER_READS    (READER_WORDS + 8)
#define READER_WRAPS    (READER_WORDS + 12)
#define READER_NO_EVENT (READER_WORDS + 16)
#define READER_LARGEST  (READER_WORDS + 20)

/* The machine of xhci_test_init(), stopped, with that firmware. */
static bool xhci_reader_init(XHCITest *x)
{
    g_autofree uint8_t *rom = g_malloc0(64 * KiB);
    g_autofree char *path = NULL, *args = NULL;
    static const uint8_t reset[] = { 0xea, 0, 0, 0, 0xf0 }; /* ljmp */
    int fd;

    if (!xhci_test_supported("usb-kbd")) {
        return false;
    }
    if (!qtest_has_accel("tcg") && !qtest_has_accel("kvm")) {
        g_test_skip("No accelerator that runs a vCPU");
        return false;
    }
    memcpy(rom, mfindex_reader, sizeof(mfindex_reader));
    memcpy(rom + 64 * KiB - 16, reset, sizeof(reset));
    fd = g_file_open_tmp("qtest-xhci.XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);

    args = g_strdup_printf("-device usb-kbd -accel kvm -accel tcg -S -bios %s",
                           path);
    xhci_test_init(x, args);
    unlink(path);
    qtest_memset(x->qts, READER_WORDS, 0, 24);
    qtest_writel(x->qts, READER_MFINDEX,
                 x->hc.bar.addr + x->runtime + XHCI_MFINDEX);
    qtest_writel(x->qts, READER_EVENT, x->event_ring + 16 * x->event_idx);
    return true;
}

/*
 * A vCPU that reads MFINDEX without the big lock, and more often than the main
 * loop looks at its timers, sees no wrap before the wrap's event: also where
 * the machine is stopped and goes on all the while.
 */
static void test_xhci_mfindex_wrap_vcpu(void)
{
    XHCITest x;
    int i;

    if (!xhci_reader_init(&x)) {
        return;
    }
    xhci_writel(&x, x.oper + XHCI_USBCMD, 0);
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS | USBCMD_EWE);
    for (i = 0; qtest_readl(x.qts, READER_WRAPS) < 3; i++) {
        g_assert_cmpint(i, <, 60 * 1000);
        qtest_qmp_assert_success(x.qts, "{ 'execute': 'cont' }");
        g_usleep(1000);
        if (i % 2) {
            qtest_qmp_assert_success(x.qts, "{ 'execute': 'stop' }");
        }
    }
    g_assert_cmpuint(qtest_readl(x.qts, READER_NO_EVENT), ==, 0);
    g_assert_cmpuint(qtest_readl(x.qts, READER_LARGEST), ==, 0x3fff);
    g_test_message("%u reads", qtest_readl(x.qts, READER_READS));

    xhci_test_end(&x);
}

/*
 * The controller is reset and run again, 5000 times, while a vCPU reads
 * MFINDEX. Each time it counts from 0, so no read gives a second or more: one
 * that took the time the count began for later than the present would.
 */
static void test_xhci_mfindex_reset_vcpu(void)
{
    XHCITest x;
    int64_t start;
    int i;

    if (!xhci_reader_init(&x)) {
        return;
    }
    xhci_writel(&x, x.oper + XHCI_USBCMD, 0);
    xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS | USBCMD_EWE);
    qtest_qmp_assert_success(x.qts, "{ 'execute': 'cont' }");
    start = g_get_monotonic_time();
    for (i = 0; i < 5000; i++) {
        xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_HCRST);
        xhci_writel(&x, x.oper + XHCI_USBCMD, USBCMD_RS | USBCMD_EWE);
        if (g_get_monotonic_time() - start > 900 * 1000) {
            break; /* a host this late would count a second by itself */
        }
        start = g_get_monotonic_time();
    }
    qtest_qmp_assert_success(x.qts, "{ 'execute': 'stop' }");
    g_assert_cmpuint(qtest_readl(x.qts, READER_READS), >, 0);
    if (i == 5000) {
        g_assert_cmpuint(qtest_readl(x.qts, READER_LARGEST), <, 0x2000);
    }

    xhci_test_end(&x);
}

#ifdef CONFIG_LINUX
static bool write_proc(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == strlen(text);

    if (fd >= 0) {
        close(fd);
    }
    return ok;
}

/*
 * An empty /run of the tests' own, in namespaces for the user and the mounts,
 * which take no privilege.  No test then reaches a service of the host's
 * there, and a test can stand in for one.  A host that allows no such
 * namespaces keeps its /run.  The kernel gives one to a process of a single
 * thread alone, so this runs before the constructor that starts RCU's.
 */
static void __attribute__((constructor(101))) own_run(void)
{
    g_autofree char *uid = g_strdup_printf("%u %u 1", getuid(), getuid());
    g_autofree char *gid = g_strdup_printf("%u %u 1", getgid(), getgid());

    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) < 0 ||
        !write_proc("/proc/self/setgroups", "deny") ||
        !write_proc("/proc/self/uid_map", uid) ||
        !write_proc("/proc/self/gid_map", gid) ||
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0 ||
        mount("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, NULL) < 0) {
        g_printerr("# The tests have no /run of their own: %s\n",
                   strerror(errno));
    }
}
#endif

/* usb-audio's stream: 1 ms of 48 kHz stereo of 16 bits a frame */
#define SOUND_FRAMES 48
#define SOUND_BYTES  (4 * SOUND_FRAMES)
/* what each part of it plays, a level to tell apart from the silence */
#define SOUND_LEVEL  16000

typedef struct UsbSound {
    BtControl c;
    uint64_t ring, data;
    unsigned int trb;
} UsbSound;

static char *sound_file(void)
{
    char *path = NULL;
    int fd = g_file_open_tmp("qtest-sound.XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    return path;
}

/* The device on a backend that writes what it plays to `path` */
static char *sound_args(const char *path)
{
    return g_strdup_printf("-audiodev wav,id=wav,path=%s,out.frequency=48000 "
                           "-device usb-audio,bus=xhci.0,audiodev=wav", path);
}

/* Start with the device, configured and its stereo stream set */
static void sound_start(XHCITest *x, UsbSound *u, const char *path)
{
    static const uint8_t configure[8] = { 0x00, 9, 1 };
    static const uint8_t stream[8] = { 0x01, 11, 1, 0, 1 };
    g_autofree char *args = sound_args(path);
    g_autofree int16_t *pcm = g_new(int16_t, SOUND_BYTES / 2);
    int i;

    xhci_test_start(x, args);
    *u = (UsbSound) {
        .c.ring = qtest_readq(x->qts, x->dev_ctx + 0x28) & ~0xfull,
        .data = xhci_alloc_page(x),
    };
    bt_control(x, &u->c, configure, NULL, 0);
    bt_control(x, &u->c, stream, NULL, 0);
    u->ring = xhci_configure_ep(x, 2, EP_TYPE_ISOCH_OUT, 3, SOUND_BYTES);
    for (i = 0; i < SOUND_BYTES / 2; i++) {
        stw_le_p(&pcm[i], SOUND_LEVEL);
    }
    qtest_memwrite(x->qts, u->data, pcm, SOUND_BYTES);
}

/* Play `ms` of the level, and then nothing until the device has played it. */
static void sound_play(XHCITest *x, UsbSound *u, unsigned int ms)
{
    uint32_t status;
    int i;

    for (i = 0; i < ms; i++) {
        g_assert_cmpuint(u->trb, <, 4096 / 16);
        xhci_write_trb(x, u->ring + 16 * u->trb++, u->data, SOUND_BYTES,
                       TRB_TYPE(TR_ISOCH) | TRB_TR_SIA | TRB_C);
    }
    xhci_writel(x, x->doorbell + 4 * x->slot, 2);
    for (i = 0; i < ms + 60; i++) {
        qtest_clock_step(x->qts, MS);
    }
    while (xhci_next_event(x, &status, NULL)) {
        g_assert_cmpuint(TRB_GET_CCODE(status), ==, CC_RING_UNDERRUN);
    }
}

/* SET_CUR of the volume of both channels, `volume` in 1/256 dB */
static void sound_set_volume(XHCITest *x, UsbSound *u, int volume)
{
    uint8_t data[2];
    int channel;

    stw_le_p(data, volume);
    for (channel = 1; channel <= 2; channel++) {
        const uint8_t setup[8] = { 0x21, 0x01, channel, 2, 0, 2, 2, 0 };

        bt_control(x, &u->c, setup, data, 2);
    }
}

/* GET_CUR, GET_MIN, GET_MAX or GET_RES of a channel's volume */
static int sound_get_volume(XHCITest *x, UsbSound *u, uint8_t request,
                            unsigned int channel)
{
    const uint8_t setup[8] = { 0xa1, request, channel, 2, 0, 2, 2, 0 };
    uint8_t data[2];

    g_assert_cmpuint(xhci_control_in(x, &u->c, setup, data, 64), ==, 2);
    return ldsw_le_p(data);
}

/*
 * The levels a file of the backend's holds one after another, each for 5 ms
 * at least, its silence left out. Removes the file.
 */
static unsigned int sound_levels(const char *path, int *level, unsigned int n)
{
    g_autofree char *file = NULL;
    unsigned int found = 0, run = 0;
    int last = 0;
    size_t len, i;

    g_assert_true(g_file_get_contents(path, &file, &len, NULL));
    unlink(path);
    for (i = 44; i + 4 <= len; i += 4) {
        int v = ldsw_le_p(file + i);

        run = v == last ? run + 1 : 1;
        last = v;
        if (run == 5 * SOUND_FRAMES && v) {
            g_assert_cmpuint(found, <, n);
            level[found++] = v;
        }
    }
    return found;
}

/*
 * usb-audio plays its samples by the decibels the guest sets: 6.02 dB down is
 * half of them, and 0 dB, the most there is, all. It took the number for a
 * linear scale, so 60 dB down played half as well. The least is silence, and
 * the guest reads back what it set.
 */
static void test_xhci_usb_audio_volume(void)
{
    static const int decibels[] = { 0, -6, -12, -24, -36, -47, -48, -3 };
    int level[ARRAY_SIZE(decibels)], least, most, i, n = 0;
    g_autofree char *path = NULL;
    unsigned int found;
    UsbSound u;
    XHCITest x;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }
    path = sound_file();
    sound_start(&x, &u, path);
    least = sound_get_volume(&x, &u, 0x82, 1);
    most = sound_get_volume(&x, &u, 0x83, 1);
    g_assert_cmpint(least, ==, -48 * 256);
    g_assert_cmpint(most, ==, 0);
    g_assert_cmpint(sound_get_volume(&x, &u, 0x84, 1), >, 0);
    g_assert_cmpint(sound_get_volume(&x, &u, 0x81, 1), ==, most);
    for (i = 0; i < ARRAY_SIZE(decibels); i++) {
        sound_set_volume(&x, &u, decibels[i] * 256);
        g_assert_cmpint(sound_get_volume(&x, &u, 0x81, 2), ==,
                        decibels[i] * 256);
        sound_play(&x, &u, 20);
    }
    xhci_test_end(&x);
    found = sound_levels(path, level, ARRAY_SIZE(level));
    for (i = 0; i < ARRAY_SIZE(decibels); i++) {
        double want = SOUND_LEVEL * pow(10, decibels[i] / 20.0);

        if (decibels[i] * 256 == least) {
            continue;
        }
        g_assert_cmpint(n, <, found);
        /* a volume is one of 255 steps */
        g_assert_cmpfloat(fabs(level[n++] - want), <=,
                          SOUND_LEVEL / 255.0 / 2 + 2);
    }
    g_assert_cmpint(n, ==, found);
}

/*
 * usb-audio plays on after a save and a load: at the volume the guest had set,
 * and with its stream still the one the guest chose, which it can end. It
 * could not be saved at all.
 */
static void test_xhci_usb_audio_save(void)
{
    static const uint8_t get_interface[8] = { 0x81, 10, 0, 0, 1, 0, 1 };
    static const uint8_t get_config[8] = { 0x80, 8, 0, 0, 0, 0, 1 };
    static const uint8_t end[8] = { 0x01, 11, 0, 0, 1 };
    const int want = lround(SOUND_LEVEL * pow(10, -12 / 20.0));
    g_autofree char *args = NULL;
    char *path[2];
    uint8_t got[1];
    int level[2], i;
    UsbSound u;
    XHCITest x;

    if (!xhci_test_supported("usb-audio")) {
        return;
    }
    path[0] = sound_file();
    path[1] = sound_file();
    sound_start(&x, &u, path[0]);
    sound_set_volume(&x, &u, -12 * 256);
    sound_play(&x, &u, 20);
    args = sound_args(path[1]);
    xhci_save_and_load(&x, args);
    sound_play(&x, &u, 20);
    g_assert_cmpint(sound_get_volume(&x, &u, 0x81, 1), ==, -12 * 256);
    g_assert_cmpuint(xhci_control_in(&x, &u.c, get_config, got, 64), ==, 1);
    g_assert_cmpuint(got[0], ==, 1);
    g_assert_cmpuint(xhci_control_in(&x, &u.c, get_interface, got, 64), ==, 1);
    g_assert_cmpuint(got[0], ==, 1);
    bt_control(&x, &u.c, end, NULL, 0);
    xhci_test_end(&x);
    for (i = 0; i < 2; i++) {
        g_assert_cmpuint(sound_levels(path[i], level, ARRAY_SIZE(level)), ==,
                         1);
        g_assert_cmpfloat(abs(level[0] - want), <=, SOUND_LEVEL / 255.0);
        g_free(path[i]);
    }
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/xhci/pci/hotplug", test_xhci_hotplug);
    qtest_add_func("/xhci/pci/unplug/finalize", test_xhci_unplug_finalize);
    if (qtest_has_device("usb-uas")) {
        qtest_add_func("/xhci/pci/hotplug/usb-uas", test_usb_uas_hotplug);
    }
    if (qtest_has_device("usb-ccid")) {
        qtest_add_func("/xhci/pci/hotplug/usb-ccid", test_usb_ccid_hotplug);
    }
    qtest_add_func("/xhci/pci/address-device/dcbaa-read-error",
                   test_xhci_address_device_dcbaa_read_error);
    qtest_add_func("/xhci/pci/mfindex", test_xhci_mfindex);
    qtest_add_func("/xhci/pci/mfindex-wrap", test_xhci_mfindex_wrap);
    qtest_add_func("/xhci/pci/mfindex-wrap/vcpu", test_xhci_mfindex_wrap_vcpu);
    qtest_add_func("/xhci/pci/mfindex-reset/vcpu",
                   test_xhci_mfindex_reset_vcpu);
    qtest_add_func("/xhci/pci/isoch/mfindex-32bit",
                   test_xhci_isoch_mfindex_32bit);
    qtest_add_func("/xhci/pci/intr/mfindex-32bit",
                   test_xhci_intr_mfindex_32bit);
    qtest_add_func("/xhci/pci/isoch/ep-type-mismatch",
                   test_xhci_isoch_ep_type_mismatch);
    qtest_add_func("/xhci/pci/isoch/event-ring-full",
                   test_xhci_isoch_event_ring_full);
    qtest_add_func("/xhci/pci/isoch/underrun", test_xhci_isoch_underrun);
    qtest_add_func("/xhci/pci/isoch/halted", test_xhci_isoch_halted);
    qtest_add_func("/xhci/pci/isoch/late-frame-id",
                   test_xhci_isoch_late_frame_id);
    qtest_add_func("/xhci/pci/isoch/late-wrap", test_xhci_isoch_late_wrap);
    qtest_add_func("/xhci/pci/isoch/late-sia", test_xhci_isoch_late_sia);
    qtest_add_func("/xhci/pci/stopped-ep-wakeup",
                   test_xhci_stopped_ep_wakeup);
    qtest_add_func("/xhci/pci/stopped-ep-doorbell",
                   test_xhci_stopped_ep_doorbell);
    qtest_add_func("/xhci/pci/halted-keyboard", test_xhci_halted_keyboard);
    qtest_add_func("/xhci/pci/bei", test_xhci_bei);
    qtest_add_func("/xhci/pci/short-packet", test_xhci_short_packet);
    qtest_add_func("/xhci/pci/imod", test_xhci_imod);
    qtest_add_func("/xhci/pci/set-ltv", test_xhci_set_ltv);
    qtest_add_func("/xhci/pci/command-completion-fields",
                   test_xhci_command_completion_fields);
    qtest_add_func("/xhci/pci/tablet/events-between-reads",
                   test_xhci_tablet_events_between_reads);
    qtest_add_func("/xhci/pci/vmapple-tablet/events-between-reads",
                   test_xhci_vmapple_tablet_events_between_reads);
    qtest_add_func("/xhci/pci/vmapple-tablet/held-between-reads",
                   test_xhci_vmapple_tablet_held_between_reads);
    qtest_add_func("/xhci/pci/vmapple-tablet/stands-still",
                   test_xhci_vmapple_tablet_stands_still);
    qtest_add_func("/xhci/pci/vmapple-tablet/full",
                   test_xhci_vmapple_tablet_full);
    qtest_add_func("/xhci/pci/vmapple-tablet/full-scroll",
                   test_xhci_vmapple_tablet_full_scroll);
    qtest_add_func("/xhci/pci/vmapple-tablet/moves-at-once",
                   test_xhci_vmapple_tablet_moves_at_once);
    qtest_add_func("/xhci/pci/vmapple-tablet/held-move",
                   test_xhci_vmapple_tablet_held_move);
    qtest_add_data_func("/xhci/pci/vmapple-tablet/scroll-click/unread",
                        GINT_TO_POINTER(TABLET_UNREAD),
                        test_xhci_vmapple_tablet_scroll_click);
    qtest_add_data_func("/xhci/pci/vmapple-tablet/scroll-click/read-slowly",
                        GINT_TO_POINTER(TABLET_READ_SLOWLY),
                        test_xhci_vmapple_tablet_scroll_click);
    qtest_add_data_func("/xhci/pci/vmapple-tablet/scroll-click/far",
                        GINT_TO_POINTER(TABLET_FAR),
                        test_xhci_vmapple_tablet_scroll_click);
    qtest_add_func("/xhci/pci/kbd/report-descriptor",
                   test_xhci_kbd_report_descriptor);
    qtest_add_func("/xhci/pci/kbd/layout", test_xhci_kbd_layout);
    qtest_add_func("/xhci/pci/reims-bt", test_xhci_reims_bt);
    qtest_add_func("/xhci/pci/reims-bt/host-address",
                   test_xhci_reims_bt_host_address);
    qtest_add_func("/xhci/pci/reims-bt/long-transfers",
                   test_xhci_reims_bt_long_transfers);
#ifndef _WIN32
    qtest_add_func("/xhci/pci/reims-bt/data-after-events",
                   test_xhci_reims_bt_data_after_events);
    qtest_add_func("/xhci/pci/reims-bt/reset-ends-wait",
                   test_xhci_reims_bt_reset_ends_wait);
#endif

    qtest_add_func("/xhci/pci/usb-audio/volume", test_xhci_usb_audio_volume);
    qtest_add_func("/xhci/pci/usb-audio/save", test_xhci_usb_audio_save);
    qtest_add_func("/xhci/pci/long-td", test_xhci_long_td);
    qtest_add_func("/xhci/pci/endless-ring", test_xhci_endless_ring);
#ifdef CONFIG_LINUX
    qtest_add_func("/xhci/pci/usb-host/long-transfers",
                   test_xhci_host_long_transfers);
    qtest_add_func("/xhci/pci/usb-host/long-transfer-order",
                   test_xhci_host_long_transfer_order);
    qtest_add_func("/xhci/pci/usb-host/long-transfer-cancel",
                   test_xhci_host_long_transfer_cancel);
    qtest_add_func("/xhci/pci/usb-host/long-transfer-reset",
                   test_xhci_host_long_transfer_reset);
    qtest_add_func("/xhci/pci/usb-host/iso-polled", test_xhci_host_iso_polled);
    qtest_add_func("/xhci/pci/usb-host/iso-uneven", test_xhci_host_iso_uneven);
    qtest_add_func("/xhci/pci/usb-host/iso-polled-end",
                   test_xhci_host_iso_polled_end);
    qtest_add_func("/xhci/pci/usb-host/iso-close", test_xhci_host_iso_close);
    qtest_add_func("/xhci/pci/usb-host/iso-close-late",
                   test_xhci_host_iso_close_late);
    qtest_add_func("/xhci/pci/usb-host/bulk-close-late",
                   test_xhci_host_bulk_close_late);
#endif

    qtest_start("-device nec-usb-xhci,id=xhci"
                " -drive id=drive0,if=none,file=null-co://,"
                "file.read-zeroes=on,format=raw");
    ret = g_test_run();
    qtest_end();
#ifdef CONFIG_LINUX
    if (fake_dir) {
        g_rmdir(fake_dir);
    }
#endif

    return ret;
}
