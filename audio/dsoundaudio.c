/*
 * QEMU DirectSound audio driver
 *
 * Copyright (c) 2005 Vassili Karpov (malc)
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

/*
 * SEAL 1.07 by Carlos 'pel' Hasan was used as documentation
 */

#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "audio_int.h"
#include "dsound-ring.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "qom/object.h"

#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>

#include "trace.h"
#include "audio_win_int.h"

#define TYPE_AUDIO_DSOUND "audio-dsound"
OBJECT_DECLARE_SIMPLE_TYPE(AudioDsound, AUDIO_DSOUND)

#ifndef AUDCLNT_E_DEVICE_INVALIDATED
#define AUDCLNT_E_DEVICE_INVALIDATED ((HRESULT)0x88890004)
#endif

#define DSOUND_RETRY_NS NANOSECONDS_PER_SECOND

static AudioBackendClass *audio_dsound_parent_class;

typedef struct {
    uint64_t generation;
    int64_t retry_at;
    HRESULT error;
} DSoundEndpoint;

typedef struct {
    WAVEFORMATEX format;
    DWORD buffer_bytes;
    uint64_t generation;
    int64_t retry_at;
    bool active;
    bool failed;
} DSoundVoice;

struct AudioDsound {
    AudioMixengBackend parent_obj;

    LPDIRECTSOUND dsound;
    LPDIRECTSOUNDCAPTURE dsound_capture;
    DSoundEndpoint playback;
    DSoundEndpoint capture;
    HMODULE library;
    typeof(DirectSoundCreate) *create_out;
    typeof(DirectSoundCaptureCreate) *create_in;
};

/*
 * A playback voice writes only past DirectSound's write cursor: the bytes
 * between its play and write cursors DirectSound has mixed already, so what is
 * written there is not heard, and the buffer's audio from one turn earlier
 * plays in its place. The write position (hw.pos_emul) is placed
 * DSOUND_RESERVE_US past the write cursor, with silence before it, when the
 * voice starts, and again when the audio written runs out before the write
 * cursor, as far past it as the voice's gaps have taught it to keep, where
 * that is more: a guest that hands its audio over in periods, their arrivals
 * spread over some 50 ms about their pace, is played from that reserve without
 * a gap, where its frontend has the voice written as each period comes
 * (virtio-snd does). What the play cursor has passed becomes silence, so a
 * gap plays silence.
 *
 * The reserve is latency, and the host's device keeps its own clock: the
 * voice's trim (trim.h) plays out what the guest's posts show the
 * reserve need not hold, and matches the device's rate to the guest's,
 * through the mixing engine's resampler (audio_pcm_hw_trim_out), which
 * changes rate with no step in the audio. DirectSound's own frequency is
 * not used: on a Windows 11 host each IDirectSoundBuffer_SetFrequency, of any
 * size, moved the audio by 4 to 19 us some 35 ms later, a click.
 */

/* The frames of the fade after a gap. */
static size_t dsound_fade_frames(HWVoiceOut *hw)
{
    return muldiv64(hw->info.freq, DSOUND_FADE_US, 1000000);
}

/*
 * While its endpoint is unavailable, a playback voice drops its audio at its
 * rate by the virtual clock, as if into a buffer of hw.samples frames that the
 * clock empties: credit is the frames free in it, and rem what the clock has
 * emptied of the next frame, in frame nanoseconds, none once it is all free.
 * The calls made at one time share the frames free, a long wait frees no more
 * than the buffer, and the frames dropped are never owed to the clock.
 */
typedef struct {
    int64_t last_ns;
    uint64_t credit;
    uint32_t rem;
} DSoundDiscard;

typedef struct {
    HWVoiceOut hw;
    DSoundVoice voice;
    LPDIRECTSOUND device;
    LPDIRECTSOUNDBUFFER dsound_buffer;
    DSoundDiscard discard;
    bool first_time;
    /* The bytes from the play cursor, at play_pos, to the write position. */
    size_t filled;
    DWORD play_pos;
    /* When play_pos was read, and the buffer's length, in nanoseconds. */
    int64_t play_ns;
    int64_t buffer_ns;
    /* Whether audio was written since the write position was placed. */
    bool primed;
    /* The times the audio written ran out before the write cursor. */
    uint32_t gaps;
    /* The frames to come of the fade after a gap (dsound_fade_in). */
    size_t fade_left;
} DSoundVoiceOut;

typedef struct {
    HWVoiceIn hw;
    DSoundVoice voice;
    LPDIRECTSOUNDCAPTURE device;
    LPDIRECTSOUNDCAPTUREBUFFER dsound_capture_buffer;
    bool first_time;
} DSoundVoiceIn;

static const char *dserror(HRESULT hr)
{
    switch (hr) {
    case AUDCLNT_E_DEVICE_INVALIDATED:
        return "The audio endpoint was invalidated";
    case DS_OK:
        return "The method succeeded";
#ifdef DS_NO_VIRTUALIZATION
    case DS_NO_VIRTUALIZATION:
        return "The buffer was created, but another 3D algorithm was substituted";
#endif
#ifdef DS_INCOMPLETE
    case DS_INCOMPLETE:
        return "The method succeeded, but not all the optional effects were obtained";
#endif
#ifdef DSERR_ACCESSDENIED
    case DSERR_ACCESSDENIED:
        return "The request failed because access was denied";
#endif
#ifdef DSERR_ALLOCATED
    case DSERR_ALLOCATED:
        return "The request failed because resources, "
               "such as a priority level, were already in use "
               "by another caller";
#endif
#ifdef DSERR_ALREADYINITIALIZED
    case DSERR_ALREADYINITIALIZED:
        return "The object is already initialized";
#endif
#ifdef DSERR_BADFORMAT
    case DSERR_BADFORMAT:
        return "The specified wave format is not supported";
#endif
#ifdef DSERR_BADSENDBUFFERGUID
    case DSERR_BADSENDBUFFERGUID:
        return "The GUID specified in an audiopath file "
               "does not match a valid mix-in buffer";
#endif
#ifdef DSERR_BUFFERLOST
    case DSERR_BUFFERLOST:
        return "The buffer memory has been lost and must be restored";
#endif
#ifdef DSERR_BUFFERTOOSMALL
    case DSERR_BUFFERTOOSMALL:
        return "The buffer size is not great enough to "
               "enable effects processing";
#endif
#ifdef DSERR_CONTROLUNAVAIL
    case DSERR_CONTROLUNAVAIL:
        return "The buffer control (volume, pan, and so on) "
               "requested by the caller is not available. "
               "Controls must be specified when the buffer is created, "
               "using the dwFlags member of DSBUFFERDESC";
#endif
#ifdef DSERR_DS8_REQUIRED
    case DSERR_DS8_REQUIRED:
        return "A DirectSound object of class CLSID_DirectSound8 or later "
               "is required for the requested functionality. "
               "For more information, see IDirectSound8 Interface";
#endif
#ifdef DSERR_FXUNAVAILABLE
    case DSERR_FXUNAVAILABLE:
        return "The effects requested could not be found on the system, "
               "or they are in the wrong order or in the wrong location; "
               "for example, an effect expected in hardware "
               "was found in software";
#endif
#ifdef DSERR_GENERIC
    case DSERR_GENERIC:
        return "An undetermined error occurred inside the DirectSound subsystem";
#endif
#ifdef DSERR_INVALIDCALL
    case DSERR_INVALIDCALL:
        return "This function is not valid for the current state of this object";
#endif
#ifdef DSERR_INVALIDPARAM
    case DSERR_INVALIDPARAM:
        return "An invalid parameter was passed to the returning function";
#endif
#ifdef DSERR_NOAGGREGATION
    case DSERR_NOAGGREGATION:
        return "The object does not support aggregation";
#endif
#ifdef DSERR_NODRIVER
    case DSERR_NODRIVER:
        return "No sound driver is available for use, "
               "or the given GUID is not a valid DirectSound device ID";
#endif
#ifdef DSERR_NOINTERFACE
    case DSERR_NOINTERFACE:
        return "The requested COM interface is not available";
#endif
#ifdef DSERR_OBJECTNOTFOUND
    case DSERR_OBJECTNOTFOUND:
        return "The requested object was not found";
#endif
#ifdef DSERR_OTHERAPPHASPRIO
    case DSERR_OTHERAPPHASPRIO:
        return "Another application has a higher priority level, "
              "preventing this call from succeeding";
#endif
#ifdef DSERR_OUTOFMEMORY
    case DSERR_OUTOFMEMORY:
        return "The DirectSound subsystem could not allocate "
               "sufficient memory to complete the caller's request";
#endif
#ifdef DSERR_PRIOLEVELNEEDED
    case DSERR_PRIOLEVELNEEDED:
        return "A cooperative level of DSSCL_PRIORITY or higher is required";
#endif
#ifdef DSERR_SENDLOOP
    case DSERR_SENDLOOP:
        return "A circular loop of send effects was detected";
#endif
#ifdef DSERR_UNINITIALIZED
    case DSERR_UNINITIALIZED:
        return "The Initialize method has not been called "
               "or has not been called successfully "
               "before other methods were called";
#endif
#ifdef DSERR_UNSUPPORTED
    case DSERR_UNSUPPORTED:
        return "The function called is not supported at this time";
#endif
    default:
        return NULL;
    }

}

static bool dsound_endpoint_error(HRESULT hr)
{
    switch (hr) {
    case AUDCLNT_E_DEVICE_INVALIDATED:
    case DSERR_BUFFERLOST:
    case DSERR_NODRIVER:
    case DSERR_INVALIDCALL:
    case DSERR_PRIOLEVELNEEDED:
    case DSERR_UNINITIALIZED:
    case DSERR_GENERIC:
    case DSERR_OBJECTNOTFOUND:
        return true;
    default:
        return false;
    }
}

static HRESULT dsound_open_device_out(AudioDsound *s)
{
    LPDIRECTSOUND device;
    HRESULT hr = s->create_out(NULL, &device, NULL);

    if (FAILED(hr)) {
        return hr;
    }
    hr = IDirectSound_SetCooperativeLevel(device, GetDesktopWindow(),
                                          DSSCL_PRIORITY);
    if (FAILED(hr)) {
        IDirectSound_Release(device);
        return hr;
    }
    s->dsound = device;
    return DS_OK;
}

static HRESULT dsound_open_device_in(AudioDsound *s)
{
    LPDIRECTSOUNDCAPTURE device;
    HRESULT hr = s->create_in(NULL, &device, NULL);

    if (FAILED(hr)) {
        return hr;
    }
    s->dsound_capture = device;
    return DS_OK;
}

static HRESULT dsound_resume_out(DSoundVoiceOut *ds, bool *buffer_lost);
static HRESULT dsound_resume_in(DSoundVoiceIn *ds, bool *buffer_lost);

/* Start dropping with the buffer full, from the virtual clock's time now. */
static void dsound_discard_start(DSoundVoiceOut *ds)
{
    ds->discard.last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    ds->discard.credit = 0;
    ds->discard.rem = 0;
}

#include "dsound_template.h"
#define DSBTYPE_IN
#include "dsound_template.h"
#undef DSBTYPE_IN

/* Fill @len bytes of the buffer from @pos with silence. */
static HRESULT dsound_clear_out(DSoundVoiceOut *ds, DWORD pos, size_t len,
                                bool entire)
{
    HWVoiceOut *hw = &ds->hw;
    size_t bpf = hw->info.bytes_per_frame;
    LPVOID p1, p2;
    DWORD blen1, blen2;
    HRESULT hr;

    if (!len) {
        return DS_OK;
    }
    hr = dsound_lock_out(ds, pos, len, &p1, &p2, &blen1, &blen2,
                         entire ? DSBLOCK_ENTIREBUFFER : 0);
    if (FAILED(hr)) {
        return hr;
    }
    if (entire) {
        trace_dsound_clear_sample(p1, blen1, blen1 / bpf, p2, blen2,
                                  blen2 / bpf);
    }
    if (blen1) {
        audio_pcm_info_clear_buf(&hw->info, p1, blen1 / bpf);
    }
    if (blen2) {
        audio_pcm_info_clear_buf(&hw->info, p2, blen2 / bpf);
    }
    return IDirectSoundBuffer_Unlock(ds->dsound_buffer, p1, blen1, p2, blen2);
}

static HRESULT dsound_start_out(DSoundVoiceOut *ds)
{
    HRESULT hr = dsound_clear_out(ds, 0, ds->hw.size_emul, true);

    if (FAILED(hr)) {
        return hr;
    }
    ds->first_time = true;
    ds->fade_left = 0;
    ds->filled = ds->hw.size_emul;
    return IDirectSoundBuffer_Play(ds->dsound_buffer, 0, 0, DSBPLAY_LOOPING);
}

static HRESULT dsound_restore_out(DSoundVoiceOut *ds)
{
    HRESULT hr = IDirectSoundBuffer_Restore(ds->dsound_buffer);

    return FAILED(hr) ? hr : dsound_start_out(ds);
}

static HRESULT dsound_resume_out(DSoundVoiceOut *ds, bool *buffer_lost)
{
    HRESULT hr = dsound_start_out(ds);

    *buffer_lost = hr == DSERR_BUFFERLOST;
    return *buffer_lost ? dsound_restore_out(ds) : hr;
}

/*
 * Place the write position the voice's reserve (dsound_reserve) past the write
 * cursor @wpos, with silence from the write cursor to it. Where the buffer is
 * too short for that, the write position stops a frame short of the play
 * cursor, so the voice still has room to write. After a gap the audio that
 * comes next fades in; a sound's start is the guest's own, and is left as it
 * is.
 */
static HRESULT dsound_place_out(HWVoiceOut *hw, DWORD ppos, DWORD wpos)
{
    DSoundVoiceOut *ds = (DSoundVoiceOut *)hw;
    size_t bpf = hw->info.bytes_per_frame;
    size_t lead = audio_ring_dist(wpos, ppos, hw->size_emul);
    size_t reserve;

    if (ds->primed) {
        ds->gaps++;
        ds->fade_left = dsound_fade_frames(hw);
        audio_trim_gap(&hw->trim);
    } else {
        audio_trim_restart(&hw->trim);
    }
    reserve = dsound_reserve(hw->info.freq, bpf, hw->size_emul, lead,
                             hw->trim.keep_us);
    trace_dsound_place_out(hw, ppos, wpos, ds->filled, reserve, ds->primed,
                           ds->gaps);
    audio_pcm_hw_trim_out(hw, (int64_t)hw->trim.offset_hz * 1000);
    hw->pos_emul = (wpos + reserve) % hw->size_emul;
    ds->filled = lead + reserve;
    ds->primed = false;
    return dsound_clear_out(ds, wpos, reserve, false);
}

static HRESULT dsound_update_out(HWVoiceOut *hw, int64_t now)
{
    DSoundVoiceOut *ds = (DSoundVoiceOut *) hw;
    LPDIRECTSOUNDBUFFER dsb = ds->dsound_buffer;
    size_t bpf = hw->info.bytes_per_frame;
    size_t played, lead;
    HRESULT hr;
    DWORD ppos, wpos;

    hr = IDirectSoundBuffer_GetCurrentPosition(dsb, &ppos, &wpos);
    if (FAILED(hr)) {
        return hr;
    }
    /* Whole frames: the play cursor's frame, and the first past the write's. */
    ppos = dsound_play_frame(ppos, bpf);
    wpos = dsound_write_frame(wpos, bpf, hw->size_emul);

    /*
     * The play cursor's advance since the last read, which reads it more
     * often than once a turn of the buffer, short of a stall of the main
     * loop: after one of most of a turn, the audio written counts as played.
     * What it played becomes silence, which a gap then plays rather than the
     * audio of a turn earlier.
     */
    played = audio_ring_dist(ppos, ds->play_pos, hw->size_emul);
    if (ds->first_time) {
        ds->first_time = false;
        ds->primed = false;
    } else {
        hr = dsound_clear_out(ds, ds->play_pos, played, false);
        if (FAILED(hr)) {
            return hr;
        }
        ds->filled = dsound_filled_after(ds->filled, played,
                                         now - ds->play_ns, ds->buffer_ns);
    }
    ds->play_pos = ppos;
    ds->play_ns = now;

    /*
     * Until audio comes, the write position keeps its place past the write
     * cursor; once the audio written runs out before the write cursor, it
     * takes it again, a gap of silence.
     */
    lead = audio_ring_dist(wpos, ppos, hw->size_emul);
    if (!ds->primed || ds->filled < lead) {
        hr = dsound_place_out(hw, ppos, wpos);
        if (FAILED(hr)) {
            return hr;
        }
    } else {
        audio_pcm_hw_margin_out(hw, muldiv64((ds->filled - lead) / bpf,
                                             1000000, hw->info.freq));
    }
    trace_dsound_buffer_get_free(hw, ppos, wpos, ds->filled);

    return DS_OK;
}

/* The bytes the voice can drop now: the frames the clock has freed. */
static size_t dsound_discard_free(DSoundVoiceOut *ds)
{
    DSoundDiscard *d = &ds->discard;
    uint64_t frames = ds->hw.samples;
    uint64_t freq = ds->hw.info.freq;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now > d->last_ns && d->credit < frames) {
        uint64_t elapsed = (uint64_t)now - (uint64_t)d->last_ns;
        /* What frees the rest of the buffer, in frame nanoseconds. */
        uint64_t rest = (frames - d->credit) * NANOSECONDS_PER_SECOND - d->rem;

        if (elapsed >= DIV_ROUND_UP(rest, freq)) {
            d->credit = frames;
            d->rem = 0;
        } else {
            uint64_t sum = elapsed * freq + d->rem;

            d->credit += sum / NANOSECONDS_PER_SECOND;
            d->rem = sum % NANOSECONDS_PER_SECOND;
        }
    }
    /* After a clock that went back, the time is counted from its new place. */
    d->last_ns = now;
    return d->credit * ds->hw.info.bytes_per_frame;
}

/* Drop what whole frames of @len bytes are free, and return their bytes. */
static size_t dsound_discard_out(DSoundVoiceOut *ds, size_t len)
{
    size_t bpf = ds->hw.info.bytes_per_frame;
    size_t frames = MIN(len, dsound_discard_free(ds)) / bpf;

    ds->discard.credit -= frames;
    return frames * bpf;
}

static size_t dsound_buffer_get_free(HWVoiceOut *hw)
{
    DSoundVoiceOut *ds = (DSoundVoiceOut *)hw;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    HRESULT hr;

    if (!ds->voice.active) {
        return 0;
    }
    if (dsound_prepare_out(ds, now)) {
        bool buffer_lost;

        hr = dsound_update_out(hw, now);
        buffer_lost = hr == DSERR_BUFFERLOST;

        if (buffer_lost) {
            hr = dsound_restore_out(ds);
            if (SUCCEEDED(hr)) {
                hr = dsound_update_out(hw, now);
            }
        }
        if (SUCCEEDED(hr)) {
            dsound_recovered_out(ds);
            return hw->size_emul - ds->filled;
        }
        dsound_fail_out(ds, hr, now, buffer_lost);
    }
    return dsound_discard_free(ds);
}

static HRESULT dsound_get_playback_buffer(DSoundVoiceOut *ds, size_t size,
                                          void **buf, DWORD *len)
{
    HWVoiceOut *hw = &ds->hw;

    /* Never over audio not yet played. */
    size = MIN(size, hw->size_emul - hw->pos_emul);
    size = MIN(size, hw->size_emul - ds->filled);
    size -= size % hw->info.bytes_per_frame;
    if (!size) {
        *len = 0;
        *buf = NULL;
        return DS_OK;
    }
    return dsound_lock_out(ds, hw->pos_emul, size, buf, NULL, len, NULL, 0);
}

static void *dsound_get_buffer_out(HWVoiceOut *hw, size_t *size)
{
    DSoundVoiceOut *ds = (DSoundVoiceOut *)hw;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    DWORD len;
    void *buf;
    HRESULT hr;

    if (!ds->voice.active) {
        *size = 0;
        return NULL;
    }
    if (!ds->dsound_buffer || !dsound_current_out(ds)) {
        dsound_buffer_get_free(hw);
    }
    if (ds->dsound_buffer) {
        bool buffer_lost;

        hr = dsound_get_playback_buffer(ds, *size, &buf, &len);
        buffer_lost = hr == DSERR_BUFFERLOST;

        if (buffer_lost) {
            hr = dsound_restore_out(ds);
            if (SUCCEEDED(hr)) {
                hr = dsound_update_out(hw, now);
            }
            if (SUCCEEDED(hr)) {
                hr = dsound_get_playback_buffer(ds, *size, &buf, &len);
            }
        }
        if (SUCCEEDED(hr)) {
            *size = len;
            return buf;
        }
        dsound_fail_out(ds, hr, now, buffer_lost);
    }

    /* The mix engine and generic writer skip copying to a NULL buffer. */
    *size = MIN(*size, dsound_discard_free(ds));
    *size -= *size % hw->info.bytes_per_frame;
    return NULL;
}

static size_t dsound_put_buffer_out(HWVoiceOut *hw, void *buf, size_t len)
{
    DSoundVoiceOut *ds = (DSoundVoiceOut *)hw;
    HRESULT hr;

    if (!buf) {
        return dsound_discard_out(ds, len);
    }
    if (ds->fade_left && (hw->info.af == AUDIO_FORMAT_F32 ||
                          hw->info.af == AUDIO_FORMAT_S16)) {
        ds->fade_left = dsound_fade_in(buf, len / hw->info.bytes_per_frame,
                                       hw->info.nchannels,
                                       hw->info.af == AUDIO_FORMAT_F32,
                                       ds->fade_left, dsound_fade_frames(hw));
    }
    hr = IDirectSoundBuffer_Unlock(ds->dsound_buffer, buf, len, NULL, 0);
    if (FAILED(hr)) {
        /* A restore would discard the data written through this lock. */
        dsound_fail_out(ds, hr, qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
                        false);
        return 0;
    }
    hw->pos_emul = (hw->pos_emul + len) % hw->size_emul;
    ds->filled += len;
    if (len) {
        ds->primed = true;
    }
    return len;
}

static HRESULT dsound_start_in(DSoundVoiceIn *ds)
{
    ds->first_time = true;
    return IDirectSoundCaptureBuffer_Start(ds->dsound_capture_buffer,
                                           DSCBSTART_LOOPING);
}

static HRESULT dsound_restore_in(DSoundVoiceIn *ds)
{
    HRESULT hr;

    /* Capture buffers have no Restore method. */
    dsound_close_in(ds);
    hr = dsound_open_buffer_in(ds, false);
    return FAILED(hr) ? hr : dsound_start_in(ds);
}

static HRESULT dsound_resume_in(DSoundVoiceIn *ds, bool *buffer_lost)
{
    HRESULT hr = dsound_start_in(ds);

    *buffer_lost = hr == DSERR_BUFFERLOST;
    return *buffer_lost ? dsound_restore_in(ds) : hr;
}

static HRESULT dsound_read_in(DSoundVoiceIn *ds, size_t size, void **buf,
                              DWORD *len)
{
    HWVoiceIn *hw = &ds->hw;
    DWORD rpos;
    HRESULT hr = IDirectSoundCaptureBuffer_GetCurrentPosition(
        ds->dsound_capture_buffer, NULL, &rpos);

    if (FAILED(hr)) {
        return hr;
    }
    rpos -= rpos % hw->info.bytes_per_frame;
    if (ds->first_time) {
        hw->pos_emul = rpos;
        ds->first_time = false;
    }
    size = MIN(size, audio_ring_dist(rpos, hw->pos_emul, hw->size_emul));
    size = MIN(size, hw->size_emul - hw->pos_emul);
    size -= size % hw->info.bytes_per_frame;
    if (!size) {
        *len = 0;
        *buf = NULL;
        return DS_OK;
    }
    return dsound_lock_in(ds, hw->pos_emul, size, buf, NULL, len, NULL, 0);
}

static void *dsound_get_buffer_in(HWVoiceIn *hw, size_t *size)
{
    DSoundVoiceIn *ds = (DSoundVoiceIn *)hw;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    DWORD len;
    void *buf;
    HRESULT hr;
    bool buffer_lost;

    if (!ds->voice.active || !dsound_prepare_in(ds, now)) {
        *size = 0;
        return NULL;
    }
    hr = dsound_read_in(ds, *size, &buf, &len);
    buffer_lost = hr == DSERR_BUFFERLOST;
    if (buffer_lost) {
        hr = dsound_restore_in(ds);
        if (SUCCEEDED(hr)) {
            hr = dsound_read_in(ds, *size, &buf, &len);
        }
    }
    if (FAILED(hr)) {
        dsound_fail_in(ds, hr, now, buffer_lost);
        *size = 0;
        return NULL;
    }
    dsound_recovered_in(ds);
    *size = len;
    return buf;
}

static void dsound_put_buffer_in(HWVoiceIn *hw, void *buf, size_t len)
{
    DSoundVoiceIn *ds = (DSoundVoiceIn *)hw;
    HRESULT hr = IDirectSoundCaptureBuffer_Unlock(ds->dsound_capture_buffer,
                                                  buf, len, NULL, 0);

    if (FAILED(hr)) {
        bool buffer_lost = hr == DSERR_BUFFERLOST;

        if (buffer_lost) {
            hr = dsound_restore_in(ds);
        }
        if (FAILED(hr)) {
            dsound_fail_in(ds, hr, qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
                           buffer_lost);
        }
        return;
    }
    hw->pos_emul = (hw->pos_emul + len) % hw->size_emul;
}

static void audio_dsound_finalize(Object *obj)
{
    AudioDsound *s = AUDIO_DSOUND(obj);
    HWVoiceOut *out;
    HWVoiceIn *in;

    /* QOM finalizes this object before the mixer's voice cleanup. */
    QLIST_FOREACH(out, &s->parent_obj.hw_head_out, entries) {
        dsound_fini_out(out);
    }
    QLIST_FOREACH(in, &s->parent_obj.hw_head_in, entries) {
        dsound_fini_in(in);
    }
    if (s->dsound) {
        IDirectSound_Release(s->dsound);
    }
    if (s->dsound_capture) {
        IDirectSoundCapture_Release(s->dsound_capture);
    }
    if (s->library) {
        FreeLibrary(s->library);
    }
}

static bool
audio_dsound_realize(AudioBackend *abe, Audiodev *dev, Error **errp)
{
    AudioDsound *s = AUDIO_DSOUND(abe);
    AudiodevDsoundOptions *dso = &dev->u.dsound;

    assert(dev->driver == AUDIODEV_DRIVER_DSOUND);

    if (!audio_dsound_parent_class->realize(abe, dev, errp)) {
        return false;
    }
    if (!dso->has_latency) {
        dso->has_latency = true;
        dso->latency = 10000; /* 10 ms */
    }

    /* Voice callbacks can reconnect from a thread other than this one. */
    s->library = LoadLibraryExW(L"dsound.dll", NULL,
                                LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s->library) {
        error_setg_win32(errp, GetLastError(), "Could not load dsound.dll");
        return false;
    }
    s->create_out = (typeof(s->create_out))GetProcAddress(s->library,
                                                        "DirectSoundCreate");
    s->create_in = (typeof(s->create_in))GetProcAddress(
        s->library, "DirectSoundCaptureCreate");
    if (!s->create_out || !s->create_in) {
        error_setg(errp, "Could not find the device creation functions in "
                   "dsound.dll");
        return false;
    }
    return true;
}

static void audio_dsound_class_init(ObjectClass *klass, const void *data)
{
    AudioBackendClass *b = AUDIO_BACKEND_CLASS(klass);
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    audio_dsound_parent_class = AUDIO_BACKEND_CLASS(object_class_get_parent(klass));

    b->realize = audio_dsound_realize;
    k->max_voices_out = INT_MAX;
    k->max_voices_in = 1;
    k->voice_size_out = sizeof(DSoundVoiceOut);
    k->voice_size_in = sizeof(DSoundVoiceIn);

    k->init_out = dsound_init_out;
    k->fini_out = dsound_fini_out;
    k->write = audio_generic_write;
    k->buffer_get_free = dsound_buffer_get_free;
    k->get_buffer_out = dsound_get_buffer_out;
    k->put_buffer_out = dsound_put_buffer_out;
    k->enable_out = dsound_enable_out;

    k->init_in = dsound_init_in;
    k->fini_in = dsound_fini_in;
    k->read = audio_generic_read;
    k->get_buffer_in = dsound_get_buffer_in;
    k->put_buffer_in = dsound_put_buffer_in;
    k->enable_in = dsound_enable_in;
}

static const TypeInfo audio_types[] = {
    {
        .name = TYPE_AUDIO_DSOUND,
        .parent = TYPE_AUDIO_MIXENG_BACKEND,
        .instance_size = sizeof(AudioDsound),
        .class_init = audio_dsound_class_init,
        .instance_finalize = audio_dsound_finalize,
    },
};

DEFINE_TYPES(audio_types)
module_obj(TYPE_AUDIO_DSOUND);
