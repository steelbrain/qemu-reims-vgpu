/*
 * QEMU reims-graphics device, PCI 1234:5247
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The GPU device of reims-vgpu's own guest driver, for x86-64 macOS guests:
 * a device of its own ID, which Apple's paravirtualized graphics kext never
 * matches. Its host side is reims-vgpu's graphics device
 * (rvg_graphics_device_*, reims_vgpu.h); this file is its transport:
 *
 *  - BAR 0: the library's 4 KiB of 32-bit registers, with the MSI-X table
 *    and PBA from RVG_GRAPHICS_MSIX_OFFSET, and one vector. A guest write of
 *    RVG_GRAPHICS_DOORBELL_CONTROL to the DOORBELL register is taken by an
 *    ioeventfd, which the library's control thread polls (on Windows QEMU's
 *    event, which it waits on), so ringing the control ring never runs the
 *    library on the vCPU. So is a write of a
 *    command queue's ring the library routes (route_doorbell): an ioeventfd
 *    matching the ring's id signals the queue's own eventfd, which its thread
 *    polls. Any other write of a queue's ring goes to the library on the vCPU,
 *    which may answer the queue's next command buffer there, posting the
 *    event that says it is submitted, and leave the buffer to the queue's
 *    thread (rvg_graphics_device_mmio_write_taking).
 *  - BAR 4: the library's doorbell pages, 32-bit and not prefetchable,
 *    RVG_GRAPHICS_DOORBELLS_SIZE bytes of RVG_GRAPHICS_DOORBELL_PAGES pages.
 *    The guest's kext binds a page to each process it opens and maps the
 *    page into it, so the process rings its queues there with no call into
 *    the kext. A write goes to the library on the vCPU
 *    (rvg_graphics_device_doorbell_write), which wakes only a ring of the
 *    page's process and drops the rest; a read answers 0. A plain write of a
 *    queue's ring the library routes on a page (route_doorbell) is taken
 *    by an ioeventfd at the page's doorbell, as on DOORBELL.
 *  - BAR 2: the library's region, 64-bit and prefetchable, memory of QEMU's
 *    process (on Linux a shared mapping of a memfd of the library's, on macOS
 *    private anonymous memory, on Windows a view of a section of the
 *    library's) that the guest maps write-back: the control
 *    rings below RVG_GRAPHICS_ALLOCATIONS_OFFSET, the guest's allocations
 *    from there. It is one RAM region over the mapping. While a display's
 *    window shows the guest's scanout, the library asks at each of the
 *    display's refreshes whether the guest wrote it (scanout_written), and
 *    the device keeps DIRTY_MEMORY_VGA logging on the scanout's BAR for that
 *    watch alone, so an accelerated desktop, which shows presented surfaces,
 *    logs nothing ("The scanouts' watch", below).
 *  - The guest's Shared pool: guest physical addresses with no RAM under
 *    them, as many as the library takes for the host GPU's memory heaps,
 *    every heap summed (rvg_graphics_device_pool_range), which the device
 *    reserves at realize. On a PC machine they start at the host bridge's
 *    pci-hole64-end, and the firmware places its 64-bit PCI window past them
 *    (etc/reserved-memory-end); on vmapple they start at the room past RAM
 *    the machine answers (x-pool-room-base and x-pool-room-size), where
 *    nothing else is placed. The library maps its blocks of host memory
 *    into the range as the guest's pool grows and takes them out as it
 *    shrinks, each its own RAM region, added and removed on the main loop
 *    ("The guest's Shared pool", below).
 *  - The library's callbacks run on its own threads, and raise_interrupt
 *    also on the vCPU inside that write, with no lock held that a call of
 *    ours into the library waits for. An interrupt is raised by a write of
 *    the vector's irqfd, where the accelerator injects MSI-X through one
 *    (KVM's in-kernel irqchip) and MSI-X is enabled; by a request to the
 *    hypervisor's APIC or GIC on the raising thread, where the accelerator
 *    has no irqfds but its interrupt controller is the hypervisor's (WHPX's
 *    and HVF's kernel-irqchip) or Rootstock's, and the enabled vector is
 *    unmasked; and by a
 *    BH otherwise. Neither the irqfd's write nor the request waits for the
 *    BQL or the main loop, and the lock the request takes is held for nothing
 *    that waits. The BH runs in the main loop, so a long turn of the main
 *    loop holds the interrupt back, and the guest takes no completion
 *    meanwhile. route_doorbell applies its change under the BQL before it
 *    returns. The BQL's holders wait for a library thread inside it in the
 *    device's quiesce and its save alone, for 5 s at most, which are then
 *    refused (docs/api.md section 5); the release at QEMU's quit runs with
 *    the BQL let go.
 *
 * The device has the displays property's count of displays, 1 to
 * RVG_GRAPHICS_DISPLAYS_MAX (1 by default), display i head i of QEMU's UI,
 * with a console of its own. Under -display none the library opens a window
 * for each display, unless REIMS_VGPU_WINDOW is "0": each opens at its size
 * of the resolution property, "<width>x<height>", or keeps its shape of it,
 * "<width>:<height>", for every display or a comma-separated list of one per
 * display, in the displays' order (1920x1080 without it; QEMU's command line
 * writes each comma ",,"), then keeps the size the person gives it, and the
 * guest follows it. A window that keeps a shape takes sizes in whole steps of
 * it alone, the least size of its ratio a multiple of 16 pixels wide and an
 * even number high (16:9's 32x18), opening at the largest size of whole steps
 * at most 1080 pixels high (16:9 at 1920x1080); a shape whose step is more
 * than RVG_WINDOW_RATIO_STEP_MAX pixels either way is refused (43:18 steps by
 * 688x288). With no window (REIMS_VGPU_WINDOW "0", or another display of
 * QEMU's), each display offers the guest its size of the resolution property
 * as its mode, or its shape's opening size, at 60 Hz (the config's headless
 * mode, or with several sizes each display's own).
 * A window's input reaches the guest through its display's console. A
 * console shows what its display shows: at each of its updates a thread of
 * the device's pool asks the library for the display's frame
 * (rvg_graphics_device_display_frame_at), memory of the library's the GPU
 * copied it into, and the console's surface is that memory ("The consoles",
 * below). QEMU's own displays and its screendump of the console's head read
 * it there. A
 * read waits for its draw on the GPU; one still waiting 3 s after it started
 * is late, and a screendump is answered then with what the console shows, so
 * that the QMP monitors, which wait for the screendump's command, go on. Each
 * console also has its display's guest cursor, which the library tells the
 * device on its display thread and a BH gives the console, so QEMU's own
 * displays (SPICE, VNC, GTK, D-Bus) draw it; the image read back has none,
 * and under -display none the console has no display, where the window shows
 * the cursor as the host's pointer.
 *
 * At QEMU's quit, once the VM stopped for good, the device is torn down
 * (reims_graphics_pci_vm_state_change): every pool piece leaves the guest's
 * address space, and the library's release of its last device lets go of
 * the GPU device before the process exits. A quit of a VM that was not
 * running (paused, stopped, or paused by a shutdown whose action pauses)
 * tears it down at the end of QEMU's cleanup instead
 * (reims_graphics_pci_cleanup). A read of a
 * display still waiting for the GPU 5 s into the teardown keeps the device to
 * the exit instead, so a GPU that stopped answering does not hold the quit.
 * Whether released or kept, the library is quiesced at the end of QEMU's
 * cleanup, before any exit handler runs (reims_graphics_pci_cleanup), and
 * where it still holds a GPU device QEMU runs its own exit work and ends with
 * _exit (reims_graphics_pci_end).
 *
 * The device has no default option ROM: romfile names one.
 */

#include "qemu/osdep.h"
#include "chardev/char.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/event_notifier.h"
#include "qemu/lockable.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/queue.h"
#include "qemu/target-info.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#ifdef CONFIG_CPUID_H
#include "qemu/cpuid.h"
#endif
#include "qapi/error.h"
#include "qapi/qapi-commands-misc.h"
#include "qapi/qapi-commands-ui.h"
#include "migration/misc.h"
#include "migration/vmstate.h"
#include "migration/qemu-file.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msix.h"
#include "system/accel-irq.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/guest-clock.h"
#include "system/host-wake.h"
#include "system/hvf.h"
#include "system/kvm.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/rootstock.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "system/tcg.h"
#include "system/vcpu-gate.h"
#include "system/whpx.h"
#include "block/thread-pool.h"
#include "hw/nvram/fw_cfg.h"
#include "hw/core/cpu.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "qemu/rcu.h"
#include "trace.h"
#ifdef CONFIG_LINUX
#include <sys/utsname.h>
#include "reims-graphics-pci-kvm.h"
#endif
#include "reims-graphics-pci-prefault.h"
#include "reims-keys.h"
#include "reims-pointer.h"
#include "reims-pool-asks.h"
#include "ui/console.h"
#include "ui/input.h"
#include <reims_vgpu.h>

#define TYPE_REIMS_GRAPHICS_PCI "reims-graphics-pci"
OBJECT_DECLARE_SIMPLE_TYPE(ReimsGraphicsPCIState, REIMS_GRAPHICS_PCI)

/* The PBA, after the table's one 16-byte entry, aligned as MSI-X needs. */
#define REIMS_GRAPHICS_PCI_PBA_OFFSET (RVG_GRAPHICS_MSIX_OFFSET + 0x400)

/* The most wheel notches one scroll event sends the guest, on each axis. */
#define REIMS_GRAPHICS_PCI_WHEEL_MAX_NOTCHES 256

/*
 * How long the teardown at QEMU's quit waits for the reads of the displays
 * under way, the bound the library's release of its last device waits for its
 * own threads.
 */
#define REIMS_GRAPHICS_PCI_READ_END_MS 5000

/*
 * How long the library's quiesce ahead of the exit may take
 * (rvg_quiesce_for_exit): the bound of the release of its last device, which
 * waits for the same threads and the same GPU work. At a quit the vCPUs are
 * paused, so the GPU holds only the guest's last work, done in milliseconds;
 * the bound is reached only by a GPU that stopped answering or a compile that
 * outlasts it, and QEMU then ends with _exit (reims_graphics_pci_end).
 */
#define REIMS_GRAPHICS_PCI_QUIESCE_MS 5000

/*
 * How long after its start a read of a display under way is late: an update
 * (a screendump) that waits for it is answered then with what the display's
 * console shows. A read on a GPU that answers takes milliseconds; the bound
 * leaves a QMP client that waits 5 s for an answer (reims-ctl's viewer) 2 s of
 * margin.
 */
#define REIMS_GRAPHICS_PCI_READ_LATE_MS 3000

typedef struct ReimsGraphicsEvent ReimsGraphicsEvent;

/*
 * A route applied: the ioeventfd matching `ring_id` at `addr` in `mr`, the
 * DOORBELL register or a doorbell page's doorbell.
 */
typedef struct ReimsGraphicsRoute {
    uint64_t route;
    uint32_t ring_id;
    MemoryRegion *mr;
    hwaddr addr;
    EventNotifier bell; /* over our copy of the queue's eventfd */
} ReimsGraphicsRoute;

/*
 * A display's watch of its scanout's pages (scanout_written): the span the
 * library last asked of, set on the display's refresh thread, and what the
 * watches' BH found in the log since the display's last ask. All
 * s->watch_lock protected.
 */
typedef struct ReimsGraphicsWatch {
    bool on;         /* a watch runs: a span was asked since its last end */
    uint32_t bar;    /* RVG_GRAPHICS_PCI_BAR_REGION or _SCANOUTS */
    uint64_t offset; /* the span, in the BAR */
    uint64_t length;
    bool fresh;      /* the span is new since the BH's last look */
    bool written;    /* the BH found it written, or could not tell */
} ReimsGraphicsWatch;

/* A BAR's memory under the scanouts' watch, BQL protected. */
typedef struct ReimsGraphicsWatchLog {
    bool on;       /* the memory logs DIRTY_MEMORY_VGA */
    pcibus_t addr; /* where the guest had it mapped at the BH's last look */
} ReimsGraphicsWatchLog;

/*
 * One of the device's displays, head `index` of QEMU's UI: its console, which
 * shows what the display shows, read back from the library, and its cursor.
 */
typedef struct ReimsGraphicsHead {
    ReimsGraphicsPCIState *s;
    uint32_t index;
    QemuConsole *con;
    bool read_running; /* s->read_lock protected: a read is in the library */
    ReimsGraphicsWatch watch; /* s->watch_lock protected */

    /* Mutable state (BQL protected) */
    QEMUCursor *cursor;     /* the guest's cursor image, or NULL */
    bool cursor_show;       /* the library says the cursor shows */
    bool reading;           /* a read of the display is under way */
    bool read_late;         /* it ran past REIMS_GRAPHICS_PCI_READ_LATE_MS */
    QEMUTimer *read_bound;  /* fires that long after a read starts */
    uint64_t frame;         /* the count of the frame the console shows */
    struct ReimsGraphicsReadJob *job; /* the read under way, to its BH */
} ReimsGraphicsHead;

struct ReimsGraphicsPCIState {
    PCIDevice parent_obj;

    /* Initialised on init/realize() */
    MemoryRegion bar0;      /* BAR 0: the registers, the MSI-X table, PBA */
    MemoryRegion registers; /* in BAR 0, below the MSI-X table */
    MemoryRegion region;    /* BAR 2 */
    MemoryRegion doorbells; /* BAR 4: the doorbell pages */
    /*
     * BAR 5, where the displays have a connected state: a container of the
     * scanouts' size, and the scanouts' memory in it, mapped only while the
     * library has them open (reims_graphics_scanouts_follow).
     */
    MemoryRegion scanouts_bar;
    MemoryRegion scanouts;
    bool scanouts_made;  /* set at realize: BAR 5 is registered */
    bool scanouts_on;    /* atomic, set under the BQL: the memory is mapped */
    EventNotifier doorbell;
    bool doorbell_made;  /* the notifier is initialised */
    bool doorbell_added; /* the notifier is BAR 0's ioeventfd */
    /* The queues' doorbells the library routes (route_doorbell). */
    GHashTable *routes; /* BQL protected: route number -> ReimsGraphicsRoute */
    bool routes_closed; /* BQL protected: the teardown dropped them */
    EventNotifier irqfd; /* the vector's, where the accelerator has irqfds */
    bool irqfd_made;     /* the notifier is initialised */
    RvgGraphicsDevice *device;
    VMChangeStateEntry *vm_state; /* the teardown at QEMU's quit */
    Notifier host_wake; /* the guest's clock at the host's wake */
    QEMUTimer *whole_second; /* and at the host's next whole second */
    /* And where holds have made it late: what it was told of, in ns, atomic */
    QEMUBH *clock_late_bh;
    int64_t left_out_told;
    NotifierWithReturn mig_notifier;
    NotifierWithReturn precopy_notifier;
    bool mig_notifier_added;
    bool mig_quiesced;
    bool savevm_quiesced;
    bool region_registered;
    /* The displays, display i head i: the first `displays` of them. */
    ReimsGraphicsHead heads[RVG_GRAPHICS_DISPLAYS_MAX];
    ThreadPool *pool; /* where the consoles' reads of the displays run */
    QemuMutex read_lock;
    QemuCond read_ended;

    /*
     * The displays' watches of their scanouts, asked on their refresh threads
     * and carried out on the main loop under the BQL (reims_graphics_watch_bh),
     * which logs a scanout's BAR only while a watch over it runs.
     */
    QemuMutex watch_lock;
    QEMUBH *watch_bh;
    bool watch_closed; /* watch_lock protected: the teardown ended them */
    /* BAR 2's memory, then BAR 5's. */
    ReimsGraphicsWatchLog watch_logs[2];

    /* The window's input, queued on its thread and run under the BQL. */
    QemuMutex event_lock;
    QSIMPLEQ_HEAD(, ReimsGraphicsEvent) events; /* event_lock protected */
    QEMUBH *event_bh;

    /*
     * The property: each window's first size, or each display's mode with
     * no window, one size for every display or one for each; or NULL.
     */
    char *resolution;
    uint32_t displays; /* the property: 1 to RVG_GRAPHICS_DISPLAYS_MAX */
    /*
     * The `connected` property: display i is plugged in where bit i is set;
     * 0 for no connected state. BQL protected; after realize it changes only
     * on a device made with one (reims_graphics_connected_set).
     */
    uint32_t connected;
    /* Host policy, deliberately outside VMState. */
    bool clipboard;

    /* Mutable state (BQL protected) */
    uint32_t input_buttons; /* RVG_WINDOW_BUTTON_* bits the guest was sent */
    ReimsKeys input_keys;   /* the windows' keys, and those it was sent */
    /*
     * The pointer event last dropped as the VM did not run, NULL where none
     * was since it last ran: its first run sends it.
     */
    ReimsGraphicsEvent *input_owed;
    int irqfd_virq;         /* the vector's MSI route while MSI-X is enabled */
    bool irqfd_unmasked;    /* the irqfd is the route's */
    /* Atomic, set under the BQL: whether a raise writes the irqfd. */
    bool irqfd_on;
    /*
     * A load ended and the VM has not run since: its first run raises the
     * interrupt once (reims_graphics_pci_vm_state_change).
     */
    bool loaded;
    /* The library was told that the VM waits for room on the host's disk. */
    bool disk_full;
    /* The VM stands still until the host's disk answers, and the library said so. */
    bool disk_waits;
    /* The windows were told that the hypervisor gave up on the VM. */
    bool vm_failed;
    /*
     * Where the accelerator has no irqfds and its APIC or GIC is the
     * hypervisor's (WHPX, HVF) or the monitor's (Rootstock), the vector's
     * message while MSI-X is enabled, which a raise delivers on its own
     * thread (whpx_send_msi_direct, hvf_pulse_spi, rootstock_pulse_spi).
     */
    bool msi_direct_made;   /* set at realize, msi_lock initialised */
    QemuMutex msi_lock;     /* held for no call of the library's */
    bool msi_direct_on;     /* BQL protected: the vector notifiers are ours */
    bool msi_unmasked;      /* msi_lock protected: the message is current */
    MSIMessage msi_message; /* msi_lock protected */
    /* msi_lock protected: the message's SPI on HVF and Rootstock */
    uint32_t msi_spi;

    /*
     * The guest's Shared pool: the range reserved for it at realize, and the
     * library's asks to map and unmap its pieces, queued on its threads and
     * carried out on the main loop (reims-pool-asks.h).
     */
    hwaddr pool_base;    /* where the range starts, once reserved */
    uint64_t pool_length; /* its length: 0 where the device has no pool */
    ReimsPoolAsks pool_asks;
    QEMUBH *pool_bh;
    GPtrArray *pool_pieces; /* BQL protected: the pieces in the guest, */
                            /* sorted by address */
    int pool_alive;         /* BQL protected: pieces not yet finalized */
    /* The populate of the pieces, set at realize: NULL where there is none. */
    ReimsGraphicsPrefault *prefault;
};

QEMU_BUILD_BUG_ON(RVG_GRAPHICS_MSIX_VECTORS != 1);

/* ------ Interrupts ------ */

typedef struct ReimsGraphicsInterruptJob {
    PCIDevice *device;
    uint32_t vector;
} ReimsGraphicsInterruptJob;

static void reims_graphics_pci_raise_interrupt(void *opaque)
{
    ReimsGraphicsInterruptJob *job = opaque;

    if (msix_enabled(job->device)) {
        msix_notify(job->device, job->vector);
    }
    g_free(job);
}

/*
 * On the library's threads, or on the vCPU inside a register write
 * (rvg_graphics_device_mmio_write_taking, which holds no lock of ours), after
 * the library's write of what the interrupt reports: the irqfd's write, or
 * the hypervisor's request, follows it on the same thread after a full
 * barrier, so the guest takes the interrupt after it sees the write, as it
 * does through the BH. The request is made under msi_lock, which the vector's
 * mask and unmask take under the BQL and which waits for nothing else, so no
 * interrupt is requested once the guest's mask of the vector has returned. A
 * vector masked, MSI-X disabled, or a request the hypervisor refuses goes
 * through the BH, where msix_notify sets the pending bit, drops it or says
 * why it is lost, as before.
 */
static void reims_graphics_pci_raise_interrupt_cb(void *ctx, uint32_t vector)
{
    ReimsGraphicsPCIState *s = ctx;
    ReimsGraphicsInterruptJob *job;
    bool sent = false;

    if (qatomic_load_acquire(&s->irqfd_on)) {
        event_notifier_set(&s->irqfd);
        return;
    }
    if (s->msi_direct_made) {
        smp_mb();
        qemu_mutex_lock(&s->msi_lock);
        if (s->msi_unmasked) {
            if (rootstock_enabled()) {
                rootstock_pulse_spi(s->msi_spi);
                sent = true;
            } else {
                sent = s->msi_spi ? hvf_pulse_spi(s->msi_spi) :
                       whpx_send_msi_direct(s->msi_message.address,
                                            s->msi_message.data);
            }
        }
        qemu_mutex_unlock(&s->msi_lock);
        if (sent) {
            return;
        }
    }
    job = g_new0(ReimsGraphicsInterruptJob, 1);
    job->device = ctx;
    job->vector = vector;
    aio_bh_schedule_oneshot(qemu_get_aio_context(),
                            reims_graphics_pci_raise_interrupt, job);
}

/*
 * The vector through its irqfd, set up while MSI-X is enabled, as ivshmem
 * does. What the guest sees is what msix_notify gives it: an interrupt the
 * vector takes while it is masked is its pending bit, and one raised while
 * MSI-X is disabled is dropped.
 */

static int reims_graphics_pci_vector_unmask(PCIDevice *dev, unsigned vector,
                                            MSIMessage msg)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(dev);
    int ret;

    ret = accel_irqchip_update_msi_route(s->irqfd_virq, msg, dev);
    if (ret < 0) {
        return ret;
    }
    accel_irqchip_commit_routes();
    /*
     * Raised while the vector was masked: its pending bit, as msix_notify sets
     * it, which msix_handle_mask_update delivers once this returns.
     */
    if (event_notifier_test_and_clear(&s->irqfd)) {
        msix_set_pending(dev, vector);
    }
    ret = accel_irqchip_add_irqfd_notifier_gsi(&s->irqfd, NULL, s->irqfd_virq);
    if (ret < 0) {
        return ret;
    }
    s->irqfd_unmasked = true;
    return 0;
}

static void reims_graphics_pci_vector_mask(PCIDevice *dev, unsigned vector)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(dev);

    if (accel_irqchip_remove_irqfd_notifier_gsi(&s->irqfd,
                                                s->irqfd_virq) < 0) {
        /* The guest masks the vector at will: said once a process. */
        error_report_once("%s: remove_irqfd_notifier_gsi failed",
                          TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    s->irqfd_unmasked = false;
}

static void reims_graphics_pci_vector_poll(PCIDevice *dev,
                                           unsigned int vector_start,
                                           unsigned int vector_end)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(dev);

    if (vector_start == 0 && vector_end > 0 && msix_is_masked(dev, 0) &&
        event_notifier_test_and_clear(&s->irqfd)) {
        msix_set_pending(dev, 0);
    }
}

static void reims_graphics_pci_irqfd_enable(ReimsGraphicsPCIState *s)
{
    PCIDevice *dev = PCI_DEVICE(s);
    AccelRouteChange c;
    int virq;

    /* Raised while MSI-X was disabled: dropped, as the BH drops it. */
    event_notifier_test_and_clear(&s->irqfd);
    c = accel_irqchip_begin_route_changes();
    virq = accel_irqchip_add_msi_route(&c, 0, dev);
    if (virq < 0) {
        error_report("%s: add_msi_route failed: interrupts go through a BH",
                     TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    accel_irqchip_commit_route_changes(&c);
    s->irqfd_virq = virq;
    if (msix_set_vector_notifiers(dev, reims_graphics_pci_vector_unmask,
                                  reims_graphics_pci_vector_mask,
                                  reims_graphics_pci_vector_poll) < 0) {
        error_report("%s: set_vector_notifiers failed: interrupts go "
                     "through a BH", TYPE_REIMS_GRAPHICS_PCI);
        accel_irqchip_release_virq(virq);
        s->irqfd_virq = -1;
        return;
    }
    qatomic_store_release(&s->irqfd_on, true);
}

/*
 * A raise that still writes the irqfd after this leaves a count there, which
 * the next enable drops.
 */
static void reims_graphics_pci_irqfd_disable(ReimsGraphicsPCIState *s)
{
    PCIDevice *dev = PCI_DEVICE(s);

    if (!dev->msix_vector_use_notifier) {
        return;
    }
    qatomic_store_release(&s->irqfd_on, false);
    msix_unset_vector_notifiers(dev);
    /* Where MSI-X was already disabled, unset called no mask notifier. */
    if (s->irqfd_unmasked) {
        reims_graphics_pci_vector_mask(dev, 0);
    }
    accel_irqchip_release_virq(s->irqfd_virq);
    s->irqfd_virq = -1;
}

/*
 * The vector's message for the hypervisor's direct delivery, while MSI-X is
 * enabled: each unmask gives the message the table holds then, as the irqfd's
 * route takes it. A raise while the vector is masked goes through the BH,
 * whose msix_notify sets the pending bit that the unmask then delivers.
 */
static int reims_graphics_pci_direct_unmask(PCIDevice *dev, unsigned vector,
                                            MSIMessage msg)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(dev);
    uint32_t spi = hvf_msi_spi(msg.address, msg.data);
    bool direct = true;

    if (rootstock_enabled()) {
        /* Behind an IOMMU the message's address is not the machine's. */
        if (pci_device_iommu_address_space(dev) == &address_space_memory) {
            spi = rootstock_msi_spi(msg.address, msg.data);
        }
        direct = spi != 0;
    }
    WITH_QEMU_LOCK_GUARD(&s->msi_lock) {
        s->msi_message = msg;
        s->msi_spi = spi;
        s->msi_unmasked = direct;
    }
    return 0;
}

static void reims_graphics_pci_direct_mask(PCIDevice *dev, unsigned vector)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(dev);

    WITH_QEMU_LOCK_GUARD(&s->msi_lock) {
        s->msi_unmasked = false;
    }
}

static void reims_graphics_pci_direct_enable(ReimsGraphicsPCIState *s)
{
    PCIDevice *dev = PCI_DEVICE(s);

    if (msix_set_vector_notifiers(dev, reims_graphics_pci_direct_unmask,
                                  reims_graphics_pci_direct_mask,
                                  NULL) < 0) {
        error_report("%s: set_vector_notifiers failed: interrupts go "
                     "through a BH", TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    s->msi_direct_on = true;
}

/*
 * A raise between the guest's disable of MSI-X and this may still be
 * delivered, as one that writes the irqfd then is.
 */
static void reims_graphics_pci_direct_disable(ReimsGraphicsPCIState *s)
{
    if (!s->msi_direct_on) {
        return;
    }
    msix_unset_vector_notifiers(PCI_DEVICE(s));
    s->msi_direct_on = false;
    /* Where MSI-X was already disabled, unset called no mask notifier. */
    WITH_QEMU_LOCK_GUARD(&s->msi_lock) {
        s->msi_unmasked = false;
    }
}

static void reims_graphics_pci_write_config(PCIDevice *dev, uint32_t address,
                                            uint32_t val, int len)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(dev);
    bool was_enabled = msix_enabled(dev);

    pci_default_write_config(dev, address, val, len);
    if (s->irqfd_made) {
        if (!was_enabled && msix_enabled(dev)) {
            reims_graphics_pci_irqfd_enable(s);
        } else if (was_enabled && !msix_enabled(dev)) {
            reims_graphics_pci_irqfd_disable(s);
        }
    } else if (s->msi_direct_made) {
        if (!was_enabled && msix_enabled(dev)) {
            reims_graphics_pci_direct_enable(s);
        } else if (was_enabled && !msix_enabled(dev)) {
            reims_graphics_pci_direct_disable(s);
        }
    }
}

/* ------ Input from the displays' windows ------ */

typedef enum ReimsGraphicsEventKind {
    REIMS_GRAPHICS_EVENT_POINTER,
    REIMS_GRAPHICS_EVENT_SCROLL,
    REIMS_GRAPHICS_EVENT_KEY,
    REIMS_GRAPHICS_EVENT_CLOSE,
    REIMS_GRAPHICS_EVENT_RESUME,
    REIMS_GRAPHICS_EVENT_CURSOR_GLYPH,
    REIMS_GRAPHICS_EVENT_CURSOR_SHOW,
    REIMS_GRAPHICS_EVENT_CURSOR_MOVE,
} ReimsGraphicsEventKind;

struct ReimsGraphicsEvent {
    QSIMPLEQ_ENTRY(ReimsGraphicsEvent) next;
    ReimsGraphicsEventKind kind;
    uint32_t head; /* the display whose window or cursor it is */
    union {
        struct {
            uint16_t x;
            uint16_t y;
            uint16_t width;
            uint16_t height;
            uint32_t buttons;
        } pointer;
        RvgWindowScroll scroll;
        struct {
            uint16_t usage;
            bool down;
        } key;
        /* A copy of the RvgCursorGlyph, which is borrowed for its callback. */
        struct {
            uint8_t *rgba; /* height rows of width * 4 bytes, RGBA */
            uint32_t width;
            uint32_t height;
            RvgDisplayCoord hot_spot;
        } glyph;
        bool show;
    };
};

static void reims_graphics_event_free(ReimsGraphicsEvent *event)
{
    if (event->kind == REIMS_GRAPHICS_EVENT_CURSOR_GLYPH) {
        g_free(event->glyph.rgba);
    }
    g_free(event);
}

/*
 * Whether QEMU's input layer takes input for the guest (ui/input.c): it drops
 * what comes while the VM does not run, so a key or a button let go then would
 * stay down in the guest. What the windows say meanwhile is kept, and the
 * guest gets what is left of it as the VM runs (reims_graphics_input_resume).
 */
static bool reims_graphics_input_heard(void)
{
    return runstate_is_running() || runstate_check(RUN_STATE_SUSPENDED);
}

static uint32_t reims_graphics_button_map[INPUT_BUTTON__MAX] = {
    [INPUT_BUTTON_LEFT] = RVG_WINDOW_BUTTON_LEFT,
    [INPUT_BUTTON_RIGHT] = RVG_WINDOW_BUTTON_RIGHT,
    [INPUT_BUTTON_MIDDLE] = RVG_WINDOW_BUTTON_MIDDLE,
    [INPUT_BUTTON_SIDE] = RVG_WINDOW_BUTTON_SIDE,
    [INPUT_BUTTON_EXTRA] = RVG_WINDOW_BUTTON_EXTRA,
};

/*
 * The pointer of @con's window, in its display's pixels. The guest has one
 * pointing device, whose buttons every window's pointer shares.
 */
static void reims_graphics_input_pointer(ReimsGraphicsPCIState *s,
                                         QemuConsole *con,
                                         const ReimsGraphicsEvent *event)
{
    uint16_t width = MAX(event->pointer.width, 1);
    uint16_t height = MAX(event->pointer.height, 1);

    if (!reims_graphics_input_heard()) {
        g_free(s->input_owed);
        s->input_owed = g_memdup2(event, sizeof(*event));
        return;
    }
    /*
     * QEMU's input layer does not clamp absolute axes, and the last pixel
     * goes as the tablet's maximum (reims-pointer.h).
     */
    qemu_input_queue_abs(con, INPUT_AXIS_X,
                         reims_pointer_axis(event->pointer.x, width),
                         0, width);
    qemu_input_queue_abs(con, INPUT_AXIS_Y,
                         reims_pointer_axis(event->pointer.y, height),
                         0, height);
    qemu_input_update_buttons(con, reims_graphics_button_map,
                              s->input_buttons, event->pointer.buttons);
    s->input_buttons = event->pointer.buttons;
    qemu_input_event_sync();
}

/*
 * @notches wheel notches on one axis: a press and release of @up for each
 * notch above 0, of @down for each below.
 */
static void reims_graphics_input_wheel_axis(QemuConsole *con,
                                            int32_t notches, InputButton up,
                                            InputButton down)
{
    InputButton button = notches > 0 ? up : down;
    int64_t count = MIN(ABS((int64_t)notches),
                        REIMS_GRAPHICS_PCI_WHEEL_MAX_NOTCHES);

    for (int64_t i = 0; i < count; i++) {
        qemu_input_queue_btn(con, button, true);
        qemu_input_queue_btn(con, button, false);
        qemu_input_event_sync();
    }
}

/*
 * A scroll event: smooth scrolling where the device that takes the wheel
 * takes it, the event's notches elsewhere, up and left above 0.
 */
static void reims_graphics_input_scroll(QemuConsole *con,
                                        const RvgWindowScroll *scroll)
{
    static const InputScrollPhase phases[] = {
        [RVG_WINDOW_SCROLL_PHASE_NONE] = INPUT_SCROLL_PHASE_NONE,
        [RVG_WINDOW_SCROLL_PHASE_MAY_BEGIN] = INPUT_SCROLL_PHASE_MAY_BEGIN,
        [RVG_WINDOW_SCROLL_PHASE_BEGAN] = INPUT_SCROLL_PHASE_BEGAN,
        [RVG_WINDOW_SCROLL_PHASE_CHANGED] = INPUT_SCROLL_PHASE_CHANGED,
        [RVG_WINDOW_SCROLL_PHASE_ENDED] = INPUT_SCROLL_PHASE_ENDED,
        [RVG_WINDOW_SCROLL_PHASE_CANCELLED] = INPUT_SCROLL_PHASE_CANCELLED,
    };
    static const InputScrollMomentum momenta[] = {
        [RVG_WINDOW_SCROLL_MOMENTUM_NONE] = INPUT_SCROLL_MOMENTUM_NONE,
        [RVG_WINDOW_SCROLL_MOMENTUM_BEGAN] = INPUT_SCROLL_MOMENTUM_BEGAN,
        [RVG_WINDOW_SCROLL_MOMENTUM_CHANGED] = INPUT_SCROLL_MOMENTUM_CHANGED,
        [RVG_WINDOW_SCROLL_MOMENTUM_ENDED] = INPUT_SCROLL_MOMENTUM_ENDED,
    };
    InputScrollPhase phase = INPUT_SCROLL_PHASE_NONE;
    InputScrollMomentum momentum = INPUT_SCROLL_MOMENTUM_NONE;

    if (!qemu_input_scrolls_smoothly(con)) {
        reims_graphics_input_wheel_axis(con, scroll->notches_dy,
                                        INPUT_BUTTON_WHEEL_UP,
                                        INPUT_BUTTON_WHEEL_DOWN);
        reims_graphics_input_wheel_axis(con, scroll->notches_dx,
                                        INPUT_BUTTON_WHEEL_LEFT,
                                        INPUT_BUTTON_WHEEL_RIGHT);
        return;
    }
    if (scroll->phase < ARRAY_SIZE(phases)) {
        phase = phases[scroll->phase];
    }
    if (scroll->momentum < ARRAY_SIZE(momenta)) {
        momentum = momenta[scroll->momentum];
    }
    /* 1/256 of the host's point, as 1/256 pixel. */
    qemu_input_queue_scroll(con, INPUT_AXIS_Y, scroll->dy, phase,
                            momentum);
    qemu_input_queue_scroll(con, INPUT_AXIS_X, scroll->dx, phase,
                            momentum);
    qemu_input_event_sync();
}

static void reims_graphics_input_send_key(QemuConsole *con, uint16_t usage,
                                          bool down)
{
    unsigned int lnx = 0;

    if (usage < qemu_input_map_usb_to_linux_len) {
        lnx = qemu_input_map_usb_to_linux[usage];
    }
    if (lnx != 0) {
        qemu_input_event_send_key_linux(con, lnx, down);
    }
}

static void reims_graphics_input_key(ReimsGraphicsPCIState *s, QemuConsole *con,
                                     uint16_t usage, bool down)
{
    if (reims_keys_event(&s->input_keys, usage, down,
                         reims_graphics_input_heard())) {
        reims_graphics_input_send_key(con, usage, down);
    }
}

/*
 * The VM runs, for the first time since its load where @loaded: the keys and
 * the pointer the windows changed since it stopped go to the guest. A button
 * down as the VM was saved comes up in the loaded one, let go where it was
 * saved (usb-kbd lifts its keys itself, hw/input/hid.c).
 */
static void reims_graphics_input_resume(ReimsGraphicsPCIState *s, bool loaded)
{
    ReimsGraphicsEvent *event = s->input_owed;
    QemuConsole *con = s->heads[0].con;
    uint16_t usage;
    bool down;

    while (reims_keys_owed(&s->input_keys, &usage, &down)) {
        reims_graphics_input_send_key(con, usage, down);
    }
    if (loaded) {
        qemu_input_update_buttons(con, reims_graphics_button_map, UINT32_MAX,
                                  0);
        s->input_buttons = 0;
        qemu_input_event_sync();
    }
    if (event) {
        s->input_owed = NULL;
        con = s->heads[event->head].con;
        if (con) {
            reims_graphics_input_pointer(s, con, event);
        }
        g_free(event);
    }
}

/* ------ The guest's cursors, on the consoles ------ */

/*
 * The console's cursor place and whether it shows, of @head's display. The
 * library gives the place of the hot spot; QEMU's displays take the image's
 * top-left corner, as virtio-gpu gives it, and SPICE adds the hot spot back.
 */
static void reims_graphics_cursor_update(ReimsGraphicsHead *head)
{
    ReimsGraphicsPCIState *s = head->s;
    RvgDisplayCoord at;
    int hot_x = 0;
    int hot_y = 0;

    assert(bql_locked());
    if (!head->con || !s->device) {
        return;
    }
    at = rvg_graphics_device_cursor_position(s->device, head->index);
    if (head->cursor) {
        hot_x = head->cursor->hot_x;
        hot_y = head->cursor->hot_y;
    }
    qemu_console_set_mouse(head->con, at.x - hot_x, at.y - hot_y,
                           head->cursor_show && head->cursor);
}

static void reims_graphics_cursor_glyph(ReimsGraphicsHead *head,
                                        ReimsGraphicsEvent *event)
{
    const uint8_t *px = event->glyph.rgba;
    size_t count = (size_t)event->glyph.width * event->glyph.height;
    QEMUCursor *cursor;

    if (!head->con) {
        return;
    }
    cursor = cursor_alloc(event->glyph.width, event->glyph.height);
    if (!cursor) {
        return;
    }
    cursor->hot_x = event->glyph.hot_spot.x;
    cursor->hot_y = event->glyph.hot_spot.y;
    /* QEMUCursor's pixels are 0xAARRGGBB words. */
    for (size_t i = 0; i < count; i++, px += 4) {
        cursor->data[i] = ((uint32_t)px[3] << 24) | ((uint32_t)px[0] << 16) |
                          ((uint32_t)px[1] << 8) | px[2];
    }
    cursor_unref(head->cursor);
    head->cursor = cursor;
    qemu_console_set_cursor(head->con, cursor);
    reims_graphics_cursor_update(head);
}

static void reims_graphics_event_bh(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;
    ReimsGraphicsEvent *event;
    ReimsGraphicsHead *head;

    assert(bql_locked());
    /* One at a time, so a nested run still takes them in order. */
    for (;;) {
        WITH_QEMU_LOCK_GUARD(&s->event_lock) {
            event = QSIMPLEQ_FIRST(&s->events);
            if (event) {
                QSIMPLEQ_REMOVE_HEAD(&s->events, next);
            }
        }
        if (event == NULL) {
            break;
        }
        /*
         * The teardown closed the consoles: an event a callback queued past it
         * (reims_graphics_pci_teardown) goes nowhere.
         */
        head = &s->heads[event->head];
        if (!head->con) {
            reims_graphics_event_free(event);
            continue;
        }
        switch (event->kind) {
        case REIMS_GRAPHICS_EVENT_POINTER:
            reims_graphics_input_pointer(s, head->con, event);
            break;
        case REIMS_GRAPHICS_EVENT_SCROLL:
            reims_graphics_input_scroll(head->con, &event->scroll);
            break;
        case REIMS_GRAPHICS_EVENT_KEY:
            reims_graphics_input_key(s, head->con, event->key.usage,
                                     event->key.down);
            break;
        case REIMS_GRAPHICS_EVENT_CLOSE:
            /*
             * As QEMU's own windows do: closing one powers the VM off. Not
             * while the VM is saved, which ends it once it is saved; the
             * library asks nothing then, but a Turn Off may cross the save's
             * start.
             */
            if (migration_is_running()) {
                warn_report("reims-graphics-pci: the VM is being saved: its "
                            "window's close does not turn it off");
                break;
            }
            shutdown_action = SHUTDOWN_ACTION_POWEROFF;
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
            break;
        case REIMS_GRAPHICS_EVENT_RESUME:
            /*
             * As QMP's cont. The VM may have been resumed already, or stopped
             * for something else since the dialog came.
             */
            if (runstate_check(RUN_STATE_IO_ERROR)) {
                Error *err = NULL;

                qmp_cont(&err);
                if (err) {
                    warn_reportf_err(err, "reims-graphics-pci: the VM does not "
                                          "run again: ");
                }
            }
            break;
        case REIMS_GRAPHICS_EVENT_CURSOR_GLYPH:
            reims_graphics_cursor_glyph(head, event);
            break;
        case REIMS_GRAPHICS_EVENT_CURSOR_SHOW:
            head->cursor_show = event->show;
            reims_graphics_cursor_update(head);
            break;
        case REIMS_GRAPHICS_EVENT_CURSOR_MOVE:
            reims_graphics_cursor_update(head);
            break;
        default:
            g_assert_not_reached();
        }
        reims_graphics_event_free(event);
    }
}

/*
 * Queues @event behind every earlier one of every display, on the windows'
 * thread (on macOS the process's main thread, which QEMU leaves in its run
 * loop under -display none, and on Linux the library's reims-vgpu.ui thread)
 * or on the library's display thread, for the cursors. None of them holds the
 * BQL, and the windows' may not block, so the BH runs the input and the
 * cursors.
 */
static void reims_graphics_event_push(ReimsGraphicsPCIState *s,
                                      ReimsGraphicsEvent *event)
{
    WITH_QEMU_LOCK_GUARD(&s->event_lock) {
        QSIMPLEQ_INSERT_TAIL(&s->events, event, next);
    }
    qemu_bh_schedule(s->event_bh);
}

static ReimsGraphicsEvent *reims_graphics_event_new(ReimsGraphicsEventKind kind,
                                                    uint32_t head)
{
    ReimsGraphicsEvent *event = g_new0(ReimsGraphicsEvent, 1);

    event->kind = kind;
    event->head = head;
    return event;
}

/* A window's callbacks, on the windows' thread: @ctx is its display's head. */
static void reims_graphics_window_pointer_cb(void *ctx, uint16_t x, uint16_t y,
                                             uint16_t width, uint16_t height,
                                             uint32_t buttons)
{
    ReimsGraphicsHead *head = ctx;
    ReimsGraphicsEvent *event =
        reims_graphics_event_new(REIMS_GRAPHICS_EVENT_POINTER, head->index);

    event->pointer.x = x;
    event->pointer.y = y;
    event->pointer.width = width;
    event->pointer.height = height;
    event->pointer.buttons = buttons;
    reims_graphics_event_push(head->s, event);
}

static void reims_graphics_window_scroll_cb(void *ctx,
                                            const RvgWindowScroll *scroll)
{
    ReimsGraphicsHead *head = ctx;
    ReimsGraphicsEvent *event =
        reims_graphics_event_new(REIMS_GRAPHICS_EVENT_SCROLL, head->index);

    event->scroll = *scroll;
    reims_graphics_event_push(head->s, event);
}

/* usage is a USB HID keyboard usage (page 0x07). */
static void reims_graphics_window_key_cb(void *ctx, uint16_t usage, bool down)
{
    ReimsGraphicsHead *head = ctx;
    ReimsGraphicsEvent *event =
        reims_graphics_event_new(REIMS_GRAPHICS_EVENT_KEY, head->index);

    event->key.usage = usage;
    event->key.down = down;
    reims_graphics_event_push(head->s, event);
}

static void reims_graphics_window_close_cb(void *ctx)
{
    ReimsGraphicsHead *head = ctx;
    ReimsGraphicsEvent *event =
        reims_graphics_event_new(REIMS_GRAPHICS_EVENT_CLOSE, head->index);

    reims_graphics_event_push(head->s, event);
}

/* The person chose Resume where the VM waits for room on the host's disk. */
static void reims_graphics_window_resume_cb(void *ctx)
{
    ReimsGraphicsHead *head = ctx;
    ReimsGraphicsEvent *event =
        reims_graphics_event_new(REIMS_GRAPHICS_EVENT_RESUME, head->index);

    reims_graphics_event_push(head->s, event);
}

/*
 * The cursors' callbacks, on the library's display thread, each naming a
 * display the device has.
 */
static void reims_graphics_cursor_glyph_cb(void *ctx, uint32_t display,
                                           const RvgCursorGlyph *glyph)
{
    ReimsGraphicsPCIState *s = ctx;
    ReimsGraphicsEvent *event;
    /* height rows of width * 4 bytes */
    size_t length = (size_t)glyph->width * 4 * glyph->height;

    if (display >= s->displays) {
        return;
    }
    event = reims_graphics_event_new(REIMS_GRAPHICS_EVENT_CURSOR_GLYPH,
                                     display);
    event->glyph.width = glyph->width;
    event->glyph.height = glyph->height;
    event->glyph.hot_spot = glyph->hot_spot;
    event->glyph.rgba = g_malloc0(length);
    memcpy(event->glyph.rgba, glyph->rgba, MIN(glyph->rgba_length, length));
    reims_graphics_event_push(s, event);
}

/* show is the library's byte: any value but 0 shows the cursor. */
static void reims_graphics_cursor_show_cb(void *ctx, uint32_t display,
                                          uint8_t show)
{
    ReimsGraphicsPCIState *s = ctx;
    ReimsGraphicsEvent *event;

    if (display >= s->displays) {
        return;
    }
    event = reims_graphics_event_new(REIMS_GRAPHICS_EVENT_CURSOR_SHOW,
                                     display);
    event->show = show != 0;
    reims_graphics_event_push(s, event);
}

static void reims_graphics_cursor_move_cb(void *ctx, uint32_t display)
{
    ReimsGraphicsPCIState *s = ctx;

    if (display >= s->displays) {
        return;
    }
    reims_graphics_event_push(
        s, reims_graphics_event_new(REIMS_GRAPHICS_EVENT_CURSOR_MOVE,
                                    display));
}

/* The greatest common divisor of a and b. */
static uint32_t reims_graphics_gcd(uint32_t a, uint32_t b)
{
    while (b != 0) {
        uint32_t r = a % b;

        a = b;
        b = r;
    }
    return a;
}

/*
 * The step of shape a:b, reduced, into *w x *h: the least size of its ratio
 * that is a multiple of 16 pixels wide and an even number high, as the
 * library takes it (RvgWindowConfig's ratio_width). 16:9 steps by 32x18,
 * 16:10 by 16x10, 4:3 by 16x12, 64:27 by 128x54.
 */
static void reims_graphics_shape_step(uint32_t a, uint32_t b, uint32_t *w,
                                      uint32_t *h)
{
    uint32_t x = 16 / reims_graphics_gcd(a, 16);
    uint32_t y = 2 / reims_graphics_gcd(b, 2);
    uint32_t k = x / reims_graphics_gcd(x, y) * y;

    *w = k * a;
    *h = k * b;
}

/*
 * Each display's window's first size, or its mode where the device has no
 * window, from the resolution property, into sizes[0 .. displays - 1], and
 * the shape each window keeps, into shapes (0:0 for none): NULL is 0x0 for
 * every display, which the library takes as 1920x1080; else for every
 * display, or as a comma-separated list of exactly one per display, a size,
 * "<width>x<height>", each 1 to 65535 pixels, or a shape, "<width>:<height>",
 * each 1 to 65535, reduced. A shape's size is its mode where the device has
 * no window, the size its window opens at: the largest of whole steps at
 * most 1080 pixels high (and 65535 wide), one step at least. A shape whose
 * step is more than RVG_WINDOW_RATIO_STEP_MAX pixels either way is refused.
 * *count is how many sizes the property gives: 1 for NULL and for one size.
 */
static bool reims_graphics_parse_resolution(const char *str, uint32_t displays,
                                            RvgDisplayCoord *sizes,
                                            RvgDisplayCoord *shapes,
                                            uint32_t *count, Error **errp)
{
    g_auto(GStrv) parts = NULL;
    const char *endptr;
    uint32_t i, n;
    int w, h;

    memset(sizes, 0, displays * sizeof(*sizes));
    memset(shapes, 0, displays * sizeof(*shapes));
    *count = 1;
    if (str == NULL) {
        return true;
    }
    parts = g_strsplit(str, ",", -1);
    n = g_strv_length(parts);
    if (n != 1 && n != displays) {
        error_setg(errp, "%s: resolution gives %" PRIu32 " sizes for %" PRIu32
                   " display%s: give one size or shape for every display, "
                   "or one for each, not '%s'", TYPE_REIMS_GRAPHICS_PCI, n,
                   displays, displays == 1 ? "" : "s", str);
        return false;
    }
    for (i = 0; i < n; i++) {
        uint32_t a, b, step_w, step_h, steps;
        char sep;

        if (qemu_strtoi(parts[i], &endptr, 10, &w) || w <= 0 ||
            w > UINT16_MAX || (*endptr != 'x' && *endptr != ':')) {
            goto bad;
        }
        sep = *endptr;
        if (qemu_strtoi(endptr + 1, &endptr, 10, &h) || h <= 0 ||
            h > UINT16_MAX || *endptr != '\0') {
            goto bad;
        }
        if (sep == 'x') {
            sizes[i] = (RvgDisplayCoord) { .x = w, .y = h };
            continue;
        }
        a = w / reims_graphics_gcd(w, h);
        b = h / reims_graphics_gcd(w, h);
        reims_graphics_shape_step(a, b, &step_w, &step_h);
        if (step_w > RVG_WINDOW_RATIO_STEP_MAX ||
            step_h > RVG_WINDOW_RATIO_STEP_MAX) {
            error_setg(errp, "%s: resolution's shape %" PRIu32 ":%" PRIu32
                       " keeps its window in steps of %" PRIu32 "x%" PRIu32
                       " pixels, more than %d either way, not '%s'",
                       TYPE_REIMS_GRAPHICS_PCI, a, b, step_w, step_h,
                       RVG_WINDOW_RATIO_STEP_MAX, parts[i]);
            return false;
        }
        steps = MIN(MAX(1080 / step_h, 1), UINT16_MAX / step_w);
        shapes[i] = (RvgDisplayCoord) { .x = a, .y = b };
        sizes[i] = (RvgDisplayCoord) { .x = step_w * steps,
                                       .y = step_h * steps };
    }
    for (i = n; i < displays; i++) {
        sizes[i] = sizes[0];
        shapes[i] = shapes[0];
    }
    *count = n;
    return true;

bad:
    error_setg(errp, "%s: resolution must be <width>x<height> or a shape, "
               "<width>:<height>, each 1 to 65535, not '%s'",
               TYPE_REIMS_GRAPHICS_PCI, parts[i]);
    return false;
}

/*
 * Window mode: under -display none, QEMU shows no display of its own, and the
 * library opens a window for each display, unless REIMS_VGPU_WINDOW is "0".
 */
static bool reims_graphics_window_wanted(void)
{
    DisplayOptions *options = qmp_query_display_options(&error_abort);
    bool window = options->type == DISPLAY_TYPE_NONE &&
                  g_strcmp0(g_getenv("REIMS_VGPU_WINDOW"), "0") != 0;

    qapi_free_DisplayOptions(options);
    return window;
}

/* ------ The registers ------ */

/*
 * The vCPU calls the library itself: an access waits at most for the command
 * the control thread is taking, and a STATUS write of 0 also for the settle
 * of the GPU work committed before it, neither of which waits for anything
 * of QEMU's, so it needs no BQL. A DOORBELL write of a command queue's ring may answer the
 * queue's next command buffer on the vCPU and raise the interrupt there,
 * waiting for nothing and allocating nothing.
 */
static uint64_t reims_graphics_pci_read(void *opaque, hwaddr offset,
                                        unsigned size)
{
    ReimsGraphicsPCIState *s = opaque;

    return rvg_graphics_device_mmio_read(s->device, offset);
}

/*
 * Maps BAR 5's memory while the library has the scanouts open, and unmaps it
 * once they close: open from the guest's take of DISPLAY_CONNECT, closed by its
 * write without the bit and by a reset. Called after each register write and
 * at the reset. The library never gives the memory back while the device
 * lives, so a vCPU that reaches it between a close and the unmap reads memory
 * still the device's.
 */
static void reims_graphics_scanouts_follow(ReimsGraphicsPCIState *s)
{
    bool open = rvg_graphics_device_scanouts_open(s->device) != 0;

    if (open == qatomic_read(&s->scanouts_on)) {
        return;
    }
    /*
     * The register writes run without the BQL (lockless MMIO), and a change
     * of the memory map needs it: taken on this rare path alone (a take, a
     * write without the bit, a reset), so the mapping is in place before the
     * guest's write that took the bit retires. Read again under it, for the
     * last of two writes racing here to set what the library answers now.
     */
    BQL_LOCK_GUARD();
    open = rvg_graphics_device_scanouts_open(s->device) != 0;
    if (open != s->scanouts_on) {
        memory_region_set_enabled(&s->scanouts, open);
        qatomic_set(&s->scanouts_on, open);
    }
}

static void reims_graphics_pci_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    ReimsGraphicsPCIState *s = opaque;

    rvg_graphics_device_mmio_write_taking(s->device, offset, value);
    if (s->scanouts_made) {
        reims_graphics_scanouts_follow(s);
    }
}

static const MemoryRegionOps reims_graphics_pci_ops = {
    .read = reims_graphics_pci_read,
    .write = reims_graphics_pci_write,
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
 * The doorbell pages: no register to read, and a write to the library on the
 * vCPU, as a DOORBELL write is.
 */
static uint64_t reims_graphics_doorbells_read(void *opaque, hwaddr offset,
                                              unsigned size)
{
    return 0;
}

static void reims_graphics_doorbells_write(void *opaque, hwaddr offset,
                                           uint64_t value, unsigned size)
{
    ReimsGraphicsPCIState *s = opaque;

    rvg_graphics_device_doorbell_write(s->device, offset, value);
}

static const MemoryRegionOps reims_graphics_doorbells_ops = {
    .read = reims_graphics_doorbells_read,
    .write = reims_graphics_doorbells_write,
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

/* ------ The queues' doorbells ------ */

/*
 * Drops route `r`: its ioeventfd goes, in a transaction of its own, before its
 * file is closed, as KVM finds the ioeventfd it removes by the file.
 */
static void reims_graphics_route_free(ReimsGraphicsPCIState *s,
                                      ReimsGraphicsRoute *r)
{
    memory_region_del_eventfd(r->mr, r->addr, 4, true, r->ring_id, &r->bell);
#ifdef CONFIG_POSIX
    close(event_notifier_get_fd(&r->bell));
#else
    event_notifier_cleanup(&r->bell);
#endif
    g_free(r);
}

#ifdef CONFIG_EVENTFD
/*
 * The routes need eventfds (KVM's ioeventfds take one per route): the library
 * offers routed doorbells only to a Linux host that gives route_doorbell, so a
 * build without them (macOS: HVF or TCG) gives none.
 */
static gboolean reims_graphics_route_holds_ring(gpointer key, gpointer value,
                                                gpointer opaque)
{
    ReimsGraphicsRoute *r = value;
    ReimsGraphicsRoute *at = opaque;

    return r->ring_id == at->ring_id && r->mr == at->mr && r->addr == at->addr;
}

/*
 * Takes route `route` of `ring_id` at `addr` in `mr` into `copy`, ours, under
 * the BQL; false, with `copy` closed, once RVG_GRAPHICS_DOORBELL_ROUTES are
 * taken or the teardown dropped them. A route of a ring at the same address
 * another route holds replaces it first: KVM refuses a second ioeventfd of the
 * same value there, and QEMU ends the VM where KVM refuses one. Each change is
 * a transaction of its own, so a replaced ioeventfd is gone before its
 * successor is added.
 */
static bool reims_graphics_route_add(ReimsGraphicsPCIState *s, uint64_t route,
                                     MemoryRegion *mr, hwaddr addr,
                                     uint32_t ring_id, int copy)
{
    ReimsGraphicsRoute at = { .ring_id = ring_id, .mr = mr, .addr = addr };
    ReimsGraphicsRoute *r;

    if (s->routes_closed ||
        g_hash_table_size(s->routes) >= RVG_GRAPHICS_DOORBELL_ROUTES) {
        close(copy);
        return false;
    }
    while ((r = g_hash_table_find(s->routes, reims_graphics_route_holds_ring,
                                  &at)) != NULL) {
        g_hash_table_steal(s->routes, &r->route);
        reims_graphics_route_free(s, r);
    }
    r = g_new0(ReimsGraphicsRoute, 1);
    r->route = route;
    r->ring_id = ring_id;
    r->mr = mr;
    r->addr = addr;
    event_notifier_init_fd(&r->bell, copy);
    memory_region_add_eventfd(mr, addr, 4, true, ring_id, &r->bell);
    g_hash_table_insert(s->routes, &r->route, r);
    return true;
}

/*
 * The library's route_doorbell, at BAR 0's DOORBELL or at the doorbell of page
 * `page` in BAR 4, which only that page's process writes: on its threads as a
 * queue is made or ends, or inside a STATUS write of 0 on the vCPU or our
 * reset. It applies the change before it returns, under the BQL, which it
 * takes where its thread does not hold it: once a route is dropped no write
 * reaches its file, so a queue made again over the same ring gets every write
 * of its own. The BQL's holders wait for a thread inside this in the device's
 * quiesce and its save alone, for 5 s at most, which are then refused.  The
 * teardown at QEMU's quit releases the device with the BQL let go, so a call
 * waiting for it then takes it, finds the routes closed
 * (reims_graphics_routes_close) and returns, and the vCPU holds no lock of
 * ours around the register or page write, both being lockless. Under the BQL
 * the address spaces' flat views it reads are the current ones, held by
 * reference, so a thread of the library's needs no RCU registration for it.
 */
static bool reims_graphics_route_doorbell_cb(void *ctx, uint64_t route,
                                             uint32_t page, uint32_t ring_id,
                                             int32_t bell)
{
    ReimsGraphicsPCIState *s = ctx;
    bool on_page = page != RVG_GRAPHICS_DOORBELL_REGISTER;
    MemoryRegion *mr = on_page ? &s->doorbells : &s->registers;
    hwaddr addr = on_page ? (hwaddr)page * RVG_GRAPHICS_DOORBELL_PAGE_SIZE
                          : RVG_GRAPHICS_REG_DOORBELL;
    bool locked = bql_locked();
    bool taken = true;
    ReimsGraphicsRoute *r;
    int copy = -1;

    if (on_page && page >= RVG_GRAPHICS_DOORBELL_PAGES) {
        return false;
    }
    if (bell >= 0) {
        copy = qemu_dup(bell);
        if (copy < 0) {
            return false;
        }
    }
    if (!locked) {
        bql_lock();
    }
    if (copy >= 0) {
        taken = reims_graphics_route_add(s, route, mr, addr, ring_id, copy);
    } else {
        r = g_hash_table_lookup(s->routes, &route);
        if (r) {
            g_hash_table_steal(s->routes, &r->route);
            reims_graphics_route_free(s, r);
        }
    }
    if (!locked) {
        bql_unlock();
    }
    return taken;
}

#endif /* CONFIG_EVENTFD */

/*
 * The library's guest_sets_clock: on the vCPU inside a write of the guest's to
 * a register, which holds no lock, or inside our reset, under the BQL.
 */
static void reims_graphics_guest_sets_clock_cb(void *ctx, bool sets)
{
    BQL_LOCK_GUARD();
    qemu_set_guest_sets_clock(sets);
}

/*
 * The library's guest_hold, on a thread of its own that may hold its locks: by
 * the gate alone, never the BQL (system/vcpu-gate.h). The accelerator can have
 * the guest's clocks leave out a long hold, so the guest is told to set its
 * time of day each time that comes to half a second. That is on the main loop,
 * as nothing of the library's is called here.
 */
static bool reims_graphics_guest_hold_cb(void *ctx, bool hold)
{
    ReimsGraphicsPCIState *s = ctx;
    bool lasted;

    if (hold) {
        return vcpu_gate_hold();
    }
    lasted = vcpu_gate_release();
    if (vcpu_gate_clock_is_late(&s->left_out_told)) {
        qemu_bh_schedule(s->clock_late_bh);
    }
    return lasted;
}

/* The teardown's, under the BQL: every route goes, and none is taken after. */
static void reims_graphics_routes_close(ReimsGraphicsPCIState *s)
{
    GHashTableIter it;
    gpointer value;

    s->routes_closed = true;
    if (s->routes) {
        g_hash_table_iter_init(&it, s->routes);
        while (g_hash_table_iter_next(&it, NULL, &value)) {
            g_hash_table_iter_steal(&it);
            reims_graphics_route_free(s, value);
        }
    }
}

/* ------ The guest's Shared pool ------ */

/*
 * The guest's Shared pool is a range of guest physical addresses with no RAM
 * under it, sized by the library for the host GPU's memory heaps, summed, and
 * reserved at realize (reims_graphics_pool_room, reims_graphics_pool_reserve),
 * which the library fills with blocks of host memory as the pool grows: one
 * piece a block, each its own RAM region (so the flat view never merges two,
 * and an add or a removal touches no other piece's KVM slot or WHPX mapping),
 * owned by an object of its own, a ReimsGraphicsPoolPiece. Each is a RAM
 * device: a block is the GPU's memory, which an IOMMU may refuse to map (a
 * host mapping of a dma-buf), and vfio's listener, which maps every RAM
 * section for a passed-through device's DMA, takes a refused map of a RAM
 * device as a warning, where at run time it ends QEMU for any other RAM
 * (hw/vfio/listener.c). A RAM device is otherwise RAM here: KVM's and WHPX's
 * maps, TCG's and a device's DMA (memory_access_is_direct) take it as any.
 *
 * The library asks on its threads (pool_add, pool_remove); the asks are queued
 * and carried out on the main loop, under the BQL, in order. The hypervisor's
 * part runs on the asking thread first, outside the BQL: an add's map
 * (whpx_map_ahead, or KVM's slot, kvm_map_ahead) and a removal's unmap
 * (whpx_unmap_before_del, kvm_unmap_before_del), or Rootstock's calls of the
 * same names. The order is
 * reims-pool-asks.h's.
 *
 * A piece leaves the guest's address space at its removal, under the BQL, but
 * a flat view of an older generation or a device's DMA map
 * (address_space_map) may still hold it: those hold its owner, so the piece's
 * end, where it tells the library that the memory is free to go
 * (rvg_graphics_device_pool_removed), comes once the last of them goes.
 *
 * Under KVM and WHPX, each piece is populated once its add is answered
 * (reims-graphics-pci-prefault.h), so the guest's first touch of it takes
 * no fault; the piece's removal stops its populate, and under KVM each slot
 * change pauses the populate, on the thread that makes the change.
 */

#define TYPE_REIMS_GRAPHICS_POOL_PIECE "reims-graphics-pool-piece"
OBJECT_DECLARE_SIMPLE_TYPE(ReimsGraphicsPoolPiece, REIMS_GRAPHICS_POOL_PIECE)

struct ReimsGraphicsPoolPiece {
    Object parent_obj;
    MemoryRegion mr;
    ReimsGraphicsPCIState *s;
    hwaddr gpa;
};

static void reims_graphics_pool_piece_finalize(Object *obj)
{
    ReimsGraphicsPoolPiece *piece = REIMS_GRAPHICS_POOL_PIECE(obj);
    ReimsGraphicsPCIState *s = piece->s;

    /* Its region went before this, with the piece's properties. */
    s->pool_alive--;
    trace_reims_graphics_pool_removed(piece->gpa);
    if (s->device) {
        rvg_graphics_device_pool_removed(s->device, piece->gpa);
    }
}

/*
 * The index in s->pool_pieces, which is sorted by address, of the first
 * piece at @gpa or above it.
 */
static guint reims_graphics_pool_index(ReimsGraphicsPCIState *s, hwaddr gpa)
{
    guint lo = 0, hi = s->pool_pieces->len;

    while (lo < hi) {
        guint mid = lo + (hi - lo) / 2;
        ReimsGraphicsPoolPiece *p = g_ptr_array_index(s->pool_pieces, mid);

        if (p->gpa < gpa) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* The added piece at @gpa, or -1. */
static int reims_graphics_pool_find(ReimsGraphicsPCIState *s, hwaddr gpa)
{
    guint i = reims_graphics_pool_index(s, gpa);
    ReimsGraphicsPoolPiece *p;

    if (i < s->pool_pieces->len) {
        p = g_ptr_array_index(s->pool_pieces, i);
        if (p->gpa == gpa) {
            return i;
        }
    }
    return -1;
}

/*
 * Whether @gpa and @size lie in the range and overlap no added piece. The
 * pieces are disjoint, so only the last one below @gpa and the first one at
 * or above it can overlap.
 */
static bool reims_graphics_pool_free(ReimsGraphicsPCIState *s, hwaddr gpa,
                                     uint64_t size)
{
    guint i;
    ReimsGraphicsPoolPiece *p;

    if (gpa < s->pool_base || size > s->pool_length ||
        gpa - s->pool_base > s->pool_length - size) {
        return false;
    }
    i = reims_graphics_pool_index(s, gpa);
    if (i < s->pool_pieces->len) {
        p = g_ptr_array_index(s->pool_pieces, i);
        if (p->gpa < gpa + size) {
            return false;
        }
    }
    if (i > 0) {
        p = g_ptr_array_index(s->pool_pieces, i - 1);
        if (gpa < p->gpa + memory_region_size(&p->mr)) {
            return false;
        }
    }
    return true;
}

/* Undoes reims_graphics_pool_map_ahead of a piece that was never added. */
static void reims_graphics_pool_undo_map(void *opaque, const ReimsPoolAsk *ask)
{
    if (whpx_enabled()) {
        whpx_unmap_ahead(ask->gpa, ask->size, ask->host);
    } else if (kvm_enabled()) {
        kvm_unmap_ahead(ask->gpa, ask->size);
    } else if (rootstock_enabled()) {
        rootstock_unmap_ahead(ask->gpa, ask->size);
    }
}

/*
 * Adds @ask's piece to the guest's address space, inside the run's memory
 * transaction (reims_pool_asks_run); false, with nothing added, where it
 * lies outside the pool's free range.
 */
static bool reims_graphics_pool_add(ReimsGraphicsPCIState *s,
                                    const ReimsPoolAsk *ask)
{
    ReimsGraphicsPoolPiece *piece;

    if (!reims_graphics_pool_free(s, ask->gpa, ask->size)) {
        error_report_once("%s: the library asked a pool piece of 0x%" PRIx64
                          " bytes at 0x%" PRIx64 ", outside the pool's free "
                          "range: not mapped", TYPE_REIMS_GRAPHICS_PCI,
                          ask->size, ask->gpa);
        if (ask->ahead) {
            reims_graphics_pool_undo_map(s, ask);
        }
        return false;
    }
    piece = REIMS_GRAPHICS_POOL_PIECE(object_new(TYPE_REIMS_GRAPHICS_POOL_PIECE));
    piece->s = s;
    piece->gpa = ask->gpa;
    memory_region_init_ram_device_ptr(&piece->mr, OBJECT(piece),
                                      "reims-graphics-pci.pool-piece",
                                      ask->size, ask->host);
    qemu_ram_unset_migratable(piece->mr.ram_block);
    /*
     * Inside the add's transaction: on its own, set_unmergeable commits
     * (and renders every flat view) for a region that is in none yet.
     */
    memory_region_transaction_begin();
    memory_region_set_unmergeable(&piece->mr, true);
    memory_region_add_subregion(get_system_memory(), ask->gpa, &piece->mr);
    memory_region_transaction_commit();
    g_ptr_array_insert(s->pool_pieces,
                       reims_graphics_pool_index(s, piece->gpa), piece);
    s->pool_alive++;
    return true;
}

/* Takes the piece at index @i out of the guest's address space. */
static void reims_graphics_pool_take(ReimsGraphicsPCIState *s, guint i)
{
    ReimsGraphicsPoolPiece *piece = g_ptr_array_steal_index(s->pool_pieces, i);

    if (s->prefault) {
        reims_graphics_prefault_stop(s->prefault, piece->gpa,
                                     memory_region_size(&piece->mr));
    }
    memory_region_del_subregion(get_system_memory(), &piece->mr);
    /* Its end, and the library's word, wait for its last holder. */
    object_unref(OBJECT(piece));
}

/*
 * Takes @ask's piece out of the guest's address space, inside the run's
 * memory transaction (reims_pool_asks_run); false where there was none.
 */
static bool reims_graphics_pool_remove(ReimsGraphicsPCIState *s,
                                       const ReimsPoolAsk *ask)
{
    int i = reims_graphics_pool_find(s, ask->gpa);

    if (i < 0) {
        /* Its add was refused: nothing of it is in the guest. */
        rvg_graphics_device_pool_removed(s->device, ask->gpa);
        return false;
    }
    reims_graphics_pool_take(s, i);
    return true;
}

/*
 * The hypervisor's map of an add's piece, on the library's thread: the map
 * under WHPX, or KVM's slot. KVM's change of a slot waits for each vCPU in a
 * fault, and a fault on the GPU's memory for as long as its driver allocates.
 */
static bool reims_graphics_pool_map_ahead(void *opaque,
                                          const ReimsPoolAsk *ask)
{
    if (whpx_enabled()) {
        return whpx_map_ahead(ask->host, ask->gpa, ask->size);
    }
    if (rootstock_enabled()) {
        return rootstock_map_ahead(ask->host, ask->gpa, ask->size);
    }
    return kvm_enabled() && kvm_map_ahead(ask->host, ask->gpa, ask->size);
}

/*
 * The hypervisor's unmap of a removal's piece, on the library's thread: the
 * unmap under WHPX, or KVM's slot delete, which zaps what the populate mapped
 * (3-8 ms a 256 MiB piece). The guest holds no mapping of the piece by now.
 */
static bool reims_graphics_pool_unmap_ahead(void *opaque,
                                            const ReimsPoolAsk *ask)
{
    if (whpx_enabled()) {
        return whpx_unmap_before_del(ask->gpa, ask->size);
    }
    if (rootstock_enabled()) {
        return rootstock_unmap_before_del(ask->gpa, ask->size);
    }
    return kvm_enabled() && kvm_unmap_before_del(ask->gpa, ask->size);
}

static bool reims_graphics_pool_pause(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;
    ReimsGraphicsPrefault *prefault = qatomic_read(&s->prefault);

    if (prefault) {
        reims_graphics_prefault_pause(prefault);
    }
    return prefault != NULL;
}

static void reims_graphics_pool_resume(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;

    reims_graphics_prefault_resume(s->prefault);
}

static void reims_graphics_pool_schedule(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;

    qemu_bh_schedule(s->pool_bh);
}

static void reims_graphics_pool_begin(void *opaque)
{
    memory_region_transaction_begin();
}

static bool reims_graphics_pool_carry_out(void *opaque,
                                          const ReimsPoolAsk *ask)
{
    return ask->add ? reims_graphics_pool_add(opaque, ask)
                    : reims_graphics_pool_remove(opaque, ask);
}

static void reims_graphics_pool_commit(void *opaque)
{
    memory_region_transaction_commit();
}

/*
 * An add is answered here, once the guest's address space has its piece; a
 * removal's answer comes at its piece's end.
 */
static void reims_graphics_pool_answer(void *opaque, const ReimsPoolAsk *ask,
                                       unsigned n, int64_t held)
{
    ReimsGraphicsPCIState *s = opaque;

    if (!ask->add) {
        trace_reims_graphics_pool_remove(ask->gpa, ask->size, ask->ahead,
                                         ask->ahead_ns, n, held);
        return;
    }
    trace_reims_graphics_pool_add(ask->gpa, ask->size, ask->ahead,
                                  get_clock() - ask->asked, ask->ahead_ns, n,
                                  held);
    rvg_graphics_device_pool_added(s->device, ask->gpa);
    /* Answered first: the populate runs behind the guest. */
    if (s->prefault) {
        reims_graphics_prefault_add(s->prefault, ask->gpa, ask->size);
    }
}

static const ReimsPoolOps reims_graphics_pool_ops = {
    .map_ahead = reims_graphics_pool_map_ahead,
    .unmap_ahead = reims_graphics_pool_unmap_ahead,
    .undo_map = reims_graphics_pool_undo_map,
    .pause = reims_graphics_pool_pause,
    .resume = reims_graphics_pool_resume,
    .schedule = reims_graphics_pool_schedule,
    .begin = reims_graphics_pool_begin,
    .carry_out = reims_graphics_pool_carry_out,
    .commit = reims_graphics_pool_commit,
    .answer = reims_graphics_pool_answer,
};

static void reims_graphics_pool_bh(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;

    reims_pool_asks_run(&s->pool_asks);
}

/* The library's pool_add, on its pool thread, the BQL not held. */
static void reims_graphics_pool_add_cb(void *ctx, uint64_t physical_address,
                                       void *host_address, uint64_t length)
{
    ReimsGraphicsPCIState *s = ctx;

    reims_pool_ask(&s->pool_asks, true, physical_address, length,
                   host_address);
}

/*
 * The library's pool_remove, on its pool thread before it gives the block
 * back, the BQL not held. Once the asks are closed, the teardown takes the
 * piece out, and its end tells the library.
 */
static void reims_graphics_pool_remove_cb(void *ctx, uint64_t physical_address,
                                          uint64_t length)
{
    ReimsGraphicsPCIState *s = ctx;
    ReimsGraphicsPrefault *prefault = qatomic_read(&s->prefault);

    /* Its populate stops now, not at its turn in the queue. */
    if (prefault) {
        reims_graphics_prefault_stop(prefault, physical_address, length);
    }
    reims_pool_ask(&s->pool_asks, false, physical_address, length, NULL);
}

/*
 * The teardown's part, under the BQL, before the device's release: no ask is
 * carried out from here on, every piece leaves the guest in one transaction,
 * and the pieces' ends, which tell the library, run before the release where
 * nothing else holds them (drain_call_rcu lets the BQL go meanwhile). The
 * library frees the pieces' memory at the release, after this.
 */
static void reims_graphics_pool_close(ReimsGraphicsPCIState *s)
{
    if (!s->pool_bh) {
        return;
    }
    reims_pool_asks_close(&s->pool_asks);
    if (s->pool_pieces->len > 0) {
        if (s->prefault) {
            reims_graphics_prefault_pause(s->prefault);
        }
        memory_region_transaction_begin();
        while (s->pool_pieces->len > 0) {
            reims_graphics_pool_take(s, s->pool_pieces->len - 1);
        }
        memory_region_transaction_commit();
        if (s->prefault) {
            reims_graphics_prefault_resume(s->prefault);
        }
    }
    if (s->pool_alive > 0) {
        drain_call_rcu();
    }
    if (s->pool_alive > 0) {
        warn_report("%s: %d pool pieces are still held past their removal: "
                    "their memory goes at the release all the same",
                    TYPE_REIMS_GRAPHICS_PCI, s->pool_alive);
    }
    if (s->prefault) {
        reims_graphics_prefault_report(s->prefault);
    }
}

/*
 * The scanouts' watch (scanout_written). While a display's window shows the
 * guest's scanout, its refresh thread asks at each refresh whether the guest
 * wrote the scanout since its ask before, and draws it again only on a yes.
 * The refresh thread holds no BQL and must not wait for it, as the display's
 * VBLANK follows the ask: the ask takes what the last look at the log found
 * and schedules the next look on the main loop (reims_graphics_watch_bh), so
 * a write shows one refresh after the refresh it would show at. The look:
 * - keeps DIRTY_MEMORY_VGA logging on a BAR's memory only while a watch over
 *   it runs, so an accelerated desktop, which shows presented surfaces, has
 *   the accelerator track no page of the device's;
 * - takes one snapshot of a BAR's log over every display's span there, and
 *   reads each span from it: a snapshot clears the log over 64 target pages
 *   around the range it is given, so a snapshot per display would drop its
 *   neighbours' writes;
 * - gives the snapshot a range of whole host pages, as HVF re-protects the
 *   range it clears and asserts on any other, and reads each span over its
 *   host pages, since HVF sees only the first write to a page after a clear;
 * - counts a span written where the log may not have held its writes: a new
 *   span or watch, the log's start, and the BAR's move or mapping, since HVF
 *   maps a new range writable.
 */

/* Reads the log of BAR 2 (@scanouts false) or 5 into @written. */
static void reims_graphics_watch_look(ReimsGraphicsPCIState *s, bool scanouts,
                                      const ReimsGraphicsWatch *spans,
                                      bool *written)
{
    uint32_t bar = scanouts ? RVG_GRAPHICS_PCI_BAR_SCANOUTS
                            : RVG_GRAPHICS_PCI_BAR_REGION;
    MemoryRegion *mr = scanouts ? &s->scanouts : &s->region;
    ReimsGraphicsWatchLog *log = &s->watch_logs[scanouts];
    uint64_t page = qemu_real_host_page_size();
    uint64_t size = 0, start = UINT64_MAX, end = 0, first, last;
    DirtyBitmapSnapshot *snap;
    bool any = false, moved;
    pcibus_t addr;
    uint32_t i;

    /* No memory before realize makes it, and no BAR 5 on some devices. */
    if (scanouts ? s->scanouts_made : memory_region_size(mr) > 0) {
        size = QEMU_ALIGN_DOWN(memory_region_size(mr), page);
    }
    for (i = 0; i < s->displays; i++) {
        if (!spans[i].on || spans[i].bar != bar) {
            continue;
        }
        if (spans[i].offset >= size ||
            spans[i].length > size - spans[i].offset) {
            written[i] = true; /* no log of ours covers it */
            continue;
        }
        any = true;
        start = MIN(start, QEMU_ALIGN_DOWN(spans[i].offset, page));
        end = MAX(end, QEMU_ALIGN_UP(spans[i].offset + spans[i].length, page));
    }
    moved = false;
    if (any && !log->on) {
        memory_region_set_log(mr, true, DIRTY_MEMORY_VGA);
        log->on = true;
        moved = true;
    } else if (!any && log->on) {
        memory_region_set_log(mr, false, DIRTY_MEMORY_VGA);
        log->on = false;
    }
    if (!any) {
        return;
    }
    addr = scanouts && !qatomic_read(&s->scanouts_on)
               ? PCI_BAR_UNMAPPED
               : pci_get_bar_addr(PCI_DEVICE(s), bar);
    moved |= addr != log->addr;
    log->addr = addr;
    snap = memory_region_snapshot_and_clear_dirty(mr, start, end - start,
                                                  DIRTY_MEMORY_VGA);
    for (i = 0; i < s->displays; i++) {
        if (!spans[i].on || spans[i].bar != bar || written[i]) {
            continue;
        }
        first = QEMU_ALIGN_DOWN(spans[i].offset, page);
        last = QEMU_ALIGN_UP(spans[i].offset + spans[i].length, page);
        written[i] = moved || spans[i].fresh ||
                     memory_region_snapshot_get_dirty(mr, snap, first,
                                                      last - first);
    }
    g_free(snap);
}

/* The look at the log the displays' asks schedule, under the BQL. */
static void reims_graphics_watch_bh(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;
    ReimsGraphicsWatch spans[RVG_GRAPHICS_DISPLAYS_MAX];
    bool written[RVG_GRAPHICS_DISPLAYS_MAX] = { false };
    ReimsGraphicsWatch *watch;
    uint32_t i;

    assert(bql_locked());
    WITH_QEMU_LOCK_GUARD(&s->watch_lock) {
        if (s->watch_closed) {
            return;
        }
        for (i = 0; i < s->displays; i++) {
            spans[i] = s->heads[i].watch;
            s->heads[i].watch.fresh = false;
        }
    }
    reims_graphics_watch_look(s, false, spans, written);
    reims_graphics_watch_look(s, true, spans, written);
    WITH_QEMU_LOCK_GUARD(&s->watch_lock) {
        for (i = 0; i < s->displays; i++) {
            watch = &s->heads[i].watch;
            /* A span asked since the look is the next look's. */
            if (written[i] && watch->on && watch->bar == spans[i].bar &&
                watch->offset == spans[i].offset &&
                watch->length == spans[i].length) {
                watch->written = true;
            }
        }
    }
}

/*
 * The library's scanout_written, on display @display's refresh thread, the
 * BQL not held: it answers from the last look and schedules the next.
 */
static bool reims_graphics_pci_scanout_written_cb(void *ctx, uint32_t display,
                                                  uint32_t bar,
                                                  uint64_t offset,
                                                  uint64_t length)
{
    ReimsGraphicsPCIState *s = ctx;
    ReimsGraphicsWatch *watch;
    bool written = true;

    /* The display's VBLANK waits on this call: it never holds the BQL. */
    assert(!bql_locked());
    if (display >= s->displays ||
        (bar != RVG_GRAPHICS_PCI_BAR_REGION &&
         bar != RVG_GRAPHICS_PCI_BAR_SCANOUTS && length)) {
        return true;
    }
    watch = &s->heads[display].watch;
    WITH_QEMU_LOCK_GUARD(&s->watch_lock) {
        if (s->watch_closed) {
            return true;
        }
        if (!length) {
            *watch = (ReimsGraphicsWatch) { .on = false };
        } else if (!watch->on || watch->bar != bar ||
                   watch->offset != offset || watch->length != length) {
            *watch = (ReimsGraphicsWatch) {
                .on = true,
                .bar = bar,
                .offset = offset,
                .length = length,
                .fresh = true,
            };
        } else {
            written = watch->written;
            watch->written = false;
        }
        /* Under the lock: the teardown's close schedules no look past it. */
        qemu_bh_schedule(s->watch_bh);
    }
    return written;
}

/*
 * The teardown's part, under the BQL, before the device's release: every
 * watch ends, and the BARs' memory logs no more.
 */
static void reims_graphics_watch_close(ReimsGraphicsPCIState *s)
{
    uint32_t i;

    WITH_QEMU_LOCK_GUARD(&s->watch_lock) {
        s->watch_closed = true;
        for (i = 0; i < RVG_GRAPHICS_DISPLAYS_MAX; i++) {
            s->heads[i].watch = (ReimsGraphicsWatch) { .on = false };
        }
    }
    if (s->watch_logs[0].on) {
        memory_region_set_log(&s->region, false, DIRTY_MEMORY_VGA);
        s->watch_logs[0].on = false;
    }
    if (s->watch_logs[1].on) {
        memory_region_set_log(&s->scanouts, false, DIRTY_MEMORY_VGA);
        s->watch_logs[1].on = false;
    }
}

/*
 * The host's physical address bits, as KVM and WHPX bound a guest physical
 * address they map by them: CPUID leaf 0x80000008's EAX[7:0], or 36 where the
 * host has no such leaf, as QEMU's host_cpu_phys_bits answers, which only the
 * x86 targets link. 0 on a host that is not x86.
 */
static unsigned reims_graphics_host_phys_bits(void)
{
#ifdef CONFIG_CPUID_H
    unsigned eax, ebx, ecx, edx;

    if (__get_cpuid(0x80000008, &eax, &ebx, &ecx, &edx)) {
        return eax & 0xff;
    }
    return 36;
#else
    return 0;
#endif
}

/*
 * The guest physical addresses the machine can give the pool, *@room bytes
 * from *@base: on a PC machine (one whose PCI host bridge answers
 * pci-hole64-end, q35's and i440fx's), from the first 1 GiB past the RAM and
 * the bridge's default 64-bit window, which ends 32 GiB past the RAM before
 * any BAR is placed, to the top quarter of the guest's physical addresses,
 * where OVMF puts its own 64-bit window when it sizes it from them, and under
 * KVM and WHPX at most to the end of the host's physical addresses, which
 * they refuse to map past (a guest may have more bits than its host, with
 * QEMU's warning), in whole GiB. The library takes as much of it as the host
 * GPU's memory heaps hold, summed (rvg_graphics_device_pool_range), and
 * reims_graphics_pool_reserve then reserves that. False, with no pool, on any
 * other machine or where nothing fits.
 */
static bool reims_graphics_pool_room(PCIDevice *dev, hwaddr *base,
                                     uint64_t *room)
{
    Object *host = OBJECT(BUS(pci_device_root_bus(dev))->parent);
    uint64_t start, limit, bits = 0, host_bits = 0;
    const char *whose = "guest's";

    if (target_aarch64() || !fw_cfg_find() ||
        !object_property_find(host, "pci-hole64-end")) {
        return false;
    }
    start = ROUND_UP(object_property_get_uint(host, "pci-hole64-end", NULL),
                     GiB);
    if (first_cpu && object_property_find(OBJECT(first_cpu), "phys-bits")) {
        bits = object_property_get_uint(OBJECT(first_cpu), "phys-bits", NULL);
    }
    limit = bits >= 32 && bits < 64 ? (1ULL << bits) / 4 * 3 : UINT64_MAX;
    if (kvm_enabled() || whpx_enabled()) {
        host_bits = reims_graphics_host_phys_bits();
    }
    if (host_bits >= 32 && host_bits < 64 && (1ULL << host_bits) < limit) {
        limit = 1ULL << host_bits;
        bits = host_bits;
        whose = "host's";
    }
    if (start >= limit) {
        warn_report("%s: the %s %" PRIu64 " physical address bits leave no "
                    "room for the guest's pool past 0x%" PRIx64,
                    TYPE_REIMS_GRAPHICS_PCI, whose, bits, start);
        return false;
    }
    *base = start;
    *room = QEMU_ALIGN_DOWN(limit - start, GiB);
    return *room != 0;
}

/*
 * The pool's room on a machine that answers it itself, vmapple: *@room bytes
 * from *@base, its x-pool-room-base and x-pool-room-size, past RAM to the end
 * of the guest's physical addresses, where the machine places nothing (the
 * machine's own comment, vmapple_pool_room). False on any other machine, or
 * where nothing fits.
 */
static bool reims_graphics_pool_room_machine(hwaddr *base, uint64_t *room)
{
    Object *machine = qdev_get_machine();

    if (!object_property_find(machine, "x-pool-room-size")) {
        return false;
    }
    *base = object_property_get_uint(machine, "x-pool-room-base", NULL);
    *room = object_property_get_uint(machine, "x-pool-room-size", NULL);
    return *room != 0;
}

/*
 * Reserves the range the library took of the pool's room
 * (rvg_graphics_device_pool_range), once the device is made: on a PC machine
 * the firmware gets etc/reserved-memory-end past it, rounded up to 1 GiB
 * within the room, so OVMF puts its 64-bit window above it otherwise, as above
 * memory hotplug's. A machine with no fw_cfg, vmapple, places nothing in its
 * room, which needs no reservation. Nothing lies under the range: a piece's
 * add is a pure add. No pool where the library took none (the host GPU has no
 * Shared memory).
 */
static void reims_graphics_pool_reserve(ReimsGraphicsPCIState *s)
{
    FWCfgState *fw_cfg = fw_cfg_find();
    uint64_t length = 0, end, *val, *old;
    hwaddr base;

    base = rvg_graphics_device_pool_range(s->device, &length);
    if (!length) {
        return;
    }
    end = ROUND_UP(base + length, GiB);
    if (fw_cfg) {
        val = g_new(uint64_t, 1);
        *val = cpu_to_le64(end);
        old = fw_cfg_modify_file(fw_cfg, "etc/reserved-memory-end", val,
                                 sizeof(*val));
        if (old && le64_to_cpu(*old) > end) {
            /* Memory hotplug's area ends past the pool: its end stays. */
            *val = *old;
        }
        g_free(old);
    }
    s->pool_base = base;
    s->pool_length = length;
    trace_reims_graphics_pool_reserved(base, length, end);

#ifdef CONFIG_LINUX
    /*
     * A piece's removal deletes its KVM slot: by default that zaps every
     * slot's second-level maps, which the guest's RAM then refaults (1 GiB of
     * 4 KiB maps in about 0.3 s, measured 11-17). With the quirk off it zaps
     * only the deleted slot's.
     */
    if (!reims_graphics_kvm_disable_slot_zap_all()) {
        warn_report("%s: KVM kept zapping every slot at a slot's delete: a "
                    "pool piece's removal refaults the guest's RAM",
                    TYPE_REIMS_GRAPHICS_PCI);
    }
#endif
}

/* The property supplies the initial policy. Once realized the device owns it. */
static bool reims_graphics_clipboard_get(Object *obj, Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);

    return s->device ? rvg_graphics_device_clipboard_enabled(s->device)
                     : s->clipboard;
}

static void reims_graphics_clipboard_set(Object *obj, bool enabled,
                                         Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);

    if (s->device &&
        rvg_graphics_device_set_clipboard_enabled(s->device, enabled) != RVG_OK) {
        error_setg(errp, "%s: could not set clipboard sharing",
                   TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    s->clipboard = enabled;
}

/*
 * The `connected` property's get: which displays are plugged in, display i
 * where bit i is set; 0 for a device without a connected state.
 */
static void reims_graphics_connected_get(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);

    visit_type_uint32(v, name, &s->connected, errp);
}

/*
 * The `display-changes` property's get: whether the guest has taken the
 * wire's DISPLAY_CONNECT, so a display plugged in reaches it
 * (rvg_graphics_device_scanouts_open): false before its driver starts, with a
 * driver that does not take it, and on a device without a connected state.
 * reims-ctl's `displays` reads it before a plug.
 */
static void reims_graphics_display_changes_get(Object *obj, Visitor *v,
                                               const char *name, void *opaque,
                                               Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    bool taken = s->device && s->connected &&
                 rvg_graphics_device_scanouts_open(s->device) != 0;

    visit_type_bool(v, name, &taken, errp);
}

/*
 * The `connected` property's set. Before realize it gives the device a
 * connected state, a window opening only for a display plugged in (an x86-64
 * guest, two displays or more, display 0 always in). After it, on a device
 * made with one, it plugs each display whose bit changed in or out
 * (rvg_graphics_device_set_display_connected), which tells the guest and opens
 * or closes the display's window: reims-ctl's `displays` sets it over QMP. A
 * set that plugs a display in while the guest has not taken display changes
 * (`display-changes`) changes nothing: the guest would not see the display.
 */
static void reims_graphics_connected_set(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    uint32_t value;
    uint32_t i;
    RvgStatus status;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!DEVICE(obj)->realized) {
        s->connected = value;
        return;
    }
    if (!s->device || !s->connected) {
        error_setg(errp, "%s: the device was made without a connected state "
                   "(its `connected` property)", TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    if (!(value & 1) || (value >> s->displays) != 0) {
        error_setg(errp, "%s: connected must hold display 0 and none past "
                   "display %" PRIu32 ", not 0x%" PRIx32,
                   TYPE_REIMS_GRAPHICS_PCI, s->displays - 1, value);
        return;
    }
    if ((value & ~s->connected) &&
        !rvg_graphics_device_scanouts_open(s->device)) {
        error_setg(errp, "%s: no display plugged in: the guest has not taken "
                   "display changes (display-changes is false): its driver "
                   "has not started, or does not take them",
                   TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    for (i = 1; i < s->displays; i++) {
        uint32_t bit = 1u << i;

        if ((value ^ s->connected) & bit) {
            status = rvg_graphics_device_set_display_connected(
                s->device, i, (value & bit) != 0);
            if (status != RVG_OK) {
                error_setg(errp, "%s: rvg_graphics_device_set_display_connected"
                           ": %s", TYPE_REIMS_GRAPHICS_PCI,
                           rvg_status_message(status));
                return;
            }
            s->connected ^= bit;
        }
    }
}

/*
 * The `cursor-display` property's get: the display the guest's cursor is on
 * (rvg_graphics_device_cursor_display), over which the guest scales the
 * usb-tablet's position.
 */
static void reims_graphics_cursor_display_get(Object *obj, Visitor *v,
                                              const char *name, void *opaque,
                                              Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    uint32_t display =
        s->device ? rvg_graphics_device_cursor_display(s->device) : 0;

    visit_type_uint32(v, name, &display, errp);
}

/*
 * The `cursor-display` property's set: has the guest move its cursor to the
 * middle of a display (rvg_graphics_device_bring_cursor), which the property
 * reads once the guest has. reims-ctl sets it before it moves the tablet over
 * QMP on a VM with several displays plugged in; a window's pointer moves the
 * cursor by itself. It runs under the BQL and waits for nothing.
 */
static void reims_graphics_cursor_display_set(Object *obj, Visitor *v,
                                              const char *name, void *opaque,
                                              Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    uint32_t display;

    if (!visit_type_uint32(v, name, &display, errp)) {
        return;
    }
    if (!s->device) {
        error_setg(errp, "%s: the device is not realized",
                   TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    if (!rvg_graphics_device_bring_cursor(s->device, display)) {
        error_setg(errp, "%s: the guest can't move its cursor to display %"
                   PRIu32 ": its driver has not started or takes no such "
                   "request, or that display shows nothing",
                   TYPE_REIMS_GRAPHICS_PCI, display);
    }
}

/*
 * The x-write-counts property: a set to true has the library write its
 * degradation counts on stderr now (rvg_write_counts), where they changed
 * since it last wrote them, as it does at a reset and at the exit, so that a
 * log read while the guest runs has them: reims-ctl's report sets it before
 * it zips QEMU's log. It runs under the BQL and waits for none of the
 * library's threads; false does nothing.
 */
static void reims_graphics_write_counts_set(Object *obj, Visitor *v,
                                            const char *name, void *opaque,
                                            Error **errp)
{
    bool value;

    if (!visit_type_bool(v, name, &value, errp)) {
        return;
    }
    if (value) {
        rvg_write_counts();
    }
}

/*
 * The x-stop-request property: a set to true asks the guest to shut down
 * (rvg_graphics_device_request_stop), where the guest's driver took the
 * wire's STOP_REQUEST, which the x86-64 kext does; the set fails where it did
 * not (the option ROM, an older kext, the arm64e kext), so its caller knows
 * the guest was not asked. reims-ctl's stop sets it beside the power button,
 * a third of its timeout in. It runs under the BQL and waits for nothing;
 * false does nothing.
 */
static void reims_graphics_stop_request_set(Object *obj, Visitor *v,
                                            const char *name, void *opaque,
                                            Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    bool value;

    if (!visit_type_bool(v, name, &value, errp)) {
        return;
    }
    if (!value) {
        return;
    }
    if (!s->device) {
        error_setg(errp, "%s: the device is not realized",
                   TYPE_REIMS_GRAPHICS_PCI);
        return;
    }
    if (!rvg_graphics_device_request_stop(s->device)) {
        error_setg(errp, "%s: the guest's driver takes no stop request",
                   TYPE_REIMS_GRAPHICS_PCI);
    }
}

/* ------ Initialisation and startup ------ */

/* ------ The consoles: what each display shows, read back ------ */

/*
 * A console's surface is a frame of the library's (RvgDisplayFrame): the GPU
 * draws the display and copies it into the frame's memory, which QEMU's
 * displays read as they read any surface, so no CPU copies it on the way. The
 * console flips to each new frame, and the surface it leaves gives its frame
 * back as the last holder of its image lets go of it
 * (reims_graphics_pci_frame_gone).
 *
 * The GPU never writes a frame QEMU holds, so no surface changes under its
 * readers:
 *  - A display's refresh (VNC's compare with what its clients have, SPICE's)
 *    starts the next read and then reads the surface, while the GPU draws: it
 *    reads one whole frame, never parts of two.
 *  - A screendump is one whole frame too, one answered while its read is late
 *    among them (reims_graphics_pci_read_bound).
 *  - A mode of another size comes as a frame of that size. The surface of the
 *    old size stays as it is until the console flips.
 *  - The teardown closes the consoles, whose surfaces go, and gives back the
 *    frame of a read whose BH has not run, before the library's release of
 *    the device, which waits for every frame. A read still waiting for the
 *    GPU keeps the device, and its frame with it, to the exit.
 *  - A save holds nothing of a frame, and a load makes the next one new. A
 *    device made for a load gives black frames until it.
 *  - A lost GPU device leaves the frames' memory mapped: the console shows
 *    the last frame, and each read fails with a log line.
 *
 * Where the display still shows the console's frame the library gives none,
 * with no use of the GPU, and nothing is told to QEMU's displays. Where it has
 * no such memory for a frame, the read fails with a log line, and the console
 * shows the last frame.
 */
typedef struct ReimsGraphicsReadJob {
    ReimsGraphicsHead *head;
    RvgGraphicsDevice *device;
    /* The count of the console's frame, then of what the display shows */
    uint64_t count;
    /* The new frame, or NULL: its pixels, x8r8g8b8, rows of width * 4 bytes */
    RvgDisplayFrame *frame;
    uint8_t *pixels;
    uint32_t width;
    uint32_t height;
    RvgStatus status;
} ReimsGraphicsReadJob;

static void reims_graphics_pci_read_done_bh(void *opaque);

static int reims_graphics_pci_do_read(void *opaque)
{
    ReimsGraphicsReadJob *job = opaque;
    ReimsGraphicsHead *head = job->head;
    ReimsGraphicsPCIState *s = head->s;

    /*
     * This runs on a pool thread, not under the BQL: the read waits for its
     * draw on the GPU.
     */
    job->status = rvg_graphics_device_display_frame_at(job->device,
                                                       head->index,
                                                       &job->count,
                                                       &job->frame,
                                                       &job->pixels,
                                                       &job->width,
                                                       &job->height);
    WITH_QEMU_LOCK_GUARD(&s->read_lock) {
        head->read_running = false;
        qemu_cond_broadcast(&s->read_ended);
    }
    aio_bh_schedule_oneshot(qemu_get_aio_context(),
                            reims_graphics_pci_read_done_bh, job);
    return 0;
}

/* Nothing holds a surface's image any more: its frame goes back. */
static void reims_graphics_pci_frame_gone(pixman_image_t *image, void *frame)
{
    rvg_display_frame_release(frame);
}

static void reims_graphics_pci_read_done_bh(void *opaque)
{
    ReimsGraphicsReadJob *job = opaque;
    ReimsGraphicsHead *head = job->head;
    DisplaySurface *surface;

    assert(bql_locked());
    head->reading = false;
    head->read_late = false;
    head->job = NULL;
    if (head->read_bound) {
        timer_del(head->read_bound);
    }
    if (job->status != RVG_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: rvg_graphics_device_display_frame_at %u: %s\n",
                      TYPE_REIMS_GRAPHICS_PCI, head->index,
                      rvg_status_message(job->status));
    } else if (job->frame && head->con) {
        surface = qemu_create_displaysurface_from(job->width, job->height,
                                                  PIXMAN_LE_x8r8g8b8,
                                                  job->width * 4, job->pixels);
        pixman_image_set_destroy_function(surface->image,
                                          reims_graphics_pci_frame_gone,
                                          job->frame);
        head->frame = job->count;
        /* The console frees the surface it had. */
        qemu_console_set_surface(head->con, surface);
        qemu_console_update_full(head->con);
    } else {
        /* No new frame, or no console to show it. */
        rvg_display_frame_release(job->frame);
    }
    g_free(job);
    /*
     * The update gfx_update asked for, if one did, read or not: an update
     * that waits for it, a screendump's, never waits for another.
     */
    qemu_console_hw_update_done(head->con);
}

/*
 * A read of a display REIMS_GRAPHICS_PCI_READ_LATE_MS after its start,
 * still waiting for its draw on the GPU, which a GPU that stopped answering
 * never finishes: the read is late. An update waiting for it, a screendump's,
 * is answered now with what its console shows: the frame of the last read
 * that ended, or QEMU's placeholder where none has. So is every update of
 * the console until the read ends, which starts no other read of the display
 * meanwhile: QMP runs one command at
 * a time, and a screendump's holds every monitor until it is answered. The
 * read's end updates the console as any read's does.
 */
static void reims_graphics_pci_read_bound(void *opaque)
{
    ReimsGraphicsHead *head = opaque;

    assert(bql_locked());
    if (!head->reading) {
        return;
    }
    head->read_late = true;
    warn_report("%s: a read of display %u still waits for its draw on the "
                "GPU after %d ms: its console shows the last frame read until "
                "it ends", TYPE_REIMS_GRAPHICS_PCI, head->index,
                REIMS_GRAPHICS_PCI_READ_LATE_MS);
    qemu_console_hw_update_done(head->con);
}

/*
 * QEMU's display system asks for a console's surface: a display change
 * listener's refresh, or a screendump of its head. A read of the head's
 * display starts, unless one is under way, and signals the update done; it
 * reads what the display shows when it runs. An update while a read is under
 * way waits for it, but for REIMS_GRAPHICS_PCI_READ_LATE_MS from its start at
 * most: once it is late, an update is done at once
 * (reims_graphics_pci_read_bound). Each display's reads are its own.
 */
static bool reims_graphics_pci_gfx_update(void *opaque)
{
    ReimsGraphicsHead *head = opaque;
    ReimsGraphicsPCIState *s = head->s;
    ReimsGraphicsReadJob *job;

    assert(bql_locked());
    if (head->reading) {
        return head->read_late;
    }
    if (!s->device || !s->pool) {
        return true;
    }
    head->reading = true;
    timer_mod(head->read_bound, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                                REIMS_GRAPHICS_PCI_READ_LATE_MS);
    job = g_new0(ReimsGraphicsReadJob, 1);
    job->head = head;
    job->device = s->device;
    job->count = head->frame;
    head->job = job;
    WITH_QEMU_LOCK_GUARD(&s->read_lock) {
        head->read_running = true;
    }
    thread_pool_submit_immediate(s->pool, reims_graphics_pci_do_read, job,
                                 NULL);
    return false;
}

/* Whether a read of any display is in the library (s->read_lock held). */
static bool reims_graphics_pci_read_running(ReimsGraphicsPCIState *s)
{
    uint32_t i;

    for (i = 0; i < RVG_GRAPHICS_DISPLAYS_MAX; i++) {
        if (s->heads[i].read_running) {
            return true;
        }
    }
    return false;
}

/*
 * Whether no read of any display is in the library, waiting for those under
 * way at most REIMS_GRAPHICS_PCI_READ_END_MS: a read waits for its draw on
 * the GPU, which a GPU that stopped answering never finishes.
 */
static bool reims_graphics_pci_read_ended(ReimsGraphicsPCIState *s)
{
    int64_t deadline = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                       REIMS_GRAPHICS_PCI_READ_END_MS;
    int64_t left;

    QEMU_LOCK_GUARD(&s->read_lock);
    while (reims_graphics_pci_read_running(s)) {
        left = deadline - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        if (left <= 0) {
            return false;
        }
        qemu_cond_timedwait(&s->read_ended, &s->read_lock, left);
    }
    return true;
}

static const GraphicHwOps reims_graphics_pci_console_ops = {
    .gfx_update = reims_graphics_pci_gfx_update,
};

static void reims_graphics_pci_init(Object *obj)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    uint32_t i;

    memory_region_init(&s->bar0, obj, "reims-graphics-pci.bar0",
                       RVG_GRAPHICS_REGISTERS_SIZE);
    memory_region_init_io(&s->registers, obj, &reims_graphics_pci_ops, s,
                          "reims-graphics-pci.registers",
                          RVG_GRAPHICS_MSIX_OFFSET);
    memory_region_enable_lockless_io(&s->registers);
    memory_region_add_subregion(&s->bar0, 0, &s->registers);
    memory_region_init_io(&s->doorbells, obj, &reims_graphics_doorbells_ops, s,
                          "reims-graphics-pci.doorbells",
                          RVG_GRAPHICS_DOORBELLS_SIZE);
    memory_region_enable_lockless_io(&s->doorbells);
    qemu_mutex_init(&s->event_lock);
    QSIMPLEQ_INIT(&s->events);
    s->routes = g_hash_table_new(g_int64_hash, g_int64_equal);
    qemu_mutex_init(&s->read_lock);
    qemu_cond_init(&s->read_ended);
    reims_pool_asks_init(&s->pool_asks, &reims_graphics_pool_ops, s);
    qemu_mutex_init(&s->watch_lock);
    s->watch_logs[0].addr = PCI_BAR_UNMAPPED;
    s->watch_logs[1].addr = PCI_BAR_UNMAPPED;
    s->pool_pieces = g_ptr_array_new();
    for (i = 0; i < RVG_GRAPHICS_DISPLAYS_MAX; i++) {
        s->heads[i].s = s;
        s->heads[i].index = i;
    }
}

/*
 * Undoes what realize did, from its failure, at unrealize, or at QEMU's quit
 * (reims_graphics_pci_vm_state_change), with BAR 2 out of the guest's address
 * space; a second call finds nothing left to undo but what a read kept. The
 * reads of the displays under way end first, as they use the device: the
 * teardown waits for them at most REIMS_GRAPHICS_PCI_READ_END_MS, under the
 * BQL, and a read that waits for a GPU which stopped answering ends no
 * sooner. Past that the read keeps the device, its pool and the rest to the
 * process's exit, as a VM whose shutdown pauses it does, and the teardown says
 * so and returns; a second call waits for the reads again. The release
 * of the library's last device waits, at most 5 s, for its threads and the
 * windows' GPU work; its region stays mapped until they let it go. Of our
 * callbacks only route_doorbell takes the BQL, so at QEMU's quit (@quit) the
 * release, and nothing else, runs with the BQL let go: a route_doorbell
 * waiting for it takes it, finds the routes closed and returns, holding the
 * release up no more. Every other callback runs as it would with the BQL
 * held, as none takes it, and no BH of ours runs inside the release, which
 * runs on the main loop's thread. Elsewhere no route_doorbell can wait: a
 * realize that fails ran no guest, and the device is not hotpluggable, so no
 * unrealize comes while its guest runs. A callback can still run past the
 * release: a window's pointer, scroll, key or close already running on the
 * windows' thread as the release closes the windows, which waits for nothing,
 * and a cursor callback or raise_interrupt of a device thread the release's
 * 5 s left running. Such a callback still queues its event and schedules
 * event_bh, which stays to the exit for it and drops what it finds once the
 * consoles are closed, or writes the irqfd, which stays open for it, or
 * schedules a BH of its own: the device is not hotpluggable, so that is only
 * at QEMU's end.
 */
static void reims_graphics_pci_teardown(ReimsGraphicsPCIState *s, bool quit)
{
    PCIDevice *dev = PCI_DEVICE(s);
    RvgGraphicsDevice *device;
    ReimsGraphicsEvent *event;
    ReimsGraphicsHead *head;
    uint32_t i;

    if (quit && s->prefault) {
        reims_graphics_prefault_stop_ram(s->prefault);
    }
    if (s->mig_notifier_added) {
        migration_remove_notifier(&s->mig_notifier);
        precopy_remove_notifier(&s->precopy_notifier);
        s->mig_notifier_added = false;
    }
    if (s->region_registered) {
        vmstate_unregister_ram(&s->region, DEVICE(dev));
        s->region_registered = false;
    }
    if (s->vm_state) {
        qemu_del_vm_change_state_handler(s->vm_state);
        s->vm_state = NULL;
        notifier_remove(&s->host_wake);
        /* Nothing tells the guest of a stop or a sleep any more. */
        qemu_set_guest_sets_clock(false);
        timer_free(s->whole_second);
        s->whole_second = NULL;
    }
    for (i = 0; i < RVG_GRAPHICS_DISPLAYS_MAX; i++) {
        head = &s->heads[i];
        if (head->con) {
            /*
             * A screendump waiting for the read under way is answered now,
             * with what the console shows: the read's end updates no closed
             * console, and QEMU's quit waits for the QMP dispatcher the
             * screendump holds (monitor_cleanup).
             */
            qemu_console_hw_update_done(head->con);
            qemu_graphic_console_close(head->con);
            head->con = NULL;
        }
        /* The bound serves the console's updates, which have ended. */
        timer_free(head->read_bound);
        head->read_bound = NULL;
    }
    /* The reads under way end first: they use the device. */
    if (s->pool) {
        if (!reims_graphics_pci_read_ended(s)) {
            warn_report("%s: a read of a display still waits for its draw "
                        "on the GPU after %d ms: the device stays to the exit",
                        TYPE_REIMS_GRAPHICS_PCI,
                        REIMS_GRAPHICS_PCI_READ_END_MS);
            return;
        }
        thread_pool_free(s->pool);
        s->pool = NULL;
    }
    for (i = 0; i < RVG_GRAPHICS_DISPLAYS_MAX; i++) {
        head = &s->heads[i];
        /* A read that ended and whose BH has not run: its frame goes too. */
        if (head->job) {
            rvg_display_frame_release(head->job->frame);
            head->job->frame = NULL;
        }
    }
    reims_graphics_routes_close(s);
    if (s->doorbell_added) {
        memory_region_del_eventfd(&s->registers, RVG_GRAPHICS_REG_DOORBELL,
                                  4, true, RVG_GRAPHICS_DOORBELL_CONTROL,
                                  &s->doorbell);
        s->doorbell_added = false;
    }
    if (s->doorbell_made) {
        event_notifier_cleanup(&s->doorbell);
        s->doorbell_made = false;
    }
    if (s->irqfd_made) {
        reims_graphics_pci_irqfd_disable(s);
    }
    if (s->msi_direct_made) {
        reims_graphics_pci_direct_disable(s);
    }
    if (msix_present(dev)) {
        msix_uninit(dev, &s->bar0, &s->bar0);
    }
    reims_graphics_pool_close(s);
    reims_graphics_watch_close(s);
    device = s->device;
    s->device = NULL;
    if (quit) {
        bql_unlock();
        rvg_graphics_device_release(device);
        bql_lock();
    } else {
        rvg_graphics_device_release(device);
    }
    WITH_QEMU_LOCK_GUARD(&s->event_lock) {
        while ((event = QSIMPLEQ_FIRST(&s->events)) != NULL) {
            QSIMPLEQ_REMOVE_HEAD(&s->events, next);
            reims_graphics_event_free(event);
        }
    }
    g_clear_pointer(&s->input_owed, g_free);
    for (i = 0; i < RVG_GRAPHICS_DISPLAYS_MAX; i++) {
        cursor_unref(s->heads[i].cursor);
        s->heads[i].cursor = NULL;
    }
}

typedef struct ReimsGraphicsMemoryWalk {
    GArray *ranges;
    GArray *files;
} ReimsGraphicsMemoryWalk;

/*
 * One range of the guest's RAM and the file behind it: on Linux a shared
 * mapping of a file in pages of the host's size, which the library's views of
 * an IOSurface's pages map again. Only such ranges go into the map there; RAM
 * with no file (anonymous, private or huge pages) is left out, so the library
 * cannot view a surface there in place and copies it instead. A machine whose
 * RAM is all file-backed (q35 with -object memory-backend-memfd,share=on)
 * gives every range; one with small unbacked regions (vmapple's 1 MiB firmware
 * and 64 KiB config, which hold no IOSurface) gives only its main RAM.
 *
 * On macOS the library views the process's own mapping of the RAM again
 * (mach_vm_remap), with no file: every range of RAM in pages of the host's
 * size goes into the map, with an fd of -1, whatever backs it. A view so made
 * shares the pages of RAM that HVF maps into the guest, both ways.
 *
 * On Windows the library maps views of the section behind a range
 * (MapViewOfFile3), which share the pages WHPX maps into the guest, both ways:
 * only RAM that is a view of a section (memory-backend-ram,share=on) goes
 * into the map, with the section's handle and the range's offset in it, and
 * other RAM is left out, as on Linux.
 */
static bool reims_graphics_add_memory_range(Int128 start, Int128 len,
                                            const MemoryRegion *mr,
                                            hwaddr offset_in_region,
                                            void *opaque)
{
    ReimsGraphicsMemoryWalk *walk = opaque;
    RAMBlock *rb = mr->ram_block;
    void *host;
    RvgMemoryRange range;
#ifdef _WIN32
    RvgMemoryRangeFile file = { .handle = NULL };
    HANDLE section;
#else
    RvgMemoryRangeFile file = { .fd = -1 };
    int fd;
#endif

    if (!memory_access_is_direct(mr, true, MEMTXATTRS_UNSPECIFIED)) {
        return false;
    }
    if (qemu_ram_pagesize(rb) != qemu_real_host_page_size()) {
        return false;
    }
#ifdef _WIN32
    section = qemu_ram_get_section(rb);
    if (!section) {
        return false;
    }
#else
    fd = memory_region_get_fd(mr);
#ifndef CONFIG_DARWIN
    if (fd < 0 || !qemu_ram_is_shared(rb)) {
        return false;
    }
#endif
#endif
    /* q35's RAM above 4 GiB is an alias of the block past the part below. */
    host = (uint8_t *)memory_region_get_ram_ptr(mr) + offset_in_region;
    range = (RvgMemoryRange) {
        .physical_address = int128_get64(start),
        .physical_length = int128_get64(len),
        .host_address = host,
    };
#if defined(_WIN32)
    /* The block's view maps its whole section from its start. */
    file.handle = section;
    file.offset = qemu_ram_block_host_offset(rb, host);
#elif !defined(CONFIG_DARWIN)
    file.fd = fd;
    file.offset = qemu_ram_block_host_offset(rb, host) +
                  qemu_ram_get_fd_offset(rb);
#else
    (void)fd;
#endif
    g_array_append_val(walk->ranges, range);
    g_array_append_val(walk->files, file);
    return false;
}

/*
 * Warns where the machine leaves BAR 2 no address in a macOS guest. macOS
 * lays every 64-bit prefetchable BAR out below 4 GiB, where the region's
 * 1 GiB needs the window to start at or below 1 GiB: a PC machine that
 * keeps more RAM than that below 4 GiB, as q35 does by default, has RAM at
 * 1 GiB, and the guest's kext then finds no region. The host keeps 1 GiB of
 * RAM below 4 GiB with -machine max-ram-below-4g=1G (docs/qemu.md). Only a
 * PC machine has that property; the device is realized either way.
 */
static void reims_graphics_pci_check_low_ram(void)
{
    MemoryRegionSection section;
    bool ram;

    if (!object_property_find(qdev_get_machine(), "max-ram-below-4g")) {
        return;
    }
    section = memory_region_find(get_system_memory(), 1 * GiB, 1);
    if (!section.mr) {
        return;
    }
    ram = memory_region_is_ram(section.mr);
    memory_region_unref(section.mr);
    if (ram) {
        warn_report("%s: the machine has RAM at 1 GiB, so a macOS guest gives "
                    "BAR 2 (1 GiB, below 4 GiB) no address and its kext finds "
                    "no region: start QEMU with "
                    "-machine max-ram-below-4g=1G",
                    TYPE_REIMS_GRAPHICS_PCI);
    }
}

/* Whether a drive's write found the host's disk full since the VM last ran. */
static bool reims_graphics_disk_full(void)
{
    BlockBackend *blk;

    for (blk = blk_all_next(NULL); blk; blk = blk_all_next(blk)) {
        if (blk_iostatus(blk) == BLOCK_DEVICE_IO_STATUS_NOSPACE) {
            return true;
        }
    }
    return false;
}

/*
 * A second of the host's clock begins, and of the machine's with it: a guest
 * that sets its clock from the machine's now is right to milliseconds. One
 * whose VM is stopped is told as it runs.
 */
static void reims_graphics_pci_whole_second(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;

    if (runstate_is_running()) {
        rvg_graphics_device_resumed(s->device);
    }
}

static void reims_graphics_pci_await_second(ReimsGraphicsPCIState *s)
{
    int64_t second = qemu_clock_get_ns(QEMU_CLOCK_HOST) /
                     NANOSECONDS_PER_SECOND + 1;

    timer_mod(s->whole_second, second * NANOSECONDS_PER_SECOND);
}

/* Nothing where the device has closed. A stopped VM is told as it runs. */
static void reims_graphics_pci_clock_late_bh(void *opaque)
{
    ReimsGraphicsPCIState *s = opaque;

    if (vcpu_gate_note_told(&s->left_out_told) && s->vm_state &&
        runstate_is_running()) {
        rvg_graphics_device_resumed(s->device);
        reims_graphics_pci_await_second(s);
    }
}

/*
 * At QEMU's quit, once the main loop ended and vm_shutdown stopped the VM for
 * good, its vCPUs paused, with the BQL held: the device is torn down while
 * QEMU still runs, so that the library's release of its last device, which
 * runs with the BQL let go (reims_graphics_pci_teardown), lets go of the GPU
 * device before the process exits. A runtime device kept to the
 * exit can end it with SIGSEGV inside NVIDIA's driver, whose exit handler
 * tears its SPIR-V compiler down while a worker thread of the driver's still
 * runs in it (reims_vgpu.h, rvg_graphics_device_release). BAR 2 leaves the
 * guest's address space first, since the region goes with the device; QEMU
 * runs no more of the device's MMIO.
 *
 * A shutdown whose action pauses the VM (-action shutdown=pause,
 * -no-shutdown) keeps the device, which the guest uses again after a reset.
 * Its quit, as a quit of a VM stopped before it (paused, or never started
 * past -S), stops no running VM, so no handler hears it: the end of QEMU's
 * cleanup tears such a device down (reims_graphics_pci_cleanup). A read of a
 * display under way that still waits for the GPU 5 s into the teardown
 * (reims_graphics_pci_teardown) keeps the device to the exit; the library's
 * quiesce at the end of QEMU's cleanup then stops its GPU work, and QEMU ends
 * with _exit, so the driver's exit handlers never run with the GPU device
 * live.
 *
 * As a VM first runs after a load, the vector is raised once. An interrupt the
 * library raises while the load goes on can come before QEMU puts the vCPUs'
 * saved APICs, which then drop it, and the library raises no other until the
 * guest has read the ring it told of. The handlers run after every state is
 * put and before the vCPUs start; a guest with nothing to read finds its rings
 * empty. Each run gives the guest the input its windows had while the VM did
 * not run (reims_graphics_input_resume). A run after a stop has the library
 * tell the guest to set its clock, as its counter does not count the stop where
 * the accelerator can have it stand still (vm_clocks_hold()); a load told it
 * itself. The guest reads the machine's clock for that, which counts whole
 * seconds, so it is told once more as the next one begins
 * (reims_graphics_pci_whole_second()).
 *
 * A VM stopped because a write found the host's disk full, which QEMU holds
 * (werror=enospc, a drive's default), looks at its window like a guest that
 * hangs, so the library tells the person there, until the VM runs. So does one
 * that stands still until the host's disk answers (vm_wait_begin()), and one
 * the hypervisor could not go on with, which nothing but a reset lets run.
 */
static void reims_graphics_pci_vm_state_change(void *opaque, bool running,
                                               RunState state)
{
    ReimsGraphicsPCIState *s = opaque;

    if (running) {
        if (s->disk_full) {
            s->disk_full = false;
            rvg_graphics_device_disk_full(s->device, false);
        }
        if (s->disk_waits) {
            s->disk_waits = false;
            rvg_graphics_device_disk_waits(s->device, false);
        }
        if (s->vm_failed) {
            s->vm_failed = false;
            rvg_graphics_device_vm_failed(s->device, false);
        }
        reims_graphics_input_resume(s, s->loaded);
        if (s->loaded) {
            s->loaded = false;
            reims_graphics_pci_raise_interrupt_cb(s, 0);
        } else {
            rvg_graphics_device_resumed(s->device);
        }
        reims_graphics_pci_await_second(s);
        return;
    }
    if (state == RUN_STATE_IO_ERROR && vm_waits()) {
        s->disk_waits = true;
        rvg_graphics_device_disk_waits(s->device, true);
        return;
    }
    if (state == RUN_STATE_IO_ERROR && reims_graphics_disk_full()) {
        s->disk_full = true;
        rvg_graphics_device_disk_full(s->device, true);
        return;
    }
    if (state == RUN_STATE_INTERNAL_ERROR) {
        s->vm_failed = true;
        rvg_graphics_device_vm_failed(s->device, true);
        return;
    }
    if (state != RUN_STATE_SHUTDOWN ||
        shutdown_action == SHUTDOWN_ACTION_PAUSE) {
        return;
    }
    memory_region_set_enabled(&s->region, false);
    if (s->scanouts_made) {
        memory_region_set_enabled(&s->scanouts, false);
    }
    reims_graphics_pci_teardown(s, true);
}

/*
 * The host has slept, and the guest's time counter may have stood still: a
 * KVM guest's does where the host's TSC began again at zero. The guest is told
 * to set its clock; one whose VM is stopped is told as it runs.
 */
static void reims_graphics_pci_host_woke(Notifier *notifier, void *data)
{
    ReimsGraphicsPCIState *s =
        container_of(notifier, ReimsGraphicsPCIState, host_wake);

    if (runstate_is_running()) {
        rvg_graphics_device_resumed(s->device);
        reims_graphics_pci_await_second(s);
    }
}

/*
 * Quiesces the library ahead of the process's exit, with the BQL let go where
 * this thread holds it, as around the release at quit: a device callback
 * waiting for the BQL inside a call of the library's would hold the quiesce
 * up to its bound. Whether QEMU may then exit(): the library holds no GPU
 * device, and no thread of its own is left in the GPU's driver.
 */
static bool reims_graphics_pci_quiesce(const char *where)
{
    bool locked = bql_locked();
    int64_t t0 = get_clock();
    bool may_exit;

    if (locked) {
        bql_unlock();
    }
    may_exit = rvg_quiesce_for_exit(REIMS_GRAPHICS_PCI_QUIESCE_MS);
    if (locked) {
        bql_lock();
    }
    trace_reims_graphics_quiesce(where, may_exit, get_clock() - t0);
    return may_exit;
}

/*
 * Ends QEMU where the library still holds a GPU device: exit() would run the
 * GPU driver's exit handlers with the device live, which the library's
 * runtime supports on no driver (on NVIDIA's, 3 of 9 power-offs that exited
 * that way ended in SIGSEGV inside the driver's exit handler). So it runs
 * what exit() runs of QEMU's own first: its exit notifiers (usb-host's return
 * of host devices to their drivers, a tap's down script, the pidfile's
 * removal), the restore of the terminal a stdio chardev took, and the flush
 * of the C library's streams; the library wrote its counts in its quiesce,
 * where one ran. Then _exit, with status. Not run: the simple trace
 * backend's flush, record and replay's finish and the plugins' exit
 * callbacks, which QEMU as reims-ctl runs it does not use. where names the
 * caller for the trace.
 */
static G_NORETURN void reims_graphics_pci_end(const char *where, int status)
{
    trace_reims_graphics_end(where, status);
    qemu_run_exit_notifiers();
#ifndef _WIN32
    qemu_chr_stdio_term_exit();
#endif
    fflush(NULL);
    _exit(status);
}

/* Whether a device registered the hooks: once per process, for every device. */
static bool reims_graphics_pci_exit_hooked;

/* The pre-fault that takes the guest's RAM, the VM's one. */
static ReimsGraphicsPrefault *reims_graphics_pci_ram_prefault;

/* Whether @section, of the guest's address space, is the machine's RAM. */
static bool reims_graphics_pci_is_ram(const MemoryRegionSection *section)
{
    const MemoryRegion *ram = MACHINE(qdev_get_machine())->ram;

    return ram && section->mr->ram_block &&
           section->mr->ram_block == ram->ram_block;
}

static void reims_graphics_pci_ram_add(MemoryListener *listener,
                                       MemoryRegionSection *section)
{
    if (reims_graphics_pci_is_ram(section)) {
        reims_graphics_prefault_map_ram(reims_graphics_pci_ram_prefault,
                                        section->offset_within_address_space,
                                        int128_get64(section->size));
    }
}

static void reims_graphics_pci_ram_del(MemoryListener *listener,
                                       MemoryRegionSection *section)
{
    if (reims_graphics_pci_is_ram(section)) {
        reims_graphics_prefault_unmap_ram(reims_graphics_pci_ram_prefault,
                                          section->offset_within_address_space,
                                          int128_get64(section->size));
    }
}

/*
 * One above the accelerator's own listener, so an add comes behind its map
 * of the range and a del ahead of its unmap: what the pre-fault holds as
 * mapped is mapped.
 */
static MemoryListener reims_graphics_pci_ram_listener = {
    .name = "reims-graphics-ram",
    .region_add = reims_graphics_pci_ram_add,
    .region_del = reims_graphics_pci_ram_del,
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL + 1,
};

/*
 * Once the machine is made, with the guest's address space whole and before
 * a vCPU runs, under the BQL: the guest's RAM goes to the pre-fault's thread
 * (reims-ram-prefault.h), which takes it beside the vCPUs, and so does each
 * range of it that is mapped again later.
 */
static void reims_graphics_pci_ram_ready(Notifier *notifier, void *data)
{
    ReimsGraphicsPrefault *prefault = reims_graphics_prefault_get();

    if (prefault && reims_graphics_prefault_takes_ram(prefault)) {
        reims_graphics_pci_ram_prefault = prefault;
        memory_listener_register(&reims_graphics_pci_ram_listener,
                                 &address_space_memory);
    }
}

static Notifier reims_graphics_pci_ram_notifier = {
    .notify = reims_graphics_pci_ram_ready,
};

/* Whether a device registered it: once per process, for every device. */
static bool reims_graphics_pci_ram_hooked;

/*
 * Whether QEMU's cleanup, or a realize that failed, quiesced the library and
 * its answer let the exit go on (reims_graphics_pci_cleanup,
 * reims_graphics_pci_realize_failed).
 */
static bool reims_graphics_pci_cleaned_up;

/*
 * Adds @obj to the list at @opaque where it is a device no teardown ran for:
 * one whose VM was not running at the quit
 * (reims_graphics_pci_vm_state_change), so its VM state handler is still
 * set. For object_child_foreach_recursive, which the teardown, closing the
 * device's consoles, must not run inside.
 */
static int reims_graphics_pci_find_left(Object *obj, void *opaque)
{
    GSList **left = opaque;
    ReimsGraphicsPCIState *s = (ReimsGraphicsPCIState *)
        object_dynamic_cast(obj, TYPE_REIMS_GRAPHICS_PCI);

    if (s && s->vm_state) {
        *left = g_slist_prepend(*left, s);
    }
    return 0;
}

/*
 * At the end of QEMU's cleanup (qemu_add_cleanup_notifier), on every quit
 * that reaches it, with the BQL held. A device whose VM was not running at
 * the quit (paused, stopped before it, or paused by a shutdown whose action
 * pauses: reims_graphics_pci_vm_state_change) is torn down first, as a
 * running VM's is at its stop, so the library's release of its last device
 * lets go of the GPU device. That is before exit() runs any exit handler, so
 * before the GPU driver's: QEMU's own exit notifiers run after the driver's,
 * from a handler registered before it loaded. Where the release let go of
 * the GPU device, the quiesce answers true and the exit goes on. Where the
 * library still holds one (a read of a display that kept the device), it
 * answers false, and QEMU ends with _exit and the cleanup's exit status,
 * after its own exit work (reims_graphics_pci_end).
 */
static void reims_graphics_pci_cleanup(Notifier *notifier, void *data)
{
    int status = *(int *)data;
    GSList *left = NULL;

    object_child_foreach_recursive(object_get_root(),
                                   reims_graphics_pci_find_left, &left);
    for (GSList *l = left; l; l = l->next) {
        ReimsGraphicsPCIState *s = l->data;

        /* BAR 2 leaves the guest's address space first, as at a stop. */
        memory_region_set_enabled(&s->region, false);
        if (s->scanouts_made) {
            memory_region_set_enabled(&s->scanouts, false);
        }
        reims_graphics_pci_teardown(s, true);
    }
    g_slist_free(left);
    if (!reims_graphics_pci_quiesce("cleanup")) {
        reims_graphics_pci_end("cleanup", status);
    }
    reims_graphics_pci_cleaned_up = true;
}

static Notifier reims_graphics_pci_cleanup_notifier = {
    .notify = reims_graphics_pci_cleanup,
};

/*
 * The exit handler for an exit() that skips QEMU's cleanup (another device's
 * refused realize, a failed incoming migration): registered once the library
 * made its GPU device, after the driver loaded, so it runs before the
 * driver's own exit handlers registered until then. After a quiesce's true
 * answer it does nothing. Otherwise the library still holds its GPU device,
 * which no release let go of, so it ends QEMU with _exit and no quiesce, which
 * the library's runtime does not support inside an exit handler, after QEMU's
 * own exit work (reims_graphics_pci_end), whose exit notifiers would run after
 * this handler. The library writes no degradation counts then: its quiesce or
 * its exit handler writes them. Such an exit is a failure's, whose status
 * this does not know: it ends with EXIT_FAILURE.
 */
static void reims_graphics_pci_at_exit(void)
{
    if (!reims_graphics_pci_cleaned_up) {
        reims_graphics_pci_end("exit", EXIT_FAILURE);
    }
}

/*
 * After a realize that failed with @err once the library was asked for its
 * device, torn down again: QEMU exits on it, as the device is not
 * hotpluggable and so named on the command line. The library let go of its
 * GPU device as far as its own 5 s went. It is quiesced here, before any exit
 * handler runs, as at the end of QEMU's cleanup. Where it holds no GPU device
 * the exit goes on; where it still holds one, whether of this device or of one
 * realized before it, QEMU says @err, which the exit would have said, and ends
 * with _exit (reims_graphics_pci_end). A refused create registers no exit
 * handler of the device's that would.
 */
static void reims_graphics_pci_realize_failed(Error *err)
{
    if (reims_graphics_pci_quiesce("refused realize")) {
        reims_graphics_pci_cleaned_up = true;
        return;
    }
    error_report("%s", error_get_pretty(err));
    reims_graphics_pci_end("refused realize", EXIT_FAILURE);
}

/*
 * Whether the host meets the device's floor, Linux 7.2 or later; else false,
 * with @errp naming the running release. The guest's pages reach the host's
 * GPU as udmabuf dma-bufs of its RAM's memfd, and before 7.2 a udmabuf over
 * large pages is malformed, so an AMD GPU's import binds the wrong pages
 * (qemu_linux_release_meets_floor; reims-vgpu issue 185). True off Linux.
 */
static bool reims_graphics_linux_floor(Error **errp)
{
#ifdef CONFIG_LINUX
    struct utsname uts;

    if (uname(&uts) != 0) {
        pstrcpy(uts.release, sizeof(uts.release), "unknown");
    }
    if (!qemu_linux_release_meets_floor(uts.release)) {
        error_setg(errp, "%s: this host runs Linux %s, and the device needs "
                   "Linux 7.2 or later: before 7.2 a udmabuf over large pages "
                   "is malformed, and an AMD GPU is bound to the wrong pages "
                   "of the guest's memory", TYPE_REIMS_GRAPHICS_PCI,
                   uts.release);
        return false;
    }
#endif
    return true;
}

/*
 * The error of a save or load the library refused: "reims-graphics-pci: "
 * and its reason @why, a sentence of its own, or where it gave none, that the
 * device @what and the status's message. A user reads it: reims-ctl shows
 * what follows the device's name.
 */
static void reims_graphics_pci_refused(Error **errp, const char *what,
                                       RvgStatus status, const char *why)
{
    if (why[0]) {
        error_setg(errp, "%s: %s", TYPE_REIMS_GRAPHICS_PCI, why);
    } else {
        error_setg(errp, "%s: the device %s: %s", TYPE_REIMS_GRAPHICS_PCI,
                   what, rvg_status_message(status));
    }
}

/*
 * Quiesces the device for a save of the VM's state, before any of its RAM is
 * written: the GPU and the library's threads would otherwise change RAM
 * already written. A save the library would refuse is refused first, before
 * the quiesce stops the device: the error fails the save at once, and the
 * guest runs on with its device. The device's save asks every refusal again.
 */
static int reims_graphics_pci_save_begin(ReimsGraphicsPCIState *s,
                                         Error **errp)
{
    char why[RVG_WHY_LENGTH];
    RvgStatus status;

    status = rvg_graphics_device_snapshot_check(s->device, why, sizeof(why));
    if (status == RVG_OK) {
        status = rvg_graphics_device_quiesce(s->device, why, sizeof(why));
    }
    if (status != RVG_OK) {
        reims_graphics_pci_refused(errp, "cannot be saved now", status, why);
        return -1;
    }
    reims_graphics_pool_bh(s);
    return 0;
}

/*
 * The `snapshot-refusal` property's get: why a save of the VM asked now would
 * be refused, the library's reason, or "" where it would not. Nothing is
 * stopped or written, and the guest runs on, so a save asks again as it
 * begins. reims-ctl's suspend reads it before it touches the VM.
 */
static char *reims_graphics_snapshot_refusal_get(Object *obj, Error **errp)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    char why[RVG_WHY_LENGTH];
    RvgStatus status;

    if (!s->device) {
        return g_strdup("");
    }
    status = rvg_graphics_device_snapshot_check(s->device, why, sizeof(why));
    if (status == RVG_OK) {
        return g_strdup("");
    }
    return g_strdup(why[0] ? why : rvg_status_message(status));
}

/*
 * The `snapshot-channels` property's get: true, that a save of the VM may go
 * over several channels (the migration capability `multifd`). A load of one in
 * this QEMU ends where a channel does before its time (migration/multifd.c),
 * and one in a QEMU without the property would wait for it for ever.
 * reims-ctl, whose suspended VM comes back on the QEMU it ran on, reads it
 * before it saves the VM.
 */
static bool reims_graphics_snapshot_channels_get(Object *obj, Error **errp)
{
    return true;
}

/* A migration, to a file among them, from its setup to its end or failure. */
static int reims_graphics_pci_mig_notify(NotifierWithReturn *notify,
                                         MigrationEvent *e, Error **errp)
{
    ReimsGraphicsPCIState *s =
        container_of(notify, ReimsGraphicsPCIState, mig_notifier);

    if (!s->device) {
        return 0;
    }
    switch (e->type) {
    case MIG_EVENT_SETUP:
        if (!s->mig_quiesced) {
            if (reims_graphics_pci_save_begin(s, errp)) {
                return -1;
            }
            s->mig_quiesced = true;
        }
        break;
    case MIG_EVENT_DONE:
    case MIG_EVENT_FAILED:
        if (s->mig_quiesced) {
            rvg_graphics_device_unquiesce(s->device);
            s->mig_quiesced = false;
        }
        break;
    default:
        break;
    }
    return 0;
}

/*
 * savevm's internal snapshot, which sends none of a migration's events
 * (reims_graphics_pci_mig_notify): from the end of its setup, ahead of its
 * RAM, to its end or failure. A migration, which sends these too, has
 * quiesced the device before them and holds it past them.
 */
static int reims_graphics_pci_precopy_notify(NotifierWithReturn *notify,
                                             void *data, Error **errp)
{
    ReimsGraphicsPCIState *s =
        container_of(notify, ReimsGraphicsPCIState, precopy_notifier);
    PrecopyNotifyData *pnd = data;

    if (!s->device || s->mig_quiesced) {
        return 0;
    }
    switch (pnd->reason) {
    case PRECOPY_NOTIFY_SETUP:
        if (reims_graphics_pci_save_begin(s, errp)) {
            return -1;
        }
        s->savevm_quiesced = true;
        break;
    case PRECOPY_NOTIFY_CLEANUP:
        if (s->savevm_quiesced) {
            rvg_graphics_device_unquiesce(s->device);
            s->savevm_quiesced = false;
        }
        break;
    default:
        break;
    }
    return 0;
}

/* The library's bytes of a save, into the migration's stream @ctx. */
static bool reims_graphics_pci_snapshot_write(void *ctx, const uint8_t *data,
                                              size_t length)
{
    QEMUFile *f = ctx;

    qemu_put_buffer(f, data, length);
    return qemu_file_get_error(f) == 0;
}

/* The library's bytes of a load, from the migration's stream @ctx. */
static bool reims_graphics_pci_snapshot_read(void *ctx, uint8_t *data,
                                             size_t length)
{
    return qemu_get_buffer(ctx, data, length) == length;
}

/*
 * The error of a save or load: the stream's own where it failed, which says
 * more than the library, whose read or write it refused, can.
 */
static void reims_graphics_pci_stream_refused(Error **errp, QEMUFile *f,
                                              const char *what,
                                              RvgStatus status,
                                              const char *why)
{
    int ret = qemu_file_get_error(f);

    if (ret) {
        error_setg(errp, "%s: the device %s: %s", TYPE_REIMS_GRAPHICS_PCI,
                   what, strerror(-ret));
    } else {
        reims_graphics_pci_refused(errp, what, status, why);
    }
}

/*
 * The vmstate of the library's state: whether there is a device, then the
 * library's own stream, which knows its end.
 */
static bool reims_graphics_vgpu_snapshot_save(QEMUFile *f, void *pv,
                                              size_t size,
                                              const VMStateField *field,
                                              JSONWriter *vmdesc, Error **errp)
{
    ReimsGraphicsPCIState *s = pv;
    char why[RVG_WHY_LENGTH];
    RvgStatus status;

    qemu_put_byte(f, s->device != NULL);
    if (!s->device) {
        return true;
    }
    status = rvg_graphics_device_snapshot_save(
        s->device, reims_graphics_pci_snapshot_write, f, why, sizeof(why));
    if (status != RVG_OK) {
        reims_graphics_pci_stream_refused(errp, f, "was not saved", status,
                                          why);
        return false;
    }
    return true;
}

static bool reims_graphics_vgpu_snapshot_load(QEMUFile *f, void *pv,
                                              size_t size,
                                              const VMStateField *field,
                                              Error **errp)
{
    ReimsGraphicsPCIState *s = pv;
    char why[RVG_WHY_LENGTH];
    bool saved = qemu_get_byte(f);
    RvgStatus status;

    if (!saved && !s->device) {
        return true;
    }
    if (!saved) {
        error_setg(errp, "%s: the VM was saved without its GPU device, and "
                   "this one has it", TYPE_REIMS_GRAPHICS_PCI);
        return false;
    }
    if (!s->device) {
        error_setg(errp, "%s: the VM was saved with its GPU device, and this "
                   "one has none", TYPE_REIMS_GRAPHICS_PCI);
        return false;
    }
    /*
     * The library reads inside its call, which this coroutine must not leave:
     * the main loop would run other callers of the device on the same thread.
     */
    if (!qemu_file_set_blocking(f, true, errp)) {
        return false;
    }
    status = rvg_graphics_device_snapshot_load(
        s->device, reims_graphics_pci_snapshot_read, f, why, sizeof(why));
    if (status != RVG_OK) {
        reims_graphics_pci_stream_refused(errp, f, "was not loaded", status,
                                          why);
        return false;
    }
    return qemu_file_set_blocking(f, false, errp);
}

static const VMStateInfo vmstate_info_reims_vgpu_snapshot = {
    .name = "reims-vgpu-snapshot",
    .load = reims_graphics_vgpu_snapshot_load,
    .save = reims_graphics_vgpu_snapshot_save,
};

static int reims_graphics_pci_post_load(void *opaque, int version_id)
{
    ReimsGraphicsPCIState *s = opaque;
    PCIDevice *dev = PCI_DEVICE(s);

    /* Synchronously map all restored Shared Pool pieces into guest GPA before cont. */
    reims_graphics_pool_bh(s);
    /* BAR 5's bytes came with the library's state, which has it open or not. */
    if (s->scanouts_made) {
        reims_graphics_scanouts_follow(s);
    }

    if (msix_enabled(dev)) {
        if (s->irqfd_made) {
            reims_graphics_pci_irqfd_enable(s);
        } else if (s->msi_direct_made) {
            reims_graphics_pci_direct_enable(s);
        }
    }
    s->loaded = true;
    return 0;
}

static const VMStateDescription vmstate_reims_graphics_pci = {
    .name = TYPE_REIMS_GRAPHICS_PCI,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = reims_graphics_pci_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ReimsGraphicsPCIState),
        VMSTATE_MSIX(parent_obj, ReimsGraphicsPCIState),
        /*
         * Which displays are plugged in, as the library's state, below, plugs
         * them: it refuses a save whose displays are others.
         */
        VMSTATE_UINT32(connected, ReimsGraphicsPCIState),
        {
            .name   = "reims_vgpu_snapshot",
            .info   = &vmstate_info_reims_vgpu_snapshot,
            .flags  = VMS_SINGLE,
            .size   = sizeof(ReimsGraphicsPCIState),
            .offset = 0,
        },
        VMSTATE_END_OF_LIST()
    }
};

static void reims_graphics_pci_realize(PCIDevice *dev, Error **errp)
{
    ERRP_GUARD();
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(dev);
    RvgGraphicsCallbacks callbacks = {
        .struct_size = sizeof(callbacks),
        .ctx = s,
        .raise_interrupt = reims_graphics_pci_raise_interrupt_cb,
        .cursor_glyph = reims_graphics_cursor_glyph_cb,
        .cursor_show = reims_graphics_cursor_show_cb,
        .cursor_move = reims_graphics_cursor_move_cb,
#ifdef CONFIG_EVENTFD
        .route_doorbell = reims_graphics_route_doorbell_cb,
#endif
        .pool_add = reims_graphics_pool_add_cb,
        .pool_remove = reims_graphics_pool_remove_cb,
        .scanout_written = reims_graphics_pci_scanout_written_cb,
        .guest_sets_clock = reims_graphics_guest_sets_clock_cb,
        /* Without a gate the library's log says what may be lost. */
        .guest_hold =
            vcpu_gate_can_hold() ? reims_graphics_guest_hold_cb : NULL,
    };
    /* Each display's window, its callbacks' ctx the display's head. */
    RvgWindowCallbacks window_callbacks[RVG_GRAPHICS_DISPLAYS_MAX];
    RvgWindowConfig window_configs[RVG_GRAPHICS_DISPLAYS_MAX];
    const RvgWindowConfig *display_windows[RVG_GRAPHICS_DISPLAYS_MAX - 1];
    bool window = reims_graphics_window_wanted();
    /*
     * The guest's architecture is this QEMU's target: the device answers an
     * arm64 guest's Metal as an Apple silicon Mac's GPU answers where the two
     * kinds of Mac differ (isFramebufferReadSupported). A guest whose CPU is
     * emulated takes a fast mouse's motion in fewer, longer moves. Rootstock's
     * guests keep up without that, so to the library theirs is none.
     */
    RvgGraphicsDeviceConfig config = {
        .struct_size = sizeof(config),
        .callbacks = &callbacks,
        .guest_arch = target_aarch64() ? RVG_GUEST_ARCH_ARM64
                                       : RVG_GUEST_ARCH_X86_64,
        .guest_cpu_emulated = tcg_enabled(),
    };
    g_autoptr(GArray) ranges = g_array_new(false, false,
                                           sizeof(RvgMemoryRange));
    g_autoptr(GArray) files = g_array_new(false, false,
                                          sizeof(RvgMemoryRangeFile));
    ReimsGraphicsMemoryWalk walk = {
        .ranges = ranges,
        .files = files,
    };
    RvgMemoryMap memory_map;
    RvgStatus status;
    /*
     * Each display's size of the resolution property, the shape its window
     * keeps (0:0 for none), and how many it gave
     */
    RvgDisplayCoord sizes[RVG_GRAPHICS_DISPLAYS_MAX];
    RvgDisplayCoord shapes[RVG_GRAPHICS_DISPLAYS_MAX];
    uint32_t size_count;
    uint8_t *base;
    uint64_t size;
    hwaddr pool_base = 0;
    uint64_t pool_room = 0;
    uint32_t i;

    if (!reims_graphics_linux_floor(errp)) {
        return;
    }
    if (s->displays < 1 || s->displays > RVG_GRAPHICS_DISPLAYS_MAX) {
        error_setg(errp, "%s: displays must be 1 to %d, not %" PRIu32,
                   TYPE_REIMS_GRAPHICS_PCI, RVG_GRAPHICS_DISPLAYS_MAX,
                   s->displays);
        return;
    }
    if (!reims_graphics_parse_resolution(s->resolution, s->displays, sizes,
                                         shapes, &size_count, errp)) {
        return;
    }
    /*
     * Under -display none, a window per display, each at its size of the
     * resolution property, or keeping its shape: the library opens it at
     * that mode, and ignores the flags.
     */
    for (i = 0; i < s->displays; i++) {
        window_callbacks[i] = (RvgWindowCallbacks) {
            .struct_size = sizeof(window_callbacks[i]),
            .ctx = &s->heads[i],
            .pointer = reims_graphics_window_pointer_cb,
            .key = reims_graphics_window_key_cb,
            .close = reims_graphics_window_close_cb,
            .scroll = reims_graphics_window_scroll_cb,
            .resume = reims_graphics_window_resume_cb,
        };
        window_configs[i] = (RvgWindowConfig) {
            .struct_size = sizeof(window_configs[i]),
            .callbacks = &window_callbacks[i],
            /* A shape's window opens at the library's size of it. */
            .mode_width = shapes[i].x ? 0 : sizes[i].x,
            .mode_height = shapes[i].x ? 0 : sizes[i].y,
            .ratio_width = shapes[i].x,
            .ratio_height = shapes[i].y,
        };
        if (i > 0) {
            display_windows[i - 1] = &window_configs[i];
        }
    }
    config.display_count = s->displays;
    /* Which displays are plugged in, where they have a connected state. */
    config.connected_displays = s->connected;
    config.clipboard_disabled = !s->clipboard;
    /*
     * With an incoming migration, a VM's saved state among them, the device
     * takes nothing of the GPU before its load has the guest's memory again.
     */
    config.loads_snapshot = runstate_check(RUN_STATE_INMIGRATE);
    if (window) {
        config.window = &window_configs[0];
        config.display_windows = s->displays > 1 ? display_windows : NULL;
    } else {
        /*
         * With no window, each display offers its size of the resolution as
         * its mode: one size for every display, or each display's own.
         */
        config.headless_mode_width = sizes[0].x;
        config.headless_mode_height = sizes[0].y;
        config.headless_modes = size_count > 1 ? sizes : NULL;
    }
    reims_graphics_pci_check_low_ram();

    /*
     * The guest's RAM, through which the GPU uses an IOSurface's own pages in
     * place. On Linux the library's views of them need the file behind each
     * range, so only the file-backed ranges go into the map; RAM without a
     * file (not a shared memfd, or huge pages) is left out, and a surface
     * whose pages fall there is copied as every surface is without a map. A
     * surface in a mapped range is used in place, and IOSurfaces live only in
     * the main RAM, which a shared memfd backs, so in practice every surface
     * maps in place. On Windows the section behind a range takes the file's
     * place: RAM that is not a view of a section is left out, and the main
     * RAM is one where the host gives memory-backend-ram,share=on. On macOS
     * every range in pages of the host's size goes in, with no file
     * (reims_graphics_add_memory_range), and the library
     * uses a surface in place only where the guest lays its pages out in
     * whole pages of the host's (16 KiB, an arm64 guest). The library keeps
     * views of the map's pages while the device lives, so they must stay the
     * guest's RAM: no balloon or hot-unplug may discard them.
     */
    flatview_for_each_range(address_space_to_flatview(&address_space_memory),
                            reims_graphics_add_memory_range, &walk);
    if (walk.ranges->len > 0) {
        memory_map = (RvgMemoryMap) {
            .ranges = (const RvgMemoryRange *)walk.ranges->data,
            .range_count = walk.ranges->len,
        };
        config.memory_map = &memory_map;
        config.memory_files = (const RvgMemoryRangeFile *)walk.files->data;
    } else {
        warn_report("%s: no guest RAM is "
#if defined(_WIN32)
                    "a shared section "
#elif !defined(CONFIG_DARWIN)
                    "a shared memfd "
#endif
                    "in pages of the host's size: IOSurfaces are copied "
                    "for the GPU",
                    TYPE_REIMS_GRAPHICS_PCI);
    }

    /*
     * The guest's Shared pool, where the machine has room for it, a PC
     * machine's or the room vmapple answers: the library takes as much of the
     * room as the host GPU's memory heaps hold, summed, and the range is
     * reserved once it answers (reims_graphics_pool_reserve).
     */
    if (reims_graphics_pool_room(dev, &pool_base, &pool_room) ||
        reims_graphics_pool_room_machine(&pool_base, &pool_room)) {
        config.pool_physical_address = pool_base;
        config.pool_physical_length = pool_room;
#ifdef CONFIG_LINUX
        /*
         * Blocks of host memory where KVM takes no cacheable mapping of the
         * GPU's own memory as guest memory
         * (reims_graphics_kvm_pool_host_memory).
         */
        config.pool_host_memory = reims_graphics_kvm_pool_host_memory();
#endif
    }

    /* The windows' input runs from here on; the callbacks need the BHs. */
    s->event_bh = qemu_bh_new(reims_graphics_event_bh, s);
    s->pool_bh = qemu_bh_new(reims_graphics_pool_bh, s);
    s->watch_bh = qemu_bh_new(reims_graphics_watch_bh, s);
    s->clock_late_bh = qemu_bh_new(reims_graphics_pci_clock_late_bh, s);
    status = rvg_graphics_device_create(&config, &s->device);
    if (status != RVG_OK) {
        error_setg(errp, "%s: rvg_graphics_device_create: %s",
                   TYPE_REIMS_GRAPHICS_PCI, rvg_status_message(status));
        goto fail;
    }
    if (!reims_graphics_pci_exit_hooked) {
        reims_graphics_pci_exit_hooked = true;
        qemu_add_cleanup_notifier(&reims_graphics_pci_cleanup_notifier);
        atexit(reims_graphics_pci_at_exit);
    }
    reims_graphics_pool_reserve(s);
    if (s->pool_length) {
        qatomic_set(&s->prefault, reims_graphics_prefault_get());
    }
    if (s->prefault && !reims_graphics_pci_ram_hooked) {
        reims_graphics_pci_ram_hooked = true;
        qemu_add_machine_init_done_notifier(&reims_graphics_pci_ram_notifier);
    }

    if (msix_init(dev, RVG_GRAPHICS_MSIX_VECTORS, &s->bar0,
                  RVG_GRAPHICS_PCI_BAR_REGISTERS, RVG_GRAPHICS_MSIX_OFFSET,
                  &s->bar0, RVG_GRAPHICS_PCI_BAR_REGISTERS,
                  REIMS_GRAPHICS_PCI_PBA_OFFSET, 0, errp) < 0) {
        goto fail;
    }
    /* The one vector is always in use: the guest has only it. */
    msix_vector_use(dev, 0);
    s->irqfd_virq = -1;
    if (accel_msi_via_irqfd_enabled()) {
        if (event_notifier_init(&s->irqfd, false) < 0) {
            error_setg(errp, "%s: the interrupt's event notifier",
                       TYPE_REIMS_GRAPHICS_PCI);
            goto fail;
        }
        s->irqfd_made = true;
    } else if ((whpx_enabled() && whpx_irqchip_in_kernel()) ||
               (hvf_enabled() && hvf_irqchip_in_kernel()) ||
               rootstock_enabled()) {
        qemu_mutex_init(&s->msi_lock);
        s->msi_direct_made = true;
    }
    pci_register_bar(dev, RVG_GRAPHICS_PCI_BAR_REGISTERS,
                     PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);

    if (event_notifier_init(&s->doorbell, false) < 0) {
        error_setg(errp, "%s: the doorbell's event notifier",
                   TYPE_REIMS_GRAPHICS_PCI);
        goto fail;
    }
    s->doorbell_made = true;
#ifdef _WIN32
    status = rvg_graphics_device_set_doorbell(
        s->device, event_notifier_get_handle(&s->doorbell));
#else
    status = rvg_graphics_device_set_doorbell(
        s->device, event_notifier_get_fd(&s->doorbell));
#endif
    if (status != RVG_OK) {
        error_setg(errp, "%s: rvg_graphics_device_set_doorbell: %s",
                   TYPE_REIMS_GRAPHICS_PCI, rvg_status_message(status));
        goto fail;
    }
    memory_region_add_eventfd(&s->registers, RVG_GRAPHICS_REG_DOORBELL, 4,
                              true, RVG_GRAPHICS_DOORBELL_CONTROL,
                              &s->doorbell);
    s->doorbell_added = true;

    pci_register_bar(dev, RVG_GRAPHICS_PCI_BAR_DOORBELLS,
                     PCI_BASE_ADDRESS_SPACE_MEMORY, &s->doorbells);

    /*
     * A save over several channels tells of a page of zeroes only that it is
     * one, and a load leaves the page as it is here where it is the first to
     * name it (multifd_recv_zero_page_process()). So what the library writes
     * into the region as it makes the device, its info, the video caps and the
     * rings' headers, is on pages that are never all zeroes while a guest runs.
     */
    base = rvg_graphics_device_region(s->device, &size);
    memory_region_init_ram_ptr(&s->region, OBJECT(dev),
                               "reims-graphics-pci.region", size, base);
#ifdef CONFIG_LINUX
    /*
     * A memfd of the library's, like the guest's RAM: khugepaged keeps off it,
     * as it may lose bytes. Nothing fills it first, so its pages are base
     * pages.
     */
    qemu_ram_settle_shared_file(base, size);
#endif
    vmstate_register_ram(&s->region, DEVICE(dev));
    s->region_registered = true;
    pci_register_bar(dev, RVG_GRAPHICS_PCI_BAR_REGION,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &s->region);

    /*
     * BAR 5, the scanouts of displays 1 and up, where the displays have a
     * connected state: 32-bit and prefetchable, whole from realize so the
     * firmware sizes it, its memory mapped only while the guest's driver has
     * taken DISPLAY_CONNECT (reims_graphics_scanouts_follow). A guest that never
     * takes it never has memory there: on WHPX a vCPU's write to a page the
     * library has not committed yet would exit to QEMU as no memory.
     */
    base = rvg_graphics_device_scanouts(s->device, &size);
    if (base) {
        memory_region_init(&s->scanouts_bar, OBJECT(dev),
                           "reims-graphics-pci.scanouts-bar", size);
        memory_region_init_ram_ptr(&s->scanouts, OBJECT(dev),
                                   "reims-graphics-pci.scanouts", size, base);
#ifdef CONFIG_LINUX
        qemu_ram_settle_shared_file(base, size);
#endif
        memory_region_set_enabled(&s->scanouts, false);
        memory_region_add_subregion(&s->scanouts_bar, 0, &s->scanouts);
        pci_register_bar(dev, RVG_GRAPHICS_PCI_BAR_SCANOUTS,
                         PCI_BASE_ADDRESS_SPACE_MEMORY |
                         PCI_BASE_ADDRESS_MEM_PREFETCH, &s->scanouts_bar);
        s->scanouts_made = true;
    }

    /*
     * Each display's console: the source of its window's input, head i of
     * QEMU's UI, and what the display shows, which its reads run in the pool
     * for.
     */
    s->pool = thread_pool_new();
    for (i = 0; i < s->displays; i++) {
        ReimsGraphicsHead *head = &s->heads[i];

        head->read_bound = timer_new_ms(QEMU_CLOCK_REALTIME,
                                        reims_graphics_pci_read_bound, head);
        head->con = qemu_graphic_console_create(
            DEVICE(dev), i, &reims_graphics_pci_console_ops, head);
    }
    vm_clocks_hold();
    s->whole_second = timer_new_ns(QEMU_CLOCK_HOST,
                                   reims_graphics_pci_whole_second, s);
    s->vm_state = qemu_add_vm_change_state_handler(
        reims_graphics_pci_vm_state_change, s);
    s->host_wake.notify = reims_graphics_pci_host_woke;
    qemu_add_host_wake_notifier(&s->host_wake);
    migration_add_notifier(&s->mig_notifier, reims_graphics_pci_mig_notify);
    s->precopy_notifier.notify = reims_graphics_pci_precopy_notify;
    precopy_add_notifier(&s->precopy_notifier);
    s->mig_notifier_added = true;
    return;

fail:
    reims_graphics_pci_teardown(s, false);
    reims_graphics_pci_realize_failed(*errp);
}

static void reims_graphics_pci_exit(PCIDevice *dev)
{
    reims_graphics_pci_teardown(REIMS_GRAPHICS_PCI(dev), false);
}

static void reims_graphics_pci_reset(Object *obj, ResetType type)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);

    /* The reset disables MSI-X without a config write. */
    if (s->irqfd_made) {
        reims_graphics_pci_irqfd_disable(s);
    }
    if (s->msi_direct_made) {
        reims_graphics_pci_direct_disable(s);
    }
    if (s->device) {
        rvg_graphics_device_reset(s->device);
        if (s->scanouts_made) {
            reims_graphics_scanouts_follow(s);
        }
    }
}

static void reims_graphics_pci_finalize(Object *obj)
{
    ReimsGraphicsPCIState *s = REIMS_GRAPHICS_PCI(obj);
    ReimsGraphicsEvent *event;

    /* The teardown keeps event_bh for callbacks past it: it goes with s. */
    if (s->event_bh) {
        qemu_bh_delete(s->event_bh);
    }
    while ((event = QSIMPLEQ_FIRST(&s->events)) != NULL) {
        QSIMPLEQ_REMOVE_HEAD(&s->events, next);
        reims_graphics_event_free(event);
    }
    qemu_mutex_destroy(&s->event_lock);
    g_hash_table_destroy(s->routes);
    qemu_mutex_destroy(&s->read_lock);
    qemu_cond_destroy(&s->read_ended);
    if (s->msi_direct_made) {
        qemu_mutex_destroy(&s->msi_lock);
    }
    if (s->pool_bh) {
        qemu_bh_delete(s->pool_bh);
    }
    g_ptr_array_free(s->pool_pieces, true);
    reims_pool_asks_destroy(&s->pool_asks);
    if (s->clock_late_bh) {
        qemu_bh_delete(s->clock_late_bh);
        s->clock_late_bh = NULL;
    }
    if (s->watch_bh) {
        qemu_bh_delete(s->watch_bh);
    }
    qemu_mutex_destroy(&s->watch_lock);
}

static const Property reims_graphics_pci_properties[] = {
    DEFINE_PROP_STRING("resolution", ReimsGraphicsPCIState, resolution),
    DEFINE_PROP_UINT32("displays", ReimsGraphicsPCIState, displays, 1),
};

static void reims_graphics_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = reims_graphics_pci_reset;
    dc->desc = "reims-graphics GPU";
    dc->vmsd = &vmstate_reims_graphics_pci;
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_props(dc, reims_graphics_pci_properties);
    object_property_set_default_bool(
        object_class_property_add_bool(klass, "clipboard",
                                       reims_graphics_clipboard_get,
                                       reims_graphics_clipboard_set),
        true);
    object_class_property_add(klass, "connected", "uint32",
                              &uint32_type_info, reims_graphics_connected_get,
                              reims_graphics_connected_set, NULL, NULL);
    object_class_property_add(klass, "display-changes", "bool",
                              &bool_type_info,
                              reims_graphics_display_changes_get, NULL, NULL,
                              NULL);
    object_class_property_add(klass, "cursor-display", "uint32",
                              &uint32_type_info,
                              reims_graphics_cursor_display_get,
                              reims_graphics_cursor_display_set, NULL, NULL);
    object_class_property_add_str(klass, "snapshot-refusal",
                                  reims_graphics_snapshot_refusal_get, NULL);
    object_class_property_add_bool(klass, "snapshot-channels",
                                   reims_graphics_snapshot_channels_get, NULL);
    object_class_property_add(klass, "x-write-counts", "bool",
                              &bool_type_info, NULL,
                              reims_graphics_write_counts_set, NULL, NULL);
    object_class_property_add(klass, "x-stop-request", "bool",
                              &bool_type_info, NULL,
                              reims_graphics_stop_request_set, NULL, NULL);

    pci->vendor_id = RVG_GRAPHICS_PCI_VENDOR_ID;
    pci->device_id = RVG_GRAPHICS_PCI_DEVICE_ID;
    pci->class_id = RVG_GRAPHICS_PCI_CLASS;
    pci->realize = reims_graphics_pci_realize;
    pci->config_write = reims_graphics_pci_write_config;
    pci->exit = reims_graphics_pci_exit;
}

static const TypeInfo reims_graphics_pci_types[] = {
    {
        .name          = TYPE_REIMS_GRAPHICS_PCI,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(ReimsGraphicsPCIState),
        .class_init    = reims_graphics_pci_class_init,
        .instance_init = reims_graphics_pci_init,
        .instance_finalize = reims_graphics_pci_finalize,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { },
        },
    },
    {
        .name              = TYPE_REIMS_GRAPHICS_POOL_PIECE,
        .parent            = TYPE_OBJECT,
        .instance_size     = sizeof(ReimsGraphicsPoolPiece),
        .instance_finalize = reims_graphics_pool_piece_finalize,
    },
};
DEFINE_TYPES(reims_graphics_pci_types)
