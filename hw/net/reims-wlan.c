/*
 * QEMU reims-wlan device: the guest's Wi-Fi on the host's
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A paravirtual Wi-Fi card, whose guest driver is reims-vgpu's own kext. No
 * Wi-Fi chip is emulated: the guest asks for a scan, a join or a leave, and
 * reims-vgpu's Wi-Fi station (rvg_station_*, reims_vgpu.h) answers on the
 * host's radio. This file is its transport, on the wire of reims_wlan_wire.h,
 * which the library's package carries beside reims_vgpu.h:
 *
 *  - BAR 0: the registers, then the MSI-X table and pending bits, of one
 *    vector.
 *  - The device has two sides, the Wi-Fi's and AWDL's, which the guest starts
 *    and stops apart, and each has its rings and says why it ended. The two
 *    share the interrupt.
 *  - Four one-way rings a side in the guest's memory, which the guest
 *    describes as it starts the side. Their description and every slot's
 *    address are read and checked once, there; from then on the device reads
 *    only the guest's indices and the lengths of the slots it filled, and
 *    checks each before it goes by it. An index no ring can hold, or memory
 *    that refuses an access, ends the rings: the status reads
 *    RWL_STATUS_REFUSED, the guest is interrupted, and the first time in the
 *    device's life the log says why.
 *  - The frames go to and from the device's netdev, as any NIC's: they never
 *    reach the library. The request and event rings carry the library's
 *    records, which this file moves and does not read. A request may hold a
 *    network's key, so its copy here is cleared once the library has it.
 *  - AWDL is the link between nearby Apple devices that AirDrop uses. Its
 *    frames are the library's as its records are (rvg_awdl_*): they never
 *    reach a netdev.
 *
 * The rings are worked in one bottom half on the main loop, under the BQL,
 * for a doorbell, for the library's wake (from a thread of its own) and as the
 * VM runs again; only frames for the guest are written as the netdev hands
 * them over. What one run of it does is bounded.
 *
 * Where a buffer is and where an interrupt goes are the guest's to say, and a
 * write to either can land in configuration space, which the device answers at
 * once: with its bus mastering off the rings end, and with its slot's power
 * off the whole device does. So nothing here goes by a ring after an interrupt
 * or a transfer before it has seen that the device still runs.
 *
 * The property `running` (qom-get) says whether the guest's driver has the
 * device started, which is when macOS has its Wi-Fi: until then, and while it
 * is on no network, the guest needs another network card. `wired` names that
 * card's netdev, whose link is down while the guest's Wi-Fi link is up, so
 * that the guest uses one of the two at a time and is never without one. The
 * guest's driver says whether macOS has that link (RWL_REG_LINK): a link the
 * guest was told of is not enough, as macOS may leave it at once. The wired
 * card's link comes back 5 s after macOS's own ended, so that one which soon
 * comes back, or a change of network, does not show on the wired card; and at
 * once where the device stops, for the driver, a reset or anything else. The
 * two are meant to be on one hub, over
 * one backend. So that the backend's forwards and the guest's address stay as
 * they are, the guest then has the wired card's address in the backend's eyes
 * where a DHCP server looks: its DHCP requests name the wired card's hardware
 * address as the client, and what comes back for that address goes to the
 * guest's own, which may be one macOS made up for the network. Nothing else in
 * a frame is changed, and without `wired` nothing is.
 *
 * `radio` says whose Wi-Fi the guest gets: network-manager is the host's, as
 * its NetworkManager has it, or on a Windows host native-wifi, as its Native
 * Wifi API has it. Where the library cannot have it as the VM starts, the VM
 * starts all the same, with Wi-Fi that finds no network until the VM's next
 * start, and the log says so. In its place x-station names made-up networks,
 * for a harness; it may be written again while the VM runs (qom-set). Its text
 * names networks and may hold keys, so it is not in any message.
 *
 * `awdl` gives the guest AWDL, over the service for the host's radio that
 * listens at the UNIX socket it names, or a harness's made-up air there.
 * Without it the device offers none (RWL_REG_FEATURES).
 *
 * The guest's driver says once a boot how it stands with its macOS
 * (RWL_REG_DRIVER), started or not. That goes to the log, by the library, and
 * nothing here goes by it.
 *
 * The device is not migratable.
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-net.h"
#include "qom/object.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "net/eth.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msix.h"
#include "hw/pci/pcie.h"
#include "system/memory.h"
#include "system/memory_cached.h"
#include "system/runstate.h"
#include <reims_vgpu.h>
#include <reims_wlan_wire.h>

#define TYPE_REIMS_WLAN "reims-wlan"
OBJECT_DECLARE_SIMPLE_TYPE(ReimsWlanState, REIMS_WLAN)

/* The wire as this compiler lays it out: a package of another build fails. */
#define RWL_WIRE_SIZE(record, bytes) \
    QEMU_BUILD_BUG_ON(sizeof(record) != (bytes));
#define RWL_WIRE_FIELD(record, field, at) \
    QEMU_BUILD_BUG_ON(offsetof(record, field) != (at));
#include <reims_wlan_wire_sizes.h>
QEMU_BUILD_BUG_ON(RWL_WIRE_SIZES_VERSION != RWL_VERSION);

#define REIMS_WLAN_BAR 0
/* Where the PCI Express capability sits in the config space. */
#define REIMS_WLAN_EXP_OFFSET 0xac

/* `radio` for the host's own Wi-Fi, and the library's name for it. */
#ifdef CONFIG_WIN32
#define HOST_RADIO_NAME "native-wifi"
#define HOST_RADIO RVG_STATION_RADIO_NATIVE_WIFI
#else
#define HOST_RADIO_NAME "network-manager"
#define HOST_RADIO RVG_STATION_RADIO_NETWORK_MANAGER
#endif

/* The most slots of one ring that one run of the bottom half takes. */
#define REIMS_WLAN_BUDGET 256

/* How long the wired card's link stays down after the guest's own ended. */
#define REIMS_WLAN_WIRED_BACK_MS 5000

/* DHCP's ports, and where the client's address is from the UDP header on. */
#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68
#define DHCP_HARDWARE 9
#define DHCP_CLIENT 36

/*
 * One ring. The device is the consumer of two and the producer of two; `next`
 * is its own index, and `told` that index as the guest last saw it.
 */
typedef struct ReimsWlanRing {
    uint32_t slots;
    uint32_t slot_size;
    uint32_t next;
    uint32_t told;
    /* The slots' addresses, as they were at the start. */
    uint64_t *address;
    /* The indices and the slots, in the guest's memory. */
    MemoryRegionCache cache;
} ReimsWlanRing;

/* A side of the device: its registers and its rings. */
typedef struct ReimsWlanSide {
    ReimsWlanState *device;
    /* What its rings carry, as the log says it. */
    const char *name;
    /* The longest records of its request and event rings. */
    uint32_t request_max;
    uint32_t event_max;

    uint32_t status;
    /* Which that status says: the guest has it started. */
    bool running;
    uint32_t config_lo;
    uint32_t config_hi;
    ReimsWlanRing ring[RWL_RINGS];
    /* The log has said once why its rings ended. */
    bool complained;
} ReimsWlanSide;

struct ReimsWlanState {
    PCIDevice parent_obj;

    MemoryRegion bar;
    MemoryRegion registers;
    NICState *nic;
    NICConf conf;
    QEMUBH *work;
    VMChangeStateEntry *vm_state;
    RvgStation *station;
    char *radio;
    /* The made-up radio's networks, until realize gives them to it. */
    char *networks;
    /* The netdev of the wired card, whether this device has its link down... */
    char *wired;
    bool wired_down;
    /* (which this ends, some time after macOS's own link did) */
    QEMUTimer *wired_back;
    /* The guest was told of a link; macOS has one, by its driver's word. */
    bool link_told;
    bool link_up;
    /*
     * The guest has the wired card's address in the backend's eyes, where
     * there is such a card: from when it is told of a link, since macOS may
     * ask for an address before its driver says that it has the link.
     */
    bool as_wired;
    MACAddr wired_mac;
    MACAddr guest_mac;

    ReimsWlanSide wifi;
    /* AWDL's, with the library's handle for it where the VM has it. */
    ReimsWlanSide awdl;
    RvgAwdl *awdl_air;
    char *awdl_socket;
    /* What its registers of HT and VHT abilities read, from the first on. */
    uint8_t awdl_abilities[RWL_REG_AWDL_VHT + 12 - RWL_REG_AWDL_HT];
    /* The word of the guest's driver, 0 until its first one after a reset. */
    uint32_t driver;
    /* A frame of the guest's waits in the netdev, which takes no other. */
    bool sending;
    /* The netdev holds frames back until the guest has room for them. */
    bool holding;
    /* The netdev is handing a frame over, and is not to lose its NIC in it. */
    bool receiving;
};

/* A 32-bit field of a ring, by its offset; 0 where the ring has ended. */
static uint32_t reims_wlan_get(ReimsWlanRing *r, hwaddr at)
{
    if (!r->address) {
        return 0;
    }
    return address_space_ldl_le_cached(&r->cache, at, MEMTXATTRS_UNSPECIFIED,
                                       NULL);
}

static void reims_wlan_put(ReimsWlanRing *r, hwaddr at, uint32_t value)
{
    if (!r->address) {
        return;
    }
    address_space_stl_le_cached(&r->cache, at, value, MEMTXATTRS_UNSPECIFIED,
                                NULL);
    /* A ring that is no memory can be registers, whose write may end it. */
    if (r->address) {
        address_space_cache_invalidate(&r->cache, at, sizeof(value));
    }
}

/* Where a field of the slot of an index is. */
static hwaddr reims_wlan_slot(ReimsWlanRing *r, uint32_t index, size_t field)
{
    return sizeof(RwlRingState) + (index % r->slots) * sizeof(RwlSlot) + field;
}

static uint64_t reims_wlan_buffer(ReimsWlanRing *r)
{
    return r->address[r->next % r->slots];
}

static bool reims_wlan_running(ReimsWlanState *s)
{
    return s->wifi.running;
}

/* Whether the guest has the wired card's address in the backend's eyes. */
static void reims_wlan_follow_address(ReimsWlanState *s)
{
    bool as_wired = s->link_told || s->wired_down;
    NetClientState *nc;

    if (!s->wired || s->as_wired == as_wired) {
        return;
    }
    s->as_wired = false;
    nc = as_wired ? qemu_find_netdev(s->wired) : NULL;
    if (nc && nc->peer && nc->peer->info->type == NET_CLIENT_DRIVER_NIC) {
        s->as_wired = true;
        s->wired_mac = qemu_get_nic(nc->peer)->conf->macaddr;
        s->guest_mac = s->conf.macaddr;
    }
}

/* Lets a side's rings go; whether it was running. */
static bool reims_wlan_let_go(ReimsWlanSide *side, uint32_t status)
{
    bool was_running = side->running;
    int i;

    side->status = status;
    side->running = false;
    for (i = 0; i < RWL_RINGS; i++) {
        address_space_cache_destroy(&side->ring[i].cache);
        /* That leaves the pointer to the guest's memory set. */
        side->ring[i].cache = (MemoryRegionCache) { };
        g_clear_pointer(&side->ring[i].address, g_free);
    }
    return was_running;
}

/* The Wi-Fi's; frames under way are dropped, both ways. */
static void reims_wlan_drop_rings(ReimsWlanState *s, uint32_t status)
{
    bool was_running = reims_wlan_let_go(&s->wifi, status);

    s->link_told = false;
    s->link_up = false;
    reims_wlan_follow_address(s);
    if (!was_running) {
        return;
    }
    rvg_station_reset(s->station);
    if (s->wired_down) {
        /* At once, but never inside the guest's access. */
        timer_mod(s->wired_back, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    }
    s->sending = false;
    qemu_purge_queued_packets(qemu_get_queue(s->nic));
    if (s->holding) {
        s->holding = false;
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

/* AWDL's, whose air drops what waits. */
static void reims_wlan_drop_awdl(ReimsWlanState *s, uint32_t status)
{
    if (reims_wlan_let_go(&s->awdl, status)) {
        rvg_awdl_reset(s->awdl_air);
    }
}

static void reims_wlan_drop_side(ReimsWlanSide *side, uint32_t status)
{
    if (side == &side->device->awdl) {
        reims_wlan_drop_awdl(side->device, status);
    } else {
        reims_wlan_drop_rings(side->device, status);
    }
}

/* Ends the rings for something the guest wrote. */
static void reims_wlan_refuse(ReimsWlanSide *side, const char *why)
{
    if (!side->complained) {
        side->complained = true;
        warn_report("%s: %s stopped: %s", TYPE_REIMS_WLAN, side->name, why);
    }
    reims_wlan_drop_side(side, RWL_STATUS_REFUSED);
    msix_notify(PCI_DEVICE(side->device), 0);
}

/*
 * How many slots the guest filled, of a ring the device takes from, or how
 * many it left free, of one the device fills. False where the rings have
 * ended, as they do for an index that cannot be.
 */
static bool reims_wlan_count(ReimsWlanSide *side, uint32_t which, uint32_t *n)
{
    ReimsWlanRing *r = &side->ring[which];
    bool takes = which == RWL_RING_TRANSMIT || which == RWL_RING_REQUEST;
    uint32_t used = takes ?
        reims_wlan_get(r, offsetof(RwlRingState, producer)) - r->next :
        r->next - reims_wlan_get(r, offsetof(RwlRingState, consumer));

    if (!side->running) {
        return false;
    }
    if (used > r->slots) {
        reims_wlan_refuse(side, "an index the ring cannot hold");
        return false;
    }
    /* What the index covers is read, or written over, after it. */
    smp_mb();
    *n = takes ? used : r->slots - used;
    return true;
}

/*
 * Shows the guest the device's own index, after what it covers, and
 * interrupts it where the guest asked for that. The rings may have ended after
 * it.
 */
static void reims_wlan_tell(ReimsWlanSide *side, uint32_t which)
{
    ReimsWlanRing *r = &side->ring[which];
    bool takes = which == RWL_RING_TRANSMIT || which == RWL_RING_REQUEST;
    uint32_t before = r->told;

    if (r->next == before) {
        return;
    }
    smp_wmb();
    reims_wlan_put(r, takes ? offsetof(RwlRingState, consumer) :
                              offsetof(RwlRingState, producer), r->next);
    if (!side->running) {
        return;
    }
    r->told = r->next;
    /* The guest writes the index it waits past, then looks at ours. */
    smp_mb();
    if (rwl_passed(reims_wlan_get(r, takes ? offsetof(RwlRingState, space_at) :
                                             offsetof(RwlRingState, wake_at)),
                   r->next, before)) {
        msix_notify(PCI_DEVICE(side->device), 0);
    }
}

/*
 * Asks the guest for a doorbell once it moves its index on, and counts again,
 * as it may have moved it before it saw that. False with the rings ended.
 */
static bool reims_wlan_wait(ReimsWlanSide *side, uint32_t which, uint32_t *n)
{
    ReimsWlanRing *r = &side->ring[which];

    if (which == RWL_RING_TRANSMIT || which == RWL_RING_REQUEST) {
        reims_wlan_put(r, offsetof(RwlRingState, wake_at), r->next);
    } else {
        /* The ring is full: its guest's index is as many slots behind. */
        reims_wlan_put(r, offsetof(RwlRingState, space_at),
                       r->next - r->slots);
    }
    smp_mb();
    return reims_wlan_count(side, which, n);
}

/*
 * Whether there is a slot to work: one of the *n counted, or, with those done,
 * told of and a doorbell asked for, one that came since. False with the rings
 * ended, too.
 */
static bool reims_wlan_next(ReimsWlanSide *side, uint32_t which, uint32_t *n)
{
    if (*n) {
        return true;
    }
    reims_wlan_tell(side, which);
    return side->running && reims_wlan_wait(side, which, n) && *n;
}

/* Clears a copy of a key, though nothing reads it again. */
static void reims_wlan_clear(uint8_t *bytes, size_t len)
{
    volatile uint8_t *p = bytes;

    while (len--) {
        *p++ = 0;
    }
}

/*
 * The four steps of the bottom half, a ring each. Each returns false once it
 * ended the rings, and sets *more where it stopped at its budget.
 */
static bool reims_wlan_take_requests(ReimsWlanState *s, bool *more)
{
    ReimsWlanRing *r = &s->wifi.ring[RWL_RING_REQUEST];
    uint8_t record[RWL_REQUEST_MAX];
    uint32_t n, len, done = 0;
    MemTxResult result;

    if (!reims_wlan_count(&s->wifi, RWL_RING_REQUEST, &n)) {
        return false;
    }
    while (reims_wlan_next(&s->wifi, RWL_RING_REQUEST, &n)) {
        if (done++ == REIMS_WLAN_BUDGET) {
            *more = true;
            break;
        }
        len = MIN(reims_wlan_get(r, reims_wlan_slot(r, r->next,
                                                    offsetof(RwlSlot, length))),
                  sizeof(record));
        result = pci_dma_read(PCI_DEVICE(s), reims_wlan_buffer(r), record,
                              len);
        if (result != MEMTX_OK || !reims_wlan_running(s)) {
            /* It may have read a part. */
            reims_wlan_clear(record, len);
            if (reims_wlan_running(s)) {
                reims_wlan_refuse(&s->wifi, "a request's buffer is no memory");
            }
            return false;
        }
        rvg_station_request(s->station, record, len);
        reims_wlan_clear(record, len);
        r->next++;
        n--;
    }
    if (!reims_wlan_running(s)) {
        return false;
    }
    reims_wlan_tell(&s->wifi, RWL_RING_REQUEST);
    return reims_wlan_running(s);
}

static void reims_wlan_sent(NetClientState *nc, ssize_t len)
{
    ReimsWlanState *s = qemu_get_nic_opaque(nc);

    s->sending = false;
    qemu_bh_schedule(s->work);
}

/* Takes the wired card's link down, or up. */
static void reims_wlan_set_wired(ReimsWlanState *s, bool down)
{
    NetClientState *nc;

    if (!s->wired || s->wired_down == down) {
        return;
    }
    nc = qemu_find_netdev(s->wired);
    if (!nc) {
        return;
    }
    s->wired_down = down;
    reims_wlan_follow_address(s);
    qmp_set_link(s->wired, !down, NULL);
}

static void reims_wlan_wired_back(void *opaque)
{
    reims_wlan_set_wired(opaque, false);
}

/* Notes whether an event the guest is to be given next tells it of a link. */
static void reims_wlan_follow_event(ReimsWlanState *s, const uint8_t *event,
                                    size_t len)
{
    if (len >= sizeof(RwlLink) &&
        ldl_le_p(event + offsetof(RwlHeader, kind)) == RWL_EVENT_LINK) {
        s->link_told = ldl_le_p(event + offsetof(RwlLink, up)) != 0;
        reims_wlan_follow_address(s);
    }
}

/*
 * The guest's driver says whether macOS has the link. The wired card's goes
 * down in the bottom half, never inside the guest's access, and before the
 * frames the guest sends after this.
 */
static void reims_wlan_link(ReimsWlanState *s, bool up)
{
    if (!reims_wlan_running(s) || s->link_up == up) {
        return;
    }
    s->link_up = up;
    if (up) {
        timer_del(s->wired_back);
        qemu_bh_schedule(s->work);
    } else if (s->wired_down) {
        timer_mod(s->wired_back, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                                 REIMS_WLAN_WIRED_BACK_MS);
    }
}

/*
 * Puts one hardware address in another's place as the client of a DHCP
 * message to a port, and has the UDP checksum follow. Any other frame, one
 * too short for a message's fixed part among them, is left as it is.
 */
static void reims_wlan_dhcp_client(uint8_t *frame, size_t len, uint16_t port,
                                   const MACAddr *from, const MACAddr *to)
{
    uint8_t *ip = frame + ETH_HLEN, *udp;
    uint32_t sum;
    size_t at;
    int i;

    if (len < ETH_HLEN + sizeof(struct ip_header) ||
        lduw_be_p(frame + 2 * ETH_ALEN) != ETH_P_IP || ip[0] >> 4 != 4 ||
        (ip[0] & 15) < 5 || ip[9] != IP_PROTO_UDP ||
        (lduw_be_p(ip + 6) & 0x1fff)) {
        return;
    }
    at = ETH_HLEN + (ip[0] & 15) * 4;
    udp = frame + at;
    if (len < at + DHCP_CLIENT + ETH_ALEN || lduw_be_p(udp + 2) != port ||
        udp[DHCP_HARDWARE] != 1 || udp[DHCP_HARDWARE + 1] != ETH_ALEN ||
        memcmp(udp + DHCP_CLIENT, from->a, ETH_ALEN)) {
        return;
    }
    memcpy(udp + DHCP_CLIENT, to->a, ETH_ALEN);
    sum = lduw_be_p(udp + 6);
    if (!sum) {
        return; /* the sender took none */
    }
    /* RFC 1624, for the three words changed. */
    sum = ~sum & 0xffff;
    for (i = 0; i < ETH_ALEN; i += 2) {
        sum += (~lduw_be_p(from->a + i) & 0xffff) + lduw_be_p(to->a + i);
    }
    sum = (sum & 0xffff) + (sum >> 16);
    sum = (sum & 0xffff) + (sum >> 16);
    sum = ~sum & 0xffff;
    stw_be_p(udp + 6, sum ? sum : 0xffff);
}

/* A frame of the guest's, before the netdev has it. */
static void reims_wlan_from_guest(ReimsWlanState *s, uint8_t *frame,
                                  size_t len)
{
    if (!s->as_wired || is_multicast_ether_addr(frame + ETH_ALEN)) {
        return;
    }
    memcpy(s->guest_mac.a, frame + ETH_ALEN, ETH_ALEN);
    reims_wlan_dhcp_client(frame, len, DHCP_SERVER_PORT, &s->guest_mac,
                           &s->wired_mac);
}

/* A frame for the guest: itself, or as changed in `copy`, which has room. */
static const uint8_t *reims_wlan_for_guest(ReimsWlanState *s,
                                           const uint8_t *frame, size_t len,
                                           uint8_t *copy)
{
    if (!s->as_wired) {
        return frame;
    }
    memcpy(copy, frame, len);
    if (!memcmp(copy, s->wired_mac.a, ETH_ALEN)) {
        memcpy(copy, s->guest_mac.a, ETH_ALEN);
    }
    reims_wlan_dhcp_client(copy, len, DHCP_CLIENT_PORT, &s->wired_mac,
                           &s->guest_mac);
    return copy;
}

static bool reims_wlan_send_frames(ReimsWlanState *s, bool *more)
{
    ReimsWlanRing *r = &s->wifi.ring[RWL_RING_TRANSMIT];
    uint8_t frame[RWL_FRAME_MAX];
    uint32_t n, len, done = 0;
    MemTxResult result;

    if (s->sending) {
        return true;
    }
    if (!reims_wlan_count(&s->wifi, RWL_RING_TRANSMIT, &n)) {
        return false;
    }
    while (reims_wlan_next(&s->wifi, RWL_RING_TRANSMIT, &n)) {
        if (done++ == REIMS_WLAN_BUDGET) {
            *more = true;
            break;
        }
        len = reims_wlan_get(r, reims_wlan_slot(r, r->next,
                                                offsetof(RwlSlot, length)));
        if (len < RWL_FRAME_MIN || len > RWL_FRAME_MAX) {
            /* It is no frame: dropped, as a card drops it. */
            r->next++;
            n--;
            continue;
        }
        result = pci_dma_read(PCI_DEVICE(s), reims_wlan_buffer(r), frame, len);
        if (!reims_wlan_running(s)) {
            return false;
        }
        if (result != MEMTX_OK) {
            reims_wlan_refuse(&s->wifi, "a frame's buffer is no memory");
            return false;
        }
        r->next++;
        n--;
        reims_wlan_from_guest(s, frame, len);
        /* The netdev keeps a copy of one it cannot take yet. */
        s->sending = qemu_send_packet_async(qemu_get_queue(s->nic), frame,
                                            len, reims_wlan_sent) == 0;
        if (!reims_wlan_running(s)) {
            /* A netdev may answer at once, and the answer end the rings. */
            s->sending = false;
            return false;
        }
        if (s->sending) {
            break;
        }
    }
    if (!reims_wlan_running(s)) {
        return false;
    }
    reims_wlan_tell(&s->wifi, RWL_RING_TRANSMIT);
    return reims_wlan_running(s);
}

/*
 * Fills the next slot of a ring the guest takes from, which has room. False
 * where the rings have ended, as they do for a buffer that is no memory.
 */
static bool reims_wlan_fill(ReimsWlanSide *side, uint32_t which,
                            const uint8_t *data, uint32_t len)
{
    ReimsWlanRing *r = &side->ring[which];
    MemTxResult result;

    result = pci_dma_write(PCI_DEVICE(side->device), reims_wlan_buffer(r), data,
                           len);
    if (!side->running) {
        return false;
    }
    if (result != MEMTX_OK) {
        reims_wlan_refuse(side, "a buffer to fill is no memory");
        return false;
    }
    reims_wlan_put(r, reims_wlan_slot(r, r->next, offsetof(RwlSlot, length)),
                   len);
    reims_wlan_put(r, reims_wlan_slot(r, r->next, offsetof(RwlSlot, flags)),
                   0);
    r->next++;
    return side->running;
}

static bool reims_wlan_give_events(ReimsWlanState *s, bool *more)
{
    uint8_t event[RWL_EVENT_MAX];
    uint32_t n, done = 0;
    size_t len;

    if (!reims_wlan_count(&s->wifi, RWL_RING_EVENT, &n)) {
        return false;
    }
    while (reims_wlan_next(&s->wifi, RWL_RING_EVENT, &n)) {
        if (done++ == REIMS_WLAN_BUDGET) {
            *more = true;
            break;
        }
        len = rvg_station_next_event(s->station, event, sizeof(event));
        if (!len) {
            break;
        }
        reims_wlan_follow_event(s, event, len);
        if (!reims_wlan_fill(&s->wifi, RWL_RING_EVENT, event, len)) {
            return false;
        }
        n--;
    }
    if (!reims_wlan_running(s)) {
        return false;
    }
    reims_wlan_tell(&s->wifi, RWL_RING_EVENT);
    return reims_wlan_running(s);
}

static bool reims_wlan_let_frames_in(ReimsWlanState *s)
{
    uint32_t n;

    if (!s->holding) {
        return true;
    }
    if (!reims_wlan_count(&s->wifi, RWL_RING_RECEIVE, &n)) {
        return false;
    }
    if (n) {
        s->holding = false;
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
    return reims_wlan_running(s);
}

/*
 * AWDL's three steps: its records both ways, and the frames both ways. None
 * waits for a netdev. What the library has for the guest stays there while the
 * ring is full, and the guest's doorbell has it taken on. What the guest sends
 * stays in its ring while the library has no room, and the library's wake has
 * it taken on: a full ring holds the guest back, where a lost frame would slow
 * its TCP down.
 */
static bool reims_wlan_awdl_take(ReimsWlanState *s, uint32_t which, bool *more)
{
    ReimsWlanSide *side = &s->awdl;
    ReimsWlanRing *r = &side->ring[which];
    bool frames = which == RWL_RING_TRANSMIT;
    uint8_t bytes[MAX_CONST(RWL_AWDL_REQUEST_MAX, RWL_FRAME_MAX)];
    uint32_t most = frames ? RWL_FRAME_MAX : RWL_AWDL_REQUEST_MAX;
    uint32_t n, len, done = 0;
    MemTxResult result;

    if (!reims_wlan_count(side, which, &n)) {
        return false;
    }
    while (reims_wlan_next(side, which, &n)) {
        if (done++ == REIMS_WLAN_BUDGET) {
            *more = true;
            break;
        }
        len = MIN(reims_wlan_get(r, reims_wlan_slot(r, r->next,
                                                    offsetof(RwlSlot, length))),
                  most + 1);
        if (len <= most && (!frames || len >= RWL_FRAME_MIN)) {
            result = pci_dma_read(PCI_DEVICE(s), reims_wlan_buffer(r), bytes,
                                  len);
            if (!side->running) {
                return false;
            }
            if (result != MEMTX_OK) {
                reims_wlan_refuse(side, "a buffer to read is no memory");
                return false;
            }
            if (frames) {
                if (!rvg_awdl_send(s->awdl_air, bytes, len)) {
                    break; /* It stays in its slot until the library's wake. */
                }
            } else {
                rvg_awdl_request(s->awdl_air, bytes, len);
            }
        } else if (!side->running) {
            return false;
        }
        r->next++;
        n--;
    }
    if (!side->running) {
        return false;
    }
    reims_wlan_tell(side, which);
    return side->running;
}

static bool reims_wlan_awdl_give(ReimsWlanState *s, uint32_t which, bool *more)
{
    ReimsWlanSide *side = &s->awdl;
    uint8_t bytes[MAX_CONST(RWL_AWDL_EVENT_MAX, RWL_FRAME_MAX)];
    uint32_t n, done = 0;
    size_t len;

    if (!reims_wlan_count(side, which, &n)) {
        return false;
    }
    while (reims_wlan_next(side, which, &n)) {
        if (done++ == REIMS_WLAN_BUDGET) {
            *more = true;
            break;
        }
        len = which == RWL_RING_EVENT ?
            rvg_awdl_next_event(s->awdl_air, bytes, RWL_AWDL_EVENT_MAX) :
            rvg_awdl_receive(s->awdl_air, bytes, RWL_FRAME_MAX);
        if (!len) {
            break;
        }
        if (!reims_wlan_fill(side, which, bytes, len)) {
            return false;
        }
        n--;
    }
    if (!side->running) {
        return false;
    }
    reims_wlan_tell(side, which);
    return side->running;
}

static void reims_wlan_awdl_work(ReimsWlanState *s)
{
    bool more = false;

    if (s->awdl.running &&
        reims_wlan_awdl_take(s, RWL_RING_REQUEST, &more) &&
        reims_wlan_awdl_give(s, RWL_RING_EVENT, &more) &&
        reims_wlan_awdl_take(s, RWL_RING_TRANSMIT, &more) &&
        reims_wlan_awdl_give(s, RWL_RING_RECEIVE, &more) && more) {
        qemu_bh_schedule(s->work);
    }
}

static void reims_wlan_work(void *opaque)
{
    ReimsWlanState *s = opaque;
    bool more = false;

    /* This keeps the device, too, where a step of it takes it off its bus. */
    RCU_READ_LOCK_GUARD();
    /* A stopped VM's memory is left as it is; its next start runs this. */
    if (!runstate_is_running()) {
        return;
    }
    reims_wlan_awdl_work(s);
    if (!reims_wlan_running(s)) {
        return;
    }
    if (s->link_up) {
        reims_wlan_set_wired(s, true);
    }
    if (reims_wlan_take_requests(s, &more) &&
        reims_wlan_give_events(s, &more) &&
        reims_wlan_send_frames(s, &more) &&
        reims_wlan_let_frames_in(s) && more) {
        qemu_bh_schedule(s->work);
    }
}

/*
 * A frame for the guest. One it cannot take is dropped while it has no Wi-Fi
 * running, and held in the netdev, with 0, while its ring is full.
 */
static ssize_t reims_wlan_take_frame(ReimsWlanState *s, const uint8_t *buf,
                                     size_t size)
{
    uint8_t copy[RWL_FRAME_MAX];
    uint32_t n;

    if (!reims_wlan_running(s) || size < RWL_FRAME_MIN ||
        size > RWL_FRAME_MAX) {
        return size;
    }
    if (!reims_wlan_count(&s->wifi, RWL_RING_RECEIVE, &n)) {
        return size;
    }
    if (!n) {
        if (!reims_wlan_wait(&s->wifi, RWL_RING_RECEIVE, &n)) {
            return size;
        }
        if (!n) {
            s->holding = true;
            return 0;
        }
    }
    if (reims_wlan_fill(&s->wifi, RWL_RING_RECEIVE,
                        reims_wlan_for_guest(s, buf, size, copy), size)) {
        reims_wlan_tell(&s->wifi, RWL_RING_RECEIVE);
    }
    return size;
}

static ssize_t reims_wlan_receive(NetClientState *nc, const uint8_t *buf,
                                  size_t size)
{
    ReimsWlanState *s = qemu_get_nic_opaque(nc);
    ssize_t taken;

    RCU_READ_LOCK_GUARD();
    s->receiving = true;
    taken = reims_wlan_take_frame(s, buf, size);
    s->receiving = false;
    return taken;
}

static NetClientInfo reims_wlan_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = reims_wlan_receive,
};

/*
 * Maps the ring the guest describes and takes its slots' addresses; the
 * reason where it is none the device takes.
 */
static const char *reims_wlan_map_ring(ReimsWlanSide *side, uint32_t which,
                                       const RwlRing *described)
{
    const uint32_t least[RWL_RINGS] = {
        [RWL_RING_TRANSMIT] = RWL_FRAME_MAX,
        [RWL_RING_RECEIVE] = RWL_FRAME_MAX,
        [RWL_RING_REQUEST] = side->request_max,
        [RWL_RING_EVENT] = side->event_max,
    };
    ReimsWlanRing *r = &side->ring[which];
    uint64_t address = le64_to_cpu(described->address);
    MemTxResult result = MEMTX_OK;
    AddressSpace *as;
    uint32_t i;
    hwaddr len;

    r->slots = le32_to_cpu(described->slots);
    r->slot_size = le32_to_cpu(described->slot_size);
    r->next = r->told = 0;
    if (r->slots < RWL_SLOTS_MIN || r->slots > RWL_SLOTS_MAX ||
        !is_power_of_2(r->slots)) {
        return "a ring's count of slots";
    }
    if (r->slot_size < least[which] || r->slot_size > RWL_SLOT_SIZE_MAX) {
        return "a ring's slot size";
    }
    len = sizeof(RwlRingState) + r->slots * sizeof(RwlSlot);
    if (address % RWL_RING_ALIGN || address > UINT64_MAX - len) {
        return "a ring's address";
    }
    as = pci_get_address_space(PCI_DEVICE(side->device));
    if (address_space_cache_init(&r->cache, as, address, len, true) != len) {
        return "a ring that is no run of memory";
    }
    r->address = g_new(uint64_t, r->slots);
    for (i = 0; i < r->slots; i++) {
        hwaddr at = reims_wlan_slot(r, i, offsetof(RwlSlot, address));

        r->address[i] =
            address_space_ldq_le_cached(&r->cache, at, MEMTXATTRS_UNSPECIFIED,
                                        &result);
        if (result != MEMTX_OK) {
            /* An address with nothing behind it maps, but does not read. */
            return "a ring that is no memory";
        }
        if (r->address[i] > UINT64_MAX - r->slot_size) {
            return "a slot's address";
        }
    }
    return NULL;
}

static void reims_wlan_start(ReimsWlanSide *side)
{
    ReimsWlanState *s = side->device;
    dma_addr_t at = (uint64_t)side->config_hi << 32 | side->config_lo;
    const char *why = NULL;
    RwlConfig c;
    uint32_t i;

    reims_wlan_drop_side(side, RWL_STATUS_STOPPED);
    if (pci_dma_read(PCI_DEVICE(s), at, &c, sizeof(c)) != MEMTX_OK) {
        why = "a description that is no memory";
    } else if (le32_to_cpu(c.version) != RWL_VERSION ||
               le32_to_cpu(c.rings) != RWL_RINGS) {
        why = "a description of another version";
    }
    RCU_READ_LOCK_GUARD();
    for (i = 0; !why && i < RWL_RINGS; i++) {
        why = reims_wlan_map_ring(side, i, &c.ring[i]);
    }
    if (why) {
        reims_wlan_refuse(side, why);
        return;
    }
    side->status = RWL_STATUS_RUNNING;
    side->running = true;
    /* It looks at each ring once, and asks for the doorbells it needs. */
    qemu_bh_schedule(s->work);
}

/* A side starts or stops, as the guest wrote. */
static void reims_wlan_control(ReimsWlanSide *side, uint32_t value)
{
    if (value == RWL_CONTROL_START) {
        reims_wlan_start(side);
    } else if (value == RWL_CONTROL_STOP) {
        reims_wlan_drop_side(side, RWL_STATUS_STOPPED);
    }
}

static uint64_t reims_wlan_read(void *opaque, hwaddr addr, unsigned size)
{
    ReimsWlanState *s = opaque;

    switch (addr) {
    case RWL_REG_MAGIC:
        return RWL_MAGIC;
    case RWL_REG_VERSION:
        return RWL_VERSION;
    case RWL_REG_ADDRESS_LO:
        return ldl_le_p(s->conf.macaddr.a);
    case RWL_REG_ADDRESS_HI:
        return lduw_le_p(s->conf.macaddr.a + 4);
    case RWL_REG_STATUS:
        return s->wifi.status;
    case RWL_REG_CONFIG_LO:
        return s->wifi.config_lo;
    case RWL_REG_CONFIG_HI:
        return s->wifi.config_hi;
    case RWL_REG_FEATURES:
        return s->awdl_air ? RWL_FEATURE_AWDL : 0;
    case RWL_REG_AWDL_CONFIG_LO:
        return s->awdl.config_lo;
    case RWL_REG_AWDL_CONFIG_HI:
        return s->awdl.config_hi;
    case RWL_REG_AWDL_STATUS:
        return s->awdl.status;
    case RWL_REG_AWDL_CHANNELS:
        return s->awdl_air ? rvg_awdl_channels(s->awdl_air) : 0;
    case RWL_REG_AWDL_HT ... RWL_REG_AWDL_VHT + 8:
        return ldl_le_p(s->awdl_abilities + (addr - RWL_REG_AWDL_HT));
    case RWL_REG_DRIVER:
        return s->driver;
    default:
        return 0;
    }
}

static void reims_wlan_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size)
{
    ReimsWlanState *s = opaque;

    switch (addr) {
    case RWL_REG_CONFIG_LO:
        s->wifi.config_lo = value;
        break;
    case RWL_REG_CONFIG_HI:
        s->wifi.config_hi = value;
        break;
    case RWL_REG_CONTROL:
        reims_wlan_control(&s->wifi, value);
        break;
    case RWL_REG_AWDL_CONFIG_LO:
        s->awdl.config_lo = value;
        break;
    case RWL_REG_AWDL_CONFIG_HI:
        s->awdl.config_hi = value;
        break;
    case RWL_REG_AWDL_CONTROL:
        if (s->awdl_air) {
            reims_wlan_control(&s->awdl, value);
        }
        break;
    case RWL_REG_DOORBELL:
    case RWL_REG_AWDL_DOORBELL:
        /* The bottom half looks at every ring, whichever bit is set. */
        qemu_bh_schedule(s->work);
        break;
    case RWL_REG_LINK:
        reims_wlan_link(s, value == 1);
        break;
    case RWL_REG_DRIVER:
        /* One word a boot, so that a guest cannot fill the log. */
        if (!s->driver && value) {
            s->driver = value;
            rvg_station_driver(s->station, s->driver);
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps reims_wlan_ops = {
    .read = reims_wlan_read,
    .write = reims_wlan_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/*
 * A guest that turns the device's bus mastering off, as firmware and a
 * restarting kernel do, takes its memory back: the rings end with it.
 */
static void reims_wlan_config_write(PCIDevice *dev, uint32_t addr,
                                    uint32_t value, int len)
{
    ReimsWlanState *s = REIMS_WLAN(dev);

    pci_default_write_config(dev, addr, value, len);
    if (pci_get_word(dev->config + PCI_COMMAND) & PCI_COMMAND_MASTER) {
        return;
    }
    if (reims_wlan_running(s)) {
        reims_wlan_drop_rings(s, RWL_STATUS_STOPPED);
    }
    reims_wlan_drop_awdl(s, RWL_STATUS_STOPPED);
}

/* The library's wake: on any thread, and with no lock of QEMU's. */
static void reims_wlan_wake(void *ctx)
{
    ReimsWlanState *s = ctx;

    qemu_bh_schedule(s->work);
}

static void reims_wlan_vm_state(void *opaque, bool running, RunState state)
{
    ReimsWlanState *s = opaque;

    if (running) {
        qemu_bh_schedule(s->work);
    }
}

static bool reims_wlan_get_running(Object *obj, Error **errp)
{
    return reims_wlan_running(REIMS_WLAN(obj));
}

/* What x-station says goes to the station, or to realize to give it. */
static void reims_wlan_set_station(Object *obj, const char *value,
                                   Error **errp)
{
    ReimsWlanState *s = REIMS_WLAN(obj);

    if (!s->station) {
        g_free(s->networks);
        s->networks = g_strdup(value);
    } else if (s->radio ||
               rvg_station_command(s->station, value) != RVG_OK) {
        error_setg(errp, "%s: x-station: no command of the made-up radio's",
                   TYPE_REIMS_WLAN);
    }
}

static void reims_wlan_delete_nic(void *opaque)
{
    ReimsWlanState *s = opaque;

    qemu_del_nic(s->nic);
    s->nic = NULL;
    object_unref(OBJECT(s));
}

static void reims_wlan_exit(PCIDevice *dev)
{
    ReimsWlanState *s = REIMS_WLAN(dev);

    reims_wlan_drop_awdl(s, RWL_STATUS_STOPPED);
    if (s->nic) {
        reims_wlan_drop_rings(s, RWL_STATUS_STOPPED);
        reims_wlan_set_wired(s, false);
        g_clear_pointer(&s->wired_back, timer_free);
        object_ref(OBJECT(s));
        if (s->receiving) {
            /* The netdev still works on the frame it gave: once it is done. */
            aio_bh_schedule_oneshot(qemu_get_aio_context(),
                                    reims_wlan_delete_nic, s);
        } else {
            reims_wlan_delete_nic(s);
        }
    }
    if (s->vm_state) {
        qemu_del_vm_change_state_handler(s->vm_state);
        s->vm_state = NULL;
    }
    /* No wake comes once these two are gone, so the bottom half goes last. */
    rvg_awdl_release(s->awdl_air);
    s->awdl_air = NULL;
    rvg_station_release(s->station);
    s->station = NULL;
    if (s->work) {
        qemu_bh_delete(s->work);
        s->work = NULL;
    }
    if (msix_present(dev)) {
        msix_uninit(dev, &s->bar, &s->bar);
    }
    if (pci_is_express(dev)) {
        pcie_cap_exit(dev);
    }
}

static void reims_wlan_realize(PCIDevice *dev, Error **errp)
{
    ReimsWlanState *s = REIMS_WLAN(dev);
    DeviceState *qdev = DEVICE(dev);
    RvgStationCallbacks callbacks = {
        .struct_size = sizeof(callbacks),
        .ctx = s,
        .wake = reims_wlan_wake,
    };
    RvgStationConfig c = {
        .struct_size = sizeof(c),
        .radio = s->radio ? HOST_RADIO : RVG_STATION_RADIO_MADE_UP,
        .callbacks = &callbacks,
    };
    RvgStatus status;
    int i;

    if (!s->radio == !s->networks) {
        error_setg(errp, "%s: give radio, or x-station for made-up networks",
                   TYPE_REIMS_WLAN);
        return;
    }
    if (s->radio && strcmp(s->radio, HOST_RADIO_NAME)) {
        error_setg(errp, "%s: radio is " HOST_RADIO_NAME, TYPE_REIMS_WLAN);
        return;
    }
    if (s->wired && !qemu_find_netdev(s->wired)) {
        error_setg(errp, "%s: wired: no netdev %s", TYPE_REIMS_WLAN, s->wired);
        return;
    }
    if (is_multicast_ether_addr(s->conf.macaddr.a)) {
        error_setg(errp, "%s: mac is a group address", TYPE_REIMS_WLAN);
        return;
    }
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    for (i = 0; i < RWL_RINGS; i++) {
        address_space_cache_init_empty(&s->wifi.ring[i].cache);
        address_space_cache_init_empty(&s->awdl.ring[i].cache);
    }

    memory_region_init(&s->bar, OBJECT(s), "reims-wlan", RWL_BAR_SIZE);
    memory_region_init_io(&s->registers, OBJECT(s), &reims_wlan_ops, s,
                          "reims-wlan-registers", RWL_MSIX_TABLE);
    memory_region_add_subregion(&s->bar, 0, &s->registers);
    if (msix_init(dev, 1, &s->bar, REIMS_WLAN_BAR, RWL_MSIX_TABLE, &s->bar,
                  REIMS_WLAN_BAR, RWL_MSIX_PENDING, 0, errp) < 0) {
        return;
    }
    msix_vector_use(dev, 0);
    pci_register_bar(dev, REIMS_WLAN_BAR, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->bar);
    if (!pci_bus_is_express(pci_get_bus(dev))) {
        dev->cap_present &= ~QEMU_PCI_CAP_EXPRESS;
    } else if (pcie_endpoint_cap_init(dev, REIMS_WLAN_EXP_OFFSET) < 0) {
        error_setg(errp, "%s: the PCIe capability", TYPE_REIMS_WLAN);
        dev->cap_present &= ~QEMU_PCI_CAP_EXPRESS;
        goto fail;
    }

    s->work = qemu_bh_new_guarded(reims_wlan_work, s,
                                  &qdev->mem_reentrancy_guard);
    status = rvg_station_create(&c, &s->station);
    if (status != RVG_OK && s->radio) {
        /* The library's own line has the cause. */
        warn_report("%s: the guest's Wi-Fi finds no network until the VM "
                    "starts again: the host's cannot be used: %s",
                    TYPE_REIMS_WLAN, rvg_status_message(status));
        c.radio = RVG_STATION_RADIO_MADE_UP;
        status = rvg_station_create(&c, &s->station);
    }
    if (status != RVG_OK) {
        error_setg(errp, "%s: rvg_station_create: %s", TYPE_REIMS_WLAN,
                   rvg_status_message(status));
        goto fail;
    }
    if (s->networks &&
        rvg_station_command(s->station, s->networks) != RVG_OK) {
        error_setg(errp, "%s: x-station: no command of the made-up radio's",
                   TYPE_REIMS_WLAN);
        goto fail;
    }
    if (s->awdl_socket) {
        RvgAwdlCallbacks awdl_callbacks = {
            .struct_size = sizeof(awdl_callbacks),
            .ctx = s,
            .wake = reims_wlan_wake,
        };
        RvgAwdlConfig awdl = {
            .struct_size = sizeof(awdl),
            .radio = RVG_AWDL_RADIO_SERVICE,
            .socket = s->awdl_socket,
            .callbacks = &awdl_callbacks,
        };

        status = rvg_awdl_create(&awdl, &s->awdl_air);
        if (status != RVG_OK) {
            error_setg(errp, "%s: awdl: %s", TYPE_REIMS_WLAN,
                       rvg_status_message(status));
            goto fail;
        }
        rvg_awdl_capabilities(s->awdl_air, s->awdl_abilities,
                              s->awdl_abilities + RWL_REG_AWDL_VHT -
                              RWL_REG_AWDL_HT);
    }
    s->wired_back = timer_new_ms(QEMU_CLOCK_VIRTUAL, reims_wlan_wired_back, s);
    s->nic = qemu_new_nic(&reims_wlan_net_info, &s->conf,
                          object_get_typename(OBJECT(s)), qdev->id,
                          &qdev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    s->vm_state = qemu_add_vm_change_state_handler(reims_wlan_vm_state, s);
    return;

fail:
    reims_wlan_exit(dev);
}

static void reims_wlan_reset(Object *obj, ResetType type)
{
    ReimsWlanState *s = REIMS_WLAN(obj);

    reims_wlan_drop_rings(s, RWL_STATUS_STOPPED);
    reims_wlan_drop_awdl(s, RWL_STATUS_STOPPED);
    s->wifi.config_lo = s->wifi.config_hi = 0;
    s->awdl.config_lo = s->awdl.config_hi = 0;
    /* The word was the boot's before, and the log is to say so. */
    if (s->driver) {
        s->driver = 0;
        rvg_station_driver(s->station, 0);
    }
}

static const VMStateDescription vmstate_reims_wlan = {
    .name = TYPE_REIMS_WLAN,
    .unmigratable = 1,
};

static const Property reims_wlan_properties[] = {
    DEFINE_NIC_PROPERTIES(ReimsWlanState, conf),
    DEFINE_PROP_STRING("radio", ReimsWlanState, radio),
    DEFINE_PROP_STRING("wired", ReimsWlanState, wired),
    DEFINE_PROP_STRING("awdl", ReimsWlanState, awdl_socket),
};

static void reims_wlan_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = reims_wlan_reset;
    dc->desc = "reims-vgpu Wi-Fi";
    dc->vmsd = &vmstate_reims_wlan;
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_props(dc, reims_wlan_properties);
    /* For whoever asks a QEMU what it has: -device reims-wlan,help. */
    object_class_property_set_description(klass, "radio",
                                          "The host's own Wi-Fi: "
                                          HOST_RADIO_NAME);
    object_class_property_add_bool(klass, "running", reims_wlan_get_running,
                                   NULL);
    object_class_property_add_str(klass, "x-station", NULL,
                                  reims_wlan_set_station);

    pci->vendor_id = RWL_PCI_VENDOR_ID;
    pci->device_id = RWL_PCI_DEVICE_ID;
    pci->class_id = RWL_PCI_CLASS >> 8;
    pci->revision = RWL_VERSION;
    pci->realize = reims_wlan_realize;
    pci->exit = reims_wlan_exit;
    pci->config_write = reims_wlan_config_write;
}

/* PCI Express from its start; realize drops it on a conventional bus. */
static void reims_wlan_instance_init(Object *obj)
{
    ReimsWlanState *s = REIMS_WLAN(obj);

    PCI_DEVICE(obj)->cap_present |= QEMU_PCI_CAP_EXPRESS;
    s->wifi = (ReimsWlanSide) {
        .device = s,
        .name = "Wi-Fi",
        .request_max = RWL_REQUEST_MAX,
        .event_max = RWL_EVENT_MAX,
    };
    s->awdl = (ReimsWlanSide) {
        .device = s,
        .name = "AWDL",
        .request_max = RWL_AWDL_REQUEST_MAX,
        .event_max = RWL_AWDL_EVENT_MAX,
    };
}

static void reims_wlan_instance_finalize(Object *obj)
{
    g_free(REIMS_WLAN(obj)->networks);
}

static const TypeInfo reims_wlan_types[] = {
    {
        .name              = TYPE_REIMS_WLAN,
        .parent            = TYPE_PCI_DEVICE,
        .instance_size     = sizeof(ReimsWlanState),
        .instance_init     = reims_wlan_instance_init,
        .instance_finalize = reims_wlan_instance_finalize,
        .class_init        = reims_wlan_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};
DEFINE_TYPES(reims_wlan_types)
