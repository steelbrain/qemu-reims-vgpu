/*
 * The PulseAudio backend's voices (audio/paaudio.c) against a server of the
 * test's own: what a voice asks of the server, in which order, and what it
 * does as the server makes, empties or ends its stream.
 *
 * The functions of libpulse that reach a server are defined here, so the
 * driver, which is linked as QEMU has it, calls these. No PulseAudio runs,
 * and nothing plays.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qapi/error.h"

#include <pulse/pulseaudio.h>
#include "audio/paaudio-volume.h"

/* 44100 Hz, 16-bit stereo, which the backend opens its voices in. */
#define FRAME 4

/*
 * The server
 */
struct pa_stream {
    pa_stream_state_t state;
    pa_stream_notify_cb_t state_cb, underflow_cb;
    void *state_data, *underflow_data;
    int refs;
    bool ended;
    pa_buffer_attr attr;
    /* The bytes it asks for, as a playing stream. */
    size_t writable;
    uint8_t data[1 << 16];
    /* The bytes written since the test last looked. */
    size_t written;
    /* The volume and mute it plays or records at. */
    pa_volume_t volume;
    bool mute;
};

static pa_stream *stream;
/* The requests the server refused, made for a stream it has not made yet. */
static int refused;
static int an_operation;

static void time_free(pa_time_event *e)
{
}

static pa_mainloop_api the_api = { .time_free = time_free };

pa_threaded_mainloop *pa_threaded_mainloop_new(void)
{
    return (pa_threaded_mainloop *)&the_api;
}

void pa_threaded_mainloop_free(pa_threaded_mainloop *m)
{
}

int pa_threaded_mainloop_start(pa_threaded_mainloop *m)
{
    return 0;
}

void pa_threaded_mainloop_stop(pa_threaded_mainloop *m)
{
}

void pa_threaded_mainloop_lock(pa_threaded_mainloop *m)
{
}

void pa_threaded_mainloop_unlock(pa_threaded_mainloop *m)
{
}

void pa_threaded_mainloop_wait(pa_threaded_mainloop *m)
{
    g_assert_not_reached();
}

void pa_threaded_mainloop_signal(pa_threaded_mainloop *m, int wait_for_accept)
{
}

pa_mainloop_api *pa_threaded_mainloop_get_api(pa_threaded_mainloop *m)
{
    return &the_api;
}

pa_context *pa_context_new(pa_mainloop_api *mainloop, const char *name)
{
    return (pa_context *)&the_api;
}

void pa_context_unref(pa_context *c)
{
}

void pa_context_set_state_callback(pa_context *c, pa_context_notify_cb_t cb,
                                   void *userdata)
{
}

int pa_context_connect(pa_context *c, const char *server,
                       pa_context_flags_t flags, const pa_spawn_api *api)
{
    return 0;
}

void pa_context_disconnect(pa_context *c)
{
}

pa_context_state_t pa_context_get_state(const pa_context *c)
{
    return PA_CONTEXT_READY;
}

int pa_context_errno(const pa_context *c)
{
    return PA_ERR_INVALID;
}

pa_time_event *pa_context_rttime_new(const pa_context *c, pa_usec_t usec,
                                     pa_time_event_cb_t cb, void *userdata)
{
    return NULL;
}

void pa_operation_unref(pa_operation *o)
{
}

static pa_operation *set_volume(uint32_t idx, const pa_cvolume *volume)
{
    if (idx == PA_INVALID_INDEX) {
        refused++;
        return NULL;
    }
    g_assert_cmpint(volume->channels, ==, 2);
    g_assert_cmpint(volume->values[0], ==, volume->values[1]);
    stream->volume = volume->values[0];
    return (pa_operation *)&an_operation;
}

static pa_operation *set_mute(uint32_t idx, int mute)
{
    if (idx == PA_INVALID_INDEX) {
        refused++;
        return NULL;
    }
    stream->mute = mute;
    return (pa_operation *)&an_operation;
}

pa_operation *pa_context_set_sink_input_volume(
    pa_context *c, uint32_t idx, const pa_cvolume *volume,
    pa_context_success_cb_t cb, void *userdata)
{
    return set_volume(idx, volume);
}

pa_operation *pa_context_set_sink_input_mute(
    pa_context *c, uint32_t idx, int mute,
    pa_context_success_cb_t cb, void *userdata)
{
    return set_mute(idx, mute);
}

pa_operation *pa_context_set_source_output_volume(
    pa_context *c, uint32_t idx, const pa_cvolume *volume,
    pa_context_success_cb_t cb, void *userdata)
{
    return set_volume(idx, volume);
}

pa_operation *pa_context_set_source_output_mute(
    pa_context *c, uint32_t idx, int mute,
    pa_context_success_cb_t cb, void *userdata)
{
    return set_mute(idx, mute);
}

pa_stream *pa_stream_new(pa_context *c, const char *name,
                         const pa_sample_spec *ss, const pa_channel_map *map)
{
    g_assert_null(stream);
    g_assert_cmpint(pa_frame_size(ss), ==, FRAME);
    stream = g_new0(pa_stream, 1);
    stream->refs = 1;
    return stream;
}

/* The server's end of the stream holds it too, until server_ends(). */
static void stream_unref(pa_stream *s)
{
    if (--s->refs == 0) {
        g_free(s);
        stream = NULL;
    }
}

void pa_stream_unref(pa_stream *s)
{
    stream_unref(s);
}

void pa_stream_set_state_callback(pa_stream *s, pa_stream_notify_cb_t cb,
                                  void *userdata)
{
    s->state_cb = cb;
    s->state_data = userdata;
}

void pa_stream_set_underflow_callback(pa_stream *s, pa_stream_notify_cb_t cb,
                                      void *userdata)
{
    s->underflow_cb = cb;
    s->underflow_data = userdata;
}

static int stream_connect(pa_stream *s, const pa_buffer_attr *attr)
{
    s->attr = *attr;
    s->writable = s->attr.tlength;
    s->state = PA_STREAM_CREATING;
    s->refs++;
    return 0;
}

int pa_stream_connect_playback(pa_stream *s, const char *dev,
                               const pa_buffer_attr *attr,
                               pa_stream_flags_t flags,
                               const pa_cvolume *volume,
                               pa_stream *sync_stream)
{
    return stream_connect(s, attr);
}

int pa_stream_connect_record(pa_stream *s, const char *dev,
                             const pa_buffer_attr *attr,
                             pa_stream_flags_t flags)
{
    return stream_connect(s, attr);
}

/* The server answers it later: server_ends(). */
int pa_stream_disconnect(pa_stream *s)
{
    s->ended = true;
    return 0;
}

pa_stream_state_t pa_stream_get_state(const pa_stream *s)
{
    return s->state;
}

uint32_t pa_stream_get_index(const pa_stream *s)
{
    return s->state == PA_STREAM_READY ? 7 : PA_INVALID_INDEX;
}

const pa_buffer_attr *pa_stream_get_buffer_attr(pa_stream *s)
{
    return &s->attr;
}

pa_operation *pa_stream_set_buffer_attr(pa_stream *s,
                                        const pa_buffer_attr *attr,
                                        pa_stream_success_cb_t cb,
                                        void *userdata)
{
    s->attr = *attr;
    return (pa_operation *)&an_operation;
}

size_t pa_stream_writable_size(const pa_stream *s)
{
    return s->writable;
}

int pa_stream_begin_write(pa_stream *s, void **data, size_t *nbytes)
{
    *data = s->data;
    *nbytes = MIN(*nbytes, sizeof(s->data));
    return 0;
}

int pa_stream_write(pa_stream *s, const void *data, size_t nbytes,
                    pa_free_cb_t free_cb, int64_t offset, pa_seek_mode_t seek)
{
    s->written += nbytes;
    s->writable -= MIN(s->writable, nbytes);
    return 0;
}

int pa_stream_peek(pa_stream *s, const void **data, size_t *nbytes)
{
    *data = NULL;
    *nbytes = 0;
    return 0;
}

int pa_stream_drop(pa_stream *s)
{
    return 0;
}

/* The server has made the stream, at its own volume. */
static void server_makes(void)
{
    g_assert_cmpint(stream->state, ==, PA_STREAM_CREATING);
    stream->state = PA_STREAM_READY;
    stream->volume = PA_VOLUME_NORM;
    stream->mute = false;
    if (stream->state_cb) {
        stream->state_cb(stream, stream->state_data);
    }
}

/* The server answers a disconnect: the stream is no more. */
static void server_ends(void)
{
    g_assert_true(stream->ended);
    stream->state = PA_STREAM_TERMINATED;
    if (stream->state_cb) {
        stream->state_cb(stream, stream->state_data);
    }
    g_assert_cmpint(stream->refs, ==, 1);
    stream_unref(stream);
}

/*
 * The server has played all it had, and says so. It asks for half its buffer
 * now, and for the rest later.
 */
static void server_runs_out(void)
{
    stream->writable = stream->attr.tlength / 2;
    stream->underflow_cb(stream, stream->underflow_data);
}

/*
 * The guest's device
 */
static AudioBackend *be;

static void no_audio(void *opaque, int avail)
{
}

static const struct audsettings settings = {
    .freq = 44100, .nchannels = 2, .fmt = AUDIO_FORMAT_S16,
};

static SWVoiceOut *open_out(void)
{
    SWVoiceOut *sw = audio_be_open_out(be, NULL, "sound", NULL, no_audio,
                                       &settings);

    g_assert_nonnull(sw);
    return sw;
}

/* The guest plays 441 frames, 10 ms, and QEMU runs its voices. */
static void play(SWVoiceOut *sw)
{
    static int16_t sound[2 * 441];

    g_assert_cmpint(audio_be_write(be, sw, sound, sizeof(sound)), ==,
                    sizeof(sound));
    audio_be_kick(be);
}

/*
 * A device sets its volume as its voice opens, before the server has made
 * the stream. Set then, it is refused, and the stream plays at the server's
 * own: OpenCore's boot chime played at full volume, or though it was muted.
 */
static void test_volume(void)
{
    SWVoiceOut *sw = open_out();

    audio_be_set_volume_out_lr(be, sw, true, 51, 51);
    g_assert_cmpint(refused, ==, 0);
    server_makes();
    g_assert_cmpint(refused, ==, 0);
    g_assert_cmpint(stream->volume, ==, qpa_volume(51));
    g_assert_true(stream->mute);

    audio_be_set_volume_out_lr(be, sw, false, 102, 102);
    g_assert_cmpint(stream->volume, ==, qpa_volume(102));
    g_assert_false(stream->mute);

    audio_be_close_out(be, sw);
    server_ends();
}

/* The server says a stream's end after its voice is gone, and to no one. */
static void test_close(void)
{
    SWVoiceOut *out = open_out();
    SWVoiceIn *in;

    server_makes();
    audio_be_close_out(be, out);
    g_assert_true(stream->state_cb == NULL);
    g_assert_true(stream->underflow_cb == NULL);
    server_ends();

    in = audio_be_open_in(be, NULL, "mic", NULL, no_audio, &settings);
    g_assert_nonnull(in);
    audio_be_set_active_in(be, in, true);
    server_makes();
    audio_be_close_in(be, in);
    g_assert_true(stream->state_cb == NULL);
    g_assert_true(stream->underflow_cb == NULL);
    server_ends();
}

/*
 * A voice that ran out keeps 10 ms more in hand from then on (audio/trim.h),
 * though the server, its buffer empty, asks for only a part of it.
 */
static void test_gap(void)
{
    SWVoiceOut *sw = open_out();
    size_t reserve;
    uint32_t length;

    server_makes();
    audio_be_set_active_out(be, sw, true);
    play(sw);
    g_assert_cmpint(stream->written, >, 441 * FRAME);
    reserve = stream->written - 441 * FRAME;
    length = stream->attr.tlength;

    stream->written = 0;
    play(sw);
    g_assert_cmpint(stream->written, ==, 441 * FRAME);

    server_runs_out();
    stream->written = 0;
    play(sw);
    g_assert_cmpint(stream->written, ==, reserve + 2 * 441 * FRAME);
    g_assert_cmpint(stream->attr.tlength, ==, length + 441 * FRAME);

    audio_be_close_out(be, sw);
    server_ends();
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    module_call_init(MODULE_INIT_QOM);
    qemu_init_main_loop(&error_abort);
    audio_parse_option("pa,id=pa,server=none");
    audio_init_audiodevs();
    be = audio_be_by_name("pa", &error_abort);

    g_test_add_func("/audio/pulseaudio/volume", test_volume);
    g_test_add_func("/audio/pulseaudio/close", test_close);
    g_test_add_func("/audio/pulseaudio/gap", test_gap);
    ret = g_test_run();
    audio_cleanup();
    return ret;
}
