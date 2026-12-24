/*
 * QEMU OS X CoreAudio audio driver
 *
 * Copyright (c) 2005 Mike Kronenberg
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
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qemu/audio.h"
#include "qom/object.h"
#include "audio_int.h"
#include "coreaudio-voice.h"
#include "trace.h"

#define TYPE_AUDIO_COREAUDIO "audio-coreaudio"
OBJECT_DECLARE_SIMPLE_TYPE(AudioCoreaudio, AUDIO_COREAUDIO)

struct AudioCoreaudio {
    AudioMixengBackend parent_obj;
};

typedef struct coreaudioVoiceOut {
    HWVoiceOut hw;
    CoreaudioVoice *v;
} CoreaudioVoiceOut;

/*
 * Every call to CoreAudio runs on this queue, one after the other, as each
 * waits for the Mac's audio service, and starting a Bluetooth device takes a
 * second or more. QEMU's threads never wait for it. The voices are the
 * queue's too.
 */
static dispatch_queue_t queue;
static QTAILQ_HEAD(, CoreaudioVoice) voices = QTAILQ_HEAD_INITIALIZER(voices);
/* The reason for having no device that was last said, 0 once one opened. */
static const char *said;

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
}

/* Whether @status is none: say once why the voice plays to nothing. */
static bool coreaudio_ok(OSStatus status, const char *what)
{
    if (status == noErr) {
        return true;
    }
    if (said != what) {
        said = what;
        warn_report("coreaudio: %s failed (%d): the guest's sound is dropped "
                    "until the Mac has an output device that plays it",
                    what, (int)status);
    }
    return false;
}

/* The device's own thread takes the voice's audio. */
static OSStatus coreaudio_render(void *opaque,
                                 AudioUnitRenderActionFlags *flags,
                                 const AudioTimeStamp *time, UInt32 bus,
                                 UInt32 frames, AudioBufferList *data)
{
    CoreaudioVoice *v = opaque;

    coreaudio_voice_play(v, data->mBuffers[0].mData,
                         MIN(frames,
                             data->mBuffers[0].mDataByteSize / v->frame_size),
                         now_ns());
    return noErr;
}

static OSStatus coreaudio_set(CoreaudioVoice *v, AudioUnitPropertyID id,
                              AudioUnitScope scope, const void *value,
                              UInt32 size)
{
    return AudioUnitSetProperty(v->unit, id, scope, 0, value, size);
}

/*
 * The output unit converts the voice's rate and channels to the device's, so
 * the device keeps its own, for the Mac's other programs.
 */
static bool coreaudio_open_device(CoreaudioVoice *v)
{
    static const AudioObjectPropertyAddress address = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    static const AudioComponentDescription output = {
        .componentType = kAudioUnitType_Output,
        .componentSubType = kAudioUnitSubType_HALOutput,
        .componentManufacturer = kAudioUnitManufacturer_Apple,
    };
    const AudioStreamBasicDescription format = {
        .mSampleRate = v->freq,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
        .mBytesPerPacket = v->frame_size,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = v->frame_size,
        .mChannelsPerFrame = v->channels,
        .mBitsPerChannel = 32,
    };
    const AURenderCallbackStruct render = { coreaudio_render, v };
    AudioDeviceID device = kAudioDeviceUnknown;
    UInt32 size = sizeof(device);
    AudioUnit unit = NULL;
    int64_t begin = now_ns();
    bool ok;

    ok = coreaudio_ok(AudioObjectGetPropertyData(kAudioObjectSystemObject,
                                                 &address, 0, NULL, &size,
                                                 &device),
                      "finding the output device") &&
        coreaudio_ok(device == kAudioDeviceUnknown ?
                     kAudioHardwareBadDeviceError : noErr,
                     "finding an output device") &&
        coreaudio_ok(AudioComponentInstanceNew(AudioComponentFindNext(NULL,
                                                                      &output),
                                               &unit),
                     "making the output unit");
    v->unit = unit;
    ok = ok &&
        coreaudio_ok(coreaudio_set(v, kAudioOutputUnitProperty_CurrentDevice,
                                   kAudioUnitScope_Global, &device,
                                   sizeof(device)),
                     "taking the output device") &&
        coreaudio_ok(coreaudio_set(v, kAudioUnitProperty_StreamFormat,
                                   kAudioUnitScope_Input, &format,
                                   sizeof(format)),
                     "setting the sound's format") &&
        coreaudio_ok(coreaudio_set(v, kAudioUnitProperty_SetRenderCallback,
                                   kAudioUnitScope_Input, &render,
                                   sizeof(render)),
                     "setting the output's source") &&
        coreaudio_ok(AudioUnitInitialize(unit), "opening the output device");
    trace_coreaudio_open(v, ok, device, v->freq, v->channels,
                         (now_ns() - begin) / SCALE_US);
    if (!ok && unit) {
        AudioComponentInstanceDispose(unit);
        v->unit = NULL;
    }
    return ok;
}

static bool coreaudio_start_device(CoreaudioVoice *v)
{
    int64_t begin = now_ns();
    bool ok = coreaudio_ok(AudioOutputUnitStart(v->unit),
                           "starting the output device");

    trace_coreaudio_start(v, ok, (now_ns() - begin) / SCALE_US);
    if (ok) {
        said = NULL;
    }
    return ok;
}

/* A device that is gone answers these with an error, which changes nothing. */
static void coreaudio_stop_device(CoreaudioVoice *v)
{
    int64_t begin = now_ns();

    AudioOutputUnitStop(v->unit);
    WITH_QEMU_LOCK_GUARD(&v->lock) {
        trace_coreaudio_stop(v, v->played, v->first_ns / SCALE_US,
                             (now_ns() - begin) / SCALE_US);
    }
}

static void coreaudio_close_device(CoreaudioVoice *v)
{
    int64_t begin = now_ns();

    AudioUnitUninitialize(v->unit);
    AudioComponentInstanceDispose(v->unit);
    v->unit = NULL;
    trace_coreaudio_close(v, (now_ns() - begin) / SCALE_US);
}

static const CoreaudioDevice coreaudio_device = {
    .open = coreaudio_open_device,
    .start = coreaudio_start_device,
    .stop = coreaudio_stop_device,
    .close = coreaudio_close_device,
};

/*
 * Follow the Mac's default output device, and its audio service where that
 * begins again, for as long as QEMU runs.
 */
static void coreaudio_listen(void)
{
    static const AudioObjectPropertySelector changes[] = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioHardwarePropertyServiceRestarted,
    };
    size_t i;

    for (i = 0; i < ARRAY_SIZE(changes); i++) {
        AudioObjectPropertyAddress address = {
            changes[i],
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        OSStatus status = AudioObjectAddPropertyListenerBlock(
            kAudioObjectSystemObject, &address, queue,
            ^(UInt32 n, const AudioObjectPropertyAddress *changed) {
                CoreaudioVoice *v;

                QTAILQ_FOREACH(v, &voices, next) {
                    coreaudio_voice_settle(v, true);
                }
            });

        if (status != noErr) {
            warn_report("coreaudio: cannot follow the Mac's output device "
                        "(%d)", (int)status);
        }
    }
}

static int coreaudio_init_out(HWVoiceOut *hw, struct audsettings *as)
{
    CoreaudioVoiceOut *core = (CoreaudioVoiceOut *)hw;
    AudiodevCoreaudioPerDirectionOptions *cpdo = hw->s->dev->u.coreaudio.out;
    struct audsettings obt_as = *as;
    static dispatch_once_t once;
    CoreaudioVoice *v;

    obt_as.fmt = AUDIO_FORMAT_F32;
    obt_as.big_endian = HOST_BIG_ENDIAN;
    audio_pcm_init_info(&hw->info, &obt_as);

    hw->samples = audio_buffer_frames(
        qapi_AudiodevCoreaudioPerDirectionOptions_base(cpdo), &obt_as, 11610) *
        (cpdo->has_buffer_count ? cpdo->buffer_count : 4);
    hw->gap_most_us = AUDIO_TRIM_GAP_MOST_US;

    v = coreaudio_voice_new(&coreaudio_device, hw->info.freq,
                            hw->info.nchannels, hw->info.bytes_per_frame,
                            hw->samples);
    core->v = v;

    dispatch_once(&once, ^{
        queue = dispatch_queue_create("qemu.coreaudio",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                    QOS_CLASS_USER_INITIATED,
                                                    0));
        dispatch_async(queue, ^{
            coreaudio_listen();
        });
    });
    dispatch_async(queue, ^{
        QTAILQ_INSERT_TAIL(&voices, v, next);
        coreaudio_voice_settle(v, false);
    });
    return 0;
}

static void coreaudio_fini_out(HWVoiceOut *hw)
{
    CoreaudioVoice *v = ((CoreaudioVoiceOut *)hw)->v;

    WITH_QEMU_LOCK_GUARD(&v->lock) {
        v->closed = true;
    }
    dispatch_async(queue, ^{
        coreaudio_voice_settle(v, false);
        QTAILQ_REMOVE(&voices, v, next);
        coreaudio_voice_free(v);
    });
}

static void coreaudio_enable_out(HWVoiceOut *hw, bool enable)
{
    CoreaudioVoice *v = ((CoreaudioVoiceOut *)hw)->v;

    coreaudio_voice_enable(v, enable, now_ns());
    trace_coreaudio_enable(v, enable, now_ns() / SCALE_US);
    dispatch_async(queue, ^{
        coreaudio_voice_settle(v, false);
    });
}

static size_t coreaudio_buffer_get_free(HWVoiceOut *hw)
{
    CoreaudioVoice *v = ((CoreaudioVoiceOut *)hw)->v;
    size_t room, playing;

    if (coreaudio_voice_free_frames(v, now_ns(), hw->trim.gap_us, &room,
                                    &playing)) {
        audio_pcm_hw_held_out(hw, playing);
    }
    return room * hw->info.bytes_per_frame;
}

static size_t coreaudio_write(HWVoiceOut *hw, void *buf, size_t size)
{
    CoreaudioVoice *v = ((CoreaudioVoiceOut *)hw)->v;

    return coreaudio_voice_write(v, buf, size / hw->info.bytes_per_frame,
                                 now_ns()) * hw->info.bytes_per_frame;
}

static void audio_coreaudio_class_init(ObjectClass *klass, const void *data)
{
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    k->max_voices_out = 1;
    k->max_voices_in = 0;
    k->voice_size_out = sizeof(CoreaudioVoiceOut);
    k->voice_size_in = 0;

    k->init_out = coreaudio_init_out;
    k->fini_out = coreaudio_fini_out;
    k->write = coreaudio_write;
    k->buffer_get_free = coreaudio_buffer_get_free;
    k->run_buffer_out = audio_generic_run_buffer_out;
    k->enable_out = coreaudio_enable_out;
}

static const TypeInfo audio_types[] = {
    {
        .name = TYPE_AUDIO_COREAUDIO,
        .parent = TYPE_AUDIO_MIXENG_BACKEND,
        .instance_size = sizeof(AudioCoreaudio),
        .class_init = audio_coreaudio_class_init,
    },
};

DEFINE_TYPES(audio_types)
module_obj(TYPE_AUDIO_COREAUDIO);
