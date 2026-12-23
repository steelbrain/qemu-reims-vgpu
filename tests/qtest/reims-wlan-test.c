/*
 * QTest testcase for reims-wlan, the guest's Wi-Fi on the host's
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The test plays the guest's driver on the wire of reims_wlan_wire.h, over
 * the library's made-up radio:
 *
 *  - the registers, and `running` following the start and the stop;
 *  - a description the device cannot take, an index no ring can hold, and
 *    bus mastering turned off, which all end the rings;
 *  - a scan and a join asked for on the request ring and answered on the
 *    event ring, with the interrupt the guest asked for;
 *  - frames to and from the netdev, over more slots than the rings have, and
 *    frames held back while the guest has no room;
 *  - a guest that means harm: an index of each ring ahead, behind or far off,
 *    a buffer with no memory behind it, a ring or a buffer in the device's own
 *    registers, a length past its slot, and a stop, a reset and the slot's
 *    power off in the middle of a transfer.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/sockets.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci_regs.h"
#include <reims_wlan_wire.h>

#define WLAN_ARGS "-M q35 -nodefaults -device '{\"driver\":\"reims-wlan\"," \
                  "\"id\":\"wlan\",\"addr\":\"1c.0\",%s" \
                  "\"mac\":\"02:11:22:33:44:55\",\"x-station\":" \
                  "\"net name=cafe channel=6;net name=lab channel=36\"}'"

/* The guest's memory: the description, a page a ring, and the buffers. */
#define CONFIG_AT 0x200000
#define RING_AT(r) (0x201000 + (r) * 0x1000)
#define BUFFER_AT(r, i) (0x210000 + (r) * 0x10000 + (i) * SLOT_SIZE)
#define MSI_AT 0x300000
#define MSI_DATA 0x4567
#define SLOTS 16
#define SLOT_SIZE 4096

typedef struct Guest {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
    int host; /* the other end of the netdev */
    /* The guest's own index of each ring. */
    uint32_t next[RWL_RINGS];
} Guest;

static uint32_t reg(Guest *g, uint32_t at)
{
    return qpci_io_readl(g->dev, g->bar, at);
}

static void set_reg(Guest *g, uint32_t at, uint32_t value)
{
    qpci_io_writel(g->dev, g->bar, at, value);
}

static bool guest_open(Guest *g)
{
    g_autofree char *device = NULL;
    g_autofree char *args = NULL;
    int sv[2] = { -1, -1 };

    memset(g, 0, sizeof(*g));
    if (!qtest_has_device("reims-wlan")) {
        g_test_skip("the device is not built");
        return false;
    }
#ifndef _WIN32
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    device = g_strdup_printf(WLAN_ARGS, "\"netdev\":\"n0\",");
    args = g_strdup_printf("-netdev socket,fd=%d,id=n0 %s", sv[1], device);
#else
    args = g_strdup_printf(WLAN_ARGS, "");
#endif
    g->host = sv[0];
    g->qts = qtest_init(args);
#ifndef _WIN32
    close(sv[1]);
#endif
    g->bus = qpci_new_pc(g->qts, NULL);
    g->dev = qpci_device_find(g->bus, QPCI_DEVFN(0x1c, 0));
    g_assert(g->dev);
    qpci_device_enable(g->dev);
    g->bar = qpci_iomap(g->dev, 0, NULL);
    qpci_msix_enable(g->dev);
    qpci_msix_set_entry(g->dev, 0, MSI_AT, MSI_DATA);
    qpci_msix_set_masked(g->dev, 0, false);
    return true;
}

static void guest_close(Guest *g)
{
    g_free(g->dev);
    qpci_free_pc(g->bus);
    qtest_quit(g->qts);
#ifndef _WIN32
    close(g->host);
#endif
}

static bool running(Guest *g)
{
    return qtest_qom_get_bool(g->qts, "/machine/peripheral/wlan", "running");
}

/* Describes the rings, each empty and asking for no wake-up. */
static void describe(Guest *g)
{
    int r, i;

    memset(g->next, 0, sizeof(g->next));
    qtest_writel(g->qts, CONFIG_AT, RWL_VERSION);
    qtest_writel(g->qts, CONFIG_AT + 4, RWL_RINGS);
    for (r = 0; r < RWL_RINGS; r++) {
        uint64_t at = CONFIG_AT + offsetof(RwlConfig, ring) +
                      r * sizeof(RwlRing);

        qtest_writeq(g->qts, at, RING_AT(r));
        qtest_writel(g->qts, at + 8, SLOTS);
        qtest_writel(g->qts, at + 12, SLOT_SIZE);
        qtest_memset(g->qts, RING_AT(r), 0, 0x1000);
        qtest_writel(g->qts, RING_AT(r) + offsetof(RwlRingState, space_at),
                     ~0u);
        qtest_writel(g->qts, RING_AT(r) + offsetof(RwlRingState, wake_at),
                     ~0u);
        for (i = 0; i < SLOTS; i++) {
            qtest_writeq(g->qts, RING_AT(r) + sizeof(RwlRingState) +
                         i * sizeof(RwlSlot), BUFFER_AT(r, i));
        }
    }
}

static uint32_t start(Guest *g)
{
    set_reg(g, RWL_REG_CONFIG_LO, CONFIG_AT);
    set_reg(g, RWL_REG_CONFIG_HI, 0);
    set_reg(g, RWL_REG_CONTROL, RWL_CONTROL_START);
    return reg(g, RWL_REG_STATUS);
}

static uint32_t index_of(Guest *g, uint32_t ring, size_t field)
{
    return qtest_readl(g->qts, RING_AT(ring) + field);
}

/* Waits until an index of the device's reaches `value`. */
static void await_index(Guest *g, uint32_t ring, size_t field, uint32_t value)
{
    gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

    while ((int32_t)(index_of(g, ring, field) - value) < 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_usleep(1000);
    }
}

/* Fills a slot of a ring of the guest's, which has room, and rings. */
static void put(Guest *g, uint32_t ring, const void *bytes, uint32_t len)
{
    uint32_t i = g->next[ring] % SLOTS;

    qtest_memwrite(g->qts, BUFFER_AT(ring, i), bytes, len);
    qtest_writel(g->qts, RING_AT(ring) + sizeof(RwlRingState) +
                 i * sizeof(RwlSlot) + offsetof(RwlSlot, length), len);
    g->next[ring]++;
    qtest_writel(g->qts, RING_AT(ring) + offsetof(RwlRingState, producer),
                 g->next[ring]);
    set_reg(g, RWL_REG_DOORBELL, 1u << ring);
}

/* Takes the next slot the device filled, and gives it back. */
static uint32_t take(Guest *g, uint32_t ring, void *bytes, uint32_t room)
{
    uint32_t i = g->next[ring] % SLOTS, len;

    await_index(g, ring, offsetof(RwlRingState, producer), g->next[ring] + 1);
    len = qtest_readl(g->qts, RING_AT(ring) + sizeof(RwlRingState) +
                      i * sizeof(RwlSlot) + offsetof(RwlSlot, length));
    g_assert_cmpint(len, <=, room);
    qtest_memread(g->qts, BUFFER_AT(ring, i), bytes, len);
    g->next[ring]++;
    qtest_writel(g->qts, RING_AT(ring) + offsetof(RwlRingState, consumer),
                 g->next[ring]);
    return len;
}

/* A request of whole words behind its header. */
static void request(Guest *g, uint32_t kind, uint32_t id, const void *body,
                    uint32_t size)
{
    uint8_t record[RWL_REQUEST_MAX] = { };

    stl_le_p(record, kind);
    stl_le_p(record + 4, sizeof(RwlHeader) + size);
    stl_le_p(record + 8, id);
    if (size) {
        memcpy(record + sizeof(RwlHeader), body, size);
    }
    put(g, RWL_RING_REQUEST, record, sizeof(RwlHeader) + size);
}

/* The next event, which is of `kind` and answers `id`. */
static uint32_t event(Guest *g, uint32_t kind, uint32_t id, uint8_t *record)
{
    uint32_t len = take(g, RWL_RING_EVENT, record, RWL_EVENT_MAX);

    g_assert_cmpint(ldl_le_p(record), ==, kind);
    g_assert_cmpint(ldl_le_p(record + 4), ==, len);
    g_assert_cmpint(ldl_le_p(record + 8), ==, id);
    return len;
}

static void test_registers(void)
{
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    g_assert_cmphex(qpci_config_readw(g.dev, PCI_VENDOR_ID), ==,
                    RWL_PCI_VENDOR_ID);
    g_assert_cmphex(qpci_config_readw(g.dev, PCI_DEVICE_ID), ==,
                    RWL_PCI_DEVICE_ID);
    g_assert_cmphex(reg(&g, RWL_REG_MAGIC), ==, RWL_MAGIC);
    g_assert_cmphex(reg(&g, RWL_REG_VERSION), ==, RWL_VERSION);
    g_assert_cmphex(reg(&g, RWL_REG_ADDRESS_LO), ==, 0x33221102);
    g_assert_cmphex(reg(&g, RWL_REG_ADDRESS_HI), ==, 0x5544);
    g_assert_cmpint(reg(&g, RWL_REG_STATUS), ==, RWL_STATUS_STOPPED);
    g_assert_false(running(&g));
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    g_assert_true(running(&g));
    /* A start of a running device starts it over. */
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    set_reg(&g, RWL_REG_CONTROL, RWL_CONTROL_STOP);
    g_assert_cmpint(reg(&g, RWL_REG_STATUS), ==, RWL_STATUS_STOPPED);
    g_assert_false(running(&g));
    guest_close(&g);
}

static void test_refusals(void)
{
    static const struct {
        uint32_t at;
        uint32_t value;
    } wrong[] = {
        { offsetof(RwlConfig, version), RWL_VERSION + 1 },
        { offsetof(RwlConfig, rings), RWL_RINGS - 1 },
        { offsetof(RwlConfig, ring), RING_AT(0) + 8 },
        /* Past the end of the guest's memory. */
        { offsetof(RwlConfig, ring) + 4, 0xffffffff },
        { offsetof(RwlConfig, ring) + 8, SLOTS + 1 },
        { offsetof(RwlConfig, ring) + 8, RWL_SLOTS_MIN / 2 },
        { offsetof(RwlConfig, ring) + 8, RWL_SLOTS_MAX * 2 },
        { offsetof(RwlConfig, ring) + 12, RWL_FRAME_MAX - 1 },
        { offsetof(RwlConfig, ring) + 12, RWL_SLOT_SIZE_MAX + 1 },
        { offsetof(RwlConfig, ring) + 3 * sizeof(RwlRing) + 12,
          RWL_EVENT_MAX - 1 },
    };
    gint64 until;
    size_t i;
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    for (i = 0; i < ARRAY_SIZE(wrong); i++) {
        describe(&g);
        qtest_writel(g.qts, CONFIG_AT + wrong[i].at, wrong[i].value);
        g_assert_cmpint(start(&g), ==, RWL_STATUS_REFUSED);
        g_assert_false(running(&g));
    }
    /* An index a slot past what the ring holds. */
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    qtest_writel(g.qts, MSI_AT, 0);
    qtest_writel(g.qts, RING_AT(RWL_RING_REQUEST) +
                 offsetof(RwlRingState, producer), SLOTS + 1);
    set_reg(&g, RWL_REG_DOORBELL, 1u << RWL_RING_REQUEST);
    until = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
    while (reg(&g, RWL_REG_STATUS) != RWL_STATUS_REFUSED) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(g.qts, MSI_AT), ==, MSI_DATA);
    /* It starts again, and stops with the guest's bus mastering. */
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    qpci_config_writew(g.dev, PCI_COMMAND, PCI_COMMAND_MEMORY);
    g_assert_cmpint(reg(&g, RWL_REG_STATUS), ==, RWL_STATUS_STOPPED);
    guest_close(&g);
}

static void await_status(Guest *g, uint32_t status)
{
    gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

    while (reg(g, RWL_REG_STATUS) != status) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_usleep(1000);
    }
}

/* Where a slot's address is, in the guest's memory. */
static uint64_t slot_address(int ring, int i)
{
    return RING_AT(ring) + sizeof(RwlRingState) + i * sizeof(RwlSlot);
}

/*
 * Each index the device reads, set to what no ring can hold: a slot too many,
 * a slot on the wrong side of the device's own, and half the numbers away.
 * Where the device fills, the guest's index is behind its own, so there a slot
 * too many is further behind, and the wrong side is ahead.
 */
static void test_indices(void)
{
    static const uint32_t filled[] = { SLOTS + 1, 0xffffffff, 0x80000000 };
    static const uint32_t freed[] = { -(SLOTS + 1), 1, 0x80000000 };
    size_t i;
    int r;
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    for (r = 0; r < RWL_RINGS; r++) {
        bool fills = r == RWL_RING_TRANSMIT || r == RWL_RING_REQUEST;
        const uint32_t *far = fills ? filled : freed;

        /* The device looks at this one as a frame comes: test_frames_harm. */
        if (r == RWL_RING_RECEIVE) {
            continue;
        }
        for (i = 0; i < ARRAY_SIZE(filled); i++) {
            g_test_message("ring %d, index 0x%x", r, far[i]);
            describe(&g);
            g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
            qtest_writel(g.qts, RING_AT(r) +
                         (fills ? offsetof(RwlRingState, producer) :
                                  offsetof(RwlRingState, consumer)), far[i]);
            set_reg(&g, RWL_REG_DOORBELL, 1u << r);
            await_status(&g, RWL_STATUS_REFUSED);
        }
    }
    guest_close(&g);
}

/* Addresses with no memory behind them, or with the device's own registers. */
static void test_addresses(void)
{
    uint8_t record[RWL_REQUEST_MAX] = { };
    uint64_t wrong[2], bar;
    size_t i;
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    bar = qpci_config_readl(g.dev, PCI_BASE_ADDRESS_0) & ~0xfull;
    wrong[0] = 0xffffffff00000000;
    wrong[1] = bar;
    stl_le_p(record, RWL_REQUEST_LEAVE);
    stl_le_p(record + 4, sizeof(RwlHeader));
    for (i = 0; i < ARRAY_SIZE(wrong); i++) {
        /* A ring there: refused at the start. */
        describe(&g);
        qtest_writeq(g.qts, CONFIG_AT + offsetof(RwlConfig, ring) +
                     RWL_RING_EVENT * sizeof(RwlRing), wrong[i]);
        g_assert_cmpint(start(&g), ==, RWL_STATUS_REFUSED);
        /* A buffer there: refused as it is read. */
        describe(&g);
        qtest_writeq(g.qts, slot_address(RWL_RING_REQUEST, 0), wrong[i]);
        g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
        put(&g, RWL_RING_REQUEST, record, sizeof(RwlHeader));
        await_status(&g, RWL_STATUS_REFUSED);
    }
    /* One whose end is past the last address: refused at the start. */
    describe(&g);
    qtest_writeq(g.qts, slot_address(RWL_RING_RECEIVE, SLOTS - 1),
                 UINT64_MAX - 8);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_REFUSED);
    /* An address changed after the start is not looked at. */
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    qtest_writeq(g.qts, slot_address(RWL_RING_REQUEST, 0), wrong[0]);
    put(&g, RWL_RING_REQUEST, record, sizeof(RwlHeader));
    await_index(&g, RWL_RING_REQUEST, offsetof(RwlRingState, consumer), 1);
    g_assert_cmpint(reg(&g, RWL_REG_STATUS), ==, RWL_STATUS_RUNNING);
    guest_close(&g);
}

static void test_requests(void)
{
    uint32_t on = cpu_to_le32(1);
    uint8_t scan[sizeof(RwlScan) - sizeof(RwlHeader)] = { };
    uint8_t join[sizeof(RwlJoin) - sizeof(RwlHeader)] = { };
    uint8_t record[RWL_EVENT_MAX];
    uint32_t len, id;
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    describe(&g);
    /* An interrupt at the first event. */
    qtest_writel(g.qts, RING_AT(RWL_RING_EVENT) +
                 offsetof(RwlRingState, wake_at), 0);
    qtest_writel(g.qts, MSI_AT, 0);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    request(&g, RWL_REQUEST_POWER, 0, &on, sizeof(on));
    /* More scans than either ring has slots. */
    for (id = 1; id <= SLOTS + 4; id++) {
        request(&g, RWL_REQUEST_SCAN, id, scan, sizeof(scan));
        len = event(&g, RWL_EVENT_NETWORK, id, record);
        g_assert_cmpint(len, >, sizeof(RwlNetworkEvent));
        g_assert_cmpmem(record + sizeof(RwlHeader), 4, "cafe", 4);
        event(&g, RWL_EVENT_NETWORK, id, record);
        event(&g, RWL_EVENT_SCAN_DONE, id, record);
        g_assert_cmpint(ldl_le_p(record + offsetof(RwlScanDone, count)), ==,
                        2);
    }
    g_assert_cmphex(qtest_readl(g.qts, MSI_AT), ==, MSI_DATA);
    await_index(&g, RWL_RING_REQUEST, offsetof(RwlRingState, consumer),
                g.next[RWL_RING_REQUEST]);
    /* A slot that states more than it holds, of no request's kind. */
    id = g.next[RWL_RING_REQUEST]++ % SLOTS;
    qtest_memset(g.qts, BUFFER_AT(RWL_RING_REQUEST, id), 0, SLOT_SIZE);
    qtest_writel(g.qts, slot_address(RWL_RING_REQUEST, id) +
                 offsetof(RwlSlot, length), 0xffffffff);
    qtest_writel(g.qts, RING_AT(RWL_RING_REQUEST) +
                 offsetof(RwlRingState, producer), g.next[RWL_RING_REQUEST]);
    set_reg(&g, RWL_REG_DOORBELL, 1u << RWL_RING_REQUEST);
    await_index(&g, RWL_RING_REQUEST, offsetof(RwlRingState, consumer),
                g.next[RWL_RING_REQUEST]);
    memcpy(join, "cafe", 4);
    join[offsetof(RwlJoin, ssid_length) - sizeof(RwlHeader)] = 4;
    request(&g, RWL_REQUEST_JOIN, 99, join, sizeof(join));
    event(&g, RWL_EVENT_LINK, 99, record);
    g_assert_cmpint(ldl_le_p(record + offsetof(RwlLink, up)), ==, 1);
    guest_close(&g);
}

#ifndef _WIN32
#define FRAME 100

/* The netdev's end: each frame behind its length. */
static void host_sends(Guest *g, uint8_t mark)
{
    uint8_t bytes[4 + FRAME];

    memset(bytes, mark, sizeof(bytes));
    stl_be_p(bytes, FRAME);
    g_assert_cmpint(send(g->host, bytes, sizeof(bytes), 0), ==,
                    sizeof(bytes));
}

static void host_gets(Guest *g, uint8_t mark)
{
    uint8_t bytes[4 + FRAME];

    g_assert_cmpint(recv(g->host, bytes, sizeof(bytes), MSG_WAITALL), ==,
                    sizeof(bytes));
    g_assert_cmpint(ldl_be_p(bytes), ==, FRAME);
    g_assert_cmpint(bytes[4], ==, mark);
    g_assert_cmpint(bytes[3 + FRAME], ==, mark);
}

static void test_frames(void)
{
    uint8_t frame[SLOT_SIZE];
    uint32_t i;
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    for (i = 0; i < 3 * SLOTS; i++) {
        memset(frame, i, FRAME);
        put(&g, RWL_RING_TRANSMIT, frame, FRAME);
        if (i == SLOTS) {
            /* Too short and too long: no frames, and not sent. */
            await_index(&g, RWL_RING_TRANSMIT,
                        offsetof(RwlRingState, consumer),
                        g.next[RWL_RING_TRANSMIT]);
            put(&g, RWL_RING_TRANSMIT, frame, RWL_FRAME_MIN - 1);
            put(&g, RWL_RING_TRANSMIT, frame, RWL_FRAME_MAX + 1);
            await_index(&g, RWL_RING_TRANSMIT,
                        offsetof(RwlRingState, consumer),
                        g.next[RWL_RING_TRANSMIT]);
        }
        host_gets(&g, i);
        host_sends(&g, 0x80 + i);
        g_assert_cmpint(take(&g, RWL_RING_RECEIVE, frame, sizeof(frame)), ==,
                        FRAME);
        g_assert_cmpint(frame[0], ==, 0x80 + i);
        g_assert_cmpint(frame[FRAME - 1], ==, 0x80 + i);
    }
    /* More than the guest has room for: the rest wait, in order. */
    for (i = 0; i < SLOTS + 5; i++) {
        host_sends(&g, i);
    }
    await_index(&g, RWL_RING_RECEIVE, offsetof(RwlRingState, producer),
                g.next[RWL_RING_RECEIVE] + SLOTS);
    for (i = 0; i < SLOTS + 5; i++) {
        take(&g, RWL_RING_RECEIVE, frame, sizeof(frame));
        g_assert_cmpint(frame[0], ==, i);
        set_reg(&g, RWL_REG_DOORBELL, 1u << RWL_RING_RECEIVE);
    }
    guest_close(&g);
}

/* Fills the receive ring, with frames held back behind it. */
static void fill_up(Guest *g, uint8_t mark)
{
    int i;

    for (i = 0; i < SLOTS + 5; i++) {
        host_sends(g, mark);
    }
    await_index(g, RWL_RING_RECEIVE, offsetof(RwlRingState, producer), SLOTS);
}

/* Frames pass again, and the first is one sent after the start. */
static void frames_pass(Guest *g, uint8_t mark)
{
    uint8_t frame[SLOT_SIZE];

    describe(g);
    g_assert_cmpint(start(g), ==, RWL_STATUS_RUNNING);
    memset(frame, mark, FRAME);
    put(g, RWL_RING_TRANSMIT, frame, FRAME);
    host_gets(g, mark);
    host_sends(g, mark);
    take(g, RWL_RING_RECEIVE, frame, sizeof(frame));
    g_assert_cmpint(frame[0], ==, mark);
}

static void test_frames_harm(void)
{
    uint8_t before[64], after[64];
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    /* The guest's index of the ring it receives on, ahead of the device's. */
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    qtest_writel(g.qts, RING_AT(RWL_RING_RECEIVE) +
                 offsetof(RwlRingState, consumer), 1);
    host_sends(&g, 1);
    await_status(&g, RWL_STATUS_REFUSED);
    /* A buffer to fill that is no memory. */
    describe(&g);
    qtest_writeq(g.qts, slot_address(RWL_RING_RECEIVE, 0), 0xffffffff00000000);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    host_sends(&g, 2);
    await_status(&g, RWL_STATUS_REFUSED);

    /* A stop with frames held back: they are dropped, and nothing written. */
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    fill_up(&g, 3);
    set_reg(&g, RWL_REG_CONTROL, RWL_CONTROL_STOP);
    qtest_memset(g.qts, BUFFER_AT(RWL_RING_RECEIVE, 0), 0xee, sizeof(before));
    memset(before, 0xee, sizeof(before));
    set_reg(&g, RWL_REG_DOORBELL, 0xf);
    g_usleep(100 * 1000);
    qtest_memread(g.qts, BUFFER_AT(RWL_RING_RECEIVE, 0), after, sizeof(after));
    g_assert_cmpmem(before, sizeof(before), after, sizeof(after));
    frames_pass(&g, 4);
    guest_close(&g);

    /* The machine's reset with frames held back. */
    g_assert_true(guest_open(&g));
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    fill_up(&g, 5);
    qtest_system_reset(g.qts);
    g_assert_false(running(&g));
    guest_close(&g);
}

/*
 * The guest turns the power of the device's slot off with frames held back
 * and a scan under way: the device goes, and QEMU goes on.
 */
static void test_slot_power_off(void)
{
    g_autofree char *args = NULL;
    uint32_t on = cpu_to_le32(1);
    uint8_t scan[sizeof(RwlScan) - sizeof(RwlHeader)] = { };
    QPCIDevice *port;
    uint8_t cap;
    Guest g = { };
    int sv[2];

    if (!qtest_has_device("reims-wlan")) {
        g_test_skip("the device is not built");
        return;
    }
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    args = g_strdup_printf("-M q35 -nodefaults "
                           "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
                           "support=off -device pcie-root-port,id=port,"
                           "addr=1c.0,slot=1,chassis=1 "
                           "-netdev socket,fd=%d,id=n0 -device '{\"driver\":"
                           "\"reims-wlan\",\"id\":\"wlan\",\"bus\":\"port\","
                           "\"netdev\":\"n0\",\"x-station\":"
                           "\"net name=cafe channel=6\"}'", sv[1]);
    g.qts = qtest_init(args);
    close(sv[1]);
    g.host = sv[0];
    g.bus = qpci_new_pc(g.qts, NULL);
    port = qpci_device_find(g.bus, QPCI_DEVFN(0x1c, 0));
    g_assert(port);
    /* Bus 1 behind the port, and a window for the device's registers. */
    qpci_device_enable(port);
    qpci_config_writeb(port, PCI_SECONDARY_BUS, 1);
    qpci_config_writeb(port, PCI_SUBORDINATE_BUS, 1);
    qpci_config_writew(port, PCI_MEMORY_BASE, 0xe000);
    qpci_config_writew(port, PCI_MEMORY_LIMIT, 0xe010);
    g.dev = qpci_device_find(g.bus, QPCI_DEVFN(1 << 5, 0));
    g_assert(g.dev);
    qpci_device_enable(g.dev);
    g.bar = qpci_iomap(g.dev, 0, NULL);
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    request(&g, RWL_REQUEST_POWER, 0, &on, sizeof(on));
    request(&g, RWL_REQUEST_SCAN, 1, scan, sizeof(scan));
    fill_up(&g, 6);

    cap = qpci_find_capability(port, PCI_CAP_ID_EXP, 0);
    g_assert_cmpint(cap, !=, 0);
    qpci_config_writew(port, cap + PCI_EXP_SLTCTL,
                       PCI_EXP_SLTCTL_PCC | PCI_EXP_SLTCTL_PWR_IND_OFF);
    /* The scan's answer comes now, to a device that is gone. */
    g_usleep(600 * 1000);
    g_assert_cmphex(qpci_config_readw(g.dev, PCI_VENDOR_ID), ==, 0xffff);
    g_free(port);
    guest_close(&g);
}
#endif

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-wlan/registers", test_registers);
    qtest_add_func("/reims-wlan/refusals", test_refusals);
    qtest_add_func("/reims-wlan/requests", test_requests);
    qtest_add_func("/reims-wlan/indices", test_indices);
    qtest_add_func("/reims-wlan/addresses", test_addresses);
#ifndef _WIN32
    qtest_add_func("/reims-wlan/frames", test_frames);
    qtest_add_func("/reims-wlan/frames-harm", test_frames_harm);
    qtest_add_func("/reims-wlan/slot-power-off", test_slot_power_off);
#endif
    return g_test_run();
}
