/*
 * Rootstock accelerator
 *
 * An arm64 guest on an x86-64 host. KVM runs a virtual machine whose one
 * program is the monitor, a flat file that QEMU loads; the monitor translates
 * the guest's ARM code and runs it on the machine's x86 vCPUs, and is the
 * guest's MMU, interrupt controller, timers and PSCI. QEMU gives it memory and
 * devices: this file starts the vCPUs, puts memory where the monitor expects
 * it, carries out accesses to devices and passes on their interrupts.
 *
 * monitor_abi.h is the whole of what the two sides share. It is the C form of
 * Rootstock's crates/abi, which describes every field.
 *
 * kvm_enabled() is false under this accelerator: the ARM target's KVM code
 * is for ARM vCPUs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <linux/ioprio.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <linux/kvm.h>

#include "qemu/bitmap.h"
#include "qemu/cutils.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/madvise.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qemu/uuid.h"
#include "qapi/error.h"
#include "qapi/qapi-type-infos-common.h"
#include "qapi/qapi-types-stats.h"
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
#include "hw/intc/arm_gicv3_common.h"
#include "block/block_int.h"
#include "migration/misc.h"
#include "migration/vmstate.h"
#include "system/accel-blocker.h"
#include "system/address-spaces.h"
#include "system/cpus.h"
#include "system/guest-clock.h"
#include "system/memory.h"
#include "system/rootstock.h"
#include "system/runstate.h"
#include "system/stats.h"
#include "system/system.h"
#include "ahead-room.h"
#include "guest-cpus.h"
#include "host.h"
#include "lines.h"
#include "log-later.h"
#include "monitor_abi.h"
#include "next-block.h"
#include "read-around.h"

/*
 * The monitor's own memory, one mapping at guest-physical 0. The pages the
 * monitor never touches cost nothing, and it is told to touch only as many as
 * the host can spare: monitor_memory().
 */
#define LOW_SIZE        0xfe000000ULL
#define AHEADS          (64 * KiB)      /* asks to read ahead that can wait */
#define AT_TABLES       0x1000ULL       /* the first page tables */
#define TABLES_SIZE     0x6000ULL
#define AT_BOOT         0x8000ULL
#define AT_SHARED       0xc000ULL
#define AT_STATE        0x10000ULL      /* of a saved machine */
#define AT_IMAGE        0x100000ULL
#define AT_HEAP         0x1000000ULL
/* Memory of KVM's own, inside the hole below 4 GiB */
#define AT_KVM_IDENTITY 0xfeffc000ULL
#define AT_KVM_TSS      0xfeffd000ULL

QEMU_BUILD_BUG_ON(AT_TABLES + TABLES_SIZE > AT_BOOT);
QEMU_BUILD_BUG_ON(AT_BOOT + sizeof(MonitorBoot) > AT_SHARED);
QEMU_BUILD_BUG_ON(AT_SHARED + sizeof(MonitorShared) > AT_STATE);
QEMU_BUILD_BUG_ON(AT_STATE + MONITOR_STATE_LEN > AT_IMAGE);
QEMU_BUILD_BUG_ON(LOW_SIZE > MONITOR_LOW_END);

#define PTE_P   (1ULL << 0)
#define PTE_W   (1ULL << 1)
#define PTE_PS  (1ULL << 7)

#define X86_CR0_PE  (1ULL << 0)
#define X86_CR0_MP  (1ULL << 1)
#define X86_CR0_ET  (1ULL << 4)
#define X86_CR0_NE  (1ULL << 5)
#define X86_CR0_PG  (1ULL << 31)
#define X86_CR4_PAE (1ULL << 5)
#define X86_CR4_OSFXSR     (1ULL << 9)
#define X86_CR4_OSXMMEXCPT (1ULL << 10)
#define X86_EFER_LME (1ULL << 8)
#define X86_EFER_LMA (1ULL << 10)
#define X86_EFER_NXE (1ULL << 11)

#define X86_FLAGS_IF (1ULL << 9)

#define X86_APIC_BASE 0xfee00000ULL
/* Of Hyper-V's interface: add_flush_call() */
#define HV_LEAVES      5        /* of CPUID */
#define HV_GUEST_OS_ID 0x40000000
#define HV_VP_INDEX    0x40000002

/* A piece of the guest's memory that KVM maps */
typedef struct Slot {
    uint64_t at;                /* guest-physical */
    uint64_t size;              /* 0: the slot is free */
    void *host;
    bool plain;                 /* the monitor may be told of it: tell_plain */
    bool ahead;                 /* its add is to come: rootstock_map_ahead */
    bool changing;              /* KVM has it now, so nobody may take it */
} Slot;

/*
 * What a saved machine has of this accelerator, beside its memory and devices:
 * the interrupts' lines, the monitor's bytes, and what the machine was, which
 * the one that goes on has to be too.
 *
 * The guest's memory knows what is on its disks. So a saved machine goes on
 * only while their files are as they were: once, as the guest then writes.
 */
#define MAX_FILES 64
#define SAVED_END 0x656c6f6877207369ull

typedef struct SavedFile {
    uint64_t size;
    int64_t changed;            /* ns since 1970 */
} SavedFile;

typedef struct SavedState {
    uint32_t cpus;
    uint32_t spis;
    uint32_t pa_bits;
    uint64_t counter_hz;
    uint64_t gicd;
    uint64_t gicr;
    uint64_t level[16];
    uint64_t raised[16];
    uint32_t len;
    uint8_t state[MONITOR_STATE_LEN];
    uint32_t n_files;
    SavedFile files[MAX_FILES];
    uint64_t end;               /* SAVED_END, behind all else */
} SavedState;

/* How a vCPU's ask for a read of the translation file went */
enum {
    READ_AT_ONCE, READ_NOT_THERE, READ_WOULD_WAIT, READ_NOT_TRIED, N_READS
};

/* What a thread has read, until a thread frees it: spend() */
typedef struct FetchBuffer {
    QSLIST_ENTRY(FetchBuffer) next;
    uint32_t users;             /* its Fetch, and each vCPU that copies it */
    uint8_t bytes[];
} FetchBuffer;

/* A part of the translation file that a thread reads for the monitor */
typedef struct Fetch {
    uint64_t at, len;
    enum { FETCH_NONE, FETCH_WAITS, FETCH_BEGUN, FETCH_DONE, FETCH_FAILED }
        state;
    bool stale;                 /* the file was written there meanwhile */
    int64_t when;               /* it was asked for, done, or taken last; us */
    FetchBuffer *buffer;        /* what it has read, if FETCH_DONE */
} Fetch;

/* What is wanted beyond that is wanted again soon, if it still is then. */
#define FETCHES 128

/* The guest's counter, and the host's clock that stands still in its sleep */
typedef struct CounterMark {
    uint64_t guest;             /* ticks */
    int64_t awake;              /* nanoseconds */
} CounterMark;

struct RootstockState {
    AccelState parent_obj;

    char *monitor;              /* the file, as the user gave it */
    uint64_t x0;                /* of the first CPU, where the user gave it */
    bool x0_set;
    char *check;                /* only say whether this can run: tell_check */
    int fd;
    int vmfd;
    int stats;
    int run_size;
    unsigned int low_bit;       /* ARM physical 0 is at 1 << this */
    struct kvm_cpuid2 *cpuid;

    uint64_t low_used;          /* what the monitor was told to use of `low` */
    uint8_t *low;               /* the monitor's memory */
    uint8_t *image;             /* its file, for each reset */
    size_t image_size;
    bool flush_call;            /* CPUID offers Hyper-V's: add_flush_call() */
    bool booted;                /* it has its MonitorBoot */
    bool mwait_leaves;          /* KVM_X86_DISABLE_EXITS_MWAIT wasn't taken */

    unsigned int no_large_page; /* how often the host had none: large_pages */
    /* All vCPUs held out of the guest at once: vcpus_hold(). Under the BQL */
    unsigned int held, held_told;
    int64_t held_sum, held_longest;     /* nanoseconds */
    unsigned int taken_from, taken; /* blocks of `low`: take_heap() */
    unsigned int kernels_from, kernels; /* and take_kernels_code() */
    int64_t took_first;         /* microseconds, for both */
    unsigned int ahead_blocks;  /* and those of large_pages() */
    bool told_small;

    struct OwnCPU *own;
    AccelCPUState *watched[MONITOR_MAX_CPUS]; /* atomic: those with a thread */

    SysBusDevice *gic;          /* it stands for the monitor's */
    unsigned int spis;
    MonitorEngine engine;
    /* Slots change on any thread. The lock is not held while KVM does it. */
    QemuMutex slots_lock;
    GArray *slots;              /* of Slot; the first is the monitor's memory */
    GArray *del, *add;          /* of MemoryRegionSection: this transaction's */

    char *store_path;           /* the translation file; NULL: store_place() */
    uint64_t store_limit;       /* as the user gave it, or 0 */
    int store_fd;               /* -1: none */
    uint64_t store_size;
    QemuMutex store_lock;       /* of the fields below */
    QemuCond store_cond;
    MonitorItem items[MONITOR_ITEMS]; /* the list that is done now */
    /* What the monitor wants read ahead since the machine's last start */
    QemuMutex ahead_lock;
    QemuCond ahead_cond;
    struct { uint64_t at, end; } aheads[AHEADS]; /* a ring, oldest first */
    unsigned int ahead_first, n_aheads, aheads_lost;
    unsigned int ahead_start;   /* counts the starts: older work is dropped */
    uint64_t ahead_asked, ahead_here, ahead_read, ahead_limit;
    int64_t ahead_took;         /* microseconds */
    bool store_full;            /* a write failed, and the user was told */
    int store_call;             /* an eventfd for MONITOR_CALL_SAVE */
    bool store_held;            /* no more lists: the machine stands */
    bool writes;                /* the thread for lists is at one */
    /* How a vCPU reads what the host has in memory */
    enum { READ_BLIND, READ_NOWAIT, READ_COUNTS, READ_LOOKS } at_once;
    uint8_t *store_look;        /* for the last two: all_in_memory() */
    /*
     * For READ_COUNTS, one for each block of read-around.h: how many reads from
     * the disk may still be on their way there. Atomic
     */
    unsigned int *coming;
    QemuMutex come_lock;        /* of the next one */
    QemuCond come_cond;
    GArray *asked;              /* of Asked: what come_thread() will look at */
    unsigned int reads[N_READS]; /* atomic: how they went, for the log */
    QSLIST_HEAD(, FetchBuffer) spent; /* atomic: to be freed */
    QemuMutex fetch_lock;       /* of these. A vCPU never waits for it. */
    QemuCond fetch_cond;        /* there is something to fetch */
    Fetch fetches[FETCHES];
    bool fetch_failed;          /* and the user was told of it */
    unsigned long *around;      /* atomic bits: the blocks read before */

    /* Under the BQL, but for `park_over`, which vCPUs look at without it */
    unsigned int parking;       /* vCPUs that are still on their way */
    bool park_over;             /* they took too long: come back */
    bool ended;                 /* the monitor has asked for the end */
    bool refused;               /* as it can't run that system */
    QemuCond park_cond;
    uint32_t parks;             /* the last park's number; never 0 */
    int64_t park_failed;        /* when a vCPU last was too late; ms, or 0 */
    QEMUBH *widen;              /* asked for by the monitor: widen() */
    bool wants_wide;            /* and not done yet; atomic */
    uint32_t wide;              /* what this monitor was started with */
    unsigned int not_wide;      /* so often it could not be done */

    SavedState *saved;          /* on its way out or in */
    bool loads;                 /* the machine is one that was saved */
    bool whole;                 /* and all of it has come */
    bool resumes;               /* the vCPUs are to go on from it */
    bool tied;                  /* a saved memory goes with the disks as is */
    bool saving;                /* a migration is under way */
    bool ran;                   /* and the machine has run in it */
    bool looks;                 /* the monitor only looks at a saved machine */
    bool looked;                /* atomic: it has, or can't */
    bool fits;                  /* and the machine can go on from it */
    /* The guest's counter, while the machine does and the host sleeps */
    bool can_stand;             /* on Linux 5.16 or later */
    bool stands_anyway;         /* whether or not the guest sets its clock */
    bool stands;                /* atomic: it does */
    uint64_t stood;             /* the host's counter when it stopped, or 0 */
    unsigned int tsc_khz;
    int64_t slept;              /* atomic: host_slept() at the mark */
    CounterMark mark;           /* when the machine last went on */
    NotifierWithReturn migration;

    QemuMutex log_lock;         /* of the fields below */
    uint64_t log_seen;
    GString *log_line;          /* the line that has begun */
    GString *log_last;          /* the one before it */
};

OBJECT_DECLARE_SIMPLE_TYPE(RootstockState, ROOTSTOCK_ACCEL)

struct AccelCPUState {
    int fd;
    int stats;
    struct kvm_run *run;
    /* In the call MONITOR_CALL_PARKED, from which only release() lets it on */
    bool parked;
    /* What an x86 CPU has at power on, to go back to at each reset */
    struct kvm_sregs sregs;
    struct kvm_fpu fpu;
    struct kvm_xcrs xcrs;
    struct kvm_debugregs debugregs;
    struct kvm_vcpu_events events;
    struct kvm_lapic_state lapic;
    /* As they were when the machine stopped: note_counter() */
    uint64_t tsc_offset, tsc_deadline;
    /* Of its last time in the guest, for may_have_slept() */
    bool signalled;
    uint64_t left;              /* the host's counter */
    /* For watch_thread(), which asks where the vCPU is and waits for it */
    pthread_t thread;
    bool has_wakes;             /* set before it is watched. 0 is a timer too */
    timer_t wakes;              /* see out_after_sleep() */
    clockid_t used;             /* the thread's own time */
    int schedstat;              /* that, and how long it waited for a CPU */
    bool look;                  /* atomic: it is asked, and has not answered */
    uint64_t rip, rsp, flags;   /* the answer */
};

/*
 * A vCPU of the monitor's own, for what its others have no time for. The ARM
 * machine does not know of it, and neither does the rest of QEMU, as it is no
 * CPUState. Its thread never takes the BQL, so whoever has that may wait for it
 * to be out of the guest.
 */
typedef struct OwnCPU {
    AccelCPUState a;            /* `parked` too is under `lock` here */
    unsigned int index;         /* the number behind the ARM machine's last */
    bool there;
    QemuThread thread;
    QemuMutex lock;             /* of the fields below; behind the BQL */
    QemuCond cond;
    bool runs;                  /* the machine does */
    unsigned int holds;         /* who wants it out of the guest: own_hold */
    bool inside;                /* it is there, or in a call of the monitor's */
    bool fresh;                 /* it is to start as after power on */
} OwnCPU;

bool rootstock_allowed;
static RootstockState *rs;

static uint64_t host_memory(void);
static uint64_t monitor_memory(uint64_t guest);
static uint64_t monitor_heap_end(uint64_t size);
static void own_hold(void);
static void own_release(void);

static MonitorShared *shared(void)
{
    return (MonitorShared *)(rs->low + AT_SHARED);
}

unsigned int rootstock_pa_bits(void)
{
    return rs->low_bit;
}

/* An ioctl that fails only where KVM or this file is broken. */
static int must(int fd, unsigned long request, void *arg, const char *what)
{
    int r = ioctl(fd, request, arg);

    if (r < 0) {
        error_report("rootstock: %s: %s", what, strerror(errno));
        exit(1);
    }
    return r;
}
#define MUST(fd, request, arg) must(fd, request, (void *)(uintptr_t)(arg), \
                                    #request)

/* ------------------------------------------------------------ memory --- */

/* An interrupt for the monitor on this vCPU, which looks why there is one */
static void call_monitor(unsigned int index)
{
    struct kvm_msi msi = {
        .address_lo = X86_APIC_BASE | index << 12,
        .data = MONITOR_VECTOR,
    };

    MUST(rs->vmfd, KVM_SIGNAL_MSI, &msi);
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

static void set_slot(unsigned int n, uint64_t at, uint64_t size, void *host,
                     uint32_t flags)
{
    struct kvm_userspace_memory_region region = {
        .slot = n,
        .flags = flags,
        .guest_phys_addr = at,
        .memory_size = size,
        .userspace_addr = (uintptr_t)host,
    };

    MUST(rs->vmfd, KVM_SET_USER_MEMORY_REGION, &region);
}

/* The slot of exactly this range, or NULL. With slots_lock. */
static Slot *find_slot(uint64_t at, uint64_t size)
{
    for (unsigned int n = 0; n < rs->slots->len; n++) {
        Slot *s = &g_array_index(rs->slots, Slot, n);

        if (s->size && !s->changing && s->at == at && s->size == size) {
            return s;
        }
    }
    return NULL;
}

/*
 * Gives @slot to KVM and to the book of slots; 0, or KVM's errno. KVM waits for
 * each vCPU in a fault, as long as that takes.
 */
static int make_slot(Slot slot, bool readonly)
{
    struct kvm_userspace_memory_region region = {
        .flags = readonly ? KVM_MEM_READONLY : 0,
        .guest_phys_addr = slot.at,
        .memory_size = slot.size,
        .userspace_addr = (uintptr_t)slot.host,
    };
    Slot taken = { .changing = true };
    unsigned int n;
    int err;

    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        for (n = 0; n < rs->slots->len; n++) {
            Slot *s = &g_array_index(rs->slots, Slot, n);

            if (s->size == 0 && !s->changing) {
                *s = taken;
                break;
            }
        }
        if (n == rs->slots->len) {
            g_array_append_val(rs->slots, taken);
        }
    }
    region.slot = n;
    err = ioctl(rs->vmfd, KVM_SET_USER_MEMORY_REGION, &region) ? errno : 0;
    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        g_array_index(rs->slots, Slot, n) = err ? (Slot) { } : slot;
    }
    return err;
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
        *s = (Slot) { .changing = true };
    }
    set_slot(n, at, 0, NULL, 0);
    WITH_QEMU_LOCK_GUARD(&rs->slots_lock) {
        g_array_index(rs->slots, Slot, n).changing = false;
    }
    return true;
}

static void map_piece(uint64_t at, uint64_t size, uint64_t from, void *opaque)
{
    Mapping *m = opaque;
    Slot slot = { .at = at, .size = size, .plain = m->plain };
    int err;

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
    err = make_slot(slot, m->readonly);
    if (err) {
        error_report("rootstock: memory of 0x%" PRIx64 " bytes at 0x%" PRIx64
                     ": %s", size, at, strerror(err));
        exit(1);
    }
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
           make_slot((Slot) { .at = arm, .size = size, .host = host,
                              .ahead = true }, false) == 0;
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
    if (!running) {
        return;
    }
    CPU_FOREACH(cpu) {
        call_monitor(cpu->cpu_index);
    }
    if (rs->own->there) {
        call_monitor(rs->own->index);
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

/* Holds all vCPUs out of the guest, the monitor's own too. Under the BQL. */
typedef struct Hold {
    int64_t begin, out;         /* asked for; and the last one is out */
} Hold;

static Hold vcpus_hold(void)
{
    Hold hold = { .begin = get_clock() };

    accel_ioctl_inhibit_begin();
    own_hold();
    hold.out = get_clock();
    return hold;
}

/* The first few of @sections that are memory, for a line of the log */
static void name_memory(GString *to, const char *what, GArray *sections)
{
    enum { NAMED = 4 };
    unsigned int n = 0;
    uint64_t arm, size;
    Mapping m;

    for (unsigned int i = 0; sections && i < sections->len; i++) {
        if (section_memory(&g_array_index(sections, MemoryRegionSection, i),
                           &arm, &size, &m) && n++ < NAMED) {
            g_string_append_printf(to, " 0x%" PRIx64 "+0x%" PRIx64, arm, size);
        }
    }
    g_string_append_printf(to, " (%u %s)", n, what);
}

/*
 * Lets them go on. A vCPU that waits in the host's kernel, for a page that was
 * swapped out say, keeps all others out for as long. A user sees macOS stand
 * still, so the log tells of it, once they run again: @why, and what memory was
 * taken away and added.
 */
static void vcpus_release(Hold hold, const char *why, GArray *del, GArray *add)
{
    enum { LINES = 50 };
    int64_t end, took;

    own_release();
    accel_ioctl_inhibit_end();
    end = get_clock();
    took = end - hold.begin;
    rs->held++;
    rs->held_sum += took;
    rs->held_longest = MAX(rs->held_longest, took);
    if (took > 20 * SCALE_MS && rs->held_told < LINES) {
        g_autoptr(GString) memory = g_string_new(NULL);

        rs->held_told++;
        if (del || add) {
            g_string_append(memory, ". Memory:");
            name_memory(memory, "taken away", del);
            name_memory(memory, "added", add);
        }
        info_report("rootstock: all vCPUs were held for %.1f ms, %s: %.1f ms "
                    "until the last was out of the guest, %.1f ms for the "
                    "change%s", (double)took / SCALE_MS, why,
                    (double)(hold.out - hold.begin) / SCALE_MS,
                    (double)(end - hold.out) / SCALE_MS, memory->str);
    }
}

static void rootstock_commit(MemoryListener *listener)
{
    bool plain = any_plain(rs->del) || any_plain(rs->add);
    bool hold = (rs->del->len && rs->add->len) || plain;
    Hold held = { };
    uint64_t arm, size;
    unsigned int i;
    Mapping m;

    /*
     * Memory that a transaction takes away and brings back in another shape
     * must not be missing for a moment: hold all vCPUs out of the guest. So
     * too for tell_plain.
     */
    if (hold) {
        held = vcpus_hold();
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
        vcpus_release(held, plain ? "as a device's memory changed" :
                      "as memory was taken away and added at once",
                      rs->del, rs->add);
    }
    for (i = 0; i < rs->del->len; i++) {
        memory_region_unref(g_array_index(rs->del, MemoryRegionSection, i).mr);
    }
    g_array_set_size(rs->del, 0);
    g_array_set_size(rs->add, 0);
}

/*
 * KVM is not asked which pages the guest wrote: all count as written. But a
 * machine is saved while it stands still, and its pages are then written once.
 */
static void rootstock_log_sync(MemoryListener *listener,
                               MemoryRegionSection *section)
{
    if (rs->saving && !rs->ran) {
        return;
    }
    memory_region_set_dirty(section->mr, section->offset_within_region,
                            int128_get64(section->size));
}

static void set_doorbell(MemoryRegionSection *section, bool match,
                         uint64_t data, EventNotifier *e, bool on)
{
    uint64_t arm = section->offset_within_address_space;
    struct kvm_ioeventfd io = {
        .addr = arm < 4 * GiB ? (1ULL << rs->low_bit) + arm : arm,
        .len = int128_get64(section->size),
        .datamatch = match ? data : 0,
        .fd = event_notifier_get_fd(e),
        .flags = (match ? KVM_IOEVENTFD_FLAG_DATAMATCH : 0) |
                 (on ? 0 : KVM_IOEVENTFD_FLAG_DEASSIGN),
    };

    MUST(rs->vmfd, KVM_IOEVENTFD, &io);
}

static void rootstock_eventfd_add(MemoryListener *listener,
                                  MemoryRegionSection *section, bool match,
                                  uint64_t data, EventNotifier *e)
{
    set_doorbell(section, match, data, e, true);
}

static void rootstock_eventfd_del(MemoryListener *listener,
                                  MemoryRegionSection *section, bool match,
                                  uint64_t data, EventNotifier *e)
{
    set_doorbell(section, match, data, e, false);
}

static MemoryListener rootstock_listener = {
    .name = "rootstock",
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
    .region_add = rootstock_region_add,
    .region_del = rootstock_region_del,
    .commit = rootstock_commit,
    .log_sync = rootstock_log_sync,
    .eventfd_add = rootstock_eventfd_add,
    .eventfd_del = rootstock_eventfd_del,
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

/* Has a vCPU's monitor look at the lines. */
static void tell_of_lines(void)
{
    struct kvm_msi msi = {
        .address_lo = X86_APIC_BASE |
                      (qatomic_read(&shared()->irq_cpu) << 12),
        .data = MONITOR_VECTOR,
    };

    /*
     * 0: the vCPU's APIC is off, as it is until the monitor has started. The
     * monitor looks at `raised` once after it turned it on.
     */
    MUST(rs->vmfd, KVM_SIGNAL_MSI, &msi);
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

/* -------------------------------------------------- translation file --- */

/*
 * The monitor keeps translated code in a file of its own, one for each VM. The
 * file has its length from the start, and is sparse. The monitor says which
 * bytes go where, which it needs no more, and which it wants to read. This side
 * does that and never looks into the file: list_thread(). Whatever goes wrong
 * with it costs the guest time only.
 */

/* All of @len bytes at @p to the file's offset @to; 0 or an errno */
static int store_write(const uint8_t *p, uint64_t len, uint64_t to)
{
    while (len) {
        ssize_t n = pwrite(rs->store_fd, p, MIN(len, 16 * MiB), to);

        if (n > 0) {
            p += n;
            to += n;
            len -= n;
        } else if (n == 0 || errno != EINTR) {
            return n ? errno : ENOSPC;
        }
    }
    return 0;
}

#ifndef __NR_cachestat
#define __NR_cachestat 451
#endif

/*
 * How many bytes of the pages that the range touches the host has in memory.
 * -1 where the kernel is older than 6.5 and cannot tell.
 */
static int64_t in_memory(uint64_t at, uint64_t len)
{
    struct { uint64_t at, len; } range = { at, len };
    struct {
        uint64_t cached, dirty, written_back, evicted, recently_evicted;
    } is;

    if (syscall(__NR_cachestat, rs->store_fd, &range, &is, 0)) {
        return -1;
    }
    return is.cached * qemu_real_host_page_size();
}

/* The number of KiB behind @name in a file of /proc, in bytes; 0: not there */
static uint64_t proc_size(const char *path, const char *name)
{
    g_autofree char *text = NULL;
    const char *line;

    if (!g_file_get_contents(path, &text, NULL, NULL)) {
        return 0;
    }
    line = strstr(text, name);
    return line ? strtoull(line + strlen(name), NULL, 10) * KiB : 0;
}

/*
 * The most that a start brings into the host's memory. The guest's RAM is
 * shared memory where it is made for macOS. Elsewhere it counts as not there.
 */
static uint64_t ahead_limit(void)
{
    return ahead_room(proc_size("/proc/meminfo", "MemAvailable:"),
                      host_memory(), current_machine->ram_size,
                      proc_size("/proc/self/status", "RssShmem:"));
}

/* Data of the file without a hole in it, as the start of this number saw it */
typedef struct AheadRun {
    uint64_t from, to;
    unsigned int start;
} AheadRun;

/*
 * Whether all of a read is in memory, by the mapping that is there to be asked
 * about: nobody looks into it. A page on its way from the disk does not count.
 */
static bool all_in_memory(uint64_t at, uint64_t len)
{
    const uint64_t page = qemu_real_host_page_size();
    uint64_t from = ROUND_DOWN(at, page);
    unsigned int n = DIV_ROUND_UP(at + len - from, page);
    unsigned char is[MiB / (4 * KiB) + 1];

    if (n > sizeof(is) || mincore(rs->store_look + from, n * page, is) < 0) {
        return false;
    }
    for (unsigned int i = 0; i < n; i++) {
        if (!(is[i] & 1)) {
            return false;
        }
    }
    return true;
}

/* No file system brings in more than this behind what it was asked for. */
#define BEYOND  (2 * MiB)

/* A part of the file that the kernel was asked to read */
typedef struct Asked {
    uint64_t at, end;
} Asked;

/*
 * [@at, @end) is about to be read from the disk, or @n is -1 and that is over.
 * In between cachestat() says that it is there, and to read it waits. Nobody
 * but us reads the file from the disk, so whoever does says so here, first.
 */
static void count_coming(uint64_t at, uint64_t end, int n)
{
    if (rs->at_once != READ_COUNTS) {
        return;
    }
    for (; at < end; at = ROUND_DOWN(at, AROUND_BLOCK) + AROUND_BLOCK) {
        qatomic_add(&rs->coming[at / AROUND_BLOCK], n);
    }
}

static bool is_coming(uint64_t at, uint64_t end)
{
    for (; at < end; at = ROUND_DOWN(at, AROUND_BLOCK) + AROUND_BLOCK) {
        if (qatomic_read(&rs->coming[at / AROUND_BLOCK])) {
            return true;
        }
    }
    return false;
}

/*
 * Whether what the kernel was asked for has come. A page that neither call sees
 * was never asked for, or is gone again.
 */
static bool has_come(uint64_t at, uint64_t end)
{
    const uint64_t page = qemu_real_host_page_size();

    if (all_in_memory(at, end - at)) {
        return true;
    }
    for (at = ROUND_DOWN(at, page); at < end; at += page) {
        if (!all_in_memory(at, 1) && in_memory(at, page)) {
            return false;
        }
    }
    return true;
}

/*
 * Has the kernel read a part of the file, and doesn't wait until it is there.
 *
 * A file system may bring in more: bcachefs reads whole extents, and vCPUs
 * stood for up to 0.35 s at a page behind the end of what was asked for. So for
 * as long as the ask itself takes, what lies BEYOND it counts too, and then what
 * of that is on its way.
 */
static void ask_ahead(uint64_t at, uint64_t end)
{
    const uint64_t page = qemu_real_host_page_size();
    uint64_t most = MIN(end + BEYOND, rs->store_size);
    Asked asked = { at, ROUND_UP(end, page) };

    count_coming(at, most, 1);
    posix_fadvise(rs->store_fd, at, end - at, POSIX_FADV_WILLNEED);
    if (rs->at_once != READ_COUNTS) {
        return;
    }
    while (asked.end < most && !has_come(asked.end, asked.end + page)) {
        asked.end += page;
    }
    asked.end = MIN(ROUND_UP(asked.end, AROUND_BLOCK), most);
    count_coming(asked.end, most, -1);
    /* Only now: all of its pages are on their way, or never will be. */
    QEMU_LOCK_GUARD(&rs->come_lock);
    g_array_append_val(rs->asked, asked);
    qemu_cond_signal(&rs->come_cond);
}

/*
 * Ends the count of what was read ahead. This one may ask mincore(): when that
 * waits for whoever changes the process's memory map, no vCPU does.
 */
static void *come_thread(void *arg)
{
    g_autoptr(GArray) left = g_array_new(false, false, sizeof(Asked));

    for (;;) {
        WITH_QEMU_LOCK_GUARD(&rs->come_lock) {
            while (!left->len && !rs->asked->len) {
                qemu_cond_wait(&rs->come_cond, &rs->come_lock);
            }
            g_array_append_vals(left, rs->asked->data, rs->asked->len);
            g_array_set_size(rs->asked, 0);
        }
        for (unsigned int i = left->len; i--;) {
            const Asked asked = g_array_index(left, Asked, i);

            if (has_come(asked.at, asked.end)) {
                count_coming(asked.at, asked.end, -1);
                g_array_remove_index_fast(left, i);
            }
        }
        if (left->len) {
            g_usleep(2000);
        }
    }
    return NULL;
}

/*
 * Has the host's kernel read [@at, @end) of the file, as far as the limit goes:
 * what comes behind it is read when it is wanted. The kernel would fill its
 * memory with a hole's zeros too, so not the holes. And by small pieces: of a
 * large one it reads only the beginning, as much as its disk takes at once,
 * 4 MiB where that was seen. The next hole is looked for once for all pieces in
 * front of it, those of later asks too, of which a start has up to 65,536: a
 * file system can go through everything up to there for that, bcachefs 1.6 ms
 * for 186 MiB. What the monitor gives back meanwhile is read as zeros.
 */
static void read_ahead(uint64_t at, uint64_t end, unsigned int start,
                       AheadRun *run)
{
    while (at < end) {
        int64_t here, begin = g_get_monotonic_time();
        uint64_t n;

        if (run->start != start || at < run->from || at >= run->to) {
            off_t data = lseek(rs->store_fd, at, SEEK_DATA), hole;

            if (data < 0 || data >= end) {
                return;
            }
            hole = lseek(rs->store_fd, data, SEEK_HOLE);
            at = data;
            *run = (AheadRun) { data, hole <= data ? end : hole, start };
        }
        n = MIN(MIN(run->to, end) - at, 128 * KiB);
        WITH_QEMU_LOCK_GUARD(&rs->ahead_lock) {
            if (rs->ahead_start != start || rs->ahead_read >= rs->ahead_limit) {
                return;
            }
            n = MIN(n, rs->ahead_limit - rs->ahead_read);
        }
        around_seen(rs->around, at, at + n);
        here = MIN(MAX(in_memory(at, n), 0), n);
        if (here < n) {
            ask_ahead(at, at + n);
        }
        WITH_QEMU_LOCK_GUARD(&rs->ahead_lock) {
            if (rs->ahead_start != start) {
                return;
            }
            rs->ahead_here += here;
            rs->ahead_read += n - here;
            rs->ahead_took += g_get_monotonic_time() - begin;
        }
        at += n;
    }
}

/*
 * A call for more than the disk's queue has room for waits until there is some:
 * 55 s of a start beside others on the same disk. So it has a thread of its
 * own, and nobody waits for that, a reset and the end neither. The guest's own
 * disk goes first, but not without end, as the idle class would have it:
 * somebody can wait for a page that was asked for here.
 */
static void *ahead_thread(void *arg)
{
    AheadRun run = { 0 };

    syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0,
            IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE, 7));
    qemu_mutex_lock(&rs->ahead_lock);
    for (;;) {
        uint64_t at, end;
        unsigned int start;

        while (!rs->n_aheads) {
            qemu_cond_wait(&rs->ahead_cond, &rs->ahead_lock);
        }
        at = rs->aheads[rs->ahead_first].at;
        end = rs->aheads[rs->ahead_first].end;
        start = rs->ahead_start;
        rs->ahead_first = (rs->ahead_first + 1) % AHEADS;
        rs->n_aheads--;
        qemu_mutex_unlock(&rs->ahead_lock);
        read_ahead(at, end, start, &run);
        qemu_mutex_lock(&rs->ahead_lock);
    }
    return NULL;
}

static void store_will_need(uint64_t at, uint64_t end)
{
    QEMU_LOCK_GUARD(&rs->ahead_lock);
    if (!rs->ahead_asked) {
        rs->ahead_limit = ahead_limit();
    }
    rs->ahead_asked += end - at;
    if (rs->n_aheads == AHEADS) {
        rs->aheads_lost++;
        return;
    }
    rs->aheads[(rs->ahead_first + rs->n_aheads) % AHEADS].at = at;
    rs->aheads[(rs->ahead_first + rs->n_aheads) % AHEADS].end = end;
    rs->n_aheads++;
    qemu_cond_signal(&rs->ahead_cond);
}

/* For the end of the log and for a reset, which drops what is left to do */
static void tell_ahead(void)
{
    QEMU_LOCK_GUARD(&rs->ahead_lock);
    if (rs->ahead_asked) {
        info_report("rootstock: the monitor asked for %" PRIu64 " MiB of the "
                    "translation file ahead: %" PRIu64 " MiB were in memory, "
                    "%" PRIu64 " MiB were read, of %" PRIu64 " MiB at most, "
                    "in %" PRId64 " ms beside all else; %u asks were too many, "
                    "%u are left", rs->ahead_asked / MiB, rs->ahead_here / MiB,
                    rs->ahead_read / MiB, rs->ahead_limit / MiB,
                    rs->ahead_took / 1000, rs->aheads_lost, rs->n_aheads);
    }
    rs->ahead_start++;
    rs->n_aheads = rs->aheads_lost = 0;
    rs->ahead_took = 0;
    rs->ahead_asked = rs->ahead_here = rs->ahead_read = 0;
}

/* The bytes that @item names in memory are the monitor's to give or to take. */
static bool monitors_own(const MonitorItem *item)
{
    return item->at >= AT_HEAP && item->at <= rs->low_used &&
           item->len <= rs->low_used - item->at;
}

/* False: it was not done */
static bool item_do(const MonitorItem *item)
{
    int err = 0;

    if ((item->to | item->len) % 4096 || item->to > rs->store_size ||
        item->len > rs->store_size - item->to ||
        item->what < MONITOR_DO_WRITE || item->what > MONITOR_DO_READ_AHEAD ||
        (item->what == MONITOR_DO_WRITE && !monitors_own(item))) {
        warn_report("rootstock: the monitor asked for %u with 0x%" PRIx64
                    " bytes at 0x%" PRIx64 " for 0x%" PRIx64 " of the "
                    "translation file", item->what, item->len, item->at,
                    item->to);
        return false;
    }
    if (!item->len) {
        return true;
    }
    switch (item->what) {
    case MONITOR_DO_WRITE:
        err = store_write(rs->low + item->at, item->len, item->to);
        break;
    case MONITOR_DO_GIVE_BACK:
        while (fallocate(rs->store_fd,
                         FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                         item->to, item->len) < 0) {
            if (errno != EINTR) {
                err = errno;
                break;
            }
        }
        break;
    case MONITOR_DO_READ_AHEAD:
        store_will_need(item->to, item->to + item->len);
        break;
    }
    if (err && !rs->store_full) {
        rs->store_full = true;
        warn_report("rootstock: the translation file '%s' could not %s: %s. "
                    "What is translated is partly translated again at the "
                    "next start", rs->store_path,
                    item->what == MONITOR_DO_WRITE ? "be written" :
                    "give room back", strerror(err));
    }
    return !err;
}

/*
 * No vCPU touches the file, nor waits for one that does. The host takes a
 * file's pages out of its memory as it likes, and a vCPU that reads such a page
 * in a mapping would sleep until the disk has it again; one that writes would
 * sleep when much waits to be written.
 *
 * What the file has comes and goes through the monitor's own memory instead.
 * One thread does the lists of what is to be written, one after the other: KVM
 * takes the call for that and wakes it, so the vCPU does not even leave the
 * host's kernel.
 *
 * What is to be read the vCPU reads by itself, on its own thread, if the host
 * has it in memory and its file system can read without waiting. That takes some
 * microseconds, and waking a thread much longer on a busy host. All else a
 * thread reads into a buffer of its own, and the vCPU asks again later and takes
 * it from there. So nobody but a vCPU in its call ever writes to the monitor's
 * memory.
 *
 * In that call the vCPU takes no interrupts, so nothing there may wait: not for
 * the disk or the file system, nor for a lock that another thread may hold as it
 * loses its CPU, nor for the one of the process's memory, which asking by
 * mincore() or freeing a large buffer takes. The monitor asks again soon, and
 * translates by itself what it can't have in time.
 */

/*
 * What the threads around the translation file wait for shows in the log: in
 * the guest it is only a CPU that answers nobody for as long. Microseconds.
 */
#define SLOW            5000
#define SLOW_BY_ITSELF  50000           /* so long gets a line in any case */

typedef struct Slow {
    int64_t told;                       /* atomic, as is all of it */
    unsigned int more;
} Slow;

/* Whether something that took @took gets a line: of the shorter one a second */
static bool tell_slow(Slow *s, int64_t took, int64_t now, unsigned int *more)
{
    if (took < SLOW) {
        return false;
    }
    if (took < SLOW_BY_ITSELF &&
        now - qatomic_read(&s->told) < G_USEC_PER_SEC) {
        qatomic_inc(&s->more);
        return false;
    }
    qatomic_set(&s->told, now);
    *more = qatomic_xchg(&s->more, 0);
    return true;
}

/* The steps of a vCPU's call for reads, and what each took */
typedef struct ReadSteps {
    int64_t at;                         /* the last look at the clock */
    int64_t ask, copy, search, take;
    bool held;                          /* fetch_lock was, by another thread */
    DECLARE_BITMAP(taken, FETCHES);     /* of these it has what they had read */
    int64_t last_taken;
} ReadSteps;

static void step_done(ReadSteps *s, int64_t *step)
{
    int64_t now = g_get_monotonic_time();

    *step += now - s->at;
    s->at = now;
}

/* As many as a disk serves at once with a gain; most of the time all sleep. */
#define FETCHERS 8
/*
 * So long what they have read is kept for the monitor, if nothing else needs the
 * place. In us. A machine at rest may take a second and more to call for it.
 */
#define FETCH_KEEPS (60 * G_USEC_PER_SEC)

/* The state of what the two sides share cannot be told any more. */
static void store_broken(const char *what, uint64_t is)
{
    error_report("rootstock: the monitor's %s for the translation file cannot "
                 "be: 0x%" PRIx64, what, is);
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_INTERNAL_ERROR);
    qatomic_set(&rs->store_held, true);
}

static void await_call(int fd)
{
    uint64_t n;

    while (read(fd, &n, sizeof(n)) < 0 && errno == EINTR) {
    }
}

/* As if the monitor had made the call */
static void make_call(int fd)
{
    const uint64_t n = 1;

    while (write(fd, &n, sizeof(n)) < 0 && errno == EINTR) {
    }
}

/* Under store_lock: the list that the monitor has given is still to be done. */
static bool list_waits(void)
{
    return !qatomic_read(&rs->store_held) &&
           qatomic_load_acquire(&shared()->given) != shared()->saved;
}

/* The last user leaves @buffer to a thread that may wait: free_spent() */
static void spend(FetchBuffer *buffer)
{
    if (buffer && qatomic_fetch_dec(&buffer->users) == 1) {
        QSLIST_INSERT_HEAD_ATOMIC(&rs->spent, buffer, next);
    }
}

/* On a thread that reads, without fetch_lock */
static void free_spent(void)
{
    QSLIST_HEAD(, FetchBuffer) spent;
    FetchBuffer *buffer, *next;

    QSLIST_MOVE_ATOMIC(&spent, &rs->spent);
    QSLIST_FOREACH_SAFE(buffer, &spent, next, next) {
        g_free(buffer);
    }
}

static void drop_fetch(Fetch *f)
{
    spend(g_steal_pointer(&f->buffer));
    f->state = FETCH_NONE;
}

static bool fetch_is_over(const Fetch *f)
{
    return f->state == FETCH_DONE || f->state == FETCH_FAILED;
}

/* Under fetch_lock. True: there are some that are kept. */
static bool drop_old_fetches(void)
{
    int64_t now = g_get_monotonic_time();
    bool left = false;

    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &rs->fetches[i];

        if (fetch_is_over(f)) {
            if (now - f->when > FETCH_KEEPS) {
                drop_fetch(f);
            } else {
                left = true;
            }
        }
    }
    return left;
}

/*
 * The list that @item is of may have changed what the file has there. What a
 * thread has read, or is reading, may be from before.
 */
static void forget_fetches(const MonitorItem *item)
{
    if (item->what != MONITOR_DO_WRITE && item->what != MONITOR_DO_GIVE_BACK) {
        return;
    }
    if (item->to <= rs->store_size && item->len <= rs->store_size - item->to) {
        around_changed(rs->around, item->to, item->to + item->len);
    }
    QEMU_LOCK_GUARD(&rs->fetch_lock);
    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &rs->fetches[i];

        if (f->at < item->to + item->len && item->to < f->at + f->len) {
            if (fetch_is_over(f)) {
                drop_fetch(f);
            } else if (f->state == FETCH_BEGUN) {
                f->stale = true;
            }
        }
    }
}

/* item_do() for the list's thread, which vCPUs may wait for in the host */
static bool item_do_timed(const MonitorItem *item)
{
    static const char *const names[] = {
        [MONITOR_DO_WRITE] = "a write",
        [MONITOR_DO_GIVE_BACK] = "giving back",
        [MONITOR_DO_READ_AHEAD] = "an ask to read ahead",
    };
    static Slow slow;
    int64_t begin = g_get_monotonic_time(), now;
    bool good = item_do(item);
    unsigned int more;

    now = g_get_monotonic_time();
    if (tell_slow(&slow, now - begin, now, &more)) {
        log_later("rootstock: translation file: %s of %" PRIu64 " KiB took "
                  "%.1f ms on its thread; %u others over %d ms before",
                  item->what < ARRAY_SIZE(names) && names[item->what] ?
                  names[item->what] : "?", item->len / KiB,
                  (now - begin) / 1000.0, more, SLOW / 1000);
    }
    return good;
}

static void *list_thread(void *arg)
{
    for (;;) {
        await_call(rs->store_call);
        QEMU_LOCK_GUARD(&rs->store_lock);
        while (list_waits()) {
            MonitorShared *s = shared();
            uint64_t at = qatomic_read(&s->save_at);
            uint64_t n = qatomic_read(&s->save_len);
            uint64_t given = qatomic_read(&s->given);
            MonitorItem *list = (MonitorItem *)(rs->low + at);

            if (given != s->saved + 1) {
                store_broken("count of lists", given);
                break;
            }
            if (at < AT_HEAP || at > rs->low_used || at % 8 || !n ||
                n > MONITOR_ITEMS || n * sizeof(*list) > rs->low_used - at) {
                store_broken("list", at);
                break;
            }
            memcpy(rs->items, list, n * sizeof(*list));
            rs->writes = true;
            qemu_mutex_unlock(&rs->store_lock);
            for (unsigned int i = 0; i < n; i++) {
                bool good = item_do_timed(&rs->items[i]);

                forget_fetches(&rs->items[i]);
                qatomic_set(&list[i].done, good ? 1 : 2);
            }
            qemu_mutex_lock(&rs->store_lock);
            rs->writes = false;
            qatomic_store_release(&s->saved, given);
        }
        qemu_cond_broadcast(&rs->store_cond);
    }
    return NULL;
}

static bool read_can_be(const MonitorItem *item)
{
    if (!item->len || item->len > MiB || item->to > rs->store_size ||
        item->len > rs->store_size - item->to || !monitors_own(item)) {
        warn_report("rootstock: the monitor asked to read 0x%" PRIx64
                    " bytes at 0x%" PRIx64 " of the translation file to 0x%"
                    PRIx64, item->len, item->to, item->at);
        return false;
    }
    return true;
}

/* For the end of the log and for a reset */
static void tell_reads(void)
{
    unsigned int n[N_READS], all = 0;

    for (int how = 0; how < N_READS; how++) {
        n[how] = qatomic_xchg(&rs->reads[how], 0);
        all += n[how];
    }
    if (all) {
        info_report("rootstock: of %u asks for a read of the translation "
                    "file %u were done at once, %u had pieces that were not in "
                    "memory, %u would have waited though all was there, and %u "
                    "went to a thread untried", all, n[READ_AT_ONCE],
                    n[READ_NOT_THERE], n[READ_WOULD_WAIT],
                    n[READ_NOT_TRIED]);
    }
}

static bool look_at_store(void)
{
    uint64_t size = ROUND_UP(rs->store_size, qemu_real_host_page_size());
    void *look = mmap(NULL, size, PROT_NONE, MAP_SHARED, rs->store_fd, 0);

    rs->store_look = look == MAP_FAILED ? NULL : look;
    return rs->store_look;
}

/*
 * Finds out how to read what is in memory without waiting for the disk.
 *
 * Not every file system can say that a read would wait: bcachefs, NFS and tmpfs
 * can't. There a vCPU asks cachestat(), which counts what is on its way as
 * well, and what is on its way we count by ourselves. A page that goes between
 * the question and the read is waited for.
 *
 * Before Linux 6.5 there is no cachestat(). There a vCPU asks mincore(), which
 * needs the lock of the process's memory map. It waits for whoever changes
 * that, and for whom that one waits: up to 0.38 s were seen, all vCPUs at once.
 * But all through a thread is far worse. Nearly everything is in memory, and
 * each piece would come too late.
 *
 * Any of it may wait to store the time of access, where that is not to be had
 * without: store_no_atime(). Then too the file is another user's, and mincore()
 * may say that all is there.
 */
static void try_reads(void)
{
    g_autofree uint8_t *page = g_malloc(4 * KiB);
    struct iovec to = { page, 4 * KiB };
    bool nowait = preadv2(rs->store_fd, &to, 1, 0, RWF_NOWAIT) >= 0 ||
                  errno == EAGAIN;
    const char *how;

    if (!(fcntl(rs->store_fd, F_GETFL) & O_NOATIME)) {
        rs->at_once = READ_BLIND;
        how = "all go through a thread";
    } else if (nowait && in_memory(0, 4 * KiB) >= 0) {
        rs->at_once = READ_NOWAIT;
        how = "are tried without waiting";
    } else if (look_at_store() && pread(rs->store_fd, page, 4 * KiB, 0) >= 0 &&
               all_in_memory(0, 4 * KiB)) {
        if (in_memory(0, 4 * KiB) >= 0) {
            rs->coming = g_new0(unsigned int, around_blocks(rs->store_size));
            rs->at_once = READ_COUNTS;
            how = "look first, and wait for nobody";
        } else {
            rs->at_once = READ_LOOKS;
            how = "look first whether they would wait";
        }
    } else {
        rs->at_once = READ_BLIND;
        how = "all go through a thread";
    }
    info_report("rootstock: reads of the translation file %s", how);
}

/*
 * A read of what is not in memory. 1: a thread has read it a moment ago, and
 * here it is. 2: that has failed. 3: a thread is still to read it, or there
 * is no place for that now, or the lock is held, and then @steps says so.
 */
static uint32_t fetch(const MonitorItem *item, ReadSteps *steps)
{
    FetchBuffer *buffer = NULL;
    Fetch *place = NULL;
    uint32_t answer = 0;

    if (qemu_mutex_trylock(&rs->fetch_lock)) {
        steps->held = true;
        return 3;
    }
    for (unsigned int i = 0; i < FETCHES && !answer; i++) {
        Fetch *f = &rs->fetches[i];

        if (f->state == FETCH_NONE) {
            if (!place || place->state != FETCH_NONE) {
                place = f;
            }
        } else if (f->at == item->to && f->len == item->len) {
            if (fetch_is_over(f)) {
                buffer = f->buffer;
                if (buffer) {
                    qatomic_inc(&buffer->users);
                    f->when = steps->last_taken = g_get_monotonic_time();
                    set_bit(i, steps->taken);
                    answer = 1;
                } else {
                    drop_fetch(f);
                    answer = 2;
                }
            } else {
                answer = 3;
            }
        } else if (fetch_is_over(f) &&
                   (!place || (place->state != FETCH_NONE &&
                               f->when < place->when))) {
            place = f;
        }
    }
    if (!answer) {
        if (place) {
            drop_fetch(place);
            *place = (Fetch) {
                .at = item->to,
                .len = item->len,
                .state = FETCH_WAITS,
                .when = g_get_monotonic_time(),
            };
            qemu_cond_signal(&rs->fetch_cond);
        }
        answer = 3;
    }
    qemu_mutex_unlock(&rs->fetch_lock);
    step_done(steps, &steps->search);
    if (buffer) {
        memcpy(rs->low + item->at, buffer->bytes, item->len);
        spend(buffer);
        step_done(steps, &steps->take);
    }
    return answer;
}

/*
 * Behind a call that brought all it was for: the monitor calls for all that
 * belongs together at once, and uses none of it before one call has brought all.
 * So what this one took is used up now, and had to be kept until now. If the
 * lock is held, it grows old by itself.
 */
static void drop_taken(const ReadSteps *steps)
{
    if (!steps->last_taken || qemu_mutex_trylock(&rs->fetch_lock)) {
        return;
    }
    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &rs->fetches[i];

        /* Not what was read there since */
        if (test_bit(i, steps->taken) && fetch_is_over(f) &&
            f->when <= steps->last_taken) {
            drop_fetch(f);
        }
    }
    qemu_mutex_unlock(&rs->fetch_lock);
}

/* Under fetch_lock: what was asked for first, or NULL */
static Fetch *next_fetch(void)
{
    Fetch *first = NULL;

    for (unsigned int i = 0; i < FETCHES; i++) {
        Fetch *f = &rs->fetches[i];

        if (f->state == FETCH_WAITS && (!first || f->when < first->when)) {
            first = f;
        }
    }
    return first;
}

static bool store_read(uint8_t *to, uint64_t at, uint64_t len)
{
    while (len) {
        ssize_t n = pread(rs->store_fd, to, len, at);

        if (n > 0) {
            at += n;
            len -= n;
        } else if (n == 0 || errno != EINTR) {
            /* n == 0: somebody has cut the file short */
            if (!qatomic_xchg(&rs->fetch_failed, true)) {
                warn_report("rootstock: the translation file '%s' could not "
                            "be read: %s. What is missing is translated again",
                            rs->store_path, n ? strerror(errno) :
                            "it is shorter than it was");
            }
            return false;
        }
    }
    return true;
}

/*
 * Reads what lies beside a piece too: read-around.h. The kernel's own way to read
 * ahead is not for this file: it marks a page in front of the end of what it has
 * read, and whoever comes to that page begins the next read, be it a vCPU that
 * finds all it wants in memory. This leaves no marks.
 */
static void read_around(uint64_t at, uint64_t len)
{
    uint64_t end = at + len, from;

    while (at < end) {
        at = around_next(rs->around, at, end, &from);
        ask_ahead(from, at);
    }
}

static void *fetch_thread(void *arg)
{
    QEMU_LOCK_GUARD(&rs->fetch_lock);
    for (;;) {
        Fetch *f = next_fetch();
        FetchBuffer *buffer;

        if (!f) {
            bool left = drop_old_fetches();

            if (qatomic_read(&rs->spent.slh_first)) {
                qemu_mutex_unlock(&rs->fetch_lock);
                free_spent();
                qemu_mutex_lock(&rs->fetch_lock);
                continue;
            }
            if (left) {
                qemu_cond_timedwait(&rs->fetch_cond, &rs->fetch_lock,
                                    FETCH_KEEPS / 1000);
            } else {
                qemu_cond_wait(&rs->fetch_cond, &rs->fetch_lock);
            }
            continue;
        }
        /* Nobody takes its place before it is done. */
        f->state = FETCH_BEGUN;
        qemu_mutex_unlock(&rs->fetch_lock);
        free_spent();
        count_coming(f->at, f->at + f->len, 1);
        read_around(f->at, f->len);
        buffer = g_malloc(sizeof(*buffer) + f->len);
        buffer->users = 1;
        if (!store_read(buffer->bytes, f->at, f->len)) {
            g_free(g_steal_pointer(&buffer));
        }
        count_coming(f->at, f->at + f->len, -1);
        qemu_mutex_lock(&rs->fetch_lock);
        f->buffer = buffer;
        f->state = buffer ? FETCH_DONE : FETCH_FAILED;
        f->when = g_get_monotonic_time();
        if (f->stale) {
            drop_fetch(f);
        }
    }
    return NULL;
}

/*
 * Whether all pages of a read are in memory, or on their way there from the
 * disk, where the read itself will say so. To ask takes no lock and begins
 * nothing. The count comes last: it goes up before the first page is there.
 */
static bool may_be_read(uint64_t at, uint64_t len)
{
    const uint64_t page = qemu_real_host_page_size();
    uint64_t from = ROUND_DOWN(at, page), end = ROUND_UP(at + len, page);

    return in_memory(from, end - from) >= (int64_t)(end - from) &&
           (rs->at_once != READ_COUNTS || !is_coming(from, end));
}

/*
 * RWF_NOWAIT alone is not enough: for a page that isn't there it begins to read
 * ahead, and where memory is short that waits until some is free. For a page
 * that is still on its way it does nothing, and says so.
 *
 * 1: it is there. 2: it never will be. 3: the monitor may ask again. If the lock
 * was held at a read before, nobody looks again in this call.
 */
static uint32_t read_one(const MonitorItem *item, ReadSteps *steps)
{
    struct iovec to = { rs->low + item->at, item->len };

    if (!read_can_be(item)) {
        return 2;
    }
    if (rs->at_once != READ_BLIND) {
        int flags = rs->at_once == READ_NOWAIT ? RWF_NOWAIT : 0;
        bool there = rs->at_once == READ_LOOKS ?
                     all_in_memory(item->to, item->len) :
                     may_be_read(item->to, item->len);
        ssize_t n = -1;

        step_done(steps, &steps->ask);
        if (there) {
            n = preadv2(rs->store_fd, &to, 1, item->to, flags);
            step_done(steps, &steps->copy);
        }
        qatomic_inc(&rs->reads[n == item->len ? READ_AT_ONCE :
                               there ? READ_WOULD_WAIT : READ_NOT_THERE]);
        if (n == item->len) {
            return 1;
        }
    } else {
        qatomic_inc(&rs->reads[READ_NOT_TRIED]);
    }
    return steps->held ? 3 : fetch(item, steps);
}

/*
 * A vCPU's call: the reads in the @count places from @place on. The places are
 * the monitor's again as soon as `done` says so.
 */
static void reads_now(unsigned int index, uint32_t place, uint32_t count)
{
    static Slow slow;
    uint64_t at = qatomic_load_acquire(&shared()->reads_at);
    const int64_t begin = g_get_monotonic_time();
    ReadSteps steps = { .at = begin };
    struct rusage was, is;              /* this thread's alone */
    uint32_t said[4] = { 0 };
    uint64_t bytes = 0;
    unsigned int more;
    MonitorItem *items;

    if (rs->store_fd < 0 || at < AT_HEAP || at % 8 ||
        at > rs->low_used - MONITOR_ITEMS * sizeof(*items)) {
        store_broken("place of reads", at);
        return;
    }
    if (!count || count > MONITOR_ITEMS || place > MONITOR_ITEMS - count) {
        store_broken("call for reads", (uint64_t)count << 16 | place);
        return;
    }
    getrusage(RUSAGE_THREAD, &was);
    items = (MonitorItem *)(rs->low + at) + place;
    for (uint32_t i = 0; i < count; i++) {
        const MonitorItem item = items[i];
        uint32_t done;

        if (item.what != MONITOR_DO_READ) {
            store_broken("read that it calls for", item.what);
            return;
        }
        done = read_one(&item, &steps);
        qatomic_store_release(&items[i].done, done);
        said[done]++;
        bytes += item.len;
    }
    if (!said[3]) {
        drop_taken(&steps);
    }
    if (tell_slow(&slow, steps.at - begin, steps.at, &more)) {
        getrusage(RUSAGE_THREAD, &is);
        log_later("rootstock: translation file: vCPU %u's call for %u reads of "
                  "%" PRIu64 " KiB took %.1f ms: asking what is in memory "
                  "%.1f, reading that %.1f, the search for what a thread has read %.1f, taking "
                  "that %.1f%s. %u are done, %u failed, %u are to be asked for "
                  "again; %u others over %d ms before. Meanwhile its thread "
                  "began to read %ld KiB from the disk, had %ld page faults, "
                  "and left the CPU %ld times to wait and %ld times for others",
                  index, count, bytes / KiB, (steps.at - begin) / 1000.0,
                  steps.ask / 1000.0, steps.copy / 1000.0,
                  steps.search / 1000.0, steps.take / 1000.0, steps.held ? ", and the lock was held" :
                  "", said[1], said[2], said[3], more, SLOW / 1000,
                  (is.ru_inblock - was.ru_inblock) / 2,
                  is.ru_minflt - was.ru_minflt + is.ru_majflt - was.ru_majflt,
                  is.ru_nvcsw - was.ru_nvcsw, is.ru_nivcsw - was.ru_nivcsw);
    }
}

/*
 * No vCPU is in the guest, so none is at a read. Finishes the list that was
 * given. False: that took longer than @ms.
 */
static bool store_hold(int ms)
{
    int64_t end = g_get_monotonic_time() / 1000 + ms;

    QEMU_LOCK_GUARD(&rs->store_lock);
    /* The vCPU may have been stopped before it could make the call. */
    make_call(rs->store_call);
    while (rs->writes || list_waits()) {
        int64_t left = end - g_get_monotonic_time() / 1000;

        if (left <= 0) {
            return false;
        }
        qemu_cond_timedwait(&rs->store_cond, &rs->store_lock, left);
    }
    qatomic_set(&rs->store_held, true);
    return true;
}

/* An eventfd that KVM counts up when the monitor makes the call @call */
static int call_event(uint32_t call)
{
    struct kvm_ioeventfd io = {
        .datamatch = call,
        .addr = MONITOR_PORT,
        .len = 4,
        .fd = eventfd(0, EFD_CLOEXEC),
        .flags = KVM_IOEVENTFD_FLAG_PIO | KVM_IOEVENTFD_FLAG_DATAMATCH,
    };

    if (io.fd < 0) {
        error_report("rootstock: an event for the translation file: %s",
                     strerror(errno));
        exit(1);
    }
    MUST(rs->vmfd, KVM_IOEVENTFD, &io);
    return io.fd;
}

static void store_threads(void)
{
    QemuThread thread;

    rs->store_call = call_event(MONITOR_CALL_SAVE);
    qemu_mutex_init(&rs->fetch_lock);
    qemu_cond_init(&rs->fetch_cond);
    /* The kernel is not to read ahead by itself: read_around(). */
    posix_fadvise(rs->store_fd, 0, 0, POSIX_FADV_RANDOM);
    /* There is nothing to do before the machine's first reset. */
    qatomic_set(&rs->store_held, true);
    try_reads();
    if (rs->at_once == READ_COUNTS) {
        qemu_mutex_init(&rs->come_lock);
        qemu_cond_init(&rs->come_cond);
        rs->asked = g_array_new(false, false, sizeof(Asked));
        qemu_thread_create(&thread, "rootstock-come", come_thread, NULL,
                           QEMU_THREAD_DETACHED);
    }
    qemu_thread_create(&thread, "rootstock-store", list_thread, NULL,
                       QEMU_THREAD_DETACHED);
    for (int i = 0; i < FETCHERS; i++) {
        qemu_thread_create(&thread, "rootstock-read", fetch_thread, NULL,
                           QEMU_THREAD_DETACHED);
    }
}

static void store_exit(Notifier *n, void *data)
{
    /*
     * What is written is the host's to bring to the disk, as after any other
     * write: nobody waits for that. What is lost with the power, or is left
     * here because the disk is slow, the monitor finds missing.
     */
    if (!store_hold(3000)) {
        warn_report("rootstock: the disk of '%s' is too slow to wait for. "
                    "What was translated last is translated again",
                    rs->store_path);
    }
    tell_ahead();
    tell_reads();
}

/*
 * Gives the file the length that it keeps. It is as long as the user allows, or
 * 64 GiB but not more than a tenth of what the disk has free, and never cut.
 */
static bool store_lengthen(Error **errp)
{
    uint64_t limit = QEMU_ALIGN_DOWN(rs->store_limit, 4096);
    struct stat before, after;

    if (!limit) {
        struct statvfs disk;

        limit = 64 * GiB;
        if (fstatvfs(rs->store_fd, &disk) == 0) {
            limit = MIN(limit, QEMU_ALIGN_DOWN((uint64_t)disk.f_bavail *
                                               disk.f_frsize / 10, 4096));
        }
        if (limit < 64 * MiB) {
            error_setg(errp, "the disk of '%s' has too little room",
                       rs->store_path);
            return false;
        }
    }
    if (fstat(rs->store_fd, &before) < 0) {
        error_setg_errno(errp, errno, "'%s'", rs->store_path);
        return false;
    }
    limit = MAX(limit, ROUND_UP(before.st_size, 4096));
    if (limit == before.st_size) {
        return true;
    }
    if (ftruncate(rs->store_fd, limit) < 0 ||
        fstat(rs->store_fd, &after) < 0) {
        error_setg_errno(errp, errno, "'%s' cannot have 0x%" PRIx64 " bytes",
                         rs->store_path, limit);
        return false;
    }
    if ((after.st_blocks - before.st_blocks) * 512 >
        MiB + (limit - before.st_size) / 2) {
        if (ftruncate(rs->store_fd, before.st_size) < 0) {
            warn_report("rootstock: '%s' stays as long as it is: %s",
                        rs->store_path, strerror(errno));
        }
        error_setg(errp, "the file system of '%s' has no sparse files",
                   rs->store_path);
        return false;
    }
    return true;
}

/*
 * A read of a file that was written since the last one stores the time of
 * access, and a vCPU that reads would wait for the file system's journal with
 * that. The host refuses it for the file of somebody else: then all reads go
 * through a thread. Whatever reads the file does so by this one descriptor.
 */
static void store_no_atime(void)
{
    int flags = fcntl(rs->store_fd, F_GETFL);

    if (flags < 0 || fcntl(rs->store_fd, F_SETFL, flags | O_NOATIME) < 0) {
        info_report("rootstock: reads of the translation file store the time of"
                    " access: %s", strerror(errno));
    }
}

/* $ROOTSTOCK_STORE, or else a directory in the user's cache */
static char *cache_directory(void)
{
    const char *dir = getenv("ROOTSTOCK_STORE");

    return dir && *dir ? g_strdup(dir) :
           g_build_filename(g_get_user_cache_dir(), "rootstock", NULL);
}

/*
 * Without `store` the translation file bears the machine's uuid, in the
 * cache_directory(). NULL: the machine has no uuid by which the next start
 * would find it.
 */
static char *store_place(MachineState *ms)
{
    g_autofree char *dir = cache_directory();
    g_autofree char *name = NULL;
    uint64_t uuid = 0;

    if (object_property_find(OBJECT(ms), "uuid")) {
        uuid = object_property_get_uint(OBJECT(ms), "uuid", NULL);
    }
    if (uuid) {
        name = g_strdup_printf("0x%016" PRIx64, uuid);
    } else if (qemu_uuid_set) {
        name = qemu_uuid_unparse_strdup(&qemu_uuid);
    } else {
        return NULL;
    }
    /* If this fails, so does making the file, which says why. */
    g_mkdir_with_parents(dir, 0700);
    return g_build_filename(dir, name, NULL);
}

/*
 * Nobody else knows of the files that store_place() names, so those of VMs that
 * are gone would stay unseen. A start sets the time of its own.
 */
static void store_name_old(void)
{
    const int64_t days = 60, day = 24 * 60 * 60;
    g_autofree char *dir = g_path_get_dirname(rs->store_path);
    g_autoptr(GDir) files = g_dir_open(dir, 0, NULL);
    const char *name;

    if (futimens(rs->store_fd, NULL) < 0) {
        warn_report("rootstock: '%s' keeps its old time: %s", rs->store_path,
                    strerror(errno));
    }
    while (files && (name = g_dir_read_name(files))) {
        g_autofree char *path = g_build_filename(dir, name, NULL);
        struct stat is;
        int64_t unused;

        if (lstat(path, &is) < 0 || !S_ISREG(is.st_mode)) {
            continue;
        }
        unused = (g_get_real_time() / G_USEC_PER_SEC - is.st_mtime) / day;
        if (unused >= days) {
            info_report("rootstock: '%s' takes %" PRIu64 " MiB and has not been"
                        " used for %" PRId64 " days: if its VM is gone, it can"
                        " be deleted", path, (uint64_t)is.st_blocks * 512 / MiB,
                        unused);
        }
    }
}

/* Opens the file, or makes it, for this VM alone. store_fd stays -1 if not. */
static void store_claim(Error **errp)
{
    int locked = -1;
    int fd = qemu_create(rs->store_path, O_RDWR, 0600, errp);

    if (fd < 0) {
        return;
    }
    /*
     * The kernel may hold the file of a VM that has just ended a little longer
     * than the process.
     */
    for (int tries = 0; tries < 20 && locked < 0; tries++) {
        if (tries) {
            g_usleep(25 * 1000);
        }
        locked = qemu_lock_fd(fd, 0, 0, true);
    }
    rs->store_fd = fd;
    if (locked < 0) {
        error_setg(errp, "'%s' belongs to another running VM", rs->store_path);
    } else if (store_lengthen(errp)) {
        return;
    }
    qemu_close(fd);
    rs->store_fd = -1;
}

static void store_open(MachineState *ms)
{
    static Notifier notifier = { .notify = store_exit };
    QemuThread thread;
    Error *err = NULL;
    bool placed = false;

    rs->store_fd = -1;
    if (!rs->store_path) {
        rs->store_path = store_place(ms);
        placed = rs->store_path;
    }
    if (!rs->store_path || !*rs->store_path) {
        return;
    }
    store_claim(&err);
    if (rs->store_fd < 0) {
        warn_reportf_err(err, "rootstock: no translation file: ");
        return;
    }
    store_no_atime();
    if (placed) {
        store_name_old();
    }
    qemu_mutex_init(&rs->store_lock);
    qemu_cond_init(&rs->store_cond);
    qemu_mutex_init(&rs->ahead_lock);
    qemu_cond_init(&rs->ahead_cond);
    rs->store_size = lseek(rs->store_fd, 0, SEEK_END);
    rs->around = bitmap_new(around_blocks(rs->store_size));
    qemu_thread_create(&thread, "rootstock-ahead", ahead_thread, NULL,
                       QEMU_THREAD_DETACHED);
    store_threads();
    qemu_add_exit_notifier(&notifier);
}

/* ------------------------------------------------------- large pages --- */

/*
 * How many pieces of 2 MiB the host has free. UINT_MAX: it doesn't say.
 *
 * Asking for one that isn't there has a price for all of the host: its kernel
 * then takes files out of memory, 4 MiB and more for each piece it was asked
 * for, however much is free in smaller pieces. A start's 2 GB for the monitor
 * emptied the file cache so, with 8 GB free.
 */
static unsigned int free_blocks(void)
{
    enum { ORDER = 9 };                                 /* 4 KiB << 9 */
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;
    unsigned int n = 0;

    if (!g_file_get_contents("/proc/buddyinfo", &text, NULL, NULL)) {
        return UINT_MAX;
    }
    /* "Node 0, zone   Normal", and how many of 4 KiB, of 8 KiB, and so on */
    lines = g_strsplit(text, "\n", 0);
    for (char **line = lines; *line; line++) {
        char *at = strstr(*line, "zone");

        /* The lowest 16 MiB are kept for old devices. */
        if (!at || strstr(at, "DMA ")) {
            continue;
        }
        at += strcspn(at, " ");
        at += strspn(at, " ");
        at += strcspn(at, " ");
        for (unsigned int order = 0; *at; order++) {
            char *end;
            unsigned long long free = g_ascii_strtoull(at, &end, 10);

            if (end == at) {
                break;
            }
            if (order >= ORDER) {
                n += free << (order - ORDER);
            }
            at = end;
        }
    }
    return n;
}

/*
 * With fewer pieces of 2 MiB free than that, none is asked for: the others on
 * the host take some meanwhile, and the kernel keeps some for itself.
 */
#define BLOCKS_LEFT 64
#define LOW_BLOCKS (LOW_SIZE / (2 * MiB))

/*
 * Whether the host's kernel moves other pages out of the way for a large one at
 * any first write, and not only where it was advised to.
 */
static bool first_write_waits(void)
{
    g_autofree char *text = NULL;

    return g_file_get_contents("/sys/kernel/mm/transparent_hugepage/defrag",
                               &text, NULL, NULL) &&
           strstr(text, "[always]");
}

/*
 * Takes the block @i of 2 MiB before anybody writes there. The vCPUs go on
 * meanwhile, as nothing of theirs is moved. The advice is for this block alone:
 * in what isn't taken a vCPU's first write would look for a large page, for up
 * to 0.1 s.
 *
 * One write takes it, which changes nothing, and not MADV_POPULATE_WRITE: that
 * holds the lock of the whole process's memory while the kernel looks for a
 * large page. If another thread wants to map something then, it waits, and all
 * who only want to read wait behind it, KVM among them as it looks for a page
 * that a vCPU wants. A first write needs only the lock of its own mapping, from
 * Linux 6.4 on.
 *
 * Without a large page the write leaves one small page there, not all of them.
 */
static bool take_block(unsigned int i)
{
    const unsigned int pages = 2 * MiB / qemu_real_host_page_size();
    unsigned char there[2 * MiB / (4 * KiB)];
    uint8_t *at = rs->low + i * 2 * MiB;

    if (qemu_madvise(at, 2 * MiB, QEMU_MADV_HUGEPAGE) < 0) {
        return false;
    }
    qatomic_cmpxchg(at, 0, 0);
    return mincore(at, 2 * MiB, there) == 0 && there[pages - 1] & 1;
}

/*
 * Takes the first part of the monitor's heap in large pages, before the guest's
 * memory is there. A lookup among many places takes half as long again with
 * small ones, and a host that has been up for long has few large pages left
 * once the guest has its memory: of 512 MiB then 0 to 200 were in large pages,
 * after a second of looking for some. Before it takes 10 ms for each 256 MiB.
 * What the monitor has the guest lacks, so it is not all of the heap.
 *
 * The heap is about half of the monitor's memory, as write_boot() shares it
 * out. The monitor hands it out from its end down, and has used more than this
 * two minutes after a start of macOS.
 */
#define HEAP_FIRST (512 * MiB)

static void take_heap(void)
{
    enum { PATIENCE = 300000 };                         /* microseconds */
    unsigned int end = monitor_heap_end(rs->low_used) / (2 * MiB);
    unsigned int n = MIN(end - AT_HEAP / (2 * MiB), HEAP_FIRST / (2 * MiB));
    int64_t begin = g_get_monotonic_time();

    if (free_blocks() < BLOCKS_LEFT) {
        return;
    }
    while (rs->taken < n && g_get_monotonic_time() - begin < PATIENCE) {
        if (!take_block(end - rs->taken - 1)) {
            break;
        }
        rs->taken++;
        rs->taken_from = end - rs->taken;
    }
}

/*
 * And where the monitor will have the translated code of the guest's kernel, as
 * its image says. No other code runs as much. In turns within one start of
 * macOS this code took 9 % fewer cycles in large pages than in small ones, 2 %
 * of the cycles of all translated code.
 *
 * It is to cost a start nothing: only out of what is free in such pieces.
 */
#define KERNEL_FIRST 24                                 /* blocks */

static void take_kernels_code(void)
{
    enum { PATIENCE = 50000 };                          /* microseconds */
    const MonitorImageHeader *image = (MonitorImageHeader *)rs->image;
    uint64_t from_end = (image->own_cpus >> MONITOR_KERNELS_CODE) * MiB;
    uint64_t code = rs->low_used - monitor_heap_end(rs->low_used);
    int64_t begin = g_get_monotonic_time();

    /* Anybody can write a monitor's file: they stay within its memory. */
    if (from_end < KERNEL_FIRST * 2 * MiB || from_end % (2 * MiB) ||
        code < 8 * from_end || free_blocks() < KERNEL_FIRST + BLOCKS_LEFT) {
        return;
    }
    rs->kernels_from = (rs->low_used - from_end) / (2 * MiB);
    while (rs->kernels < KERNEL_FIRST &&
           g_get_monotonic_time() - begin < PATIENCE &&
           take_block(rs->kernels_from + rs->kernels)) {
        rs->kernels++;
    }
}

/* What the monitor has done with the block @i since it was in @state */
static BlockState look_at_block(unsigned int i, BlockState state)
{
    enum { PAGES = 2 * MiB / (4 * KiB) };
    const unsigned int pages = 2 * MiB / qemu_real_host_page_size();
    unsigned char there[PAGES];
    uint8_t *at = rs->low + i * 2 * MiB;
    unsigned int n = 0;

    if (state == BLOCK_TAKEN) {
        /* All its pages are there. One that was written begins with a word. */
        for (unsigned int page = 0; page < PAGES; page++) {
            uint64_t *p = (uint64_t *)(at + page * 4 * KiB);

            for (int word = 0; word < 8; word++) {
                if (qatomic_read(&p[word])) {
                    return BLOCK_USED;
                }
            }
        }
        return state;
    }
    if (state == BLOCK_USED || mincore(at, 2 * MiB, there) < 0) {
        return state;
    }
    for (unsigned int page = 0; page < pages; page++) {
        n += there[page] & 1;
    }
    return n >= pages / 2 ? BLOCK_USED : state == BLOCK_REFUSED ? state :
           n ? BLOCK_BEGUN : BLOCK_EMPTY;
}

/*
 * Has the monitor's memory in large pages: translated code and the monitor's
 * page tables are in there, and with small pages large programs take 2 to 4 %
 * more cycles.
 *
 * A vCPU's first write is no place to look for one. On a host whose memory is
 * in pieces the kernel moves other pages out of the way for that, which takes
 * up to hundreds of milliseconds and often ends without one, and all the others
 * wait too if that vCPU holds a lock of the monitor's. So this thread takes the
 * blocks that the monitor will come to next, and only while the host has enough
 * of them free. What was written in small pages stays there.
 *
 * The guest's RAM is not for this thread: hostmem.c has it in large pages
 * before there is a vCPU or a device.
 */
static void *large_pages(void *opaque)
{
    enum { AHEAD = 8, LEAST = 20, MOST = 2000 };         /* blocks; ms */
    static Slow slow;
    g_autofree uint8_t *state = g_new0(uint8_t, LOW_BLOCKS);
    unsigned int pause = LEAST;
    bool small = false;
    int64_t none = 0;

    memset(state + rs->taken_from, BLOCK_TAKEN, rs->taken);
    memset(state + rs->kernels_from, BLOCK_TAKEN, rs->kernels);
    for (;;) {
        bool few = free_blocks() < BLOCKS_LEFT;
        int64_t now = g_get_monotonic_time() / 1000;
        int i;

        /*
         * What was taken stays large. For the rest the kernel is not to look at
         * a first write, where it would wait or has hardly any left: it takes
         * the host's files out of memory for each.
         */
        if (!small && (few || first_write_waits())) {
            small = qemu_madvise(rs->low, LOW_SIZE, QEMU_MADV_NOHUGEPAGE) == 0;
        }
        for (i = 0; i < LOW_BLOCKS; i++) {
            state[i] = look_at_block(i, state[i]);
        }
        i = next_block(state, LOW_BLOCKS, AHEAD);
        pause = MIN(pause * 2, MOST);
        if (i >= 0 && few) {
            qatomic_set(&rs->no_large_page, rs->no_large_page + 1);
            none = none ?: now;
            if (now - none > 30000 && !rs->told_small) {
                rs->told_small = true;
                warn_report("rootstock: the host has had no free memory in"
                            " pieces of 2 MiB for half a minute. Programs may"
                            " take some percent more cycles");
            }
        } else if (i >= 0) {
            do {
                int64_t begin = g_get_monotonic_time(), end;
                bool did = take_block(i);
                unsigned int more;

                end = g_get_monotonic_time();
                if (tell_slow(&slow, end - begin, end, &more)) {
                    log_later("rootstock: a large page took %.1f ms on its "
                              "thread%s; %u others over %d ms before",
                              (end - begin) / 1000.0, did ? "" :
                              ", and there was none", more, SLOW / 1000);
                }
                state[i] = did ? BLOCK_TAKEN : BLOCK_REFUSED;
                qatomic_set(&rs->ahead_blocks, rs->ahead_blocks + did);
                i = next_block(state, LOW_BLOCKS, AHEAD);
            } while (i >= 0 && free_blocks() >= BLOCKS_LEFT);
            pause = LEAST;
            none = 0;
        }
        g_usleep(pause * 1000);
    }
    return NULL;
}

/* For the end of the log. */
static void tell_holds(void)
{
    info_report("rootstock: all vCPUs were held %u times, for %.1f ms together"
                " and %.1f ms at most", rs->held,
                (double)rs->held_sum / SCALE_MS,
                (double)rs->held_longest / SCALE_MS);
}

static void tell_large_pages(void)
{
    info_report("rootstock: large pages: %u blocks of 2 MiB taken at the start"
                " and %u ahead of the monitor, and the host had too few %u"
                " times", rs->taken + rs->kernels,
                qatomic_read(&rs->ahead_blocks),
                qatomic_read(&rs->no_large_page));
}

/* ------------------------------------------------------------- start --- */

/*
 * The memory that holds the first instruction, where it is not the RAM: the
 * firmware's own. The monitor has to know of it, as it fetches code and walks
 * page tables only in memory it was told of.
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
 * What the host has for this process and all it starts: its RAM, or what the
 * control groups around the process allow, if one of them allows less
 */
static uint64_t host_memory(void)
{
    uint64_t least = qemu_get_host_physmem();
    g_autofree char *groups = NULL, *path = NULL;
    char *at, *end;

    if (!g_file_get_contents("/proc/self/cgroup", &groups, NULL, NULL)) {
        return least;
    }
    /* The line of version 2, whose groups all lie in one tree */
    at = g_str_has_prefix(groups, "0::/") ? groups : strstr(groups, "\n0::/");
    if (!at) {
        return least;
    }
    at = strchr(at, '/');
    end = strchr(at, '\n');
    path = g_strdup_printf("/sys/fs/cgroup%.*s", end ? (int)(end - at) :
                           (int)strlen(at), at);
    while (strlen(path) > strlen("/sys/fs/cgroup")) {
        g_autofree char *file = g_strdup_printf("%s/memory.max", path);
        g_autofree char *text = NULL;
        const char *behind;
        uint64_t max;

        /* "max" is no number: this group has no limit */
        if (g_file_get_contents(file, &text, NULL, NULL) &&
            qemu_strtou64(text, &behind, 10, &max) == 0) {
            least = MIN(least, max);
        }
        *strrchr(path, '/') = 0;
    }
    return least;
}

/*
 * How much of its memory the monitor may use, for translated code and what it
 * knows of it: half of what the host has beside the guest's RAM. It takes less
 * work with more, but a host that runs out of memory costs far more than that.
 */
static uint64_t monitor_memory(uint64_t guest)
{
    uint64_t host = host_memory();
    uint64_t half = host > guest ? (host - guest) / 2 : 0;

    return QEMU_ALIGN_DOWN(MIN(MAX(half, GiB), LOW_SIZE), 2 * MiB);
}

/* Of so much memory: the heap goes from AT_HEAP to here, the rest is code. */
static uint64_t monitor_heap_end(uint64_t size)
{
    return ROUND_UP(size / 2 + AT_HEAP, 2 * MiB);
}

#define NO_CLOCK "so time could run backwards in the guest, and macOS stops " \
    "when it does: the lines with `tsc` in `sudo dmesg` say why, and an " \
    "update of the PC's BIOS may cure it"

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
    MachineClass *mc = MACHINE_GET_CLASS(ms);
    CPUARMState *env = cpu_env(first_cpu);
    ARMCPU *cpu = ARM_CPU(first_cpu);
    MonitorImageHeader *image = (MonitorImageHeader *)rs->image;
    MonitorBoot *boot = (MonitorBoot *)(rs->low + AT_BOOT);
    const MonitorBoot was = *boot;
    size_t lines = offsetof(MonitorShared, irq_cpu);
    MemoryRegionSection ram;
    uint64_t gicd, gicr, cache;
    int khz;

    if (!rs->gic || rs->gic->mmio[0].addr == (hwaddr)-1 ||
        rs->gic->mmio[1].addr == (hwaddr)-1) {
        error_report("rootstock: the machine %s has no GICv3", mc->name);
        exit(1);
    }
    /* Its distributor, and its one region of redistributors */
    gicd = rs->gic->mmio[0].addr;
    gicr = rs->gic->mmio[1].addr;
    ram = memory_region_find(ms->ram, 0, 1);
    g_assert(ram.mr);
    khz = ioctl(first_cpu->accel->fd, KVM_GET_TSC_KHZ, 0);
    if (khz <= 0) {
        error_report("rootstock: KVM gives no rate of the time-stamp counter "
                     "(%s), " NO_CLOCK, khz ? strerror(errno) : "0");
        exit(1);
    }
    rs->tsc_khz = khz;
    /* The monitor shares out both spans together: it needs no equal ones. */
    cache = monitor_heap_end(rs->low_used);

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
        .tsc_hz = khz * 1000ULL,
        .pa_bits = rs->low_bit,
        .spis = rs->spis,
        .gicd = gicd,
        .gicr = gicr,
        .firmware = wider ? was.firmware : firmware_span(ram.mr, env->pc),
        .engine = rs->engine,
        .store_len = rs->store_fd < 0 ? 0 : rs->store_size,
        .cpu_numbers = guest_cpu_numbers(image, rs->monitor),
        .midr = guest_cpu_midr(image, rs->monitor),
        .own_cpus = rs->own->there,
        .mwait_leaves = rs->mwait_leaves,
        .wide = wide,
    };
    memory_region_unref(ram.mr);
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

static void start_vcpu(AccelCPUState *a, unsigned int index)
{
    struct kvm_mp_state runnable = { .mp_state = KVM_MP_STATE_RUNNABLE };
    struct kvm_segment data = {
        .limit = 0xffffffff, .selector = 0x10, .type = 3,
        .present = 1, .db = 1, .s = 1, .g = 1,
    };
    struct kvm_segment code = {
        .limit = 0xffffffff, .selector = 8, .type = 11,
        .present = 1, .l = 1, .s = 1, .g = 1,
    };
    struct kvm_regs regs = {
        .rip = AT_IMAGE,
        .rflags = 2,
        .rdi = AT_BOOT,
        .rsi = index,
    };
    struct kvm_sregs sregs = a->sregs;
    struct {
        struct kvm_msrs head;
        struct kvm_msr_entry list[8];
    } msrs = {
        .head.nmsrs = rs->flush_call ? 8 : 7,
        .list = {
            { .index = 0x277, .data = 0x0007040600070406ULL },  /* PAT */
            { .index = 0xc0000081 },    /* STAR */
            { .index = 0xc0000082 },    /* LSTAR */
            { .index = 0xc0000084 },    /* SFMASK */
            { .index = 0xc0000102 },    /* KERNEL_GS_BASE */
            { .index = 0xc0000103 },    /* TSC_AUX */
            { .index = 0x6e0 },         /* TSC_DEADLINE */
            { .index = HV_GUEST_OS_ID },    /* KVM's own calls are on */
        },
    };

    sregs.cs = code;
    sregs.ds = sregs.es = sregs.fs = sregs.gs = sregs.ss = data;
    sregs.cr0 = X86_CR0_PE | X86_CR0_MP | X86_CR0_ET | X86_CR0_NE | X86_CR0_PG;
    sregs.cr3 = AT_TABLES;
    sregs.cr4 = X86_CR4_PAE | X86_CR4_OSFXSR | X86_CR4_OSXMMEXCPT;
    sregs.efer = X86_EFER_LME | X86_EFER_LMA | X86_EFER_NXE;

    MUST(a->fd, KVM_SET_SREGS, &sregs);
    MUST(a->fd, KVM_SET_REGS, &regs);
    MUST(a->fd, KVM_SET_FPU, &a->fpu);
    MUST(a->fd, KVM_SET_XCRS, &a->xcrs);
    MUST(a->fd, KVM_SET_DEBUGREGS, &a->debugregs);
    MUST(a->fd, KVM_SET_LAPIC, &a->lapic);
    if (MUST(a->fd, KVM_SET_MSRS, &msrs) != msrs.head.nmsrs) {
        error_report("rootstock: KVM does not know all of the vCPU's MSRs");
        exit(1);
    }
    MUST(a->fd, KVM_SET_VCPU_EVENTS, &a->events);
    MUST(a->fd, KVM_SET_MP_STATE, &runnable);
}

/* The vCPU that this thread runs, one of the monitor's own too */
static __thread AccelCPUState *here;

static void rootstock_ipi(int sig)
{
    if (here) {
        qatomic_set(&here->run->immediate_exit, 1);
    }
}

static void set_cpuid(int fd, unsigned int id)
{
    size_t size = sizeof(*rs->cpuid) +
                  rs->cpuid->nent * sizeof(rs->cpuid->entries[0]);
    g_autofree struct kvm_cpuid2 *cpuid = g_memdup2(rs->cpuid, size);
    unsigned int i;

    for (i = 0; i < cpuid->nent; i++) {
        struct kvm_cpuid_entry2 *e = &cpuid->entries[i];

        switch (e->function) {
        case 1:
            /* The APIC's id; x2APIC and TSC deadline, which KVM's APIC has */
            e->ebx = (e->ebx & 0x00ffffff) | id << 24;
            e->ecx |= 1U << 21 | 1U << 24;
            break;
        case 0xb:
        case 0x1f:
            e->edx = id;
            break;
        }
    }
    MUST(fd, KVM_SET_CPUID2, cpuid);
}

/* What a module of the host's KVM says of one of its features */
static bool kvm_has(const char *parameter)
{
    g_autofree char *path = g_strdup_printf("/sys/module/%s", parameter);
    g_autofree char *is = NULL;

    return g_file_get_contents(path, &is, NULL, NULL) &&
           (is[0] == 'Y' || is[0] == '1');
}

/*
 * A vCPU that empties the TLB of the others asks each of them by an interrupt.
 * One whose memory the host has swapped out sleeps in KVM until it is back, and
 * takes none until then, so all would wait for the host's disk. Hyper-V's call
 * for it doesn't wait for such a vCPU: KVM empties its TLB before it runs
 * again. KVM answers that call where CPUID says that this is Hyper-V. Its own
 * leaves then have another place, so only a monitor that looks there too, and
 * says so, gets them.
 */
static bool has_flush_call(void)
{
    const MonitorImageHeader *image = (MonitorImageHeader *)rs->image;
    unsigned int major, minor;
    struct utsname host;

    /*
     * The monitor needs a call that comes back once those that do run have left
     * the guest, which Linux 5.17 brought, and a CPU that walks the monitor's
     * page tables by itself.
     */
    return image->own_cpus & MONITOR_FINDS_KVM && uname(&host) == 0 &&
           sscanf(host.release, "%u.%u", &major, &minor) == 2 &&
           (major > 5 || (major == 5 && minor >= 17)) &&
           (kvm_has("kvm_amd/parameters/npt") ||
            kvm_has("kvm_intel/parameters/ept")) &&
           ioctl(rs->fd, KVM_CHECK_EXTENSION, KVM_CAP_HYPERV_TLBFLUSH) > 0;
}

/* There is room for them: see get_cpuid(). */
static void add_flush_call(void)
{
    const struct kvm_cpuid_entry2 leaves[HV_LEAVES] = {
        { .function = 0x40000000, .eax = 0x40000004,    /* the last one */
          .ebx = 0x756e694c, .ecx = 0x564b2078, .edx = 0x7648204d },
        { .function = 0x40000001, .eax = 0x31237648 },  /* "Hv#1" */
        { .function = 0x40000002 },
        /* The MSRs for calls, and for a vCPU's number */
        { .function = 0x40000003, .eax = 1U << 5 | 1U << 6 },
        { .function = 0x40000004, .eax = 1U << 2 },     /* the flush */
    };
    unsigned int i;

    for (i = 0; i < rs->cpuid->nent; i++) {
        struct kvm_cpuid_entry2 *e = &rs->cpuid->entries[i];

        if (e->function >> 8 == 0x400000) {
            e->eax += e->function == 0x40000000 ? 0x100 : 0;
            e->function += 0x100;
        }
    }
    memcpy(&rs->cpuid->entries[i], leaves, sizeof(leaves));
    rs->cpuid->nent += HV_LEAVES;
}

/* The call names vCPUs by these. KVM's own are the order they were made in. */
static void number_vcpu(int fd, unsigned int index)
{
    struct {
        struct kvm_msrs head;
        struct kvm_msr_entry number;
    } msrs = {
        .head.nmsrs = 1,
        .number = { .index = HV_VP_INDEX, .data = index },
    };

    if (MUST(fd, KVM_SET_MSRS, &msrs) != 1) {
        error_report("rootstock: KVM does not take a vCPU's number");
        exit(1);
    }
}

/* Of Hyper-V's interface: its first synthetic interrupt, which ends itself */
#define HV_SINT0                0x40000090
#define HV_SINT_AUTO_EOI        (1ULL << 17)

/*
 * The CPUs of some hosts (AMD's AVIC, Intel's IPI virtualization) send an
 * interrupt from one vCPU to another without KVM. No one has run macOS that
 * way yet, so it is switched off for this machine: KVM gives up all of the
 * APIC's acceleration, for all vCPUs, once one of them has an interrupt of
 * Hyper-V's that ends itself. Without it each interrupt sent and each end of
 * one is an exit, as on the hosts that have no such CPU.
 *
 * That interrupt never comes, and it must not: it would end without the
 * monitor's word. Its vector is one of those that x86 keeps for exceptions
 * (16 to 31), which no device and no vCPU may send. QEMU sends MONITOR_VECTOR
 * alone, and the monitor has no other than 0xe0 to 0xe3 and 0xff.
 */
static void apic_exits(int fd)
{
    const uint64_t vector = 31;
    struct kvm_enable_cap synic = { .cap = KVM_CAP_HYPERV_SYNIC2 };
    struct {
        struct kvm_msrs head;
        struct kvm_msr_entry sint;
    } msrs = {
        .head.nmsrs = 1,
        .sint = {
            .index = HV_SINT0,
            .data = HV_SINT_AUTO_EOI | vector,
        },
    };
    bool can = kvm_has("kvm_amd/parameters/avic") ||
               kvm_has("kvm_intel/parameters/enable_ipiv");
    int ret;

    QEMU_BUILD_BUG_ON(MONITOR_VECTOR < 32);
    if (!can) {
        info_report("rootstock: this host's KVM can't have the CPU send "
                    "interrupts by itself");
        return;
    }
    ret = ioctl(fd, KVM_ENABLE_CAP, &synic);
    if (ret == 0) {
        ret = ioctl(fd, KVM_SET_MSRS, &msrs);
    }
    if (ret == 1) {
        info_report("rootstock: this host's CPU can send interrupts by itself: "
                    "switched off for this machine");
    } else {
        warn_report("rootstock: this host's CPU can send interrupts by itself, "
                    "which is untested, and KVM refused to switch it off: %s",
                    ret < 0 ? strerror(errno) : "it doesn't know how");
    }
}

/* What KVM adds to the host's counter for a vCPU. False: Linux before 5.16. */
static bool tsc_offset(int fd, unsigned long request, uint64_t *offset)
{
    struct kvm_device_attr attr = {
        .group = KVM_VCPU_TSC_CTRL,
        .attr = KVM_VCPU_TSC_OFFSET,
        .addr = (uintptr_t)offset,
    };

    return ioctl(fd, request, &attr) == 0;
}

static void make_vcpu(AccelCPUState *a, unsigned int index)
{
    for (unsigned int attempt = 0; ; attempt++) {
        a->fd = ioctl(rs->vmfd, KVM_CREATE_VCPU, (unsigned long)index);
        if (a->fd >= 0) {
            break;
        }
        if (errno != ENOMEM || attempt == 6) {
            error_report("rootstock: KVM_CREATE_VCPU %u: %s", index,
                         strerror(errno));
            exit(1);
        }
        warn_report("rootstock: KVM_CREATE_VCPU %u out of memory,"
                    " retrying (%u/6)", index, attempt + 1);
        g_usleep(25000U << attempt);
    }
    a->stats = ioctl(a->fd, KVM_GET_STATS_FD, NULL);
    a->run = mmap(NULL, rs->run_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                  a->fd, 0);
    if (a->run == MAP_FAILED) {
        error_report("rootstock: mapping a vCPU: %s", strerror(errno));
        exit(1);
    }
    set_cpuid(a->fd, index);
    if (rs->flush_call) {
        number_vcpu(a->fd, index);
    }
    if (index == 0) {
        apic_exits(a->fd);      /* one vCPU says it for all of them */
        rs->can_stand = tsc_offset(a->fd, KVM_GET_DEVICE_ATTR, &a->tsc_offset);
        if (!rs->can_stand) {
            warn_report("rootstock: this Linux is older than 5.16: the guest "
                        "sees the machine's stops and the host's sleep as a "
                        "jump of its counter");
        }
    }
    MUST(a->fd, KVM_GET_SREGS, &a->sregs);
    MUST(a->fd, KVM_GET_FPU, &a->fpu);
    MUST(a->fd, KVM_GET_XCRS, &a->xcrs);
    MUST(a->fd, KVM_GET_DEBUGREGS, &a->debugregs);
    MUST(a->fd, KVM_GET_VCPU_EVENTS, &a->events);
    MUST(a->fd, KVM_GET_LAPIC, &a->lapic);
}

#ifndef sigev_notify_thread_id          /* older C libraries have no name for it */
#define sigev_notify_thread_id _sigev_un._tid
#endif

/* On the thread of a vCPU, which a signal then gets out of the guest */
static void take_signals(AccelCPUState *a, unsigned int index)
{
    struct sigaction action = { .sa_handler = rootstock_ipi };
    struct sigevent wakes = { .sigev_notify = SIGEV_THREAD_ID,
                              .sigev_signo = SIG_IPI };
    sigset_t set;

    here = a;
    sigaction(SIG_IPI, &action, NULL);
    wakes.sigev_notify_thread_id = qemu_get_thread_id();
    a->has_wakes = timer_create(CLOCK_BOOTTIME, &wakes, &a->wakes) == 0;
    pthread_sigmask(SIG_BLOCK, NULL, &set);
    sigdelset(&set, SIG_IPI);
    pthread_sigmask(SIG_SETMASK, &set, NULL);

    a->thread = pthread_self();
    a->schedstat = qemu_open_old("/proc/thread-self/schedstat", O_RDONLY);
    if (pthread_getcpuclockid(a->thread, &a->used) == 0) {
        qatomic_store_release(&rs->watched[index], a);
    }
}

/*
 * What KVM counts, such as exits by their cause, for QMP's query-stats: a
 * file that says itself what is in it. Without it there are no answers.
 */
static void add_stats(StatsResultList **result, int fd, const char *path,
                      strList *names)
{
    struct kvm_stats_header head;
    g_autofree char *descs = NULL;
    StatsList *list = NULL;
    size_t size;

    if (fd < 0 || pread(fd, &head, sizeof(head), 0) != sizeof(head)) {
        return;
    }
    size = sizeof(struct kvm_stats_desc) + head.name_size;
    descs = g_malloc(size * head.num_desc);
    if (pread(fd, descs, size * head.num_desc, head.desc_offset) !=
        size * head.num_desc) {
        return;
    }
    for (uint32_t i = 0; i < head.num_desc; i++) {
        struct kvm_stats_desc *desc = (void *)(descs + size * i);
        g_autofree uint64_t *data = g_new(uint64_t, desc->size);
        size_t bytes = sizeof(*data) * desc->size;
        Stats *one;

        if (!apply_str_list_filter(desc->name, names) ||
            pread(fd, data, bytes, head.data_offset + desc->offset) != bytes) {
            continue;
        }
        one = g_new0(Stats, 1);
        one->name = g_strdup(desc->name);
        one->value = g_new0(StatsValue, 1);
        if (desc->size == 1) {
            one->value->type = QTYPE_QNUM;
            one->value->u.scalar = data[0];
        } else {
            one->value->type = QTYPE_QLIST;
            for (int n = desc->size - 1; n >= 0; n--) {
                QAPI_LIST_PREPEND(one->value->u.list, data[n]);
            }
        }
        QAPI_LIST_PREPEND(list, one);
    }
    add_stats_entry(result, STATS_PROVIDER_KVM, path, list);
}

static void query_stats(StatsResultList **result, StatsTarget target,
                        strList *names, strList *targets, Error **errp)
{
    CPUState *cpu;

    if (target == STATS_TARGET_VM) {
        add_stats(result, rs->stats, NULL, names);
    } else if (target == STATS_TARGET_VCPU) {
        CPU_FOREACH(cpu) {
            const char *path = cpu->parent_obj.canonical_path;

            if (cpu->accel && apply_str_list_filter(path, targets)) {
                add_stats(result, cpu->accel->stats, path, names);
            }
        }
    }
}

/* The kernel's documentation has what each name means. */
static void query_stats_schemas(StatsSchemaList **result, Error **errp)
{
}

/* --------------------------------------------------------------- run --- */

/* Prints what the monitor's log has that is new. No vCPU waits for it. */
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
        g_string_assign(rs->log_last, rs->log_line->str);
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
    if (rs->booted && !qatomic_read(&rs->refused)) {
        finish_log();
        tell_large_pages();
        tell_holds();
    }
}

static void print_vcpu(const AccelCPUState *a, unsigned int index)
{
    struct kvm_regs r;
    struct kvm_sregs s;

    if (ioctl(a->fd, KVM_GET_REGS, &r) < 0 ||
        ioctl(a->fd, KVM_GET_SREGS, &s) < 0) {
        return;
    }
    fprintf(stderr, "vCPU %u: rip %016llx rsp %016llx rbp %016llx flags %llx\n"
            "rax %016llx rbx %016llx rcx %016llx rdx %016llx\n"
            "rsi %016llx rdi %016llx r8  %016llx r9  %016llx\n"
            "r10 %016llx r11 %016llx r12 %016llx r13 %016llx\n"
            "r14 %016llx r15 %016llx cr2 %016llx cr3 %016llx\n"
            "cr0 %llx cr4 %llx efer %llx cs %x\n",
            index, r.rip, r.rsp, r.rbp, r.rflags,
            r.rax, r.rbx, r.rcx, r.rdx, r.rsi, r.rdi, r.r8, r.r9,
            r.r10, r.r11, r.r12, r.r13, r.r14, r.r15, s.cr2, s.cr3,
            s.cr0, s.cr4, s.efer, s.cs.selector);
}

static const MonitorRegisters *registers(unsigned int index);

/* This vCPU has shown its registers as it is asked to now. */
static bool parks_now(unsigned int index)
{
    uint32_t park = qatomic_read(&shared()->park);
    const MonitorRegisters *r = registers(index);

    return park && (!r || r->parked == park);
}

/*
 * On its own thread, with the lock that whoever lets the vCPUs go on holds. It
 * may have been let go on between its look at `park` and its `parked`: nobody
 * would wake it then.
 */
static void forget_late(AccelCPUState *a, unsigned int index)
{
    if (a->parked && !parks_now(index)) {
        a->parked = false;
    }
}

/* The monitor's `out` to MONITOR_PORT: 0 to go on, -1 to stop the machine. */
static int monitor_call(AccelCPUState *a, unsigned int index, uint32_t call)
{
    if ((call & 0xff) == MONITOR_CALL_READ) {
        reads_now(index, call >> 8 & 0xff, call >> 16);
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
        /* All of a look comes at its end, if it is of interest. */
        if (!rs->looks) {
            print_log();
        }
        return 0;
    case MONITOR_CALL_CRASH:
        qatomic_set(&rs->ended, true);
        finish_log();
        error_report("rootstock: the monitor has stopped (vCPU %u)", index);
        return -1;
    case MONITOR_CALL_READY:
        return 0;
    case MONITOR_CALL_PARKED:
        /* One that is late for the last park goes on, and calls again. */
        if (!parks_now(index)) {
            return 0;
        }
        a->parked = true;
        return EXCP_INTERRUPT;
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
    case MONITOR_CALL_SAVE:
        /* KVM takes this one where there is a file. */
        return 0;
    case MONITOR_CALL_FITS:
        if (!rs->looks) {
            error_report("rootstock: the monitor looked where it was to run");
            return -1;
        }
        rs->fits = true;
        qatomic_store_release(&rs->looked, true);
        return EXCP_INTERRUPT;
    case MONITOR_CALL_NO_STATE:
        if (rs->looks) {
            qatomic_store_release(&rs->looked, true);
            return EXCP_INTERRUPT;
        }
        qatomic_set(&rs->ended, true);
        finish_log();
        error_report("rootstock: the monitor cannot go on with this saved "
                     "machine");
        qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                               EXIT_FAILURE);
        return EXCP_INTERRUPT;
    case MONITOR_CALL_REFUSED:
        /* The log has the reason in a sentence, and this is its last line. */
        qatomic_set(&rs->ended, true);
        qatomic_set(&rs->refused, true);
        finish_log();
        error_report("rootstock: this machine can't run that system");
        qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                               EXIT_FAILURE);
        return EXCP_INTERRUPT;
    default:
        error_report("rootstock: the monitor made call %u, which this QEMU "
                     "does not know", call);
        return -1;
    }
}

/* What the vCPU came out of the guest for. As monitor_call(), or -1 */
static int handle_exit(AccelCPUState *a, unsigned int index)
{
    struct kvm_run *run = a->run;

    switch (run->exit_reason) {
    case KVM_EXIT_MMIO: {
        uint64_t at = run->mmio.phys_addr;
        uint64_t low = 1ULL << rs->low_bit;

        address_space_rw(&address_space_memory, at >= low ? at - low : at,
                         MEMTXATTRS_UNSPECIFIED, run->mmio.data,
                         run->mmio.len, run->mmio.is_write);
        return 0;
    }
    case KVM_EXIT_IO:
        if (run->io.port == MONITOR_PORT && run->io.size == 4 &&
            run->io.count == 1 && run->io.direction == KVM_EXIT_IO_OUT) {
            return monitor_call(a, index, ldl_he_p((uint8_t *)run +
                                                   run->io.data_offset));
        }
        error_report("rootstock: the monitor used I/O port 0x%x",
                     run->io.port);
        return -1;
    case KVM_EXIT_IRQ_WINDOW_OPEN:
        return 0;
    case KVM_EXIT_SHUTDOWN:
        finish_log();
        error_report("rootstock: the monitor faulted in its fault handler");
        return -1;
    case KVM_EXIT_INTERNAL_ERROR:
        finish_log();
        error_report("rootstock: KVM could not go on, internal error %u",
                     run->internal.suberror);
        return -1;
    case KVM_EXIT_FAIL_ENTRY:
        error_report("rootstock: the CPU refused to run the vCPU: 0x%" PRIx64,
                     (uint64_t)run->fail_entry.hardware_entry_failure_reason);
        return -1;
    default:
        error_report("rootstock: KVM left with reason %u, which this QEMU "
                     "does not know", run->exit_reason);
        return -1;
    }
}

static void tsc_deadline(int fd, unsigned long request, uint64_t *deadline)
{
    struct {
        struct kvm_msrs head;
        struct kvm_msr_entry msr;
    } one = {
        .head.nmsrs = 1,
        .msr = { .index = 0x6e0, .data = *deadline },
    };

    must(fd, request, &one, "a vCPU's TSC deadline");
    *deadline = one.msr.data;
}

/*
 * The guest's counter stands still while the machine does. macOS takes how long
 * something lasts from there, and Safari gives up a page whose picture took
 * more than 15 s: a machine that was stopped for longer, or whose host slept,
 * would lose it. A Mac's own counter stands in its sleep as well, and so does
 * the one of a machine that is saved and loaded. The guest's time of day is
 * late by as much until it asks the machine's clock again, and few guests do so
 * by themselves: hence follow_guest().
 *
 * For these two the vCPU is out of KVM_RUN and stays so.
 */
static bool note_counter(AccelCPUState *a)
{
    if (!tsc_offset(a->fd, KVM_GET_DEVICE_ATTR, &a->tsc_offset)) {
        return false;
    }
    tsc_deadline(a->fd, KVM_GET_MSRS, &a->tsc_deadline);
    return true;
}

static void set_counter(AccelCPUState *a, uint64_t stood)
{
    uint64_t offset = a->tsc_offset - stood;

    /* It took the same a moment ago. */
    if (!tsc_offset(a->fd, KVM_SET_DEVICE_ATTR, &offset)) {
        error_report("rootstock: setting a vCPU's counter: %s",
                     strerror(errno));
        exit(1);
    }
    /*
     * KVM's timer was set by the old offset and may have fired since. One that
     * comes too early does no harm: the monitor looks what is due.
     */
    tsc_deadline(a->fd, KVM_SET_MSRS, &a->tsc_deadline);
}

static int64_t clock_ns(clockid_t clock)
{
    struct timespec now;

    clock_gettime(clock, &now);
    return now.tv_sec * NANOSECONDS_PER_SECOND + now.tv_nsec;
}

/* The two clocks go apart in a sleep of the host's, by no less than this. */
#define SLEPT (NANOSECONDS_PER_SECOND / 1000)

/* How long the host has slept since it started, in ns */
static int64_t host_slept(void)
{
    int64_t before, slept;

    /* This thread may lose its CPU between the two. */
    do {
        before = clock_ns(CLOCK_MONOTONIC);
        slept = clock_ns(CLOCK_BOOTTIME) - before;
    } while (clock_ns(CLOCK_MONOTONIC) - before > SLEPT / 4);
    return slept;
}

/* From a vCPU that is out of KVM_RUN. Between two marks both go as fast. */
static CounterMark mark_counter(AccelCPUState *a)
{
    CounterMark mark = { 0 };
    int64_t least = INT64_MAX;
    uint64_t offset;

    if (!tsc_offset(a->fd, KVM_GET_DEVICE_ATTR, &offset)) {
        return mark;
    }
    for (int i = 0; i < 10; i++) {
        uint64_t from = cpu_get_host_ticks();
        int64_t awake = clock_ns(CLOCK_MONOTONIC_RAW);
        int64_t took = cpu_get_host_ticks() - from;

        if (took < least) {
            least = took;
            mark.guest = from + took / 2 + offset;
            mark.awake = awake;
        }
    }
    return mark;
}

/*
 * The host's sleep. Linux has every thread stand still before it, and for that
 * a vCPU comes out of KVM_RUN as by a signal. So none is in the guest when the
 * host wakes, and each looks for a sleep before it goes back: whatever tells
 * the guest of it, or stops the machine for it, comes later.
 *
 * Through suspend to idle the CPU's counter goes on, and the guest's would step
 * by all of it. After suspend to memory it mostly begins anew, and KVM moves
 * the offsets by itself. So what counts is how much further the guest's counter
 * has come than the clock that stood still.
 *
 * Under the BQL. All vCPUs come out and get the same.
 */
static void host_woke(void)
{
    int64_t slept = host_slept(), was = qatomic_read(&rs->slept);
    CounterMark now;
    Hold hold;
    uint64_t awake, stood;
    int64_t step, spare;
    CPUState *cpu;

    if (!rs->stands || !rs->mark.awake || slept - was < SLEPT) {
        return;                 /* another vCPU was here first */
    }
    hold = vcpus_hold();
    now = mark_counter(first_cpu->accel);
    awake = muldiv64(now.awake - rs->mark.awake, rs->tsc_khz, 1000 * 1000);
    step = now.guest - rs->mark.guest - awake;
    /* It never goes back: this is more than the marks can be off by. */
    spare = rs->tsc_khz + (awake >> 24);
    stood = step > spare ? step - spare : 0;
    if (stood) {
        CPU_FOREACH(cpu) {
            if (note_counter(cpu->accel)) {
                set_counter(cpu->accel, stood);
            }
        }
        if (rs->own->there && note_counter(&rs->own->a)) {
            set_counter(&rs->own->a, stood);
        }
    }
    now.guest -= stood;
    rs->mark = now;
    qatomic_set(&rs->slept, slept);
    vcpus_release(hold, "as the host had slept", NULL, NULL);
    info_report("rootstock: the host slept for %.1f s. The guest's counter was "
                "%.1f s further by it, and stands where it was",
                (double)(slept - was) / NANOSECONDS_PER_SECOND,
                (double)step / (rs->tsc_khz * 1000.0));
}

static bool counter_should_stand(void)
{
    return qatomic_read(&rs->can_stand) &&
           (qatomic_read(&rs->stands_anyway) || qemu_guest_sets_clock());
}

/*
 * Between its look for a sleep and KVM_RUN a vCPU has some instructions left. If
 * the host sleeps just there it goes in without a look, and the guest sees its
 * counter step, and go back once another vCPU has looked. So each has a signal
 * to come by a clock that goes on in the sleep: it is due when the host wakes,
 * and has KVM_RUN come back at once. Put off each second, it never comes else.
 * But one that is due and was not taken yet would be gone by that, so nothing is
 * put off until a vCPU has seen the sleep.
 */
static void out_after_sleep(void)
{
    static const struct itimerspec soon = { .it_value.tv_sec = 2 };

    if (host_slept() - qatomic_read(&rs->slept) >= SLEPT) {
        return;
    }
    for (unsigned int i = 0; i < MONITOR_MAX_CPUS; i++) {
        AccelCPUState *a = qatomic_load_acquire(&rs->watched[i]);

        if (a && a->has_wakes) {
            timer_settime(a->wakes, 0, &soon, NULL);
        }
    }
}

/*
 * The guest may say at any time that it sets its clock, or be another one after
 * a reset or a load. From then on its counter stands, or goes on as the host's
 * does: what was noted before is of no use. Under the BQL.
 */
static void follow_guest(void)
{
    bool stands = counter_should_stand();

    if (stands != rs->stands) {
        Hold hold = vcpus_hold();

        rs->stood = 0;
        qatomic_set(&rs->slept, host_slept());
        rs->mark = mark_counter(first_cpu->accel);
        qatomic_set(&rs->stands, stands);
        if (stands) {
            out_after_sleep();
        }
        vcpus_release(hold, "as the guest's counter changed its way", NULL,
                      NULL);
    }
}

/*
 * Before each entry, so it is short. A thread that stood still for the sleep
 * came out by a signal, or was out all the time, and then for long.
 */
static bool may_have_slept(AccelCPUState *a)
{
    return unlikely(counter_should_stand() != qatomic_read(&rs->stands)) ||
           (qatomic_read(&rs->stands) && (a->signalled ||
            cpu_get_host_ticks() - a->left > rs->tsc_khz * 10ULL));
}

/* Whether follow_guest() or host_woke() has to do before this vCPU goes in */
static bool has_slept(AccelCPUState *a)
{
    if (counter_should_stand() != qatomic_read(&rs->stands) ||
        (qatomic_read(&rs->stands) &&
         host_slept() - qatomic_read(&rs->slept) >= SLEPT)) {
        return true;
    }
    a->signalled = false;
    a->left = cpu_get_host_ticks();
    return false;
}

static void is_out(AccelCPUState *a, bool signalled)
{
    if (qatomic_read(&rs->stands)) {
        a->signalled = signalled;
        a->left = cpu_get_host_ticks();
    }
}

/* ------------------------------------------------- a vCPU that hangs --- */

/*
 * A vCPU that hangs in the monitor with its interrupts off can't say so, and
 * soon the others wait for it: the machine stands still, with all CPUs busy.
 * The monitor may keep a number for each vCPU that goes up at each interrupt it
 * takes, `alive_at`. Where one stands still although its vCPU hardly sleeps, the
 * log gets where that vCPU is.
 */
#define ALIVE_TICKS 3           /* so many seconds it stands still */
#define LOOKS 3                 /* 100 ms from one to the next */
/*
 * It has run for so long meanwhile. One that got no CPU took no interrupt
 * either, and hangs nowhere.
 */
#define ALIVE_RAN (100 * 1000 * 1000)
#define TURN (500 * 1000)       /* Linux gives a thread more than this at once */

/* What watch_thread() knows of a vCPU, at its last ticks */
typedef struct Watch {
    uint64_t number;
    unsigned int still;         /* ticks at which it was the same */
    int64_t ran;                /* what its thread had run at the first */
    int64_t used[ALIVE_TICKS];  /* awake_ns() */
    enum { WATCH_NOT, WATCH_HANGS, WATCH_NEVER_OUT } found;
    unsigned int looks;
    struct { uint64_t rip, rsp, flags; } at[LOOKS];
} Watch;

/*
 * How long the vCPU's thread has been awake: it ran, or it waited for a CPU on a
 * host that has more to do. Where Linux does not count the second, the first,
 * which is in @ran too.
 */
static int64_t awake_ns(const AccelCPUState *a, int64_t *ran)
{
    char text[64];
    int64_t waited;
    ssize_t n = pread(a->schedstat, text, sizeof(text) - 1, 0);

    if (n > 0) {
        text[n] = 0;
        if (sscanf(text, "%" SCNd64 " %" SCNd64, ran, &waited) == 2 && *ran) {
            return *ran + waited;
        }
    }
    *ran = clock_ns(a->used);
    return *ran;
}

/*
 * On the vCPU's thread, out of KVM_RUN and with `immediate_exit` cleared: a
 * question that comes behind this sets that again.
 */
static void tell_where(AccelCPUState *a)
{
    struct kvm_regs r;

    if (unlikely(qatomic_load_acquire(&a->look)) &&
        ioctl(a->fd, KVM_GET_REGS, &r) == 0) {
        a->rip = r.rip;
        a->rsp = r.rsp;
        a->flags = r.rflags;
        qatomic_store_release(&a->look, false);
    }
}

/*
 * Has the vCPU out of the guest for a moment. If it doesn't come in 1 s, that is
 * the host's kernel. But the first turn on a CPU is enough to come out, and on a
 * busy host it may have had none.
 */
static void look_where(AccelCPUState *a, Watch *w)
{
    int64_t before, after;

    awake_ns(a, &before);
    qatomic_store_release(&a->look, true);
    pthread_kill(a->thread, SIG_IPI);
    for (int i = 0; i < 1000; i++) {
        g_usleep(1000);
        if (!qatomic_load_acquire(&a->look)) {
            w->at[w->looks].rip = a->rip;
            w->at[w->looks].rsp = a->rsp;
            w->at[w->looks].flags = a->flags;
            w->looks++;
            if (a->flags & X86_FLAGS_IF) {
                /* It takes interrupts, or does again. */
                w->found = WATCH_NOT;
            }
            return;
        }
    }
    qatomic_set(&a->look, false);
    awake_ns(a, &after);
    w->found = after - before < TURN ? WATCH_NOT : WATCH_NEVER_OUT;
}

/* The vCPUs' numbers, or NULL: the monitor has none, or not yet. */
static const uint8_t *alive_numbers(unsigned int cpus, bool *told)
{
    uint64_t at = qatomic_load_acquire(&shared()->alive_at);
    uint64_t size = cpus * MONITOR_ALIVE_STEP;
    uint64_t end = rs->low_used;        /* It makes one heap of both spans. */

    if (!at) {
        return NULL;
    }
    if (at % sizeof(uint64_t) || at < AT_HEAP || at > end || size > end - at) {
        if (!*told) {
            warn_report("rootstock: the monitor says that its vCPUs' numbers "
                        "are at 0x%" PRIx64 ", which is not in its memory: "
                        "nobody looks whether one hangs", at);
            *told = true;
        }
        return NULL;
    }
    return rs->low + at;
}

/* True: something hangs, and the log has it. */
static bool look_at_hanging(Watch *watches, unsigned int cpus,
                            const uint8_t *numbers)
{
    unsigned int hang = 0;

    for (int look = 0; look < LOOKS; look++) {
        if (look) {
            g_usleep(100 * 1000);
        }
        for (unsigned int i = 0; i < cpus; i++) {
            Watch *w = &watches[i];
            AccelCPUState *a = qatomic_load_acquire(&rs->watched[i]);

            if (w->found != WATCH_HANGS) {
                continue;
            }
            if (a) {
                look_where(a, w);
            } else {
                w->found = WATCH_NOT;
            }
        }
    }
    /* Whoever stops the machine has the vCPUs out for a time of its own. */
    if (!runstate_is_running()) {
        return false;
    }
    for (unsigned int i = 0; i < cpus; i++) {
        Watch *w = &watches[i];

        if (w->found != WATCH_NOT && w->number !=
            qatomic_read((uint64_t *)(numbers + i * MONITOR_ALIVE_STEP))) {
            w->found = WATCH_NOT;
        }
        hang += w->found != WATCH_NOT;
    }
    if (!hang) {
        return false;
    }
    warn_report("rootstock: %u of %u vCPUs hang: they never sleep and take no "
                "interrupts", hang, cpus);
    for (unsigned int i = 0; i < cpus; i++) {
        Watch *w = &watches[i];
        g_autoptr(GString) line = g_string_new(NULL);

        if (w->found == WATCH_NOT) {
            continue;
        }
        g_string_printf(line, "vCPU %u, for %u s:", i, w->still);
        for (unsigned int look = 0; look < w->looks; look++) {
            g_string_append_printf(line, "%s rip %" PRIx64 " rsp %" PRIx64
                                   " flags %" PRIx64, look ? "," : "",
                                   w->at[look].rip, w->at[look].rsp,
                                   w->at[look].flags);
        }
        if (w->found == WATCH_NEVER_OUT) {
            g_string_append_printf(line, "%s it does not come out of the "
                                   "guest: it hangs in the host",
                                   w->looks ? ";" : "");
        }
        info_report("rootstock: %s", line->str);
    }
    return true;
}

/* Costs one look at each number and at each thread's time a second. */
static void *watch_thread(void *arg)
{
    g_autofree Watch *watches = g_new0(Watch, MONITOR_MAX_CPUS);
    int64_t ticks[ALIVE_TICKS] = { 0 }, quiet = 0;
    unsigned int cpus = current_machine->smp.cpus;
    bool told = false;

    for (uint64_t tick = 0;; tick++) {
        const uint8_t *numbers;
        unsigned int n = cpus, slot = tick % ALIVE_TICKS;
        unsigned int last = (slot + ALIVE_TICKS - 1) % ALIVE_TICKS;
        int64_t now, before = ticks[slot];
        bool runs, hangs = false;

        g_usleep(G_USEC_PER_SEC);
        if (qatomic_read(&rs->stands)) {
            out_after_sleep();
        }
        if (cpus < MONITOR_MAX_CPUS &&
            qatomic_load_acquire(&rs->watched[cpus])) {
            n++;                /* the monitor's own */
        }
        numbers = alive_numbers(n, &told);
        runs = numbers && runstate_is_running();
        now = clock_ns(CLOCK_MONOTONIC);
        ticks[slot] = now;
        for (unsigned int i = 0; i < n; i++) {
            Watch *w = &watches[i];
            AccelCPUState *a = qatomic_load_acquire(&rs->watched[i]);
            int64_t ran = 0, used = a && runs ? awake_ns(a, &ran) : 0;
            int64_t first = w->used[slot];
            uint64_t number = !runs ? 0 :
                qatomic_read((uint64_t *)(numbers + i * MONITOR_ALIVE_STEP));

            w->used[slot] = used;
            w->still = used && w->used[last] && w->number == number ?
                       w->still + 1 : 0;
            w->number = number;
            w->looks = 0;
            if (!w->still) {
                w->ran = ran;
            }
            /* The others soon wait for one that hangs. They belong to it. */
            w->found = ran - w->ran >= ALIVE_RAN &&
                       used - w->used[last] >= (now - ticks[last]) / 6 * 5 ?
                       WATCH_HANGS : WATCH_NOT;
            hangs |= w->found && w->still >= ALIVE_TICKS &&
                     used - first >= (now - before) / 6 * 5;
        }
        if (hangs && now >= quiet && look_at_hanging(watches, n, numbers)) {
            quiet = now + 60 * NANOSECONDS_PER_SECOND;
        }
    }
    return NULL;
}

/*
 * Runs until something is to be done under the BQL: what that is comes back
 * from monitor_call(), or is EXCP_INTERRUPT where @leave asks for it, or -1.
 */
static int run_until(CPUState *cpu, const bool *leave)
{
    struct kvm_run *run = cpu->accel->run;
    int ret;

    bql_unlock();
    cpu_exec_start(cpu);

    do {
        int err;

        /* Pairs with the store-release in cpu_exit, or in park(). */
        if (qatomic_load_acquire(leave)) {
            /* KVM is entered even so, to finish a device access's `mov`. */
            qatomic_set(&run->immediate_exit, 1);
        }
        accel_cpu_ioctl_begin(cpu);
        while (unlikely(may_have_slept(cpu->accel)) && has_slept(cpu->accel)) {
            accel_cpu_ioctl_end(cpu);
            bql_lock();
            follow_guest();
            host_woke();
            bql_unlock();
            accel_cpu_ioctl_begin(cpu);
        }
        err = ioctl(cpu->accel->fd, KVM_RUN, 0) < 0 ? errno : 0;
        is_out(cpu->accel, err == EINTR);
        accel_cpu_ioctl_end(cpu);

        if (err == EINTR || err == EAGAIN) {
            qatomic_set(&run->immediate_exit, 0);
            tell_where(cpu->accel);
            ret = EXCP_INTERRUPT;
            break;
        }
        if (err) {
            finish_log();
            error_report("rootstock: running a vCPU: %s", strerror(err));
            ret = -1;
            break;
        }
        ret = handle_exit(cpu->accel, cpu->cpu_index);
    } while (ret == 0);

    cpu_exec_end(cpu);
    bql_lock();
    forget_late(cpu->accel, cpu->cpu_index);
    if (ret < 0) {
        print_vcpu(cpu->accel, cpu->cpu_index);
        if (!rs->looks) {
            vm_stop(RUN_STATE_INTERNAL_ERROR);
        }
    }
    return ret;
}

/* ----------------------------------------- a vCPU of the monitor's --- */

/* Runs it until it is wanted out. -1: it cannot go on. */
static int own_run(OwnCPU *own)
{
    struct kvm_run *run = own->a.run;
    int ret = 0;

    while (ret == 0) {
        int err;

        if (unlikely(may_have_slept(&own->a)) && has_slept(&own->a)) {
            return EXCP_INTERRUPT;
        }
        err = ioctl(own->a.fd, KVM_RUN, 0) < 0 ? errno : 0;
        is_out(&own->a, err == EINTR);

        if (err == EINTR || err == EAGAIN) {
            return EXCP_INTERRUPT;
        }
        if (err) {
            finish_log();
            error_report("rootstock: running the monitor's own vCPU: %s",
                         strerror(err));
            return -1;
        }
        if (run->exit_reason == KVM_EXIT_MMIO) {
            finish_log();
            error_report("rootstock: the monitor's own vCPU went to a device, "
                         "at 0x%" PRIx64, (uint64_t)run->mmio.phys_addr);
            return -1;
        }
        ret = handle_exit(&own->a, own->index);
    }
    return ret;
}

static void *own_thread(void *arg)
{
    OwnCPU *own = arg;

    take_signals(&own->a, own->index);
    qemu_mutex_lock(&own->lock);
    for (;;) {
        int ret;

        while (!own->runs || own->holds || own->a.parked) {
            qemu_cond_wait(&own->cond, &own->lock);
        }
        if (has_slept(&own->a)) {
            qemu_mutex_unlock(&own->lock);
            bql_lock();
            follow_guest();
            host_woke();
            bql_unlock();
            qemu_mutex_lock(&own->lock);
            continue;
        }
        if (own->fresh) {
            start_vcpu(&own->a, own->index);
            own->fresh = false;
        }
        own->inside = true;
        qemu_mutex_unlock(&own->lock);
        ret = own_run(own);
        if (ret < 0) {
            print_vcpu(&own->a, own->index);
            qemu_system_vmstop_request_prepare();
            qemu_system_vmstop_request(RUN_STATE_INTERNAL_ERROR);
        }
        qemu_mutex_lock(&own->lock);
        forget_late(&own->a, own->index);
        own->inside = false;
        qatomic_set(&own->a.run->immediate_exit, 0);
        tell_where(&own->a);
        if (ret < 0) {
            own->runs = false;
        }
        qemu_cond_broadcast(&own->cond);
    }
    return NULL;
}

/* Under its lock: it is out of the guest behind this, if it may not be there */
static void own_wait_out(OwnCPU *own)
{
    if (own->inside) {
        /* KVM looks at that when it is entered, so none comes too early. */
        qatomic_set(&own->a.run->immediate_exit, 1);
        pthread_kill(own->thread.thread, SIG_IPI);
    }
    while (own->inside) {
        qemu_cond_wait(&own->cond, &own->lock);
    }
}

/* Has it out of the guest until own_release() */
static void own_hold(void)
{
    OwnCPU *own = rs->own;

    if (own->there) {
        QEMU_LOCK_GUARD(&own->lock);
        own->holds++;
        own_wait_out(own);
    }
}

static void own_release(void)
{
    OwnCPU *own = rs->own;

    if (own->there) {
        QEMU_LOCK_GUARD(&own->lock);
        own->holds--;
        qemu_cond_broadcast(&own->cond);
    }
}

/* With the machine, which runs or stands still from now on */
static void own_go(bool runs)
{
    OwnCPU *own = rs->own;

    if (own->there) {
        QEMU_LOCK_GUARD(&own->lock);
        own->runs = runs;
        if (runs) {
            qemu_cond_broadcast(&own->cond);
        } else {
            own_wait_out(own);
        }
    }
}

/* Parked it stays out of the guest, until this lets it on. */
static void own_unpark(void)
{
    OwnCPU *own = rs->own;

    if (own->there) {
        QEMU_LOCK_GUARD(&own->lock);
        own->a.parked = false;
        qemu_cond_broadcast(&own->cond);
    }
}

/*
 * Waits until it is parked like the others, or for @ms. True: it is. Where the
 * machine stands still already it runs for so long.
 */
static bool own_parks(int64_t ms)
{
    OwnCPU *own = rs->own;
    int64_t end = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + ms;
    bool ran;

    if (!own->there) {
        return true;
    }
    QEMU_LOCK_GUARD(&own->lock);
    ran = own->runs;
    own->runs = true;
    qemu_cond_broadcast(&own->cond);
    while ((!own->a.parked || own->inside) && own->runs) {
        int64_t left = end - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

        if (left <= 0) {
            break;
        }
        qemu_cond_timedwait(&own->cond, &own->lock, left);
    }
    /* It stays as it was, also where it has failed meanwhile. */
    own->runs &= ran;
    if (!own->runs) {
        own_wait_out(own);
    }
    return own->a.parked && !own->inside;
}

/*
 * At each reset, while it is held. It is made at the first, if the monitor has
 * work for one and the host has a thread that the ARM machine leaves: sharing
 * one with the guest's vCPUs it would only be in their way.
 */
static void own_reset(void)
{
    const MonitorImageHeader *image = (MonitorImageHeader *)rs->image;
    unsigned int cpus = current_machine->smp.cpus;
    OwnCPU *own = rs->own;

    if (!own->there && image->own_cpus &&
        cpus < MONITOR_MAX_CPUS && g_get_num_processors() > cpus) {
        own->index = cpus;
        make_vcpu(&own->a, own->index);
        own->holds = 1;
        /* A guest's reset changes no state that own_go() would be told of. */
        own->runs = runstate_is_running();
        own->there = true;
        qemu_thread_create(&own->thread, "rootstock-own", own_thread, own,
                           QEMU_THREAD_DETACHED);
        info_report("rootstock: the monitor has a vCPU of its own");
    }
    own->fresh = true;
    own->a.parked = false;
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
        /* A second kick sends no signal while this is set. */
        qatomic_set_mb(&cpu->thread_kicked, false);
        if (run_until(cpu, &rs->park_over) < 0) {
            break;
        }
    }
    /*
     * What came meanwhile may have been for more than this. A vCPU that went
     * back to the guest with it unseen could stay there for ever.
     */
    qatomic_set_mb(&cpu->thread_kicked, false);
    qatomic_set(&cpu->exit_request, true);
    if (!cpu->accel->parked && !qatomic_read(&rs->ended)) {
        warn_report("rootstock: the monitor did not tell vCPU %d's ARM "
                    "registers in time. The x86 ones:", cpu->cpu_index);
        print_vcpu(cpu->accel, cpu->cpu_index);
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
    own_unpark();
}


/* Where the monitor writes a vCPU's registers, or NULL where it does not. */
static const MonitorRegisters *registers(unsigned int index)
{
    uint64_t at = qatomic_load_acquire(&shared()->registers_at);
    uint64_t size = qatomic_read(&shared()->registers_size);

    if (size < sizeof(MonitorRegisters) || size > MiB || size % 8 ||
        at < AT_IMAGE || at % 8 || at > LOW_SIZE - MONITOR_MAX_CPUS * MiB) {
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
    own_unpark();
    rs->park_failed = 0;
    qatomic_set(&rs->park_over, false);
    rs->parks = rs->parks + 1 ?: 1;
    qatomic_set(&shared()->park, rs->parks);
    CPU_FOREACH(cpu) {
        rs->parking++;
        async_run_on_cpu(cpu, park_one, RUN_ON_CPU_NULL);
    }
    if (rs->own->there) {
        call_monitor(rs->own->index);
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

    left = end - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (!own_parks(MAX(left, 0)) && !qatomic_read(&rs->ended)) {
        warn_report("rootstock: the monitor's own vCPU did not come to a stop "
                    "in time");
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
    }
}

static bool look_at_file(const char *name, SavedFile *file)
{
    struct stat st;

    if (stat(name, &st) < 0) {
        return false;
    }
    file->size = st.st_size;
    file->changed = st.st_mtim.tv_sec * NANOSECONDS_PER_SECOND +
                    st.st_mtim.tv_nsec;
    return true;
}

/* A file that got another time, and the one it had */
typedef struct Parted {
    int fd;
    struct timespec was;
} Parted;

/* False if one of them did not get its time back. Closes them. */
static bool put_times_back(GArray *files)
{
    bool all = true;

    for (unsigned int i = 0; i < files->len; i++) {
        Parted *file = &g_array_index(files, Parted, i);
        struct timespec times[2] = { { .tv_nsec = UTIME_OMIT }, file->was };

        all &= futimens(file->fd, times) == 0 && fsync(file->fd) == 0;
        close(file->fd);
    }
    g_array_set_size(files, 0);
    return all;
}

/*
 * The machine is about to run, and its disks part from the memory that was
 * saved with them. That must be on the disk before anything of the guest's
 * is: a flush of the guest's keeps what it wrote but not the time, so after
 * a power cut the saved memory would seem to fit. The time is another than
 * before even where the clock was set back. Where one of them can't be marked
 * none is, and the saved machine is as good as before.
 */
static bool part_from_saved(Error **errp)
{
    g_autoptr(GArray) parted = g_array_new(false, false, sizeof(Parted));
    int64_t began = g_get_monotonic_time(), took;
    BlockDriverState *bs = NULL;

    while ((bs = bdrv_next_node(bs))) {
        struct stat st;
        Parted file;
        SavedFile was, is;
        int fd, tries = 0, why;
        bool done;

        if (!bs->drv || strcmp(bs->drv->format_name, "file") ||
            bdrv_is_read_only(bs)) {
            continue;
        }
        fd = open(bs->filename, O_RDONLY | O_CLOEXEC);
        done = fd >= 0 && look_at_file(bs->filename, &was) &&
               fstat(fd, &st) == 0;
        if (done) {
            file = (Parted) { fd, st.st_mtim };
            g_array_append_val(parted, file);
        }
        do {
            /* Some file systems count in seconds */
            if (tries) {
                g_usleep(20 * 1000);
            }
            done = done && futimens(fd, NULL) == 0 &&
                   look_at_file(bs->filename, &is);
        } while (done && is.changed == was.changed && tries++ < 150);
        done = done && is.changed != was.changed && fsync(fd) == 0;
        if (!done) {
            why = errno;
            if (put_times_back(parted)) {
                error_setg_errno(errp, why, "'%s' cannot be marked as changed "
                                 "since the VM was saved", bs->filename);
            } else {
                error_setg_errno(errp, why, "'%s' cannot be marked as changed "
                                 "since the VM was saved, and others that were "
                                 "still are: the saved VM is lost",
                                 bs->filename);
            }
            return false;
        }
    }
    for (unsigned int i = 0; i < parted->len; i++) {
        close(g_array_index(parted, Parted, i).fd);
    }
    /* Nothing answers in the meantime. The disk may be another's just then. */
    took = g_get_monotonic_time() - began;
    if (took > G_USEC_PER_SEC) {
        info_report("rootstock: the saved VM waited %" PRId64 " ms for the disk "
                    "before it could go on", took / 1000);
    }
    return true;
}

/* Every vCPU is out of KVM_RUN for these two, and stays so. */
static void counter_stops(void)
{
    CPUState *cpu;

    follow_guest();
    if (!rs->stands) {
        return;
    }
    host_woke();                /* if no vCPU has looked since */
    CPU_FOREACH(cpu) {
        if (!note_counter(cpu->accel)) {
            return;
        }
    }
    if (rs->own->there && !note_counter(&rs->own->a)) {
        return;
    }
    rs->stood = cpu_get_host_ticks();
}

static void counter_goes_on(void)
{
    /* One for all of them, so that they agree as before */
    uint64_t stood = cpu_get_host_ticks() - rs->stood;
    CPUState *cpu;

    follow_guest();
    if (!rs->stands) {
        return;
    }
    if (rs->stood) {
        CPU_FOREACH(cpu) {
            set_counter(cpu->accel, stood);
        }
        if (rs->own->there) {
            set_counter(&rs->own->a, stood);
        }
    }
    rs->stood = 0;
    /* A sleep in the meantime is a part of that. */
    qatomic_set(&rs->slept, host_slept());
    rs->mark = mark_counter(first_cpu->accel);
}

/*
 * The first to hear that the machine stops, and the last that it runs. The
 * vCPUs park before the devices come to rest, as what a vCPU still has to do
 * to its next ARM instruction may be a device's.
 */
static void state_changed(void *opaque, bool running, RunState state)
{
    Error *err = NULL;

    if (!running && state != RUN_STATE_SHUTDOWN &&
        state != RUN_STATE_INTERNAL_ERROR) {
        park();
    }
    if (running) {
        if (rs->loads && !rs->whole) {
            error_report("rootstock: the saved VM is not whole, or was not saved "
                         "under Rootstock");
            exit(EXIT_FAILURE);
        }
        if (rs->tied && !part_from_saved(&err)) {
            error_prepend(&err, "rootstock: ");
            error_report_err(err);
            exit(EXIT_FAILURE);
        }
        rs->loads = rs->tied = false;
        rs->ran = true;
        counter_goes_on();
        release();
        if (qatomic_read(&rs->wants_wide)) {
            qemu_bh_schedule(rs->widen);
        }
    }
    own_go(running);
    if (!running) {
        counter_stops();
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
    make_vcpu(cpu->accel, cpu->cpu_index);
    cpu->vcpu_dirty = true;
    take_signals(cpu->accel, cpu->cpu_index);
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

    /*
     * No machine that runs under Rootstock unplugs a vCPU. For one that did,
     * this would have to wait for watch_thread(), which may look at it now.
     */
    qatomic_set(&rs->watched[cpu->cpu_index], NULL);
    if (cpu->accel->has_wakes) {
        timer_delete(cpu->accel->wakes);
    }
    here = NULL;
    if (cpu->accel->schedstat >= 0) {
        close(cpu->accel->schedstat);
    }
    munmap(cpu->accel->run, rs->run_size);
    close(cpu->accel->fd);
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
    bool there = rs->own->there;

    if (there) {
        own_hold();
    }
    own_reset();
    if (rs->store_fd >= 0) {
        store_hold(INT_MAX);
        tell_ahead();
        tell_reads();
    }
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
    if (rs->store_fd >= 0) {
        qatomic_set(&rs->store_held, false);
    }
    own_release();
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
                       "saved yet");
            return NULL;
        }
        if (!is_parked(cpu->accel, cpu->cpu_index)) {
            error_setg(errp, "vCPU %d has not come to a stop between two "
                       "instructions", cpu->cpu_index);
            return NULL;
        }
    }
    if (rs->own->there && !is_parked(&rs->own->a, rs->own->index)) {
        error_setg(errp, "the monitor's own vCPU has not come to a stop");
        return NULL;
    }
    if (!len || len > MONITOR_STATE_LEN || at < AT_IMAGE ||
        at > LOW_SIZE - len) {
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

/*
 * After a machine's creation, which its reset has started, or behind a saved
 * one's memory and devices. Some of those set their lines while they are
 * loaded, so the lines come last.
 */
static void rootstock_synchronize_post_init(CPUState *cpu)
{
    SavedState *saved = rs->saved;

    if (cpu != first_cpu || !rs->resumes) {
        return;
    }
    rs->resumes = false;
    go_on_from(saved->state, saved->len);
    memcpy(shared()->level, saved->level, sizeof(saved->level));
    memcpy(shared()->raised, saved->raised, sizeof(saved->raised));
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
     * once: the copies are then as they were read, or never were. Nobody asks
     * during a save: a vCPU that was late for the stop would go on for a
     * moment, and might change memory that is saved already.
     */
    if (!current_cpu && !cpu->accel->parked && !rs->saving &&
        (!rs->park_failed || now - rs->park_failed > PARK_AGAIN)) {
        park();
    }
}

static void rootstock_synchronize_pre_loadvm(CPUState *cpu)
{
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
    ops->cpu_thread_is_idle = rootstock_cpu_thread_is_idle;
    ops->handle_interrupt = generic_handle_interrupt;
    ops->synchronize_post_reset = rootstock_synchronize_post_reset;
    ops->synchronize_post_init = rootstock_synchronize_post_init;
    ops->synchronize_state = rootstock_synchronize_state;
    ops->synchronize_pre_loadvm = rootstock_synchronize_pre_loadvm;
    ops->insert_gdbstub_breakpoint = rootstock_insert_breakpoint;
    ops->remove_gdbstub_breakpoint = rootstock_insert_breakpoint;
}

/* ------------------------------------------------------- the machine --- */

static bool load_monitor(Error **errp)
{
    const char *name = rs->monitor ?: "rootstock.bin";
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    g_autofree char *sum = NULL;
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
    /* Who reads the log has to know which of the monitors was at work. */
    sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, rs->image,
                                      rs->image_size);
    info_report("rootstock: the sha256 of the monitor's file begins with %.16s",
                sum);
    return true;
}

static bool get_cpuid(Error **errp)
{
    unsigned int n = 256, i, bits = 36;

    rs->cpuid = g_malloc0(sizeof(*rs->cpuid) +
                          (n + HV_LEAVES) * sizeof(rs->cpuid->entries[0]));
    rs->cpuid->nent = n;
    if (ioctl(rs->fd, KVM_GET_SUPPORTED_CPUID, rs->cpuid) < 0) {
        error_setg_errno(errp, errno, "asking KVM for its CPU features");
        return false;
    }
    for (i = 0; i < rs->cpuid->nent; i++) {
        if (rs->cpuid->entries[i].function == 0x80000008) {
            bits = rs->cpuid->entries[i].eax & 0xff;
        }
    }
    rs->flush_call = has_flush_call();
    if (rs->flush_call) {
        add_flush_call();
        info_report("rootstock: a vCPU can empty the TLB of one that waits "
                    "for the host");
    }
    /*
     * The top half of the guest-physical addresses is for the ARM machine's
     * first 4 GiB, the rest for its other addresses. More than 40 bits would
     * be no use: macOS maps no more.
     */
    rs->low_bit = MIN(bits - 1, 40);
    return true;
}

/*
 * The guest's time is the CPU's counter. Linux keeps time by something else
 * where it has seen the counter jump, or differ from one CPU to the other. A
 * host that is a virtual machine itself has the counter behind its own names.
 */
static bool check_clock(Error **errp)
{
    g_autofree char *source = NULL;

    if (!g_file_get_contents("/sys/devices/system/clocksource/clocksource0/"
                             "current_clocksource", &source, NULL, NULL)) {
        return true;
    }
    g_strchomp(source);
    if (strcmp(source, "tsc") && strcmp(source, "kvm-clock") &&
        !g_str_has_prefix(source, "hyperv_clocksource")) {
        error_setg(errp, "this PC's Linux keeps time by `%s` and not by the "
                   "CPU's time-stamp counter, " NO_CLOCK, source);
        return false;
    }
    return true;
}

static bool open_kvm(Error **errp)
{
    static const struct { int cap; const char *name; } needed[] = {
        { KVM_CAP_SPLIT_IRQCHIP, "a local APIC of its own" },
        { KVM_CAP_SIGNAL_MSI, "message interrupts" },
        { KVM_CAP_IOEVENTFD, "doorbells" },
        { KVM_CAP_IMMEDIATE_EXIT, "immediate exits" },
        { KVM_CAP_READONLY_MEM, "read-only memory" },
        { KVM_CAP_TSC_DEADLINE_TIMER, "the TSC deadline timer" },
        { KVM_CAP_XCRS, "XCR0" },
        { KVM_CAP_DEBUGREGS, "debug registers" },
    };
    struct kvm_enable_cap split = { .cap = KVM_CAP_SPLIT_IRQCHIP };
    struct kvm_enable_cap mwait = {
        .cap = KVM_CAP_X86_DISABLE_EXITS,
        .args = { KVM_X86_DISABLE_EXITS_MWAIT },
    };
    uint64_t identity = AT_KVM_IDENTITY;
    unsigned int i;

    rs->fd = qemu_open("/dev/kvm", O_RDWR, NULL);
    if (rs->fd < 0) {
        error_setg(errp, errno == ENOENT || errno == ENODEV || errno == ENXIO ?
                   "there is no KVM: turn on virtualization (Intel VT-x, AMD "
                   "SVM) in the PC's BIOS" : errno == EACCES || errno == EPERM ?
                   "your user may not open /dev/kvm: mostly the group kvm may" :
                   "/dev/kvm can't be opened");
        return false;
    }
    if (ioctl(rs->fd, KVM_GET_API_VERSION, 0) != KVM_API_VERSION) {
        error_setg(errp, "/dev/kvm has another API version");
        return false;
    }
    for (i = 0; i < ARRAY_SIZE(needed); i++) {
        if (ioctl(rs->fd, KVM_CHECK_EXTENSION, needed[i].cap) <= 0) {
            error_setg(errp, "this host's KVM lacks %s", needed[i].name);
            return false;
        }
    }
    rs->run_size = MUST(rs->fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    do {
        rs->vmfd = ioctl(rs->fd, KVM_CREATE_VM, 0);
    } while (rs->vmfd < 0 && errno == EINTR);
    if (rs->vmfd < 0) {
        error_setg_errno(errp, errno, "creating a virtual machine");
        return false;
    }
    rs->stats = ioctl(rs->vmfd, KVM_GET_STATS_FD, NULL);
    MUST(rs->vmfd, KVM_SET_IDENTITY_MAP_ADDR, &identity);
    MUST(rs->vmfd, KVM_SET_TSS_ADDR, AT_KVM_TSS);
    MUST(rs->vmfd, KVM_ENABLE_CAP, &split);
#ifdef KVM_X86_QUIRK_SLOT_ZAP_ALL
    /*
     * KVM drops what it has mapped of the whole guest when a piece of memory
     * goes, unless told not to. A graphics device's memory comes and goes.
     */
    i = ioctl(rs->fd, KVM_CHECK_EXTENSION, KVM_CAP_DISABLE_QUIRKS2);
    if ((int)i > 0 && i & KVM_X86_QUIRK_SLOT_ZAP_ALL) {
        struct kvm_enable_cap quirk = {
            .cap = KVM_CAP_DISABLE_QUIRKS2,
            .args = { KVM_X86_QUIRK_SLOT_ZAP_ALL },
        };

        MUST(rs->vmfd, KVM_ENABLE_CAP, &quirk);
    }
#endif
    /*
     * The monitor waits a moment for work with mwaitx before it halts. KVM
     * takes that instruction for itself, and goes on at once: a wait is then
     * two exits, over and over. A halt is still to give the CPU back, and a
     * loop of pauses too. The monitor is told, as it can't try it out: on a
     * busy host the way out and back can take as long as a wait.
     */
    i = ioctl(rs->vmfd, KVM_CHECK_EXTENSION, KVM_CAP_X86_DISABLE_EXITS);
    rs->mwait_leaves = (int)i <= 0 || !(i & KVM_X86_DISABLE_EXITS_MWAIT) ||
                       ioctl(rs->vmfd, KVM_ENABLE_CAP, &mwait) != 0;
    info_report("rootstock: MWAIT %s", rs->mwait_leaves ?
                "leaves the virtual machine: the host's KVM insists" :
                "waits in the CPU");
    return true;
}

/* --------------------------------------------------- a saved machine --- */

static void describe_machine(SavedState *saved)
{
    const MonitorBoot *boot = (MonitorBoot *)(rs->low + AT_BOOT);

    saved->cpus = boot->cpus;
    saved->spis = boot->spis;
    saved->pa_bits = boot->pa_bits;
    saved->counter_hz = boot->counter_hz;
    saved->gicd = boot->gicd;
    saved->gicr = boot->gicr;
}

/*
 * The files that disks are in, those behind an overlay too. @names has room
 * for as many. False where there are more, or one cannot be looked at. Only
 * a file tells when it was written, a disk of the host's does not.
 */
static bool look_at_files(SavedState *saved, const char **names, Error **errp)
{
    BlockDriverState *bs = NULL;

    saved->n_files = 0;
    while ((bs = bdrv_next_node(bs))) {
        if (!bs->drv || !bs->drv->protocol_name) {
            continue;
        }
        if (strcmp(bs->drv->format_name, "file")) {
            if (bdrv_is_read_only(bs)) {
                continue;
            }
            error_setg(errp, "'%s' is not a file, so nobody could tell "
                       "whether it has changed since the VM was saved",
                       bs->filename);
            return false;
        }
        if (saved->n_files == MAX_FILES) {
            error_setg(errp, "a VM with more than %d disk files cannot be "
                       "saved", MAX_FILES);
            return false;
        }
        if (!look_at_file(bs->filename, &saved->files[saved->n_files])) {
            error_setg_errno(errp, errno, "'%s'", bs->filename);
            return false;
        }
        names[saved->n_files++] = bs->filename;
    }
    return true;
}

/* Everything of the monitor's is there once all vCPUs are parked. */
static bool put_state(void *opaque, Error **errp)
{
    SavedState *saved = rs->saved;
    const char *names[MAX_FILES];
    const uint8_t *state;
    uint32_t len;

    if (!rs->saving) {
        error_setg(errp, "a VM is saved to a file of its own, by a migration, "
                   "and not into its disk");
        return false;
    }
    if (rs->ran) {
        error_setg(errp, "the VM has run while it was being saved");
        return false;
    }
    state = parked_state(&len, errp);
    if (!state) {
        return false;
    }
    describe_machine(saved);
    memcpy(saved->level, shared()->level, sizeof(saved->level));
    memcpy(saved->raised, shared()->raised, sizeof(saved->raised));
    memset(saved->state, 0, sizeof(saved->state));
    memcpy(saved->state, state, len);
    saved->len = len;
    rs->tied = true;
    return look_at_files(saved, names, errp);
}

/* How long the monitor may take, in ms. It needs some tens on an idle host. */
#define LOOK_TIME 60000

/* On @cpu's thread, under the BQL. The first that is through ends it for all */
static void look_one(CPUState *cpu, run_on_cpu_data data)
{
    CPUState *other;

    start_vcpu(cpu->accel, cpu->cpu_index);
    while (!qatomic_read(&rs->looked)) {
        if (run_until(cpu, &rs->looked) < 0) {
            break;
        }
    }
    qatomic_store_release(&rs->looked, true);
    CPU_FOREACH(other) {
        qemu_cpu_kick(other);
    }
    rs->parking--;
    qemu_cond_broadcast(&rs->park_cond);
}

/*
 * What only the monitor can say of a saved machine: whether it knows the form,
 * and whether this machine is what the guest was told. Its vCPUs run for that
 * once, on nothing but their own memory. It has to be before the machine runs,
 * as then the disks have parted from what was saved. Behind it the monitor is
 * as after a reset.
 */
static bool monitor_looks(const SavedState *saved, Error **errp)
{
    const MonitorImageHeader *image = (MonitorImageHeader *)rs->image;
    MonitorBoot *boot = (MonitorBoot *)(rs->low + AT_BOOT);
    int64_t begin = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t end = begin + LOOK_TIME, left;
    bool in_time = true;
    CPUState *cpu;

    if (!(image->own_cpus & MONITOR_LOOKS)) {
        return true;            /* It can only say it when it is to run. */
    }
    go_on_from(saved->state, saved->len);
    boot->looks_only = true;
    boot->store_len = 0;
    boot->own_cpus = 0;
    rs->looks = true;
    rs->fits = false;
    qatomic_set(&rs->looked, false);
    CPU_FOREACH(cpu) {
        rs->parking++;
        async_run_on_cpu(cpu, look_one, RUN_ON_CPU_NULL);
    }
    while (rs->parking) {
        left = end - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        in_time = in_time && left > 0;
        if (in_time && !qatomic_read(&rs->looked)) {
            qemu_cond_timedwait_bql(&rs->park_cond, left);
            continue;
        }
        qatomic_store_release(&rs->looked, true);
        CPU_FOREACH(cpu) {
            qemu_cpu_kick(cpu);
        }
        qemu_cond_timedwait_bql(&rs->park_cond, 10);
    }
    rs->looks = false;
    if (rs->fits) {
        info_report("rootstock: the monitor can go on with the saved VM, and "
                    "took %" PRId64 " ms to say so",
                    qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - begin);
    } else {
        const char *why;

        finish_log();           /* its last line has the reason */
        why = rs->log_last->str;
        if (g_str_has_prefix(why, "monitor: ")) {
            why += strlen("monitor: ");
        }
        if (in_time && *why) {
            error_setg(errp, "%s", why);
        } else {
            error_setg(errp, "the monitor did not say whether it can go on "
                       "with the saved VM");
        }
    }
    CPU_FOREACH(cpu) {
        rootstock_synchronize_post_reset(cpu);
    }
    return rs->fits;
}

static bool take_state(void *opaque, int version, Error **errp)
{
    SavedState *saved = rs->saved;
    g_autofree SavedState *here = g_new0(SavedState, 1);
    const char *names[MAX_FILES];
    unsigned int i;

    if (!rs->loads) {
        error_setg(errp, "a saved VM is loaded with -incoming, not into one "
                   "that is there");
        return false;
    }
    describe_machine(here);
    if (saved->cpus != here->cpus || saved->spis != here->spis ||
        saved->pa_bits != here->pa_bits ||
        saved->counter_hz != here->counter_hz ||
        saved->gicd != here->gicd || saved->gicr != here->gicr) {
        error_setg(errp, "the VM was saved with %u vCPUs, %u interrupts, "
                   "addresses of %u bits and a counter of %" PRIu64 " Hz, and "
                   "this one has %u, %u, %u and %" PRIu64, saved->cpus,
                   saved->spis, saved->pa_bits, saved->counter_hz, here->cpus,
                   here->spis, here->pa_bits, here->counter_hz);
        return false;
    }
    if (!saved->len || saved->len > MONITOR_STATE_LEN) {
        error_setg(errp, "the saved VM has %u bytes of the monitor's",
                   saved->len);
        return false;
    }
    if (!look_at_files(here, names, errp)) {
        return false;
    }
    if (saved->n_files != here->n_files) {
        error_setg(errp, "the VM was saved with disks in %u files, and this "
                   "one has %u", saved->n_files, here->n_files);
        return false;
    }
    for (i = 0; i < here->n_files; i++) {
        if (saved->files[i].size != here->files[i].size ||
            saved->files[i].changed != here->files[i].changed) {
            error_setg(errp, "'%s' has changed since the VM was saved, or the "
                       "saved VM has gone on already: its memory would not "
                       "fit its disk", names[i]);
            return false;
        }
    }
    if (!monitor_looks(saved, errp)) {
        return false;
    }
    rs->resumes = true;
    rs->tied = true;
    return true;
}

static bool take_end(void *opaque, int version, Error **errp)
{
    rs->whole = rs->saved->end == SAVED_END;
    return true;
}

static const VMStateDescription vmstate_saved_file = {
    .name = "rootstock/file",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(size, SavedFile),
        VMSTATE_INT64(changed, SavedFile),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_rootstock = {
    .name = "rootstock",
    .version_id = 1,
    .minimum_version_id = 1,
    .priority = MIG_PRI_MAX,    /* what does not fit is told by this one */
    .pre_save_errp = put_state,
    .post_load_errp = take_state,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cpus, SavedState),
        VMSTATE_UINT32(spis, SavedState),
        VMSTATE_UINT32(pa_bits, SavedState),
        VMSTATE_UINT64(counter_hz, SavedState),
        VMSTATE_UINT64(gicd, SavedState),
        VMSTATE_UINT64(gicr, SavedState),
        VMSTATE_UINT64_ARRAY(level, SavedState, 16),
        VMSTATE_UINT64_ARRAY(raised, SavedState, 16),
        VMSTATE_UINT32(len, SavedState),
        VMSTATE_BUFFER(state, SavedState),
        VMSTATE_UINT32(n_files, SavedState),
        VMSTATE_STRUCT_ARRAY(files, SavedState, MAX_FILES, 1,
                             vmstate_saved_file, SavedFile),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * Behind all devices. QEMU takes a zero for the end of a saved machine, and
 * one that was cut off may well go on with zeros.
 */
static const VMStateDescription vmstate_whole = {
    .name = "rootstock/whole",
    .version_id = 1,
    .minimum_version_id = 1,
    .priority = MIG_PRI_LOW,
    .post_load_errp = take_end,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(end, SavedState),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * Only a machine that stands still is saved. That is said when it is to be
 * saved, and not by a blocker while it runs: a program that is about to stop
 * and save it asks for the reasons against that first.
 */
static int migration_changed(NotifierWithReturn *notify, MigrationEvent *e,
                             Error **errp)
{
    if (e->type == MIG_EVENT_SETUP) {
        if (runstate_is_running()) {
            error_setg(errp, "a VM that runs with the Rootstock accelerator is "
                       "saved only while it stands still: stop it first");
            return -EINVAL;
        }
        rs->saving = true;
        rs->ran = false;
    } else if (e->type == MIG_EVENT_DONE || e->type == MIG_EVENT_FAILED) {
        rs->saving = false;
    }
    return 0;
}

/*
 * The guest's registers, page tables and interrupts are in the monitor. It
 * tells them, in a form that another start of it goes on with.
 */
static void prepare_to_save(void)
{
    rs->saved = g_new0(SavedState, 1);
    rs->saved->end = SAVED_END;
    rs->loads = runstate_check(RUN_STATE_INMIGRATE);
    vmstate_register(NULL, 0, &vmstate_rootstock, rs->saved);
    vmstate_register(NULL, 0, &vmstate_whole, rs->saved);
    migration_add_notifier(&rs->migration, migration_changed);
}

/* What CPUID says there: the monitor's CPU, by get_cpuid() */
static Leaf leaf(uint32_t function)
{
    for (unsigned int i = 0; i < rs->cpuid->nent; i++) {
        const struct kvm_cpuid_entry2 *e = &rs->cpuid->entries[i];

        if (e->function == function && e->index == 0) {
            return (Leaf) { e->eax, e->ebx, e->ecx, e->edx };
        }
    }
    return (Leaf) { };
}

/*
 * For whole_check_once(): the file of this very CPU with the microcode that it
 * has now, but for the test's version.
 */
static char *cpu_place(void)
{
    g_autofree char *dir = cache_directory(), *microcode = NULL, *name = NULL;

    if (!g_file_get_contents("/sys/devices/system/cpu/cpu0/microcode/version",
                             &microcode, NULL, NULL)) {
        microcode = g_strdup("unknown");
    }
    name = g_strdup_printf("%08x-%08x-%s", leaf(0).ebx, leaf(1).eax,
                           g_strstrip(microcode));
    return g_build_filename(dir, "cpus", name, NULL);
}

static int rootstock_init_machine(AccelState *as, MachineState *ms)
{
    Error *err = NULL;
    static Notifier notifier = { .notify = log_exit };
    Slot low = { .at = 0, .size = LOW_SIZE };
    QemuThread thread;

    rs = ROOTSTOCK_ACCEL(as);
    object_property_add_child(OBJECT(ms), "rootstock", OBJECT(rs));
    accel_blocker_init();
    qemu_mutex_init(&rs->log_lock);
    qemu_cond_init(&rs->park_cond);
    rs->widen = qemu_bh_new(widen, NULL);
    qemu_add_vm_change_state_handler_prio(state_changed, NULL, INT_MAX);
    add_stats_callbacks(STATS_PROVIDER_KVM, query_stats, query_stats_schemas);
    /* The debugger may look, but not step: it is not let in without this. */
    as->gdbstub.sstep_flags = SSTEP_ENABLE;
    rs->own = g_new0(OwnCPU, 1);
    qemu_mutex_init(&rs->own->lock);
    qemu_cond_init(&rs->own->cond);
    rs->log_line = g_string_new(NULL);
    rs->log_last = g_string_new(NULL);
    qemu_mutex_init(&rs->slots_lock);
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
    if (!load_monitor(&err) || !check_clock(&err) || !open_kvm(&err) ||
        !get_cpuid(&err) || !check_cpu(leaf, &err)) {
        if (rs->check) {
            tell_check(rs->check, leaf, NULL, err);
        }
        error_reportf_err(err, "rootstock: ");
        return -EINVAL;
    }
    if (rs->check) {
        tell_check(rs->check, leaf, cpu_place(), NULL);
    }
    prepare_to_save();
    /* KVM maps it by large pages only where both addresses are multiples. */
    rs->low = mmap(NULL, LOW_SIZE + 2 * MiB, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (rs->low == MAP_FAILED) {
        error_report("rootstock: memory for the monitor: %s", strerror(errno));
        return -ENOMEM;
    }
    rs->low = QEMU_ALIGN_PTR_UP(rs->low, 2 * MiB);
    qemu_madvise(rs->low, LOW_SIZE, QEMU_MADV_DONTFORK);
    /*
     * Reckoned once: where the monitor's heap ends follows from it, and the
     * limit on our memory may be another by the time that the machine starts.
     */
    rs->low_used = monitor_memory(ms->ram_size);
    if (ms->ram_size) {         /* else there is no machine */
        int64_t begin = g_get_monotonic_time();

        take_kernels_code();
        take_heap();
        rs->took_first = g_get_monotonic_time() - begin;
        info_report("rootstock: the monitor may use %" PRIu64 " MiB: the host"
                    " has %" PRIu64 " MiB, the guest %" PRIu64 " MiB of them."
                    " It has %u MiB from the start, after %" PRId64 " ms",
                    rs->low_used / MiB, host_memory() / MiB,
                    ms->ram_size / MiB, (rs->taken + rs->kernels) * 2,
                    rs->took_first / 1000);
    }
    qemu_thread_create(&thread, "rootstock-pages", large_pages, NULL,
                       QEMU_THREAD_DETACHED);
    set_slot(0, 0, LOW_SIZE, rs->low, 0);
    g_array_append_val(rs->slots, low);
    qemu_thread_create(&thread, "rootstock-watch", watch_thread, NULL,
                       QEMU_THREAD_DETACHED);
    qemu_add_exit_notifier(&notifier);
    store_open(ms);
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

static void rootstock_x0(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    RootstockState *s = ROOTSTOCK_ACCEL(obj);

    s->x0_set = visit_type_uint64(v, name, &s->x0, errp);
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

static void rootstock_set_stands(Object *obj, bool value, Error **errp)
{
    qatomic_set(&ROOTSTOCK_ACCEL(obj)->stands_anyway, value);
    if (rs) {
        follow_guest();         /* no vCPU has come out for it */
    }
}

static void rootstock_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    /*
     * macOS works through each report of the pointer in several processes. Of
     * the 1000 a second of a fast mouse it draws no more than of 250.
     */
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
        "default one by the machine's uuid in $ROOTSTOCK_STORE or the user's "
        "cache; empty: none)");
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
    object_class_property_add(oc, "x-x0", "uint64", &uint64_type_info,
                              NULL, rootstock_x0, NULL, NULL);
    object_class_property_set_description(oc, "x-x0",
        "X0 at the first ARM instruction, for the monitor's tests");
    object_class_property_add_bool(oc, "x-counter-stands", NULL,
                                   rootstock_set_stands);
    object_class_property_set_description(oc, "x-counter-stands",
        "Whether the guest's counter stands still while the machine or its "
        "host does even for a guest that doesn't say that it sets its clock "
        "behind that, for the tests (by default no)");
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
