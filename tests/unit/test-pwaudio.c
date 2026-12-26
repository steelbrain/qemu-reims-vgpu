/*
 * The PipeWire backend's voices (audio/pwaudio.c) against a server of the
 * test's own: what a voice asks of PipeWire, in which order, and what it does
 * as PipeWire settles, runs, pauses or loses its stream.
 *
 * The functions of libpipewire that reach a server are defined here, so the
 * driver, which is linked as QEMU has it, calls these. No PipeWire runs, and
 * nothing plays.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "system/cpu-timers.h"

#include <spa/param/props.h>
#include <pipewire/pipewire.h>

/* The time of the guest, which moves as a test says. */
static int64_t virtual_ns = 100 * NANOSECONDS_PER_SECOND;

int64_t cpus_get_virtual_clock(void)
{
    return virtual_ns;
}

void cpus_set_virtual_clock(int64_t new_time)
{
    virtual_ns = new_time;
}

/* Let @ms pass, with the timers QEMU's main loop runs, every 10 ms. */
static void pass(int ms)
{
    for (int i = 0; i < ms; i += 10) {
        virtual_ns += 10 * SCALE_MS;
        qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
    }
}

/*
 * The server
 */
struct pw_core {
    struct spa_interface iface;
    struct spa_hook_list listeners;
    int seq;
};

struct pw_registry {
    struct spa_interface iface;
    struct spa_hook_list listeners;
};

struct pw_stream {
    struct pw_properties *props;
    struct spa_hook_list listeners;
    enum pw_stream_state state;
    char *name;
    /* Which stream of the server's it is, from 1. */
    int number;
    bool active;
    /* The volume and mute it plays at. */
    float volume;
    bool mute;
};

/* The streams alive, oldest first, and how many there ever were. */
static struct pw_stream *streams[8];
static int alive, made;

/*
 * The volume the session manager keeps for QEMU, the last of its streams',
 * and gives to each stream it opens next that does not refuse it.
 */
static float kept_volume = 1;

static struct pw_registry *registries[2];

static int core_add_listener(void *object, struct spa_hook *listener,
                             const struct pw_core_events *events, void *data)
{
    struct pw_core *core = object;

    spa_hook_list_append(&core->listeners, listener, events, data);
    return 0;
}

static int core_sync(void *object, uint32_t id, int seq)
{
    struct pw_core *core = object;

    return ++core->seq;
}

static int registry_add_listener(void *object, struct spa_hook *listener,
                                 const struct pw_registry_events *events,
                                 void *data)
{
    struct pw_registry *registry = object;

    spa_hook_list_append(&registry->listeners, listener, events, data);
    return 0;
}

static const struct pw_registry_methods registry_methods = {
    PW_VERSION_REGISTRY_METHODS,
    .add_listener = registry_add_listener,
};

static struct pw_registry *core_get_registry(void *object, uint32_t version,
                                             size_t user_data_size)
{
    struct pw_registry *registry = g_new0(struct pw_registry, 1);

    registry->iface = SPA_INTERFACE_INIT(PW_TYPE_INTERFACE_Registry,
                                         PW_VERSION_REGISTRY,
                                         &registry_methods, registry);
    spa_hook_list_init(&registry->listeners);
    for (int i = 0; i < ARRAY_SIZE(registries); i++) {
        if (!registries[i]) {
            registries[i] = registry;
            return registry;
        }
    }
    g_assert_not_reached();
}

static const struct pw_core_methods core_methods = {
    PW_VERSION_CORE_METHODS,
    .add_listener = core_add_listener,
    .sync = core_sync,
    .get_registry = core_get_registry,
};

static struct pw_core the_core;

void pw_init(int *argc, char **argv[])
{
}

struct pw_thread_loop *pw_thread_loop_new(const char *name,
                                          const struct spa_dict *props)
{
    return (struct pw_thread_loop *)&the_core;
}

struct pw_loop *pw_thread_loop_get_loop(struct pw_thread_loop *loop)
{
    return NULL;
}

int pw_thread_loop_start(struct pw_thread_loop *loop)
{
    return 0;
}

void pw_thread_loop_stop(struct pw_thread_loop *loop)
{
}

void pw_thread_loop_destroy(struct pw_thread_loop *loop)
{
}

void pw_thread_loop_lock(struct pw_thread_loop *loop)
{
}

void pw_thread_loop_unlock(struct pw_thread_loop *loop)
{
}

void pw_thread_loop_signal(struct pw_thread_loop *loop, bool wait_for_accept)
{
}

int pw_thread_loop_get_time(struct pw_thread_loop *loop,
                            struct timespec *abstime, int64_t timeout)
{
    return 0;
}

/* The server answers what QEMU waits for. */
int pw_thread_loop_timed_wait_full(struct pw_thread_loop *loop,
                                   const struct timespec *abstime)
{
    spa_hook_list_call_simple(&the_core.listeners, struct pw_core_events,
                              done, 0, PW_ID_CORE, the_core.seq);
    return 0;
}

struct pw_context *pw_context_new(struct pw_loop *main_loop,
                                  struct pw_properties *props,
                                  size_t user_data_size)
{
    return (struct pw_context *)&the_core;
}

void pw_context_destroy(struct pw_context *context)
{
}

struct pw_core *pw_context_connect(struct pw_context *context,
                                   struct pw_properties *properties,
                                   size_t user_data_size)
{
    the_core.iface = SPA_INTERFACE_INIT(PW_TYPE_INTERFACE_Core,
                                        PW_VERSION_CORE,
                                        &core_methods, &the_core);
    spa_hook_list_init(&the_core.listeners);
    return &the_core;
}

int pw_core_disconnect(struct pw_core *core)
{
    return 0;
}

void pw_proxy_destroy(struct pw_proxy *proxy)
{
    for (int i = 0; i < ARRAY_SIZE(registries); i++) {
        if ((struct pw_proxy *)registries[i] == proxy) {
            g_clear_pointer(&registries[i], g_free);
            return;
        }
    }
    g_assert_not_reached();
}

/* A source comes, as a USB microphone that is plugged in does. */
static void source_comes(uint32_t id, const char *name, const char *serial)
{
    struct spa_dict_item items[] = {
        SPA_DICT_ITEM_INIT(PW_KEY_NODE_NAME, name),
        SPA_DICT_ITEM_INIT(PW_KEY_MEDIA_CLASS, "Audio/Source"),
        SPA_DICT_ITEM_INIT(PW_KEY_OBJECT_SERIAL, serial),
    };
    struct spa_dict dict = SPA_DICT_INIT_ARRAY(items);

    for (int i = 0; i < ARRAY_SIZE(registries); i++) {
        if (registries[i]) {
            spa_hook_list_call_simple(&registries[i]->listeners,
                                      struct pw_registry_events, global, 0,
                                      id, 0, PW_TYPE_INTERFACE_Node, 3, &dict);
        }
    }
}

static void source_goes(uint32_t id)
{
    for (int i = 0; i < ARRAY_SIZE(registries); i++) {
        if (registries[i]) {
            spa_hook_list_call_simple(&registries[i]->listeners,
                                      struct pw_registry_events, global_remove,
                                      0, id);
        }
    }
}

static void stream_to(struct pw_stream *s, enum pw_stream_state state)
{
    enum pw_stream_state old = s->state;

    s->state = state;
    if (old != state) {
        spa_hook_list_call_simple(&s->listeners, struct pw_stream_events,
                                  state_changed, 0, old, state, NULL);
    }
}

struct pw_stream *pw_stream_new(struct pw_core *core, const char *name,
                                struct pw_properties *props)
{
    struct pw_stream *s = g_new0(struct pw_stream, 1);

    g_assert_cmpint(alive, <, ARRAY_SIZE(streams));
    s->props = props;
    s->name = g_strdup(name);
    s->number = ++made;
    s->volume = 1;
    spa_hook_list_init(&s->listeners);
    streams[alive++] = s;
    return s;
}

void pw_stream_destroy(struct pw_stream *s)
{
    int i;

    spa_hook_list_call_simple(&s->listeners, struct pw_stream_events,
                              destroy, 0);
    for (i = 0; streams[i] != s; i++) {
        g_assert_cmpint(i, <, alive);
    }
    memmove(&streams[i], &streams[i + 1],
            (alive - i - 1) * sizeof(streams[0]));
    streams[--alive] = NULL;
    pw_properties_free(s->props);
    g_free(s->name);
    g_free(s);
}

void pw_stream_add_listener(struct pw_stream *s, struct spa_hook *listener,
                            const struct pw_stream_events *events, void *data)
{
    spa_hook_list_append(&s->listeners, listener, events, data);
}

int pw_stream_connect(struct pw_stream *s, enum pw_direction direction,
                      uint32_t target_id, enum pw_stream_flags flags,
                      const struct spa_pod **params, uint32_t n_params)
{
    g_assert_true(flags & PW_STREAM_FLAG_INACTIVE);
    stream_to(s, PW_STREAM_STATE_CONNECTING);
    return 0;
}

int pw_stream_disconnect(struct pw_stream *s)
{
    stream_to(s, PW_STREAM_STATE_UNCONNECTED);
    return 0;
}

enum pw_stream_state pw_stream_get_state(struct pw_stream *s,
                                         const char **error)
{
    return s->state;
}

const char *pw_stream_get_name(struct pw_stream *s)
{
    return s->name;
}

uint32_t pw_stream_get_node_id(struct pw_stream *s)
{
    return 100 + s->number;
}

int pw_stream_set_active(struct pw_stream *s, bool active)
{
    s->active = active;
    if (!active && s->state == PW_STREAM_STATE_STREAMING) {
        stream_to(s, PW_STREAM_STATE_PAUSED);
    }
    return 0;
}

int pw_stream_set_control(struct pw_stream *s, uint32_t id, uint32_t n_values,
                          float *values, ...)
{
    switch (id) {
    case SPA_PROP_channelVolumes:
        g_assert_cmpint(n_values, ==, 2);
        g_assert_true(values[0] == values[1]);
        s->volume = values[0];
        kept_volume = s->volume;
        break;
    case SPA_PROP_mute:
        g_assert_cmpint(n_values, ==, 1);
        s->mute = values[0] != 0;
        break;
    default:
        g_assert_not_reached();
    }
    return 0;
}

struct pw_buffer *pw_stream_dequeue_buffer(struct pw_stream *s)
{
    return NULL;
}

int pw_stream_queue_buffer(struct pw_stream *s, struct pw_buffer *buffer)
{
    return 0;
}

/*
 * PipeWire settles the stream's format, and puts it at full volume; then the
 * session manager gives it the volume it keeps for QEMU, unless the stream
 * was opened to take none.
 */
static void settle(struct pw_stream *s)
{
    s->volume = 1;
    s->mute = false;
    if (g_strcmp0(pw_properties_get(s->props, "state.restore-props"),
                  "false")) {
        s->volume = kept_volume;
    }
    stream_to(s, PW_STREAM_STATE_PAUSED);
}

/* PipeWire runs the stream, which its voice made active. */
static void run(struct pw_stream *s)
{
    g_assert_true(s->active);
    stream_to(s, PW_STREAM_STATE_STREAMING);
}

/*
 * The guest's devices
 */
static void no_audio(void *opaque, int avail)
{
}

static SWVoiceOut *open_out(AudioBackend *be, const char *name, int freq)
{
    struct audsettings as = {
        .freq = freq, .nchannels = 2, .fmt = AUDIO_FORMAT_S16,
    };
    SWVoiceOut *sw = audio_be_open_out(be, NULL, name, NULL, no_audio, &as);

    g_assert_nonnull(sw);
    return sw;
}

static SWVoiceIn *open_in(AudioBackend *be)
{
    struct audsettings as = {
        .freq = 48000, .nchannels = 2, .fmt = AUDIO_FORMAT_S16,
    };
    SWVoiceIn *sw = audio_be_open_in(be, NULL, "mic", NULL, no_audio, &as);

    g_assert_nonnull(sw);
    return sw;
}

/*
 * A device sets its volume as its voice opens, before PipeWire has settled
 * the stream's format. PipeWire then puts the stream at full volume, and the
 * device's must be the stream's again as it first plays: OpenCore's boot
 * chime played at full volume from a guest that was turned down.
 */
static void test_volume_as_it_runs(void)
{
    AudioBackend *be = audio_be_by_name("out", &error_abort);
    SWVoiceOut *sw = open_out(be, "chime", 44100);

    audio_be_set_volume_out_lr(be, sw, true, 51, 51);
    audio_be_set_active_out(be, sw, true);
    g_assert_cmpint(alive, ==, 1);
    settle(streams[0]);
    run(streams[0]);
    g_assert_cmpfloat_with_epsilon(streams[0]->volume, 0.2, 1e-6);
    g_assert_true(streams[0]->mute);

    /* From then on it is the person's at the host. */
    streams[0]->volume = 0.7;
    streams[0]->mute = false;
    stream_to(streams[0], PW_STREAM_STATE_PAUSED);
    run(streams[0]);
    g_assert_cmpfloat_with_epsilon(streams[0]->volume, 0.7, 1e-6);
    g_assert_false(streams[0]->mute);

    audio_be_close_out(be, sw);
    g_assert_cmpint(alive, ==, 0);
}

/*
 * The session manager keeps one volume for all of QEMU's streams. The one a
 * device sets on its voice must not be another device's, which set none.
 */
static void test_volume_of_another(void)
{
    AudioBackend *be = audio_be_by_name("out", &error_abort);
    SWVoiceOut *chime = open_out(be, "chime", 44100), *sound;

    audio_be_set_volume_out_lr(be, chime, false, 51, 51);
    audio_be_set_active_out(be, chime, true);
    settle(streams[0]);
    run(streams[0]);

    sound = open_out(be, "sound", 48000);
    audio_be_set_active_out(be, sound, true);
    g_assert_cmpint(alive, ==, 2);
    settle(streams[1]);
    run(streams[1]);
    g_assert_cmpfloat_with_epsilon(streams[1]->volume, 1, 1e-6);
    g_assert_cmpfloat_with_epsilon(streams[0]->volume, 0.2, 1e-6);

    audio_be_close_out(be, sound);
    audio_be_close_out(be, chime);
    kept_volume = 1;
}

/*
 * A pinned microphone that is pulled and put back while the guest records but
 * takes none of the audio, so that nothing of the guest's calls the voice.
 */
static void test_pin_returns(void)
{
    AudioBackend *be = audio_be_by_name("mic", &error_abort);
    SWVoiceIn *sw;

    source_comes(40, "usb-mic", "900");
    sw = open_in(be);
    audio_be_set_active_in(be, sw, true);
    g_assert_cmpint(alive, ==, 1);
    g_assert_cmpstr(pw_properties_get(streams[0]->props, PW_KEY_TARGET_OBJECT),
                    ==, "900");
    settle(streams[0]);
    run(streams[0]);

    source_goes(40);
    pass(10);
    g_assert_cmpint(alive, ==, 0);
    /* The voice's buffers fill with silence, and it is read no more. */
    pass(5000);
    g_assert_cmpint(alive, ==, 0);

    source_comes(41, "usb-mic", "901");
    pass(1500);
    g_assert_cmpint(alive, ==, 1);
    g_assert_true(streams[0]->active);
    g_assert_cmpstr(pw_properties_get(streams[0]->props, PW_KEY_TARGET_OBJECT),
                    ==, "901");

    audio_be_close_in(be, sw);
    source_goes(41);
    pass(2000);
    g_assert_cmpint(alive, ==, 0);
}

/*
 * A pinned microphone's stream stands paused while nobody records. A
 * recording that begins long after it was made takes it as it is; one that
 * PipeWire then does not run within its grace is made again.
 */
static void test_pin_waits(void)
{
    AudioBackend *be = audio_be_by_name("mic", &error_abort);
    SWVoiceIn *sw;
    int first;

    source_comes(50, "usb-mic", "910");
    sw = open_in(be);
    g_assert_cmpint(alive, ==, 1);
    settle(streams[0]);
    first = streams[0]->number;
    pass(10000);
    g_assert_cmpint(streams[0]->number, ==, first);

    audio_be_set_active_in(be, sw, true);
    g_assert_cmpint(alive, ==, 1);
    g_assert_cmpint(streams[0]->number, ==, first);
    pass(1000);
    g_assert_cmpint(streams[0]->number, ==, first);
    pass(2500);
    g_assert_cmpint(alive, ==, 1);
    g_assert_cmpint(streams[0]->number, ==, first + 1);
    g_assert_true(streams[0]->active);
    settle(streams[0]);
    run(streams[0]);
    pass(5000);
    g_assert_cmpint(streams[0]->number, ==, first + 1);

    audio_be_close_in(be, sw);
    source_goes(50);
    pass(2000);
    g_assert_cmpint(alive, ==, 0);
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    module_call_init(MODULE_INIT_QOM);
    qemu_init_main_loop(&error_abort);
    qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    audio_parse_option("pipewire,id=out,out.fixed-settings=off,out.voices=2");
    audio_parse_option("pipewire,id=mic,in.name=usb-mic");
    audio_init_audiodevs();

    g_test_add_func("/audio/pipewire/volume/as-it-runs",
                    test_volume_as_it_runs);
    g_test_add_func("/audio/pipewire/volume/of-another",
                    test_volume_of_another);
    g_test_add_func("/audio/pipewire/pin/returns", test_pin_returns);
    g_test_add_func("/audio/pipewire/pin/waits", test_pin_waits);
    ret = g_test_run();
    audio_cleanup();
    return ret;
}
