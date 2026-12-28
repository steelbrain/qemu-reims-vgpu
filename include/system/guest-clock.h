/*
 * Whether the guest sets its own clock
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SYSTEM_GUEST_CLOCK_H
#define SYSTEM_GUEST_CLOCK_H

/**
 * qemu_guest_sets_clock:
 *
 * Whether the guest said that it sets its wall clock from the machine's real
 * time clock each time the VM runs again after a stop and each time the host
 * has woken from sleep, as reims-graphics-pci tells it of both.
 *
 * An accelerator whose guest counts its wall clock by the CPUs' counter reads
 * it at those two moments. Where it is true, the counter goes on from where the
 * VM stopped or the host slept: the guest's waits, which are by that counter
 * too, do not run out over the time in between, and the guest adds that time to
 * its clock. A counter moved on as well would have it counted twice. Where it
 * is false, nothing else puts such a guest's clock right, so the counter has to
 * count that time.
 *
 * It is false until the guest says so, from each reset of the machine or of the
 * device it said it to until it says so again, and as a saved VM has it. While
 * the VM is stopped only a reset or a load changes it.
 *
 * It may be called on any thread, with or without the BQL: an accelerator may
 * look from a vCPU's own thread. The flag is read and written atomically.
 */
bool qemu_guest_sets_clock(void);

/**
 * qemu_set_guest_sets_clock:
 * @sets: whether the guest sets its clock itself from now on
 *
 * What a device says for its guest. With the BQL held.
 */
void qemu_set_guest_sets_clock(bool sets);

/* As QEMU starts: the flag's reset with the machine, and its save. */
void qemu_guest_clock_init(void);

#endif
