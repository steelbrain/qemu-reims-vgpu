/*
 * The volume the PulseAudio backend gives its server: the server's factor
 * for it is the guest's volume, as on the other backends.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "audio/paaudio-volume.h"

static void test_factor(void)
{
    for (int v = 0; v <= 255; v++) {
        double factor = pa_sw_volume_to_linear(qpa_volume(v));

        g_assert_cmpfloat(fabs(factor - v / 255.0), <, 1e-4);
    }
}

/* Silence and the full volume are the server's own, to the bit. */
static void test_ends(void)
{
    g_assert_cmpuint(qpa_volume(0), ==, PA_VOLUME_MUTED);
    g_assert_cmpuint(qpa_volume(255), ==, PA_VOLUME_NORM);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/audio-volume/pulseaudio/factor", test_factor);
    g_test_add_func("/audio-volume/pulseaudio/ends", test_ends);
    return g_test_run();
}
