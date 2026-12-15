#ifndef ACPI_AML_INTERFACE_H
#define ACPI_AML_INTERFACE_H

#include "qom/object.h"
#include "hw/acpi/aml-build.h"
#include "hw/core/qdev.h"

#define TYPE_ACPI_DEV_AML_IF "acpi-dev-aml-interface"
typedef struct AcpiDevAmlIfClass AcpiDevAmlIfClass;
DECLARE_CLASS_CHECKERS(AcpiDevAmlIfClass, ACPI_DEV_AML_IF, TYPE_ACPI_DEV_AML_IF)
#define ACPI_DEV_AML_IF(obj) \
     INTERFACE_CHECK(AcpiDevAmlIf, (obj), TYPE_ACPI_DEV_AML_IF)

typedef struct AcpiDevAmlIf AcpiDevAmlIf;
typedef void (*dev_aml_fn)(AcpiDevAmlIf *adev, Aml *scope);
typedef const char *(*dev_aml_name_fn)(AcpiDevAmlIf *adev);

/**
 * AcpiDevAmlIfClass:
 *
 * build_dev_aml: adds device specific AML blob to provided scope
 *
 * dev_aml_name: the name of a PCI device's own node, where QEMU builds the
 * node (build_append_pci_bus_devices), in place of S<devfn>; NULL, or a hook
 * that returns NULL, keeps S<devfn>. The hotplug slots refer to a device's
 * node as S<devfn>, so a device that names its node is not hotpluggable, and
 * its name is one no other device on its bus takes.
 *
 * Interface is designed for providing generic callback that builds device
 * specific AML blob.
 */
struct AcpiDevAmlIfClass {
    /* <private> */
    InterfaceClass parent_class;

    /* <public> */
    dev_aml_fn build_dev_aml;
    dev_aml_name_fn dev_aml_name;
};

static inline dev_aml_fn get_dev_aml_func(DeviceState *dev)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_ACPI_DEV_AML_IF)) {
        AcpiDevAmlIfClass *klass = ACPI_DEV_AML_IF_GET_CLASS(dev);
        return klass->build_dev_aml;
    }
    return NULL;
}

/* The name the device gives its own node, or NULL for QEMU's. */
static inline const char *get_dev_aml_name(DeviceState *dev)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_ACPI_DEV_AML_IF)) {
        AcpiDevAmlIfClass *klass = ACPI_DEV_AML_IF_GET_CLASS(dev);
        return klass->dev_aml_name ? klass->dev_aml_name(ACPI_DEV_AML_IF(dev))
                                   : NULL;
    }
    return NULL;
}

static inline void call_dev_aml_func(DeviceState *dev, Aml *scope)
{
    dev_aml_fn fn = get_dev_aml_func(dev);
    if (fn) {
        fn(ACPI_DEV_AML_IF(dev), scope);
    }
}

void qbus_build_aml(BusState *bus, Aml *scope);

#endif
