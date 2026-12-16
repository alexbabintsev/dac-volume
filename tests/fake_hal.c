#include "fake_hal.h"

#include <Block.h>

#include "test.h"

#define OTHER_USB 50  // a USB microphone
#define OTHER_VIRT 51 // our own virtual device, must never be picked
#define STREAM 900

fake_dac dac;
static AudioObjectID next_id = 100;

static struct {
    AudioObjectID id;
    AudioObjectPropertySelector sel;
    dispatch_queue_t queue;
    AudioObjectPropertyListenerBlock block;
} listeners[32];

void dac_reset(void) {
    dac = (fake_dac){.id = next_id++, .rate = 44100, .buffer = 512, .min_buffer = 14, .safety = 13, .latency = 13,
                     .streams = 1, .rate_count = 10,
                     .rates = {768000, 705600, 384000, 352800, 192000, 176400, 96000, 88200, 48000, 44100},
                     .format = {44100, kAudioFormatLinearPCM, 9, 8, 1, 8, 2, 32, 0}};
}

static OSStatus give(const void *data, UInt32 n, UInt32 *size, void *out) {
    if (*size < n) return kAudioHardwareBadPropertySizeError;
    memcpy(out, data, n);
    *size = n;
    return noErr;
}

OSStatus AudioObjectGetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                    UInt32 *size, void *out) {
    (void)qs, (void)q;
    if (id == kAudioObjectSystemObject) {
        CHECK(a->mSelector == kAudioHardwarePropertyDevices);
        if (dac.fail_list) return -1;
        AudioObjectID ids[] = {OTHER_VIRT, OTHER_USB, dac.id};
        return give(ids, dac.plugged ? 12 : 8, size, out);
    }
    if (dac.fail_get && a->mSelector == dac.fail_get && id != OTHER_USB && id != OTHER_VIRT) return -1;
    if (a->mSelector == kAudioDevicePropertyTransportType) {
        UInt32 t = id == OTHER_VIRT ? kAudioDeviceTransportTypeVirtual : kAudioDeviceTransportTypeUSB;
        return give(&t, 4, size, out);
    }
    if (a->mSelector == kAudioDevicePropertyModelUID) {
        CFStringRef s = id == OTHER_USB ? CFSTR("fifine Microphone:3142:A010") : CFSTR("SMSL USB AUDIO:152A:85DD");
        if (id == dac.id && dac.no_model) s = NULL;
        if (s) CFRetain(s);
        return give(&s, sizeof s, size, out);
    }
    if (id == STREAM) {
        if (a->mSelector == kAudioStreamPropertyLatency) { UInt32 v = dac.stream_latency; return give(&v, 4, size, out); }
        CHECK(a->mSelector == kAudioStreamPropertyVirtualFormat);
        return give(&dac.format, sizeof dac.format, size, out);
    }
    if (!dac.plugged || id != dac.id) return kAudioHardwareBadObjectError;
    switch (a->mSelector) {
        case kAudioDevicePropertyStreams: {
            AudioStreamID s[] = {STREAM, STREAM + 1};
            return give(s, 4 * dac.streams, size, out);
        }
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r[32];
            for (UInt32 i = 0; i < dac.rate_count; i++) r[i] = (AudioValueRange){dac.rates[i], dac.rates[i]};
            return give(r, dac.rate_count * (UInt32)sizeof *r, size, out);
        }
        case kAudioDevicePropertyNominalSampleRate: if (dac.short_reads) { *size = 4; return noErr; } else { double v = dac.rate; return give(&v, 8, size, out); }
        case kAudioDevicePropertyBufferFrameSize: { UInt32 v = dac.buffer; return give(&v, 4, size, out); }
        case kAudioDevicePropertyLatency: { UInt32 v = dac.latency; return give(&v, 4, size, out); }
        case kAudioDevicePropertySafetyOffset: { UInt32 v = dac.safety; return give(&v, 4, size, out); }
    }
    CHECK(!"unexpected property");
}

OSStatus AudioObjectSetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                    UInt32 size, const void *data) {
    (void)qs, (void)q;
    CHECK(id == dac.id);
    if (a->mSelector == kAudioDevicePropertyBufferFrameSize) {
        CHECK(size == 4);
        dac.buffer = *(const UInt32 *)data < dac.min_buffer ? dac.min_buffer : *(const UInt32 *)data;
        return noErr;
    }
    CHECK(a->mSelector == kAudioDevicePropertyNominalSampleRate && size == 8);
    if (dac.fail_set_rate) return -1;
    dac.rate = *(const double *)data;
    for (int i = 0; i < 32; i++)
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
    for (int i = 0; i < 32; i++)
        if (!listeners[i].id) {
            listeners[i].id = id, listeners[i].sel = a->mSelector, listeners[i].queue = q;
            listeners[i].block = Block_copy(b);
            dac.listeners++;
            return noErr;
        }
    CHECK(!"listener leak");
}

OSStatus AudioObjectRemovePropertyListenerBlock(AudioObjectID id, const AudioObjectPropertyAddress *a,
                                                dispatch_queue_t q, AudioObjectPropertyListenerBlock b) {
    (void)q;
    for (int i = 0; i < 32; i++)
        if (listeners[i].id == id && listeners[i].sel == a->mSelector && listeners[i].block == b) {
            listeners[i].id = 0;
            Block_release(listeners[i].block);
            dac.listeners--;
            return noErr;
        }
    CHECK(!"removing an unknown listener");
}

OSStatus AudioDeviceCreateIOProcID(AudioObjectID id, AudioDeviceIOProc proc, void *ctx, AudioDeviceIOProcID *out) {
    CHECK(id == dac.id && !dac.created);
    if (dac.fail_create) return -1;
    dac.proc = proc, dac.ctx = ctx, dac.created = true;
    *out = proc;
    return noErr;
}

OSStatus AudioDeviceDestroyIOProcID(AudioObjectID id, AudioDeviceIOProcID proc) {
    (void)id;
    CHECK(proc == dac.proc);
    dac.created = false;
    return noErr;
}

OSStatus AudioDeviceStart(AudioObjectID id, AudioDeviceIOProcID proc) {
    CHECK(id == dac.id && proc == dac.proc && !dac.started);
    if (dac.fail_start) return -1;
    dac.starts++, dac.started = true;
    return noErr;
}

OSStatus AudioDeviceStop(AudioObjectID id, AudioDeviceIOProcID proc) {
    (void)id;
    CHECK(proc == dac.proc && dac.started);
    dac.stops++, dac.started = false;
    return noErr;
}

void hal_notify(AudioObjectID id, AudioObjectPropertySelector sel) {
    for (int i = 0; i < 32; i++)
        if (listeners[i].id == id && listeners[i].sel == sel) {
            AudioObjectPropertyListenerBlock b = listeners[i].block;
            dispatch_sync(listeners[i].queue, ^{
              b(1, NULL);
            });
            return;
        }
}

void dac_plug(void) {
    dac.plugged = true;
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyDevices);
}

void dac_unplug(void) {
    dac.plugged = false;
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyDevices);
}

void dac_render(double now_sample, uint64_t now_host, double scalar, double out_sample, float *out, UInt32 frames) {
    AudioTimeStamp now = {.mSampleTime = now_sample, .mHostTime = now_host, .mRateScalar = scalar,
                          .mFlags = kAudioTimeStampSampleHostTimeValid | kAudioTimeStampRateScalarValid};
    AudioTimeStamp when = {.mSampleTime = out_sample, .mFlags = kAudioTimeStampSampleTimeValid};
    AudioBufferList list = {1, {{2, frames * 8, out}}}, in = {0};
    CHECK(dac.proc(dac.id, &now, &in, &now, &list, &when, dac.ctx) == noErr);
}
