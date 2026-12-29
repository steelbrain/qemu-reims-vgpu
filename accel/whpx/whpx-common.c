/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * QEMU Windows Hypervisor Platform accelerator (WHPX)
 *
 * Copyright Microsoft Corp. 2017
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "system/address-spaces.h"
#include "system/ioport.h"
#include "gdbstub/helpers.h"
#include "qemu/accel.h"
#include "accel/accel-ops.h"
#include "system/memory.h"
#include "system/accel-blocker.h"
#include "system/whpx.h"
#include "system/cpus.h"
#include "system/runstate.h"
#include "qemu/main-loop.h"
#include "qemu/queue.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "hw/core/boards.h"
#include "hw/intc/ioapic.h"
#include "qemu/error-report.h"
#include "qemu/target-info.h"
#include "qapi/error.h"
#include "qapi/qapi-types-common.h"
#include "qapi/qapi-type-infos-common.h"
#include "qapi/qapi-visit-common.h"
#include "migration/blocker.h"
#include "accel/accel-cpu-target.h"
#include <winerror.h>

#include "system/whpx-internal.h"
#include "system/whpx-dirty.h"
#include "system/whpx-accel-ops.h"
#include "system/whpx-common.h"
#include "system/whpx-all.h"

#include <winhvplatform.h>
#include <winhvplatformdefs.h>

bool whpx_allowed;
bool whpx_irqchip_in_kernel;
static bool whp_dispatch_initialized;
static HMODULE hWinHvPlatform;

struct whpx_state whpx_global;
struct WHPDispatch whp_dispatch;

void whpx_flush_cpu_state(CPUState *cpu)
{
    if (cpu->vcpu_dirty) {
        WHPXStateLevel level = (cpu->accel && cpu->accel->loadvm_pending)
            ? WHPX_LEVEL_FULL_STATE
            : WHPX_LEVEL_RUNTIME_STATE;
        whpx_set_registers(cpu, level);
        cpu->vcpu_dirty = false;
        if (cpu->accel) {
            cpu->accel->loadvm_pending = false;
        }
    }
}

void whpx_get_reg(CPUState *cpu, WHV_REGISTER_NAME reg, WHV_REGISTER_VALUE* val)
{
    struct whpx_state *whpx = &whpx_global;
    HRESULT hr;

    whpx_flush_cpu_state(cpu);

    hr = whp_dispatch.WHvGetVirtualProcessorRegisters(whpx->partition, cpu->cpu_index,
         &reg, 1, val);

    if (FAILED(hr)) {
        error_report("WHPX: Failed to get register %08x, hr=%08lx", reg, hr);
    }
}

void whpx_set_reg(CPUState *cpu, WHV_REGISTER_NAME reg, WHV_REGISTER_VALUE val)
{
    struct whpx_state *whpx = &whpx_global;
    HRESULT hr;
    hr = whp_dispatch.WHvSetVirtualProcessorRegisters(whpx->partition, cpu->cpu_index,
         &reg, 1, &val);

    if (FAILED(hr)) {
        error_report("WHPX: Failed to set register %08x, hr=%08lx", reg, hr);
    }
}

/* Tries to find a breakpoint at the specified address. */
struct whpx_breakpoint *whpx_lookup_breakpoint_by_addr(uint64_t address)
{
    struct whpx_state *whpx = &whpx_global;
    int i;

    if (whpx->breakpoints.breakpoints) {
        for (i = 0; i < whpx->breakpoints.breakpoints->used; i++) {
            if (address == whpx->breakpoints.breakpoints->data[i].address) {
                return &whpx->breakpoints.breakpoints->data[i];
            }
        }
    }

    return NULL;
}

/*
 * This function is called when the a VCPU is about to start and no other
 * VCPUs have been started so far. Since the VCPU start order could be
 * arbitrary, it doesn't have to be VCPU#0.
 *
 * It is used to commit the breakpoints into memory, and configure WHPX
 * to intercept debug exceptions.
 *
 * Note that whpx_set_exception_exit_bitmap() cannot be called if one or
 * more VCPUs are already running, so this is the best place to do it.
 */
int whpx_first_vcpu_starting(CPUState *cpu)
{
    struct whpx_state *whpx = &whpx_global;

    g_assert(bql_locked());

    if (!QTAILQ_EMPTY(&cpu->breakpoints) ||
            (whpx->breakpoints.breakpoints &&
             whpx->breakpoints.breakpoints->used)) {
        CPUBreakpoint *bp;
        int i = 0;
        bool update_pending = false;

        QTAILQ_FOREACH(bp, &cpu->breakpoints, entry) {
            if (i >= whpx->breakpoints.original_address_count ||
                bp->pc != whpx->breakpoints.original_addresses[i]) {
                update_pending = true;
            }

            i++;
        }

        if (i != whpx->breakpoints.original_address_count) {
            update_pending = true;
        }

        if (update_pending) {
            /*
             * The CPU breakpoints have changed since the last call to
             * whpx_translate_cpu_breakpoints(). WHPX breakpoints must
             * now be recomputed.
             */
            whpx_translate_cpu_breakpoints(&whpx->breakpoints, cpu, i);
        }
        /* Actually insert the breakpoints into the memory. */
        whpx_apply_breakpoints(whpx->breakpoints.breakpoints, cpu, true);
    }
    HRESULT hr;
    uint64_t exception_mask;
    if (whpx->step_pending ||
        (whpx->breakpoints.breakpoints &&
         whpx->breakpoints.breakpoints->used)) {
        /*
         * We are either attempting to single-step one or more CPUs, or
         * have one or more breakpoints enabled. Both require intercepting
         * the WHvX64ExceptionTypeBreakpointTrap exception.
         */
        exception_mask = 1UL << WHPX_INTERCEPT_DEBUG_TRAPS;
    } else {
        /* Let the guest handle all exceptions. */
        exception_mask = 0;
    }
    hr = whpx_set_exception_exit_bitmap(exception_mask);
    if (!SUCCEEDED(hr)) {
        error_report("WHPX: Failed to update exception exit mask,"
                     "hr=%08lx.", hr);
        return 1;
    }
    return 0;
}

/*
 * This function is called when the last VCPU has finished running.
 * It is used to remove any previously set breakpoints from memory.
 */
int whpx_last_vcpu_stopping(CPUState *cpu)
{
    whpx_apply_breakpoints(whpx_global.breakpoints.breakpoints, cpu, false);
    return 0;
}

static void do_whpx_cpu_synchronize_state(CPUState *cpu, run_on_cpu_data arg)
{
    if (!cpu->vcpu_dirty) {
        whpx_get_registers(cpu, WHPX_LEVEL_FULL_STATE);
        cpu->vcpu_dirty = true;
    }
}

static void do_whpx_cpu_synchronize_post_reset(CPUState *cpu,
                                               run_on_cpu_data arg)
{
    whpx_set_registers(cpu, WHPX_LEVEL_RESET_STATE);
    cpu->vcpu_dirty = false;
}

static void do_whpx_cpu_synchronize_post_init(CPUState *cpu,
                                              run_on_cpu_data arg)
{
    whpx_set_registers(cpu, WHPX_LEVEL_FULL_STATE);
    cpu->vcpu_dirty = false;
}

static void do_whpx_cpu_synchronize_pre_loadvm(CPUState *cpu,
                                               run_on_cpu_data arg)
{
    cpu->vcpu_dirty = true;
    if (cpu->accel) {
        cpu->accel->loadvm_pending = true;
    }
}

static void do_whpx_cpu_synchronize_post_loadvm(CPUState *cpu,
                                                run_on_cpu_data arg)
{
    if (cpu->accel && cpu->accel->loadvm_pending) {
        whpx_set_registers(cpu, WHPX_LEVEL_FULL_STATE);
        cpu->vcpu_dirty = false;
        cpu->accel->loadvm_pending = false;
    }
}

/*
 * CPU support.
 */

void whpx_cpu_synchronize_state(CPUState *cpu)
{
    if (!cpu->vcpu_dirty) {
        run_on_cpu(cpu, do_whpx_cpu_synchronize_state, RUN_ON_CPU_NULL);
    }
}

void whpx_cpu_synchronize_post_reset(CPUState *cpu)
{
    run_on_cpu(cpu, do_whpx_cpu_synchronize_post_reset, RUN_ON_CPU_NULL);
}

void whpx_cpu_synchronize_post_init(CPUState *cpu)
{
    run_on_cpu(cpu, do_whpx_cpu_synchronize_post_init, RUN_ON_CPU_NULL);
}

void whpx_cpu_synchronize_pre_loadvm(CPUState *cpu)
{
    run_on_cpu(cpu, do_whpx_cpu_synchronize_pre_loadvm, RUN_ON_CPU_NULL);
}

static void whpx_pre_resume_vm(AccelState *as, bool step_pending)
{
    CPUState *cpu;
    bool any_loadvm = false;

    whpx_global.step_pending = step_pending;

    CPU_FOREACH(cpu) {
        if (cpu->accel && cpu->accel->loadvm_pending) {
            any_loadvm = true;
            break;
        }
    }
    if (any_loadvm) {
        uint64_t max_tsc = 0;
        CPU_FOREACH(cpu) {
            uint64_t t = cpu_env(cpu)->tsc;
            if (t > max_tsc) {
                max_tsc = t;
            }
        }
        if (whp_dispatch.WHvSuspendPartitionTime) {
            whp_dispatch.WHvSuspendPartitionTime(whpx_global.partition);
        }
        CPU_FOREACH(cpu) {
            if (cpu->accel && cpu->accel->loadvm_pending) {
                cpu_env(cpu)->tsc = max_tsc;
                run_on_cpu(cpu, do_whpx_cpu_synchronize_post_loadvm,
                           RUN_ON_CPU_NULL);
            }
        }
    }
}

/*
 * Vcpu support.
 */

int whpx_vcpu_exec(CPUState *cpu)
{
    int ret;
    int fatal;

    for (;;) {
        if (cpu->exception_index >= EXCP_INTERRUPT) {
            ret = cpu->exception_index;
            cpu->exception_index = -1;
            break;
        }

        fatal = whpx_vcpu_run(cpu);

        if (fatal) {
            error_report("WHPX: Failed to exec a virtual processor");
            abort();
        }
    }

    return ret;
}

void whpx_destroy_vcpu(CPUState *cpu)
{
    struct whpx_state *whpx = &whpx_global;

    vcpu_gate_remove(&cpu->accel->gate);
    whp_dispatch.WHvDeleteVirtualProcessor(whpx->partition, cpu->cpu_index);
    whpx_arch_destroy_vcpu(cpu);
    g_free(cpu->accel);
}


void whpx_vcpu_kick(CPUState *cpu)
{
    struct whpx_state *whpx = &whpx_global;
    whp_dispatch.WHvCancelRunVirtualProcessor(
        whpx->partition, cpu->cpu_index, 0);
}

/* The gate's kick (system/vcpu-gate.h): on any thread, with no lock. */
static void whpx_gate_kick(void *cpu)
{
    whpx_vcpu_kick(cpu);
}

/*
 * Memory support.
 */

/*
 * The ranges a device mapped ahead of their RAM region's add
 * (whpx_map_ahead), each until the listener meets its add; and those it
 * unmapped ahead of their RAM region's removal (whpx_unmap_before_del), each
 * until the listener meets the removal.
 */
typedef struct WhpxMappedAhead {
    uint64_t gpa;
    uint64_t size;
    void *host;
    QSLIST_ENTRY(WhpxMappedAhead) next;
} WhpxMappedAhead;

typedef QSLIST_HEAD(, WhpxMappedAhead) WhpxAheadList;
static WhpxAheadList whpx_mapped_ahead =
    QSLIST_HEAD_INITIALIZER(whpx_mapped_ahead);
static WhpxAheadList whpx_unmapped_ahead =
    QSLIST_HEAD_INITIALIZER(whpx_unmapped_ahead);
static QemuMutex whpx_mapped_ahead_lock;

static void __attribute__((__constructor__)) whpx_mapped_ahead_init(void)
{
    qemu_mutex_init(&whpx_mapped_ahead_lock);
}

/*
 * Takes the entry for exactly @gpa, @size and @host off @list, if any: true
 * where the listener's map or unmap of that section is already done. An unmap
 * ahead has no host address: NULL.
 */
static bool whpx_take_ahead(WhpxAheadList *list, uint64_t gpa, uint64_t size,
                            void *host)
{
    WhpxMappedAhead *m;
    bool found = false;

    qemu_mutex_lock(&whpx_mapped_ahead_lock);
    QSLIST_FOREACH(m, list, next) {
        if (m->gpa == gpa && m->size == size && m->host == host) {
            QSLIST_REMOVE(list, m, WhpxMappedAhead, next);
            g_free(m);
            found = true;
            break;
        }
    }
    qemu_mutex_unlock(&whpx_mapped_ahead_lock);
    return found;
}

bool whpx_map_ahead(void *host, uint64_t gpa, uint64_t size)
{
    struct whpx_state *whpx = &whpx_global;
    WhpxMappedAhead *m;
    HRESULT hr;

    hr = whp_dispatch.WHvMapGpaRange(whpx->partition, host, gpa, size,
                                     WHvMapGpaRangeFlagRead |
                                     WHvMapGpaRangeFlagWrite |
                                     WHvMapGpaRangeFlagExecute);
    if (FAILED(hr)) {
        return false;
    }
    m = g_new0(WhpxMappedAhead, 1);
    m->gpa = gpa;
    m->size = size;
    m->host = host;
    qemu_mutex_lock(&whpx_mapped_ahead_lock);
    QSLIST_INSERT_HEAD(&whpx_mapped_ahead, m, next);
    qemu_mutex_unlock(&whpx_mapped_ahead_lock);
    return true;
}

void whpx_unmap_ahead(uint64_t gpa, uint64_t size, void *host)
{
    struct whpx_state *whpx = &whpx_global;

    if (whpx_take_ahead(&whpx_mapped_ahead, gpa, size, host)) {
        whp_dispatch.WHvUnmapGpaRange(whpx->partition, gpa, size);
    }
}

bool whpx_unmap_before_del(uint64_t gpa, uint64_t size)
{
    struct whpx_state *whpx = &whpx_global;
    WhpxMappedAhead *m, *a;
    HRESULT hr;

    m = g_new0(WhpxMappedAhead, 1);
    m->gpa = gpa;
    m->size = size;
    qemu_mutex_lock(&whpx_mapped_ahead_lock);
    QSLIST_FOREACH(a, &whpx_mapped_ahead, next) {
        if (a->gpa == gpa) {
            /* Its add is still to come: the listener unmaps it as usual. */
            qemu_mutex_unlock(&whpx_mapped_ahead_lock);
            g_free(m);
            return false;
        }
    }
    /* Recorded first: a removal the listener meets meanwhile unmaps nothing. */
    QSLIST_INSERT_HEAD(&whpx_unmapped_ahead, m, next);
    qemu_mutex_unlock(&whpx_mapped_ahead_lock);
    hr = whp_dispatch.WHvUnmapGpaRange(whpx->partition, gpa, size);
    if (FAILED(hr)) {
        whpx_take_ahead(&whpx_unmapped_ahead, gpa, size, NULL);
        return false;
    }
    return true;
}

bool whpx_can_populate(void)
{
    return whp_dispatch.WHvAdviseGpaRange != NULL;
}

int whpx_populate(uint64_t gpa, uint64_t size)
{
    struct whpx_state *whpx = &whpx_global;
    WHV_MEMORY_RANGE_ENTRY range = {
        .GuestAddress = gpa,
        .SizeInBytes = size,
    };
    WHV_ADVISE_GPA_RANGE_POPULATE populate = {
        .AccessType = WHvMemoryAccessWrite,
    };
    HRESULT hr;

    if (!whp_dispatch.WHvAdviseGpaRange) {
        return -ENOTSUP;
    }
    hr = whp_dispatch.WHvAdviseGpaRange(whpx->partition, &range, 1,
                                        WHvAdviseGpaRangeCodePopulate,
                                        &populate, sizeof(populate));
    return FAILED(hr) ? -EIO : 0;
}

/*
 * Whether @section's pages are to be tracked: its region logs for a display
 * (DIRTY_MEMORY_VGA), it is RAM the guest writes, and the host can track and
 * says in time what it tracked.
 * Migration's log asks for no tracking: it covers all of the guest's RAM, and
 * a VM on WHPX migrates only while it is stopped.
 */
static bool whpx_tracks(MemoryRegionSection *section)
{
    MemoryRegion *mr = section->mr;

    return whpx_global.dirty_tracking && !whpx_global.dirty_queries_stopped &&
           memory_region_is_ram(mr) &&
           !mr->readonly && !mr->rom_device &&
           memory_region_is_logging(mr, DIRTY_MEMORY_VGA);
}

/* Marks all of @section written, for the clients its region logs for. */
static void whpx_set_section_dirty(MemoryRegionSection *section)
{
    memory_region_set_dirty(section->mr, section->offset_within_region,
                            int128_get64(section->size));
}

/*
 * Maps @size bytes at @gpa over @mem, in place of any mapping there, tracking
 * the pages the guest writes where @track. Where Hyper-V refuses to track
 * them it maps them without, and no range is tracked or asked about from then
 * on: whpx_log_sync counts every page as written, as on a host that can't
 * track.
 */
static void whpx_map_gpa_range(uint64_t gpa, uint64_t size, void *mem,
                               WHV_MAP_GPA_RANGE_FLAGS flags, bool track)
{
    struct whpx_state *whpx = &whpx_global;
    HRESULT hr;

    if (track) {
        hr = whp_dispatch.WHvMapGpaRange(
            whpx->partition, mem, gpa, size,
            flags | WHvMapGpaRangeFlagTrackDirtyPages);
        if (SUCCEEDED(hr)) {
            return;
        }
        whpx->dirty_tracking = false;
        warn_report("WHPX: Hyper-V refused to track the pages the guest "
                    "writes, hr=%08lx; every page counts as written", hr);
    }
    hr = whp_dispatch.WHvMapGpaRange(whpx->partition, mem, gpa, size, flags);
    if (FAILED(hr)) {
        error_report("WHPX: failed to map GPA range");
        abort();
    }
}

static void whpx_set_phys_mem(MemoryRegionSection *section, bool add)
{
    struct whpx_state *whpx = &whpx_global;
    MemoryRegion *area = section->mr;
    bool writable = !area->readonly && !area->rom_device;
    WHV_MAP_GPA_RANGE_FLAGS flags;
    uint64_t page_size = qemu_real_host_page_size();
    uint64_t gva = section->offset_within_address_space;
    uint64_t size = int128_get64(section->size);
    HRESULT hr;
    void *mem;

    if (!memory_region_is_ram(area)) {
        if (writable) {
            return;
        } else if (!memory_region_is_romd(area)) {
            add = false;
        }
    }

    if (!QEMU_IS_ALIGNED(size, page_size) ||
        !QEMU_IS_ALIGNED(gva, page_size)) {
        /* Not page aligned, so we can not map as RAM */
        add = false;
    }

    if (!add) {
        /* A device unmapped it ahead, outside the BQL: the unmap is done. */
        if (whpx_take_ahead(&whpx_unmapped_ahead, gva, size, NULL)) {
            return;
        }
        hr = whp_dispatch.WHvUnmapGpaRange(whpx->partition,
                gva, size);
        if (FAILED(hr)) {
            error_report("WHPX: failed to unmap GPA range");
            abort();
        }
        /* The unmap dropped what was tracked since the last query. */
        if (whpx_tracks(section)) {
            whpx_set_section_dirty(section);
        }
        return;
    }

    flags = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute
     | (writable ? WHvMapGpaRangeFlagWrite : 0);
    mem = memory_region_get_ram_ptr(area) + section->offset_within_region;

    /* A device mapped it ahead, outside the BQL: the map is done. */
    if (writable && whpx_take_ahead(&whpx_mapped_ahead, gva, size, mem) &&
        !whpx_tracks(section)) {
        return;
    }

    whpx_map_gpa_range(gva, size, mem, flags, whpx_tracks(section));
}

/*
 * Maps @section, which is mapped, again in place, to start or stop tracking
 * the pages the guest writes: only a mapping carries the tracking. Hyper-V
 * documents that the new mapping replaces the old, not that a VCPU can't
 * exit on the range meanwhile, and the emulator that exit would reach knows
 * few of the instructions that write a framebuffer. So no VCPU runs while
 * the range is mapped again: accel_ioctl_inhibit_begin waits until each has
 * left WHvRunVirtualProcessor. The memory behind the mapping stays the same,
 * so no write is lost.
 */
static void whpx_set_tracking(MemoryRegionSection *section, bool track)
{
    MemoryRegion *mr = section->mr;
    uint64_t page_size = qemu_real_host_page_size();
    uint64_t gpa = section->offset_within_address_space;
    uint64_t size = int128_get64(section->size);

    if (!whpx_global.dirty_tracking ||
        (track && whpx_global.dirty_queries_stopped) ||
        !memory_region_is_ram(mr) ||
        mr->readonly || mr->rom_device ||
        !QEMU_IS_ALIGNED(size, page_size) || !QEMU_IS_ALIGNED(gpa, page_size)) {
        return;
    }

    accel_ioctl_inhibit_begin();
    whpx_map_gpa_range(gpa, size,
                       memory_region_get_ram_ptr(mr) +
                       section->offset_within_region,
                       WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite |
                       WHvMapGpaRangeFlagExecute, track);
    accel_ioctl_inhibit_end();
}

static void whpx_region_add(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    whpx_set_phys_mem(section, true);
}

static void whpx_region_del(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    whpx_set_phys_mem(section, false);
}

static void whpx_transaction_begin(MemoryListener *listener)
{
}

static void whpx_transaction_commit(MemoryListener *listener)
{
}

static void whpx_log_start(MemoryListener *listener,
                           MemoryRegionSection *section, int old, int new)
{
    if ((new & ~old) & (1 << DIRTY_MEMORY_VGA)) {
        whpx_set_tracking(section, true);
    }
}

static void whpx_log_stop(MemoryListener *listener,
                          MemoryRegionSection *section, int old, int new)
{
    if ((old & ~new) & (1 << DIRTY_MEMORY_VGA)) {
        whpx_set_tracking(section, false);
        /* What was tracked since the last query, for a log that goes on. */
        whpx_set_section_dirty(section);
    }
}

/*
 * Marks the pages of @section the guest wrote since the last query, which the
 * query clears in Hyper-V. False where Hyper-V tracks none of them.
 *
 * Where queries cost the host too much, this one's answer still counts and no
 * other is asked for: from the next sync on every page counts as written, as
 * on a host that tracks none, so no write goes missing between the two. The
 * mapping keeps its flag until the log stops, as nothing reads it any more.
 */
static bool whpx_sync_tracked(MemoryRegionSection *section)
{
    uint64_t page_size = qemu_real_host_page_size();
    uint64_t size = int128_get64(section->size);
    uint64_t pages = size / page_size;
    uint64_t bytes = DIV_ROUND_UP(pages, 64) * sizeof(uint64_t);
    uint64_t first, end = 0;
    g_autofree uint64_t *bitmap = NULL;
    int64_t now, took;
    HRESULT hr;

    if (!whpx_tracks(section)) {
        return false;
    }

    bitmap = g_malloc0(bytes);
    took = get_clock();
    hr = whp_dispatch.WHvQueryGpaRangeDirtyBitmap(
        whpx_global.partition, section->offset_within_address_space, size,
        bitmap, bytes);
    now = get_clock();
    took = now - took;
    if (whpx_dirty_query_too_slow(&whpx_global.dirty_query_last_slow, now,
                                  took)) {
        whpx_global.dirty_queries_stopped = true;
        warn_report("WHPX: Hyper-V took %.1f ms to say which pages of the "
                    "screen the guest wrote, not for the first time: every "
                    "page counts as written from now on", took / 1e6);
    }
    if (FAILED(hr)) {
        warn_report_once("WHPX: failed to query the pages the guest wrote, "
                         "hr=%08lx; every page counts as written", hr);
        return false;
    }

    while (whpx_dirty_next_run(bitmap, pages, end, &first, &end)) {
        memory_region_set_dirty(section->mr,
                                section->offset_within_region +
                                first * page_size,
                                (end - first) * page_size);
    }
    return true;
}

static void whpx_log_sync(MemoryListener *listener,
                         MemoryRegionSection *section)
{
    if (!memory_region_is_ram(section->mr) || whpx_sync_tracked(section) ||
        !runstate_is_running()) {
        return;
    }

    whpx_set_section_dirty(section);
}

static MemoryListener whpx_memory_listener = {
    .name = "whpx",
    .begin = whpx_transaction_begin,
    .commit = whpx_transaction_commit,
    .region_add = whpx_region_add,
    .region_del = whpx_region_del,
    .log_start = whpx_log_start,
    .log_stop = whpx_log_stop,
    .log_sync = whpx_log_sync,
    /* Hyper-V walks the range a query names, and a display's region is large */
    .log_sync_part = true,
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
};

void whpx_memory_init(const WHV_CAPABILITY_FEATURES *features)
{
    whpx_global.dirty_tracking = features->DirtyPageTracking &&
                                 whp_dispatch.WHvQueryGpaRangeDirtyBitmap;
    accel_blocker_init();
    vcpu_gate_init(whpx_gate_kick);
    memory_listener_register(&whpx_memory_listener, &address_space_memory);
}

/*
 * Load the functions from the given library, using the given handle. If a
 * handle is provided, it is used, otherwise the library is opened. The
 * handle will be updated on return with the opened one.
 */
static bool load_whp_dispatch_fns(HMODULE *handle,
    WHPFunctionList function_list)
{
    HMODULE hLib = *handle;

    #define WINHV_PLATFORM_DLL "WinHvPlatform.dll"
    #define WHP_LOAD_FIELD_OPTIONAL(return_type, function_name, signature) \
        whp_dispatch.function_name = \
            (function_name ## _t)GetProcAddress(hLib, #function_name); \

    #define WHP_LOAD_FIELD(return_type, function_name, signature) \
        whp_dispatch.function_name = \
            (function_name ## _t)GetProcAddress(hLib, #function_name); \
        if (!whp_dispatch.function_name) { \
            error_report("Could not load function %s", #function_name); \
            goto error; \
        } \

    #define WHP_LOAD_LIB(lib_name, handle_lib) \
    if (!handle_lib) { \
        handle_lib = LoadLibrary(lib_name); \
        if (!handle_lib) { \
            error_report("Could not load library %s.", lib_name); \
            goto error; \
        } \
    } \

    switch (function_list) {
    case WINHV_PLATFORM_FNS_DEFAULT:
        WHP_LOAD_LIB(WINHV_PLATFORM_DLL, hLib)
        LIST_WINHVPLATFORM_FUNCTIONS(WHP_LOAD_FIELD)
        break;
    case WINHV_PLATFORM_FNS_SUPPLEMENTAL:
        WHP_LOAD_LIB(WINHV_PLATFORM_DLL, hLib)
        LIST_WINHVPLATFORM_FUNCTIONS_SUPPLEMENTAL(WHP_LOAD_FIELD_OPTIONAL)
        break;
    }

    *handle = hLib;
    return true;

error:
    if (hLib) {
        FreeLibrary(hLib);
    }

    return false;
}

static void whpx_set_kernel_irqchip(Object *obj, int value,
                                    Error **errp)
{
    struct whpx_state *whpx = &whpx_global;

    switch (value) {
    case ON_OFF_SPLIT_ON:
        whpx->kernel_irqchip_allowed = true;
        whpx->kernel_irqchip_required = true;
        break;

    case ON_OFF_SPLIT_OFF:
        whpx->kernel_irqchip_allowed = false;
        whpx->kernel_irqchip_required = false;
        break;

    case ON_OFF_SPLIT_SPLIT:
        error_setg(errp, "WHPX: split irqchip currently not supported");
        error_append_hint(errp,
            "Try without kernel-irqchip or with kernel-irqchip=on|off");
        break;

    default:
        g_assert_not_reached();
    }
}

static void whpx_set_hyperv(Object *obj, int value, Error **errp)
{
    struct whpx_state *whpx = &whpx_global;

    switch (value) {
    case ON_OFF_AUTO_ON:
        whpx->hyperv_enlightenments_allowed = true;
        whpx->hyperv_enlightenments_required = true;
        break;

    case ON_OFF_AUTO_OFF:
        whpx->hyperv_enlightenments_allowed = false;
        whpx->hyperv_enlightenments_required = false;
        break;

    case ON_OFF_AUTO_AUTO:
        whpx->hyperv_enlightenments_allowed = true;
        whpx->hyperv_enlightenments_required = false;
        break;
    default:
        g_assert_not_reached();
    }
}

static void whpx_cpu_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelCPUClass *acc = ACCEL_CPU_CLASS(oc);

    acc->cpu_instance_init = whpx_cpu_instance_init;
}

/* TYPE_ACCEL_CPU is only registered for current target cpu type */
static bool whpx_cpu_accel_is_available(void)
{
    return !strcmp(target_cpu_type(), CPU_RESOLVING_TYPE);
}

static const TypeInfo whpx_cpu_accel_type = {
    .name = ACCEL_CPU_NAME("whpx"),

    .parent = TYPE_ACCEL_CPU,
    .class_init = whpx_cpu_accel_class_init,
    .is_available = whpx_cpu_accel_is_available,
    .abstract = true,
};

static void whpx_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    ac->name = "WHPX";
    ac->init_machine = whpx_accel_init;
    ac->pre_resume_vm = whpx_pre_resume_vm;
    ac->allowed = &whpx_allowed;

    object_class_property_add_enum(oc, "kernel-irqchip", "on|off|split",
                                   &OnOffSplit_type_info, NULL,
                                   whpx_set_kernel_irqchip);
    object_class_property_set_description(oc, "kernel-irqchip",
        "Configure WHPX in-kernel irqchip");
    object_class_property_add_enum(oc, "hyperv", "OnOffAuto",
                                   &OnOffAuto_type_info, NULL,
                                   whpx_set_hyperv);
    object_class_property_set_description(oc, "hyperv",
        "Configure Hyper-V enlightenments");

    whpx_arch_accel_class_init(oc);
}

static void whpx_accel_instance_init(Object *obj)
{
    struct whpx_state *whpx = &whpx_global;

    memset(whpx, 0, sizeof(struct whpx_state));
    /* Turn on kernel-irqchip, by default */
    whpx->kernel_irqchip_allowed = true;

    whpx->hyperv_enlightenments_allowed = true;
    whpx->hyperv_enlightenments_required = false;
    /* Value determined at whpx_accel_init */
    whpx->hyperv_enlightenments_enabled = false;
    whpx->ignore_unknown_msr = true;
    whpx->intercept_msr_gp = false;
    whpx->separate_security_domain = true;
    whpx->nested_virt_allowed = true;
}

static const TypeInfo whpx_accel_type = {
    .name = ACCEL_CLASS_NAME("whpx"),
    .parent = TYPE_ACCEL,
    .instance_init = whpx_accel_instance_init,
    .class_init = whpx_accel_class_init,
};

static void whpx_type_init(void)
{
    type_register_static(&whpx_accel_type);
    type_register_static(&whpx_cpu_accel_type);
}

bool init_whp_dispatch(void)
{
    if (whp_dispatch_initialized) {
        return true;
    }

    if (!load_whp_dispatch_fns(&hWinHvPlatform, WINHV_PLATFORM_FNS_DEFAULT)) {
        goto error;
    }
    assert(load_whp_dispatch_fns(&hWinHvPlatform,
        WINHV_PLATFORM_FNS_SUPPLEMENTAL));
    whp_dispatch_initialized = true;

    return true;
error:
    if (hWinHvPlatform) {
        FreeLibrary(hWinHvPlatform);
    }
    return false;
}

type_init(whpx_type_init);
