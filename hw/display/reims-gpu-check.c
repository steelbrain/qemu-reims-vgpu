/*
 * reims-vgpu's check of the host's GPU, as an object
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU given "-object reims-gpu-check,id=check" runs no machine: as the object
 * is made, before the machine is, the library checks that the host's GPU and
 * its driver compute, draw, sample, decode and read back right, on the GPU this
 * process's environment picks, and writes a line a check on stdout
 * (rvg_check_gpu, reims_vgpu.h). Then QEMU exits: with 0 where every check
 * that ran was right, else with 1. "reims-ctl report" runs it with -M none,
 * -display none and -nodefaults, in the environment of the VM's own QEMU, so
 * the check has the driver and the build the VM has. It needs no hypervisor
 * and opens no window.
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/core/qdev.h"
#include "qom/object.h"
#include "qom/object_interfaces.h"
#include <reims_vgpu.h>

#define TYPE_REIMS_GPU_CHECK "reims-gpu-check"

/*
 * How long the library's quiesce ahead of the exit may take: as
 * reims-graphics-pci's at QEMU's quit.
 */
#define REIMS_GPU_CHECK_QUIESCE_MS 5000

struct ReimsGpuCheck {
    Object parent_obj;
};

OBJECT_DECLARE_SIMPLE_TYPE(ReimsGpuCheck, REIMS_GPU_CHECK)

static void reims_gpu_check_complete(UserCreatable *uc, Error **errp)
{
    int status;

    /* QEMU exits below, and would take a guest with it. */
    if (phase_check(PHASE_MACHINE_CREATED)) {
        error_setg(errp, "the GPU check runs before any machine is made: give "
                   "it on the command line");
        return;
    }
    /* The library's own threads do the work, and none of them needs the BQL. */
    bql_unlock();
    status = rvg_check_gpu() ? EXIT_SUCCESS : EXIT_FAILURE;
    if (rvg_quiesce_for_exit(REIMS_GPU_CHECK_QUIESCE_MS)) {
        bql_lock();
        exit(status);
    }
    /* exit() would run the GPU driver's exit handlers with its device live. */
    fflush(NULL);
    _exit(status);
}

static void reims_gpu_check_class_init(ObjectClass *oc, const void *data)
{
    UserCreatableClass *ucc = USER_CREATABLE_CLASS(oc);

    ucc->complete = reims_gpu_check_complete;
}

static const TypeInfo reims_gpu_check_types[] = {
    {
        .name = TYPE_REIMS_GPU_CHECK,
        .parent = TYPE_OBJECT,
        .instance_size = sizeof(ReimsGpuCheck),
        .class_init = reims_gpu_check_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { TYPE_USER_CREATABLE },
            { }
        },
    },
};

DEFINE_TYPES(reims_gpu_check_types)
