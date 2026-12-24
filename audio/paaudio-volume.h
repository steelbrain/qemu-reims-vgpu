/*
 * The guest's volume as PulseAudio takes it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QEMU_PAAUDIO_VOLUME_H
#define QEMU_PAAUDIO_VOLUME_H

#include <pulse/volume.h>

/*
 * PulseAudio's volume for one channel of the guest's, VOL of 255.
 *
 * The guest's is a factor of the samples, as the mixing engine and the other
 * backends apply it. PulseAudio's is on a scale of its own, whose factor is
 * the cube of it: the guest's own number there would play its half volume
 * 12 dB too quiet.
 */
static inline pa_volume_t qpa_volume(uint8_t vol)
{
    return pa_sw_volume_from_linear(vol / 255.0);
}

#endif
