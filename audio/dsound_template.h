/*
 * QEMU DirectSound audio driver header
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
#ifdef DSBTYPE_IN
#define NAME "capture buffer"
#define TYPE in
#define IFACE IDirectSoundCaptureBuffer
#define DEVICE_IFACE IDirectSoundCapture
#define FIELD dsound_capture_buffer
#define DEVICE dsound_capture
#define ENDPOINT capture
#define HWVOICE HWVoiceIn
#define DSOUNDVOICE DSoundVoiceIn
#define BUFFER_DESC DSCBUFFERDESC
#define BUFFER_CAPS DSCBCAPS
#define BUFFER_US 92880
#else
#define NAME "playback buffer"
#define TYPE out
#define IFACE IDirectSoundBuffer
#define DEVICE_IFACE IDirectSound
#define FIELD dsound_buffer
#define DEVICE dsound
#define ENDPOINT playback
#define HWVOICE HWVoiceOut
#define DSOUNDVOICE DSoundVoiceOut
#define BUFFER_DESC DSBUFFERDESC
#define BUFFER_CAPS DSBCAPS
/* Allow room for the reserve and the guest's periods beyond it. */
#define BUFFER_US 185760
#endif

static HRESULT glue(dsound_lock_, TYPE)(DSOUNDVOICE *ds, DWORD pos, DWORD len,
                                       LPVOID *p1, LPVOID *p2, DWORD *len1,
                                       DWORD *len2, DWORD flags)
{
    size_t bpf = ds->hw.info.bytes_per_frame;
    HRESULT hr = glue(IFACE, _Lock)(ds->FIELD, pos, len, p1, len1, p2, len2,
                                  flags);

    if (FAILED(hr)) {
        return hr;
    }
    if (*len1 % bpf || (!*p1 && *len1) ||
        (p2 && (*len2 % bpf || (!*p2 && *len2)))) {
        glue(IFACE, _Unlock)(ds->FIELD, *p1, *len1,
                             p2 ? *p2 : NULL, p2 ? *len2 : 0);
        return DSERR_INVALIDPARAM;
    }
    return DS_OK;
}

static void glue(dsound_close_, TYPE)(DSOUNDVOICE *ds)
{
    if (ds->FIELD) {
        glue(IFACE, _Stop)(ds->FIELD);
        glue(IFACE, _Release)(ds->FIELD);
        ds->FIELD = NULL;
        glue(DEVICE_IFACE, _Release)(ds->device);
        ds->device = NULL;
    }
}

static void glue(dsound_fini_, TYPE)(HWVOICE *hw)
{
    DSOUNDVOICE *ds = (DSOUNDVOICE *)hw;

    ds->voice.active = false;
    glue(dsound_close_, TYPE)(ds);
}

static bool glue(dsound_current_, TYPE)(DSOUNDVOICE *ds)
{
    AudioDsound *s = AUDIO_DSOUND(ds->hw.s);

    return ds->voice.generation == s->ENDPOINT.generation;
}

static void glue(dsound_fail_, TYPE)(DSOUNDVOICE *ds, HRESULT hr, int64_t now,
                                      bool buffer_lost)
{
    AudioDsound *s = AUDIO_DSOUND(ds->hw.s);
    DSoundVoice *voice = &ds->voice;
    DSoundEndpoint *endpoint = &s->ENDPOINT;

    glue(dsound_close_, TYPE)(ds);
    if (glue(dsound_current_, TYPE)(ds) && s->DEVICE &&
        (buffer_lost || dsound_endpoint_error(hr))) {
        /* Each remaining buffer holds its own reference to the old device. */
        glue(DEVICE_IFACE, _Release)(s->DEVICE);
        s->DEVICE = NULL;
        endpoint->generation++;
        endpoint->error = hr;
        endpoint->retry_at = now + DSOUND_RETRY_NS;
    }
    voice->generation = endpoint->generation;
    voice->retry_at = now + DSOUND_RETRY_NS;
    if (!voice->failed) {
        const char *reason = dserror(hr);

        error_report("dsound: " NAME " unavailable (HRESULT 0x%08lx): %s",
                     (unsigned long)hr, reason ? reason : "Unknown error");
        voice->failed = true;
#ifndef DSBTYPE_IN
        dsound_discard_start(ds);
        audio_pcm_hw_trim_out(&ds->hw, 0);
#endif
    }
}

static void glue(dsound_recovered_, TYPE)(DSOUNDVOICE *ds)
{
    if (ds->voice.failed) {
        info_report("dsound: " NAME " recovered");
        ds->voice.failed = false;
        ds->voice.retry_at = 0;
    }
}

static HRESULT glue(dsound_open_buffer_, TYPE)(DSOUNDVOICE *ds, bool initial)
{
    HWVOICE *hw = &ds->hw;
    AudioDsound *s = AUDIO_DSOUND(hw->s);
    BUFFER_DESC bd = {
        .dwSize = sizeof(bd),
        .dwBufferBytes = ds->voice.buffer_bytes,
        .lpwfxFormat = &ds->voice.format,
#ifndef DSBTYPE_IN
        .dwFlags = DSBCAPS_GLOBALFOCUS | DSBCAPS_GETCURRENTPOSITION2,
#endif
    };
    BUFFER_CAPS bc = { .dwSize = sizeof(bc) };
    struct audsettings obtained;
    WAVEFORMATEX format;
    HRESULT hr;

#ifdef DSBTYPE_IN
    hr = IDirectSoundCapture_CreateCaptureBuffer(s->DEVICE, &bd, &ds->FIELD,
                                                NULL);
#else
    hr = IDirectSound_CreateSoundBuffer(s->DEVICE, &bd, &ds->FIELD, NULL);
#endif
    if (FAILED(hr)) {
        ds->FIELD = NULL;
        return hr;
    }
    ds->device = s->DEVICE;
    glue(DEVICE_IFACE, _AddRef)(ds->device);

    hr = glue(IFACE, _GetFormat)(ds->FIELD, &format, sizeof(format), NULL);
    if (FAILED(hr)) {
        return hr;
    }
    trace_dsound_wave_format(format.wFormatTag, format.nChannels,
                             format.nSamplesPerSec, format.nAvgBytesPerSec,
                             format.nBlockAlign, format.wBitsPerSample,
                             format.cbSize);
    if (initial) {
        if (waveformat_to_audio_settings(&format, &obtained)) {
            return DSERR_BADFORMAT;
        }
        obtained.big_endian = false;
        audio_pcm_init_info(&hw->info, &obtained);
    } else if (format.wFormatTag != ds->voice.format.wFormatTag ||
               format.nSamplesPerSec != hw->info.freq ||
               format.nChannels != hw->info.nchannels ||
               format.wBitsPerSample != ds->voice.format.wBitsPerSample) {
        /* The mixer already has voices using this PCM format. */
        return DSERR_BADFORMAT;
    }

    hr = glue(IFACE, _GetCaps)(ds->FIELD, &bc);
    if (FAILED(hr)) {
        return hr;
    }
    if (!bc.dwBufferBytes || bc.dwBufferBytes % hw->info.bytes_per_frame) {
        return DSERR_INVALIDPARAM;
    }
    hw->size_emul = bc.dwBufferBytes;
    if (initial) {
        waveformat_from_audio_settings(&ds->voice.format, &obtained);
        hw->samples = bc.dwBufferBytes / hw->info.bytes_per_frame;
    }
    hw->pos_emul = 0;
#ifndef DSBTYPE_IN
    ds->buffer_ns = muldiv64(bc.dwBufferBytes / hw->info.bytes_per_frame,
                            NANOSECONDS_PER_SECOND, hw->info.freq);
    audio_trim_init(&hw->trim, hw->info.freq);
    hw->trim.keep_max_us = DSOUND_KEEP_MAX_US;
#endif
    trace_dsound_buffer_bytes(bc.dwBufferBytes, bd.dwBufferBytes);
    return DS_OK;
}

static HRESULT glue(dsound_connect_, TYPE)(DSOUNDVOICE *ds, int64_t now,
                                           bool initial)
{
    AudioDsound *s = AUDIO_DSOUND(ds->hw.s);
    DSoundEndpoint *endpoint = &s->ENDPOINT;
    HRESULT hr;

    ds->voice.generation = endpoint->generation;
    if (!s->DEVICE) {
        if (now < endpoint->retry_at) {
            return endpoint->error;
        }
        hr = glue(dsound_open_device_, TYPE)(s);
        if (FAILED(hr)) {
            endpoint->error = hr;
            endpoint->retry_at = now + DSOUND_RETRY_NS;
            return hr;
        }
    }
    return glue(dsound_open_buffer_, TYPE)(ds, initial);
}

static bool glue(dsound_prepare_, TYPE)(DSOUNDVOICE *ds, int64_t now)
{
    AudioDsound *s = AUDIO_DSOUND(ds->hw.s);
    HRESULT hr;
    bool buffer_lost = false;

    if (!glue(dsound_current_, TYPE)(ds)) {
        glue(dsound_fail_, TYPE)(ds, s->ENDPOINT.error, now, false);
        ds->voice.retry_at = s->ENDPOINT.retry_at;
    }
    if (ds->FIELD) {
        return true;
    }
    if (now < ds->voice.retry_at ||
        (!s->DEVICE && now < s->ENDPOINT.retry_at)) {
        return false;
    }
    hr = glue(dsound_connect_, TYPE)(ds, now, false);
    if (SUCCEEDED(hr)) {
        hr = glue(dsound_resume_, TYPE)(ds, &buffer_lost);
    }
    if (FAILED(hr)) {
        glue(dsound_fail_, TYPE)(ds, hr, now, buffer_lost);
        return false;
    }
    return true;
}

static void glue(dsound_enable_, TYPE)(HWVOICE *hw, bool enable)
{
    DSOUNDVOICE *ds = (DSOUNDVOICE *)hw;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    HRESULT hr;

    if (enable == ds->voice.active) {
        return;
    }
    ds->voice.active = enable;
    if (!enable) {
        if (ds->FIELD && glue(dsound_current_, TYPE)(ds)) {
            hr = glue(IFACE, _Stop)(ds->FIELD);
            if (FAILED(hr)) {
                glue(dsound_fail_, TYPE)(ds, hr, now, false);
            }
        } else {
            glue(dsound_close_, TYPE)(ds);
        }
        return;
    }

#ifndef DSBTYPE_IN
    dsound_discard_start(ds);
#endif
    if (ds->FIELD && glue(dsound_current_, TYPE)(ds)) {
        bool buffer_lost;

        hr = glue(dsound_resume_, TYPE)(ds, &buffer_lost);
        if (FAILED(hr)) {
            glue(dsound_fail_, TYPE)(ds, hr, now, buffer_lost);
        }
    } else {
        glue(dsound_prepare_, TYPE)(ds, now);
    }
}

static int glue(dsound_init_, TYPE)(HWVOICE *hw, struct audsettings *as)
{
    DSOUNDVOICE *ds = (DSOUNDVOICE *)hw;
    AudiodevPerDirectionOptions *pdo = hw->s->dev->u.dsound.TYPE;
    uint64_t usecs = pdo->has_buffer_length ? pdo->buffer_length : BUFFER_US;
    uint64_t frames, bytes;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    struct audsettings obtained;
    HRESULT hr;

#ifndef DSBTYPE_IN
    /* The trim's filter, made here rather than as its first audio comes. */
    st_rate_prepare_trim();
#endif
    if (waveformat_from_audio_settings(&ds->voice.format, as)) {
        return -1;
    }
    frames = (as->freq * usecs + 500000) / 1000000;
    bytes = frames * ds->voice.format.nBlockAlign;
    if (bytes < DSBSIZE_MIN || bytes > DSBSIZE_MAX) {
        return -1;
    }
    ds->voice.buffer_bytes = bytes;
    hr = glue(dsound_connect_, TYPE)(ds, now, true);
    if (SUCCEEDED(hr)) {
        return 0;
    }
    if (hr == DSERR_BADFORMAT && as->fmt != AUDIO_FORMAT_S16) {
        /* A device that takes no such samples takes 16-bit ones. */
        struct audsettings s16 = *as;

        glue(dsound_close_, TYPE)(ds);
        s16.fmt = AUDIO_FORMAT_S16;
        return glue(dsound_init_, TYPE)(hw, &s16);
    }
    glue(dsound_fail_, TYPE)(ds, hr, now, false);
    if (!dsound_endpoint_error(hr) && hr != DSERR_ALLOCATED &&
        hr != DSERR_OTHERAPPHASPRIO) {
        return -1;
    }
    if (waveformat_to_audio_settings(&ds->voice.format, &obtained)) {
        return -1;
    }
    obtained.big_endian = false;
    audio_pcm_init_info(&hw->info, &obtained);
    hw->samples = ds->voice.buffer_bytes / hw->info.bytes_per_frame;
    return 0;
}

#undef NAME
#undef TYPE
#undef IFACE
#undef DEVICE_IFACE
#undef FIELD
#undef DEVICE
#undef ENDPOINT
#undef HWVOICE
#undef DSOUNDVOICE
#undef BUFFER_DESC
#undef BUFFER_CAPS
#undef BUFFER_US
