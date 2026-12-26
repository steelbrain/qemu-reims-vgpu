/*
 * What QEMU says where the host's sound device doesn't open: once, what
 * becomes of the guest's sound, and once more as the device opens. A guest
 * can open its voice for each sound it plays.
 *
 * The device is one ALSA's own library has no word of, and then its null
 * device, by a configuration of the test's own: no sound card is needed, and
 * nothing plays.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/audio.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qapi/error.h"

static const struct audsettings settings = {
    .freq = 44100, .nchannels = 2, .fmt = AUDIO_FORMAT_S16,
};

static void no_audio(void *opaque, int avail)
{
}

static void say(const char *what)
{
    fprintf(stderr, "[%s]\n", what);
}

/* The guest's voice, opened again and again: runs in a process of its own. */
static void play(bool out)
{
    g_autofree char *dir = g_dir_make_tmp("test-audio-silent-XXXXXX", NULL);
    g_autofree char *conf = g_build_filename(dir, "asound.conf", NULL);
    AudioBackend *be;
    SWVoiceOut *sound = NULL;
    SWVoiceIn *mic = NULL;

    g_assert_true(g_file_set_contents(conf, "", -1, NULL));
    g_setenv("ALSA_CONFIG_PATH", conf, true);

    module_call_init(MODULE_INIT_QOM);
    qemu_init_main_loop(&error_abort);
    audio_parse_option("alsa,id=alsa,out.dev=card,in.dev=card");
    audio_init_audiodevs();
    be = audio_be_by_name("alsa", &error_abort);

    say("no card");
    for (int i = 0; i < 4; i++) {
        if (i == 1) {
            say("again");
        } else if (i == 3) {
            g_assert_true(g_file_set_contents(conf, "pcm.card { type null }",
                                              -1, NULL));
            say("a card");
        }
        if (out) {
            sound = audio_be_open_out(be, sound, "sound", NULL, no_audio,
                                      &settings);
            g_assert_nonnull(sound);
        } else {
            mic = audio_be_open_in(be, mic, "mic", NULL, no_audio, &settings);
            g_assert_nonnull(mic);
        }
    }
    say("done");

    audio_be_close_out(be, sound);
    audio_be_close_in(be, mic);
    audio_cleanup();
    g_unlink(conf);
    g_rmdir(dir);
}

static void test_out(void)
{
    if (g_test_subprocess()) {
        play(true);
        return;
    }
    g_test_trap_subprocess(NULL, 0, 0);
    g_test_trap_assert_passed();
    g_test_trap_assert_stderr("*[no card]*alsa: Could not initialize*"
                              "didn't open: the guest's 'sound' plays to "
                              "nothing until it does*[again]\n[a card]\n*"
                              "opened: the guest's 'sound' plays on it "
                              "again\n[done]\n*");
    g_test_trap_assert_stderr_unmatched("*didn't open*didn't open*");
}

static void test_in(void)
{
    if (g_test_subprocess()) {
        play(false);
        return;
    }
    g_test_trap_subprocess(NULL, 0, 0);
    g_test_trap_assert_passed();
    g_test_trap_assert_stderr("*[no card]*alsa: Could not initialize*"
                              "didn't open: the guest's 'mic' records "
                              "silence until it does*[again]\n[a card]\n*"
                              "opened: the guest's 'mic' records from it "
                              "again\n[done]\n*");
    g_test_trap_assert_stderr_unmatched("*didn't open*didn't open*");
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/audio/silent/out", test_out);
    g_test_add_func("/audio/silent/in", test_in);
    return g_test_run();
}
