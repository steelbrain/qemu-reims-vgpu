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
 *    power off in the middle of a transfer, by the guest's own access and by
 *    the interrupt or the transfer itself, aimed at configuration space;
 *  - the wired card's link, down while macOS has the Wi-Fi link by the guest's
 *    word and for 5 s after it, up whatever else the guest was told, and back
 *    with every end of the device; and the wired card's address in place of
 *    the guest's own as a DHCP server sees it, with each frame that is to stay
 *    as it is;
 *  - a host with no NetworkManager, whose guest finds no network;
 *  - AWDL's side: not there without its property, started and stopped apart
 *    from the Wi-Fi's, its requests answered, its frames taken, and a harm to
 *    either side that leaves the other running.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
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
    /* What the ring helpers work: AWDL's side, or the Wi-Fi's. */
    bool awdl;
} Guest;

static uint32_t reg(Guest *g, uint32_t at)
{
    return qpci_io_readl(g->dev, g->bar, at);
}

static void set_reg(Guest *g, uint32_t at, uint32_t value)
{
    qpci_io_writel(g->dev, g->bar, at, value);
}

/* The VM, with the device as `wlan` at 1c.0, and its interrupt set up. */
static void guest_start(Guest *g, const char *args)
{
    g->qts = qtest_init(args);
    g->bus = qpci_new_pc(g->qts, NULL);
    g->dev = qpci_device_find(g->bus, QPCI_DEVFN(0x1c, 0));
    g_assert(g->dev);
    qpci_device_enable(g->dev);
    g->bar = qpci_iomap(g->dev, 0, NULL);
    qpci_msix_enable(g->dev);
    qpci_msix_set_entry(g->dev, 0, MSI_AT, MSI_DATA);
    qpci_msix_set_masked(g->dev, 0, false);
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
    guest_start(g, args);
#ifndef _WIN32
    close(sv[1]);
#endif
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

/* The machine starts again; the device's registers are mapped anew. */
static void guest_reset(Guest *g)
{
    qtest_system_reset(g->qts);
    g_free(g->dev);
    g->dev = qpci_device_find(g->bus, QPCI_DEVFN(0x1c, 0));
    g_assert(g->dev);
    qpci_device_enable(g->dev);
    g->bar = qpci_iomap(g->dev, 0, NULL);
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
    set_reg(g, g->awdl ? RWL_REG_AWDL_CONFIG_LO : RWL_REG_CONFIG_LO,
            CONFIG_AT);
    set_reg(g, g->awdl ? RWL_REG_AWDL_CONFIG_HI : RWL_REG_CONFIG_HI, 0);
    set_reg(g, g->awdl ? RWL_REG_AWDL_CONTROL : RWL_REG_CONTROL,
            RWL_CONTROL_START);
    return reg(g, g->awdl ? RWL_REG_AWDL_STATUS : RWL_REG_STATUS);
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
    set_reg(g, g->awdl ? RWL_REG_AWDL_DOORBELL : RWL_REG_DOORBELL, 1u << ring);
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

/*
 * The driver's word, once a boot: it is told with the device stopped, the
 * first one stays, whatever it is, and a reset of the machine clears it.
 */
static void test_driver(void)
{
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    g_assert_cmpint(reg(&g, RWL_REG_DRIVER), ==, 0);
    set_reg(&g, RWL_REG_DRIVER, 0);
    g_assert_cmpint(reg(&g, RWL_REG_DRIVER), ==, 0);
    set_reg(&g, RWL_REG_DRIVER, RWL_DRIVER_SAME_TYPES);
    set_reg(&g, RWL_REG_DRIVER, RWL_DRIVER_STARTS);
    set_reg(&g, RWL_REG_DRIVER, 0);
    g_assert_cmpint(reg(&g, RWL_REG_DRIVER), ==, RWL_DRIVER_SAME_TYPES);
    /* It has nothing to do with whether the device runs. */
    g_assert_cmpint(reg(&g, RWL_REG_STATUS), ==, RWL_STATUS_STOPPED);
    g_assert_false(running(&g));
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    set_reg(&g, RWL_REG_CONTROL, RWL_CONTROL_STOP);
    g_assert_cmpint(reg(&g, RWL_REG_DRIVER), ==, RWL_DRIVER_SAME_TYPES);

    guest_reset(&g);
    g_assert_cmpint(reg(&g, RWL_REG_DRIVER), ==, 0);
    /* A second reset with no word between, and a word the host does not know. */
    guest_reset(&g);
    g_assert_cmpint(reg(&g, RWL_REG_DRIVER), ==, 0);
    set_reg(&g, RWL_REG_DRIVER, 0xffffffff);
    g_assert_cmphex(reg(&g, RWL_REG_DRIVER), ==, 0xffffffff);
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

/* Where the configuration space of a function is, as memory. */
#define ECAM_AT 0xb0000000
#define CONFIG_SPACE_AT(bus, devfn) (ECAM_AT + ((bus) << 20) + ((devfn) << 12))

static void map_config_space(Guest *g)
{
    QPCIDevice *host = qpci_device_find(g->bus, QPCI_DEVFN(0, 0));

    g_assert(host);
    qpci_config_writel(host, 0x64, 0);
    qpci_config_writel(host, 0x60, ECAM_AT | 1);
    g_assert_cmphex(qtest_readl(g->qts, CONFIG_SPACE_AT(0, 0)), ==,
                    qpci_config_readl(host, 0));
    g_free(host);
}

/* Waits for a stop, by the property: the registers may be out of reach. */
static void await_stop(Guest *g)
{
    gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

    while (running(g)) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_usleep(1000);
    }
}

/*
 * The buffer of an event is the device's own configuration space, where the
 * event's number falls on the command register and turns bus mastering off:
 * the rings end inside the transfer, and the device leaves them as they are.
 */
static void test_event_to_config(void)
{
    uint8_t join[sizeof(RwlJoin) - sizeof(RwlHeader)] = { };
    uint32_t on = cpu_to_le32(1);
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    map_config_space(&g);
    describe(&g);
    qtest_writeq(g.qts, slot_address(RWL_RING_EVENT, 0),
                 CONFIG_SPACE_AT(0, QPCI_DEVFN(0x1c, 0)) + PCI_COMMAND -
                 offsetof(RwlHeader, id));
    qtest_writel(g.qts, slot_address(RWL_RING_EVENT, 0) +
                 offsetof(RwlSlot, length), 0x5a5a5a5a);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    request(&g, RWL_REQUEST_POWER, 0, &on, sizeof(on));
    memcpy(join, "none", 4);
    join[offsetof(RwlJoin, ssid_length) - sizeof(RwlHeader)] = 4;
    request(&g, RWL_REQUEST_JOIN, PCI_COMMAND_MEMORY, join, sizeof(join));
    await_stop(&g);
    g_assert_cmphex(qpci_config_readw(g.dev, PCI_COMMAND), ==,
                    PCI_COMMAND_MEMORY);
    g_assert_cmphex(qtest_readl(g.qts, slot_address(RWL_RING_EVENT, 0) +
                                offsetof(RwlSlot, length)), ==, 0x5a5a5a5a);
    g_assert_cmpint(index_of(&g, RWL_RING_EVENT,
                             offsetof(RwlRingState, producer)), ==, 0);
    guest_close(&g);
}

/*
 * Where the host gives no radio, the VM starts and its guest finds nothing.
 * On a host with a system bus the device would have the host's own Wi-Fi,
 * which no test touches.
 */
static void test_no_radio(void)
{
    uint32_t on = cpu_to_le32(1);
    uint8_t scan[sizeof(RwlScan) - sizeof(RwlHeader)] = { };
    uint8_t join[sizeof(RwlJoin) - sizeof(RwlHeader)] = { };
    uint8_t record[RWL_EVENT_MAX];
    Guest g = { .host = -1 };

    if (!qtest_has_device("reims-wlan")) {
        g_test_skip("the device is not built");
        return;
    }
    if (!access("/run/dbus/system_bus_socket", F_OK)) {
        g_test_skip("the host may have a NetworkManager");
        return;
    }
    guest_start(&g, "-M q35 -nodefaults -device reims-wlan,id=wlan,addr=1c.0,"
                    "radio=network-manager");
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    request(&g, RWL_REQUEST_POWER, 0, &on, sizeof(on));
    request(&g, RWL_REQUEST_SCAN, 1, scan, sizeof(scan));
    event(&g, RWL_EVENT_SCAN_DONE, 1, record);
    g_assert_cmpint(ldl_le_p(record + offsetof(RwlScanDone, count)), ==, 0);
    memcpy(join, "cafe", 4);
    join[offsetof(RwlJoin, ssid_length) - sizeof(RwlHeader)] = 4;
    request(&g, RWL_REQUEST_JOIN, 2, join, sizeof(join));
    event(&g, RWL_EVENT_JOIN_FAILED, 2, record);
    g_free(g.dev);
    qpci_free_pc(g.bus);
    qtest_quit(g.qts);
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

/* The VM with the device behind a root port at 1c.0, on bus 1. */
static bool guest_open_slot(Guest *g, QPCIDevice **port)
{
    g_autofree char *args = NULL;
    int sv[2];

    memset(g, 0, sizeof(*g));
    if (!qtest_has_device("reims-wlan")) {
        g_test_skip("the device is not built");
        return false;
    }
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    args = g_strdup_printf("-M q35 -nodefaults "
                           "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
                           "support=off -device pcie-root-port,id=rp1,"
                           "addr=1c.0,slot=1,chassis=1 "
                           "-netdev socket,fd=%d,id=n0 -device '{\"driver\":"
                           "\"reims-wlan\",\"id\":\"wlan\",\"bus\":\"rp1\","
                           "\"netdev\":\"n0\",\"x-station\":"
                           "\"net name=cafe channel=6\"}'", sv[1]);
    g->qts = qtest_init(args);
    close(sv[1]);
    g->host = sv[0];
    g->bus = qpci_new_pc(g->qts, NULL);
    *port = qpci_device_find(g->bus, QPCI_DEVFN(0x1c, 0));
    g_assert(*port);
    /* Bus 1 behind the port, and a window for the device's registers. */
    qpci_device_enable(*port);
    qpci_config_writeb(*port, PCI_SECONDARY_BUS, 1);
    qpci_config_writeb(*port, PCI_SUBORDINATE_BUS, 1);
    qpci_config_writew(*port, PCI_MEMORY_BASE, 0xe000);
    qpci_config_writew(*port, PCI_MEMORY_LIMIT, 0xe010);
    g->dev = qpci_device_find(g->bus, QPCI_DEVFN(1 << 5, 0));
    g_assert(g->dev);
    qpci_device_enable(g->dev);
    g->bar = qpci_iomap(g->dev, 0, NULL);
    return true;
}

/* Where the slot's control is in the port's configuration space. */
static uint8_t slot_control(QPCIDevice *port)
{
    uint8_t cap = qpci_find_capability(port, PCI_CAP_ID_EXP, 0);

    g_assert_cmpint(cap, !=, 0);
    return cap + PCI_EXP_SLTCTL;
}

/*
 * The guest turns the power of the device's slot off with frames held back
 * and a scan under way: the device goes, and QEMU goes on.
 */
static void test_slot_power_off(void)
{
    uint32_t on = cpu_to_le32(1);
    uint8_t scan[sizeof(RwlScan) - sizeof(RwlHeader)] = { };
    QPCIDevice *port;
    Guest g;

    if (!guest_open_slot(&g, &port)) {
        return;
    }
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    request(&g, RWL_REQUEST_POWER, 0, &on, sizeof(on));
    request(&g, RWL_REQUEST_SCAN, 1, scan, sizeof(scan));
    fill_up(&g, 6);

    qpci_config_writew(port, slot_control(port),
                       PCI_EXP_SLTCTL_PCC | PCI_EXP_SLTCTL_PWR_IND_OFF);
    /* The scan's answer comes now, to a device that is gone. */
    g_usleep(600 * 1000);
    g_assert_cmphex(qpci_config_readw(g.dev, PCI_VENDOR_ID), ==, 0xffff);
    g_free(port);
    guest_close(&g);
}

/*
 * The device's own interrupt turns that power off, as it says that a frame has
 * come: the device goes with the netdev's frame still in its hands.
 */
static void test_interrupt_powers_off(void)
{
    gint64 until;
    QPCIDevice *port;
    Guest g;

    if (!guest_open_slot(&g, &port)) {
        return;
    }
    map_config_space(&g);
    describe(&g);
    qtest_writel(g.qts, RING_AT(RWL_RING_RECEIVE) +
                 offsetof(RwlRingState, wake_at), 0);
    qpci_msix_enable(g.dev);
    qpci_msix_set_entry(g.dev, 0, CONFIG_SPACE_AT(0, QPCI_DEVFN(0x1c, 0)) +
                        slot_control(port),
                        PCI_EXP_SLTCTL_PCC | PCI_EXP_SLTCTL_PWR_IND_OFF);
    qpci_msix_set_masked(g.dev, 0, false);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    host_sends(&g, 1);
    host_sends(&g, 2);
    until = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
    while (qpci_config_readw(g.dev, PCI_VENDOR_ID) != 0xffff) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_usleep(1000);
    }
    /* The one frame was in the guest's memory first; the other never is. */
    g_assert_cmpint(index_of(&g, RWL_RING_RECEIVE,
                             offsetof(RwlRingState, producer)), ==, 1);
    host_sends(&g, 3);
    g_usleep(100 * 1000);
    g_assert_cmpint(index_of(&g, RWL_RING_RECEIVE,
                             offsetof(RwlRingState, producer)), ==, 1);
    g_free(port);
    guest_close(&g);
}

#ifdef CONFIG_SLIRP
/*
 * The device's own interrupt turns its bus mastering off between two frames.
 * A guest moves its index on meanwhile; here the netdev's answer to the first
 * frame does, as it is written over the ring's index before the interrupt: an
 * ARP reply, whose last bytes are the asker's own address, then zeros.
 */
static void test_interrupt_to_config(void)
{
    static const uint8_t ask[] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
        0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, 1,
        0x02, 0x11, 0x22, 0x33, 0x44, 0x55, 2, 0, 0, 0, /* index 2 */
        0, 0, 0, 0, 0, 0, 10, 0, 2, 2,
    };
    const uint64_t ring = RING_AT(RWL_RING_TRANSMIT);
    g_autofree char *device = NULL;
    g_autofree char *args = NULL;
    Guest g = { .host = -1 };

    if (!qtest_has_device("reims-wlan")) {
        g_test_skip("the device is not built");
        return;
    }
    device = g_strdup_printf(WLAN_ARGS, "\"netdev\":\"n0\",");
    args = g_strdup_printf("-netdev user,id=n0,restrict=on %s", device);
    guest_start(&g, args);
    map_config_space(&g);
    describe(&g);
    qtest_writeq(g.qts, slot_address(RWL_RING_RECEIVE, 0),
                 ring + offsetof(RwlRingState, producer) - 38);
    qpci_msix_set_entry(g.dev, 0, CONFIG_SPACE_AT(0, QPCI_DEVFN(0x1c, 0)) +
                        PCI_COMMAND, PCI_COMMAND_MEMORY);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    put(&g, RWL_RING_TRANSMIT, ask, sizeof(ask));
    await_stop(&g);
    g_assert_cmpint(reg(&g, RWL_REG_STATUS), ==, RWL_STATUS_STOPPED);
    /* The answer came, and then the interrupt after the first frame. */
    g_assert_cmpint(qtest_readl(g.qts, ring), ==, 2);
    g_assert_cmpint(qtest_readl(g.qts, ring +
                                offsetof(RwlRingState, consumer)), ==, 1);
    /*
     * The device asked for no doorbell past the first frame, in a ring that
     * had ended. It may have asked for that frame's own as it started.
     */
    g_assert_cmphex(qtest_readl(g.qts, ring +
                                offsetof(RwlRingState, wake_at)), !=, 1);
    /* And it starts again. */
    qpci_device_enable(g.dev);
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    g_free(g.dev);
    qpci_free_pc(g.bus);
    qtest_quit(g.qts);
}
#endif

/* The wired card's address, the one the guest gave itself, the server's. */
static const uint8_t wired_mac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
static const uint8_t own_mac[6] = { 0x5e, 0x01, 0xf0, 0x03, 0xff, 0x05 };
static const uint8_t server_mac[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

/* A DHCP message is 300 bytes with its options, its UDP header at 34. */
#define DHCP_FRAME (14 + 20 + 8 + 300)
#define DHCP_UDP 34

/* What the UDP checksum of a frame makes of it all: 0xffff where it holds. */
static uint16_t udp_sum(const uint8_t *frame, size_t len)
{
    uint32_t sum = 17 + (len - DHCP_UDP);
    size_t i;

    for (i = 26; i < len; i += 2) {
        sum += frame[i] << 8 | (i + 1 < len ? frame[i + 1] : 0);
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return sum;
}

/* A DHCP message to a port, for a client's address. */
static void dhcp(uint8_t *frame, uint16_t port, const uint8_t *to,
                 const uint8_t *from, const uint8_t *client)
{
    uint8_t *ip = frame + 14, *udp = frame + DHCP_UDP;

    memset(frame, 0, DHCP_FRAME);
    memcpy(frame, to, 6);
    memcpy(frame + 6, from, 6);
    stw_be_p(frame + 12, 0x0800);
    ip[0] = 0x45;
    stw_be_p(ip + 2, DHCP_FRAME - 14);
    ip[8] = 64;
    ip[9] = 17;
    memset(ip + 12, 0x0a, 8);
    stw_be_p(udp, port ^ 67 ^ 68);
    stw_be_p(udp + 2, port);
    stw_be_p(udp + 4, DHCP_FRAME - DHCP_UDP);
    udp[8] = port == 67 ? 1 : 2;
    udp[9] = 1;
    udp[10] = 6;
    memcpy(udp + 36, client, 6);
    memset(udp + 248, 0x5a, 60);
    stw_be_p(udp + 6, ~udp_sum(frame, DHCP_FRAME) & 0xffff);
    g_assert_cmphex(udp_sum(frame, DHCP_FRAME), ==, 0xffff);
}

/* Sends the guest's frame, and has it from the netdev's end. */
static void out(Guest *g, const uint8_t *frame, uint32_t len, uint8_t *got)
{
    uint8_t head[4];

    put(g, RWL_RING_TRANSMIT, frame, len);
    g_assert_cmpint(recv(g->host, head, 4, MSG_WAITALL), ==, 4);
    g_assert_cmpint(ldl_be_p(head), ==, len);
    g_assert_cmpint(recv(g->host, got, len, MSG_WAITALL), ==, len);
}

/* Sends a frame from the netdev's end, and has it as the guest does. */
static void in(Guest *g, const uint8_t *frame, uint32_t len, uint8_t *got)
{
    uint8_t head[4];

    stl_be_p(head, len);
    g_assert_cmpint(send(g->host, head, 4, 0), ==, 4);
    g_assert_cmpint(send(g->host, frame, len, 0), ==, len);
    g_assert_cmpint(take(g, RWL_RING_RECEIVE, got, SLOT_SIZE), ==, len);
}

/* The virtio-net card's own status: its link, as its driver reads it. */
static void await_wired(QPCIDevice *card, QPCIBar bar, bool up)
{
    gint64 until = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

    while ((qpci_io_readw(card, bar, 20 + 6) & 1) != up) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_usleep(1000);
    }
}

/* Whether that link stays as it is, over a time the device has to act in. */
static void stays_wired(QPCIDevice *card, QPCIBar bar, bool up)
{
    int i;

    for (i = 0; i < 50; i++) {
        g_assert_cmpint(qpci_io_readw(card, bar, 20 + 6) & 1, ==, up);
        g_usleep(1000);
    }
}

static void station(Guest *g, const char *commands)
{
    qtest_qmp_assert_success(g->qts,
        "{'execute': 'qom-set', 'arguments': {"
        " 'path': '/machine/peripheral/wlan', 'property': 'x-station',"
        " 'value': %s}}", commands);
}

/* Takes events until one of the link, which is up or not. */
static void await_link(Guest *g, bool up)
{
    uint8_t record[RWL_EVENT_MAX];

    do {
        take(g, RWL_RING_EVENT, record, sizeof(record));
    } while (ldl_le_p(record) != RWL_EVENT_LINK);
    g_assert_cmpint(ldl_le_p(record + offsetof(RwlLink, up)), ==, up);
}

/*
 * The guest's driver starts the device, whose wired card stays up while the
 * guest is told of the host's link, and goes down as macOS has it.
 */
static void online(Guest *g, QPCIDevice *card, QPCIBar bar)
{
    uint32_t on = cpu_to_le32(1);

    describe(g);
    g_assert_cmpint(start(g), ==, RWL_STATUS_RUNNING);
    await_wired(card, bar, true);
    request(g, RWL_REQUEST_POWER, 0, &on, sizeof(on));
    await_link(g, true);
    stays_wired(card, bar, true);
    set_reg(g, RWL_REG_LINK, 1);
    await_wired(card, bar, false);
}

static void test_wired(void)
{
    static const uint8_t everyone[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    g_autofree char *args = NULL;
    uint8_t frame[DHCP_FRAME], want[DHCP_FRAME], got[SLOT_SIZE];
    uint8_t join[sizeof(RwlJoin) - sizeof(RwlHeader)] = { };
    uint8_t record[RWL_EVENT_MAX];
    uint32_t on = cpu_to_le32(1), len;
    QPCIDevice *card;
    QPCIBar bar;
    int sv[2], i;
    Guest g = { };

    if (!qtest_has_device("reims-wlan") ||
        !qtest_has_device("virtio-net-pci")) {
        g_test_skip("a device is not built");
        return;
    }
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    args = g_strdup_printf(
        "-netdev socket,fd=%d,id=n0 -netdev hubport,id=lan0,hubid=0,netdev=n0 "
        "-netdev hubport,id=wired0,hubid=0 -netdev hubport,id=wifi0,hubid=0 "
        "-M q35 -nodefaults -device virtio-net-pci,id=wired,netdev=wired0,"
        "addr=5,disable-legacy=off,disable-modern=on,romfile=,"
        "mac=02:aa:bb:cc:dd:ee "
        "-device 'reims-wlan,id=wlan,addr=1c.0,netdev=wifi0,wired=wired0,"
        "mac=02:11:22:33:44:55,x-station=net name=cafe channel=6'", sv[1]);
    g.host = sv[0];
    guest_start(&g, args);
    close(sv[1]);
    card = qpci_device_find(g.bus, QPCI_DEVFN(5, 0));
    g_assert(card);
    qpci_device_enable(card);
    bar = qpci_iomap(card, 0, NULL);
    await_wired(card, bar, true);
    /* A device started, and its Wi-Fi on, take nothing from the wired card. */
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    request(&g, RWL_REQUEST_POWER, 0, &on, sizeof(on));
    stays_wired(card, bar, true);
    /* Nor does a link that macOS does not say it has, however long. */
    station(&g, "connect name=cafe");
    await_link(&g, true);
    qtest_clock_step(g.qts, 60000LL * SCALE_MS);
    stays_wired(card, bar, true);
    set_reg(&g, RWL_REG_LINK, 0);
    qtest_clock_step(g.qts, 60000LL * SCALE_MS);
    stays_wired(card, bar, true);
    /* The guest may ask for an address before it says so: as the wired card. */
    dhcp(frame, 67, everyone, own_mac, own_mac);
    dhcp(want, 67, everyone, own_mac, wired_mac);
    out(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, want, DHCP_FRAME);
    set_reg(&g, RWL_REG_LINK, 1);
    await_wired(card, bar, false);
    /* A link that is back within 5 s does not show on the wired card... */
    set_reg(&g, RWL_REG_LINK, 0);
    qtest_clock_step(g.qts, 4900LL * SCALE_MS);
    stays_wired(card, bar, false);
    set_reg(&g, RWL_REG_LINK, 1);
    qtest_clock_step(g.qts, 60000LL * SCALE_MS);
    stays_wired(card, bar, false);
    /* ...and the end of one that is not does, once macOS says so. */
    station(&g, "lose");
    await_link(&g, false);
    qtest_clock_step(g.qts, 60000LL * SCALE_MS);
    stays_wired(card, bar, false);
    set_reg(&g, RWL_REG_LINK, 0);
    qtest_clock_step(g.qts, 5100LL * SCALE_MS);
    await_wired(card, bar, true);
    /* A join by the guest's user, with no link of the host's before it. */
    memcpy(join, "cafe", 4);
    join[offsetof(RwlJoin, ssid_length) - sizeof(RwlHeader)] = 4;
    request(&g, RWL_REQUEST_JOIN, 7, join, sizeof(join));
    event(&g, RWL_EVENT_LINK, 7, record);
    g_assert_cmpint(ldl_le_p(record + offsetof(RwlLink, up)), ==, 1);
    stays_wired(card, bar, true);
    set_reg(&g, RWL_REG_LINK, 1);
    await_wired(card, bar, false);

    /* A request names the wired card, and is the same in all else. */
    dhcp(frame, 67, everyone, own_mac, own_mac);
    dhcp(want, 67, everyone, own_mac, wired_mac);
    out(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, want, DHCP_FRAME);
    /* An answer names the guest, whichever way it is sent. */
    dhcp(frame, 68, wired_mac, server_mac, wired_mac);
    dhcp(want, 68, own_mac, server_mac, own_mac);
    in(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, want, DHCP_FRAME);
    dhcp(frame, 68, everyone, server_mac, wired_mac);
    dhcp(want, 68, everyone, server_mac, own_mac);
    in(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, want, DHCP_FRAME);
    /* A checksum that was not taken stays so. */
    stw_be_p(frame + DHCP_UDP + 6, 0);
    stw_be_p(want + DHCP_UDP + 6, 0);
    in(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, want, DHCP_FRAME);
    /* Any frame for the wired address is the guest's, with the rest as is. */
    memset(frame, 0x77, FRAME);
    memcpy(frame, wired_mac, 6);
    memcpy(want, frame, FRAME);
    memcpy(want, own_mac, 6);
    in(&g, frame, FRAME, got);
    g_assert_cmpmem(got, FRAME, want, FRAME);

    /*
     * Requests that are none, each as long as it says or cut short: cut a
     * byte before the end of the client's address; with an IP header of the
     * most words, past what there is; with one too short to be one; a later
     * fragment; no UDP; another port; another client.
     */
    for (i = 0; i < 7; i++) {
        dhcp(frame, 67, everyone, own_mac, own_mac);
        len = DHCP_FRAME;
        switch (i) {
        case 0:
            len = DHCP_UDP + 36 + 5;
            break;
        case 1:
            frame[14] = 0x4f;
            len = DHCP_UDP + 36 + 6;
            break;
        case 2:
            frame[14] = 0x44;
            break;
        case 3:
            frame[21] = 1;
            break;
        case 4:
            frame[23] = 6;
            break;
        case 5:
            stw_be_p(frame + DHCP_UDP + 2, 69);
            break;
        case 6:
            frame[DHCP_UDP + 36] ^= 2;
            break;
        }
        g_test_message("request %d", i);
        out(&g, frame, len, got);
        g_assert_cmpmem(got, len, frame, len);
    }

    /* A driver that stops frees it at once, and one that starts anew. */
    set_reg(&g, RWL_REG_CONTROL, RWL_CONTROL_STOP);
    await_wired(card, bar, true);
    /* What a stopped device is told counts for nothing after its start. */
    set_reg(&g, RWL_REG_LINK, 1);
    stays_wired(card, bar, true);
    online(&g, card, bar);
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    await_wired(card, bar, true);
    online(&g, card, bar);
    /* So do the end of its bus mastering, an index that cannot be, a reset. */
    qpci_config_writew(g.dev, PCI_COMMAND, PCI_COMMAND_MEMORY);
    await_wired(card, bar, true);
    qpci_device_enable(g.dev);
    online(&g, card, bar);
    qtest_writel(g.qts, RING_AT(RWL_RING_REQUEST) +
                 offsetof(RwlRingState, producer),
                 g.next[RWL_RING_REQUEST] + SLOTS + 1);
    set_reg(&g, RWL_REG_DOORBELL, 1u << RWL_RING_REQUEST);
    await_status(&g, RWL_STATUS_REFUSED);
    await_wired(card, bar, true);
    online(&g, card, bar);
    qtest_system_reset(g.qts);
    /* The reset unmapped its registers: it is found and mapped anew. */
    g_free(card);
    card = qpci_device_find(g.bus, QPCI_DEVFN(5, 0));
    g_assert(card);
    qpci_device_enable(card);
    bar = qpci_iomap(card, 0, NULL);
    await_wired(card, bar, true);
    g_free(card);
    guest_close(&g);
}

/* Without `wired`, a DHCP message is as any frame. */
static void test_not_wired(void)
{
    static const uint8_t device_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    uint8_t frame[DHCP_FRAME], got[SLOT_SIZE];
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    dhcp(frame, 67, server_mac, own_mac, own_mac);
    out(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, frame, DHCP_FRAME);
    dhcp(frame, 68, device_mac, server_mac, device_mac);
    in(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, frame, DHCP_FRAME);
    dhcp(frame, 68, wired_mac, server_mac, wired_mac);
    in(&g, frame, DHCP_FRAME, got);
    g_assert_cmpmem(got, DHCP_FRAME, frame, DHCP_FRAME);
    guest_close(&g);
}
#endif

#ifndef _WIN32
/*
 * AWDL with nobody at its air's socket, so that the host answers that it
 * cannot have it on. Both sides use the same guest memory, one after the
 * other: the one that is started was described last.
 */
static void test_awdl(void)
{
    g_autofree char *dir = g_dir_make_tmp("reims-wlan-XXXXXX", NULL);
    g_autofree char *extra = NULL;
    g_autofree char *args = NULL;
    uint8_t record[RWL_AWDL_EVENT_MAX];
    uint8_t power[sizeof(RwlAwdlPower)] = { };
    uint8_t frame[RWL_FRAME_MIN] = { };
    Guest g;

    if (!guest_open(&g)) {
        return;
    }
    /* Without the property the registers read 0 and take nothing. */
    g_assert_cmphex(reg(&g, RWL_REG_FEATURES), ==, 0);
    g_assert_cmphex(reg(&g, RWL_REG_AWDL_CHANNELS), ==, 0);
    describe(&g);
    g.awdl = true;
    g_assert_cmpint(start(&g), ==, RWL_STATUS_STOPPED);
    guest_close(&g);

    memset(&g, 0, sizeof(g));
    extra = g_strdup_printf("\"awdl\":\"%s/air\",", dir);
    args = g_strdup_printf(WLAN_ARGS, extra);
    guest_start(&g, args);
    g_assert_cmphex(reg(&g, RWL_REG_FEATURES), ==, RWL_FEATURE_AWDL);
    /* Nobody listens there, who could name one, or what a radio hears. */
    g_assert_cmphex(reg(&g, RWL_REG_AWDL_CHANNELS), ==, 0);
    g_assert_cmphex(reg(&g, RWL_REG_AWDL_HT), ==, 0);
    g_assert_cmphex(reg(&g, RWL_REG_AWDL_VHT + 8), ==, 0);
    /* It runs with the Wi-Fi stopped, which `running` goes by. */
    g.awdl = true;
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    g_assert_cmpint(reg(&g, RWL_REG_STATUS), ==, RWL_STATUS_STOPPED);
    g_assert_false(running(&g));
    stl_le_p(power, RWL_AWDL_REQUEST_POWER);
    stl_le_p(power + 4, sizeof(power));
    stl_le_p(power + offsetof(RwlAwdlPower, on), 1);
    power[offsetof(RwlAwdlPower, address)] = 2;
    put(&g, RWL_RING_REQUEST, power, sizeof(power));
    g_assert_cmpint(take(&g, RWL_RING_EVENT, record, sizeof(record)), ==,
                    sizeof(RwlAwdlState));
    g_assert_cmpint(ldl_le_p(record), ==, RWL_AWDL_EVENT_STATE);
    g_assert_cmpint(ldl_le_p(record + offsetof(RwlAwdlState, state)), ==,
                    RWL_AWDL_BUSY);
    put(&g, RWL_RING_TRANSMIT, frame, sizeof(frame));
    await_index(&g, RWL_RING_TRANSMIT, offsetof(RwlRingState, consumer), 1);
    /* An index no ring can hold ends it, and leaves the Wi-Fi to start. */
    qtest_writel(g.qts, RING_AT(RWL_RING_REQUEST) +
                 offsetof(RwlRingState, producer), SLOTS + 2);
    set_reg(&g, RWL_REG_AWDL_DOORBELL, 1u << RWL_RING_REQUEST);
    while (reg(&g, RWL_REG_AWDL_STATUS) != RWL_STATUS_REFUSED) {
        g_usleep(1000);
    }
    g.awdl = false;
    describe(&g);
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    g_assert_cmpint(reg(&g, RWL_REG_AWDL_STATUS), ==, RWL_STATUS_REFUSED);
    /* The other way round: the Wi-Fi stops, and AWDL runs on. */
    g.awdl = true;
    g_assert_cmpint(start(&g), ==, RWL_STATUS_RUNNING);
    set_reg(&g, RWL_REG_CONTROL, RWL_CONTROL_STOP);
    g_assert_cmpint(reg(&g, RWL_REG_AWDL_STATUS), ==, RWL_STATUS_RUNNING);
    /* Bus mastering off, and a reset, end both. */
    qpci_config_writew(g.dev, PCI_COMMAND, PCI_COMMAND_MEMORY);
    g_assert_cmpint(reg(&g, RWL_REG_AWDL_STATUS), ==, RWL_STATUS_STOPPED);
    g_free(g.dev);
    qpci_free_pc(g.bus);
    qtest_quit(g.qts);
    g_rmdir(dir);
}
#endif

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/reims-wlan/registers", test_registers);
    qtest_add_func("/reims-wlan/driver", test_driver);
    qtest_add_func("/reims-wlan/refusals", test_refusals);
    qtest_add_func("/reims-wlan/requests", test_requests);
    qtest_add_func("/reims-wlan/indices", test_indices);
    qtest_add_func("/reims-wlan/addresses", test_addresses);
    qtest_add_func("/reims-wlan/event-to-config", test_event_to_config);
    qtest_add_func("/reims-wlan/no-radio", test_no_radio);
#ifndef _WIN32
    qtest_add_func("/reims-wlan/frames", test_frames);
    qtest_add_func("/reims-wlan/frames-harm", test_frames_harm);
    qtest_add_func("/reims-wlan/slot-power-off", test_slot_power_off);
    qtest_add_func("/reims-wlan/interrupt-powers-off",
                   test_interrupt_powers_off);
#ifdef CONFIG_SLIRP
    qtest_add_func("/reims-wlan/interrupt-to-config",
                   test_interrupt_to_config);
#endif
    qtest_add_func("/reims-wlan/awdl", test_awdl);
    qtest_add_func("/reims-wlan/wired", test_wired);
    qtest_add_func("/reims-wlan/not-wired", test_not_wired);
#endif
    return g_test_run();
}
