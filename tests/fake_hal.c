#include "fake_hal.h"

#include <Block.h>

#include "test.h"

#define OTHER_USB 50  // a USB microphone with a headphone output and its own volume
#define OTHER_VIRT 51 // one of our own virtual devices, must never be picked
#define STREAM 900

fake_dac dacs[DACS];
_Atomic bool hal_fail_list, hal_sleep_allowed;
_Atomic int hal_listeners;
_Atomic int hal_virtual_queries;
static AudioObjectID next_id = 100;

#define LISTENERS 64
static struct {
    AudioObjectID id;
    AudioObjectPropertySelector sel;
    dispatch_queue_t queue;
    AudioObjectPropertyListenerBlock block;
} listeners[LISTENERS];

void hal_reset(void) {
    static const double rates[] = {768000, 705600, 384000, 352800, 192000, 176400, 96000, 88200, 48000, 44100};
    hal_fail_list = hal_sleep_allowed = false;
    hal_virtual_queries = 0;
    for (int i = 0; i < DACS; i++) {
        dacs[i] = (fake_dac){
            .id = next_id++, .name = "SMSL USB AUDIO ", .model = "SMSL USB AUDIO:152A:85DD",
            .uid = "AppleUSBAudioEngine:SMSL:SMSL USB AUDIO:123320:1", .transport = kAudioDeviceTransportTypeUSB,
            .rate = 44100, .buffer = 512, .min_buffer = 14, .max_buffer = 4096, .safety = 13, .latency = 13,
            .streams = 1, .rate_count = 10, .volume_element = -1,
            .format = {44100, kAudioFormatLinearPCM, 9, 8, 1, 8, 2, 32, 0}};
        for (int k = 0; k < 10; k++) dacs[i].rates[k] = (AudioValueRange){rates[k], rates[k]};
    }
}

static fake_dac *by_id(AudioObjectID id) {
    for (int i = 0; i < DACS; i++)
        if (dacs[i].id == id) return &dacs[i];
    return NULL;
}

static OSStatus give(const void *data, UInt32 n, UInt32 *size, void *out) {
    if (*size < n) return kAudioHardwareBadPropertySizeError;
    memcpy(out, data, n);
    *size = n;
    return noErr;
}
#define GIVE(type, value)                        \
    do {                                         \
        type v_ = (value);                       \
        return give(&v_, sizeof v_, size, out);  \
    } while (0)
#define GIVE_TEXT(text) \
    if (!(text)) return kAudioHardwareUnknownPropertyError; \
    GIVE(CFStringRef, CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8))

OSStatus AudioObjectGetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                    UInt32 *size, void *out) {
    (void)qs, (void)q;
    if (id == kAudioObjectSystemObject) {
        CHECK(a->mSelector == kAudioHardwarePropertyDevices);
        if (hal_fail_list) return -1;
        AudioObjectID ids[DACS + 2] = {OTHER_VIRT, OTHER_USB};
        UInt32 n = 2;
        for (int i = 0; i < DACS; i++)
            if (dacs[i].plugged) ids[n++] = dacs[i].id;
        return give(ids, n * 4, size, out);
    }
    if (id == OTHER_VIRT) {
        CHECK(a->mSelector == kAudioDevicePropertyTransportType);
        hal_virtual_queries++;
        GIVE(UInt32, kAudioDeviceTransportTypeVirtual);
    }
    if (id == OTHER_USB) {
        if (a->mSelector == kAudioDevicePropertyTransportType) GIVE(UInt32, kAudioDeviceTransportTypeUSB);
        CHECK(a->mSelector == kAudioDevicePropertyDeviceUID);
        GIVE_TEXT("AppleUSBAudioEngine:fifine:1");
    }
    if (id >= STREAM && id < STREAM + 2 * DACS) {
        fake_dac *d = &dacs[(id - STREAM) / 2];
        if (d->fail_get == a->mSelector) return -1;
        if (a->mSelector == kAudioStreamPropertyLatency) GIVE(UInt32, d->stream_latency);
        CHECK(a->mSelector == kAudioStreamPropertyVirtualFormat);
        return give(&d->format, sizeof d->format, size, out);
    }
    fake_dac *d = by_id(id);
    if (!d || !d->plugged) return kAudioHardwareBadObjectError;
    if (d->fail_get == a->mSelector) return -1;
    switch (a->mSelector) {
        case kAudioDevicePropertyTransportType: GIVE(UInt32, d->transport);
        case kAudioObjectPropertyName: GIVE_TEXT(d->name);
        case kAudioDevicePropertyModelUID: GIVE_TEXT(d->model);
        case kAudioDevicePropertyDeviceUID: GIVE_TEXT(d->uid);
        case kAudioDevicePropertyStreams: {
            AudioStreamID s[] = {STREAM + 2 * (AudioObjectID)(d - dacs), STREAM + 2 * (AudioObjectID)(d - dacs) + 1};
            return give(s, 4 * d->streams, size, out);
        }
        case kAudioDevicePropertyAvailableNominalSampleRates:
            return give(d->rates, d->rate_count * (UInt32)sizeof *d->rates, size, out);
        case kAudioDevicePropertyNominalSampleRate:
            if (d->short_reads) { *size = 4; return noErr; }
            GIVE(Float64, d->rate);
        case kAudioDevicePropertyBufferFrameSizeRange: GIVE(AudioValueRange, ((AudioValueRange){d->min_buffer, d->max_buffer}));
        case kAudioDevicePropertyBufferFrameSize: GIVE(UInt32, d->buffer);
        case kAudioDevicePropertyDeviceIsRunning: GIVE(UInt32, d->started && !d->taken);
        case kAudioDevicePropertyLatency: GIVE(UInt32, d->latency);
        case kAudioDevicePropertySafetyOffset: GIVE(UInt32, d->safety);
    }
    CHECK(!"unexpected property");
}

Boolean AudioObjectHasProperty(AudioObjectID id, const AudioObjectPropertyAddress *a) {
    CHECK(a->mSelector == kAudioDevicePropertyVolumeScalar && a->mScope == kAudioObjectPropertyScopeOutput);
    if (id == OTHER_USB) return a->mElement == 1 || a->mElement == 2;
    fake_dac *d = by_id(id);
    CHECK(d);
    return d->volume_element == (int)a->mElement;
}

OSStatus AudioObjectIsPropertySettable(AudioObjectID id, const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)a;
    *out = id == OTHER_USB || !by_id(id)->volume_read_only;
    return noErr;
}

OSStatus AudioObjectSetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                    UInt32 size, const void *data) {
    (void)qs, (void)q;
    if (id == kAudioObjectSystemObject) {
        CHECK(a->mSelector == kAudioHardwarePropertySleepingIsAllowed && size == 4);
        hal_sleep_allowed = *(const UInt32 *)data == 1;
        return noErr;
    }
    fake_dac *d = by_id(id);
    CHECK(d);
    if (a->mSelector == kAudioDevicePropertyBufferFrameSize) {
        UInt32 want = *(const UInt32 *)data;
        CHECK(size == 4);
        if (want < d->min_buffer || want > d->max_buffer) return kAudioHardwareIllegalOperationError;
        d->buffer = want;
        return noErr;
    }
    CHECK(a->mSelector == kAudioDevicePropertyNominalSampleRate && size == 8);
    if (d->fail_set_rate) return -1;
    d->rate = *(const double *)data;
    for (int i = 0; i < LISTENERS; i++)
        if (listeners[i].id == id && listeners[i].sel == a->mSelector) {
            AudioObjectPropertyListenerBlock b = listeners[i].block;
            dispatch_async(listeners[i].queue, ^{
              b(1, NULL);
            });
        }
    return noErr;
}

OSStatus AudioObjectAddPropertyListenerBlock(AudioObjectID id, const AudioObjectPropertyAddress *a, dispatch_queue_t q,
                                             AudioObjectPropertyListenerBlock b) {
    for (int i = 0; i < LISTENERS; i++)
        if (!listeners[i].id) {
            listeners[i].id = id, listeners[i].sel = a->mSelector, listeners[i].queue = q;
            listeners[i].block = Block_copy(b);
            hal_listeners++;
            return noErr;
        }
    CHECK(!"listener leak");
}

OSStatus AudioObjectRemovePropertyListenerBlock(AudioObjectID id, const AudioObjectPropertyAddress *a,
                                                dispatch_queue_t q, AudioObjectPropertyListenerBlock b) {
    (void)q;
    for (int i = 0; i < LISTENERS; i++)
        if (listeners[i].id == id && listeners[i].sel == a->mSelector && listeners[i].block == b) {
            listeners[i].id = 0;
            Block_release(listeners[i].block);
            hal_listeners--;
            return noErr;
        }
    CHECK(!"removing an unknown listener");
}

OSStatus AudioDeviceCreateIOProcID(AudioObjectID id, AudioDeviceIOProc proc, void *ctx, AudioDeviceIOProcID *out) {
    fake_dac *d = by_id(id);
    CHECK(d && !d->created);
    if (d->fail_create) return -1;
    d->proc = proc, d->ctx = ctx, d->created = true;
    *out = proc;
    return noErr;
}

// After a replug the old ID is gone, yet the helper still cleans up with it.
static fake_dac *by_id_or_first(AudioObjectID id) { return by_id(id) ? by_id(id) : &dac; }

OSStatus AudioDeviceDestroyIOProcID(AudioObjectID id, AudioDeviceIOProcID proc) {
    fake_dac *d = by_id_or_first(id);
    CHECK(proc == d->proc && d->created);
    d->created = false;
    return noErr;
}

OSStatus AudioDeviceStart(AudioObjectID id, AudioDeviceIOProcID proc) {
    fake_dac *d = by_id(id);
    CHECK(d && proc == d->proc && !d->started);
    if (d->fail_start) return -1;
    d->starts++, d->started = true;
    return noErr;
}

OSStatus AudioDeviceStop(AudioObjectID id, AudioDeviceIOProcID proc) {
    fake_dac *d = by_id_or_first(id);
    CHECK(proc == d->proc && d->started);
    d->stops++, d->started = d->taken = false;
    return noErr;
}

void hal_notify(AudioObjectID id, AudioObjectPropertySelector sel) {
    for (int i = 0; i < LISTENERS; i++)
        if (listeners[i].id == id && listeners[i].sel == sel) {
            AudioObjectPropertyListenerBlock b = listeners[i].block;
            dispatch_sync(listeners[i].queue, ^{
              b(1, NULL);
            });
            return;
        }
}

void hal_plug(int i) {
    dacs[i].plugged = true;
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyDevices);
}

void hal_unplug(int i) {
    dacs[i].plugged = false;
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyDevices);
}

void hal_render(int i, double now_sample, uint64_t now_host, double scalar, double out_sample, float *out,
                UInt32 frames) {
    AudioTimeStamp now = {.mSampleTime = now_sample, .mHostTime = now_host, .mRateScalar = scalar,
                          .mFlags = kAudioTimeStampSampleHostTimeValid | kAudioTimeStampRateScalarValid};
    AudioTimeStamp when = {.mSampleTime = out_sample, .mFlags = kAudioTimeStampSampleTimeValid};
    AudioBufferList list = {1, {{2, frames * 8, out}}}, in = {0};
    CHECK(dacs[i].proc(dacs[i].id, &now, &in, &now, &list, &when, dacs[i].ctx) == noErr);
}
