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
#include <AVFoundation/AVFoundation.h>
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

/* What an audio queue records into, 10 ms each: 80 ms for its own thread. */
#define COREAUDIO_IN_BUFFERS 8

typedef struct coreaudioVoiceOut {
    HWVoiceOut hw;
    CoreaudioVoice *v;
} CoreaudioVoiceOut;

typedef struct coreaudioVoiceIn {
    HWVoiceIn hw;
    CoreaudioVoice *v;
} CoreaudioVoiceIn;

/*
 * Every call to CoreAudio runs on its side's queue, one after the other, as
 * each waits for the Mac's audio service, and starting a Bluetooth device takes
 * a second or more. QEMU's threads never wait for it. The voices are the
 * queue's too. The sides wait apart: opening the microphone waits for the
 * person whom macOS asks whether QEMU may use it, and the guest's sound plays
 * on meanwhile.
 */
typedef struct CoreaudioSide {
    const char *name;
    AudioObjectPropertySelector device;
    const char *without;
    dispatch_once_t once;
    dispatch_queue_t queue;
    QTAILQ_HEAD(, CoreaudioVoice) voices;
    /* The reason for having no device that was last said, 0 once one opened. */
    const char *said;
} CoreaudioSide;

static CoreaudioSide playback = {
    .name = "qemu.coreaudio",
    .device = kAudioHardwarePropertyDefaultOutputDevice,
    .without = "the guest's sound is dropped until the Mac has an output "
               "device that plays it",
    .voices = QTAILQ_HEAD_INITIALIZER(playback.voices),
};
static CoreaudioSide recording = {
    .name = "qemu.coreaudio.in",
    .device = kAudioHardwarePropertyDefaultInputDevice,
    .without = "the guest records silence until the Mac has an input device "
               "that records",
    .voices = QTAILQ_HEAD_INITIALIZER(recording.voices),
};

static CoreaudioSide *side_of(CoreaudioVoice *v)
{
    return v->input ? &recording : &playback;
}

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
}

/* Whether @status is none: say once why the voice has no device. */
static bool coreaudio_ok(CoreaudioVoice *v, OSStatus status, const char *what)
{
    CoreaudioSide *side = side_of(v);

    if (status == noErr) {
        return true;
    }
    if (side->said != what) {
        side->said = what;
        warn_report("coreaudio: %s failed (%d): %s", what, (int)status,
                    side->without);
    }
    return false;
}

/* The Mac's default device of the voice's side; false where it has none. */
static bool coreaudio_default(CoreaudioVoice *v, AudioDeviceID *device)
{
    const AudioObjectPropertyAddress address = {
        side_of(v)->device,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = sizeof(*device);

    *device = kAudioDeviceUnknown;
    return coreaudio_ok(v, AudioObjectGetPropertyData(kAudioObjectSystemObject,
                                                      &address, 0, NULL, &size,
                                                      device),
                        "finding the default device") &&
        coreaudio_ok(v, *device == kAudioDeviceUnknown ?
                     kAudioHardwareBadDeviceError : noErr,
                     "finding a default device");
}

static AudioStreamBasicDescription coreaudio_format(CoreaudioVoice *v)
{
    return (AudioStreamBasicDescription) {
        .mSampleRate = v->freq,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
        .mBytesPerPacket = v->frame_size,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = v->frame_size,
        .mChannelsPerFrame = v->channels,
        .mBitsPerChannel = 32,
    };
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
    static const AudioComponentDescription output = {
        .componentType = kAudioUnitType_Output,
        .componentSubType = kAudioUnitSubType_HALOutput,
        .componentManufacturer = kAudioUnitManufacturer_Apple,
    };
    const AudioStreamBasicDescription format = coreaudio_format(v);
    const AURenderCallbackStruct render = { coreaudio_render, v };
    AudioDeviceID device;
    AudioUnit unit = NULL;
    int64_t begin = now_ns();
    bool ok;

    ok = coreaudio_default(v, &device) &&
        coreaudio_ok(v, AudioComponentInstanceNew(
                            AudioComponentFindNext(NULL, &output), &unit),
                     "making the output unit");
    v->unit = unit;
    ok = ok &&
        coreaudio_ok(v,
                     coreaudio_set(v, kAudioOutputUnitProperty_CurrentDevice,
                                   kAudioUnitScope_Global, &device,
                                   sizeof(device)),
                     "taking the output device") &&
        coreaudio_ok(v,
                     coreaudio_set(v, kAudioUnitProperty_StreamFormat,
                                   kAudioUnitScope_Input, &format,
                                   sizeof(format)),
                     "setting the sound's format") &&
        coreaudio_ok(v,
                     coreaudio_set(v, kAudioUnitProperty_SetRenderCallback,
                                   kAudioUnitScope_Input, &render,
                                   sizeof(render)),
                     "setting the output's source") &&
        coreaudio_ok(v, AudioUnitInitialize(unit), "opening the output device");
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
    bool ok = coreaudio_ok(v, AudioOutputUnitStart(v->unit),
                           "starting the output device");

    trace_coreaudio_start(v, ok, (now_ns() - begin) / SCALE_US);
    if (ok) {
        playback.said = NULL;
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

/* The audio queue's own thread gives what the device recorded. */
static void coreaudio_recorded(void *opaque, AudioQueueRef from,
                               AudioQueueBufferRef buffer,
                               const AudioTimeStamp *time, UInt32 packets,
                               const AudioStreamPacketDescription *described)
{
    CoreaudioVoice *v = opaque;

    coreaudio_voice_record(v, buffer->mAudioData,
                           buffer->mAudioDataByteSize / v->frame_size,
                           now_ns());
    AudioQueueEnqueueBuffer(from, buffer, 0, NULL);
}

/*
 * The first of these calls that needs the microphone waits for the person whom
 * macOS asks. An audio queue converts the device's rate and channels to the
 * voice's, which an input unit does not.
 */
static bool coreaudio_open_microphone(CoreaudioVoice *v)
{
    const AudioStreamBasicDescription format = coreaudio_format(v);
    AudioDeviceID device;
    AudioQueueRef from = NULL;
    int64_t begin = now_ns();
    bool ok;
    int i;

    ok = coreaudio_default(v, &device) &&
        coreaudio_ok(v, AudioQueueNewInput(&format, coreaudio_recorded, v,
                                           NULL, NULL, 0, &from),
                     "making the input queue");
    for (i = 0; ok && i < COREAUDIO_IN_BUFFERS; i++) {
        AudioQueueBufferRef buffer;

        ok = coreaudio_ok(v, AudioQueueAllocateBuffer(
                                 from, v->freq / 100 * v->frame_size, &buffer),
                          "making the input's buffers") &&
            coreaudio_ok(v, AudioQueueEnqueueBuffer(from, buffer, 0, NULL),
                         "giving the input its buffers");
    }
    trace_coreaudio_open(v, ok, device, v->freq, v->channels,
                         (now_ns() - begin) / SCALE_US);
    if (!ok && from) {
        AudioQueueDispose(from, true);
        from = NULL;
    }
    v->unit = from;
    return ok;
}

static bool coreaudio_start_microphone(CoreaudioVoice *v)
{
    static const char refused[] = "refused";
    int64_t begin = now_ns();
    bool ok = coreaudio_ok(v, AudioQueueStart(v->unit, NULL),
                           "starting the input device");
    AVAuthorizationStatus may =
        [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];

    trace_coreaudio_start(v, ok, (now_ns() - begin) / SCALE_US);
    if (may == AVAuthorizationStatusDenied ||
        may == AVAuthorizationStatusRestricted) {
        /* The device then runs, and gives silence. */
        if (recording.said != refused) {
            recording.said = refused;
            warn_report("coreaudio: macOS does not let QEMU use the "
                        "microphone: the guest records silence");
        }
    } else if (ok) {
        recording.said = NULL;
    }
    return ok;
}

static void coreaudio_stop_microphone(CoreaudioVoice *v)
{
    int64_t begin = now_ns();

    AudioQueueStop(v->unit, true);
    WITH_QEMU_LOCK_GUARD(&v->lock) {
        trace_coreaudio_stop(v, v->played, v->first_ns / SCALE_US,
                             (now_ns() - begin) / SCALE_US);
    }
}

static void coreaudio_close_microphone(CoreaudioVoice *v)
{
    int64_t begin = now_ns();

    AudioQueueDispose(v->unit, true);
    v->unit = NULL;
    trace_coreaudio_close(v, (now_ns() - begin) / SCALE_US);
}

static const CoreaudioDevice coreaudio_microphone = {
    .open = coreaudio_open_microphone,
    .start = coreaudio_start_microphone,
    .stop = coreaudio_stop_microphone,
    .close = coreaudio_close_microphone,
};

/*
 * Follow the Mac's default device, and its audio service where that begins
 * again, for as long as QEMU runs.
 */
static void coreaudio_listen(CoreaudioSide *side)
{
    const AudioObjectPropertySelector changes[] = {
        side->device,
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
            kAudioObjectSystemObject, &address, side->queue,
            ^(UInt32 n, const AudioObjectPropertyAddress *changed) {
                CoreaudioVoice *v;

                QTAILQ_FOREACH(v, &side->voices, next) {
                    coreaudio_voice_settle(v, true);
                }
            });

        if (status != noErr) {
            warn_report("coreaudio: cannot follow the Mac's default device "
                        "(%d)", (int)status);
        }
    }
}

/* Give the voice to its side's queue, which is made for the first. */
static void coreaudio_join(CoreaudioVoice *v)
{
    CoreaudioSide *side = side_of(v);

    dispatch_once(&side->once, ^{
        side->queue = dispatch_queue_create(side->name,
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                    QOS_CLASS_USER_INITIATED,
                                                    0));
        dispatch_async(side->queue, ^{
            coreaudio_listen(side);
        });
    });
    dispatch_async(side->queue, ^{
        QTAILQ_INSERT_TAIL(&side->voices, v, next);
        coreaudio_voice_settle(v, false);
    });
}

static void coreaudio_leave(CoreaudioVoice *v)
{
    CoreaudioSide *side = side_of(v);

    WITH_QEMU_LOCK_GUARD(&v->lock) {
        v->closed = true;
    }
    dispatch_async(side->queue, ^{
        coreaudio_voice_settle(v, false);
        QTAILQ_REMOVE(&side->voices, v, next);
        coreaudio_voice_free(v);
    });
}

static void coreaudio_turn(CoreaudioVoice *v, bool on)
{
    coreaudio_voice_enable(v, on, now_ns());
    trace_coreaudio_enable(v, on, now_ns() / SCALE_US);
    dispatch_async(side_of(v)->queue, ^{
        coreaudio_voice_settle(v, false);
    });
}

static int coreaudio_init_out(HWVoiceOut *hw, struct audsettings *as)
{
    CoreaudioVoiceOut *core = (CoreaudioVoiceOut *)hw;
    AudiodevCoreaudioPerDirectionOptions *cpdo = hw->s->dev->u.coreaudio.out;
    struct audsettings obt_as = *as;

    obt_as.fmt = AUDIO_FORMAT_F32;
    obt_as.big_endian = HOST_BIG_ENDIAN;
    audio_pcm_init_info(&hw->info, &obt_as);

    hw->samples = audio_buffer_frames(
        qapi_AudiodevCoreaudioPerDirectionOptions_base(cpdo), &obt_as, 11610) *
        (cpdo->has_buffer_count ? cpdo->buffer_count : 4);
    hw->gap_most_us = AUDIO_TRIM_GAP_MOST_US;

    core->v = coreaudio_voice_new(&coreaudio_device, hw->info.freq,
                                  hw->info.nchannels, hw->info.bytes_per_frame,
                                  hw->samples);
    coreaudio_join(core->v);
    return 0;
}

static void coreaudio_fini_out(HWVoiceOut *hw)
{
    coreaudio_leave(((CoreaudioVoiceOut *)hw)->v);
}

static void coreaudio_enable_out(HWVoiceOut *hw, bool enable)
{
    coreaudio_turn(((CoreaudioVoiceOut *)hw)->v, enable);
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

/* The microphone is opened once the guest records (coreaudio_voice_settle). */
static int coreaudio_init_in(HWVoiceIn *hw, struct audsettings *as)
{
    CoreaudioVoiceIn *core = (CoreaudioVoiceIn *)hw;
    AudiodevCoreaudioPerDirectionOptions *cpdo = hw->s->dev->u.coreaudio.in;
    struct audsettings obt_as = *as;

    obt_as.fmt = AUDIO_FORMAT_F32;
    obt_as.big_endian = HOST_BIG_ENDIAN;
    audio_pcm_init_info(&hw->info, &obt_as);

    hw->samples = audio_buffer_frames(
        qapi_AudiodevCoreaudioPerDirectionOptions_base(cpdo), &obt_as, 11610) *
        (cpdo->has_buffer_count ? cpdo->buffer_count : 4);

    core->v = coreaudio_voice_new(&coreaudio_microphone, hw->info.freq,
                                  hw->info.nchannels, hw->info.bytes_per_frame,
                                  hw->samples);
    core->v->input = true;
    coreaudio_join(core->v);
    return 0;
}

static void coreaudio_fini_in(HWVoiceIn *hw)
{
    coreaudio_leave(((CoreaudioVoiceIn *)hw)->v);
}

static void coreaudio_enable_in(HWVoiceIn *hw, bool enable)
{
    coreaudio_turn(((CoreaudioVoiceIn *)hw)->v, enable);
}

static size_t coreaudio_read(HWVoiceIn *hw, void *buf, size_t size)
{
    CoreaudioVoice *v = ((CoreaudioVoiceIn *)hw)->v;

    return coreaudio_voice_read(v, buf, size / hw->info.bytes_per_frame,
                                now_ns()) * hw->info.bytes_per_frame;
}

static void audio_coreaudio_class_init(ObjectClass *klass, const void *data)
{
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    k->max_voices_out = 1;
    k->max_voices_in = 1;
    k->voice_size_out = sizeof(CoreaudioVoiceOut);
    k->voice_size_in = sizeof(CoreaudioVoiceIn);

    k->init_out = coreaudio_init_out;
    k->fini_out = coreaudio_fini_out;
    k->write = coreaudio_write;
    k->buffer_get_free = coreaudio_buffer_get_free;
    k->run_buffer_out = audio_generic_run_buffer_out;
    k->enable_out = coreaudio_enable_out;

    k->init_in = coreaudio_init_in;
    k->fini_in = coreaudio_fini_in;
    k->read = coreaudio_read;
    k->run_buffer_in = audio_generic_run_buffer_in;
    k->enable_in = coreaudio_enable_in;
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
