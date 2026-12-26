/*
 * The DirectSound audio driver's playback buffer arithmetic and the trim of
 * its playback rate (audio/dsound-ring.h), which audio/dsoundaudio.c builds
 * with on Windows alone, held on any host.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "audio/dsound-ring.h"

/*
 * The reserve past the write cursor is 60 ms of whole frames, as far as the
 * play cursor at most: 2646 frames at 44100 Hz in the default 185.76 ms
 * buffer of 16-bit stereo, not half the buffer. A voice whose trim keeps more
 * is placed there, 105 ms at most.
 */
static void test_reserve(void)
{
    g_assert_cmpuint(dsound_reserve(44100, 4, 32768, 1000, 15000),
                     ==, 2646 * 4);
    g_assert_cmpuint(dsound_reserve(48000, 4, 32768, 0, 15000), ==, 2880 * 4);
    g_assert_cmpuint(dsound_reserve(48000, 4, 32768, 0, 65000), ==, 3120 * 4);
    g_assert_cmpuint(dsound_reserve(48000, 4, 32768, 0, DSOUND_KEEP_MAX_US),
                     ==, 5040 * 4);
    /* A buffer too short for it: a frame short of the play cursor. */
    g_assert_cmpuint(dsound_reserve(48000, 6, 6000, 1002, 15000), ==, 4992);
    g_assert_cmpuint(dsound_reserve(44100, 4, 32768, 32764, 15000), ==, 0);
}

/*
 * Whatever the write cursor's lead, a buffer shorter than the reserve leaves
 * the voice a frame to write at least: 16-bit stereo at 48000 Hz in buffers
 * of 5.33, 10.67, 21.33 and 90 ms. A buffer the reserve filled to the play
 * cursor had none free, and was never written.
 */
static void test_reserve_room(void)
{
    static const size_t sizes[] = { 1024, 2048, 4096, 17280 };
    size_t i, lead;

    for (i = 0; i < ARRAY_SIZE(sizes); i++) {
        for (lead = 0; lead < sizes[i]; lead += 4) {
            g_assert_cmpuint(lead + dsound_reserve(48000, 4, sizes[i], lead,
                                                   DSOUND_KEEP_MAX_US),
                             <=, sizes[i] - 4);
        }
    }
}

/*
 * The cursors in whole frames: the play cursor back to its frame's start,
 * the write cursor on to the next frame's, wrapping at the buffer's end.
 */
static void test_cursor_frames(void)
{
    g_assert_cmpuint(dsound_play_frame(4099, 4), ==, 4096);
    g_assert_cmpuint(dsound_play_frame(4096, 4), ==, 4096);
    g_assert_cmpuint(dsound_write_frame(4097, 4, 32768), ==, 4100);
    g_assert_cmpuint(dsound_write_frame(4100, 4, 32768), ==, 4100);
    g_assert_cmpuint(dsound_write_frame(32767, 4, 32768), ==, 0);
    g_assert_cmpuint(dsound_write_frame(5, 6, 6000), ==, 6);
}

/*
 * What the play cursor passed leaves the rest to play; nothing where it
 * passed all of it, or where three quarters of a turn went by since.
 */
static void test_filled_after(void)
{
    const int64_t turn = 185760000;
    const int64_t ms = 1000000;

    g_assert_cmpuint(dsound_filled_after(8000, 3000, 10 * ms, turn), ==, 5000);
    g_assert_cmpuint(dsound_filled_after(8000, 8000, 10 * ms, turn), ==, 0);
    g_assert_cmpuint(dsound_filled_after(8000, 9000, 10 * ms, turn), ==, 0);
    g_assert_cmpuint(dsound_filled_after(8000, 3000, turn / 4 * 3 - 1, turn),
                     ==, 5000);
    g_assert_cmpuint(dsound_filled_after(8000, 3000, turn / 4 * 3, turn),
                     ==, 0);
}

/*
 * A voice under its trim, as a Windows host plays an x86-64 macOS guest's
 * sound: the guest posts 4096 frames of 48 kHz (85.33 ms) at a time, each
 * post on its 41.67 ms grid, and the voice's 44100 Hz DirectSound buffer
 * starts 60 ms of reserve past the write cursor. The host's device takes the
 * audio @drift_hz past the voice's frequency, and the trim's offset more.
 * Reads come every 10 ms and at each post. Until the first post the write
 * position keeps its place; after it, a read whose margin past the write
 * cursor is below 0 is a gap, which places the write position 60 ms, or what
 * the trim keeps, past the write cursor again. Each @late_s s, where that is
 * not 0, the main loop wakes late, and reads and posts wait for it: by 55, 90,
 * 70 and 80 ms in turn. Over @secs s from a grid phase of @phase_ns, it
 * reports the gaps, those of the run's last half, the margin's least there,
 * and the offset at its end.
 */
typedef struct {
    unsigned gaps;
    unsigned late_gaps;
    double least_ms;
    int offset_hz;
} TrimRun;

static TrimRun trim_run_late(double drift_hz, int secs, int64_t phase_ns,
                             int late_s)
{
    static const double late_ms[] = { 55, 90, 70, 80 };
    const double period_ms = 4096 * 1000.0 / 48000, grid_ms = 1000.0 / 24;
    const double reserve_ms = 60, freq = 44100;
    AudioTrim t;
    TrimRun r = { .least_ms = 1e9 };
    double margin = reserve_ms, now = 0, next_read = 10;
    int64_t k = 0, late = 1;

    audio_trim_init(&t, 44100);
    t.keep_max_us = DSOUND_KEEP_MAX_US;
    audio_trim_restart(&t);
    while (now < secs * 1000.0) {
        /* Post k, on the first line of the grid past its audio's place. */
        double post = (int64_t)((k * period_ms + phase_ns / 1e6) / grid_ms + 1)
                      * grid_ms;
        double at = MIN(post, next_read);
        bool is_post = post <= next_read;

        if (late_s) {
            /* The late wake @late, and what comes while it lasts. */
            double from = late * late_s * 1000.0;
            double to = from + late_ms[(late - 1) % ARRAY_SIZE(late_ms)];

            if (at >= to) {
                late++;
            } else if (at >= from) {
                at = to;
            }
            at = MAX(at, now);
        }
        margin -= (at - now) * (freq + drift_hz + t.offset_hz) / freq;
        now = at;
        if (!k) {
            /* Until audio comes, the write position keeps its place. */
            margin = reserve_ms;
            audio_trim_restart(&t);
        } else if (margin < 0) {
            r.gaps++;
            r.late_gaps += now >= secs * 500.0;
            audio_trim_gap(&t);
            margin = MAX(reserve_ms, t.keep_us / 1000.0);
        } else {
            audio_trim_read(&t, (int64_t)(now * 1e6),
                             (int64_t)(margin * 1000));
        }
        if (now >= secs * 500.0) {
            r.least_ms = MIN(r.least_ms, margin);
        }
        if (is_post) {
            margin += period_ms;
            k++;
        } else {
            next_read += 10;
        }
    }
    r.offset_hz = t.offset_hz;
    return r;
}

/* The same, on a host that is on time. */
static TrimRun trim_run(double drift_hz, int secs, int64_t phase_ns)
{
    return trim_run_late(drift_hz, secs, phase_ns, 0);
}

/*
 * The reserve's rest is trimmed: from 60 ms past the write cursor, the margin
 * comes down to about what is kept at its least, with no gap, and the offset
 * back to the drift's alone, whatever the grid's phase at the start.
 */
static void test_trim_level(void)
{
    int64_t phase;

    for (phase = 0; phase < 41666666; phase += 8333333) {
        TrimRun r = trim_run(0, 600, phase);

        g_assert_cmpuint(r.gaps, ==, 0);
        g_assert_cmpfloat(r.least_ms, >=, AUDIO_TRIM_KEEP_US / 1000.0 - 3);
        g_assert_cmpfloat(r.least_ms, <=, AUDIO_TRIM_KEEP_US / 1000.0 + 3);
        g_assert_cmpint(r.offset_hz, >=, -1);
        g_assert_cmpint(r.offset_hz, <=, 1);
    }
}

/*
 * A device that plays 10 Hz (227 ppm) fast or slow: no gap where it is
 * fast, no fill that grows where it is slow, and an offset that matches it.
 * Without the trim, a fast device eats the reserve's margin in minutes.
 */
static void test_trim_drift(void)
{
    int drift;

    for (drift = -10; drift <= 10; drift += 20) {
        TrimRun r = trim_run(drift, 1200, 20833333);

        g_assert_cmpuint(r.gaps, ==, 0);
        g_assert_cmpfloat(r.least_ms, >=, AUDIO_TRIM_KEEP_US / 1000.0 - 5);
        g_assert_cmpfloat(r.least_ms, <=, AUDIO_TRIM_KEEP_US / 1000.0 + 5);
        g_assert_cmpint(r.offset_hz, >=, -drift - 2);
        g_assert_cmpint(r.offset_hz, <=, -drift + 2);
    }
}

/*
 * A host that wakes QEMU up to 90 ms late each 20 s, for an hour: the gaps
 * teach the voice what to keep, and the last half hour has none. With no more
 * than 45 ms to keep, that half hour had eleven.
 */
static void test_trim_late(void)
{
    int64_t phase;

    for (phase = 0; phase < 41666666; phase += 20833333) {
        TrimRun r = trim_run_late(0, 3600, phase, 20);

        g_assert_cmpuint(r.gaps, >=, 1);
        g_assert_cmpuint(r.gaps, <=, 8);
        g_assert_cmpuint(r.late_gaps, ==, 0);
    }
}

/*
 * The drift is the slope of the buckets' least margins, with what the offset
 * played out added back: margins that fall 2268 us a minute against a
 * 44100 Hz voice are a device 0.84 Hz fast, whatever the offset was.
 */
static void test_trim_slope(void)
{
    AudioTrim t;
    int64_t ns;

    audio_trim_init(&t, 44100);
    audio_trim_restart(&t);
    for (ns = 0; ns <= 70 * 1000000000LL; ns += 10000000) {
        /* 37.8 us a second: the margin falls, its offset playing out none. */
        audio_trim_read(&t, ns, 40000 - ns / 1000 * 378 / 10000000 -
                                 t.played_hz_ns / 44100000);
    }
    g_assert_cmpint(t.drift_mhz, >=, 1667 - 50);
    g_assert_cmpint(t.drift_mhz, <=, 1667 + 50);
}

/*
 * The offset is 1 Hz for each millisecond the level stands from the margin
 * kept, within 1000 ppm of the voice's frequency.
 */
static void test_trim_clamp(void)
{
    AudioTrim t;
    int64_t ns;

    audio_trim_init(&t, 44100);
    audio_trim_restart(&t);
    for (ns = 0; ns <= 10 * 1000000000LL; ns += 10000000) {
        audio_trim_read(&t, ns, 500000);
    }
    g_assert_cmpint(t.offset_hz, ==, 44);
    audio_trim_init(&t, 48000);
    audio_trim_restart(&t);
    for (ns = 0; ns <= 10 * 1000000000LL; ns += 10000000) {
        audio_trim_read(&t, ns, 0);
    }
    g_assert_cmpint(t.offset_hz, ==, -15);
}

/*
 * A gap keeps 10 ms more, up to 45 ms, or to 105 ms for a DirectSound voice,
 * and starts the buckets again; the drift stays, and the offset is the drift's
 * alone until the level is known.
 */
static void test_trim_gap(void)
{
    AudioTrim t;
    int i;

    audio_trim_init(&t, 44100);
    t.drift_mhz = 7400;
    audio_trim_gap(&t);
    g_assert_cmpint(t.keep_us, ==, 25000);
    g_assert_cmpuint(t.buckets, ==, 0);
    g_assert_cmpint(t.offset_hz, ==, -7);
    audio_trim_gap(&t);
    audio_trim_gap(&t);
    audio_trim_gap(&t);
    g_assert_cmpint(t.keep_us, ==, 45000);
    g_assert_cmpint(t.drift_mhz, ==, 7400);

    audio_trim_init(&t, 44100);
    t.keep_max_us = DSOUND_KEEP_MAX_US;
    for (i = 0; i < 8; i++) {
        audio_trim_gap(&t);
    }
    g_assert_cmpint(t.keep_us, ==, 95000);
    audio_trim_gap(&t);
    audio_trim_gap(&t);
    g_assert_cmpint(t.keep_us, ==, 105000);
}

/*
 * The sound after a gap rises from silence over the fade, however the writes
 * cut it, in both sample types, and what follows the fade is left alone.
 */
static void test_fade_in(void)
{
    float f[2 * 6];
    int16_t s[2 * 6];
    size_t left;
    int i;

    for (i = 0; i < 12; i++) {
        f[i] = i % 2 ? -1.0f : 1.0f;
        s[i] = i % 2 ? -32768 : 32000;
    }
    left = dsound_fade_in(f, 3, 2, true, 4, 4);
    g_assert_cmpuint(left, ==, 1);
    left = dsound_fade_in(f + 6, 3, 2, true, left, 4);
    g_assert_cmpuint(left, ==, 0);
    g_assert_cmpuint(dsound_fade_in(s, 6, 2, false, 4, 4), ==, 0);
    for (i = 0; i < 6; i++) {
        float level = MIN(i, 4) / 4.0f;

        g_assert_cmpfloat(f[2 * i], ==, level);
        g_assert_cmpfloat(f[2 * i + 1], ==, -level);
        g_assert_cmpint(s[2 * i], ==, (int)(32000 * level));
        g_assert_cmpint(s[2 * i + 1], ==, (int)(-32768 * level));
    }
    g_assert_cmpuint(dsound_fade_in(f, 0, 2, true, 4, 4), ==, 4);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    /* Each computation says its own failure. */
    g_test_set_nonfatal_assertions();
    g_test_add_func("/dsound-ring/reserve", test_reserve);
    g_test_add_func("/dsound-ring/reserve_room", test_reserve_room);
    g_test_add_func("/dsound-ring/cursor_frames", test_cursor_frames);
    g_test_add_func("/dsound-ring/filled_after", test_filled_after);
    g_test_add_func("/dsound-ring/trim_level", test_trim_level);
    g_test_add_func("/dsound-ring/trim_drift", test_trim_drift);
    g_test_add_func("/dsound-ring/trim_late", test_trim_late);
    g_test_add_func("/dsound-ring/trim_slope", test_trim_slope);
    g_test_add_func("/dsound-ring/trim_clamp", test_trim_clamp);
    g_test_add_func("/dsound-ring/trim_gap", test_trim_gap);
    g_test_add_func("/dsound-ring/fade_in", test_fade_in);
    return g_test_run();
}
