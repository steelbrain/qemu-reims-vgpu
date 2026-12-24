/* public domain */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/audio.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "audio_int.h"
#include "start-reserve.h"

#include <pulse/pulseaudio.h>
#include "paaudio-volume.h"

#define TYPE_AUDIO_PA "audio-pa"
OBJECT_DECLARE_SIMPLE_TYPE(AudioPa, AUDIO_PA)

static AudioBackendClass *audio_pa_parent_class;

/*
 * How long a voice that goes waits for its stream to be made: 2 s, as
 * pwaudio.c waits for its server (PW_SYNC_WAIT_NS).
 */
#define QPA_CREATE_WAIT_US (2 * PA_USEC_PER_SEC)

typedef struct PAConnection {
    char *server;
    int refcount;
    QTAILQ_ENTRY(PAConnection) list;

    pa_threaded_mainloop *mainloop;
    pa_context *context;
    /* When QEMU last connected again to a server that ended, in virtual time */
    int64_t tried;
} PAConnection;

struct AudioPa {
    AudioMixengBackend parent_obj;

    PAConnection *conn;
};

static QTAILQ_HEAD(PAConnectionHead, PAConnection) pa_conns =
    QTAILQ_HEAD_INITIALIZER(pa_conns);

/*
 * A voice whose server ended, or whose stream did, plays or records nothing,
 * at its rate, so that the guest's sound goes on, until it has a new stream.
 */
typedef struct {
    bool lost;
    /* When a stream was last opened for it, in virtual time */
    int64_t tried;
    RateCtl rate;
} PALost;

typedef struct {
    HWVoiceOut hw;
    pa_stream *stream;
    PALost lost;
    AudioPa *g;
    pa_sample_spec ss;
    pa_buffer_attr ba;
    /*
     * The server plays nothing of the voice: before its first samples, and
     * once it ran out. Under the mainloop's lock.
     */
    bool dry;
    /* The guest's last volume, which the stream takes as it becomes ready */
    bool has_volume;
    Volume volume;
} PAVoiceOut;

/*
 * A capture voice has a record stream only while the voice is enabled, so
 * the host's sound server lists a recording client only while the guest
 * captures. What the stream opens with, and the guest's last volume for
 * it, are kept with the voice.
 */
typedef struct {
    HWVoiceIn hw;
    pa_stream *stream;
    PALost lost;
    const void *read_data;
    size_t read_length;
    /* What a voice without a server gives the guest */
    void *silence;
    AudioPa *g;
    pa_sample_spec ss;
    pa_buffer_attr ba;
    bool has_volume;
    Volume volume;
} PAVoiceIn;

static void qpa_conn_fini(PAConnection *c);
static void qpa_open_out(PAVoiceOut *p);
static void qpa_open_in(PAVoiceIn *p);
static void context_state_cb(pa_context *c, void *userdata);

static void G_GNUC_PRINTF(2, 3) qpa_logerr(int err, const char *fmt, ...)
{
    va_list ap;

    error_printf("pulseaudio: ");
    va_start(ap, fmt);
    error_vprintf(fmt, ap);
    va_end(ap);

    error_printf(" Reason: %s\n", pa_strerror(err));
}

#define CHECK_SUCCESS_GOTO(c, expression, label, msg)           \
    do {                                                        \
        if (!(expression)) {                                    \
            qpa_logerr(pa_context_errno((c)->context), msg);    \
            goto label;                                         \
        }                                                       \
    } while (0)

/* Whether a second has passed since *TRIED, which it then is anew */
static bool qpa_due(int64_t *tried)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (*tried && now - *tried < NANOSECONDS_PER_SECOND) {
        return false;
    }
    *tried = now;
    return true;
}

/*
 * Whether the server answers, with the mainloop locked. One that ended, as
 * its user or an update restarted it, is connected to again, each second
 * until it is back. QEMU starts none: whoever ended it may want none.
 */
static bool qpa_conn_ready(PAConnection *c)
{
    pa_context_state_t state = pa_context_get_state(c->context);
    pa_context *context;

    if (PA_CONTEXT_IS_GOOD(state)) {
        return state == PA_CONTEXT_READY;
    }
    if (!qpa_due(&c->tried)) {
        return false;
    }
    context = pa_context_new(pa_threaded_mainloop_get_api(c->mainloop),
                             audio_application_name());
    if (!context) {
        return false;
    }
    pa_context_set_state_callback(c->context, NULL, NULL);
    pa_context_unref(c->context);
    c->context = context;
    pa_context_set_state_callback(context, context_state_cb, c);
    pa_context_connect(context, c->server, PA_CONTEXT_NOAUTOSPAWN, NULL);
    return false;
}

/*
 * Whether a voice has no server to play or record with (PALost), and in *OPEN
 * whether it is to open a new stream, with the mainloop locked.
 */
static bool qpa_lost(PAConnection *c, pa_stream *stream, PALost *l,
                     const char *what, bool *open)
{
    pa_stream_state_t state = stream ? pa_stream_get_state(stream)
                                     : PA_STREAM_FAILED;

    *open = false;
    if (PA_CONTEXT_IS_GOOD(pa_context_get_state(c->context)) &&
        PA_STREAM_IS_GOOD(state)) {
        if (l->lost && state == PA_STREAM_READY) {
            info_report("pulseaudio: %s goes on", what);
            l->lost = false;
        }
        return l->lost;
    }
    if (!l->lost) {
        warn_report("pulseaudio: %s stopped until the sound server is back: %s",
                    what, pa_strerror(pa_context_errno(c->context)));
        l->lost = true;
        l->tried = 0;
        audio_rate_start(&l->rate);
    }
    *open = qpa_conn_ready(c) && qpa_due(&l->tried);
    return true;
}

static bool qpa_out_lost(PAVoiceOut *p)
{
    bool open, lost = qpa_lost(p->g->conn, p->stream, &p->lost, "playback",
                               &open);

    if (open) {
        qpa_open_out(p);
    }
    return lost;
}

static bool qpa_in_lost(PAVoiceIn *p)
{
    bool open, lost = qpa_lost(p->g->conn, p->stream, &p->lost, "capture",
                               &open);

    if (open) {
        qpa_open_in(p);
    }
    return lost;
}

static void *qpa_get_buffer_in(HWVoiceIn *hw, size_t *size)
{
    PAVoiceIn *p = (PAVoiceIn *) hw;
    PAConnection *c = p->g->conn;
    int r;

    pa_threaded_mainloop_lock(c->mainloop);

    if (qpa_in_lost(p)) {
        pa_threaded_mainloop_unlock(c->mainloop);
        *size = MIN(*size, audio_rate_peek_bytes(&p->lost.rate, &hw->info));
        p->silence = g_realloc(p->silence, *size);
        audio_pcm_info_clear_buf(&hw->info, p->silence,
                                 *size / hw->info.bytes_per_frame);
        return p->silence;
    }
    if (pa_stream_get_state(p->stream) != PA_STREAM_READY) {
        /* wait for stream to become ready */
        goto unlock_empty;
    }

    if (!p->read_length) {
        r = pa_stream_peek(p->stream, &p->read_data, &p->read_length);
        CHECK_SUCCESS_GOTO(c, r == 0, unlock_and_fail,
                           "pa_stream_peek failed");
    }

    *size = MIN(p->read_length, *size);

    pa_threaded_mainloop_unlock(c->mainloop);
    return (void *) p->read_data;

unlock_and_fail:
unlock_empty:
    pa_threaded_mainloop_unlock(c->mainloop);
    *size = 0;
    return NULL;
}

static void qpa_put_buffer_in(HWVoiceIn *hw, void *buf, size_t size)
{
    PAVoiceIn *p = (PAVoiceIn *) hw;
    PAConnection *c = p->g->conn;
    int r;

    if (p->silence && buf == p->silence) {
        audio_rate_add_bytes(&p->lost.rate, size);
        return;
    }

    pa_threaded_mainloop_lock(c->mainloop);

    if (qpa_in_lost(p)) {
        goto unlock;
    }

    assert(buf == p->read_data && size <= p->read_length);

    p->read_data += size;
    p->read_length -= size;

    if (size && !p->read_length) {
        r = pa_stream_drop(p->stream);
        CHECK_SUCCESS_GOTO(c, r == 0, unlock, "pa_stream_drop failed");
    }

unlock:
    pa_threaded_mainloop_unlock(c->mainloop);
}

static size_t qpa_read(HWVoiceIn *hw, void *data, size_t length)
{
    PAVoiceIn *p = (PAVoiceIn *) hw;
    PAConnection *c = p->g->conn;
    size_t total = 0;

    pa_threaded_mainloop_lock(c->mainloop);

    if (qpa_in_lost(p)) {
        total = audio_rate_get_bytes(&p->lost.rate, &hw->info, length);
        audio_pcm_info_clear_buf(&hw->info, data,
                                 total / hw->info.bytes_per_frame);
        goto unlock;
    }
    if (pa_stream_get_state(p->stream) != PA_STREAM_READY) {
        /* wait for stream to become ready */
        goto unlock;
    }

    while (total < length) {
        size_t l;
        int r;

        if (!p->read_length) {
            r = pa_stream_peek(p->stream, &p->read_data, &p->read_length);
            CHECK_SUCCESS_GOTO(c, r == 0, unlock_and_fail,
                               "pa_stream_peek failed");
            if (!p->read_length) {
                /* buffer is empty */
                break;
            }
        }

        l = MIN(p->read_length, length - total);
        memcpy((char *)data + total, p->read_data, l);

        p->read_data += l;
        p->read_length -= l;
        total += l;

        if (!p->read_length) {
            r = pa_stream_drop(p->stream);
            CHECK_SUCCESS_GOTO(c, r == 0, unlock_and_fail,
                               "pa_stream_drop failed");
        }
    }

unlock:
    pa_threaded_mainloop_unlock(c->mainloop);
    return total;

unlock_and_fail:
    pa_threaded_mainloop_unlock(c->mainloop);
    return 0;
}

static size_t qpa_buffer_get_free(HWVoiceOut *hw)
{
    PAVoiceOut *p = (PAVoiceOut *)hw;
    PAConnection *c = p->g->conn;
    const pa_buffer_attr *ba = NULL;
    size_t l, most = 0;

    pa_threaded_mainloop_lock(c->mainloop);

    if (qpa_out_lost(p)) {
        l = audio_rate_peek_bytes(&p->lost.rate, &hw->info);
        goto unlock;
    }
    if (pa_stream_get_state(p->stream) != PA_STREAM_READY) {
        /* wait for stream to become ready */
        l = 0;
        goto unlock;
    }

    l = pa_stream_writable_size(p->stream);
    CHECK_SUCCESS_GOTO(c, l != (size_t) -1, unlock_and_fail,
                       "pa_stream_writable_size failed");
    ba = pa_stream_get_buffer_attr(p->stream);
    /*
     * A server whose buffer ran out may not have asked for all of it yet:
     * what is missing from its asking is no sound it holds.
     */
    most = ba && !p->dry ? ba->tlength : 0;

unlock:
    pa_threaded_mainloop_unlock(c->mainloop);
    if (ba) {
        audio_pcm_hw_held_out(hw, most > l ? (most - l) /
                              hw->info.bytes_per_frame : 0);
    }
    return l;

unlock_and_fail:
    pa_threaded_mainloop_unlock(c->mainloop);
    return 0;
}

/* The server ran out of the stream's samples, and says so once. */
static void qpa_underflow_cb(pa_stream *s, void *userdata)
{
    PAVoiceOut *p = userdata;

    p->dry = true;
}

/*
 * Give the server the silence before the guest's samples (start-reserve.h),
 * where the voice begins to play or begins again. Its cycle is the least the
 * server asks for at once. Called with the mainloop locked and the stream
 * ready, false where the server refuses it.
 */
static bool qpa_write_reserve(PAVoiceOut *p)
{
    HWVoiceOut *hw = &p->hw;
    const pa_buffer_attr *ba;
    g_autofree void *silence = NULL;
    size_t frames;

    if (!p->dry) {
        return true;
    }
    p->dry = false;
    ba = pa_stream_get_buffer_attr(p->stream);
    frames = audio_start_reserve_frames(
        hw->info.freq, ba ? ba->minreq / hw->info.bytes_per_frame : 0,
        hw->trim.gap_us);
    if (ba && hw->trim.gap_us) {
        /* The server's buffer takes what the gaps have added too. */
        pa_buffer_attr more = *ba;
        uint32_t length = p->ba.tlength +
                          pa_usec_to_bytes(hw->trim.gap_us, &p->ss);

        if (more.tlength < length) {
            pa_operation *o;

            more.tlength = length;
            o = pa_stream_set_buffer_attr(p->stream, &more, NULL, NULL);
            if (o) {
                pa_operation_unref(o);
            }
        }
    }
    silence = g_malloc(frames * hw->info.bytes_per_frame);
    audio_pcm_info_clear_buf(&hw->info, silence, frames);
    return pa_stream_write(p->stream, silence,
                           frames * hw->info.bytes_per_frame, NULL, 0LL,
                           PA_SEEK_RELATIVE) >= 0;
}

static void *qpa_get_buffer_out(HWVoiceOut *hw, size_t *size)
{
    PAVoiceOut *p = (PAVoiceOut *)hw;
    PAConnection *c = p->g->conn;
    void *ret;
    int r;

    pa_threaded_mainloop_lock(c->mainloop);

    if (qpa_out_lost(p)) {
        pa_threaded_mainloop_unlock(c->mainloop);
        *size = audio_rate_peek_bytes(&p->lost.rate, &hw->info);
        return NULL;
    }

    CHECK_SUCCESS_GOTO(c, qpa_write_reserve(p), unlock_and_fail,
                       "pa_stream_write failed");

    *size = -1;
    r = pa_stream_begin_write(p->stream, &ret, size);
    CHECK_SUCCESS_GOTO(c, r >= 0, unlock_and_fail,
                       "pa_stream_begin_write failed");

    pa_threaded_mainloop_unlock(c->mainloop);
    return ret;

unlock_and_fail:
    pa_threaded_mainloop_unlock(c->mainloop);
    *size = 0;
    return NULL;
}

static size_t qpa_put_buffer_out(HWVoiceOut *hw, void *data, size_t length)
{
    PAVoiceOut *p = (PAVoiceOut *)hw;
    PAConnection *c = p->g->conn;
    int r;

    pa_threaded_mainloop_lock(c->mainloop);

    /* Without a buffer, the voice was lost as it asked for one. */
    if (qpa_out_lost(p) || !data) {
        audio_rate_add_bytes(&p->lost.rate, length);
        goto unlock;
    }

    r = pa_stream_write(p->stream, data, length, NULL, 0LL, PA_SEEK_RELATIVE);
    CHECK_SUCCESS_GOTO(c, r >= 0, unlock_and_fail, "pa_stream_write failed");

unlock:
    pa_threaded_mainloop_unlock(c->mainloop);
    return length;

unlock_and_fail:
    pa_threaded_mainloop_unlock(c->mainloop);
    return 0;
}

static size_t qpa_write(HWVoiceOut *hw, void *data, size_t length)
{
    PAVoiceOut *p = (PAVoiceOut *) hw;
    PAConnection *c = p->g->conn;
    size_t l;
    int r;

    pa_threaded_mainloop_lock(c->mainloop);

    if (qpa_out_lost(p)) {
        l = audio_rate_get_bytes(&p->lost.rate, &hw->info, length);
        goto unlock;
    }
    if (pa_stream_get_state(p->stream) != PA_STREAM_READY) {
        /* wait for stream to become ready */
        l = 0;
        goto unlock;
    }

    l = pa_stream_writable_size(p->stream);

    CHECK_SUCCESS_GOTO(c, l != (size_t) -1, unlock_and_fail,
                       "pa_stream_writable_size failed");

    if (l > length) {
        l = length;
    }

    if (l) {
        CHECK_SUCCESS_GOTO(c, qpa_write_reserve(p), unlock_and_fail,
                           "pa_stream_write failed");
    }

    r = pa_stream_write(p->stream, data, l, NULL, 0LL, PA_SEEK_RELATIVE);
    CHECK_SUCCESS_GOTO(c, r >= 0, unlock_and_fail, "pa_stream_write failed");

unlock:
    pa_threaded_mainloop_unlock(c->mainloop);
    return l;

unlock_and_fail:
    pa_threaded_mainloop_unlock(c->mainloop);
    return 0;
}

static pa_sample_format_t audfmt_to_pa(AudioFormat afmt, bool big_endian)
{
    int format;

    switch (afmt) {
    case AUDIO_FORMAT_S8:
    case AUDIO_FORMAT_U8:
        format = PA_SAMPLE_U8;
        break;
    case AUDIO_FORMAT_S16:
    case AUDIO_FORMAT_U16:
        format = big_endian ? PA_SAMPLE_S16BE : PA_SAMPLE_S16LE;
        break;
    case AUDIO_FORMAT_S32:
    case AUDIO_FORMAT_U32:
        format = big_endian ? PA_SAMPLE_S32BE : PA_SAMPLE_S32LE;
        break;
    case AUDIO_FORMAT_F32:
        format = big_endian ? PA_SAMPLE_FLOAT32BE : PA_SAMPLE_FLOAT32LE;
        break;
    default:
        error_report("pulseaudio: Internal logic error: Bad audio format %d", afmt);
        format = PA_SAMPLE_U8;
        break;
    }
    return format;
}

static AudioFormat pa_to_audfmt (pa_sample_format_t fmt, bool *big_endian)
{
    switch (fmt) {
    case PA_SAMPLE_U8:
        return AUDIO_FORMAT_U8;
    case PA_SAMPLE_S16BE:
        *big_endian = true;
        return AUDIO_FORMAT_S16;
    case PA_SAMPLE_S16LE:
        *big_endian = false;
        return AUDIO_FORMAT_S16;
    case PA_SAMPLE_S32BE:
        *big_endian = true;
        return AUDIO_FORMAT_S32;
    case PA_SAMPLE_S32LE:
        *big_endian = false;
        return AUDIO_FORMAT_S32;
    case PA_SAMPLE_FLOAT32BE:
        *big_endian = true;
        return AUDIO_FORMAT_F32;
    case PA_SAMPLE_FLOAT32LE:
        *big_endian = false;
        return AUDIO_FORMAT_F32;
    default:
        error_report("pulseaudio: Internal logic error: Bad pa_sample_format %d", fmt);
        return AUDIO_FORMAT_U8;
    }
}

static void context_state_cb(pa_context *c, void *userdata)
{
    PAConnection *conn = userdata;

    switch (pa_context_get_state(c)) {
    case PA_CONTEXT_READY:
    case PA_CONTEXT_TERMINATED:
    case PA_CONTEXT_FAILED:
        pa_threaded_mainloop_signal(conn->mainloop, 0);
        break;

    case PA_CONTEXT_UNCONNECTED:
    case PA_CONTEXT_CONNECTING:
    case PA_CONTEXT_AUTHORIZING:
    case PA_CONTEXT_SETTING_NAME:
        break;
    }
}

static void stream_state_cb (pa_stream *s, void * userdata)
{
    PAConnection *c = userdata;

    switch (pa_stream_get_state (s)) {

    case PA_STREAM_READY:
    case PA_STREAM_FAILED:
    case PA_STREAM_TERMINATED:
        pa_threaded_mainloop_signal(c->mainloop, 0);
        break;

    case PA_STREAM_UNCONNECTED:
    case PA_STREAM_CREATING:
        break;
    }
}

/* The channel map of a stream of CHANNELS, false where none is known */
static bool qpa_channel_map_init(pa_channel_map *map, int channels)
{
    pa_channel_map_init(map);
    map->channels = channels;

    /*
     * TODO: This currently expects the only frontend supporting more than 2
     * channels is the usb-audio.  We will need some means to set channel
     * order when a new frontend gains multi-channel support.
     */
    switch (channels) {
    case 1:
        map->map[0] = PA_CHANNEL_POSITION_MONO;
        break;

    case 2:
        map->map[0] = PA_CHANNEL_POSITION_LEFT;
        map->map[1] = PA_CHANNEL_POSITION_RIGHT;
        break;

    case 6:
        map->map[0] = PA_CHANNEL_POSITION_FRONT_LEFT;
        map->map[1] = PA_CHANNEL_POSITION_FRONT_RIGHT;
        map->map[2] = PA_CHANNEL_POSITION_CENTER;
        map->map[3] = PA_CHANNEL_POSITION_LFE;
        map->map[4] = PA_CHANNEL_POSITION_REAR_LEFT;
        map->map[5] = PA_CHANNEL_POSITION_REAR_RIGHT;
        break;

    case 8:
        map->map[0] = PA_CHANNEL_POSITION_FRONT_LEFT;
        map->map[1] = PA_CHANNEL_POSITION_FRONT_RIGHT;
        map->map[2] = PA_CHANNEL_POSITION_CENTER;
        map->map[3] = PA_CHANNEL_POSITION_LFE;
        map->map[4] = PA_CHANNEL_POSITION_REAR_LEFT;
        map->map[5] = PA_CHANNEL_POSITION_REAR_RIGHT;
        map->map[6] = PA_CHANNEL_POSITION_SIDE_LEFT;
        map->map[7] = PA_CHANNEL_POSITION_SIDE_RIGHT;
        break;

    default:
        error_report("pulseaudio: unsupported channel count %d", channels);
        return false;
    }
    return true;
}

static pa_stream *qpa_simple_new (
        PAConnection *c,
        const char *name,
        pa_stream_direction_t dir,
        const char *dev,
        const pa_sample_spec *ss,
        const pa_buffer_attr *attr,
        pa_stream_notify_cb_t state_cb,
        void *state_userdata,
        int *rerror)
{
    int r;
    pa_stream *stream = NULL;
    pa_stream_flags_t flags;
    pa_channel_map map;

    pa_threaded_mainloop_lock(c->mainloop);

    if (!qpa_channel_map_init(&map, ss->channels)) {
        goto fail;
    }

    stream = pa_stream_new(c->context, name, ss, &map);
    if (!stream) {
        goto fail;
    }

    pa_stream_set_state_callback(stream, state_cb, state_userdata);

    flags = PA_STREAM_EARLY_REQUESTS;

    if (dev) {
        /* don't move the stream if the user specified a sink/source */
        flags |= PA_STREAM_DONT_MOVE;
    }

    if (dir == PA_STREAM_PLAYBACK) {
        r = pa_stream_connect_playback(stream, dev, attr, flags, NULL, NULL);
    } else {
        r = pa_stream_connect_record(stream, dev, attr, flags);
    }

    if (r < 0) {
        goto fail;
    }

    pa_threaded_mainloop_unlock(c->mainloop);

    return stream;

fail:
    pa_threaded_mainloop_unlock(c->mainloop);

    if (stream) {
        pa_stream_unref (stream);
    }

    *rerror = pa_context_errno(c->context);

    return NULL;
}

/* Give a playing stream the guest's volume, with the mainloop locked */
static void qpa_set_sink_input_volume(PAConnection *c, pa_stream *stream,
                                      Volume *vol)
{
    pa_operation *op;
    pa_cvolume v;
    int i;

    pa_cvolume_init(&v);

    v.channels = vol->channels;
    for (i = 0; i < vol->channels; ++i) {
        v.values[i] = qpa_volume(vol->vol[i]);
    }

    op = pa_context_set_sink_input_volume(c->context,
                                          pa_stream_get_index(stream),
                                          &v, NULL, NULL);
    if (!op) {
        qpa_logerr(pa_context_errno(c->context),
                   "set_sink_input_volume() failed");
    } else {
        pa_operation_unref(op);
    }

    op = pa_context_set_sink_input_mute(c->context,
                                        pa_stream_get_index(stream),
                                        vol->mute, NULL, NULL);
    if (!op) {
        qpa_logerr(pa_context_errno(c->context),
                   "set_sink_input_mute() failed");
    } else {
        pa_operation_unref(op);
    }
}

/* A playing stream takes the guest's last volume as it becomes ready */
static void playback_state_cb(pa_stream *s, void *userdata)
{
    PAVoiceOut *pa = userdata;

    if (pa_stream_get_state(s) == PA_STREAM_READY && pa->has_volume) {
        qpa_set_sink_input_volume(pa->g->conn, s, &pa->volume);
    }
    stream_state_cb(s, pa->g->conn);
}

/* Ends a stream whose server did, or whose device is gone */
static void qpa_stream_forget(pa_stream **stream)
{
    if (*stream) {
        pa_stream_set_state_callback(*stream, NULL, NULL);
        pa_stream_set_underflow_callback(*stream, NULL, NULL);
        pa_stream_unref(*stream);
        *stream = NULL;
    }
}

/* Opens the voice's stream, in place of one that ended */
static void qpa_open_out(PAVoiceOut *p)
{
    PAConnection *c = p->g->conn;
    Audiodev *dev = p->hw.s->dev;
    AudiodevPaPerDirectionOptions *ppdo = dev->u.pa.out;
    int error;

    pa_threaded_mainloop_lock(c->mainloop);
    qpa_stream_forget(&p->stream);
    p->stream = qpa_simple_new(
        c,
        ppdo->stream_name ?: dev->id,
        PA_STREAM_PLAYBACK,
        ppdo->name,
        &p->ss,
        &p->ba,                 /* buffering attributes */
        playback_state_cb,
        p,
        &error
        );
    if (p->stream) {
        p->dry = true;
        pa_stream_set_underflow_callback(p->stream, qpa_underflow_cb, p);
    } else {
        qpa_logerr(error, "pa_simple_new for playback failed");
    }
    pa_threaded_mainloop_unlock(c->mainloop);
}

static bool qpa_server(PAConnection *c)
{
    bool good;

    pa_threaded_mainloop_lock(c->mainloop);
    good = pa_context_get_state(c->context) == PA_CONTEXT_READY;
    pa_threaded_mainloop_unlock(c->mainloop);
    return good;
}

static int qpa_init_out(HWVoiceOut *hw, struct audsettings *as)
{
    AudioMixengBackend *amb = hw->s;
    AudioPa *apa = AUDIO_PA(amb);
    struct audsettings obt_as = *as;
    PAVoiceOut *pa = (PAVoiceOut *) hw;
    AudiodevPaOptions *popts = &amb->dev->u.pa;
    AudiodevPaPerDirectionOptions *ppdo = popts->out;

    pa->g = apa;
    pa->ss.format = audfmt_to_pa(as->fmt, as->big_endian);
    pa->ss.channels = as->nchannels;
    pa->ss.rate = as->freq;

    pa->ba.tlength = pa_usec_to_bytes(ppdo->latency, &pa->ss);
    pa->ba.minreq = pa_usec_to_bytes(
        MIN(ppdo->latency >> 2, (amb->dev->timer_period >> 2) * 3), &pa->ss);
    pa->ba.maxlength = -1;
    pa->ba.prebuf = -1;

    obt_as.fmt = pa_to_audfmt(pa->ss.format, &obt_as.big_endian);

    /* A voice opened while the server is away gets its stream later. */
    qpa_open_out(pa);
    if (!pa->stream && qpa_server(apa->conn)) {
        return -1;
    }

    audio_pcm_init_info (&hw->info, &obt_as);
    /* hw->samples counts in frames */
    hw->samples = audio_buffer_frames(
        qapi_AudiodevPaPerDirectionOptions_base(ppdo), &obt_as, 46440);
    hw->gap_most_us = AUDIO_TRIM_GAP_MOST_US;

    return 0;
}

static int qpa_init_in(HWVoiceIn *hw, struct audsettings *as)
{
    AudioMixengBackend *amb = hw->s;
    AudioPa *apa = AUDIO_PA(amb);
    struct audsettings obt_as = *as;
    PAVoiceIn *pa = (PAVoiceIn *) hw;
    AudiodevPaOptions *popts = &amb->dev->u.pa;
    AudiodevPaPerDirectionOptions *ppdo = popts->in;
    pa_channel_map map;

    pa->g = apa;
    pa->ss.format = audfmt_to_pa(as->fmt, as->big_endian);
    pa->ss.channels = as->nchannels;
    pa->ss.rate = as->freq;

    pa->ba.fragsize = pa_usec_to_bytes((amb->dev->timer_period >> 1) * 3,
                                       &pa->ss);
    pa->ba.maxlength = pa_usec_to_bytes(
        MAX(ppdo->latency, amb->dev->timer_period * 3), &pa->ss);
    pa->ba.minreq = -1;
    pa->ba.prebuf = -1;

    /* What the record stream would refuse, refused before it is opened */
    if (!qpa_channel_map_init(&map, pa->ss.channels)) {
        return -1;
    }

    obt_as.fmt = pa_to_audfmt(pa->ss.format, &obt_as.big_endian);

    audio_pcm_init_info (&hw->info, &obt_as);
    /* hw->samples counts in frames */
    hw->samples = audio_buffer_frames(
        qapi_AudiodevPaPerDirectionOptions_base(ppdo), &obt_as, 46440);

    return 0;
}

/* Wakes the wait for a stream being made (qpa_simple_disconnect) at its end */
static void qpa_create_wait_over(pa_mainloop_api *api, pa_time_event *e,
                                 const struct timeval *tv, void *userdata)
{
    PAConnection *c = userdata;

    pa_threaded_mainloop_signal(c->mainloop, 0);
}

/* A stream whose voice went while it was being made ends once it is made */
static void qpa_late_stream_cb(pa_stream *stream, void *userdata)
{
    if (pa_stream_get_state(stream) == PA_STREAM_READY) {
        pa_stream_disconnect(stream);
    }
}

static void qpa_simple_disconnect(PAConnection *c, pa_stream *stream)
{
    int err;

    /*
     * wait until actually connects. workaround pa bug #247
     * https://gitlab.freedesktop.org/pulseaudio/pulseaudio/issues/247
     */
    if (pa_stream_get_state(stream) == PA_STREAM_CREATING) {
        pa_usec_t end = pa_rtclock_now() + QPA_CREATE_WAIT_US;
        pa_time_event *e = pa_context_rttime_new(c->context, end,
                                                 qpa_create_wait_over, c);

        while (pa_stream_get_state(stream) == PA_STREAM_CREATING &&
               e && pa_rtclock_now() < end) {
            pa_threaded_mainloop_wait(c->mainloop);
        }
        if (e) {
            pa_threaded_mainloop_get_api(c->mainloop)->time_free(e);
        }
    }

    if (pa_stream_get_state(stream) == PA_STREAM_CREATING) {
        /*
         * The server does not answer, and QEMU waits here with its big lock
         * held: go on without it. The context holds the stream until then.
         */
        warn_report("pulseaudio: the server made no stream in %d ms, going on",
                    (int)(QPA_CREATE_WAIT_US / PA_USEC_PER_MSEC));
        pa_stream_set_underflow_callback(stream, NULL, NULL);
        pa_stream_set_state_callback(stream, qpa_late_stream_cb, NULL);
        pa_stream_unref(stream);
        return;
    }

    /*
     * The stream ends once the server answers, after the voice, which its
     * callbacks are given, is gone.
     */
    pa_stream_set_state_callback(stream, NULL, NULL);
    pa_stream_set_underflow_callback(stream, NULL, NULL);

    if (PA_STREAM_IS_GOOD(pa_stream_get_state(stream))) {
        err = pa_stream_disconnect(stream);
        if (err != 0) {
            error_report("pulseaudio: Failed to disconnect! err=%d", err);
        }
    }
    pa_stream_unref(stream);
}

static void qpa_fini_out (HWVoiceOut *hw)
{
    PAVoiceOut *pa = (PAVoiceOut *) hw;

    if (pa->stream) {
        PAConnection *c = pa->g->conn;

        pa_threaded_mainloop_lock(c->mainloop);
        qpa_simple_disconnect(c, pa->stream);
        pa->stream = NULL;
        pa_threaded_mainloop_unlock(c->mainloop);
    }
}

static void qpa_close_in(PAVoiceIn *pa)
{
    if (pa->stream) {
        PAConnection *c = pa->g->conn;

        pa_threaded_mainloop_lock(c->mainloop);
        if (pa->read_length &&
            PA_STREAM_IS_GOOD(pa_stream_get_state(pa->stream))) {
            int r = pa_stream_drop(pa->stream);
            if (r) {
                qpa_logerr(pa_context_errno(c->context),
                           "pa_stream_drop failed");
            }
        }
        pa->read_data = NULL;
        pa->read_length = 0;
        qpa_simple_disconnect(c, pa->stream);
        pa->stream = NULL;
        pa_threaded_mainloop_unlock(c->mainloop);
    }
}

static void qpa_fini_in (HWVoiceIn *hw)
{
    PAVoiceIn *pa = (PAVoiceIn *) hw;

    qpa_close_in(pa);
    g_free(pa->silence);
    pa->silence = NULL;
}

static void qpa_volume_out(HWVoiceOut *hw, Volume *vol)
{
    PAVoiceOut *pa = (PAVoiceOut *) hw;
    PAConnection *c = pa->g->conn;

    pa_threaded_mainloop_lock(c->mainloop);

    pa->volume = *vol;
    pa->has_volume = true;
    if (pa->stream && pa_stream_get_state(pa->stream) == PA_STREAM_READY) {
        qpa_set_sink_input_volume(c, pa->stream, vol);
    }

    pa_threaded_mainloop_unlock(c->mainloop);
}

/* Give a record stream the guest's volume, with the mainloop locked */
static void qpa_set_source_output_volume(PAConnection *c, pa_stream *stream,
                                         Volume *vol)
{
    pa_operation *op;
    pa_cvolume v;
    int i;

    pa_cvolume_init(&v);

    v.channels = vol->channels;
    for (i = 0; i < vol->channels; ++i) {
        v.values[i] = qpa_volume(vol->vol[i]);
    }

    op = pa_context_set_source_output_volume(c->context,
        pa_stream_get_index(stream),
        &v, NULL, NULL);
    if (!op) {
        qpa_logerr(pa_context_errno(c->context),
                   "set_source_output_volume() failed");
    } else {
        pa_operation_unref(op);
    }

    op = pa_context_set_source_output_mute(c->context,
        pa_stream_get_index(stream),
        vol->mute, NULL, NULL);
    if (!op) {
        qpa_logerr(pa_context_errno(c->context),
                   "set_source_output_mute() failed");
    } else {
        pa_operation_unref(op);
    }
}

static void qpa_volume_in(HWVoiceIn *hw, Volume *vol)
{
    PAVoiceIn *pa = (PAVoiceIn *) hw;
    PAConnection *c = pa->g->conn;

    pa_threaded_mainloop_lock(c->mainloop);

    pa->volume = *vol;
    pa->has_volume = true;
    if (pa->stream && pa_stream_get_state(pa->stream) == PA_STREAM_READY) {
        qpa_set_source_output_volume(c, pa->stream, vol);
    }

    pa_threaded_mainloop_unlock(c->mainloop);
}

/* A record stream takes the guest's last volume as it becomes ready */
static void record_state_cb(pa_stream *s, void *userdata)
{
    PAVoiceIn *pa = userdata;

    if (pa_stream_get_state(s) == PA_STREAM_READY && pa->has_volume) {
        qpa_set_source_output_volume(pa->g->conn, s, &pa->volume);
    }
    stream_state_cb(s, pa->g->conn);
}

/* Opens the voice's stream, in place of one that ended */
static void qpa_open_in(PAVoiceIn *p)
{
    PAConnection *c = p->g->conn;
    Audiodev *dev = p->hw.s->dev;
    AudiodevPaPerDirectionOptions *ppdo = dev->u.pa.in;
    int error;

    pa_threaded_mainloop_lock(c->mainloop);
    qpa_stream_forget(&p->stream);
    p->read_data = NULL;
    p->read_length = 0;
    p->stream = qpa_simple_new(
        c,
        ppdo->stream_name ?: dev->id,
        PA_STREAM_RECORD,
        ppdo->name,
        &p->ss,
        &p->ba,                 /* buffering attributes */
        record_state_cb,
        p,
        &error
        );
    if (!p->stream) {
        qpa_logerr(error, "pa_simple_new for capture failed");
    }
    pa_threaded_mainloop_unlock(c->mainloop);
}

/*
 * The record stream opens as the guest's capture starts, and closes as it
 * stops. Without a server, qpa_in_lost opens it once there is one.
 */
static void qpa_enable_in(HWVoiceIn *hw, bool enable)
{
    PAVoiceIn *pa = (PAVoiceIn *) hw;

    if (!enable) {
        qpa_close_in(pa);
    } else if (!pa->stream && qpa_server(pa->g->conn)) {
        qpa_open_in(pa);
    }
}

static void qpa_validate_per_direction_opts(Audiodev *dev,
                                            AudiodevPaPerDirectionOptions *pdo)
{
    if (!pdo->has_latency) {
        pdo->has_latency = true;
        pdo->latency = 46440;
    }
}

/* common */
static void *qpa_conn_init(const char *server)
{
    PAConnection *c = g_new0(PAConnection, 1);
    c->server = g_strdup(server);
    QTAILQ_INSERT_TAIL(&pa_conns, c, list);

    c->mainloop = pa_threaded_mainloop_new();
    if (!c->mainloop) {
        goto fail;
    }

    c->context = pa_context_new(pa_threaded_mainloop_get_api(c->mainloop),
                                audio_application_name());
    if (!c->context) {
        goto fail;
    }

    pa_context_set_state_callback(c->context, context_state_cb, c);

    if (pa_context_connect(c->context, server, 0, NULL) < 0) {
        qpa_logerr(pa_context_errno(c->context),
                   "pa_context_connect() failed");
        goto fail;
    }

    pa_threaded_mainloop_lock(c->mainloop);

    if (pa_threaded_mainloop_start(c->mainloop) < 0) {
        goto unlock_and_fail;
    }

    for (;;) {
        pa_context_state_t state;

        state = pa_context_get_state(c->context);

        if (state == PA_CONTEXT_READY) {
            break;
        }

        if (!PA_CONTEXT_IS_GOOD(state)) {
            qpa_logerr(pa_context_errno(c->context),
                       "Wrong context state");
            goto unlock_and_fail;
        }

        /* Wait until the context is ready */
        pa_threaded_mainloop_wait(c->mainloop);
    }

    pa_threaded_mainloop_unlock(c->mainloop);
    return c;

unlock_and_fail:
    pa_threaded_mainloop_unlock(c->mainloop);
fail:
    qpa_conn_fini(c);
    return NULL;
}

static bool
audio_pa_realize(AudioBackend *abe, Audiodev *dev, Error **errp)
{
    AudioPa *apa = AUDIO_PA(abe);
    AudiodevPaOptions *popts = &dev->u.pa;
    const char *server;
    PAConnection *c;

    assert(dev->driver == AUDIODEV_DRIVER_PA);

    if (!audio_pa_parent_class->realize(abe, dev, errp)) {
        return false;
    }

    if (!popts->server) {
        g_autofree char *pidfile = NULL;
        char *runtime;
        struct stat st;

        runtime = getenv("XDG_RUNTIME_DIR");
        if (!runtime) {
            error_setg(errp, "XDG_RUNTIME_DIR not set");
            return false;
        }
        pidfile = g_strdup_printf("%s/pulse/pid", runtime);
        if (stat(pidfile, &st) != 0) {
            error_setg_errno(errp, errno, "could not stat pidfile %s", pidfile);
            return false;
        }
    }

    qpa_validate_per_direction_opts(dev, popts->in);
    qpa_validate_per_direction_opts(dev, popts->out);

    server = popts->server;
    QTAILQ_FOREACH(c, &pa_conns, list) {
        if (server == NULL || c->server == NULL ?
            server == c->server :
            strcmp(server, c->server) == 0) {
            apa->conn = c;
            break;
        }
    }
    if (!apa->conn) {
        apa->conn = qpa_conn_init(server);
    }
    if (!apa->conn) {
        error_setg(errp, "could not connect to PulseAudio server");
        return false;
    }

    ++apa->conn->refcount;

    return true;
}

static void qpa_conn_fini(PAConnection *c)
{
    if (c->mainloop) {
        pa_threaded_mainloop_stop(c->mainloop);
    }

    if (c->context) {
        pa_context_disconnect(c->context);
        pa_context_unref(c->context);
    }

    if (c->mainloop) {
        pa_threaded_mainloop_free(c->mainloop);
    }

    QTAILQ_REMOVE(&pa_conns, c, list);
    g_free(c->server);
    g_free(c);
}

static void audio_pa_finalize(Object *obj)
{
    AudioPa *apa = AUDIO_PA(obj);
    PAConnection *c = apa->conn;

    if (c && --c->refcount == 0) {
        qpa_conn_fini(c);
    }
}

static void audio_pa_class_init(ObjectClass *klass, const void *data)
{
    AudioBackendClass *b = AUDIO_BACKEND_CLASS(klass);
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    audio_pa_parent_class = AUDIO_BACKEND_CLASS(object_class_get_parent(klass));

    b->realize = audio_pa_realize;
    k->max_voices_out = INT_MAX;
    k->max_voices_in = INT_MAX;
    k->voice_size_out = sizeof(PAVoiceOut);
    k->voice_size_in = sizeof(PAVoiceIn);

    k->init_out = qpa_init_out;
    k->fini_out = qpa_fini_out;
    k->write = qpa_write;
    k->buffer_get_free = qpa_buffer_get_free;
    k->get_buffer_out = qpa_get_buffer_out;
    k->put_buffer_out = qpa_put_buffer_out;
    k->volume_out = qpa_volume_out;

    k->init_in = qpa_init_in;
    k->fini_in = qpa_fini_in;
    k->read = qpa_read;
    k->get_buffer_in = qpa_get_buffer_in;
    k->put_buffer_in = qpa_put_buffer_in;
    k->enable_in = qpa_enable_in;
    k->volume_in = qpa_volume_in;
}

static const TypeInfo audio_types[] = {
    {
        .name = TYPE_AUDIO_PA,
        .parent = TYPE_AUDIO_MIXENG_BACKEND,
        .instance_size = sizeof(AudioPa),
        .class_init = audio_pa_class_init,
        .instance_finalize = audio_pa_finalize,
    },
};

DEFINE_TYPES(audio_types)
module_obj(TYPE_AUDIO_PA);
