/*
 * The mixing engine's resampler (audio/mixeng.c) as a playback voice's trim
 * moves its rate (st_rate_set_out_mhz): the output stays on the input's
 * curve, with no step where the rate changes.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include <math.h>
#include "audio/audio_int.h"

#define TONE_HZ 997.0
#define AMPLITUDE 1073741824.0  /* half of a 32-bit sample's range */

/* The input stream: a sine of TONE_HZ at @inrate, both channels. */
static struct st_sample *tone(int inrate, size_t frames)
{
    struct st_sample *in = g_new(struct st_sample, frames);
    size_t i;

    for (i = 0; i < frames; i++) {
        double v = AMPLITUDE * sin(2 * M_PI * TONE_HZ * i / inrate);

        in[i].l = v;
        in[i].r = -v;
    }
    return in;
}

/*
 * Resample @inrate's tone in pieces of 10 ms of input, the output rate set
 * to @out_mhz[k] millihertz from piece @every * k on (0: the rate as made),
 * and return the largest distance of an output frame from the tone at the
 * input position the output frame stands for: the sum of the increments
 * before it, each 1000 * @inrate / the output rate then. Linear interpolation
 * of the tone at 44100 Hz or more strays from it by at most 0.0026 of its
 * amplitude; a frame dropped or repeated, or the interpolation's fraction
 * lost, moves an output frame by up to 0.14 of it. @made is the output frames
 * made, and @want the output frames the rates set make of the pieces.
 */
static double run(int inrate, int outrate, const int64_t *out_mhz,
                  size_t steps, size_t every, size_t pieces, size_t *made_out,
                  double *want_out)
{
    size_t piece = inrate / 100, total = piece * (pieces + 1), taken = 0;
    struct st_sample *in = tone(inrate, total);
    struct st_sample *out = g_new0(struct st_sample, total * 2);
    void *rate = st_rate_start(inrate, outrate);
    double pos = 0, inc = (double)inrate / outrate, worst = 0;
    double frames_per_piece = (double)piece * outrate / inrate, want = 0;
    size_t made = 0, k, i;

    for (k = 0; k < pieces; k++) {
        size_t isamp, osamp = piece * 2;

        if (k % every == 0 && k / every < steps && out_mhz[k / every]) {
            st_rate_set_out_mhz(rate, inrate, out_mhz[k / every]);
            /* What the converter steps by, to its 32-bit fraction. */
            inc = (double)(((uint64_t)inrate << 32) * 1000 /
                           (uint64_t)out_mhz[k / every]) / 4294967296.0;
            frames_per_piece = (double)piece * out_mhz[k / every] / 1000 /
                               inrate;
        }
        want += frames_per_piece;
        isamp = MIN(piece * (k + 1), total) - taken;
        st_rate_flow(rate, in + taken, out + made, &isamp, &osamp);
        taken += isamp;
        for (i = made; i < made + osamp; i++) {
            double at = AMPLITUDE * sin(2 * M_PI * TONE_HZ * pos / inrate);

            worst = MAX(worst, fabs((double)out[i].l - at) / AMPLITUDE);
            worst = MAX(worst, fabs((double)out[i].r + at) / AMPLITUDE);
            pos += inc;
        }
        made += osamp;
    }
    st_rate_stop(rate);
    g_free(in);
    g_free(out);
    *made_out = made;
    *want_out = want;
    return worst;
}

/*
 * A 48 kHz voice on a 44.1 kHz device, its rate trimmed every 2 s, up and
 * down by up to 1000 ppm: no step in the output, and the output made follows
 * the rates set (the input's last frame held back, a frame or two short).
 */
static void test_trim_48k(void)
{
    static const int64_t out_mhz[] = {
        0, 44100000 + 36000, 44100000 - 44000, 44100000 + 1000,
        44100000, 44100000 - 7000,
    };
    size_t made;
    double want, worst = run(48000, 44100, out_mhz, ARRAY_SIZE(out_mhz), 200,
                             1200, &made, &want);

    g_assert_cmpfloat(worst, <, 0.004);
    g_assert_cmpfloat(fabs(made - want), <=, 2);
    /* 2 s at each rate, the first and the fifth the device's own. */
    g_assert_cmpfloat(fabs(want - 2 * (44100 * 2 + 44136 + 44056 + 44101 +
                                       44093)), <, 1e-6);
}

/*
 * A voice at its device's own rate copies its input until its trim first
 * sets a rate, then interpolates, also when the trim comes back to the rate
 * as made: going back to copying would drop the frame the interpolation
 * holds, a step in the output.
 */
static void test_trim_equal_rates(void)
{
    static const int64_t out_mhz[] = {
        0, 44100000 + 5000, 44100000, 44100000 - 3000, 44100000,
    };
    size_t made;
    double want, worst = run(44100, 44100, out_mhz, ARRAY_SIZE(out_mhz), 100,
                             600, &made, &want);

    g_assert_cmpfloat(worst, <, 0.004);
    g_assert_cmpfloat(fabs(made - want), <=, 2);
}

/* A rate never trimmed copies its input frame for frame. */
static void test_untrimmed_copies(void)
{
    static const int64_t out_mhz[] = { 0 };
    size_t made;
    double want;

    g_assert_cmpfloat(run(44100, 44100, out_mhz, 1, 100, 100, &made, &want),
                      <, 1e-6);
    g_assert_cmpuint(made, ==, 44100);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/audio/rate/trim-48k", test_trim_48k);
    g_test_add_func("/audio/rate/trim-equal-rates", test_trim_equal_rates);
    g_test_add_func("/audio/rate/untrimmed-copies", test_untrimmed_copies);
    return g_test_run();
}
