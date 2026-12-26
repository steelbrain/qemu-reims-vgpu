/*
 * What QEMU's VNC display and its consoles call beside each other: the
 * guest's input devices, its sound and its state, of which there are none.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/audio.h"
#include "qemu/audio-capture.h"
#include "system/runstate.h"
#include "system/system.h"
#include "ui/console-priv.h"
#include "ui/input.h"
#include "ui/vnc.h"

const char *qemu_name;
const char *keyboard_layout;

const VMStateInfo vmstate_info_bool;
const VMStateInfo vmstate_info_int32;
const VMStateInfo vmstate_info_uint32;
const VMStateInfo vmstate_info_buffer;

static int dummy_vmse;

VMChangeStateEntry *qemu_add_vm_change_state_handler(VMChangeStateHandler *cb,
                                                     void *opaque)
{
    return (VMChangeStateEntry *)&dummy_vmse;
}

void qemu_del_vm_change_state_handler(VMChangeStateEntry *e)
{
}

bool runstate_is_running(void)
{
    return true;
}

bool phase_check(MachineInitPhase phase)
{
    return true;
}

DeviceState *qdev_find_recursive(BusState *bus, const char *id)
{
    return NULL;
}

AudioBackend *audio_be_by_name(const char *name, Error **errp)
{
    error_setg(errp, "no audiodev");
    return NULL;
}

AudioBackend *audio_get_default_audio_be(Error **errp)
{
    error_setg(errp, "no audiodev");
    return NULL;
}

CaptureVoiceOut *audio_be_add_capture(AudioBackend *be,
                                      const struct audsettings *as,
                                      const struct audio_capture_ops *ops,
                                      void *opaque)
{
    g_assert_not_reached();
}

void audio_be_del_capture(AudioBackend *be, CaptureVoiceOut *cap,
                          void *cb_opaque)
{
    g_assert_not_reached();
}

void vnc_action_shutdown(VncState *vs)
{
    g_assert_not_reached();
}

void vnc_action_reset(VncState *vs)
{
    g_assert_not_reached();
}

void qemu_text_console_update_size(QemuTextConsole *c)
{
    g_assert_not_reached();
}

void qemu_text_console_handle_keysym(QemuTextConsole *s, int keysym)
{
    g_assert_not_reached();
}

void qemu_add_mouse_mode_change_notifier(Notifier *notify)
{
}

void qemu_remove_mouse_mode_change_notifier(Notifier *notify)
{
}

void qemu_input_led_notifier_add(Notifier *n)
{
}

void qemu_input_led_notifier_remove(Notifier *n)
{
}

uint32_t qemu_input_get_leds_mask(const QemuConsole *con)
{
    return 0;
}

bool qemu_input_is_absolute(const QemuConsole *con)
{
    return true;
}

void qemu_input_event_send_key_delay(uint32_t delay_ms)
{
}

void qemu_input_event_send_key_linux(QemuConsole *src, unsigned int lnx,
                                     bool down)
{
}

void qemu_input_queue_abs(QemuConsole *src, InputAxis axis, int value,
                          int min_in, int max_in)
{
}

void qemu_input_queue_rel(QemuConsole *src, InputAxis axis, int value)
{
}

void qemu_input_update_buttons(QemuConsole *src, uint32_t *button_map,
                               uint32_t button_old, uint32_t button_new)
{
}

void qemu_input_event_sync(void)
{
}
