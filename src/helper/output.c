#include "output.h"

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <os/log.h>
#include <string.h>

#include "relay.h"

#define MODEL_SUFFIX ":152A:85DD" // USB vendor:product of the SMSL SU-1
#define RETRY_NS (NSEC_PER_SEC / 2)

#define GLOBAL kAudioObjectPropertyScopeGlobal
#define OUTPUT kAudioObjectPropertyScopeOutput

static struct {
    dispatch_queue_t queue;
    void (*on_change)(const su1_info *info);
    void (*on_audio_reset)(void);
    AudioObjectPropertyListenerBlock on_property;
    AudioObjectPropertyListenerBlock on_reset;

    AudioObjectID device; // kAudioObjectUnknown = not connected
    AudioDeviceIOProcID proc;
    su1_info info;
    su1_shm *shm;
    bool want_run;
    bool running;
    bool retry_scheduled;
    su1_relay relay;
} o;

static const AudioObjectPropertyAddress kDeviceList = {kAudioHardwarePropertyDevices, GLOBAL, 0};
static const AudioObjectPropertyAddress kServiceRestarted = {kAudioHardwarePropertyServiceRestarted, GLOBAL, 0};
static const AudioObjectPropertyAddress kWatched[] = {
    {kAudioDevicePropertyNominalSampleRate, GLOBAL, 0},
    {kAudioDevicePropertyDeviceIsAlive, GLOBAL, 0},
    {kAudioDevicePropertyLatency, OUTPUT, 0},
    {kAudioDevicePropertySafetyOffset, OUTPUT, 0},
};
#define WATCHED (sizeof kWatched / sizeof *kWatched)

static void reconcile(void);

uint32_t su1_buffer_frames(double rate) {
    uint32_t scale = 1;
    while (scale < 16 && scale * 48000.0 < rate) scale *= 2; // 1 at 48k, 2 at 96k, ...
    return SU1_BASE_FRAMES * scale;
}

uint32_t su1_margin_frames(double rate) { return su1_buffer_frames(rate) / 2; }

static bool get(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 size,
                void *out) {
    AudioObjectPropertyAddress a = {sel, scope, 0};
    UInt32 got = size;
    return AudioObjectGetPropertyData(id, &a, 0, NULL, &got, out) == noErr && got == size;
}

static bool is_su1(AudioObjectID id) {
    UInt32 transport = 0;
    CFStringRef model = NULL;
    if (!get(id, kAudioDevicePropertyTransportType, GLOBAL, sizeof transport, &transport) ||
        transport != kAudioDeviceTransportTypeUSB ||
        !get(id, kAudioDevicePropertyModelUID, GLOBAL, sizeof model, &model) || !model)
        return false;
    bool match = CFStringHasSuffix(model, CFSTR(MODEL_SUFFIX));
    CFRelease(model);
    return match;
}

static AudioObjectID find_device(void) {
    AudioObjectID ids[128];
    UInt32 size = sizeof ids;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &kDeviceList, 0, NULL, &size, ids)) return 0;
    for (UInt32 i = 0; i < size / sizeof *ids; i++)
        if (is_su1(ids[i])) return ids[i];
    return kAudioObjectUnknown;
}

static OSStatus io_proc(AudioObjectID device, const AudioTimeStamp *now, const AudioBufferList *in,
                        const AudioTimeStamp *in_time, AudioBufferList *out, const AudioTimeStamp *out_time,
                        void *ctx) {
    (void)device, (void)in, (void)in_time;
    AudioBuffer *buffer = &out->mBuffers[0];
    su1_relay_render(ctx, now, out_time, buffer->mData, buffer->mDataByteSize / (SU1_CHANNELS * sizeof(float)));
    return noErr;
}

// Reads everything the plug-in needs to know. Also sets our DAC buffer size.
static bool read_info(AudioObjectID id, su1_info *info) {
    *info = (su1_info){.present = true};
    AudioStreamID streams[4];
    UInt32 size = sizeof streams;
    const AudioObjectPropertyAddress list = {kAudioDevicePropertyStreams, OUTPUT, 0};
    if (AudioObjectGetPropertyData(id, &list, 0, NULL, &size, streams) || size != sizeof *streams) return false;

    AudioStreamBasicDescription f;
    if (!get(streams[0], kAudioStreamPropertyVirtualFormat, GLOBAL, sizeof f, &f) || f.mFormatID != kAudioFormatLinearPCM ||
        !(f.mFormatFlags & kAudioFormatFlagIsFloat) || f.mChannelsPerFrame != SU1_CHANNELS ||
        f.mBytesPerFrame != SU1_CHANNELS * sizeof(float))
        return false;

    AudioValueRange ranges[64];
    size = sizeof ranges;
    const AudioObjectPropertyAddress rates = {kAudioDevicePropertyAvailableNominalSampleRates, GLOBAL, 0};
    if (AudioObjectGetPropertyData(id, &rates, 0, NULL, &size, ranges)) return false;
    for (UInt32 i = 0; i < size / sizeof *ranges && info->rate_count < SU1_MAX_RATES; i++)
        info->rates[info->rate_count++] = ranges[i].mMaximum;

    Float64 rate = 0;
    if (!get(id, kAudioDevicePropertyNominalSampleRate, GLOBAL, sizeof rate, &rate) || rate <= 0 || !info->rate_count)
        return false;
    info->rate = rate;

    UInt32 buffer = su1_buffer_frames(rate), latency = 0, stream_latency = 0, safety = 0;
    const AudioObjectPropertyAddress size_address = {kAudioDevicePropertyBufferFrameSize, OUTPUT, 0};
    AudioObjectSetPropertyData(id, &size_address, 0, NULL, sizeof buffer, &buffer);
    if (!get(id, kAudioDevicePropertyBufferFrameSize, OUTPUT, sizeof buffer, &buffer)) return false; // what we got
    get(id, kAudioDevicePropertyLatency, OUTPUT, sizeof latency, &latency);
    get(id, kAudioDevicePropertySafetyOffset, OUTPUT, sizeof safety, &safety);
    get(streams[0], kAudioStreamPropertyLatency, GLOBAL, sizeof stream_latency, &stream_latency);
    info->latency = latency + stream_latency;
    // The DAC fetches a block one buffer plus its own safety offset ahead. A frame
    // at the end of that block is fetched yet another buffer before it is due.
    info->safety = 2 * buffer + safety + su1_margin_frames(rate);
    return true;
}

static void stop(void) {
    if (!o.running) return;
    AudioDeviceStop(o.device, o.proc);
    su1_relay_end(&o.relay);
    o.running = false;
}

static void start(void) {
    su1_relay_begin(&o.relay, o.shm, o.info.rate);
    OSStatus err = AudioDeviceStart(o.device, o.proc);
    if (err) {
        os_log_error(OS_LOG_DEFAULT, "su1: cannot start the DAC: %d", (int)err);
        su1_relay_end(&o.relay);
        return;
    }
    o.running = true;
}

static void close_device(void) {
    stop();
    for (size_t i = 0; i < WATCHED; i++)
        AudioObjectRemovePropertyListenerBlock(o.device, &kWatched[i], o.queue, o.on_property);
    AudioDeviceDestroyIOProcID(o.device, o.proc);
    o.device = kAudioObjectUnknown;
    o.proc = NULL;
}

static bool open_device(AudioObjectID id) {
    if (AudioDeviceCreateIOProcID(id, io_proc, &o.relay, &o.proc)) return false;
    o.device = id;
    for (size_t i = 0; i < WATCHED; i++) AudioObjectAddPropertyListenerBlock(id, &kWatched[i], o.queue, o.on_property);
    return true;
}

static void schedule_retry(void) {
    if (o.retry_scheduled) return;
    o.retry_scheduled = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RETRY_NS), o.queue, ^{
      o.retry_scheduled = false;
      reconcile();
    });
}

// Brings everything in line with the current state of the hardware and of the
// plug-in's wishes. Idempotent, so every event simply calls it.
static void reconcile(void) {
    dispatch_assert_queue(o.queue); // the only synchronisation there is
    bool retry = false;
    AudioObjectID found = find_device();
    if (o.device && o.device != found) {
        close_device();
        o.want_run = false; // the virtual device goes away too; the host starts anew
    }
    if (found && !o.device && !open_device(found)) retry = true;

    su1_info info = {0};
    if (o.device && !read_info(o.device, &info)) {
        info = o.info; // half-configured: keep what we had and look again shortly
        retry = true;
    }
    if (info.rate != o.info.rate) stop(); // the relay must restart at the new rate
    const bool changed = !su1_info_equal(&info, &o.info);
    o.info = info;

    const bool should_run = o.device && info.present && o.want_run && o.shm;
    if (o.running && !should_run) stop();
    if (!o.running && should_run) start();
    if (should_run && !o.running) retry = true; // e.g. another app holds the DAC exclusively

    if (retry) schedule_retry();
    if (changed) o.on_change(&o.info);
}

void su1_output_init(dispatch_queue_t queue, void (*on_change)(const su1_info *), void (*on_audio_reset)(void)) {
    memset(&o, 0, sizeof o);
    su1_relay_init(&o.relay);
    o.queue = queue;
    o.on_change = on_change;
    o.on_audio_reset = on_audio_reset;
    o.on_property = Block_copy(^(UInt32 n, const AudioObjectPropertyAddress *a) {
      (void)n, (void)a;
      reconcile();
    });
    o.on_reset = Block_copy(^(UInt32 n, const AudioObjectPropertyAddress *a) {
      (void)n, (void)a;
      o.on_audio_reset();
    });
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kDeviceList, queue, o.on_property);
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kServiceRestarted, queue, o.on_reset);
    reconcile();
}

void su1_output_info(su1_info *out) { *out = o.info; }

void su1_output_attach(su1_shm *shm, bool run) {
    stop();
    o.shm = shm;
    o.want_run = run && shm;
    reconcile();
}

void su1_output_run(bool run) {
    o.want_run = run;
    reconcile();
}

void su1_output_set_rate(double rate) {
    if (!o.device) return;
    bool known = false;
    for (uint32_t i = 0; i < o.info.rate_count; i++) known |= o.info.rates[i] == rate;
    if (!known) return;
    const AudioObjectPropertyAddress a = {kAudioDevicePropertyNominalSampleRate, GLOBAL, 0};
    OSStatus err = AudioObjectSetPropertyData(o.device, &a, 0, NULL, sizeof rate, &rate);
    if (err) os_log_error(OS_LOG_DEFAULT, "su1: cannot set %.0f Hz: %d", rate, (int)err);
    // The DAC confirms through a property notification, which calls reconcile().
}

void su1_output_shutdown(void) {
    if (o.device) close_device();
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kDeviceList, o.queue, o.on_property);
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kServiceRestarted, o.queue, o.on_reset);
    Block_release(o.on_property);
    Block_release(o.on_reset);
}
