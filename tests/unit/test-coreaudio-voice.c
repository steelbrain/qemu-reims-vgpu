/*
 * The CoreAudio driver's playback voice (audio/coreaudio-voice.h), which
 * audio/coreaudio.m builds with on macOS alone, held on any host: the queue
 * is the test's own calls of coreaudio_voice_settle(), and the Mac's audio
 * service the functions below.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "audio/coreaudio-voice.h"

#define FREQ 48000
#define FRAME 8
#define SAMPLES 2228
#define CYCLE 512
#define MS ((int64_t)SCALE_MS)

/* The time, the device there is, and what was asked of it. */
static struct {
    int64_t now;
    bool there, starts;
    /* What runs while the service holds the queue's call @held. */
    const char *held;
    void (*meanwhile)(CoreaudioVoice *v);
    GString *calls;
} mac;

static void asked(CoreaudioVoice *v, const char *what)
{
    g_string_append(mac.calls, what);
    if (mac.meanwhile && g_str_equal(what, mac.held)) {
        void (*run)(CoreaudioVoice *) = mac.meanwhile;

        mac.meanwhile = NULL;
        run(v);
    }
}

static bool mac_open(CoreaudioVoice *v)
{
    asked(v, "open ");
    return mac.there;
}

static bool mac_start(CoreaudioVoice *v)
{
    asked(v, "start ");
    return mac.starts;
}

static void mac_stop(CoreaudioVoice *v)
{
    asked(v, "stop ");
}

static void mac_close(CoreaudioVoice *v)
{
    asked(v, "close ");
}

static const CoreaudioDevice device = {
    .open = mac_open, .start = mac_start, .stop = mac_stop, .close = mac_close,
};

static CoreaudioVoice *voice(bool there)
{
    if (mac.calls) {
        g_string_free(mac.calls, true);
    }
    mac.now = 1000 * MS;
    mac.there = there;
    mac.starts = true;
    mac.meanwhile = NULL;
    mac.calls = g_string_new("");
    return coreaudio_voice_new(&device, FREQ, 2, FRAME, SAMPLES);
}

/* The calls the Mac got since the last look. */
#define assert_calls(is) do {                       \
        g_assert_cmpstr(mac.calls->str, ==, (is));  \
        g_string_truncate(mac.calls, 0);            \
    } while (0)

/*
 * QEMU's timer over @ms, every 10 ms, with a guest that always has more:
 * the frames it took, each of them @value.
 */
static size_t give(CoreaudioVoice *v, int ms, float value)
{
    g_autofree float *data = g_new(float, 2 * FREQ);
    size_t i, room, playing, taken = 0;

    for (i = 0; i < 2 * FREQ; i++) {
        data[i] = value;
    }
    for (; ms > 0; ms -= 10) {
        mac.now += 10 * MS;
        coreaudio_voice_free_frames(v, mac.now, 0, &room, &playing);
        g_assert_cmpuint(coreaudio_voice_write(v, data, room, mac.now),
                         ==, room);
        taken += room;
    }
    return taken;
}

/* The device's next cycle. Returns how many of its frames are @value. */
static size_t cycle(CoreaudioVoice *v, float value)
{
    float out[2 * CYCLE];
    size_t i, n = 0;

    coreaudio_voice_play(v, out, CYCLE, mac.now);
    for (i = 0; i < CYCLE; i++) {
        g_assert_true(out[2 * i] == value || out[2 * i] == 0);
        g_assert_true(out[2 * i] == out[2 * i + 1]);
        n += out[2 * i] == value;
    }
    return n;
}

static void enable(CoreaudioVoice *v, bool on)
{
    coreaudio_voice_enable(v, on, mac.now);
    coreaudio_voice_settle(v, false);
}

static void end(CoreaudioVoice *v)
{
    v->closed = true;
    coreaudio_voice_settle(v, false);
    g_assert_false(v->open);
    coreaudio_voice_free(v);
}

/*
 * Every frame the guest gives is played once and in order, after the start's
 * reserve, over many turns of the ring, and the device stops with the sound.
 */
static void test_plays(void)
{
    CoreaudioVoice *v = voice(true);
    float in[2 * 600], out[2 * CYCLE];
    float given = 0, next = 1;
    size_t i, k, n, silent = 0;

    /* A voice that has not played yet asks for nothing. */
    coreaudio_voice_settle(v, false);
    assert_calls("");
    enable(v, true);
    assert_calls("open start ");
    for (k = 0; k < 400; k++) {
        size_t room, playing;

        mac.now += (int64_t)CYCLE * NANOSECONDS_PER_SECOND / FREQ;
        g_assert_true(coreaudio_voice_free_frames(v, mac.now, 0, &room,
                                                  &playing));
        n = MIN(room, ARRAY_SIZE(in) / 2);
        for (i = 0; i < n; i++) {
            in[2 * i] = in[2 * i + 1] = ++given;
        }
        g_assert_cmpuint(coreaudio_voice_write(v, in, n, mac.now), ==, n);
        coreaudio_voice_play(v, out, CYCLE, mac.now);
        for (i = 0; i < CYCLE; i++) {
            if (next == 1 && out[2 * i] == 0) {
                silent++;
                continue;
            }
            g_assert_cmpfloat(out[2 * i], ==, next);
            g_assert_cmpfloat(out[2 * i + 1], ==, next);
            next++;
        }
    }
    g_assert_cmpuint(silent, ==, audio_start_reserve_frames(FREQ, CYCLE, 0));
    g_assert_cmpuint(v->played, ==, 400 * CYCLE - silent);
    enable(v, false);
    assert_calls("stop ");
    end(v);
    assert_calls("close ");
}

/*
 * With no output device the guest's audio is dropped at its rate from the
 * first timer on, so that the guest gets its buffers back. The queue asks
 * for a device once, as the sound starts.
 */
static void test_no_device(void)
{
    CoreaudioVoice *v = voice(false);

    enable(v, true);
    assert_calls("open ");
    g_assert_cmpuint(give(v, 15010, 1), ==, 15 * FREQ);
    /* A guest that gives nothing for a minute does not catch it up. */
    mac.now += 60000 * MS;
    g_assert_cmpuint(give(v, 1010, 1), ==, SAMPLES + FREQ);
    enable(v, false);
    end(v);
    assert_calls("");
}

/* A device that does not start is let go, and is as none. */
static void test_no_start(void)
{
    CoreaudioVoice *v = voice(true);

    mac.starts = false;
    enable(v, true);
    assert_calls("open start close ");
    g_assert_cmpuint(give(v, 1010, 1), ==, FREQ);
    end(v);
    assert_calls("");
}

/*
 * A device that comes while the guest plays is taken as the Mac says so. It
 * plays what the guest gives from then on, and nothing from before.
 */
static void test_device_comes(void)
{
    CoreaudioVoice *v = voice(false);
    size_t i, heard = 0;

    enable(v, true);
    assert_calls("open ");
    give(v, 500, 1);
    mac.there = true;
    coreaudio_voice_settle(v, true);
    assert_calls("open start ");
    for (i = 0; i < 100; i++) {
        heard += cycle(v, 2);
        give(v, 10, 2);
    }
    g_assert_cmpuint(heard, >, 90 * 480);
    end(v);
    assert_calls("stop close ");
}

/* QEMU goes on while a call of the queue's is held: 2 s are waited for. */
static void go_on(CoreaudioVoice *v)
{
    /* The latency's worth waits for the device, and nothing is lost. */
    g_assert_cmpuint(give(v, 1990, 1), ==, SAMPLES);
    /* Then the guest's audio goes at its rate. */
    g_assert_cmpuint(give(v, 5010, 1), ==, 5 * FREQ);
    coreaudio_voice_enable(v, false, mac.now);
    /* The voice waits no longer at the next sound. */
    coreaudio_voice_enable(v, true, mac.now);
    g_assert_cmpuint(give(v, 1000, 1), ==, FREQ);
}

/*
 * The Mac's audio service holds the open, or the start, for 8 s. The voice
 * holds no lock of QEMU's meanwhile (go_on would wait for it forever), and
 * once the service answers, the device plays what is given from then on.
 */
static void test_stuck(gconstpointer call)
{
    CoreaudioVoice *v = voice(true);
    size_t i, heard = 0;

    mac.held = call;
    mac.meanwhile = go_on;
    enable(v, true);
    assert_calls("open start ");
    for (i = 0; i < 100; i++) {
        heard += cycle(v, 2);
        give(v, 10, 2);
    }
    g_assert_cmpuint(heard, >, 90 * 480);
    end(v);
    assert_calls("stop close ");
}

/* QEMU closes the voice while the service holds its open. */
static void close_it(CoreaudioVoice *v)
{
    coreaudio_voice_enable(v, false, mac.now);
    WITH_QEMU_LOCK_GUARD(&v->lock) {
        v->closed = true;
    }
}

static void test_stuck_close(void)
{
    CoreaudioVoice *v = voice(true);

    coreaudio_voice_enable(v, true, mac.now);
    mac.held = "open ";
    mac.meanwhile = close_it;
    coreaudio_voice_settle(v, false);
    /* The queue saw the close last: the job that frees the voice lets go. */
    coreaudio_voice_settle(v, false);
    assert_calls("open start stop close ");
    coreaudio_voice_free(v);
}

/*
 * The Mac's device changes with the voice playing: it lets the old one go and
 * goes on, with what it held, on the new. A change that the queue meets
 * between QEMU's close and the job that frees the voice takes no new device.
 */
static void test_change(void)
{
    CoreaudioVoice *v = voice(true);

    enable(v, true);
    assert_calls("open start ");
    give(v, 50, 1);
    coreaudio_voice_settle(v, true);
    assert_calls("stop close open start ");
    cycle(v, 1);
    cycle(v, 1);
    cycle(v, 1);
    g_assert_cmpuint(cycle(v, 1), >, 0);

    WITH_QEMU_LOCK_GUARD(&v->lock) {
        v->closed = true;
    }
    coreaudio_voice_settle(v, true);
    assert_calls("stop close ");
    coreaudio_voice_settle(v, true);
    coreaudio_voice_settle(v, false);
    assert_calls("");
    coreaudio_voice_free(v);
}

/* What a sound left in the ring is not played at the next one's start. */
static void test_next_sound(void)
{
    CoreaudioVoice *v = voice(true);
    size_t i, heard = 0;

    enable(v, true);
    give(v, 50, 1);
    cycle(v, 1);
    enable(v, false);
    enable(v, true);
    assert_calls("open start stop start ");
    for (i = 0; i < 20; i++) {
        heard += cycle(v, 2);
        give(v, 10, 2);
    }
    g_assert_cmpuint(heard, >, 0);
    end(v);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/audio/coreaudio-voice/plays", test_plays);
    g_test_add_func("/audio/coreaudio-voice/no-device", test_no_device);
    g_test_add_func("/audio/coreaudio-voice/no-start", test_no_start);
    g_test_add_func("/audio/coreaudio-voice/device-comes", test_device_comes);
    g_test_add_data_func("/audio/coreaudio-voice/stuck-open", "open ",
                         test_stuck);
    g_test_add_data_func("/audio/coreaudio-voice/stuck-start", "start ",
                         test_stuck);
    g_test_add_func("/audio/coreaudio-voice/stuck-close", test_stuck_close);
    g_test_add_func("/audio/coreaudio-voice/change", test_change);
    g_test_add_func("/audio/coreaudio-voice/next-sound", test_next_sound);
    return g_test_run();
}
