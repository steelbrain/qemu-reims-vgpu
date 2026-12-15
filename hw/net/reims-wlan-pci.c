/*
 * QEMU reims-wlan device: reims-vgpu's Wi-Fi chip model
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A PCIe Wi-Fi chip of the full-MAC kind, which the guest's own Wi-Fi
 * driver attaches to, downloads its firmware into and drives over message
 * rings. Its host side is reims-vgpu's Wi-Fi device (rvg_wireless_device_*,
 * reims_vgpu.h), which answers as the chip's firmware side; this file is its
 * transport:
 *
 *  - BAR 0: the chip's registers, RVG_WIRELESS_REGISTERS_SIZE bytes, 64-bit
 *    and not prefetchable. Every access, of 1 to 8 bytes, goes to the
 *    library on the vCPU.
 *  - BAR 2: the chip's RAM, RVG_WIRELESS_MEMORY_SIZE bytes, likewise: the
 *    guest's driver downloads its firmware there, which the library counts
 *    and drops, and reads the firmware's shared structure from there.
 *  - PCI config: the two registers the driver writes its register windows'
 *    bases into, RVG_WIRELESS_CONFIG_WINDOW_A and _B, are writable, and every
 *    guest write at 0x40 and up goes on to the library. The capabilities sit
 *    clear of them: power management at 0x48, MSI at 0x58 and, on a PCIe
 *    bus, the PCIe capability at 0xac, an endpoint's (an integrated
 *    endpoint's on the root complex), the list running 0xac, 0x58, 0x48. Its
 *    link is QEMU's for an endpoint, x1 at 2.5 GT/s with L0s, the model's
 *    choice. On a conventional bus the device is a PCI device, with no PCIe
 *    capability.
 *  - The library's callbacks run on the vCPU, inside those calls, under the
 *    BQL: its DMA through pci_dma_read and pci_dma_write, which honour the
 *    guest's bus mastering, and its interrupt as an MSI at each rise where
 *    the guest enabled MSI, else INTx at its level.
 *  - Once a minute, and at each write of x-write-counts (qom-set, before a
 *    harness stops the VM), the library logs its counts: every request the
 *    guest's driver made of the firmware side, by name and count.
 *
 * Its ACPI node, which QEMU builds for a device on a PCI bus under its bus's
 * node, is named ARPT, a part of the chip's identity as its PCI IDs are, in
 * place of QEMU's S<devfn>. Beside _ADR it holds a PCI_Config region over the
 * config registers RVG_WIRELESS_CONFIG_METHOD_*, and it defines, in its
 * parent's scope (^NAME: the node of the port the chip sits behind), the
 * methods a guest's driver looks up on that port (reims_wlan_acpi_methods).
 * Each is a stub that reports its call to the library through the region:
 * the argument count, the arguments, the value it returns if it returns one,
 * then the method's name, whose write the library counts by name, arguments
 * and returned value. A stub that echoes returns its argument; a stub does
 * nothing else. Those registers keep none of the writes, which QEMU passes on
 * all the same: a read of them returns 0, before a call and after it.
 *
 * The node's name is fixed, so a bus holds one such device: realize refuses
 * a second on the same bus, whose node would take the same name in the same
 * scope. Devices on different buses (behind different ports) each have
 * their own.
 *
 * The chip's identity, its PCI device ID, subsystem, chip number and
 * revision, comes from the x- properties, of which x-device-id and x-chip-id
 * have no default: realize refuses without them. The MAC is the mac
 * property's, a unicast one (realize refuses a group address, bit 0 of its
 * first byte set). Where it is unset (all zeros), it is QEMU's default for a
 * NIC, 52:54:00:12:34:NN with NN the next of QEMU's free NIC numbers, as
 * qemu_macaddr_default_if_unset gives every NIC with no mac. The device is
 * not migratable.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qom/object.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "net/eth.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/pci/pcie.h"
#include "hw/acpi/acpi_aml_interface.h"
#include <reims_vgpu.h>

#define TYPE_REIMS_WLAN_PCI "reims-wlan-pci"
OBJECT_DECLARE_SIMPLE_TYPE(ReimsWlanPCIState, REIMS_WLAN_PCI)

/* Where the capabilities sit, clear of the window registers. */
#define REIMS_WLAN_PM_OFFSET 0x48
#define REIMS_WLAN_MSI_OFFSET 0x58
#define REIMS_WLAN_EXP_OFFSET 0xac

/* The name of the device's ACPI node (AcpiDevAmlIfClass's dev_aml_name). */
#define REIMS_WLAN_ACPI_NAME "ARPT"

/*
 * A method of the port's node: its name, its argument count, and whether it
 * returns its argument (the guest's driver reads back what it set).
 */
typedef struct ReimsWlanAcpiMethod {
    const char *name;
    int args;
    bool echo;
} ReimsWlanAcpiMethod;

/* The methods defined on the port's node: stubs that report their calls. */
static const ReimsWlanAcpiMethod reims_wlan_acpi_methods[] = {
    { "DPWR", 1, true },
    { "DISO", 1, true },
    { "DWAK", 0, false },
};

/* How often the library logs its counts. */
#define REIMS_WLAN_COUNTS_MS (60 * 1000)

/* The chip's internal bus address both windows start at. */
#define REIMS_WLAN_WINDOW_RESET 0x18000000u

struct ReimsWlanPCIState {
    PCIDevice parent_obj;

    MemoryRegion registers;
    MemoryRegion memory;
    RvgWirelessDevice *device;
    QEMUTimer *counts;
    /* The interrupt's level as the library last set it. */
    bool asserted;

    uint32_t device_id;
    uint32_t chip_id;
    uint32_t chip_rev;
    uint32_t subsystem_vendor_id;
    uint32_t subsystem_id;
    MACAddr mac;
};

static uint64_t reims_wlan_read(ReimsWlanPCIState *s, uint32_t bar,
                                hwaddr addr, unsigned size)
{
    return rvg_wireless_device_mmio_read(s->device, bar, addr, size);
}

static void reims_wlan_write(ReimsWlanPCIState *s, uint32_t bar, hwaddr addr,
                             uint64_t value, unsigned size)
{
    rvg_wireless_device_mmio_write(s->device, bar, addr, value, size);
}

static uint64_t reims_wlan_registers_read(void *opaque, hwaddr addr,
                                          unsigned size)
{
    return reims_wlan_read(opaque, RVG_WIRELESS_PCI_BAR_REGISTERS, addr, size);
}

static void reims_wlan_registers_write(void *opaque, hwaddr addr,
                                       uint64_t value, unsigned size)
{
    reims_wlan_write(opaque, RVG_WIRELESS_PCI_BAR_REGISTERS, addr, value,
                     size);
}

static uint64_t reims_wlan_memory_read(void *opaque, hwaddr addr,
                                       unsigned size)
{
    return reims_wlan_read(opaque, RVG_WIRELESS_PCI_BAR_MEMORY, addr, size);
}

static void reims_wlan_memory_write(void *opaque, hwaddr addr, uint64_t value,
                                    unsigned size)
{
    reims_wlan_write(opaque, RVG_WIRELESS_PCI_BAR_MEMORY, addr, value, size);
}

static const MemoryRegionOps reims_wlan_registers_ops = {
    .read = reims_wlan_registers_read,
    .write = reims_wlan_registers_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

static const MemoryRegionOps reims_wlan_memory_ops = {
    .read = reims_wlan_memory_read,
    .write = reims_wlan_memory_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

/* The library's DMA: the guest's memory as the device sees it. */
static bool reims_wlan_dma_read(void *ctx, uint64_t address, uint8_t *buf,
                                size_t len)
{
    return pci_dma_read(PCI_DEVICE(ctx), address, buf, len) == MEMTX_OK;
}

static bool reims_wlan_dma_write(void *ctx, uint64_t address,
                                 const uint8_t *data, size_t len)
{
    return pci_dma_write(PCI_DEVICE(ctx), address, data, len) == MEMTX_OK;
}

/*
 * The interrupt's level: an MSI at each rise where the guest enabled MSI,
 * else INTx at the level. The level is kept, for the guest's turning MSI off
 * (reims_wlan_pci_write_config).
 */
static void reims_wlan_set_interrupt(void *ctx, bool asserted)
{
    ReimsWlanPCIState *s = ctx;
    PCIDevice *dev = PCI_DEVICE(s);

    s->asserted = asserted;
    if (msi_enabled(dev)) {
        if (asserted) {
            msi_notify(dev, 0);
        }
    } else {
        pci_set_irq(dev, asserted);
    }
}

static void reims_wlan_counts(void *opaque)
{
    ReimsWlanPCIState *s = opaque;

    rvg_wireless_device_write_counts(s->device);
    timer_mod(s->counts,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + REIMS_WLAN_COUNTS_MS);
}

static void reims_wlan_write_counts_set(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    ReimsWlanPCIState *s = REIMS_WLAN_PCI(obj);
    bool value;

    if (!visit_type_bool(v, name, &value, errp)) {
        return;
    }
    if (value && s->device) {
        rvg_wireless_device_write_counts(s->device);
    }
}

/*
 * A config write. The interrupt's level follows the guest's MSI enable both
 * ways: turning MSI on lowers INTx (msi_write_config), and turning it off
 * while the interrupt is asserted raises INTx, as the chip's condition still
 * stands and INTx is how it signals once MSI is off.
 */
static void reims_wlan_pci_write_config(PCIDevice *dev, uint32_t addr,
                                        uint32_t value, int len)
{
    ReimsWlanPCIState *s = REIMS_WLAN_PCI(dev);
    bool msi_was = msi_enabled(dev);

    pci_default_write_config(dev, addr, value, len);
    if (msi_was && !msi_enabled(dev) && s->asserted) {
        pci_set_irq(dev, 1);
    }
    if (addr >= PCI_CONFIG_HEADER_SIZE && s->device) {
        rvg_wireless_device_config_write(s->device, addr, value, len);
    }
}

/* Counts, in *opaque, the devices of this type on a bus. */
static void reims_wlan_pci_count_on_bus(PCIBus *bus, PCIDevice *d,
                                         void *opaque)
{
    if (object_dynamic_cast(OBJECT(d), TYPE_REIMS_WLAN_PCI)) {
        (*(int *)opaque)++;
    }
}

/* Whether another reims-wlan-pci sits on dev's bus (dev is on it already). */
static bool reims_wlan_pci_bus_has_another(PCIDevice *dev)
{
    int n = 0;

    pci_for_each_device_under_bus(pci_get_bus(dev), reims_wlan_pci_count_on_bus,
                                  &n);
    return n > 1;
}

static void reims_wlan_pci_realize(PCIDevice *dev, Error **errp)
{
    ReimsWlanPCIState *s = REIMS_WLAN_PCI(dev);
    uint8_t *config = dev->config;
    RvgStatus status;

    if (reims_wlan_pci_bus_has_another(dev)) {
        error_setg(errp, "%s: a second one on bus %s: its ACPI node, %s, "
                   "would be named twice in the bus's scope",
                   TYPE_REIMS_WLAN_PCI, BUS(pci_get_bus(dev))->name,
                   REIMS_WLAN_ACPI_NAME);
        return;
    }
    if (!s->device_id || !s->chip_id) {
        error_setg(errp, "%s: x-device-id and x-chip-id are required: the "
                   "chip's identity has no default", TYPE_REIMS_WLAN_PCI);
        return;
    }
    if (s->device_id > 0xffff || s->chip_id > 0xffff || s->chip_rev > 15 ||
        s->subsystem_vendor_id > 0xffff || s->subsystem_id > 0xffff) {
        error_setg(errp, "%s: an ID past 16 bits, or x-chip-rev past 15",
                   TYPE_REIMS_WLAN_PCI);
        return;
    }
    if (is_multicast_ether_addr(s->mac.a)) {
        error_setg(errp, "%s: mac is a group address (bit 0 of its first "
                   "byte set): the chip's MAC is a unicast one",
                   TYPE_REIMS_WLAN_PCI);
        return;
    }
    qemu_macaddr_default_if_unset(&s->mac);

    pci_set_word(config + PCI_DEVICE_ID, s->device_id);
    pci_set_word(config + PCI_SUBSYSTEM_VENDOR_ID, s->subsystem_vendor_id);
    pci_set_word(config + PCI_SUBSYSTEM_ID, s->subsystem_id);
    config[PCI_REVISION_ID] = s->chip_rev;
    config[PCI_INTERRUPT_PIN] = 1;
    pci_set_long(config + RVG_WIRELESS_CONFIG_WINDOW_A,
                 REIMS_WLAN_WINDOW_RESET);
    pci_set_long(config + RVG_WIRELESS_CONFIG_WINDOW_B,
                 REIMS_WLAN_WINDOW_RESET);
    pci_set_long(dev->wmask + RVG_WIRELESS_CONFIG_WINDOW_A, 0xffffffff);
    pci_set_long(dev->wmask + RVG_WIRELESS_CONFIG_WINDOW_B, 0xffffffff);
    /* The method registers keep no write (QEMU's default keeps every one). */
    memset(dev->wmask + RVG_WIRELESS_CONFIG_METHOD_ARGC, 0,
           RVG_WIRELESS_CONFIG_METHOD_NAME + 4 -
           RVG_WIRELESS_CONFIG_METHOD_ARGC);

    RvgWirelessCallbacks callbacks = {
        .struct_size = sizeof(callbacks),
        .ctx = s,
        .destroy = NULL,
        .dma_read = reims_wlan_dma_read,
        .dma_write = reims_wlan_dma_write,
        .set_interrupt = reims_wlan_set_interrupt,
    };
    RvgWirelessDeviceConfig c = {
        .struct_size = sizeof(c),
        .callbacks = &callbacks,
        .pci_device_id = s->device_id,
        .subsystem_vendor_id = s->subsystem_vendor_id,
        .subsystem_id = s->subsystem_id,
        .chip_id = s->chip_id,
        .chip_revision = s->chip_rev,
    };
    memcpy(c.mac, s->mac.a, sizeof(c.mac));
    status = rvg_wireless_device_create(&c, &s->device);
    if (status != RVG_OK) {
        error_setg(errp, "%s: rvg_wireless_device_create: %s",
                   TYPE_REIMS_WLAN_PCI, rvg_status_message(status));
        return;
    }

    memory_region_init_io(&s->registers, OBJECT(s), &reims_wlan_registers_ops,
                          s, "reims-wlan-registers",
                          RVG_WIRELESS_REGISTERS_SIZE);
    memory_region_init_io(&s->memory, OBJECT(s), &reims_wlan_memory_ops, s,
                          "reims-wlan-memory", RVG_WIRELESS_MEMORY_SIZE);
    pci_register_bar(dev, RVG_WIRELESS_PCI_BAR_REGISTERS,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &s->registers);
    pci_register_bar(dev, RVG_WIRELESS_PCI_BAR_MEMORY,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &s->memory);

    if (pci_pm_init(dev, REIMS_WLAN_PM_OFFSET, errp) < 0) {
        goto fail;
    }
    /*
     * PCI PM 1.2 with D0 and D3hot: the guest moves the chip between them
     * (the state field is writable, PME status write-1-to-clear), and a move
     * back to D0 keeps the chip's state (No_Soft_Reset). QEMU unmaps the BARs
     * outside D0.
     */
    pci_set_word(config + REIMS_WLAN_PM_OFFSET + PCI_PM_PMC,
                 PCI_PM_CAP_VER_1_2);
    pci_set_word(config + REIMS_WLAN_PM_OFFSET + PCI_PM_CTRL,
                 PCI_PM_CTRL_NO_SOFT_RESET);
    pci_set_word(dev->wmask + REIMS_WLAN_PM_OFFSET + PCI_PM_CTRL,
                 PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_PME_ENABLE);
    pci_set_word(dev->w1cmask + REIMS_WLAN_PM_OFFSET + PCI_PM_CTRL,
                 PCI_PM_CTRL_PME_STATUS);
    if (msi_init(dev, REIMS_WLAN_MSI_OFFSET, 1, true, false, errp) < 0) {
        goto fail;
    }
    if (!pci_bus_is_express(pci_get_bus(dev))) {
        dev->cap_present &= ~QEMU_PCI_CAP_EXPRESS;
    } else if (pcie_endpoint_cap_init(dev, REIMS_WLAN_EXP_OFFSET) < 0) {
        error_setg(errp, "%s: the PCIe capability", TYPE_REIMS_WLAN_PCI);
        goto fail;
    }

    s->counts = timer_new_ms(QEMU_CLOCK_VIRTUAL, reims_wlan_counts, s);
    timer_mod(s->counts,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + REIMS_WLAN_COUNTS_MS);
    return;

fail:
    msi_uninit(dev);
    rvg_wireless_device_release(s->device);
    s->device = NULL;
}

static void reims_wlan_pci_exit(PCIDevice *dev)
{
    ReimsWlanPCIState *s = REIMS_WLAN_PCI(dev);

    if (s->counts) {
        timer_free(s->counts);
        s->counts = NULL;
    }
    if (s->device) {
        rvg_wireless_device_write_counts(s->device);
        rvg_wireless_device_release(s->device);
        s->device = NULL;
    }
    msi_uninit(dev);
    if (pci_is_express(dev)) {
        pcie_cap_exit(dev);
    }
}

static void reims_wlan_pci_reset(Object *obj, ResetType type)
{
    ReimsWlanPCIState *s = REIMS_WLAN_PCI(obj);
    PCIDevice *dev = PCI_DEVICE(obj);

    /* The windows come out of reset where the library's do. */
    pci_set_long(dev->config + RVG_WIRELESS_CONFIG_WINDOW_A,
                 REIMS_WLAN_WINDOW_RESET);
    pci_set_long(dev->config + RVG_WIRELESS_CONFIG_WINDOW_B,
                 REIMS_WLAN_WINDOW_RESET);
    if (s->device) {
        rvg_wireless_device_reset(s->device);
    }
    s->asserted = false;
    pci_set_irq(dev, 0);
}

static const char *reims_wlan_pci_aml_name(AcpiDevAmlIf *adev)
{
    return REIMS_WLAN_ACPI_NAME;
}

/*
 * The node's region over the library's method registers, and per method a
 * stub, defined in the parent's scope, that stores its argument count, its
 * arguments, the value it returns if it echoes, and its name there, in that
 * order, through the node's path from the parent (^ARPT.<field>: a method's
 * own scope is the method, whose parent is the port's node).
 */
static void reims_wlan_pci_build_aml(AcpiDevAmlIf *adev, Aml *scope)
{
    Aml *field, *method;
    size_t i;
    int a;

    QEMU_BUILD_BUG_ON(RVG_WIRELESS_CONFIG_METHOD_ARGS !=
                      RVG_WIRELESS_CONFIG_METHOD_ARGC + 4);
    QEMU_BUILD_BUG_ON(RVG_WIRELESS_CONFIG_METHOD_RET !=
                      RVG_WIRELESS_CONFIG_METHOD_ARGS +
                      4 * RVG_WIRELESS_CONFIG_METHOD_MAX_ARGS);
    QEMU_BUILD_BUG_ON(RVG_WIRELESS_CONFIG_METHOD_NAME !=
                      RVG_WIRELESS_CONFIG_METHOD_RET + 4);
    aml_append(scope, aml_operation_region("WLMC", AML_PCI_CONFIG,
                      aml_int(RVG_WIRELESS_CONFIG_METHOD_ARGC),
                      RVG_WIRELESS_CONFIG_METHOD_NAME + 4 -
                      RVG_WIRELESS_CONFIG_METHOD_ARGC));
    field = aml_field("WLMC", AML_DWORD_ACC, AML_NOLOCK, AML_PRESERVE);
    aml_append(field, aml_named_field("MARC", 32));
    for (a = 0; a < RVG_WIRELESS_CONFIG_METHOD_MAX_ARGS; a++) {
        char arg[5];

        snprintf(arg, sizeof(arg), "MAR%d", a);
        aml_append(field, aml_named_field(arg, 32));
    }
    aml_append(field, aml_named_field("MRET", 32));
    aml_append(field, aml_named_field("MNAM", 32));
    aml_append(scope, field);

    for (i = 0; i < ARRAY_SIZE(reims_wlan_acpi_methods); i++) {
        const ReimsWlanAcpiMethod *m = &reims_wlan_acpi_methods[i];
        char name[6];

        assert(strlen(m->name) == 4 &&
               m->args <= RVG_WIRELESS_CONFIG_METHOD_MAX_ARGS);
        assert(!m->echo || m->args == 1);
        snprintf(name, sizeof(name), "^%s", m->name);
        method = aml_method(name, m->args, AML_SERIALIZED);
        aml_append(method, aml_store(aml_int(m->args),
                                     aml_name("^%s.MARC",
                                              REIMS_WLAN_ACPI_NAME)));
        for (a = 0; a < m->args; a++) {
            aml_append(method, aml_store(aml_arg(a),
                                         aml_name("^%s.MAR%d",
                                                  REIMS_WLAN_ACPI_NAME, a)));
        }
        if (m->echo) {
            aml_append(method, aml_store(aml_arg(0),
                                         aml_name("^%s.MRET",
                                                  REIMS_WLAN_ACPI_NAME)));
        }
        aml_append(method, aml_store(aml_int(ldl_le_p(m->name)),
                                     aml_name("^%s.MNAM",
                                              REIMS_WLAN_ACPI_NAME)));
        if (m->echo) {
            aml_append(method, aml_return(aml_arg(0)));
        }
        aml_append(scope, method);
    }
}

static const VMStateDescription vmstate_reims_wlan_pci = {
    .name = TYPE_REIMS_WLAN_PCI,
    .unmigratable = 1,
};

static const Property reims_wlan_pci_properties[] = {
    DEFINE_PROP_UINT32("x-device-id", ReimsWlanPCIState, device_id, 0),
    DEFINE_PROP_UINT32("x-chip-id", ReimsWlanPCIState, chip_id, 0),
    DEFINE_PROP_UINT32("x-chip-rev", ReimsWlanPCIState, chip_rev, 0),
    DEFINE_PROP_UINT32("x-subsystem-vendor-id", ReimsWlanPCIState,
                       subsystem_vendor_id, 0),
    DEFINE_PROP_UINT32("x-subsystem-id", ReimsWlanPCIState, subsystem_id, 0),
    DEFINE_PROP_MACADDR("mac", ReimsWlanPCIState, mac),
};

static void reims_wlan_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    AcpiDevAmlIfClass *adevc = ACPI_DEV_AML_IF_CLASS(klass);

    rc->phases.hold = reims_wlan_pci_reset;
    adevc->dev_aml_name = reims_wlan_pci_aml_name;
    adevc->build_dev_aml = reims_wlan_pci_build_aml;
    dc->desc = "reims-vgpu Wi-Fi chip model";
    dc->vmsd = &vmstate_reims_wlan_pci;
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_props(dc, reims_wlan_pci_properties);
    object_class_property_add(klass, "x-write-counts", "bool",
                              &bool_type_info, NULL,
                              reims_wlan_write_counts_set, NULL, NULL);

    pci->vendor_id = RVG_WIRELESS_PCI_VENDOR_ID;
    pci->class_id = RVG_WIRELESS_PCI_CLASS >> 8;
    pci->realize = reims_wlan_pci_realize;
    pci->exit = reims_wlan_pci_exit;
    pci->config_write = reims_wlan_pci_write_config;
}

/*
 * The device is PCI Express from its start, as config space is sized by it
 * before realize, which keeps it only on a PCIe bus: QEMU sets it for a
 * device of both kinds on neither.
 */
static void reims_wlan_pci_instance_init(Object *obj)
{
    PCI_DEVICE(obj)->cap_present |= QEMU_PCI_CAP_EXPRESS;
}

static const TypeInfo reims_wlan_pci_types[] = {
    {
        .name          = TYPE_REIMS_WLAN_PCI,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(ReimsWlanPCIState),
        .instance_init = reims_wlan_pci_instance_init,
        .class_init    = reims_wlan_pci_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { TYPE_ACPI_DEV_AML_IF },
            { },
        },
    },
};
DEFINE_TYPES(reims_wlan_pci_types)
