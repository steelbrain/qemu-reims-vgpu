/*
 * QEMU Mixing engine
 *
 * Copyright (c) 2004-2005 Vassili Karpov (malc)
 * Copyright (c) 1998 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "qemu/audio.h"
#include "qemu/queue.h"

#include "audio_int.h"
#ifdef FLOAT_MIXENG
#include "qemu/error-report.h"
#endif

/* 8 bit */
#define ENDIAN_CONVERSION natural
#define ENDIAN_CONVERT(v) (v)

/* Signed 8 bit */
#define BSIZE 8
#define ITYPE int
#define IN_MIN SCHAR_MIN
#define IN_MAX SCHAR_MAX
#define SIGNED
#define SHIFT 8
#include "mixeng_template.h"
#undef SIGNED
#undef IN_MAX
#undef IN_MIN
#undef BSIZE
#undef ITYPE
#undef SHIFT

/* Unsigned 8 bit */
#define BSIZE 8
#define ITYPE uint
#define IN_MIN 0
#define IN_MAX UCHAR_MAX
#define SHIFT 8
#include "mixeng_template.h"
#undef IN_MAX
#undef IN_MIN
#undef BSIZE
#undef ITYPE
#undef SHIFT

#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION

/* Signed 16 bit */
#define BSIZE 16
#define ITYPE int
#define IN_MIN SHRT_MIN
#define IN_MAX SHRT_MAX
#define SIGNED
#define SHIFT 16
#define ENDIAN_CONVERSION natural
#define ENDIAN_CONVERT(v) (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#define ENDIAN_CONVERSION swap
#define ENDIAN_CONVERT(v) bswap16 (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#undef SIGNED
#undef IN_MAX
#undef IN_MIN
#undef BSIZE
#undef ITYPE
#undef SHIFT

/* Unsigned 16 bit */
#define BSIZE 16
#define ITYPE uint
#define IN_MIN 0
#define IN_MAX USHRT_MAX
#define SHIFT 16
#define ENDIAN_CONVERSION natural
#define ENDIAN_CONVERT(v) (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#define ENDIAN_CONVERSION swap
#define ENDIAN_CONVERT(v) bswap16 (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#undef IN_MAX
#undef IN_MIN
#undef BSIZE
#undef ITYPE
#undef SHIFT

/* Signed 32 bit */
#define BSIZE 32
#define ITYPE int
#define IN_MIN INT32_MIN
#define IN_MAX INT32_MAX
#define SIGNED
#define SHIFT 32
#define ENDIAN_CONVERSION natural
#define ENDIAN_CONVERT(v) (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#define ENDIAN_CONVERSION swap
#define ENDIAN_CONVERT(v) bswap32 (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#undef SIGNED
#undef IN_MAX
#undef IN_MIN
#undef BSIZE
#undef ITYPE
#undef SHIFT

/* Unsigned 32 bit */
#define BSIZE 32
#define ITYPE uint
#define IN_MIN 0
#define IN_MAX UINT32_MAX
#define SHIFT 32
#define ENDIAN_CONVERSION natural
#define ENDIAN_CONVERT(v) (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#define ENDIAN_CONVERSION swap
#define ENDIAN_CONVERT(v) bswap32 (v)
#include "mixeng_template.h"
#undef ENDIAN_CONVERT
#undef ENDIAN_CONVERSION
#undef IN_MAX
#undef IN_MIN
#undef BSIZE
#undef ITYPE
#undef SHIFT

t_sample *mixeng_conv[2][2][2][3] = {
    {
        {
            {
                conv_natural_uint8_t_to_mono,
                conv_natural_uint16_t_to_mono,
                conv_natural_uint32_t_to_mono
            },
            {
                conv_natural_uint8_t_to_mono,
                conv_swap_uint16_t_to_mono,
                conv_swap_uint32_t_to_mono,
            }
        },
        {
            {
                conv_natural_int8_t_to_mono,
                conv_natural_int16_t_to_mono,
                conv_natural_int32_t_to_mono
            },
            {
                conv_natural_int8_t_to_mono,
                conv_swap_int16_t_to_mono,
                conv_swap_int32_t_to_mono
            }
        }
    },
    {
        {
            {
                conv_natural_uint8_t_to_stereo,
                conv_natural_uint16_t_to_stereo,
                conv_natural_uint32_t_to_stereo
            },
            {
                conv_natural_uint8_t_to_stereo,
                conv_swap_uint16_t_to_stereo,
                conv_swap_uint32_t_to_stereo
            }
        },
        {
            {
                conv_natural_int8_t_to_stereo,
                conv_natural_int16_t_to_stereo,
                conv_natural_int32_t_to_stereo
            },
            {
                conv_natural_int8_t_to_stereo,
                conv_swap_int16_t_to_stereo,
                conv_swap_int32_t_to_stereo,
            }
        }
    }
};

f_sample *mixeng_clip[2][2][2][3] = {
    {
        {
            {
                clip_natural_uint8_t_from_mono,
                clip_natural_uint16_t_from_mono,
                clip_natural_uint32_t_from_mono
            },
            {
                clip_natural_uint8_t_from_mono,
                clip_swap_uint16_t_from_mono,
                clip_swap_uint32_t_from_mono
            }
        },
        {
            {
                clip_natural_int8_t_from_mono,
                clip_natural_int16_t_from_mono,
                clip_natural_int32_t_from_mono
            },
            {
                clip_natural_int8_t_from_mono,
                clip_swap_int16_t_from_mono,
                clip_swap_int32_t_from_mono
            }
        }
    },
    {
        {
            {
                clip_natural_uint8_t_from_stereo,
                clip_natural_uint16_t_from_stereo,
                clip_natural_uint32_t_from_stereo
            },
            {
                clip_natural_uint8_t_from_stereo,
                clip_swap_uint16_t_from_stereo,
                clip_swap_uint32_t_from_stereo
            }
        },
        {
            {
                clip_natural_int8_t_from_stereo,
                clip_natural_int16_t_from_stereo,
                clip_natural_int32_t_from_stereo
            },
            {
                clip_natural_int8_t_from_stereo,
                clip_swap_int16_t_from_stereo,
                clip_swap_int32_t_from_stereo
            }
        }
    }
};

#ifdef FLOAT_MIXENG
#define CONV_NATURAL_FLOAT(x) (x)
#define CLIP_NATURAL_FLOAT(x) (x)
#else
/* macros to map [-1.f, 1.f] <-> [INT32_MIN, INT32_MAX + 1] */
static const float float_scale = (int64_t)INT32_MAX + 1;

/*
 * The most a sample is, 90 dB over full scale: a volume and the sum of many
 * voices leave it within 64 bits.
 */
#define SAMPLE_MAX (1LL << 46)

/*
 * A float sample keeps what is over full scale. One too large for the engine,
 * an infinity too, is SAMPLE_MAX with its own sign, where the processor's
 * conversion would give the least integer for either sign; not a number is
 * silence.
 */
static inline int64_t sample_from_float(float x)
{
    float v = x * float_scale;

    if (v >= -(float)SAMPLE_MAX && v <= (float)SAMPLE_MAX) {
        return v;
    }
    return v > 0 ? SAMPLE_MAX : v < 0 ? -SAMPLE_MAX : 0;
}
#define CONV_NATURAL_FLOAT(x) sample_from_float(x)

#ifdef RECIPROCAL
static const float float_scale_reciprocal = 1.f / ((int64_t)INT32_MAX + 1);
#define CLIP_NATURAL_FLOAT(x) ((x) * float_scale_reciprocal)
#else
#define CLIP_NATURAL_FLOAT(x) ((x) / float_scale)
#endif
#endif

#define F32_TO_F32S(v) \
    bswap32((union { uint32_t i; float f; }){ .f = (v) }.i)
#define F32S_TO_F32(v) \
    ((union { uint32_t i; float f; }){ .i = bswap32(v) }.f)

static void conv_natural_float_to_mono(struct st_sample *dst, const void *src,
                                       int samples)
{
    const float *in = src;

    while (samples--) {
        dst->r = dst->l = CONV_NATURAL_FLOAT(*in++);
        dst++;
    }
}

static void conv_swap_float_to_mono(struct st_sample *dst, const void *src,
                                    int samples)
{
    const uint32_t *in_f32s = src;

    while (samples--) {
        dst->r = dst->l = CONV_NATURAL_FLOAT(F32S_TO_F32(*in_f32s++));
        dst++;
    }
}

static void conv_natural_float_to_stereo(struct st_sample *dst, const void *src,
                                         int samples)
{
    const float *in = src;

    while (samples--) {
        dst->l = CONV_NATURAL_FLOAT(*in++);
        dst->r = CONV_NATURAL_FLOAT(*in++);
        dst++;
    }
}

static void conv_swap_float_to_stereo(struct st_sample *dst, const void *src,
                                      int samples)
{
    const uint32_t *in_f32s = src;

    while (samples--) {
        dst->l = CONV_NATURAL_FLOAT(F32S_TO_F32(*in_f32s++));
        dst->r = CONV_NATURAL_FLOAT(F32S_TO_F32(*in_f32s++));
        dst++;
    }
}

t_sample *mixeng_conv_float[2][2] = {
    {
        conv_natural_float_to_mono,
        conv_swap_float_to_mono,
    },
    {
        conv_natural_float_to_stereo,
        conv_swap_float_to_stereo,
    }
};

static void clip_natural_float_from_mono(void *dst, const struct st_sample *src,
                                         int samples)
{
    float *out = dst;

    while (samples--) {
        *out++ = CLIP_NATURAL_FLOAT(src->l + src->r);
        src++;
    }
}

static void clip_swap_float_from_mono(void *dst, const struct st_sample *src,
                                      int samples)
{
    uint32_t *out_f32s = dst;

    while (samples--) {
        *out_f32s++ = F32_TO_F32S(CLIP_NATURAL_FLOAT(src->l + src->r));
        src++;
    }
}

static void clip_natural_float_from_stereo(
    void *dst, const struct st_sample *src, int samples)
{
    float *out = dst;

    while (samples--) {
        *out++ = CLIP_NATURAL_FLOAT(src->l);
        *out++ = CLIP_NATURAL_FLOAT(src->r);
        src++;
    }
}

static void clip_swap_float_from_stereo(
    void *dst, const struct st_sample *src, int samples)
{
    uint32_t *out_f32s = dst;

    while (samples--) {
        *out_f32s++ = F32_TO_F32S(CLIP_NATURAL_FLOAT(src->l));
        *out_f32s++ = F32_TO_F32S(CLIP_NATURAL_FLOAT(src->r));
        src++;
    }
}

f_sample *mixeng_clip_float[2][2] = {
    {
        clip_natural_float_from_mono,
        clip_swap_float_from_mono,
    },
    {
        clip_natural_float_from_stereo,
        clip_swap_float_from_stereo,
    }
};

void audio_sample_to_uint64(const st_sample *sample, int pos,
                            uint64_t *left, uint64_t *right)
{
#ifdef FLOAT_MIXENG
    error_report(
        "Coreaudio and floating point samples are not supported by replay yet");
    abort();
#else
    sample += pos;
    *left = sample->l;
    *right = sample->r;
#endif
}

void audio_sample_from_uint64(st_sample *sample, int pos,
                            uint64_t left, uint64_t right)
{
#ifdef FLOAT_MIXENG
    error_report(
        "Coreaudio and floating point samples are not supported by replay yet");
    abort();
#else
    sample += pos;
    sample->l = left;
    sample->r = right;
#endif
}

/*
 * August 21, 1998
 * Copyright 1998 Fabrice Bellard.
 *
 * [Rewrote completely the code of Lance Norskog And Sundry
 * Contributors with a more efficient algorithm.]
 *
 * This source code is freely redistributable and may be used for
 * any purpose.  This copyright notice must be maintained.
 * Lance Norskog And Sundry Contributors are not responsible for
 * the consequences of using this software.
 */

/*
 * Sound Tools rate change effect file.
 */
/*
 * Band-limited interpolation.
 *
 * An output frame is the input at the frame's position, through a low-pass
 * filter of RATE_TAPS input frames: a sinc cut at half the lower of the two
 * rates, in a Kaiser window. Interpolating between the two nearest input
 * frames instead puts mirror images of the input's upper octaves into the
 * output: a tone of 10 kHz at 48 kHz came out with a distortion of 8 % of its
 * level (-22 dB) and 1.3 dB too quiet, at any output rate but the input's
 * own. Through this filter what is not the tone stays 94 dB below it or more
 * up to 19.5 kHz, at 44.1 and at 48 kHz.
 *
 * The filter is kept at RATE_PHASES positions between two input frames, and
 * taken between the nearest two of them. The filter of a cut is made once, in
 * about 0.6 ms, as the first voice that needs it opens: dsound's always do,
 * for their trim, and others where the guest's rate is not the host voice's.
 * A second of stereo then takes 1 ms (both on a laptop processor of 2023).
 * The filter delays the output by RATE_DELAY input frames, 0.65 ms at 48 kHz.
 * The input frames read and the output frames made are those of an
 * interpolation between two frames: an output frame takes the frame at its
 * position's end, @ipos, as its newest.
 */
#define RATE_TAPS 64
#define RATE_PHASES 256
#define RATE_DELAY (RATE_TAPS / 2 - 1)
#define RATE_KAISER_BETA 9.0

/* The filters made, one for each cut, kept for the next voice to need it. */
typedef struct RateFilter {
    double cut;
    float taps[RATE_PHASES + 1][RATE_TAPS];
    QSLIST_ENTRY(RateFilter) next;
} RateFilter;

static QSLIST_HEAD(, RateFilter) rate_filters =
    QSLIST_HEAD_INITIALIZER(rate_filters);

/* Private data */
struct rate {
    uint64_t opos;
    uint64_t opos_inc;
    uint32_t ipos;              /* position in the input stream (integer) */
    /* The cut of the filter, of half the input's rate; the filter, once used */
    double cut;
    const RateFilter *filter;
    /*
     * The last RATE_TAPS input frames, the oldest at @oldest, twice over, so
     * that they lie in a row from there.
     */
    unsigned oldest;
    float l[2 * RATE_TAPS];
    float r[2 * RATE_TAPS];
    /* Set by st_rate_set_out_mhz(): the rate interpolates from then on. */
    bool trimmed;
    /* The rate has copied input, whose last frames it kept. */
    bool copied;
};

/* Whether @rate copies its input, its rates being equal and never trimmed. */
static inline bool st_rate_copies(const struct rate *rate)
{
    return rate->opos_inc == 1ULL << 32 && !rate->trimmed;
}

/* The modified Bessel function of the first kind and order zero. */
static double rate_bessel_i0(double x)
{
    double sum = 1, term = 1;
    int k;

    for (k = 1; term > sum * 1e-12; k++) {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
    }
    return sum;
}

static const RateFilter *rate_filter(double cut)
{
    const double half = RATE_TAPS / 2;
    RateFilter *f;
    int p, k;

    QSLIST_FOREACH(f, &rate_filters, next) {
        if (f->cut == cut) {
            return f;
        }
    }

    f = g_new(RateFilter, 1);
    f->cut = cut;
    for (p = 0; p <= RATE_PHASES; p++) {
        double taps[RATE_TAPS], sum = 0;

        for (k = 0; k < RATE_TAPS; k++) {
            /* The tap's distance from the output frame's position. */
            double x = k - RATE_DELAY - (double)p / RATE_PHASES;
            double w = 1 - (x / half) * (x / half);

            taps[k] = w > 0 ? rate_bessel_i0(RATE_KAISER_BETA * sqrt(w)) : 0;
            if (x != 0) {
                taps[k] *= sin(M_PI * cut * x) / (M_PI * cut * x);
            }
            sum += taps[k];
        }
        /* A constant input comes out as it is, at every position. */
        for (k = 0; k < RATE_TAPS; k++) {
            f->taps[p][k] = taps[k] / sum;
        }
    }
    QSLIST_INSERT_HEAD(&rate_filters, f, next);
    return f;
}

/* Take @in as the newest of the input frames kept. */
static inline void rate_keep(struct rate *rate, const struct st_sample *in)
{
    unsigned i = rate->oldest;

    rate->l[i] = rate->l[i + RATE_TAPS] = in->l;
    rate->r[i] = rate->r[i + RATE_TAPS] = in->r;
    rate->oldest = (i + 1) % RATE_TAPS;
}

/*
 * The rate copied @n frames from @in: it keeps their last, for a trim that
 * starts later (st_rate_set_out_mhz).
 */
static inline void rate_copied(struct rate *rate, const struct st_sample *in,
                               size_t n)
{
    size_t i;

    for (i = n > RATE_TAPS ? n - RATE_TAPS : 0; i < n; i++) {
        rate_keep(rate, &in[i]);
    }
    rate->copied |= n > 0;
}

/*
 * The output frame at @frac, in 1/2^32 of the way from the newest input frame
 * kept to the one after it, @next.
 */
static inline struct st_sample rate_interpolate(struct rate *rate,
                                                uint32_t frac,
                                                const struct st_sample *next)
{
    float *l = rate->l + rate->oldest + 1;
    float *r = rate->r + rate->oldest + 1;
    double at = (double)frac * RATE_PHASES / 4294967296.0;
    int j, k, p = at;
    float between = at - p;
    const float *t0 = rate->filter->taps[p];
    const float *t1 = rate->filter->taps[p + 1];
    /* Four sums a channel, which the processor takes side by side. */
    float suml[4] = { 0 }, sumr[4] = { 0 };
    struct st_sample out;

    /* Where rate_keep() puts @next once it is read, too. */
    l[RATE_TAPS - 1] = next->l;
    r[RATE_TAPS - 1] = next->r;

    for (k = 0; k < RATE_TAPS; k += 4) {
        for (j = 0; j < 4; j++) {
            float t = t0[k + j] + (t1[k + j] - t0[k + j]) * between;

            suml[j] += t * l[k + j];
            sumr[j] += t * r[k + j];
        }
    }
#ifdef FLOAT_MIXENG
    out.l = (suml[0] + suml[1]) + (suml[2] + suml[3]);
    out.r = (sumr[0] + sumr[1]) + (sumr[2] + sumr[3]);
#else
    out.l = llrintf((suml[0] + suml[1]) + (suml[2] + suml[3]));
    out.r = llrintf((sumr[0] + sumr[1]) + (sumr[2] + sumr[3]));
#endif
    return out;
}

/*
 * Make the filter of a rate that is trimmed though its rates are equal, ahead
 * of st_rate_set_out_mhz(), which is called while audio flows.
 */
void st_rate_prepare_trim(void)
{
    rate_filter(1);
}

/*
 * Prepare processing.
 */
void *st_rate_start (int inrate, int outrate)
{
    struct rate *rate = g_new0(struct rate, 1);

    /* increment */
    rate->opos_inc = ((uint64_t) inrate << 32) / outrate;
    /*
     * The trim's rates, within 0.1 % of the one made, keep the filter: the
     * cut follows only the rates the voice is made with.
     */
    rate->cut = outrate < inrate ? (double)outrate / inrate : 1;
    if (!st_rate_copies(rate)) {
        rate->filter = rate_filter(rate->cut);
    }
    return rate;
}

#define NAME st_rate_flow_mix
#define OP(a, b) a += b
#include "rate_template.h"

#define NAME st_rate_flow
#define OP(a, b) a = b
#include "rate_template.h"

void st_rate_stop (void *opaque)
{
    g_free (opaque);
}

/*
 * @opaque's input begins anew: the filter forgets the RATE_DELAY frames it
 * still holds back, which would come out ahead of the new sound. Its
 * position, and so the frames it takes and gives, stay as they are.
 */
void st_rate_forget(void *opaque)
{
    struct rate *rate = opaque;

    memset(rate->l, 0, sizeof(rate->l));
    memset(rate->r, 0, sizeof(rate->r));
}

/*
 * From now on @opaque resamples its input of @inrate Hz to @outrate_mhz
 * millihertz of output. The interpolation goes on from where it stands, so
 * the output has no step where the rate changes. A rate set this way
 * interpolates from then on, even where its rates come out equal: going back
 * to copying would drop the input frames the filter delays.
 *
 * A rate that has copied its input goes on from the input frame after the
 * last it copied, with no step. The filter takes RATE_DELAY frames past that
 * one, so the output falls short by as many, once.
 */
void st_rate_set_out_mhz(void *opaque, int inrate, int64_t outrate_mhz)
{
    struct rate *rate = opaque;

    if (st_rate_copies(rate) && rate->copied) {
        /* The output's position is RATE_DELAY frames past the frame it is. */
        rate->ipos = 1;
        rate->opos = (uint64_t)(1 + RATE_DELAY) << 32;
    }
    rate->opos_inc = ((uint64_t)inrate << 32) * 1000 / (uint64_t)outrate_mhz;
    rate->trimmed = true;
    if (!rate->filter) {
        rate->filter = rate_filter(rate->cut);
    }
}

/**
 * st_rate_frames_out() - returns the number of frames the resampling code
 * generates from frames_in frames
 *
 * @opaque: pointer to struct rate
 * @frames_in: number of frames
 *
 * When upsampling, there may be more than one correct result. In this case,
 * the function returns the maximum number of output frames the resampling
 * code can generate.
 */
uint32_t st_rate_frames_out(void *opaque, uint32_t frames_in)
{
    struct rate *rate = opaque;
    uint64_t opos_end, opos_delta;
    uint32_t ipos_end;
    uint32_t frames_out;

    if (st_rate_copies(rate)) {
        return frames_in;
    }

    /* no output frame without at least one input frame */
    if (!frames_in) {
        return 0;
    }

    /* last frame read was at rate->ipos - 1 */
    ipos_end = rate->ipos - 1 + frames_in;
    opos_end = (uint64_t)ipos_end << 32;

    /* last frame written was at rate->opos - rate->opos_inc */
    if (opos_end + rate->opos_inc <= rate->opos) {
        return 0;
    }
    opos_delta = opos_end - rate->opos + rate->opos_inc;
    frames_out = opos_delta / rate->opos_inc;

    return opos_delta % rate->opos_inc ? frames_out : frames_out - 1;
}

/**
 * st_rate_frames_in() - returns the number of frames needed to
 * get frames_out frames after resampling
 *
 * @opaque: pointer to struct rate
 * @frames_out: number of frames
 *
 * When downsampling, there may be more than one correct result. In this
 * case, the function returns the maximum number of input frames needed.
 */
uint32_t st_rate_frames_in(void *opaque, uint32_t frames_out)
{
    struct rate *rate = opaque;
    uint64_t opos_start, opos_end;
    uint32_t ipos_start, ipos_end;

    if (st_rate_copies(rate)) {
        return frames_out;
    }

    if (frames_out) {
        opos_start = rate->opos;
        ipos_start = rate->ipos;
    } else {
        uint64_t offset;

        /* add offset = ceil(opos_inc) to opos and ipos to avoid an underflow */
        offset = (rate->opos_inc + (1ULL << 32) - 1) & ~((1ULL << 32) - 1);
        opos_start = rate->opos + offset;
        ipos_start = rate->ipos + (offset >> 32);
    }
    /* last frame written was at opos_start - rate->opos_inc */
    opos_end = opos_start - rate->opos_inc + rate->opos_inc * frames_out;
    ipos_end = (opos_end >> 32) + 1;

    /* last frame read was at ipos_start - 1 */
    return ipos_end + 1 > ipos_start ? ipos_end + 1 - ipos_start : 0;
}

void mixeng_clear (struct st_sample *buf, int len)
{
    memset (buf, 0, len * sizeof (struct st_sample));
}

#ifndef FLOAT_MIXENG
/*
 * @v at a volume of @vol, in 1/2^32, at most 1. The product of the two does
 * not fit in 64 bits for a sample over full scale (2^31), which float voices
 * have: it came out with its sign turned, a crack at each loud peak. The
 * volume is taken in 1/2^16 instead, within 0.4 % of its least step, and a
 * sample is within SAMPLE_MAX, so theirs fits. A volume of 1 changes nothing.
 */
static inline int64_t mixeng_scale(int64_t v, int64_t vol)
{
    return (v * (vol >> 16)) >> 16;
}
#endif

void mixeng_volume (struct st_sample *buf, int len, struct mixeng_volume *vol)
{
    if (vol->mute) {
        mixeng_clear (buf, len);
        return;
    }

    while (len--) {
#ifdef FLOAT_MIXENG
        buf->l = buf->l * vol->l;
        buf->r = buf->r * vol->r;
#else
        buf->l = mixeng_scale(buf->l, vol->l);
        buf->r = mixeng_scale(buf->r, vol->r);
#endif
        buf += 1;
    }
}
