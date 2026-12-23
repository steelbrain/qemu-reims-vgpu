/*
 * The host's wake from sleep
 *
 * A guest's time counter can stand still while the host sleeps, and nothing in
 * the guest or in KVM, WHPX or Hypervisor.framework makes up for it. Those that
 * can are told here when the host wakes, by what each host has for it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "system/host-wake.h"
#include "trace.h"

static NotifierList host_wake_notifiers =
    NOTIFIER_LIST_INITIALIZER(host_wake_notifiers);

static void host_wake_notify(void)
{
    trace_host_wake();
    notifier_list_notify(&host_wake_notifiers, NULL);
}

#if defined(CONFIG_LINUX)

#include <sys/timerfd.h>

/*
 * The kernel cancels a CLOCK_REALTIME timer made with TFD_TIMER_CANCEL_ON_SET
 * as the wall clock steps against CLOCK_MONOTONIC, which it does at each
 * resume by the time slept. The read that returns ECANCELED leaves it armed.
 */
static void host_wake_timerfd_read(void *opaque)
{
    int fd = (intptr_t)opaque;
    uint64_t expirations;

    if (read(fd, &expirations, sizeof(expirations)) < 0 &&
        errno == ECANCELED) {
        host_wake_notify();
    }
}

static bool host_wake_watch(void)
{
    /* Past any date: only a cancel ends its wait. */
    const struct itimerspec never = { .it_value.tv_sec = LONG_MAX };
    int fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);

    if (fd < 0) {
        return false;
    }
    if (timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &never,
                        NULL) < 0) {
        close(fd);
        return false;
    }
    qemu_set_fd_handler(fd, host_wake_timerfd_read, NULL,
                        (void *)(intptr_t)fd);
    return true;
}

#elif defined(CONFIG_DARWIN) || defined(CONFIG_WIN32)

static void host_wake_bh(void *opaque)
{
    host_wake_notify();
}

/* On a thread of the host's. */
static void host_wake_told(void)
{
    aio_bh_schedule_oneshot(qemu_get_aio_context(), host_wake_bh, NULL);
}

#if defined(CONFIG_DARWIN)

#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

static io_connect_t host_wake_root;

static void host_wake_power_changed(void *refcon, io_service_t service,
                                    uint32_t type, void *argument)
{
    switch (type) {
    case kIOMessageCanSystemSleep:
    case kIOMessageSystemWillSleep:
        /* The Mac waits up to 30 s for each program that does not answer. */
        IOAllowPowerChange(host_wake_root, (intptr_t)argument);
        break;
    case kIOMessageSystemHasPoweredOn:
        host_wake_told();
        break;
    }
}

static bool host_wake_watch(void)
{
    IONotificationPortRef port;
    io_object_t notifier;

    host_wake_root = IORegisterForSystemPower(NULL, &port,
                                              host_wake_power_changed,
                                              &notifier);
    if (host_wake_root == MACH_PORT_NULL) {
        return false;
    }
    IONotificationPortSetDispatchQueue(
        port, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    return true;
}

#else

#include <powrprof.h>

static ULONG CALLBACK host_wake_power_changed(PVOID context, ULONG type,
                                              PVOID setting)
{
    /* Sent at each wake, whether or not a person woke the host. */
    if (type == PBT_APMRESUMEAUTOMATIC) {
        host_wake_told();
    }
    return ERROR_SUCCESS;
}

static bool host_wake_watch(void)
{
    /*
     * DEVICE_NOTIFY_CALLBACK and its DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS, which
     * mingw-w64's headers do not declare.
     */
    static struct {
        ULONG (CALLBACK *callback)(PVOID context, ULONG type, PVOID setting);
        PVOID context;
    } subscription = { .callback = host_wake_power_changed };
    const DWORD by_callback = 2;
    HPOWERNOTIFY handle;

    return PowerRegisterSuspendResumeNotification(by_callback, &subscription,
                                                  &handle) == ERROR_SUCCESS;
}

#endif

#else

static bool host_wake_watch(void)
{
    return false;
}

#endif

void qemu_add_host_wake_notifier(Notifier *notifier)
{
    static bool watched;

    if (!watched) {
        watched = true;
        if (!host_wake_watch()) {
            warn_report("this host does not tell QEMU of its wakes from sleep");
        }
    }
    notifier_list_add(&host_wake_notifiers, notifier);
}
