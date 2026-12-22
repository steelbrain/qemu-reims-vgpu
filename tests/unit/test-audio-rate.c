/*
 * The mixing engine's resampler (audio/mixeng.c): what it leaves of a tone and
 * adds to it, and as a playback voice's trim moves its rate
 * (st_rate_set_out_mhz) the output stays on the input's curve, with no step
 * where the rate changes. And what the engine passes at equal rates.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include <math.h>
#include "audio/audio_int.h"

#define TONE_HZ 997.0
#define AMPLITUDE 1073741824.0  /* half of a 32-bit sample's range */
/* The input frames the converter's filter spans, and those it delays by. */
#define TAPS 64
#define DELAY 31

/* The input stream: a sine of @hz at @inrate, both channels. */
static struct st_sample *tone_of(double hz, int inrate, size_t frames)
{
    struct st_sample *in = g_new(struct st_sample, frames);
    size_t i;

    for (i = 0; i < frames; i++) {
        double v = AMPLITUDE * sin(2 * M_PI * hz * i / inrate);

        in[i].l = v;
        in[i].r = -v;
    }
    return in;
}

static struct st_sample *tone(int inrate, size_t frames)
{
    return tone_of(TONE_HZ, inrate, frames);
}

/*
 * Resample @inrate's tone in pieces of 10 ms of input, the output rate set
 * to @out_mhz[k] millihertz from piece @every * k on (0: the rate as made),
 * and return the largest distance of an output frame from the tone at the
 * input position the output frame stands for: the sum of the increments
 * before it, each 1000 * @inrate / the output rate then, less the filter's
 * delay where the rate converts. The filter leaves the tone to 0.00002 of its
 * amplitude; a frame dropped or repeated, or the interpolation's fraction
 * lost, moves an output frame by up to 0.14 of it. The first frames, which
 * the filter makes of the silence before the tone too, are not compared. @made is the output frames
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
    int delay = inrate != outrate || out_mhz[0] ? DELAY : 0;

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
            double at = AMPLITUDE * sin(2 * M_PI * TONE_HZ * (pos - delay) /
                                        inrate);

            if (!delay || pos >= TAPS) {
                worst = MAX(worst, fabs((double)out[i].l - at) / AMPLITUDE);
                worst = MAX(worst, fabs((double)out[i].r + at) / AMPLITUDE);
            }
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

    g_assert_cmpfloat(worst, <, 0.00002);
    g_assert_cmpfloat(fabs(made - want), <=, 2);
    /* 2 s at each rate, the first and the fifth the device's own. */
    g_assert_cmpfloat(fabs(want - 2 * (44100 * 2 + 44136 + 44056 + 44101 +
                                       44093)), <, 1e-6);
}

/*
 * A voice at its device's own rate, trimmed from its start as dsound's is,
 * interpolates also when the trim comes back to the rate as made: going back
 * to copying would drop the frames the filter delays, a step in the output.
 */
static void test_trim_equal_rates(void)
{
    static const int64_t out_mhz[] = {
        48000000 + 5000, 48000000, 48000000 - 3000, 48000000,
    };
    size_t made;
    double want, worst;

    st_rate_prepare_trim();
    worst = run(48000, 48000, out_mhz, ARRAY_SIZE(out_mhz), 100, 600, &made,
                &want);
    g_assert_cmpfloat(worst, <, 0.00002);
    g_assert_cmpfloat(fabs(made - want), <=, 2);
}

/*
 * The part of @out's frames, @n of them, a second's, that is the tone of @hz,
 * as its level against AMPLITUDE in dB, and what is not, in dB of the tone.
 */
static void measure(const struct st_sample *out, size_t n, double hz,
                    double *level_db, double *rest_db)
{
    double re = 0, im = 0, total = 0, power;
    size_t i;

    for (i = 0; i < n; i++) {
        double v = out[i].l / AMPLITUDE, a = 2 * M_PI * hz * i / n;

        re += v * cos(a) * 2 / n;
        im += v * sin(a) * 2 / n;
        total += v * v / n;
    }
    power = (re * re + im * im) / 2;
    *level_db = 10 * log10(power * 2);
    *rest_db = 10 * log10(fabs(total - power) / power + 1e-20);
}

/*
 * A tone of any pitch up to 20 kHz comes out of the converter at its own
 * level, with nothing added within 95 dB of it: from 48 kHz to a trim of the
 * same rate and to 44.1 kHz, and from 44.1 kHz to 48 kHz. Interpolating
 * between two frames gave -22 dB at 10 kHz and -9 dB at 18 kHz.
 */
static void test_tones(void)
{
    static const int rates[][2] = {
        { 48000, 48020 }, { 48000, 44100 }, { 44100, 48000 },
    };
    static const int hz[] = { 100, 997, 3000, 6000, 10000, 14000, 18000,
                              19500 };
    size_t r, h;

    for (r = 0; r < ARRAY_SIZE(rates); r++) {
        for (h = 0; h < ARRAY_SIZE(hz); h++) {
            size_t isamp = rates[r][0] * 5 / 4, osamp = rates[r][1] * 5 / 4;
            struct st_sample *in = tone_of(hz[h], rates[r][0], isamp);
            struct st_sample *out = g_new0(struct st_sample, osamp);
            void *rate = st_rate_start(rates[r][0], rates[r][1]);
            double level, rest;

            st_rate_flow(rate, in, out, &isamp, &osamp);
            measure(out + 100, rates[r][1], hz[h], &level, &rest);
            g_test_message("%d to %d Hz, %d Hz: level %.3f dB, the rest "
                           "%.1f dB", rates[r][0], rates[r][1], hz[h], level,
                           rest);
            g_assert_cmpfloat(fabs(level), <, 0.05);
            g_assert_cmpfloat(rest, <, -95);
            st_rate_stop(rate);
            g_free(in);
            g_free(out);
        }
    }
}

/*
 * Float samples go through the mixing engine as they came at equal rates, those
 * over full scale too, and a converter's keep what is over it: only a voice
 * of integer samples cuts them, as they leave.
 */
static void test_over_full_scale(void)
{
    static const float in[] = { 0, 0.25f, -1, 1, 1.5f, -1.75f, 3, 1e-6f };
    float out[ARRAY_SIZE(in)];
    int16_t cut[ARRAY_SIZE(in)];
    size_t frames = ARRAY_SIZE(in) / 2, isamp = frames, osamp = frames, i;
    struct st_sample conv[ARRAY_SIZE(in) / 2], mix[ARRAY_SIZE(in) / 2] = { };
    struct st_sample *loud, *made;
    double top = 0;
    void *rate = st_rate_start(48000, 48000);

    mixeng_conv_float[1][0](conv, in, frames);
    st_rate_flow_mix(rate, conv, mix, &isamp, &osamp);
    g_assert_cmpuint(osamp, ==, frames);
    mixeng_clip_float[1][0](out, mix, frames);
    for (i = 0; i < ARRAY_SIZE(in); i++) {
        g_assert_cmpfloat(fabsf(out[i] - in[i]), <=, 1.0f / 2147483648.0f);
    }
    mixeng_clip[1][1][0][1](cut, mix, frames);
    g_assert_cmpint(cut[4], ==, INT16_MAX);
    g_assert_cmpint(cut[5], ==, INT16_MIN);
    g_assert_cmpint(cut[1], ==, 8192);
    st_rate_stop(rate);

    /* A tone 3.5 dB over full scale, converted. */
    isamp = osamp = 48000;
    loud = tone(48000, isamp);
    for (i = 0; i < isamp; i++) {
        loud[i].l *= 3;
    }
    made = g_new0(struct st_sample, osamp);
    rate = st_rate_start(48000, 44100);
    st_rate_flow(rate, loud, made, &isamp, &osamp);
    for (i = 0; i < osamp; i++) {
        top = MAX(top, made[i].l / 2147483648.0);
    }
    g_assert_cmpfloat(top, >, 1.499);
    g_assert_cmpfloat(top, <, 1.501);
    st_rate_stop(rate);
    g_free(loud);
    g_free(made);
}

/*
 * What a second of a voice costs the thread that runs it, holding the BQL:
 * with -m perf alone. The filter's making is a voice's opening, not its run.
 */
static void test_cost(void)
{
    static const int rates[][2] = {
        { 48000, 48000 }, { 48000, 48020 }, { 48000, 44100 },
    };
    size_t r, k;
    double secs;

    if (!g_test_perf()) {
        g_test_skip("run with -m perf");
        return;
    }
    g_test_timer_start();
    st_rate_prepare_trim();
    secs = g_test_timer_elapsed();
    g_test_message("a filter made in %.0f us", secs * 1e6);
    for (r = 0; r < ARRAY_SIZE(rates); r++) {
        struct st_sample *in = tone(48000, 48000);
        struct st_sample *out = g_new0(struct st_sample, 49000);
        void *rate = st_rate_start(rates[r][0], rates[r][1]);

        g_test_timer_start();
        for (k = 0; k < 20; k++) {
            size_t isamp = 48000, osamp = 49000;

            st_rate_flow_mix(rate, in, out, &isamp, &osamp);
        }
        secs = g_test_timer_elapsed() / 20;
        g_test_minimized_result(secs, "%d to %d Hz: %.0f us for a second of "
                                "stereo, %.1f us for a period of 4096 frames",
                                rates[r][0], rates[r][1], secs * 1e6,
                                secs * 1e6 * 4096 / 48000);
        st_rate_stop(rate);
        g_free(in);
        g_free(out);
    }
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
    g_test_add_func("/audio/rate/tones", test_tones);
    g_test_add_func("/audio/rate/over-full-scale", test_over_full_scale);
    g_test_add_func("/audio/rate/cost", test_cost);
    return g_test_run();
}
