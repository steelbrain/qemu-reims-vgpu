/*
 * VMApple machine emulation
 *
 * Copyright © 2023 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * VMApple is the device model that the macOS built-in hypervisor called
 * "Virtualization.framework" exposes to Apple Silicon macOS guests. The
 * machine model in this file implements the same device model in QEMU, but
 * does not use any code from Virtualization.Framework.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/help-texts.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/option.h"
#include "qemu/units.h"
#include "monitor/qdev.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/usb/usb.h"
#include "hw/arm/boot.h"
#include "hw/char/pl011.h"
#include "hw/intc/arm_gic.h"
#include "hw/intc/arm_gicv3_common.h"
#include "hw/misc/pvpanic.h"
#include "hw/misc/unimp.h"
#include "hw/pci-host/gpex.h"
#include "hw/usb/hcd-xhci-pci.h"
#include "hw/virtio/virtio-net.h"
#include "hw/virtio/virtio-pci.h"
#include "hw/vmapple/vmapple.h"
#include "net/net.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/qapi-visit-common.h"
#include "qobject/qlist.h"
#include "standard-headers/linux/input.h"
#include "system/hvf.h"
#include "system/kvm.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "system/tcg.h"
#include "target/arm/gtimer.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"
#include "target/arm/kvm_arm.h"

struct VMAppleMachineState {
    MachineState parent;

    Notifier machine_done;
    struct arm_boot_info bootinfo;
    const MemMapEntry *memmap;
    const int *irqmap;
    DeviceState *gic;
    DeviceState *cfg;
    DeviceState *pvpanic;
    Notifier powerdown_notifier;
    PCIBus *bus;
    MemoryRegion fw_mr;
    MemoryRegion ecam_alias;
    uint64_t uuid;
    char *tablet;
    /* The room past RAM (vmapple_pool_room) */
    uint64_t pool_room_base;
    uint64_t pool_room_size;
};

#define TYPE_VMAPPLE_MACHINE   MACHINE_TYPE_NAME("vmapple")
OBJECT_DECLARE_SIMPLE_TYPE(VMAppleMachineState, VMAPPLE_MACHINE)

/* Number of external interrupt lines to configure the GIC with */
#define NUM_IRQS 256

/* The most guest physical address bits the machine asks of HVF */
#define VMAPPLE_PHYS_BITS 40

enum {
    VMAPPLE_FIRMWARE,
    VMAPPLE_CONFIG,
    VMAPPLE_DMA_CONFIG,
    VMAPPLE_MEM,
    VMAPPLE_GIC_DIST,
    VMAPPLE_GIC_REDIST,
    VMAPPLE_GICV2M,
    VMAPPLE_UART,
    VMAPPLE_RTC,
    VMAPPLE_PCIE,
    VMAPPLE_PCIE_MMIO,
    VMAPPLE_PCIE_ECAM,
    VMAPPLE_GPIO,
    VMAPPLE_PVPANIC,
    VMAPPLE_AES_1,
    VMAPPLE_AES_2,
    VMAPPLE_BDOOR,
    VMAPPLE_AVP_RTC,
    VMAPPLE_MEMMAP_LAST,
};

static const MemMapEntry memmap[] = {
    [VMAPPLE_FIRMWARE] =           { 0x00100000, 0x00100000 },
    [VMAPPLE_CONFIG] =             { 0x00400000, 0x00010000 },
    [VMAPPLE_DMA_CONFIG] =         { 0x004ffff8, 0x00000008 },

    [VMAPPLE_GIC_DIST] =           { 0x10000000, 0x00010000 },
    [VMAPPLE_GIC_REDIST] =         { 0x10010000, 0x00400000 },
    [VMAPPLE_GICV2M] =             { 0x1FFF0000, 0x00010000 },

    [VMAPPLE_UART] =               { 0x20010000, 0x00010000 },
    [VMAPPLE_RTC] =                { 0x20050000, 0x00001000 },
    [VMAPPLE_GPIO] =               { 0x20060000, 0x00001000 },
    [VMAPPLE_PVPANIC] =            { 0x20070000, 0x00000002 },
    [VMAPPLE_BDOOR] =              { 0x30000000, 0x00200000 },
    [VMAPPLE_AES_1] =              { 0x30220000, 0x00004000 },
    [VMAPPLE_AES_2] =              { 0x30230000, 0x00004000 },
    [VMAPPLE_AVP_RTC] =            { 0x30240000, 0x00001000 },
    [VMAPPLE_PCIE_ECAM] =          { 0x40000000, 0x10000000 },
    /*
     * macOS places every BAR below 4 GiB, aligned to its size, so the
     * window runs up to 4 GiB and RAM starts there.
     */
    [VMAPPLE_PCIE_MMIO] =          { 0x50000000, 0xb0000000 },

    /* Actual RAM size depends on configuration */
    [VMAPPLE_MEM] =                { 0x100000000ULL, GiB},
};

static const int irqmap[] = {
    [VMAPPLE_UART] = 1,
    [VMAPPLE_RTC] = 2,
    [VMAPPLE_GPIO] = 0x5,
    [VMAPPLE_AES_1] = 0x12,
    [VMAPPLE_PCIE] = 0x20,
    [VMAPPLE_GICV2M] = 0x80
};

#define GPEX_NUM_IRQS 16

static void create_bdif(VMAppleMachineState *vms, MemoryRegion *mem)
{
    DeviceState *bdif;
    SysBusDevice *bdif_sb;
    DriveInfo *di_aux = drive_get(IF_PFLASH, 0, 0);
    DriveInfo *di_root = drive_get(IF_PFLASH, 0, 1);

    if (!di_aux) {
        error_report("No AUX device. Please specify one as pflash drive.");
        exit(1);
    }

    if (!di_root) {
        /* Fall back to the first IF_VIRTIO device as root device */
        di_root = drive_get(IF_VIRTIO, 0, 0);
    }

    if (!di_root) {
        error_report("No root device. Please specify one as virtio drive.");
        exit(1);
    }

    /* PV backdoor device */
    bdif = qdev_new(TYPE_VMAPPLE_BDIF);
    bdif_sb = SYS_BUS_DEVICE(bdif);
    sysbus_mmio_map(bdif_sb, 0, vms->memmap[VMAPPLE_BDOOR].base);

    qdev_prop_set_drive(DEVICE(bdif), "aux", blk_by_legacy_dinfo(di_aux));
    qdev_prop_set_drive(DEVICE(bdif), "root", blk_by_legacy_dinfo(di_root));

    sysbus_realize_and_unref(bdif_sb, &error_fatal);
}

/*
 * macOS's platform driver reads a register of its configuration by writing
 * the physical address of a request to 0x004ffff8, an address its code holds
 * rather than one the device tree gives. Virtualization.framework's machine
 * answers the request. This machine leaves it unanswered, as an address with
 * no device is under HVF, and the driver goes on without the register; under
 * TCG the write would be an external abort.
 */
static void create_dma_config(VMAppleMachineState *vms)
{
    create_unimplemented_device("vmapple.dma-config",
                                vms->memmap[VMAPPLE_DMA_CONFIG].base,
                                vms->memmap[VMAPPLE_DMA_CONFIG].size);
}

static void create_pvpanic(VMAppleMachineState *vms, MemoryRegion *mem)
{
    SysBusDevice *pvpanic;

    vms->pvpanic = qdev_new(TYPE_PVPANIC_MMIO_DEVICE);
    pvpanic = SYS_BUS_DEVICE(vms->pvpanic);
    sysbus_mmio_map(pvpanic, 0, vms->memmap[VMAPPLE_PVPANIC].base);

    sysbus_realize_and_unref(pvpanic, &error_fatal);
}

static bool create_cfg(VMAppleMachineState *vms, MemoryRegion *mem,
                       Error **errp)
{
    ERRP_GUARD();
    SysBusDevice *cfg;
    MachineState *machine = MACHINE(vms);
    uint32_t rnd = 1;

    vms->cfg = qdev_new(TYPE_VMAPPLE_CFG);
    cfg = SYS_BUS_DEVICE(vms->cfg);
    sysbus_mmio_map(cfg, 0, vms->memmap[VMAPPLE_CONFIG].base);

    qemu_guest_getrandom_nofail(&rnd, sizeof(rnd));

    qdev_prop_set_uint32(vms->cfg, "nr-cpus", machine->smp.cpus);
    qdev_prop_set_uint64(vms->cfg, "ecid", vms->uuid);
    qdev_prop_set_uint64(vms->cfg, "ram-size", machine->ram_size);
    qdev_prop_set_uint32(vms->cfg, "rnd", rnd);

    if (!sysbus_realize_and_unref(cfg, errp)) {
        error_prepend(errp, "Error creating vmapple cfg device: ");
        return false;
    }

    return true;
}

static void create_aes(VMAppleMachineState *vms, MemoryRegion *mem)
{
    int irq = vms->irqmap[VMAPPLE_AES_1];
    SysBusDevice *aes;

    aes = SYS_BUS_DEVICE(qdev_new(TYPE_APPLE_AES));
    sysbus_mmio_map(aes, 0, vms->memmap[VMAPPLE_AES_1].base);
    sysbus_mmio_map(aes, 1, vms->memmap[VMAPPLE_AES_2].base);
    sysbus_connect_irq(aes, 0, qdev_get_gpio_in(vms->gic, irq));
    sysbus_realize_and_unref(aes, &error_fatal);
}

static int arm_gic_ppi_index(int cpu_nr, int ppi_index)
{
    return NUM_IRQS + cpu_nr * GIC_INTERNAL + ppi_index;
}

static void create_gic(VMAppleMachineState *vms, MemoryRegion *mem)
{
    MachineState *ms = MACHINE(vms);
    /* We create a standalone GIC */
    SysBusDevice *gicbusdev;
    QList *redist_region_count;
    int i;
    unsigned int smp_cpus = ms->smp.cpus;

    vms->gic = qdev_new(gicv3_class_name());
    qdev_prop_set_uint32(vms->gic, "revision", 3);
    qdev_prop_set_uint32(vms->gic, "num-cpu", smp_cpus);
    /*
     * Note that the num-irq property counts both internal and external
     * interrupts; there are always 32 of the former (mandated by GIC spec).
     */
    qdev_prop_set_uint32(vms->gic, "num-irq", NUM_IRQS + 32);

    uint32_t redist0_capacity =
                vms->memmap[VMAPPLE_GIC_REDIST].size / GICV3_REDIST_SIZE;
    uint32_t redist0_count = MIN(smp_cpus, redist0_capacity);

    redist_region_count = qlist_new();
    qlist_append_int(redist_region_count, redist0_count);
    qdev_prop_set_array(vms->gic, "redist-region-count", redist_region_count);

    gicbusdev = SYS_BUS_DEVICE(vms->gic);
    sysbus_realize_and_unref(gicbusdev, &error_fatal);
    sysbus_mmio_map(gicbusdev, 0, vms->memmap[VMAPPLE_GIC_DIST].base);
    sysbus_mmio_map(gicbusdev, 1, vms->memmap[VMAPPLE_GIC_REDIST].base);

    /*
     * Wire the outputs from each CPU's generic timer and the GICv3
     * maintenance interrupt signal to the appropriate GIC PPI inputs,
     * and the GIC's IRQ/FIQ/VIRQ/VFIQ interrupt outputs to the CPU's inputs.
     */
    for (i = 0; i < smp_cpus; i++) {
        DeviceState *cpudev = DEVICE(qemu_get_cpu(i));

        /* Map the virt timer to PPI 27 */
        qdev_connect_gpio_out(cpudev, GTIMER_VIRT,
                              qdev_get_gpio_in(vms->gic,
                                               arm_gic_ppi_index(i, 27)));

        /* Map the GIC IRQ and FIQ lines to CPU */
        sysbus_connect_irq(gicbusdev, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbusdev, i + smp_cpus,
                           qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
    }
}

#define NUM_GICV2M_SPIS       128

static void create_gicv2m(VMAppleMachineState *vms)
{
    int i;
    int irq = vms->irqmap[VMAPPLE_GICV2M];
    DeviceState *dev;

    dev = qdev_new("arm-gicv2m");
    qdev_prop_set_uint32(dev, "base-spi", irq);
    qdev_prop_set_uint32(dev, "num-spi", NUM_GICV2M_SPIS);
    qdev_prop_set_uint32(dev, "macos-compat", 1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, vms->memmap[VMAPPLE_GICV2M].base);

    for (i = 0; i < NUM_GICV2M_SPIS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), i,
                           qdev_get_gpio_in(vms->gic, irq + i));
    }
}

static void create_uart(const VMAppleMachineState *vms, int uart,
                        MemoryRegion *mem, Chardev *chr)
{
    hwaddr base = vms->memmap[uart].base;
    int irq = vms->irqmap[uart];
    DeviceState *dev = qdev_new(TYPE_PL011);
    SysBusDevice *s = SYS_BUS_DEVICE(dev);

    qdev_prop_set_chr(dev, "chardev", chr);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(mem, base,
                                sysbus_mmio_get_region(s, 0));
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(vms->gic, irq));
}

static void create_rtc(const VMAppleMachineState *vms)
{
    hwaddr base = vms->memmap[VMAPPLE_RTC].base;
    int irq = vms->irqmap[VMAPPLE_RTC];

    sysbus_create_simple("pl031", base, qdev_get_gpio_in(vms->gic, irq));
    /*
     * macOS keeps its clock's offset to calendar time only with the second
     * clock, avp-rtc in its device tree, so the guest needs it to keep time
     * from one boot to the next.
     */
    sysbus_create_simple(TYPE_VMAPPLE_RTC, vms->memmap[VMAPPLE_AVP_RTC].base,
                         NULL);
}

static DeviceState *gpio_key_dev;
static void vmapple_powerdown_req(Notifier *n, void *opaque)
{
    /* use gpio Pin 3 for power button event */
    qemu_set_irq(qdev_get_gpio_in(gpio_key_dev, 0), 1);
}

static void create_gpio_devices(const VMAppleMachineState *vms, int gpio,
                                MemoryRegion *mem)
{
    DeviceState *pl061_dev;
    hwaddr base = vms->memmap[gpio].base;
    int irq = vms->irqmap[gpio];
    SysBusDevice *s;

    pl061_dev = qdev_new("pl061");
    /* Pull lines down to 0 if not driven by the PL061 */
    qdev_prop_set_uint8(pl061_dev, "pullups", 0);
    qdev_prop_set_uint8(pl061_dev, "pulldowns", 0xff);
    s = SYS_BUS_DEVICE(pl061_dev);
    sysbus_realize_and_unref(s, &error_fatal);
    memory_region_add_subregion(mem, base, sysbus_mmio_get_region(s, 0));
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(vms->gic, irq));
    gpio_key_dev = sysbus_create_simple("gpio-key", -1,
                                        qdev_get_gpio_in(pl061_dev, 3));
}

static void vmapple_firmware_init(VMAppleMachineState *vms,
                                  MemoryRegion *sysmem)
{
    hwaddr size = vms->memmap[VMAPPLE_FIRMWARE].size;
    hwaddr base = vms->memmap[VMAPPLE_FIRMWARE].base;
    const char *bios_name;
    int image_size;
    char *fname;

    bios_name = MACHINE(vms)->firmware;
    if (!bios_name) {
        error_report("No firmware specified");
        exit(1);
    }

    fname = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios_name);
    if (!fname) {
        error_report("Could not find ROM image '%s'", bios_name);
        exit(1);
    }

    memory_region_init_ram(&vms->fw_mr, NULL, "firmware", size, &error_fatal);
    image_size = load_image_mr(fname, &vms->fw_mr);

    g_free(fname);
    if (image_size < 0) {
        error_report("Could not load ROM image '%s'", bios_name);
        exit(1);
    }

    memory_region_add_subregion(get_system_memory(), base, &vms->fw_mr);
}

static void create_pcie(VMAppleMachineState *vms)
{
    hwaddr base_mmio = vms->memmap[VMAPPLE_PCIE_MMIO].base;
    hwaddr size_mmio = vms->memmap[VMAPPLE_PCIE_MMIO].size;
    hwaddr base_ecam = vms->memmap[VMAPPLE_PCIE_ECAM].base;
    hwaddr size_ecam = vms->memmap[VMAPPLE_PCIE_ECAM].size;
    int irq = vms->irqmap[VMAPPLE_PCIE];
    MemoryRegion *mmio_alias;
    MemoryRegion *mmio_reg;
    MemoryRegion *ecam_reg;
    DeviceState *dev;
    int i;
    PCIHostState *pci;
    DeviceState *usb_controller;
    USBBus *usb_bus;

    dev = qdev_new(TYPE_GPEX_HOST);
    qdev_prop_set_uint32(dev, "num-irqs", GPEX_NUM_IRQS);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    /* Map only the first size_ecam bytes of ECAM space */
    ecam_reg = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0);
    memory_region_init_alias(&vms->ecam_alias, OBJECT(dev), "pcie-ecam",
                             ecam_reg, 0, size_ecam);
    memory_region_add_subregion(get_system_memory(), base_ecam,
                                &vms->ecam_alias);

    /*
     * Map the MMIO window from [0x50000000-0xffffffff] in PCI space into
     * system address space at [0x50000000-0xffffffff].
     */
    mmio_alias = g_new0(MemoryRegion, 1);
    mmio_reg = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 1);
    memory_region_init_alias(mmio_alias, OBJECT(dev), "pcie-mmio",
                             mmio_reg, base_mmio, size_mmio);
    memory_region_add_subregion(get_system_memory(), base_mmio, mmio_alias);

    for (i = 0; i < GPEX_NUM_IRQS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), i,
                           qdev_get_gpio_in(vms->gic, irq + i));
        gpex_set_irq_num(GPEX_HOST(dev), i, irq + i);
    }

    pci = PCI_HOST_BRIDGE(dev);
    vms->bus = pci->bus;
    g_assert(vms->bus);

    while ((dev = qemu_create_nic_device("virtio-net-pci", true, NULL))) {
        qdev_realize_and_unref(dev, BUS(vms->bus), &error_fatal);
    }

    if (defaults_enabled()) {
        usb_controller = qdev_new(TYPE_QEMU_XHCI);
        qdev_realize_and_unref(usb_controller, BUS(pci->bus), &error_fatal);

        usb_bus = USB_BUS(object_resolve_type_unambiguous(TYPE_USB_BUS,
                                                          &error_fatal));
        usb_create_simple(usb_bus, "usb-kbd");
        /* The user names the tablet, which may not realize on its own. */
        usb_realize_and_unref(USB_DEVICE(qdev_new(vms->tablet)), usb_bus,
                              &error_fatal);
    }
}

static void vmapple_reset(void *opaque)
{
    VMAppleMachineState *vms = opaque;
    hwaddr base = vms->memmap[VMAPPLE_FIRMWARE].base;

    cpu_set_pc(first_cpu, base);
}

/*
 * The room past RAM that a device may map memory into once the guest runs,
 * reims-graphics-pci's Shared pool: from the end of RAM, rounded up to 1 GiB,
 * to the end of the guest's physical addresses, in whole GiB. The machine
 * places nothing past RAM, and the firmware tells macOS of RAM alone. The
 * bits are the CPU's PARange, at most VMAPPLE_PHYS_BITS, which macOS's
 * kernel maps; under HVF that is the VM's IPA size
 * (vmapple_get_physical_address_range), and under KVM it is at most the
 * VM's, KVM's maximum (the machine asks KVM for no other size).
 */
static void vmapple_pool_room(VMAppleMachineState *vms, MachineState *machine)
{
    hwaddr base = ROUND_UP(vms->memmap[VMAPPLE_MEM].base + machine->ram_size,
                           GiB);
    unsigned int bits = MIN(VMAPPLE_PHYS_BITS, arm_pamax(ARM_CPU(first_cpu)));
    uint64_t end;
    bool fixed_ipa;

    if (kvm_enabled()) {
        bits = MIN(bits, kvm_arm_get_max_vm_ipa_size(machine, &fixed_ipa));
    }
    end = 1ULL << bits;
    vms->pool_room_base = base;
    vms->pool_room_size = end > base ? QEMU_ALIGN_DOWN(end - base, GiB) : 0;
}

static void mach_vmapple_init(MachineState *machine)
{
    VMAppleMachineState *vms = VMAPPLE_MACHINE(machine);
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    const CPUArchIdList *possible_cpus;
    MemoryRegion *sysmem = get_system_memory();
    int n;
    unsigned int smp_cpus = machine->smp.cpus;
    unsigned int max_cpus = machine->smp.max_cpus;

    vms->memmap = memmap;
    machine->usb = true;

    possible_cpus = mc->possible_cpu_arch_ids(machine);
    assert(possible_cpus->len == max_cpus);

    /*
     * Under KVM, PSCI is the host kernel's, and the CPUs it powers on start
     * on the pointer authentication keys KVM resets them to, not the boot
     * CPU's, so cpu-on-copies-pauth-keys (below) would never apply. Have
     * KVM pass CPU_ON to QEMU, which starts CPUs with it.
     */
    if (kvm_enabled() && smp_cpus > 1) {
        kvm_arm_forward_psci_cpu_on(&error_fatal);
    }

    /*
     * macOS's pointer authentication calls, SMCCC 0xC1000000 to 0xC10000FF
     * (see cpu-on-copies-pauth-keys below): HVF and TCG answer them
     * NOT_SUPPORTED in x0 and change no other register, and macOS takes
     * x1 to x3 of some of them as they are. KVM's answer zeroes x1 to x3,
     * so answer them in QEMU as the others do.
     */
    if (kvm_enabled()) {
        kvm_arm_forward_smccc_range(0xc1000000, 0x100, &error_fatal);
    }
    for (n = 0; n < possible_cpus->len; n++) {
        Object *cpu;
        CPUState *cs;

        if (n >= smp_cpus) {
            break;
        }

        cpu = object_new(possible_cpus->cpus[n].type);
        object_property_set_int(cpu, "mp-affinity",
                                possible_cpus->cpus[n].arch_id, &error_fatal);

        cs = CPU(cpu);
        cs->cpu_index = n;

        numa_cpu_pre_plug(&possible_cpus->cpus[cs->cpu_index], DEVICE(cpu),
                          &error_fatal);

        if (object_property_find(cpu, "has_el3")) {
            object_property_set_bool(cpu, "has_el3", false, &error_fatal);
        }
        if (object_property_find(cpu, "has_el2")) {
            object_property_set_bool(cpu, "has_el2", false, &error_fatal);
        }
        object_property_set_int(cpu, "psci-conduit", QEMU_PSCI_CONDUIT_HVC,
                                &error_fatal);

        /*
         * Under KVM: vmapple does not initialize KVM's PMU, and KVM will
         * not run a vCPU that has one uninitialized; and macOS's ApplePSCI
         * accepts PSCI 1.1, which HVF reports, but not the 1.3 that
         * current kernels give by default.
         */
        if (kvm_enabled()) {
            if (object_property_find(cpu, "pmu")) {
                object_property_set_bool(cpu, "pmu", false, &error_fatal);
            }
            object_property_set_str(cpu, "kvm-psci-version", "1.1",
                                    &error_fatal);
        }

        /*
         * Run TCG's counter at 24 MHz, the frequency of Apple silicon's
         * system counter, which HVF passes through to the guest. The device
         * tree's timebase must match it: Ambrosia before 0.1.4 always gives
         * 24 MHz, and later ones give the counter's own frequency.
         */
        if (tcg_enabled()) {
            object_property_set_uint(cpu, "cntfrq", 24 * 1000 * 1000,
                                     &error_fatal);
        }

        /*
         * macOS asks the hypervisor to program its pointer authentication
         * keys, through the paravirtualized calls SMCCC 0xC1000000 to
         * 0xC1000006. Hypervisor.framework answers them itself, without an
         * exit to QEMU, and under TCG QEMU's PSCI code answers them; both
         * answer that they are not supported, and program no key: the
         * guest runs on the keys each CPU holds, which all CPUs must share.
         * Ambrosia 0.1.4 and later has each CPU set the boot CPU's keys at
         * the kernel's reset vector. Older firmware sets them on the boot
         * CPU only and needs cpu-on-copies-pauth-keys=on, which starts each
         * CPU the guest powers on with the keys of the CPU that powers it
         * on. KVM keeps the copy: no boot under KVM has run without it.
         */
        if (kvm_enabled()) {
            object_property_set_bool(cpu, "cpu-on-copies-pauth-keys", true,
                                     &error_fatal);
        }

        /* Secondary CPUs start in PSCI powered-down state */
        if (n > 0) {
            object_property_set_bool(cpu, "start-powered-off", true,
                                     &error_fatal);
        }

        object_property_set_link(cpu, "memory", OBJECT(sysmem), &error_abort);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        object_unref(cpu);
    }

    memory_region_add_subregion(sysmem, vms->memmap[VMAPPLE_MEM].base,
                                machine->ram);
    vmapple_pool_room(vms, machine);

    create_gic(vms, sysmem);
    create_gicv2m(vms);
    create_bdif(vms, sysmem);
    create_pvpanic(vms, sysmem);
    create_aes(vms, sysmem);
    create_uart(vms, VMAPPLE_UART, sysmem, serial_hd(0));
    create_rtc(vms);
    create_pcie(vms);

    create_gpio_devices(vms, VMAPPLE_GPIO, sysmem);

    vmapple_firmware_init(vms, sysmem);
    create_cfg(vms, sysmem, &error_fatal);
    create_dma_config(vms);

    /* connect powerdown request */
    vms->powerdown_notifier.notify = vmapple_powerdown_req;
    qemu_register_powerdown_notifier(&vms->powerdown_notifier);

    vms->bootinfo.ram_size = machine->ram_size;
    vms->bootinfo.board_id = -1;
    vms->bootinfo.loader_start = vms->memmap[VMAPPLE_MEM].base;
    vms->bootinfo.skip_dtb_autoload = true;
    vms->bootinfo.firmware_loaded = true;
    arm_load_kernel(ARM_CPU(first_cpu), machine, &vms->bootinfo);

    qemu_register_reset(vmapple_reset, vms);
}

static CpuInstanceProperties
vmapple_cpu_index_to_props(MachineState *ms, unsigned cpu_index)
{
    MachineClass *mc = MACHINE_GET_CLASS(ms);
    const CPUArchIdList *possible_cpus = mc->possible_cpu_arch_ids(ms);

    assert(cpu_index < possible_cpus->len);
    return possible_cpus->cpus[cpu_index].props;
}


static int64_t vmapple_get_default_cpu_node_id(const MachineState *ms, int idx)
{
    return idx % ms->numa_state->num_nodes;
}

static const CPUArchIdList *vmapple_possible_cpu_arch_ids(MachineState *ms)
{
    int n;
    unsigned int max_cpus = ms->smp.max_cpus;

    if (ms->possible_cpus) {
        assert(ms->possible_cpus->len == max_cpus);
        return ms->possible_cpus;
    }

    ms->possible_cpus = g_malloc0(sizeof(CPUArchIdList) +
                                  sizeof(CPUArchId) * max_cpus);
    ms->possible_cpus->len = max_cpus;
    for (n = 0; n < ms->possible_cpus->len; n++) {
        ms->possible_cpus->cpus[n].type = ms->cpu_type;
        ms->possible_cpus->cpus[n].arch_id =
            arm_build_mp_affinity(n, GICV3_TARGETLIST_BITS);
        ms->possible_cpus->cpus[n].props.has_thread_id = true;
        ms->possible_cpus->cpus[n].props.thread_id = n;
    }
    return ms->possible_cpus;
}

/*
 * The guest's physical address bits under HVF: VMAPPLE_PHYS_BITS, or the
 * most the hypervisor gives where that is fewer. HVF's default is 36 bits,
 * 64 GiB, which RAM from 4 GiB fills quickly; macOS's kernel maps physical
 * addresses of up to 40 bits (its TCR_EL1.IPS), so the guest reaches all of
 * a 40-bit space. HVF gives the guest the size chosen as its
 * ID_AA64MMFR0_EL1.PARange. Fails, as virt's does, where RAM ends past the
 * bits the hypervisor gives.
 */
static int vmapple_get_physical_address_range(MachineState *ms,
                                              int default_ipa_size,
                                              int max_ipa_size)
{
    hwaddr ram_end = memmap[VMAPPLE_MEM].base + ms->ram_size;
    int bits = MIN(VMAPPLE_PHYS_BITS, max_ipa_size);

    if (ram_end > 1ULL << bits) {
        error_report("vmapple: RAM ending at 0x%" HWADDR_PRIx " needs more "
                     "than the %d bits of guest physical address the "
                     "hypervisor gives", ram_end, bits);
        return -1;
    }
    return bits;
}

static bool vmapple_get_vgic_bases(const MachineState *ms,
                                   uint64_t *dist_base, uint64_t *redist_base)
{
    *dist_base = memmap[VMAPPLE_GIC_DIST].base;
    *redist_base = memmap[VMAPPLE_GIC_REDIST].base;
    return true;
}

static GlobalProperty vmapple_compat_defaults[] = {
    { TYPE_VIRTIO_PCI, "disable-legacy", "on" },
    /*
     * macOS XHCI driver attempts to schedule events onto even rings 1 & 2
     * even when (as here) there is no MSI(-X) support. Disabling interrupter
     * mapping in the XHCI controller works around the problem.
     */
    { TYPE_XHCI_PCI, "conditional-intr-mapping", "on" },
    /*
     * macOS 27's virtio PCI transport never starts a device whose
     * capabilities are linked from high offsets to low.
     */
    { "virtio-net-pci-base", "x-ascending-capabilities", "on" },
    { "virtio-sound-pci", "x-ascending-capabilities", "on" },
    /*
     * macOS's virtio-net driver can miss the completion of its first control
     * command, which QEMU gives before the driver waits for it, and the
     * interface then never comes up. Offer no control queue, nor the
     * features that need one. The device stays promiscuous, as it resets,
     * and passes the guest every frame its backend delivers.
     */
    { TYPE_VIRTIO_NET, "ctrl_vq", "off" },
    { TYPE_VIRTIO_NET, "ctrl_rx", "off" },
    { TYPE_VIRTIO_NET, "ctrl_rx_extra", "off" },
    { TYPE_VIRTIO_NET, "ctrl_vlan", "off" },
    { TYPE_VIRTIO_NET, "ctrl_mac_addr", "off" },
    { TYPE_VIRTIO_NET, "ctrl_guest_offloads", "off" },
    { TYPE_VIRTIO_NET, "guest_announce", "off" },
    /*
     * Under TCG, the max CPU offers SME with streaming vectors of up to 2048
     * bits. macOS 14 sizes a zone for each thread's SME state from the
     * longest, and panics as it starts because that zone's element is too
     * large. Offer no SME, as an M1 to M3 under HVF gives none. Under HVF
     * the CPU gets its "sme" property only as its vCPU starts, after this
     * default would apply, so the default is optional and HVF's CPU keeps
     * what the host gives.
     */
    { ARM_CPU_TYPE_NAME("max"), "sme", "off", .optional = true },
    /*
     * Under KVM, a stopped VM's counter runs on, as under HVF: macOS counts
     * its wall clock by it, and sets it from no other clock for minutes, so it
     * would stay behind by the stop. Other accelerators' CPUs have no such
     * property.
     */
    { TYPE_ARM_CPU, "kvm-no-adjvtime", "on", .optional = true },
};

static char *vmapple_get_tablet(Object *obj, Error **errp)
{
    VMAppleMachineState *vms = VMAPPLE_MACHINE(obj);

    return g_strdup(vms->tablet);
}

static void vmapple_set_tablet(Object *obj, const char *value, Error **errp)
{
    VMAppleMachineState *vms = VMAPPLE_MACHINE(obj);
    ObjectClass *oc = object_class_by_name(value);

    if (!oc || object_class_is_abstract(oc) ||
        !object_class_dynamic_cast(oc, TYPE_USB_DEVICE)) {
        error_setg(errp, "tablet: '%s' is not a USB device", value);
        return;
    }
    g_free(vms->tablet);
    vms->tablet = g_strdup(value);
}

static void vmapple_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->init = mach_vmapple_init;
    mc->max_cpus = 32;
    mc->block_default_type = IF_VIRTIO;
    mc->no_cdrom = 1;
    mc->pci_allow_0_address = true;
    mc->minimum_page_bits = 12;
    mc->possible_cpu_arch_ids = vmapple_possible_cpu_arch_ids;
    mc->cpu_index_to_instance_props = vmapple_cpu_index_to_props;
    /* Under HVF, max is the host CPU. */
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("max");
    mc->get_default_cpu_node_id = vmapple_get_default_cpu_node_id;
    mc->get_vgic_bases = vmapple_get_vgic_bases;
    mc->get_physical_address_range = vmapple_get_physical_address_range;
    mc->default_ram_id = "mach-vmapple.ram";
    mc->desc = "Apple aarch64 Virtual Machine";

    compat_props_add(mc->compat_props, vmapple_compat_defaults,
                     G_N_ELEMENTS(vmapple_compat_defaults));

    object_class_property_add_str(oc, "tablet", vmapple_get_tablet,
                                  vmapple_set_tablet);
    object_class_property_set_description(oc, "tablet",
                                          "The USB pointing device: "
                                          "usb-vmapple-tablet (default), "
                                          "or another USB device such as "
                                          "usb-tablet");
}

static void vmapple_instance_init(Object *obj)
{
    VMAppleMachineState *vms = VMAPPLE_MACHINE(obj);

    vms->irqmap = irqmap;
    /*
     * macOS drives Virtualization.framework's USB tablet with its own
     * driver, which takes smooth scrolling.
     */
    vms->tablet = g_strdup("usb-vmapple-tablet");

    object_property_add_uint64_ptr(obj, "uuid", &vms->uuid,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "uuid", "Machine UUID (SDOM)");
    object_property_add_uint64_ptr(obj, "x-pool-room-base",
                                   &vms->pool_room_base, OBJ_PROP_FLAG_READ);
    object_property_set_description(obj, "x-pool-room-base",
                                    "Where the room past RAM for a device's "
                                    "pool starts (read-only)");
    object_property_add_uint64_ptr(obj, "x-pool-room-size",
                                   &vms->pool_room_size, OBJ_PROP_FLAG_READ);
    object_property_set_description(obj, "x-pool-room-size",
                                    "The size of the room past RAM for a "
                                    "device's pool, 0 for none (read-only)");
}

static void vmapple_instance_finalize(Object *obj)
{
    VMAppleMachineState *vms = VMAPPLE_MACHINE(obj);

    g_free(vms->tablet);
}

static const TypeInfo vmapple_machine_info = {
    .name          = TYPE_VMAPPLE_MACHINE,
    .parent        = TYPE_MACHINE,
    .instance_size = sizeof(VMAppleMachineState),
    .class_init    = vmapple_machine_class_init,
    .instance_init = vmapple_instance_init,
    .instance_finalize = vmapple_instance_finalize,
};

static void machvmapple_machine_init(void)
{
    type_register_static(&vmapple_machine_info);
}
type_init(machvmapple_machine_init);

