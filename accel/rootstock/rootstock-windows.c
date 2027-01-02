/*
 * Rootstock's accelerator on Windows
 *
 * The monitor, a file that QEMU loads, is the only program in a virtual machine
 * of the Windows Hypervisor Platform. It translates the arm64 guest's code and
 * is its MMU, interrupt controller, timers and PSCI. QEMU keeps the machine and
 * its devices. rootstock-all.c does the same with KVM on Linux.
 *
 * Not here yet: saving a machine, a vCPU of the monitor's own, and a counter
 * that stands still while the machine does.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <winhvplatform.h>
/* Windows has it as an empty word, and the monitor as a register. */
#undef far

#include "qemu/cpuid.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/lockable.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/qapi-type-infos-common.h"
#include "qapi/visitor.h"
#include "accel/accel-cpu-ops.h"
#include "accel/accel-ops.h"
#include "cpu.h"
#include "internals.h"
#include "gdbstub/enums.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/intc/arm_gic_common.h"
#include "hw/intc/arm_gicv2m.h"
#include "migration/blocker.h"
#include "system/accel-blocker.h"
#include "system/address-spaces.h"
#include "system/cpus.h"
#include "system/first-touch.h"
#include "system/guest-clock.h"
#include "system/memory.h"
#include "system/rootstock.h"
#include "system/runstate.h"
#include "system/system.h"
#include "system/vcpu-gate.h"
#include "guest-cpus.h"
#include "host.h"
#include "lines.h"
#include "log-later.h"
#include "monitor_abi.h"
#include "store-windows.h"
#include "which-timer.h"
#include "whole.h"

/* The monitor's own memory, from guest-physical 0 on: at most this much */
#define LOW_SIZE        0xfe000000ULL
#define AT_TABLES       0x1000ULL       /* the first page tables */
#define TABLES_SIZE     0x6000ULL
#define AT_BOOT         0x8000ULL
#define AT_SHARED       0xc000ULL
#define AT_STATE        0x10000ULL      /* that a new monitor goes on from */
#define AT_IMAGE        0x100000ULL
#define AT_HEAP         0x1000000ULL
/* With less of it than this no machine starts. */
#define LOW_LEAST       GiB
/*
 * Windows promises it and brings it in in such pieces, each when the monitor
 * first comes there. That vCPU waits for some 1 ms.
 */
#define LOW_PIECE       (2 * MiB)
#define LOW_PIECES      DIV_ROUND_UP(LOW_SIZE, LOW_PIECE)
/* How long a vCPU waits before it asks again for one that was refused. In ms */
#define LOW_AGAIN       20

QEMU_BUILD_BUG_ON(AT_TABLES + TABLES_SIZE > AT_BOOT);
QEMU_BUILD_BUG_ON(AT_BOOT + sizeof(MonitorBoot) > AT_SHARED);
QEMU_BUILD_BUG_ON(AT_SHARED + sizeof(MonitorShared) > AT_STATE);
QEMU_BUILD_BUG_ON(AT_STATE + MONITOR_STATE_LEN > AT_IMAGE);
QEMU_BUILD_BUG_ON(LOW_SIZE > MONITOR_LOW_END);

/* A shorter hold than this the guest's clocks may see. In ms */
#define CLOCK_STOPS_AFTER 5

#define PTE_P   (1ULL << 0)
#define PTE_W   (1ULL << 1)
#define PTE_PS  (1ULL << 7)

/* Protected mode, MP, ET, NE and paging */
#define START_CR0       0x80000033ULL
/* PAE, OSFXSR and OSXMMEXCPT */
#define START_CR4       0x620ULL
/* Long mode, asked for and on, and no-execute */
#define START_EFER      0xd00ULL

/* What the platform calls by name: it isn't there where the feature is off. */
#define PLATFORM(F) \
    F(WHvGetCapability) \
    F(WHvCreatePartition) \
    F(WHvSetupPartition) \
    F(WHvSetPartitionProperty) \
    F(WHvMapGpaRange) \
    F(WHvUnmapGpaRange) \
    F(WHvAdviseGpaRange) \
    F(WHvCreateVirtualProcessor) \
    F(WHvDeleteVirtualProcessor) \
    F(WHvGetVirtualProcessorCpuidOutput) \
    F(WHvRunVirtualProcessor) \
    F(WHvCancelRunVirtualProcessor) \
    F(WHvGetVirtualProcessorRegisters) \
    F(WHvSetVirtualProcessorRegisters) \
    F(WHvRequestInterrupt) \
    F(WHvSuspendPartitionTime) \
    F(WHvResumePartitionTime)

static struct {
#define CALL(name) typeof(name) *name;
    PLATFORM(CALL)
#undef CALL
} whp;

/* A piece of the guest's memory that the platform maps */
typedef struct Slot {
    uint64_t at;                /* guest-physical */
    uint64_t size;              /* 0: the slot is free */
    void *host;
    bool plain;                 /* the monitor may be told of it: tell_plain */
    bool ahead;                 /* its add is to come: rootstock_map_ahead */
    bool readonly;
    bool changing;              /* it is being mapped or unmapped now */
} Slot;

struct RootstockState {
    AccelState parent_obj;

    char *monitor;              /* the file, as the user gave it */
    uint64_t x0;                /* of the first CPU, where the user gave it */
    bool x0_set;
    char *store_path;           /* the translation file, or NULL */
    uint64_t store_limit;       /* as the user gave it, or 0 */
    uint64_t store_len;         /* 0: there is none */
    char *check;                /* only say whether this can run: tell_check */
    WHV_PARTITION_HANDLE partition;
    uint64_t tsc_hz;
    uint64_t apic_hz;           /* of the APICs' timers, 0 if not told */
    unsigned int low_bit;       /* ARM physical 0 is at 1 << this */

    uint64_t low_used;          /* how much of LOW_SIZE the monitor may use */
    uint8_t *low;               /* the monitor's memory: need_low() */
    QemuMutex low_lock;         /* of what is made there, and of `low_waits` */
    bool low_made[LOW_PIECES];  /* atomic: Windows has promised that piece */
    bool low_waits;             /* it refused the last one that was asked for */
    uint32_t refuse;            /* for a test: so many tries for one fail */
    uint8_t *image;             /* its file, for each reset */
    size_t image_size;
    bool booted;                /* it has its MonitorBoot */
    bool ready;                 /* atomic: and has started */

    SysBusDevice *gic;          /* it stands for the monitor's */
    unsigned int spis;
    MonitorEngine engine;
    /* Slots change on any thread. The lock is not held during the mapping. */
    QemuMutex slots_lock;
    GArray *slots;              /* of Slot */
    GArray *del, *add;          /* of MemoryRegionSection: this transaction's */

    /* Under the BQL, but for `park_over`, which vCPUs look at without it */
    unsigned int parking;       /* vCPUs that are still on their way */
    bool park_over;             /* they took too long: come back */
    bool ended;                 /* the monitor has asked for the end */
    QemuCond park_cond;
    uint32_t parks;             /* the last park's number; never 0 */
    int64_t park_failed;        /* when a vCPU last was too late; ms, or 0 */
    QEMUBH *widen;              /* asked for by the monitor: widen() */
    bool wants_wide;            /* and not done yet; atomic */
    uint32_t wide;              /* what this monitor was started with */
    unsigned int not_wide;      /* so often it could not be done */

    QemuMutex log_lock;         /* of the fields below */
    uint64_t log_seen;
    GString *log_line;          /* the line that has begun */
};

OBJECT_DECLARE_SIMPLE_TYPE(RootstockState, ROOTSTOCK_ACCEL)

struct AccelCPUState {
    /* In the call MONITOR_CALL_PARKED, from which only release() lets it on */
    bool parked;
    bool there;                 /* the platform has the vCPU */
    VcpuGateSlot gate;
    /* The access that it is making again, and how often it came out in a row */
    uint64_t again_rip, again_at;
    unsigned int agains;
};

bool rootstock_allowed;
static RootstockState *rs;

static MonitorShared *shared(void)
{
    return (MonitorShared *)(rs->low + AT_SHARED);
}

unsigned int rootstock_pa_bits(void)
{
    return rs->low_bit;
}

/* A call that fails only where the platform or this file is broken */
static void must(HRESULT hr, const char *what)
{
    if (FAILED(hr)) {
        log_later_finish();
        error_report("rootstock: %s: error 0x%08lx", what, (unsigned long)hr);
        exit(1);
    }
}
#define MUST(name, ...) must(whp.name(__VA_ARGS__), #name)

/* ------------------------------------------------------------ memory --- */

/* An interrupt for the monitor on this vCPU, which looks why there is one */
static void call_monitor(unsigned int index)
{
    WHV_INTERRUPT_CONTROL what = {
        .Type = WHvX64InterruptTypeFixed,
        .DestinationMode = WHvX64InterruptDestinationModePhysical,
        .TriggerMode = WHvX64InterruptTriggerModeEdge,
        .Destination = index,
        .Vector = MONITOR_VECTOR,
    };
    HRESULT hr = whp.WHvRequestInterrupt(rs->partition, &what, sizeof(what));

    /*
     * The vCPU's APIC is off until the monitor has started, which looks once at
     * all there is to know after it turned it on.
     */
    if (qatomic_read(&rs->ready)) {
        must(hr, "WHvRequestInterrupt");
    }
}

/* Calls @fn for the one or two pieces a range has in the virtual machine. */
static void each_piece(uint64_t arm, uint64_t size,
                       void (*fn)(uint64_t at, uint64_t size, uint64_t from,
                                  void *opaque),
                       void *opaque)
{
    uint64_t low = arm < 4 * GiB ? MIN(size, 4 * GiB - arm) : 0;

    if (low) {
        fn((1ULL << rs->low_bit) + arm, low, 0, opaque);
    }
    if (size > low) {
        fn(arm + low, size - low, low, opaque);
    }
}

typedef struct Mapping {
    uint8_t *host;              /* NULL: unmap */
    bool readonly;
    bool plain;                 /* a device's memory that acts as RAM does */
} Mapping;

/* The slot of exactly this range, or NULL. With slots_lock. */
static Slot *find_slot(uint64_t at, uint64_t size)
{
    for (unsigned int n = 0; n < rs->slots->len; n++) {
        Slot *s = &g_array_index(rs->slots, Slot, n);

        if (!s->changing && s->at == at && s->size == size) {
            return s;
        }
    }
    return NULL;
}

/* Gives @slot to the platform and to the book of slots. */
static HRESULT make_slot(Slot slot)
{
    WHV_MAP_GPA_RANGE_FLAGS flags = WHvMapGpaRangeFlagRead |
        WHvMapGpaRangeFlagExecute |
        (slot.readonly ? 0 : WHvMapGpaRangeFlagWrite);
    Slot taken = slot;
    unsigned int n;
    HRESULT hr;

    taken.changing = true;
    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        for (n = 0; n < rs->slots->len; n++) {
            Slot *s = &g_array_index(rs->slots, Slot, n);

            if (s->size == 0) {
                *s = taken;
                break;
            }
        }
        if (n == rs->slots->len) {
            g_array_append_val(rs->slots, taken);
        }
    }
    hr = whp.WHvMapGpaRange(rs->partition, slot.host, slot.at, slot.size,
                            flags);
    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        g_array_index(rs->slots, Slot, n) = FAILED(hr) ? (Slot) { } : slot;
    }
    return hr;
}

/* Takes a slot of exactly this range away; false if there is none. */
static bool drop_slot(uint64_t at, uint64_t size, bool ahead)
{
    unsigned int n;

    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        Slot *s = find_slot(at, size);

        if (!s || s->ahead != ahead) {
            return false;
        }
        n = s - &g_array_index(rs->slots, Slot, 0);
        s->changing = true;
    }
    MUST(WHvUnmapGpaRange, rs->partition, at, size);
    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        g_array_index(rs->slots, Slot, n) = (Slot) { };
    }
    return true;
}

/*
 * Whether a vCPU that came out at @at does the same again. While the platform
 * maps or unmaps a range, accesses there come out, and it says of some that the
 * range is mapped. What is no plain mov can only be done by the vCPU itself.
 */
static bool is_memory(uint64_t at, bool write)
{
    for (;;) {
        bool found = false, changing = false;

        WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
            for (unsigned int n = 0; n < rs->slots->len && !found; n++) {
                Slot *s = &g_array_index(rs->slots, Slot, n);

                found = at - s->at < s->size && !(write && s->readonly);
                changing = found && s->changing;
            }
        }
        if (!changing) {
            return found;
        }
        SwitchToThread();
    }
}

static void map_piece(uint64_t at, uint64_t size, uint64_t from, void *opaque)
{
    Mapping *m = opaque;
    Slot slot = {
        .at = at, .size = size, .plain = m->plain, .readonly = m->readonly,
    };
    HRESULT hr;

    if (!m->host) {
        drop_slot(at, size, false);
        return;
    }
    slot.host = m->host + from;
    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        Slot *s = find_slot(at, size);

        if (s && s->ahead && s->host == slot.host) {
            s->ahead = false;
            return;
        }
    }
    hr = make_slot(slot);
    if (FAILED(hr)) {
        error_report("rootstock: memory of 0x%" PRIx64 " bytes at 0x%" PRIx64
                     ": error 0x%08lx", size, at, (unsigned long)hr);
        exit(1);
    }
}

/*
 * Has Windows bring in [@at, @at + @size) at once. A vCPU that touches it first
 * waits 10 to 20 us for each 4 KiB, and here they take 1 to 2. Only a hint: what
 * isn't brought in here comes by the touch.
 */
static void bring_in(uint64_t at, uint64_t size)
{
    WHV_MEMORY_RANGE_ENTRY range = { .GuestAddress = at, .SizeInBytes = size };
    WHV_ADVISE_GPA_RANGE_POPULATE how = { .AccessType = WHvMemoryAccessWrite };

    whp.WHvAdviseGpaRange(rs->partition, &range, 1,
                          WHvAdviseGpaRangeCodePopulate, &how, sizeof(how));
}

/*
 * Has Windows promise the pieces of the monitor's memory that
 * [@at, @at + @size) lies in, and gives them to the machine. False: it has none
 * to promise now. A PC has so much for all programs, whether they use it or
 * not. So the monitor's is asked for only where it is used.
 */
static bool need_low(uint64_t at, uint64_t size)
{
    for (uint64_t n = at / LOW_PIECE; n * LOW_PIECE < at + size; n++) {
        uint64_t from = n * LOW_PIECE;
        uint64_t len = MIN(rs->low_used - from, LOW_PIECE);

        if (qatomic_load_acquire(&rs->low_made[n])) {
            continue;
        }
        QEMU_LOCK_GUARD(&rs->low_lock);
        if (rs->low_made[n]) {
            continue;
        }
        if (n && rs->refuse) {
            rs->refuse--;
            return false;
        }
        if (!VirtualAlloc(rs->low + from, len, MEM_COMMIT, PAGE_READWRITE)) {
            return false;
        }
        must(make_slot((Slot) { .at = from, .size = len,
                                .host = rs->low + from }),
             "the monitor's memory");
        qatomic_store_release(&rs->low_made[n], true);
        bring_in(from, len);
    }
    return true;
}

/*
 * The vCPU has come to a place of the monitor's that nobody needed before. It
 * goes on once Windows has memory for that. Until then it asks again and again,
 * and does what else is wanted of it: the machine stands still, and loses
 * nothing.
 */
static void low_wanted(uint64_t at)
{
    bool there = need_low(at, 1);

    /* Whoever wants the lock doesn't wait for stderr: log_later(). */
    WITH_QEMU_LOCK_GUARD(&rs->low_lock) {
        if (there && rs->low_waits) {
            log_later("rootstock: there is memory again, and the machine goes "
                      "on");
        } else if (!there && !rs->low_waits) {
            log_later("rootstock: Windows has no memory left. The machine "
                      "stands still until other programs give some back");
        }
        rs->low_waits = !there;
    }
    if (!there) {
        Sleep(LOW_AGAIN);
    }
}

/*
 * Reserves addresses for all the memory that the monitor could get, @most.
 * Devices write below its heap as they are made.
 */
static bool reserve_low(uint64_t most, Error **errp)
{
    rs->low = VirtualAlloc(NULL, most + 2 * MiB, MEM_RESERVE, PAGE_READWRITE);
    if (rs->low) {
        /* So that it could be mapped by large pages */
        rs->low = QEMU_ALIGN_PTR_UP(rs->low, 2 * MiB);
        rs->low_used = most;
    }
    if (!rs->low || !need_low(0, AT_HEAP)) {
        error_setg_win32(errp, GetLastError(),
                         "Windows has no memory for the monitor");
        return false;
    }
    return true;
}

/*
 * Once the machine has all of its own memory: the monitor may use up to a
 * quarter of what Windows can still promise.
 */
static bool limit_low(Error **errp)
{
    MEMORYSTATUSEX is = { .dwLength = sizeof(is) };
    uint64_t least = LOW_LEAST;

    if (!GlobalMemoryStatusEx(&is)) {
        return true;
    }
    if (is.ullAvailPageFile < least) {
        error_setg(errp, "Windows has %" PRIu64 " MiB of memory left beside "
                   "the guest's, and the monitor may need %" PRIu64 " MiB",
                   (uint64_t)is.ullAvailPageFile / MiB, least / MiB);
        return false;
    }
    rs->low_used = MIN(rs->low_used,
                       QEMU_ALIGN_DOWN(MAX(is.ullAvailPageFile / 4, least),
                                       2 * MiB));
    return true;
}

/* Whether [@arm, @arm + @size) is one slot, and not one for tell_plain() */
static bool is_one_slot(uint64_t arm, uint64_t size)
{
    return arm >= 4 * GiB && size && !(arm + size > 1ULL << rs->low_bit) &&
           QEMU_IS_ALIGNED(arm | size, qemu_real_host_page_size());
}

bool rootstock_map_ahead(void *host, uint64_t arm, uint64_t size)
{
    return is_one_slot(arm, size) &&
           SUCCEEDED(make_slot((Slot) { .at = arm, .size = size, .host = host,
                                        .ahead = true }));
}

void rootstock_unmap_ahead(uint64_t arm, uint64_t size)
{
    drop_slot(arm, size, true);
}

bool rootstock_unmap_before_del(uint64_t arm, uint64_t size)
{
    return is_one_slot(arm, size) && drop_slot(arm, size, false);
}

/* The whole pages of memory in @section: false where it has none. */
static bool section_memory(MemoryRegionSection *section, uint64_t *arm,
                           uint64_t *size, Mapping *m)
{
    MemoryRegion *mr = section->mr;
    uint64_t start = section->offset_within_address_space;
    uint64_t end = start + int128_get64(section->size);
    uint64_t page = qemu_real_host_page_size();

    if (!memory_region_is_ram(mr) && !memory_region_is_romd(mr)) {
        return false;
    }
    *arm = ROUND_UP(start, page);
    end = QEMU_ALIGN_DOWN(end, page);
    if (*arm >= end) {
        return false;
    }
    *size = end - *arm;
    m->host = memory_region_get_ram_ptr(mr) + section->offset_within_region +
              (*arm - start);
    m->readonly = mr->readonly || mr->rom_device;
    m->plain = !m->readonly && mr != current_machine->ram &&
               !memory_region_is_ram_device(mr) && start < 4 * GiB;
    return true;
}

/*
 * Tells the monitor where devices have memory that is plain memory of the VM,
 * such as a screen's. ARM's tables call it a device's, so without this the
 * monitor does each access by hand. The guest chooses where a PCI device's is
 * and may move it at any time.
 *
 * All vCPUs are out of the guest. If they are @running otherwise, each gets an
 * interrupt, so that it gives up what it has mapped before it goes on with ARM
 * code.
 */
static void tell_plain(bool running)
{
    MonitorShared *s = shared();
    const MonitorBoot *boot = (const MonitorBoot *)(rs->low + AT_BOOT);
    uint64_t now[ARRAY_SIZE(shared()->plain)][2] = { };
    unsigned int i, n = 0;
    CPUState *cpu;

    if (!rs->booted) {
        return;
    }
    qemu_mutex_lock(&rs->slots_lock);
    for (i = 0; i < rs->slots->len && n < ARRAY_SIZE(now); i++) {
        Slot *slot = &g_array_index(rs->slots, Slot, i);
        uint64_t at = slot->at - (1ULL << rs->low_bit);
        uint64_t end = QEMU_ALIGN_DOWN(at + slot->size, 64 * KiB);

        at = ROUND_UP(at, 64 * KiB);
        if (slot->size == 0 || !slot->plain ||
            slot->at < 1ULL << rs->low_bit || at >= end ||
            (at < boot->firmware.at + boot->firmware.len &&
             boot->firmware.at < end)) {
            continue;
        }
        now[n][0] = at;
        now[n++][1] = end - at;
    }
    qemu_mutex_unlock(&rs->slots_lock);
    if (!memcmp(now, s->plain, sizeof(now))) {
        return;
    }
    memcpy(s->plain, now, sizeof(now));
    qatomic_set(&s->plain_changes, s->plain_changes + 1);
    if (running) {
        CPU_FOREACH(cpu) {
            call_monitor(cpu->cpu_index);
        }
    }
}

static void rootstock_region_add(MemoryListener *listener,
                                 MemoryRegionSection *section)
{
    memory_region_ref(section->mr);
    g_array_append_val(rs->add, *section);
}

static void rootstock_region_del(MemoryListener *listener,
                                 MemoryRegionSection *section)
{
    g_array_append_val(rs->del, *section);
}

static bool any_plain(GArray *sections)
{
    uint64_t arm, size;
    Mapping m;

    for (unsigned int i = 0; i < sections->len; i++) {
        if (section_memory(&g_array_index(sections, MemoryRegionSection, i),
                           &arm, &size, &m) && m.plain) {
            return true;
        }
    }
    return false;
}

static void rootstock_commit(MemoryListener *listener)
{
    /*
     * Memory that a transaction takes away and brings back in another shape
     * must not be missing for a moment: hold all vCPUs out of the guest. So
     * too for tell_plain.
     */
    bool hold = (rs->del->len && rs->add->len) || any_plain(rs->del) ||
                any_plain(rs->add);
    uint64_t arm, size;
    unsigned int i;
    Mapping m;

    if (hold) {
        accel_ioctl_inhibit_begin();
    }
    for (i = 0; i < rs->del->len; i++) {
        MemoryRegionSection *s = &g_array_index(rs->del, MemoryRegionSection,
                                                i);

        if (section_memory(s, &arm, &size, &m)) {
            m.host = NULL;
            each_piece(arm, size, map_piece, &m);
        }
    }
    for (i = 0; i < rs->add->len; i++) {
        MemoryRegionSection *s = &g_array_index(rs->add, MemoryRegionSection,
                                                i);

        if (section_memory(s, &arm, &size, &m)) {
            if (arm + size > 1ULL << rs->low_bit) {
                error_report("rootstock: memory at 0x%" PRIx64 " to 0x%" PRIx64
                             " is past the %u bits of physical address this "
                             "host gives a guest", arm, arm + size,
                             rs->low_bit);
                exit(1);
            }
            each_piece(arm, size, map_piece, &m);
        }
    }
    if (hold) {
        tell_plain(true);
        accel_ioctl_inhibit_end();
    }
    for (i = 0; i < rs->del->len; i++) {
        memory_region_unref(g_array_index(rs->del, MemoryRegionSection, i).mr);
    }
    g_array_set_size(rs->del, 0);
    g_array_set_size(rs->add, 0);
}

/* The platform is not asked what the guest wrote: all counts as written. */
static void rootstock_log_sync(MemoryListener *listener,
                               MemoryRegionSection *section)
{
    memory_region_set_dirty(section->mr, section->offset_within_region,
                            int128_get64(section->size));
}

/* No doorbells: each is an access to a device, and QEMU sets its event. */
static MemoryListener rootstock_listener = {
    .name = "rootstock",
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
    .region_add = rootstock_region_add,
    .region_del = rootstock_region_del,
    .commit = rootstock_commit,
    .log_sync = rootstock_log_sync,
};

/* -------------------------------------------------------- interrupts --- */

void rootstock_set_gic(DeviceState *gic, unsigned int spis)
{
    g_assert(spis <= 64 * ARRAY_SIZE(shared()->level));
    rs->gic = SYS_BUS_DEVICE(gic);
    rs->spis = spis;
}

uint32_t rootstock_msi_spi(uint64_t address, uint32_t data)
{
    return gicv2m_msi_intid(address, data);
}

void rootstock_set_engine(uint64_t at, uint32_t intid)
{
    rs->engine.at = at;
    rs->engine.spi = intid - GIC_INTERNAL;
}

void rootstock_add_engine_key(unsigned int name, const uint8_t *key,
                              size_t len)
{
    MonitorEngineKey *to = &rs->engine.key[rs->engine.keys++];

    g_assert(rs->engine.keys <= ARRAY_SIZE(rs->engine.key) &&
             len <= sizeof(to->key));
    to->name = name;
    to->bits = len * 8;
    memcpy(to->key, key, len);
}

/* The monitor of one vCPU takes the lines for all. */
static void tell_of_lines(void)
{
    call_monitor(qatomic_read(&shared()->irq_cpu));
}

void rootstock_set_spi(uint32_t intid, bool level)
{
    MonitorShared *s = shared();

    if (move_line(s->level, s->raised, intid - GIC_INTERNAL, level)) {
        tell_of_lines();
    }
}

void rootstock_pulse_spi(uint32_t intid)
{
    if (pulse_line(shared()->raised, intid - GIC_INTERNAL)) {
        tell_of_lines();
    }
}

/* ----------------------------------------------- the monitor's start --- */

/*
 * Where the ARM machine's firmware lies, if the first instruction is not in its
 * RAM.
 */
static MonitorSpan firmware_span(MemoryRegion *ram, uint64_t entry)
{
    MemoryRegionSection s = memory_region_find(get_system_memory(), entry, 1);
    MonitorSpan span = { 0, 0 };
    uint64_t arm, size;
    Mapping m;

    if (!s.mr) {
        return span;
    }
    if (s.mr != ram) {
        MemoryRegionSection all = memory_region_find(
            get_system_memory(),
            s.offset_within_address_space - s.offset_within_region,
            memory_region_size(s.mr));

        if (all.mr == s.mr && section_memory(&all, &arm, &size, &m) &&
            arm + size <= 4 * GiB) {
            span = (MonitorSpan) { arm, size };
        }
        if (all.mr) {
            memory_region_unref(all.mr);
        }
    }
    memory_region_unref(s.mr);
    return span;
}

/*
 * How much memory the monitor gets, for translated code and what it knows of
 * it: half of what the host has beside the guest's RAM.
 */
static uint64_t monitor_memory(uint64_t guest)
{
    uint64_t host = qemu_get_host_physmem();
    uint64_t half = host > guest ? (host - guest) / 2 : 0;

    return QEMU_ALIGN_DOWN(MIN(MAX(half, LOW_LEAST), LOW_SIZE), 2 * MiB);
}

/*
 * For a machine at its start or reset, @wide is MONITOR_MAY_WIDEN. Else it's for
 * the same machine in a new monitor: what QEMU's copies of the registers say is
 * no matter then, and the lines stay as they are, as a device may move one at
 * any time.
 */
static void write_boot(uint32_t wide)
{
    const bool wider = wide != MONITOR_MAY_WIDEN;
    MachineState *ms = current_machine;
    CPUARMState *env = cpu_env(first_cpu);
    ARMCPU *cpu = ARM_CPU(first_cpu);
    MonitorImageHeader *image = (MonitorImageHeader *)rs->image;
    MonitorBoot *boot = (MonitorBoot *)(rs->low + AT_BOOT);
    const MonitorBoot was = *boot;
    size_t lines = offsetof(MonitorShared, irq_cpu);
    /* The heap goes to here, the rest is for code. */
    uint64_t cache = ROUND_UP(rs->low_used / 2 + AT_HEAP, 2 * MiB);
    MemoryRegionSection ram;

    if (!rs->gic || rs->gic->mmio[0].addr == (hwaddr)-1 ||
        rs->gic->mmio[1].addr == (hwaddr)-1) {
        error_report("rootstock: the machine %s has no GICv3",
                     MACHINE_GET_CLASS(ms)->name);
        exit(1);
    }
    ram = memory_region_find(ms->ram, 0, 1);
    g_assert(ram.mr);

    memset(rs->low + AT_IMAGE, 0, image->memory);
    memcpy(rs->low + AT_IMAGE, rs->image, rs->image_size);
    QEMU_BUILD_BUG_ON(offsetof(MonitorShared, level) != 0 ||
                      offsetof(MonitorShared, irq_cpu) !=
                      sizeof(shared()->level) + sizeof(shared()->raised));
    if (!wider) {
        memset(rs->low + AT_SHARED, 0, lines);
    }
    memset(rs->low + AT_SHARED + lines, 0, sizeof(MonitorShared) - lines);
    *boot = (MonitorBoot) {
        .magic = MONITOR_MAGIC,
        .version = MONITOR_VERSION,
        .cpus = ms->smp.cpus,
        .image = { AT_IMAGE, image->memory },
        .heap = { AT_HEAP, cache - AT_HEAP },
        .cache = { cache, rs->low_used - cache },
        .shared = { AT_SHARED, sizeof(MonitorShared) },
        .ram = { ram.offset_within_address_space, ms->ram_size },
        .low_base = 1ULL << rs->low_bit,
        .arm_entry = wider ? was.arm_entry : env->pc,
        .arm_x0 = wider ? was.arm_x0 : rs->x0_set ? rs->x0 : env->xregs[0],
        .counter_hz = cpu->gt_cntfrq_hz,
        .tsc_hz = rs->tsc_hz,
        .apic_hz = rs->apic_hz,
        .pa_bits = rs->low_bit,
        .spis = rs->spis,
        /* Its distributor, and its one region of redistributors */
        .gicd = rs->gic->mmio[0].addr,
        .gicr = rs->gic->mmio[1].addr,
        .firmware = wider ? was.firmware : firmware_span(ram.mr, env->pc),
        .store_len = rs->store_len,
        .engine = rs->engine,
        .cpu_numbers = guest_cpu_numbers(image, rs->monitor),
        .midr = guest_cpu_midr(image, rs->monitor),
        /* Nothing says whether the platform lets the CPU wait by it. */
        .mwait_leaves = 1,
        .wide = wide,
    };
    memory_region_unref(ram.mr);
    qatomic_set(&rs->ready, false);
    rs->booted = true;
    tell_plain(false);

    qemu_mutex_lock(&rs->log_lock);
    rs->log_seen = 0;
    qemu_mutex_unlock(&rs->log_lock);
}

/* Page tables that give guest-physical 0 to 4 GiB at the same addresses. */
static void write_tables(void)
{
    uint64_t *table = (uint64_t *)(rs->low + AT_TABLES);
    unsigned int i;

    /* The monitor may have added entries of its own before this reset. */
    memset(table, 0, TABLES_SIZE);
    table[0] = (AT_TABLES + 0x1000) | PTE_P | PTE_W;
    for (i = 0; i < 4; i++) {
        table[512 + i] = (AT_TABLES + 0x2000 + i * 0x1000) | PTE_P | PTE_W;
    }
    for (i = 0; i < 4 * 512; i++) {
        table[1024 + i] = i * 2 * MiB | PTE_P | PTE_W | PTE_PS;
    }
}

static WHV_REGISTER_VALUE segment(uint16_t selector, uint16_t attributes,
                                  uint32_t limit)
{
    return (WHV_REGISTER_VALUE) {
        .Segment = {
            .Limit = limit, .Selector = selector, .Attributes = attributes,
        },
    };
}

/* On the vCPU's own thread, which alone runs it */
static void start_vcpu(AccelCPUState *a, unsigned int index)
{
    WHV_REGISTER_VALUE data = segment(0x10, 0xc093, 0xffffffff);
    const struct {
        WHV_REGISTER_NAME name;
        WHV_REGISTER_VALUE value;
    } all[] = {
        { WHvX64RegisterCs, segment(8, 0xa09b, 0xffffffff) },
        { WHvX64RegisterDs, data },
        { WHvX64RegisterEs, data },
        { WHvX64RegisterFs, data },
        { WHvX64RegisterGs, data },
        { WHvX64RegisterSs, data },
        { WHvX64RegisterLdtr, segment(0, 0x82, 0) },
        { WHvX64RegisterTr, segment(0, 0x8b, 0x67) },
        { WHvX64RegisterCr0, { .Reg64 = START_CR0 } },
        { WHvX64RegisterCr3, { .Reg64 = AT_TABLES } },
        { WHvX64RegisterCr4, { .Reg64 = START_CR4 } },
        { WHvX64RegisterEfer, { .Reg64 = START_EFER } },
        { WHvX64RegisterRip, { .Reg64 = AT_IMAGE } },
        { WHvX64RegisterRdi, { .Reg64 = AT_BOOT } },
        { WHvX64RegisterRsi, { .Reg64 = index } },
        { WHvX64RegisterRflags, { .Reg64 = 2 } },
        /* All but the first would wait for a start signal of another one. */
        { WHvRegisterInternalActivityState, { .Reg64 = 0 } },
    };
    WHV_REGISTER_NAME names[ARRAY_SIZE(all)];
    WHV_REGISTER_VALUE values[ARRAY_SIZE(all)];

    /* A new one has the state of a CPU at power on, its APIC's too. */
    if (a->there) {
        MUST(WHvDeleteVirtualProcessor, rs->partition, index);
    }
    MUST(WHvCreateVirtualProcessor, rs->partition, index, 0);
    a->there = true;
    for (unsigned int i = 0; i < ARRAY_SIZE(all); i++) {
        names[i] = all[i].name;
        values[i] = all[i].value;
    }
    MUST(WHvSetVirtualProcessorRegisters, rs->partition, index, names,
         ARRAY_SIZE(all), values);
}

/* --------------------------------------------------------------- log --- */

static void print_log(void)
{
    MonitorShared *s = shared();
    uint64_t end;

    QEMU_LOCK_GUARD(&rs->log_lock);
    end = qatomic_load_acquire(&s->log_end);
    if (end - rs->log_seen > MONITOR_LOG_LEN) {
        rs->log_seen = end - MONITOR_LOG_LEN;
    }
    for (; rs->log_seen < end; rs->log_seen++) {
        char c = qatomic_read(&s->log[rs->log_seen % MONITOR_LOG_LEN]);

        if (c != '\n') {
            g_string_append_c(rs->log_line, g_ascii_isprint(c) ? c : '?');
            continue;
        }
        log_later("rootstock: %s", rs->log_line->str);
        g_string_truncate(rs->log_line, 0);
    }
}

/* The same, and waits until all of it is out: before an end. */
static void finish_log(void)
{
    print_log();
    log_later_finish();
}

static void log_exit(Notifier *n, void *data)
{
    if (rs->booted) {
        finish_log();
    }
}

static void print_vcpu(unsigned int index)
{
    static const WHV_REGISTER_NAME names[] = {
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx,
        WHvX64RegisterRbx, WHvX64RegisterRsp, WHvX64RegisterRbp,
        WHvX64RegisterRsi, WHvX64RegisterRdi, WHvX64RegisterR8,
        WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14,
        WHvX64RegisterR15, WHvX64RegisterRip, WHvX64RegisterRflags,
        WHvX64RegisterCr0, WHvX64RegisterCr2, WHvX64RegisterCr3,
        WHvX64RegisterCr4, WHvX64RegisterEfer,
    };
    static const char *const words[ARRAY_SIZE(names)] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9",
        "r10", "r11", "r12", "r13", "r14", "r15", "rip", "flags", "cr0", "cr2",
        "cr3", "cr4", "efer",
    };
    WHV_REGISTER_VALUE values[ARRAY_SIZE(names)];
    g_autoptr(GString) all = g_string_new(NULL);

    if (FAILED(whp.WHvGetVirtualProcessorRegisters(rs->partition, index, names,
                                                   ARRAY_SIZE(names),
                                                   values))) {
        return;
    }
    for (unsigned int i = 0; i < ARRAY_SIZE(names); i++) {
        g_string_append_printf(all, "%s%s %016" PRIx64, i % 4 ? " " : "\n",
                               words[i], (uint64_t)values[i].Reg64);
    }
    error_report("rootstock: vCPU %u:%s", index, all->str);
}

/* ----------------------------------------------------- running vCPUs --- */

/*
 * The access to a device behind which a vCPU came out. The platform says where
 * and by which bytes, and leaves the instruction to us. The monitor promises a
 * plain `mov` of 1, 2, 4 or 8 bytes between a register and memory.
 */
typedef struct Mov {
    bool write;
    unsigned int bytes;
    unsigned int reg;           /* by the CPU's numbers, which are WHP's too */
    unsigned int len;           /* the instruction's own */
} Mov;

static bool read_mov(const uint8_t *code, unsigned int there, Mov *mov)
{
    unsigned int at = 0, rex = 0, opcode, form, mode, low, base;
    bool is_short;

    /* The longest that is read below, but for the number behind an address */
    if (there < 2) {
        return false;
    }
    is_short = code[at] == 0x66;
    at += is_short;
    if ((code[at] & 0xf0) == 0x40) {
        rex = code[at++];
    }
    if (at + 2 > there) {
        return false;
    }
    opcode = code[at++];
    form = code[at++];
    mode = form >> 6;
    low = base = form & 7;
    if (opcode < 0x88 || opcode > 0x8b || mode == 3) {
        return false;
    }
    mov->write = !(opcode & 2);
    mov->bytes = !(opcode & 1) ? 1 : rex & 8 ? 8 : is_short ? 2 : 4;
    mov->reg = (form >> 3 & 7) | (rex & 4 ? 8 : 0);
    if (mov->bytes == 1 && !rex && mov->reg >= 4) {
        return false;           /* the second byte of a register */
    }
    if (low == 4) {
        /* One more byte for the sum of two registers */
        if (at >= there) {
            return false;
        }
        base = code[at++] & 7;
    }
    at += mode == 1 ? 1 : mode == 2 || base == 5 ? 4 : 0;
    mov->len = at;
    return at <= there;
}

/*
 * So often may one access to memory come out with no other between. Each time
 * its mapping has to have changed at that moment.
 */
#define MAX_AGAINS 1000

/* 0: the vCPU does the access to memory again, or -1 if that has no end. */
static int access_again(AccelCPUState *a, const WHV_RUN_VP_EXIT_CONTEXT *out)
{
    uint64_t rip = out->VpContext.Rip, at = out->MemoryAccess.Gpa;

    if (a->again_rip != rip || a->again_at != at) {
        a->again_rip = rip;
        a->again_at = at;
        a->agains = 0;
    }
    if (++a->agains <= MAX_AGAINS) {
        return 0;
    }
    finish_log();
    error_report("rootstock: the platform doesn't let the monitor reach the "
                 "memory at 0x%" PRIx64 ", which it has mapped (access 0x%x)",
                 at, (unsigned int)out->MemoryAccess.AccessInfo.AsUINT32);
    return -1;
}

/* 0, or -1 if the instruction is none that the monitor promises */
static int do_access(AccelCPUState *a, unsigned int index,
                     const WHV_RUN_VP_EXIT_CONTEXT *out)
{
    const WHV_MEMORY_ACCESS_CONTEXT *access = &out->MemoryAccess;
    uint64_t low = 1ULL << rs->low_bit, at = access->Gpa;
    WHV_REGISTER_NAME names[2] = { WHvX64RegisterRip };
    WHV_REGISTER_VALUE values[2];
    uint8_t data[8];
    uint64_t value;
    Mov mov;

    if (at < rs->low_used && !qatomic_load_acquire(&rs->low_made[at /
                                                               LOW_PIECE])) {
        low_wanted(at);
        return 0;
    }
    if (is_memory(at, access->AccessInfo.AccessType == WHvMemoryAccessWrite)) {
        /* A device's memory may be only reserved where nobody used it yet. */
        if (at >= rs->low_used &&
            first_touch(at >= low ? at - low : at) == FIRST_TOUCH_REFUSED) {
            return 0;
        }
        return access_again(a, out);
    }
    if (!read_mov(access->InstructionBytes,
                  MIN(access->InstructionByteCount,
                      sizeof(access->InstructionBytes)), &mov)) {
        g_autoptr(GString) code = g_string_new(NULL);

        for (int i = 0; i < access->InstructionByteCount; i++) {
            g_string_append_printf(code, " %02x", access->InstructionBytes[i]);
        }
        finish_log();
        error_report("rootstock: the monitor went to 0x%" PRIx64 ", where no "
                     "memory is, by no plain mov:%s", at,
                     code->len ? code->str : " its bytes are not known");
        return -1;
    }
    at = at >= low ? at - low : at;
    /*
     * The same, while its range is only being mapped: QEMU does the access,
     * which may end in the next piece.
     */
    if (first_touch(at) == FIRST_TOUCH_REFUSED ||
        first_touch(at + mov.bytes - 1) == FIRST_TOUCH_REFUSED) {
        return 0;
    }
    names[1] = WHvX64RegisterRax + mov.reg;
    MUST(WHvGetVirtualProcessorRegisters, rs->partition, index, names, 2,
         values);
    if (mov.write) {
        stq_le_p(data, values[1].Reg64);
        address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED,
                            data, mov.bytes);
    } else {
        address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED,
                           data, mov.bytes);
        value = ldn_le_p(data, mov.bytes);
        /* 4 bytes clear what is above them, fewer leave it. */
        if (mov.bytes < 4) {
            value = deposit64(values[1].Reg64, 0, 8 * mov.bytes, value);
        }
        values[1].Reg64 = value;
    }
    values[0].Reg64 = out->VpContext.Rip + mov.len;
    MUST(WHvSetVirtualProcessorRegisters, rs->partition, index, names,
         mov.write ? 1 : 2, values);
    return 0;
}

static const MonitorRegisters *registers(unsigned int index);

/* This vCPU has shown its registers as it is asked to now. */
static bool parks_now(unsigned int index)
{
    uint32_t park = qatomic_read(&shared()->park);
    const MonitorRegisters *r = registers(index);

    return park && (!r || r->parked == park);
}

/* The monitor's `out` to MONITOR_PORT: 0 to go on, -1 to stop the machine. */
static int monitor_call(AccelCPUState *a, unsigned int index, uint32_t call)
{
    if ((call & 0xff) == MONITOR_CALL_READ) {
        store_reads(call >> 8 & 0xff, call >> 16);
        return 0;
    }
    switch (call) {
    case MONITOR_CALL_OFF:
        qatomic_set(&rs->ended, true);
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        return EXCP_INTERRUPT;
    case MONITOR_CALL_RESET:
        qatomic_set(&rs->ended, true);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return EXCP_INTERRUPT;
    case MONITOR_CALL_LOG:
        print_log();
        return 0;
    case MONITOR_CALL_CRASH:
        qatomic_set(&rs->ended, true);
        finish_log();
        error_report("rootstock: the monitor has stopped (vCPU %u)", index);
        return -1;
    case MONITOR_CALL_READY:
        qatomic_set(&rs->ready, true);
        return 0;
    case MONITOR_CALL_SAVE:
        store_call();
        return 0;
    case MONITOR_CALL_WIDER:
        /* It waits for the park as one that sleeps does, or runs on. */
        if (rs->wide == MONITOR_WIDE_SECOND) {
            error_report("rootstock: the monitor asked for more than the "
                         "second way to have 48 bits of address");
            return -1;
        }
        qatomic_set(&rs->wants_wide, true);
        qemu_bh_schedule(rs->widen);
        return 0;
    case MONITOR_CALL_PARKED:
        /* One that is late for the last park goes on, and calls again. */
        if (!parks_now(index)) {
            return 0;
        }
        a->parked = true;
        return EXCP_INTERRUPT;
    case MONITOR_CALL_REFUSED:
        /* The log has the reason in a sentence. */
        qatomic_set(&rs->ended, true);
        finish_log();
        error_report("rootstock: this machine can't run that system");
        qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                               EXIT_FAILURE);
        return EXCP_INTERRUPT;
    default:
        /* It has no saved machine to call for. */
        error_report("rootstock: the monitor made call %u, which this QEMU "
                     "does not know", call);
        return -1;
    }
}

/* What the vCPU came out of the guest for. As monitor_call(), or -1 */
static int handle_exit(AccelCPUState *a, unsigned int index,
                       const WHV_RUN_VP_EXIT_CONTEXT *out)
{
    switch (out->ExitReason) {
    case WHvRunVpExitReasonNone:
        return 0;
    case WHvRunVpExitReasonCanceled:
        return EXCP_INTERRUPT;
    case WHvRunVpExitReasonMemoryAccess:
        return do_access(a, index, out);
    case WHvRunVpExitReasonX64IoPortAccess: {
        const WHV_X64_IO_PORT_ACCESS_CONTEXT *io = &out->IoPortAccess;
        WHV_REGISTER_NAME rip = WHvX64RegisterRip;
        WHV_REGISTER_VALUE behind = {
            .Reg64 = out->VpContext.Rip + out->VpContext.InstructionLength,
        };

        if (io->PortNumber != MONITOR_PORT || !io->AccessInfo.IsWrite ||
            io->AccessInfo.AccessSize != 4 || io->AccessInfo.StringOp ||
            io->AccessInfo.RepPrefix) {
            error_report("rootstock: the monitor used I/O port 0x%x",
                         io->PortNumber);
            return -1;
        }
        MUST(WHvSetVirtualProcessorRegisters, rs->partition, index, &rip, 1,
             &behind);
        return monitor_call(a, index, io->Rax);
    }
    case WHvRunVpExitReasonUnrecoverableException:
        finish_log();
        error_report("rootstock: the monitor faulted in its fault handler");
        return -1;
    default:
        finish_log();
        error_report("rootstock: the platform left with reason 0x%x, which "
                     "this QEMU does not know", out->ExitReason);
        return -1;
    }
}

/* For who holds the guest: on any thread, with no lock. */
static void gate_kick(void *opaque)
{
    CPUState *cpu = opaque;

    whp.WHvCancelRunVirtualProcessor(rs->partition, cpu->cpu_index, 0);
}

/*
 * Has the machine's clocks stand, and its timers with them, while all vCPUs are
 * out of the guest. The platform refuses that if one is not.
 */
static bool clock_stop(void)
{
    return SUCCEEDED(whp.WHvSuspendPartitionTime(rs->partition));
}

/*
 * They go on from where they stood, so there is no time to take off, and nothing
 * of ours compares the host's clock with them. If this fails, they go on with
 * the first vCPU that runs.
 */
static void clock_go_on(int64_t ns)
{
    whp.WHvResumePartitionTime(rs->partition);
}

/*
 * For a machine that is stopped, with all vCPUs out of the guest. Its time of
 * day is then late by the pause. So this is only for a guest that sets it anew
 * as the machine goes on: system/guest-clock.h.
 */
static void clock_pause(void)
{
    if (qemu_guest_sets_clock()) {
        clock_stop();
    }
}

/*
 * Runs until something is to be done under the BQL: what that is comes back
 * from monitor_call(), or is EXCP_INTERRUPT where @leave asks for it, or -1.
 */
static int run_until(CPUState *cpu, const bool *leave)
{
    WHV_RUN_VP_EXIT_CONTEXT out;
    int ret;

    bql_unlock();
    cpu_exec_start(cpu);

    do {
        AccelCPUState *a = cpu->accel;
        unsigned int agains = a->agains;
        HRESULT hr;

        /*
         * Pairs with the store-release in cpu_exit, or in park(). Whoever asks
         * between this and the run cancels that: rootstock_kick_vcpu_thread().
         */
        if (qatomic_load_acquire(leave)) {
            ret = EXCP_INTERRUPT;
            break;
        }
        vcpu_gate_enter(&cpu->accel->gate);
        accel_cpu_ioctl_begin(cpu);
        hr = whp.WHvRunVirtualProcessor(rs->partition, cpu->cpu_index, &out,
                                        sizeof(out));
        accel_cpu_ioctl_end(cpu);
        vcpu_gate_leave(&cpu->accel->gate);
        if (FAILED(hr)) {
            finish_log();
            error_report("rootstock: running a vCPU: error 0x%08lx",
                         (unsigned long)hr);
            ret = -1;
            break;
        }
        ret = handle_exit(a, cpu->cpu_index, &out);
        if (a->agains == agains) {
            a->agains = 0;      /* It came out for something else: it gets on. */
        }
    } while (ret == 0);

    cpu_exec_end(cpu);
    bql_lock();
    /*
     * It may have been let go on between its look at `park` and its `parked`:
     * nobody would wake it then.
     */
    if (cpu->accel->parked && !parks_now(cpu->cpu_index)) {
        cpu->accel->parked = false;
    }
    if (ret < 0) {
        print_vcpu(cpu->cpu_index);
        vm_stop(RUN_STATE_INTERNAL_ERROR);
    }
    return ret;
}

static void run_vcpu(CPUState *cpu)
{
    if (cpu->vcpu_dirty) {
        start_vcpu(cpu->accel, cpu->cpu_index);
        cpu->vcpu_dirty = false;
    }
    run_until(cpu, &cpu->exit_request);
}

/* --------------------------------------------------------- registers --- */

/*
 * The ARM registers are the monitor's. For somebody who wants to see them, all
 * vCPUs park: the monitor writes each one's MonitorRegisters and makes the call
 * MONITOR_CALL_PARKED. It has to be all of them, as one may be waiting for an
 * answer of another. They stay there while the machine is stopped, so that
 * what is seen stays as it is.
 */

/* On @cpu's thread, under the BQL. */
static void park_one(CPUState *cpu, run_on_cpu_data data)
{
    if (!cpu->accel->parked) {
        call_monitor(cpu->cpu_index);
    }
    while (!cpu->accel->parked && !qatomic_read(&rs->park_over) &&
           !qatomic_read(&rs->ended)) {
        if (run_until(cpu, &rs->park_over) < 0) {
            break;
        }
    }
    /*
     * What it was kicked for meanwhile may have been more than this. A vCPU
     * that went back to the guest with it unseen could stay there for ever.
     */
    qatomic_set(&cpu->exit_request, true);
    if (!cpu->accel->parked && !qatomic_read(&rs->ended)) {
        warn_report("rootstock: the monitor did not tell vCPU %d's ARM "
                    "registers in time. The x86 ones:", cpu->cpu_index);
        print_vcpu(cpu->cpu_index);
        rs->park_failed = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    }
    rs->parking--;
    qemu_cond_broadcast(&rs->park_cond);
}

/* Lets the vCPUs go on. Under the BQL. */
static void release(void)
{
    CPUState *cpu;

    qatomic_set(&shared()->park, 0);
    CPU_FOREACH(cpu) {
        cpu->accel->parked = false;
        qemu_cond_broadcast(cpu->halt_cond);
    }
}

/* Where the monitor writes a vCPU's registers, or NULL where it does not. */
static const MonitorRegisters *registers(unsigned int index)
{
    uint64_t at = qatomic_load_acquire(&shared()->registers_at);
    uint64_t size = qatomic_read(&shared()->registers_size);

    if (size < sizeof(MonitorRegisters) || size > MiB || size % 8 ||
        at < AT_IMAGE || at % 8 || at > rs->low_used ||
        size * (index + 1) > rs->low_used - at ||
        !need_low(at, size * (index + 1))) {
        return NULL;
    }
    return (MonitorRegisters *)(rs->low + at + size * index);
}

/* It has parked as it was asked to the last time, and not only before that. */
static bool is_parked(const AccelCPUState *a, unsigned int index)
{
    const MonitorRegisters *r = registers(index);

    return a->parked && r && r->parked == rs->parks;
}

static void copy_registers(CPUState *cpu, const MonitorRegisters *r)
{
    CPUARMState *env = cpu_env(cpu);
    unsigned int i;

    cpu->halted = !r->on;
    if (!r->on) {
        return;
    }
    env->aarch64 = true;
    memcpy(env->xregs, r->x, sizeof(r->x));
    env->pc = r->pc;
    pstate_write(env, r->pstate);
    env->sp_el[0] = r->sp_el0;
    env->sp_el[1] = r->sp_el1;
    env->xregs[31] = r->pstate & PSTATE_SP ? r->sp_el1 : r->sp_el0;
    for (i = 0; i < ARRAY_SIZE(r->v); i++) {
        memcpy(aa64_vfp_qreg(env, i), r->v[i], sizeof(r->v[i]));
    }
    vfp_set_fpcr(env, r->fpcr);
    vfp_set_fpsr(env, r->fpsr);
    env->cp15.tpidr_el[0] = r->tpidr_el0;
    env->cp15.tpidrro_el[0] = r->tpidrro_el0;
    env->cp15.tpidr_el[1] = r->tpidr_el1;
    env->cp15.sctlr_el[1] = r->sctlr;
    env->cp15.tcr_el[1] = r->tcr;
    env->cp15.ttbr0_el[1] = r->ttbr0;
    env->cp15.ttbr1_el[1] = r->ttbr1;
    env->cp15.mair_el[1] = r->mair;
    env->cp15.cpacr_el1 = r->cpacr;
    env->cp15.vbar_el[1] = r->vbar;
    env->cp15.esr_el[1] = r->esr;
    env->cp15.far_el[1] = r->far;
    env->elr_el[1] = r->elr;
    env->banked_spsr[aarch64_banked_spsr_index(1)] = r->spsr;
    env->cp15.par_el[1] = r->par;
    env->cp15.contextidr_el[1] = r->contextidr;
}

/* How long the monitor may take, in ms. It is asked between two instructions */
#define PARK_TIME 2000
/* Where a vCPU was too late nobody waits for it again so soon. */
#define PARK_AGAIN 30000

/* False: they can't be asked to. True: those that were not too late are. */
static bool park_all(void)
{
    int64_t end = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + PARK_TIME, left;
    CPUState *cpu;

    if (qatomic_read(&rs->ended) || rs->parking) {
        return false;
    }
    CPU_FOREACH(cpu) {
        /* Not started, or the monitor has not said that it can do it */
        if (cpu->vcpu_dirty || !registers(cpu->cpu_index)) {
            return false;
        }
    }

    /*
     * Some may have parked the last time, when another was too late. The
     * monitor has the state of the machine once all have by one number, and
     * counts how often it is called by that: so all are asked anew, each once.
     */
    CPU_FOREACH(cpu) {
        cpu->accel->parked = false;
    }
    rs->park_failed = 0;
    qatomic_set(&rs->park_over, false);
    rs->parks = rs->parks + 1 ?: 1;
    qatomic_set(&shared()->park, rs->parks);
    CPU_FOREACH(cpu) {
        rs->parking++;
        async_run_on_cpu(cpu, park_one, RUN_ON_CPU_NULL);
    }
    while (rs->parking) {
        left = end - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        if (left > 0) {
            qemu_cond_timedwait_bql(&rs->park_cond, left);
            continue;
        }
        qatomic_store_release(&rs->park_over, true);
        CPU_FOREACH(cpu) {
            qemu_cpu_kick(cpu);
        }
        qemu_cond_timedwait_bql(&rs->park_cond, 10);
    }
    return true;
}

/*
 * Reads the registers of all vCPUs into QEMU's copies. What cannot be read
 * stays as it was: at a start that is the state there.
 */
static void park(void)
{
    CPUState *cpu;

    if (!park_all()) {
        return;
    }
    CPU_FOREACH(cpu) {
        if (cpu->accel->parked) {
            copy_registers(cpu, registers(cpu->cpu_index));
        }
    }
    if (runstate_is_running()) {
        release();
    } else {
        /* Each time: a vCPU that ran for this has let them go on. */
        clock_pause();
    }
}

/* ------------------------------------------------------------- vCPUs --- */

static void state_changed(void *opaque, bool running, RunState state)
{
    if (running) {
        clock_go_on(0);
        release();
        if (qatomic_read(&rs->wants_wide)) {
            qemu_bh_schedule(rs->widen);
        }
    } else if (state != RUN_STATE_SHUTDOWN &&
               state != RUN_STATE_INTERNAL_ERROR) {
        park();
    }
}

static void *vcpu_thread(void *arg)
{
    CPUState *cpu = arg;

    rcu_register_thread();
    bql_lock();
    qemu_thread_get_self(cpu->thread);
    cpu->thread_id = qemu_get_thread_id();
    current_cpu = cpu;
    cpu->accel = g_new0(AccelCPUState, 1);
    vcpu_gate_add(&cpu->accel->gate, cpu);
    cpu->vcpu_dirty = true;
    cpu_thread_signal_created(cpu);
    qemu_guest_random_seed_thread_part2(cpu->random_seed);

    do {
        qemu_process_cpu_events(cpu);
        if (!cpu_can_run(cpu)) {
            continue;
        }
        if (!cpu->accel->parked) {
            run_vcpu(cpu);
        } else if (cpu_work_list_empty(cpu)) {
            qemu_cond_wait_bql(cpu->halt_cond);
        }
    } while (!cpu->unplug || cpu_can_run(cpu));

    vcpu_gate_remove(&cpu->accel->gate);
    if (cpu->accel->there) {
        MUST(WHvDeleteVirtualProcessor, rs->partition, cpu->cpu_index);
    }
    g_free(cpu->accel);
    cpu->accel = NULL;
    cpu_thread_signal_destroyed(cpu);
    bql_unlock();
    rcu_unregister_thread();
    return NULL;
}

static void rootstock_create_vcpu_thread(CPUState *cpu)
{
    char name[VCPU_THREAD_NAME_SIZE];

    snprintf(name, sizeof(name), "CPU %d/RS", cpu->cpu_index);
    qemu_thread_create(cpu->thread, name, vcpu_thread, cpu,
                       QEMU_THREAD_JOINABLE);
}

/*
 * One that is not in the guest at this moment leaves its next run at once, so
 * none is missed.
 */
static void rootstock_kick_vcpu_thread(CPUState *cpu)
{
    if (!qemu_cpu_is_self(cpu)) {
        /* It fails where there is no such vCPU yet, which then isn't inside. */
        whp.WHvCancelRunVirtualProcessor(rs->partition, cpu->cpu_index, 0);
    }
}

/* A vCPU the guest has not powered on waits in the monitor, not here. */
static bool rootstock_cpu_thread_is_idle(CPUState *cpu)
{
    return false;
}

/* Has the monitor go on from there instead of beginning with a reset. */
static void go_on_from(const uint8_t *state, uint32_t len)
{
    MonitorBoot *boot = (MonitorBoot *)(rs->low + AT_BOOT);

    boot->state = (MonitorSpan) { AT_STATE, ROUND_UP(len, 4 * KiB) };
    memset(rs->low + AT_STATE, 0, boot->state.len);
    memcpy(rs->low + AT_STATE, state, len);
}

/*
 * A new monitor, once all vCPUs are out of the guest. @wide: write_boot(). It
 * goes on from @state, or begins with a reset if that is NULL.
 */
static void new_monitor(uint32_t wide, const uint8_t *state, uint32_t len)
{
    store_hold(INT_MAX);
    rs->ended = false;
    rs->park_failed = 0;
    qatomic_set(&rs->wants_wide, false);
    rs->not_wide = 0;
    write_tables();
    write_boot(wide);
    rs->wide = wide;
    if (state) {
        go_on_from(state, len);
    }
    store_go_on();
}

/* All vCPUs are out of the guest. The first one is told of a reset first. */
static void rootstock_synchronize_post_reset(CPUState *cpu)
{
    if (cpu == first_cpu) {
        new_monitor(MONITOR_MAY_WIDEN, NULL, 0);
    }
    cpu->vcpu_dirty = true;
    cpu->accel->parked = false;
}

/*
 * The monitor's state once all vCPUs have parked, for a monitor that goes on
 * from there. NULL: there is none, and @errp says why.
 */
static const uint8_t *parked_state(uint32_t *size, Error **errp)
{
    uint64_t at = shared()->state_at, len = shared()->state_len;
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        if (cpu->vcpu_dirty || !registers(cpu->cpu_index)) {
            error_setg(errp, "the VM has only just been started, and can't be "
                       "made anew yet");
            return NULL;
        }
        if (!is_parked(cpu->accel, cpu->cpu_index)) {
            error_setg(errp, "vCPU %d has not come to a stop between two "
                       "instructions", cpu->cpu_index);
            return NULL;
        }
    }
    if (!len || len > MONITOR_STATE_LEN || at < AT_IMAGE ||
        at > rs->low_used - len || !need_low(at, len)) {
        error_setg(errp, "the monitor has not saved its state");
        return NULL;
    }
    *size = len;
    return rs->low + at;
}

/*
 * A kernel with 48 bits of address in each half has begun, as those of most
 * Linux distributions are. For that the monitor lays out its memory in another
 * way, so another one takes the machine over: from the state that this one has
 * once all vCPUs are parked, as if the machine had been saved and loaded. The
 * guest's memory, the devices and the translation file stay as they are.
 *
 * If the machine has just been stopped that comes first, for a save it may be,
 * and this once it runs again. A reset begins with a monitor that may be asked
 * for it.
 */
static void widen(void *opaque)
{
    enum { TRIES = 5, AGAIN = 1 };                      /* seconds */
    static QEMUTimer *again;
    g_autofree uint8_t *state = NULL;
    const uint8_t *there = NULL;
    Error *err = NULL;
    uint32_t len = 0;
    CPUState *cpu;

    if (!qatomic_read(&rs->wants_wide) || !runstate_is_running()) {
        return;
    }
    if (park_all()) {
        there = parked_state(&len, &err);
    } else {
        error_setg(&err, "its vCPUs could not be stopped");
    }
    if (qatomic_read(&rs->ended) || !runstate_is_running()) {
        /* Somebody else has the machine now, and lets the vCPUs go on. */
        error_free(err);
        return;
    }
    if (!there) {
        release();
        if (++rs->not_wide < TRIES) {
            error_free(err);
            if (!again) {
                again = timer_new_ms(QEMU_CLOCK_REALTIME, widen, NULL);
            }
            timer_mod(again, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                             AGAIN * 1000);
            return;
        }
        if (rs->wide == MONITOR_WIDE) {
            /* This monitor goes on too, with programs that are slow. */
            qatomic_set(&rs->wants_wide, false);
            error_prepend(&err, "rootstock: programs run slower in this guest "
                          "until its next start, as the machine can't be made "
                          "anew: ");
            warn_report_err(err);
            return;
        }
        error_prepend(&err, "rootstock: this guest needs 48 bits of address, "
                      "and the machine can't be made anew for that: ");
        error_report_err(err);
        vm_stop(RUN_STATE_INTERNAL_ERROR);
        return;
    }
    state = g_memdup2(there, len);
    print_log();

    /* Whoever asked for it asked this monitor, however many they were. */
    new_monitor(rs->wide == MONITOR_MAY_WIDEN ? MONITOR_WIDE
                                              : MONITOR_WIDE_SECOND,
                state, len);
    CPU_FOREACH(cpu) {
        cpu->vcpu_dirty = true;
    }
    release();
}

static void rootstock_synchronize_nothing(CPUState *cpu)
{
}

/*
 * Once they are here they stay until the machine runs again, with what a
 * debugger may have written over them, which the guest never sees.
 */
static void rootstock_synchronize_state(CPUState *cpu)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    /*
     * A vCPU's own thread, in a device's work, cannot wait for the others. And
     * whoever asks for one vCPU after the other waits for one that hangs only
     * once: the copies are then as they were read, or never were.
     */
    if (!current_cpu && !cpu->accel->parked &&
        (!rs->park_failed || now - rs->park_failed > PARK_AGAIN)) {
        park();
    }
}

static int rootstock_insert_breakpoint(CPUState *cpu, GdbBreakpointType type,
                                       vaddr addr, vaddr len)
{
    return -ENOSYS;
}

static void rootstock_accel_ops_class_init(ObjectClass *oc, const void *data)
{
    AccelOpsClass *ops = ACCEL_OPS_CLASS(oc);

    ops->create_vcpu_thread = rootstock_create_vcpu_thread;
    ops->kick_vcpu_thread = rootstock_kick_vcpu_thread;
    ops->cpu_thread_is_idle = rootstock_cpu_thread_is_idle;
    ops->handle_interrupt = generic_handle_interrupt;
    ops->synchronize_post_reset = rootstock_synchronize_post_reset;
    ops->synchronize_post_init = rootstock_synchronize_nothing;
    ops->synchronize_state = rootstock_synchronize_state;
    ops->synchronize_pre_loadvm = rootstock_synchronize_nothing;
    ops->insert_gdbstub_breakpoint = rootstock_insert_breakpoint;
    ops->remove_gdbstub_breakpoint = rootstock_insert_breakpoint;
}

/* ------------------------------------------------------- the machine --- */

static bool load_monitor(Error **errp)
{
    const char *name = rs->monitor ?: "rootstock.bin";
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    g_autoptr(GError) err = NULL;
    MonitorImageHeader *h;

    if (!path) {
        error_setg(errp, "the monitor '%s' was not found", name);
        return false;
    }
    if (!g_file_get_contents(path, (char **)&rs->image, &rs->image_size,
                             &err)) {
        error_setg(errp, "%s", err->message);
        return false;
    }
    h = (MonitorImageHeader *)rs->image;
    if (rs->image_size < sizeof(*h) || h->magic != MONITOR_MAGIC) {
        error_setg(errp, "'%s' is not a Rootstock monitor", path);
        return false;
    }
    if (h->version != MONITOR_VERSION) {
        error_setg(errp, "the monitor '%s' speaks version %u of the interface, "
                   "and this QEMU version %u: take both from the same time",
                   path, h->version, MONITOR_VERSION);
        return false;
    }
    if (h->memory < rs->image_size || h->memory > AT_HEAP - AT_IMAGE) {
        error_setg(errp, "the monitor '%s' says it takes %" PRIu64 " bytes "
                   "of memory", path, h->memory);
        return false;
    }
    return true;
}

static bool load_platform(Error **errp)
{
    HMODULE dll = LoadLibraryExA("WinHvPlatform.dll", NULL,
                                 LOAD_LIBRARY_SEARCH_SYSTEM32);
    const char *missing = NULL;
    WHV_CAPABILITY there = { };

    if (dll) {
#define LOAD(name) \
        whp.name = (typeof(whp.name))(void *)GetProcAddress(dll, #name); \
        missing = whp.name ? missing : #name;
        PLATFORM(LOAD)
#undef LOAD
    }
    if (!dll) {
        error_setg(errp, "Windows has no WinHvPlatform.dll: turn on the "
                   "Windows feature \"Windows Hypervisor Platform\", and "
                   "restart the PC");
        return false;
    }
    if (missing) {
        error_setg(errp, "this Windows is too old, as it has no %s: it takes "
                   "Windows 10, version 20H2, or later, and only Windows 11 "
                   "has been tried", missing);
        return false;
    }
    if (FAILED(whp.WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &there,
                                    sizeof(there), NULL)) ||
        !there.HypervisorPresent) {
        error_setg(errp, "this Windows runs no hypervisor: turn on the "
                   "CPU's virtualization in the PC's BIOS, and the Windows "
                   "feature \"Windows Hypervisor Platform\"");
        return false;
    }
    return true;
}

static bool set_property(WHV_PARTITION_PROPERTY_CODE code, const void *value,
                         uint32_t len, const char *what, Error **errp)
{
    HRESULT hr = whp.WHvSetPartitionProperty(rs->partition, code, value, len);

    if (FAILED(hr)) {
        error_setg(errp, "Windows gives no virtual machine with %s: error "
                   "0x%08lx", what, (unsigned long)hr);
        return false;
    }
    return true;
}

static bool open_platform(MachineState *ms, Error **errp)
{
    uint32_t cpus = ms->smp.max_cpus, eax, ebx, ecx, edx;
    WHV_X64_LOCAL_APIC_EMULATION_MODE apic =
        WHvX64LocalApicEmulationModeX2Apic;
    WHV_X64_CPUID_RESULT power = { .Function = 0x80000007 };
    WHV_CAPABILITY clock = { };
    HRESULT hr;

    if (!load_platform(errp)) {
        return false;
    }
    hr = whp.WHvGetCapability(WHvCapabilityCodeProcessorClockFrequency, &clock,
                              sizeof(clock), NULL);
    if (FAILED(hr) || !clock.ProcessorClockFrequency) {
        error_setg(errp, "Windows gives no rate of the time-stamp counter: "
                   "error 0x%08lx", (unsigned long)hr);
        return false;
    }
    rs->tsc_hz = clock.ProcessorClockFrequency;

    /* Only a CPU without a TSC deadline timer needs it: check_guest_cpu(). */
    hr = whp.WHvGetCapability(WHvCapabilityCodeInterruptClockFrequency, &clock,
                              sizeof(clock), NULL);
    rs->apic_hz = FAILED(hr) ? 0 : clock.InterruptClockFrequency;

    /*
     * The platform's CPUID never says that the counter has one rate, and the
     * monitor asks for that. The host's own CPUID does: check_cpu().
     */
    __cpuid(0x80000007, eax, ebx, ecx, edx);
    power.Eax = eax;
    power.Ebx = ebx;
    power.Ecx = ecx;
    power.Edx = edx;

    hr = whp.WHvCreatePartition(&rs->partition);
    if (FAILED(hr)) {
        error_setg(errp, "Windows gives no virtual machine: error 0x%08lx",
                   (unsigned long)hr);
        return false;
    }
    if (!set_property(WHvPartitionPropertyCodeProcessorCount, &cpus,
                      sizeof(cpus), "so many CPUs", errp) ||
        !set_property(WHvPartitionPropertyCodeLocalApicEmulationMode, &apic,
                      sizeof(apic), "x2APICs", errp) ||
        !set_property(WHvPartitionPropertyCodeCpuidResultList, &power,
                      sizeof(power), "a CPUID of ours", errp)) {
        return false;
    }
    hr = whp.WHvSetupPartition(rs->partition);
    if (FAILED(hr)) {
        error_setg(errp, "Windows sets up no virtual machine: error 0x%08lx",
                   (unsigned long)hr);
        return false;
    }

    /*
     * The top half of the guest-physical addresses is for the ARM machine's
     * first 4 GiB, the rest for its other addresses. More than 40 bits would
     * be no use: macOS maps no more.
     */
    __cpuid(0x80000008, eax, ebx, ecx, edx);
    rs->low_bit = MIN((eax & 0xff) - 1, 40);
    return true;
}

/* What the host's own CPUID says */
static Leaf leaf(uint32_t function)
{
    Leaf l = { };

    if (function <= __get_cpuid_max(function & 0x80000000, NULL)) {
        __cpuid_count(function, 0, l.eax, l.ebx, l.ecx, l.edx);
    }
    if (function == 1) {
        /* The APIC is the platform's: check_guest_cpu(). */
        l.ecx |= 1 << 21;
    }
    return l;
}

/* Why guest_leaf() got no answer */
static HRESULT guest_said;

/* What the monitor's CPUID says, once there is a vCPU 0 */
static Leaf guest_leaf(uint32_t function)
{
    WHV_CPUID_OUTPUT l = { };
    HRESULT hr = whp.WHvGetVirtualProcessorCpuidOutput(rs->partition, 0,
                                                       function, 0, &l);

    if (FAILED(hr)) {
        guest_said = hr;
        return (Leaf) { };
    }
    return (Leaf) { l.Eax, l.Ebx, l.Ecx, l.Edx };
}

/*
 * The platform may give a virtual machine less than the CPU has. And KVM makes
 * a TSC deadline timer for a CPU without one, as AMD's, and the platform not:
 * there the monitor has the APIC's timer count down, at the rate it is told.
 */
static bool check_guest_cpu(Error **errp)
{
    const MonitorImageHeader *image = (const MonitorImageHeader *)rs->image;
    bool has_deadline;
    const char *lacks;

    /* Each reset makes a new one. */
    MUST(WHvCreateVirtualProcessor, rs->partition, 0, 0);
    lacks = cpu_lacks(guest_leaf);
    has_deadline = guest_leaf(1).ecx & 1 << 24;
    MUST(WHvDeleteVirtualProcessor, rs->partition, 0);
    if (FAILED(guest_said)) {
        error_setg(errp, "Windows doesn't say what CPU a virtual machine has: "
                   "error 0x%08lx", (unsigned long)guest_said);
        return false;
    }
    if (lacks) {
        error_setg(errp, "Windows gives a virtual machine no %s on this PC",
                   lacks);
        return false;
    }
    lacks = timer_lacks(has_deadline, rs->apic_hz, image->own_cpus);
    if (lacks) {
        error_setg(errp, "Windows gives a virtual machine no TSC deadline "
                   "timer on this PC, and %s", lacks);
    }
    return !lacks;
}

/*
 * For whole_check_once(): the file of this very CPU with the microcode that it
 * has now, but for the test's version.
 */
static char *cpu_place(void)
{
    g_autofree char *name = NULL;
    uint64_t microcode = 0;
    DWORD size = sizeof(microcode);

    RegGetValueA(HKEY_LOCAL_MACHINE,
                 "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                 "Update Revision", RRF_RT_REG_BINARY, NULL, &microcode, &size);
    name = g_strdup_printf("%08x-%08x-%" PRIx64, leaf(0).ebx, leaf(1).eax,
                           microcode);
    /* The user's own data, not the cache, which belongs to the browser */
    return g_build_filename(g_get_user_data_dir(), "rootstock", "cpus", name,
                            NULL);
}

/* The machine is there, and its first reset is to come. */
static void machine_done(Notifier *n, void *data)
{
    Error *err = NULL;

    if (!limit_low(&err)) {
        error_reportf_err(err, "rootstock: ");
        exit(1);
    }
    info_report("rootstock: the monitor may use %" PRIu64 " MiB",
                rs->low_used / MiB);
    if (rs->store_path && *rs->store_path) {
        rs->store_len = store_open(rs->store_path, rs->store_limit,
                                   &(StoreMemory) {
                                       .low = rs->low,
                                       .from = AT_HEAP,
                                       .to = rs->low_used,
                                       .shared = shared(),
                                       .need = need_low,
                                   }, &err);
        if (!rs->store_len) {
            warn_reportf_err(err, "rootstock: no translation file: ");
        }
    }
}

static int rootstock_init_machine(AccelState *as, MachineState *ms)
{
    static Notifier notifier = { .notify = log_exit };
    static Notifier done = { .notify = machine_done };
    static Error *no_saving;
    Error *err = NULL;

    rs = ROOTSTOCK_ACCEL(as);
    object_property_add_child(OBJECT(ms), "rootstock", OBJECT(rs));
    accel_blocker_init();
    vcpu_gate_init(gate_kick);
    vcpu_gate_set_clock(CLOCK_STOPS_AFTER, clock_stop, clock_go_on);
    qemu_mutex_init(&rs->log_lock);
    qemu_cond_init(&rs->park_cond);
    rs->widen = qemu_bh_new(widen, NULL);
    qemu_add_vm_change_state_handler_prio(state_changed, NULL, INT_MAX);
    /* The debugger may look, but not step: it is not let in without this. */
    as->gdbstub.sstep_flags = SSTEP_ENABLE;
    rs->log_line = g_string_new(NULL);
    qemu_mutex_init(&rs->slots_lock);
    qemu_mutex_init(&rs->low_lock);
    rs->slots = g_array_new(false, true, sizeof(Slot));
    rs->add = g_array_new(false, true, sizeof(MemoryRegionSection));
    rs->del = g_array_new(false, true, sizeof(MemoryRegionSection));

    if (ms->smp.max_cpus > MONITOR_MAX_CPUS) {
        error_report("rootstock: a machine has at most %d CPUs",
                     MONITOR_MAX_CPUS);
        return -EINVAL;
    }
    if (rs->check && !strcmp(rs->check, "abi")) {
        load_monitor(&err);
        tell_check(rs->check, leaf, NULL, err);
    }
    if (!load_monitor(&err) || !check_cpu(leaf, &err) ||
        !open_platform(ms, &err) || !check_guest_cpu(&err)) {
        if (rs->check) {
            tell_check(rs->check, leaf, NULL, err);
        }
        error_reportf_err(err, "rootstock: ");
        return -EINVAL;
    }
    if (rs->check) {
        tell_check(rs->check, leaf, cpu_place(), NULL);
    }
    error_setg(&no_saving, "Rootstock can't save a machine on Windows yet");
    migrate_add_blocker(&no_saving, &error_fatal);

    if (!reserve_low(monitor_memory(ms->ram_size), &err)) {
        error_reportf_err(err, "rootstock: ");
        return -ENOMEM;
    }
    qemu_add_machine_init_done_notifier(&done);
    qemu_add_exit_notifier(&notifier);
    memory_listener_register(&rootstock_listener, &address_space_memory);
    return 0;
}

static char *rootstock_get_monitor(Object *obj, Error **errp)
{
    return g_strdup(ROOTSTOCK_ACCEL(obj)->monitor ?: "");
}

static void rootstock_set_monitor(Object *obj, const char *value, Error **errp)
{
    RootstockState *s = ROOTSTOCK_ACCEL(obj);

    g_free(s->monitor);
    s->monitor = g_strdup(value);
}

static char *rootstock_get_store(Object *obj, Error **errp)
{
    return g_strdup(ROOTSTOCK_ACCEL(obj)->store_path ?: "");
}

static void rootstock_set_store(Object *obj, const char *value, Error **errp)
{
    RootstockState *s = ROOTSTOCK_ACCEL(obj);

    g_free(s->store_path);
    s->store_path = g_strdup(value);
}

static void rootstock_store_size(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_size(v, name, &ROOTSTOCK_ACCEL(obj)->store_limit, errp);
}

static void rootstock_set_check(Object *obj, const char *value, Error **errp)
{
    if (strcmp(value, "on") && strcmp(value, "abi") &&
        !g_ascii_isdigit(*value)) {
        error_setg(errp, "check is `on`, `abi` or a version of macOS");
        return;
    }
    g_free(ROOTSTOCK_ACCEL(obj)->check);
    ROOTSTOCK_ACCEL(obj)->check = g_strdup(value);
}

static void rootstock_x_refuse(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &ROOTSTOCK_ACCEL(obj)->refuse, errp);
}

static void rootstock_x0(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    RootstockState *s = ROOTSTOCK_ACCEL(obj);

    s->x0_set = visit_type_uint64(v, name, &s->x0, errp);
}

static void rootstock_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    /* As on Linux: macOS draws no more than 250 moves a second. */
    static GlobalProperty compat[] = {
        { "usb-vmapple-tablet", "move-hold-us", "4000" },
    };

    ac->name = "Rootstock";
    ac->init_machine = rootstock_init_machine;
    ac->allowed = &rootstock_allowed;
    ac->compat_props = g_ptr_array_new();
    compat_props_add(ac->compat_props, compat, G_N_ELEMENTS(compat));
    object_class_property_add_str(oc, "monitor", rootstock_get_monitor,
                                  rootstock_set_monitor);
    object_class_property_set_description(oc, "monitor",
        "The file of the monitor that translates the guest");
    object_class_property_add_str(oc, "store", rootstock_get_store,
                                  rootstock_set_store);
    object_class_property_set_description(oc, "store",
        "The file that keeps the VM's translated code, made if missing (by "
        "default none)");
    object_class_property_add(oc, "store-size", "size", &size_type_info,
                              rootstock_store_size, rootstock_store_size,
                              NULL, NULL);
    object_class_property_set_description(oc, "store-size",
        "The size that file does not grow past (by default 64G, or a tenth "
        "of what its disk has free)");
    object_class_property_add_str(oc, "check", NULL, rootstock_set_check);
    object_class_property_set_description(oc, "check",
        "Say in a sentence whether this host can run Rootstock (`on`), or a "
        "macOS of a version on it (`27.3`), or whether the monitor and this "
        "QEMU go together (`abi`), and end");
    object_class_property_add(oc, "x-refuse", "uint32", &uint32_type_info,
                              NULL, rootstock_x_refuse, NULL, NULL);
    object_class_property_set_description(oc, "x-refuse",
        "For a test: as if Windows refused the monitor's memory so many times");
    object_class_property_add(oc, "x-x0", "uint64", &uint64_type_info,
                              NULL, rootstock_x0, NULL, NULL);
    object_class_property_set_description(oc, "x-x0",
        "X0 at the first ARM instruction, for the monitor's tests");
}

static const TypeInfo rootstock_types[] = {
    {
        .name = TYPE_ROOTSTOCK_ACCEL,
        .parent = TYPE_ACCEL,
        .instance_size = sizeof(RootstockState),
        .class_init = rootstock_accel_class_init,
    }, {
        .name = ACCEL_OPS_NAME("rootstock"),
        .parent = TYPE_ACCEL_OPS,
        .class_init = rootstock_accel_ops_class_init,
        .abstract = true,
    },
};

DEFINE_TYPES(rootstock_types)
