/*
 * The mixing engine's resampler (audio/mixeng.c): what it leaves of a tone and
 * adds to it, and as a playback voice's trim moves its rate
 * (st_rate_set_out_mhz) the output stays on the input's curve, with no step
 * where the rate changes. And what the engine passes at equal rates.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include <float.h>
#include <math.h>
#include "qemu/bswap.h"
#include "audio/audio_int.h"

/*
 * The engine's samples and volumes: a sample at full scale, a volume of 1, and
 * a quarter of full scale as it leaves a voice of 16 bits. They are floats in
 * a build with CoreAudio, whose 16 bits are of 32767.5 and cut short, and
 * integers in any other (audio/mixeng.h).
 */
#ifdef FLOAT_MIXENG
#define FULL_SCALE 1.0
#define FULL_VOLUME 1.0
#define QUARTER_S16 8191
#else
#define FULL_SCALE 2147483648.0
#define FULL_VOLUME 4294967296.0
#define QUARTER_S16 8192
#endif

#define TONE_HZ 997.0
#define AMPLITUDE (FULL_SCALE / 2)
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
 * delay where the rate converts. The filter's own ripple moves the tone by
 * up to 0.00003 of its amplitude; a frame dropped or repeated, or the
 * interpolation's fraction lost, moves an output frame by up to 0.14 of it.
 * The first frames, which the filter makes of the silence before the tone
 * too, are not compared.
 * @made is the output frames made, and @want the output frames the rates set
 * make of the pieces.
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

    g_assert_cmpfloat(worst, <, 0.00005);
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
    g_assert_cmpfloat(worst, <, 0.00005);
    g_assert_cmpfloat(fabs(made - want), <=, 2);
}

/*
 * A voice that copies its input and is trimmed after a second goes on with no
 * step: the frame after the last it copied comes next. Only the output made
 * falls short, once, by the frames the filter takes past the one it makes.
 */
static void test_trim_midway(void)
{
    const size_t piece = 480, pieces = 300;
    static const int64_t out_mhz[] = { 48000000 + 5000, 48000000 - 5000 };
    size_t r;

    for (r = 0; r < ARRAY_SIZE(out_mhz); r++) {
        g_autofree struct st_sample *in = tone(48000, piece * pieces);
        g_autofree struct st_sample *out = g_new0(struct st_sample, piece * 2);
        void *rate = st_rate_start(48000, 48000);
        double pos = 0, inc = 1, worst = 0, made = 0;
        size_t k, i;

        for (k = 0; k < pieces; k++) {
            size_t isamp = piece, osamp = piece * 2;

            if (k == 100) {
                g_assert_cmpfloat(made, ==, piece * k);
                g_assert_cmpfloat(worst, <, 1e-6);
                st_rate_set_out_mhz(rate, 48000, out_mhz[r]);
                inc = (double)((48000ULL << 32) * 1000 /
                               (uint64_t)out_mhz[r]) / 4294967296.0;
            }
            g_assert_cmpuint(st_rate_frames_out(rate, piece), >=,
                             k == 100 ? piece - DELAY - 3 : piece - 1);
            st_rate_flow(rate, in + piece * k, out, &isamp, &osamp);
            g_assert_cmpuint(isamp, ==, piece);
            for (i = 0; i < osamp; i++) {
                double at = AMPLITUDE * sin(2 * M_PI * TONE_HZ * pos / 48000);

                worst = MAX(worst, fabs((double)out[i].l - at) / AMPLITUDE);
                worst = MAX(worst, fabs((double)out[i].r + at) / AMPLITUDE);
                pos += inc;
            }
            made += osamp;
        }
        g_assert_cmpfloat(worst, <, 0.00005);
        g_assert_cmpfloat(fabs(made + DELAY - piece * 100 -
                               piece * 200 / inc), <=, 3);
        st_rate_stop(rate);
    }
}

/*
 * The trim's own steps in the middle of a sound: every 2 s the rate changes by
 * 1, 8 or 16 Hz, up and down, while the converter is called with odd lengths of
 * input and of room for its output, as a buffer's end and a guest's periods cut
 * them. The output stays on the input's curve through every change, for one
 * tone and for two, and comes out as 16 bits within two steps of it.
 */
static void test_trim_steps(void)
{
    static const int offset[] = { 1, 9, 25, 9, 8, 0, -1, -9, -25, -9, -8, 0 };
    static const int outrate[] = { 44100, 48000 };
    /* Pieces of input and of room: the converter stops at either's end. */
    static const size_t give[] = { 1, 977, 64, 63, 4096, 3, 441, 65 };
    static const size_t room[] = { 851, 1, 63, 2047, 5, 4097, 479 };
    const size_t total = 48000 * 2 * ARRAY_SIZE(offset);
    size_t r, i;
    int two;

    st_rate_prepare_trim();
    for (r = 0; r < ARRAY_SIZE(outrate); r++) {
        for (two = 0; two < 2; two++) {
            g_autofree struct st_sample *in = tone(48000, total);
            g_autofree struct st_sample *out = g_new(struct st_sample, 4097);
            g_autofree int16_t *s16 = g_new(int16_t, 2 * 4097);
            double pos = 0, inc = 1, worst = 0, worst16 = 0, gain = 1;
            size_t taken = 0, call = 0, k = 0;
            void *rate = st_rate_start(48000, outrate[r]);

            if (two) {
                gain = 0.5;
                for (i = 0; i < total; i++) {
                    in[i].l = in[i].l / 2 + AMPLITUDE / 2 *
                              sin(2 * M_PI * 7919 * i / 48000);
                    in[i].r = -in[i].l;
                }
            }
            while (taken < total) {
                size_t isamp = MIN(give[call % ARRAY_SIZE(give)],
                                   total - taken);
                size_t osamp = room[call % ARRAY_SIZE(room)];

                if (taken >= 48000 * 2 * k) {
                    int64_t mhz = (outrate[r] - offset[k++]) * 1000LL;

                    st_rate_set_out_mhz(rate, 48000, mhz);
                    inc = (double)((48000ULL << 32) * 1000 /
                                   (uint64_t)mhz) / 4294967296.0;
                }
                st_rate_flow(rate, in + taken, out, &isamp, &osamp);
                taken += isamp;
                call++;
                mixeng_clip[1][1][0][1](s16, out, osamp);
                for (i = 0; i < osamp; i++, pos += inc) {
                    double at = gain * sin(2 * M_PI * TONE_HZ *
                                           (pos - DELAY) / 48000);

                    if (two) {
                        at += 0.5 * sin(2 * M_PI * 7919 * (pos - DELAY) /
                                        48000);
                    }
                    if (pos < TAPS) {
                        continue;
                    }
                    worst = MAX(worst, fabs(out[i].l / AMPLITUDE - at));
                    worst = MAX(worst, fabs(out[i].r / AMPLITUDE + at));
                    worst16 = MAX(worst16, fabs(s16[2 * i] - at * 16384));
                }
            }
            g_test_message("48000 to %d Hz, %s: %.1f dB off, %.2f steps of 16 "
                           "bits", outrate[r], two ? "two tones" : "a tone",
                           20 * log10(worst), worst16);
            g_assert_cmpuint(k, ==, ARRAY_SIZE(offset));
            g_assert_cmpfloat(worst, <, 0.0001);
            g_assert_cmpfloat(worst16, <, 2);
            st_rate_stop(rate);
        }
    }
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
 * level, with nothing added within 90 dB of it: from 48 kHz to a trim of the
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
            g_assert_cmpfloat(rest, <, -90);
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
    struct st_sample *high, *made;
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
    g_assert_cmpint(cut[1], ==, QUARTER_S16);
    st_rate_stop(rate);

    /* A tone 3.5 dB over full scale, converted. */
    isamp = osamp = 48000;
    high = tone(48000, isamp);
    for (i = 0; i < isamp; i++) {
        high[i].l *= 3;
    }
    made = g_new0(struct st_sample, osamp);
    rate = st_rate_start(48000, 44100);
    st_rate_flow(rate, high, made, &isamp, &osamp);
    for (i = 0; i < osamp; i++) {
        top = MAX(top, made[i].l / FULL_SCALE);
    }
    g_assert_cmpfloat(top, >, 1.499);
    g_assert_cmpfloat(top, <, 1.501);
    st_rate_stop(rate);
    g_free(high);
    g_free(made);
}

/* 3 dB and 12 dB over full scale, both signs, and full scale's own edges. */
static const float loud[] = {
    1.4125f, -1.4125f, 3.981f, -3.981f, 1.02f, -1.02f, 1, -1,
};

/* @v, a sample of @bits, @sign and byte order as they are, of full scale. */
static double sample_of(const void *buf, size_t i, int bits, bool sign,
                        bool swap)
{
    uint32_t v;

    switch (bits) {
    case 8:
        v = ((const uint8_t *)buf)[i];
        break;
    case 16:
        v = ((const uint16_t *)buf)[i];
        v = swap ? bswap16(v) : v;
        break;
    default:
        v = ((const uint32_t *)buf)[i];
        v = swap ? bswap32(v) : v;
        break;
    }
    v <<= 32 - bits;
    return (int32_t)(sign ? v : v ^ 0x80000000u) / 2147483648.0;
}

/*
 * Samples over full scale leave every integer voice as full scale of their
 * own sign, in each width, sign, byte order and channel count. In the byte
 * order that is not the host's, full scale left in the host's: 0x7fff as -129.
 */
static void test_cut_formats(void)
{
    struct st_sample s[ARRAY_SIZE(loud)];
    int nch, sign, swap, bits;
    size_t i;

    mixeng_conv_float[0][0](s, loud, ARRAY_SIZE(loud));
    for (nch = 0; nch < 2; nch++) {
        for (sign = 0; sign < 2; sign++) {
            for (swap = 0; swap < 2; swap++) {
                for (bits = 0; bits < 3; bits++) {
                    uint32_t out[ARRAY_SIZE(loud) * 2];
                    double step = 1.0 / (1 << ((8 << bits) - 1 > 24 ? 24 :
                                               (8 << bits) - 1));

                    mixeng_clip[nch][sign][swap][bits](out, s,
                                                       ARRAY_SIZE(loud));
                    for (i = 0; i < ARRAY_SIZE(loud) * (nch + 1); i++) {
                        double v = sample_of(out, i, 8 << bits, sign,
                                             swap && bits);

                        g_assert_cmpfloat(fabs(v - copysign(1, loud[i /
                                                   (nch + 1)])), <=, step);
                    }
                }
            }
        }
    }
}

/*
 * What a float voice's samples come to, through the engine's steps in the
 * order a playback voice's take them, and a recording's: converted, at a
 * volume, resampled, summed with the other voices' and cut. The volume's and
 * the resampler's products do not fit in 64 bits for a sample over full
 * scale, and turned its sign.
 */
static void test_loud_steps(void)
{
    static const double volume[] = { 1, 0.5, 1.0 / 255 };
    /* The voices summed, each at @loud. */
    static const int voices[] = { 1, 2, 16 };
    static const int outrate[] = { 48000, 48020, 44100 };
    size_t v, n, r, i, k;
    int j;

    for (v = 0; v < ARRAY_SIZE(volume); v++) {
        for (n = 0; n < ARRAY_SIZE(voices); n++) {
            for (r = 0; r < ARRAY_SIZE(outrate); r++) {
                for (i = 0; i < ARRAY_SIZE(loud); i++) {
                    struct mixeng_volume vol = {
                        .l = volume[v] * FULL_VOLUME,
                        .r = volume[v] * FULL_VOLUME,
                    };
                    struct st_sample mix[256] = { };
                    double want = loud[i] * volume[v] * voices[n];
                    double cut = MAX(-1, MIN(want, 1));
                    int16_t s16[2];
                    float f32[2];

                    for (j = 0; j < voices[n]; j++) {
                        void *rate = st_rate_start(48000, outrate[r]);
                        size_t isamp = 256, osamp = 200;
                        struct st_sample in[256];
                        float guest[512];

                        /* The two channels in opposite signs. */
                        for (k = 0; k < 256; k++) {
                            guest[2 * k] = loud[i];
                            guest[2 * k + 1] = -loud[i];
                        }
                        mixeng_conv_float[1][0](in, guest, 256);
                        mixeng_volume(in, 256, &vol);
                        st_rate_flow_mix(rate, in, mix, &isamp, &osamp);
                        g_assert_cmpuint(osamp, ==, 200);
                        st_rate_stop(rate);
                    }
                    /* Past the filter's start, a constant input. */
                    mixeng_clip_float[1][0](f32, mix + 150, 1);
                    g_assert_cmpfloat(fabs(f32[0] / want - 1), <, 0.0001);
                    g_assert_cmpfloat(fabs(f32[1] / want + 1), <, 0.0001);
                    mixeng_clip[1][1][0][1](s16, mix + 150, 1);
                    g_assert_cmpfloat(fabs(s16[0] / 32768.0 - cut), <, 0.0001);
                    g_assert_cmpfloat(fabs(s16[1] / 32768.0 + cut), <, 0.0001);
                }
            }
        }
    }
}

/*
 * No float a guest or a host may hand the engine comes out with its sign
 * turned, through a volume and a sum of 16 voices.
 */
static void test_any_float(void)
{
    static const float in[] = {
        1e3f, -1e3f, 1e9f, -1e9f, 1e30f, -1e30f, FLT_MAX, -FLT_MAX,
        INFINITY, -INFINITY,
    };
    struct mixeng_volume vol = { .l = FULL_VOLUME, .r = FULL_VOLUME };
    struct st_sample s;
    int16_t cut[2];
    size_t i;

    for (i = 0; i < ARRAY_SIZE(in); i++) {
        mixeng_conv_float[0][0](&s, &in[i], 1);
        mixeng_volume(&s, 1, &vol);
        s.l *= 16;
        s.r *= 16;
        mixeng_clip[1][1][0][1](cut, &s, 1);
        g_assert_cmpint(cut[0], ==, in[i] > 0 ? INT16_MAX : INT16_MIN);
        g_assert_cmpint(cut[1], ==, in[i] > 0 ? INT16_MAX : INT16_MIN);
    }
#ifndef FLOAT_MIXENG
    /* What is no number is silence; the float engine hands it on as it is. */
    mixeng_conv_float[0][0](&s, &(float){ NAN }, 1);
    g_assert_cmpint(s.l, ==, 0);
#endif
}

/*
 * A loud game's sound through a dsound voice's arithmetic: a macOS guest's
 * float mix of fourteen tones, 55 Hz to 15.8 kHz, its peak @db over full
 * scale, converted, at a volume, resampled at the rates dsound's trim sets,
 * and written as float or as 16 bits. Returns how far what the voice writes is
 * from the guest's own sound, cut at full scale where it is 16 bits, in dB of
 * it, and in @cut_db what the cut itself takes.
 */
static double dsound_path(double db, double volume, bool f32, double *cut_db)
{
    static const int hz[] = { 55, 110, 165, 277, 440, 659, 987, 1480, 2217,
                              3729, 5587, 8371, 11839, 15803 };
    /* The trim's offsets at 48 kHz, up to its 1000 ppm, half a second each. */
    static const int trim_hz[] = { 0, 20, 48, 7, -15, -48 };
    const size_t period = 4096, periods = 3 * 48000 / 4096;
    g_autofree float *guest = g_new(float, 2 * period);
    g_autofree struct st_sample *conv = g_new(struct st_sample, period);
    g_autofree struct st_sample *mix = g_new(struct st_sample, 2 * period);
    g_autofree float *out = g_new(float, 4 * period);
    struct mixeng_volume vol = {
        .l = volume * FULL_VOLUME, .r = volume * FULL_VOLUME,
    };
    double peak = 0, pos = 0, inc = 1, sig = 0, err = 0, cuts = 0, v;
    void *rate;
    size_t p, i, h;
    int trim = -1;

#define MIX(at) \
    ({ \
        double sum_ = 0; \
        for (h = 0; h < ARRAY_SIZE(hz); h++) { \
            sum_ += (h < 5 ? 1.0 : h < 10 ? 0.6 : 0.35) * \
                    sin(2 * M_PI * hz[h] * (at) / 48000 + h * h * 0.9); \
        } \
        sum_; \
    })
    for (i = 0; i < 48000; i++) {
        peak = MAX(peak, fabs(MIX(i)));
    }
    peak = pow(10, db / 20) / peak;

    st_rate_prepare_trim();
    rate = st_rate_start(48000, 48000);
    for (p = 0; p < periods; p++) {
        size_t isamp = period, osamp = 2 * period;
        int want = trim_hz[p * period * 2 / 48000];

        if (want != trim) {
            trim = want;
            st_rate_set_out_mhz(rate, 48000, (48000 + trim) * 1000LL);
            inc = (double)((48000ULL << 32) * 1000 /
                           ((48000 + trim) * 1000ULL)) / 4294967296.0;
        }
        for (i = 0; i < period; i++) {
            guest[2 * i] = MIX(p * period + i) * peak;
            guest[2 * i + 1] = -guest[2 * i];
        }
        mixeng_conv_float[1][0](conv, guest, period);
        mixeng_volume(conv, period, &vol);
        mixeng_clear(mix, 2 * period);
        st_rate_flow_mix(rate, conv, mix, &isamp, &osamp);
        g_assert_cmpuint(isamp, ==, period);
        if (f32) {
            mixeng_clip_float[1][0](out, mix, osamp);
        } else {
            g_autofree int16_t *s16 = g_new(int16_t, 2 * osamp);

            mixeng_clip[1][1][0][1](s16, mix, osamp);
            for (i = 0; i < 2 * osamp; i++) {
                out[i] = s16[i] / 32768.0f;
            }
        }
        for (i = 0; i < osamp; i++) {
            if (pos >= TAPS) {
                v = MIX(pos - DELAY) * peak * volume;
                if (!f32) {
                    cuts += (v - MAX(-1, MIN(v, 1))) * (v - MAX(-1, MIN(v, 1)));
                    v = MAX(-1, MIN(v, 1));
                }
                sig += v * v;
                err += MAX((out[2 * i] - v) * (out[2 * i] - v),
                           (out[2 * i + 1] + v) * (out[2 * i + 1] + v));
            }
            pos += inc;
        }
    }
#undef MIX
    st_rate_stop(rate);
    *cut_db = 10 * log10(cuts / sig + 1e-20);
    return 10 * log10(err / sig);
}

static void test_dsound_path(void)
{
    static const double db[] = { -6, 0, 3, 12 };
    static const double volume[] = { 1, 0.5 };
    size_t d, v;
    int f32;

    for (d = 0; d < ARRAY_SIZE(db); d++) {
        for (v = 0; v < ARRAY_SIZE(volume); v++) {
            for (f32 = 0; f32 < 2; f32++) {
                double cut_db, err = dsound_path(db[d], volume[v], f32,
                                                 &cut_db);

                g_test_message("peak %+.0f dB at volume %.1f to %s: %.1f dB "
                               "off the guest's own%s (the cut itself: %.1f "
                               "dB)", db[d], volume[v], f32 ? "f32" : "s16",
                               err, f32 ? "" : " cut at full scale", cut_db);
                /* 16 bits are cut short of up to a step, -65 dB of the
                 * quietest of these. */
                g_assert_cmpfloat(err, <, f32 ? -85 : -65);
            }
        }
    }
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

/*
 * A sound cut short leaves nothing at the start of the next: after
 * st_rate_forget() silence comes out as silence, in as many frames as before.
 */
static void test_forget(void)
{
    static const int rates[][2] = {
        { 48000, 48000 }, { 48000, 44100 }, { 44100, 48000 },
    };
    size_t r, i, kept, frames[2];
    int forget;

    for (r = 0; r < ARRAY_SIZE(rates); r++) {
        for (forget = 0; forget < 2; forget++) {
            g_autofree struct st_sample *in = tone(rates[r][0], 1000);
            g_autofree struct st_sample *none = g_new0(struct st_sample, 1000);
            g_autofree struct st_sample *out = g_new0(struct st_sample, 2000);
            void *rate = st_rate_start(rates[r][0], rates[r][1]);
            size_t isamp = 1000, osamp = 2000;

            st_rate_set_out_mhz(rate, rates[r][0],
                                (int64_t)rates[r][1] * 1000 + 20000);
            st_rate_flow(rate, in, out, &isamp, &osamp);
            g_assert_cmpuint(isamp, ==, 1000);
            if (forget) {
                st_rate_forget(rate);
            }
            isamp = 1000;
            osamp = 2000;
            st_rate_flow(rate, none, out, &isamp, &osamp);
            g_assert_cmpuint(isamp, ==, 1000);
            frames[forget] = osamp;
            for (i = 0, kept = 0; i < osamp; i++) {
                kept += out[i].l || out[i].r;
            }
            if (forget) {
                g_assert_cmpuint(kept, ==, 0);
            } else {
                g_assert_cmpuint(kept, >=, DELAY / 2);
            }
            st_rate_stop(rate);
        }
        g_assert_cmpuint(frames[0], ==, frames[1]);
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
    /* Each check says its own failure. */
    g_test_set_nonfatal_assertions();
    g_test_add_func("/audio/rate/trim-48k", test_trim_48k);
    g_test_add_func("/audio/rate/trim-equal-rates", test_trim_equal_rates);
    g_test_add_func("/audio/rate/untrimmed-copies", test_untrimmed_copies);
    g_test_add_func("/audio/rate/trim-midway", test_trim_midway);
    g_test_add_func("/audio/rate/trim-steps", test_trim_steps);
    g_test_add_func("/audio/rate/forget", test_forget);
    g_test_add_func("/audio/rate/tones", test_tones);
    g_test_add_func("/audio/rate/over-full-scale", test_over_full_scale);
    g_test_add_func("/audio/mixeng/cut-formats", test_cut_formats);
    g_test_add_func("/audio/mixeng/loud-steps", test_loud_steps);
    g_test_add_func("/audio/mixeng/any-float", test_any_float);
    g_test_add_func("/audio/mixeng/dsound-path", test_dsound_path);
    g_test_add_func("/audio/rate/cost", test_cost);
    return g_test_run();
}
