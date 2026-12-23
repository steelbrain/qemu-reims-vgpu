/*
 * The host's wake from sleep
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SYSTEM_HOST_WAKE_H
#define SYSTEM_HOST_WAKE_H

#include "qemu/notify.h"

/**
 * qemu_add_host_wake_notifier:
 * @notifier: called with NULL data each time the host has woken from sleep
 *
 * The call is made on the main loop's thread with the BQL held, once the
 * host's clocks count the sleep, whether or not the VM runs. The host tells of
 * it, so nothing is looked at while it stays awake. On Linux a step of the
 * host's wall clock is told of in the same way. A host that can not tell
 * calls nothing. notifier_remove() ends the calls. With the BQL held.
 */
void qemu_add_host_wake_notifier(Notifier *notifier);

#endif
