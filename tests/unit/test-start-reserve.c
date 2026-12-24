/*
 * The silence a playback voice plays before its guest's first samples
 * (audio/start-reserve.h), over the posts of a macOS guest.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "audio/start-reserve.h"

#define FREQ 48000
#define PERIOD 4096

/*
 * When a 26.7.2 x86-64 guest posted the first 45 periods of a sound, in us
 * from the first: two of them 125 ms after the one before.
 */
static const int posts[] = {
    0, 83286, 166583, 249930, 333254, 416606, 499365, 583376, 665698, 750025,
    833310, 915783, 1000011, 1083334, 1166707, 1250093, 1333358, 1416630,
    1499839, 1583183, 1708474, 1791712, 1874999, 1957285, 2041572, 2124882,
    2207761, 2291704, 2375029, 2458754, 2542018, 2625761, 2708403, 2792225,
    2875357, 2958437, 3042079, 3125448, 3207612, 3291715, 3375050, 3500070,
    3583432, 3666739, 3749968,
};

/*
 * Play the posts, those from the 20th on @late_us later than they came, in
 * cycles of @cycle frames, the first @phase_us after the first post, with the
 * reserve or without it. Returns the breaks: the times the voice ran out
 * before the last post was played. @wait_us is the most a period's first
 * frame waited from its post to the cycle that took it.
 */
static int play(size_t cycle, int64_t phase_us, int late_us, bool reserve,
                int64_t *wait_us)
{
    AudioStartReserve r = { };
    size_t taken = 0, all = PERIOD * ARRAY_SIZE(posts);
    int64_t at;
    int breaks = 0;
    bool dry = false;

    *wait_us = 0;
    for (at = phase_us; taken < all; at += (int64_t)cycle * 1000000 / FREQ) {
        size_t want = cycle, posted = 0, i;

        for (i = 0; i < ARRAY_SIZE(posts); i++) {
            posted += posts[i] + (i >= 20 ? late_us : 0) <= at ? PERIOD : 0;
        }
        /* As PipeWire asks again for what a voice left of a cycle. */
        while (want) {
            size_t held = posted - taken, give = 0, silence = 0;

            if (reserve) {
                silence = audio_start_reserve(&r, FREQ, held, want, 0);
            } else if (!held) {
                silence = want;
            }
            if (!silence) {
                give = MIN(held, want);
                for (i = 0; i < ARRAY_SIZE(posts); i++) {
                    if (i * PERIOD >= taken && i * PERIOD < taken + give) {
                        *wait_us = MAX(*wait_us, at - posts[i]);
                    }
                }
            }
            if (!held && taken && taken < all && !dry) {
                breaks++;
            }
            dry = !held;
            taken += give;
            want -= silence + give;
        }
    }
    return breaks;
}

static const size_t cycles[] = { 256, 512, 1024, 2048 };

/*
 * The guest's sound plays with no break, whatever the host's cycle and where
 * it falls, also when its later posts come 6 ms later still, as a busy guest's
 * do. Played as it comes, it breaks at the first post that is 125 ms after the
 * one before.
 */
static void test_no_break(void)
{
    size_t c;
    int64_t phase, wait;

    for (c = 0; c < ARRAY_SIZE(cycles); c++) {
        int64_t cycle_us = (int64_t)cycles[c] * 1000000 / FREQ, most = 0;

        for (phase = 0; phase < cycle_us; phase += 333) {
            g_assert_cmpint(play(cycles[c], phase, 0, true, &wait), ==, 0);
            most = MAX(most, wait);
            g_assert_cmpint(play(cycles[c], phase, 6000, true, &wait), ==, 0);
        }
        g_test_message("cycles of %zu frames: a period waited %.1f ms at most",
                       cycles[c], most / 1000.0);
    }
    g_assert_cmpint(play(256, 0, 0, false, &wait), >, 0);
}

/* The reserve is played once, in as many cycles as it takes. */
static void test_reserve(void)
{
    AudioStartReserve r = { };

    /* Nothing held: silence, and the reserve is still to come. */
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 0, 256, 0), ==, 256);
    /* 576 frames, and the cycle's 256. */
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 4096, 256, 0), ==, 256);
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 4096, 256, 0), ==, 256);
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 4096, 256, 0), ==, 256);
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 4096, 256, 0), ==, 64);
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 4096, 192, 0), ==, 0);
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 1, 256, 0), ==, 0);
    /* Run out, it begins again. */
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 0, 255, 0), ==, 255);
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 4096, 256, 0), ==, 256);

    /* 10 ms more after a gap: 480 frames. */
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 0, 256, 10000), ==, 256);
    g_assert_cmpuint(audio_start_reserve(&r, FREQ, 4096, 256, 10000), ==, 256);
    g_assert_cmpuint(r.left, ==, 576 + 480);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    /* Each check says its own failure. */
    g_test_set_nonfatal_assertions();
    g_test_add_func("/audio/start-reserve/reserve", test_reserve);
    g_test_add_func("/audio/start-reserve/no-break", test_no_break);
    return g_test_run();
}
