/*
 * ARM Generic Interrupt Controller v3 of a Rootstock guest
 *
 * The monitor inside the virtual machine is the controller: its distributor,
 * redistributors and CPU interfaces. This object stands for it among QEMU's
 * devices, and passes the levels of the shared interrupts' lines on.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/intc/arm_gicv3_common.h"
#include "gicv3_internal.h"
#include "system/rootstock.h"

struct RootstockGICv3Class {
    ARMGICv3CommonClass parent_class;
    DeviceRealize parent_realize;
};

OBJECT_DECLARE_TYPE(GICv3State, RootstockGICv3Class, ROOTSTOCK_GICV3)

static void rootstock_gicv3_set_irq(void *opaque, int irq, int level)
{
    GICv3State *s = opaque;

    /* The lines past the SPIs are the CPUs' own: the monitor has no use. */
    if (irq < s->num_irq - GIC_INTERNAL) {
        rootstock_set_spi(GIC_INTERNAL + irq, level);
    }
}

static void rootstock_gicv3_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    GICv3State *s = ARM_GICV3_COMMON(dev);
    RootstockGICv3Class *rgc = ROOTSTOCK_GICV3_GET_CLASS(dev);

    rgc->parent_realize(dev, errp);
    if (*errp) {
        return;
    }
    if (s->revision != 3 || s->security_extn || s->nmi_support ||
        s->lpi_enable || s->nb_redist_regions != 1) {
        error_setg(errp, "Rootstock's interrupt controller is a GICv3 with "
                   "one redistributor region, and has no security extensions, "
                   "NMIs or LPIs");
        return;
    }
    rootstock_set_gic(dev, s->num_irq - GIC_INTERNAL);
    gicv3_init_irqs_and_mmio(s, rootstock_gicv3_set_irq, NULL);
}

static void rootstock_gicv3_class_init(ObjectClass *klass, const void *data)
{
    RootstockGICv3Class *rgc = ROOTSTOCK_GICV3_CLASS(klass);

    device_class_set_parent_realize(DEVICE_CLASS(klass),
                                    rootstock_gicv3_realize,
                                    &rgc->parent_realize);
}

static const TypeInfo rootstock_gicv3_info = {
    .name = TYPE_ROOTSTOCK_GICV3,
    .parent = TYPE_ARM_GICV3_COMMON,
    .instance_size = sizeof(GICv3State),
    .class_init = rootstock_gicv3_class_init,
    .class_size = sizeof(RootstockGICv3Class),
};

static void rootstock_gicv3_register_types(void)
{
    type_register_static(&rootstock_gicv3_info);
}

type_init(rootstock_gicv3_register_types)
