// AudioServerPlugIn: the virtual "SU-1" output with a volume control.
//
// Runs inside Core Audio's driver host. The audio path is one memcpy into
// shared memory; gain is applied by the helper just before the DAC so that
// volume changes are heard at once.

#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include "link.h"
#include "su1_volume.h"

enum { OBJ_PLUGIN = kAudioObjectPlugInObject, OBJ_DEVICE, OBJ_STREAM, OBJ_VOLUME, OBJ_MUTE };

#define DEVICE_NAME "SU-1"
#define DEVICE_UID SU1_BUNDLE_ID ".device"
#define ZERO_TS_PERIOD 16384u // frames; the HAL requires at least 10923
#define START_TIMEOUT_MS 1000
#define STORAGE_KEY CFSTR("state")
#define STORAGE_DELAY_NS (NSEC_PER_SEC / 2)
#define BYTES_PER_FRAME (SU1_CHANNELS * (UInt32)sizeof(float))

static struct {
    AudioServerPlugInHostRef host;
    su1_shm *shm;
    su1_link *link;
    _Atomic UInt32 refs;

    pthread_mutex_t lock; // protects this block; never held while calling the host
    su1_info dev;         // what the host currently sees
    su1_info pending;     // applied in PerformDeviceConfigurationChange
    UInt32 io_count;
    Float32 volume; // slider position
    bool mute;
    bool save_scheduled;

    os_unfair_lock clock_lock; // protects this block; taken on the IO thread, held for nanoseconds
    su1_clock fallback;        // free-running clock used until the DAC reports its own
    uint64_t stale_epoch;      // epoch left over from before StartIO
    uint64_t seed;
    uint64_t zero_index;
    uint64_t zero_host;

    _Atomic uint64_t epoch; // timeline the host is currently on
} g = {.lock = PTHREAD_MUTEX_INITIALIZER, .clock_lock = OS_UNFAIR_LOCK_INIT};

static AudioServerPlugInDriverInterface g_interface;
static AudioServerPlugInDriverInterface *g_interface_ptr = &g_interface;
#define DRIVER ((AudioServerPlugInDriverRef)&g_interface_ptr)

static double ticks_per_second(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return 1e9 * tb.denom / tb.numer;
}

// ---------------------------------------------------------------- volume state

static void apply_gain_locked(void) { su1_gain_set(g.shm, g.mute ? 0.0f : su1_scalar_to_gain(g.volume)); }

static void save_state(void) {
    pthread_mutex_lock(&g.lock);
    g.save_scheduled = false;
    Float32 volume = g.volume;
    bool mute = g.mute;
    pthread_mutex_unlock(&g.lock);

    CFNumberRef number = CFNumberCreate(NULL, kCFNumberFloat32Type, &volume);
    const void *keys[] = {CFSTR("volume"), CFSTR("mute")};
    const void *values[] = {number, mute ? kCFBooleanTrue : kCFBooleanFalse};
    CFDictionaryRef dict = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    g.host->WriteToStorage(g.host, STORAGE_KEY, dict);
    CFRelease(dict);
    CFRelease(number);
}

static void load_state(void) {
    g.volume = SU1_DEFAULT_SCALAR;
    g.mute = false;
    CFPropertyListRef data = NULL;
    if (g.host->CopyFromStorage(g.host, STORAGE_KEY, &data) != noErr || !data) return;
    if (CFGetTypeID(data) == CFDictionaryGetTypeID()) {
        CFTypeRef volume = CFDictionaryGetValue(data, CFSTR("volume"));
        CFTypeRef mute = CFDictionaryGetValue(data, CFSTR("mute"));
        Float32 v;
        if (volume && CFGetTypeID(volume) == CFNumberGetTypeID() &&
            CFNumberGetValue(volume, kCFNumberFloat32Type, &v) && v >= 0.0f && v <= 1.0f)
            g.volume = v;
        g.mute = mute == kCFBooleanTrue;
    }
    CFRelease(data);
}

// Writing once the slider has settled keeps dragging it cheap.
static void schedule_save_locked(void) {
    if (g.save_scheduled) return;
    g.save_scheduled = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, STORAGE_DELAY_NS),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                     save_state();
                   });
}

static void set_volume(Float32 scalar) {
    if (!(scalar >= 0.0f)) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;
    pthread_mutex_lock(&g.lock);
    bool changed = scalar != g.volume;
    if (changed) {
        g.volume = scalar;
        apply_gain_locked();
        schedule_save_locked();
    }
    pthread_mutex_unlock(&g.lock);
    if (!changed) return;
    const AudioObjectPropertyAddress what[] = {
        {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    };
    g.host->PropertiesChanged(g.host, OBJ_VOLUME, 2, what);
}

static void set_mute(bool mute) {
    pthread_mutex_lock(&g.lock);
    bool changed = mute != g.mute;
    if (changed) {
        g.mute = mute;
        apply_gain_locked();
        schedule_save_locked();
    }
    pthread_mutex_unlock(&g.lock);
    if (!changed) return;
    const AudioObjectPropertyAddress what = {kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    g.host->PropertiesChanged(g.host, OBJ_MUTE, 1, &what);
}

// -------------------------------------------------------------- helper updates

static void on_info(const su1_info *info) {
    enum { NOTHING, LIST_CHANGED, RECONFIGURE } action = NOTHING;

    pthread_mutex_lock(&g.lock);
    g.pending = *info; // always the latest, even if a reconfiguration is already under way
    if (info->present != g.dev.present) {
        g.dev = *info;
        g.io_count = 0; // the host drops all IO together with the device
        action = LIST_CHANGED;
    } else if (info->present && !su1_info_equal(info, &g.dev)) {
        action = RECONFIGURE;
    }
    pthread_mutex_unlock(&g.lock);

    if (action == LIST_CHANGED) {
        const AudioObjectPropertyAddress what[] = {
            {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
            {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        };
        g.host->PropertiesChanged(g.host, OBJ_PLUGIN, 2, what);
    } else if (action == RECONFIGURE) {
        g.host->RequestDeviceConfigurationChange(g.host, OBJ_DEVICE, 0, NULL);
    }
}

// ------------------------------------------------------------------ properties

static AudioStreamBasicDescription format_for(Float64 rate) {
    return (AudioStreamBasicDescription){
        .mSampleRate = rate,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
        .mBytesPerPacket = BYTES_PER_FRAME,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = BYTES_PER_FRAME,
        .mChannelsPerFrame = SU1_CHANNELS,
        .mBitsPerChannel = 32,
    };
}

// Copies as many whole items as fit. out == NULL asks for the full size.
static OSStatus put(const void *data, UInt32 item, UInt32 count, UInt32 cap, UInt32 *size, void *out) {
    if (out) {
        if (cap < item && count) return kAudioHardwareBadPropertySizeError;
        if (count > cap / item) count = cap / item;
        memcpy(out, data, item * count);
    }
    *size = item * count;
    return noErr;
}

#define PUT(type, ...)                                              \
    do {                                                            \
        type v_ = __VA_ARGS__;                                      \
        return put(&v_, sizeof v_, 1, cap, size, out);              \
    } while (0)
#define PUT_LIST(array, count) return put(array, sizeof *(array), count, cap, size, out)
#define PUT_STRING(text) PUT(CFStringRef, (out && cap >= sizeof(CFStringRef)) ? CFRetain(CFSTR(text)) : NULL)

static bool wants_output(AudioObjectPropertyScope scope) {
    return scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput;
}

static OSStatus get_plugin(const AudioObjectPropertyAddress *a, const su1_info *dev, UInt32 qsize, const void *qual,
                           UInt32 cap, UInt32 *size, void *out) {
    const AudioObjectID device = OBJ_DEVICE;
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT_STRING("alexbabintsev");
        case kAudioPlugInPropertyResourceBundle: PUT_STRING("");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: PUT_LIST(&device, dev->present ? 1 : 0);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            if (!out) PUT(AudioObjectID, kAudioObjectUnknown);
            if (qsize != sizeof(CFStringRef) || !qual || !*(const CFStringRef *)qual)
                return kAudioHardwareBadPropertySizeError;
            bool match = dev->present && CFEqual(*(const CFStringRef *)qual, CFSTR(DEVICE_UID));
            PUT(AudioObjectID, match ? OBJ_DEVICE : kAudioObjectUnknown);
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus get_device(const AudioObjectPropertyAddress *a, const su1_info *dev, UInt32 cap, UInt32 *size,
                           void *out) {
    static const AudioObjectID owned[] = {OBJ_STREAM, OBJ_VOLUME, OBJ_MUTE};
    const bool output = wants_output(a->mScope);
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, OBJ_PLUGIN);
        case kAudioObjectPropertyName: PUT_STRING(DEVICE_NAME);
        case kAudioObjectPropertyManufacturer: PUT_STRING("SMSL");
        case kAudioDevicePropertyDeviceUID: PUT_STRING(DEVICE_UID);
        case kAudioDevicePropertyModelUID: PUT_STRING(SU1_BUNDLE_ID ".model");
        case kAudioObjectPropertyOwnedObjects: PUT_LIST(owned, output ? 3 : 0);
        case kAudioDevicePropertyStreams: PUT_LIST(owned, output ? 1 : 0);
        case kAudioObjectPropertyControlList: PUT_LIST(owned + 1, 2);
        case kAudioDevicePropertyRelatedDevices: PUT(AudioObjectID, OBJ_DEVICE);
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeVirtual);
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, dev->present);
        case kAudioDevicePropertyDeviceIsRunning: {
            pthread_mutex_lock(&g.lock);
            UInt32 running = g.io_count > 0;
            pthread_mutex_unlock(&g.lock);
            PUT(UInt32, running);
        }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT(UInt32, output);
        case kAudioDevicePropertyLatency: PUT(UInt32, output ? dev->latency : 0);
        case kAudioDevicePropertySafetyOffset: PUT(UInt32, output ? dev->safety : 0);
        case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, ZERO_TS_PERIOD);
        // Our time stamps come from the DAC's already smoothed clock.
        case kAudioDevicePropertyClockAlgorithm: PUT(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyClockIsStable: PUT(UInt32, 1);
        case kAudioDevicePropertyNominalSampleRate: PUT(Float64, dev->rate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange ranges[SU1_MAX_RATES];
            for (UInt32 i = 0; i < dev->rate_count; i++) ranges[i] = (AudioValueRange){dev->rates[i], dev->rates[i]};
            PUT_LIST(ranges, dev->rate_count);
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            static const UInt32 stereo[] = {1, 2};
            PUT_LIST(stereo, 2);
        }
        case kAudioDevicePropertyPreferredChannelLayout:
            PUT(AudioChannelLayout, {.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo});
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus get_stream(const AudioObjectPropertyAddress *a, const su1_info *dev, UInt32 cap, UInt32 *size,
                           void *out) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, OBJ_DEVICE);
        case kAudioObjectPropertyOwnedObjects: PUT_LIST((const AudioObjectID *)&(AudioObjectID){0}, 0);
        case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
        case kAudioStreamPropertyDirection: PUT(UInt32, 0);
        case kAudioStreamPropertyTerminalType: PUT(UInt32, kAudioStreamTerminalTypeLine);
        case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, format_for(dev->rate));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription formats[SU1_MAX_RATES];
            for (UInt32 i = 0; i < dev->rate_count; i++)
                formats[i] = (AudioStreamRangedDescription){format_for(dev->rates[i]), {dev->rates[i], dev->rates[i]}};
            PUT_LIST(formats, dev->rate_count);
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus get_control(AudioObjectID object, const AudioObjectPropertyAddress *a, UInt32 cap, UInt32 *size,
                            void *out) {
    const bool is_volume = object == OBJ_VOLUME;
    pthread_mutex_lock(&g.lock);
    const Float32 volume = g.volume;
    const bool mute = g.mute;
    pthread_mutex_unlock(&g.lock);

    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
            PUT(AudioClassID, is_volume ? kAudioLevelControlClassID : kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:
            PUT(AudioClassID, is_volume ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, OBJ_DEVICE);
        case kAudioObjectPropertyOwnedObjects: PUT_LIST((const AudioObjectID *)&(AudioObjectID){0}, 0);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
    }
    if (is_volume) {
        Float32 in = out && cap >= sizeof(Float32) ? *(Float32 *)out : 0; // the two conversions work in place
        switch (a->mSelector) {
            case kAudioLevelControlPropertyScalarValue: PUT(Float32, volume);
            case kAudioLevelControlPropertyDecibelValue: PUT(Float32, su1_scalar_to_db(volume));
            case kAudioLevelControlPropertyDecibelRange: PUT(AudioValueRange, {SU1_DB_MIN, SU1_DB_MAX});
            case kAudioLevelControlPropertyConvertScalarToDecibels: PUT(Float32, su1_scalar_to_db(in));
            case kAudioLevelControlPropertyConvertDecibelsToScalar: PUT(Float32, su1_db_to_scalar(in));
        }
    } else if (a->mSelector == kAudioBooleanControlPropertyValue) {
        PUT(UInt32, mute);
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus get_property(AudioObjectID object, const AudioObjectPropertyAddress *a, UInt32 qsize,
                             const void *qual, UInt32 cap, UInt32 *size, void *out) {
    pthread_mutex_lock(&g.lock);
    const su1_info dev = g.dev;
    pthread_mutex_unlock(&g.lock);

    switch (object) {
        case OBJ_PLUGIN: return get_plugin(a, &dev, qsize, qual, cap, size, out);
        case OBJ_DEVICE: return get_device(a, &dev, cap, size, out);
        case OBJ_STREAM: return get_stream(a, &dev, cap, size, out);
        case OBJ_VOLUME:
        case OBJ_MUTE: return get_control(object, a, cap, size, out);
    }
    return kAudioHardwareBadObjectError;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                           const AudioObjectPropertyAddress *a) {
    (void)pid;
    UInt32 size;
    return d == DRIVER && a && get_property(object, a, 0, NULL, 0, &size, NULL) == noErr;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                                   const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)pid;
    if (d != DRIVER) return kAudioHardwareBadObjectError;
    if (!a || !out) return kAudioHardwareIllegalOperationError;
    UInt32 size;
    OSStatus err = get_property(object, a, 0, NULL, 0, &size, NULL);
    if (err) return err;
    switch (a->mSelector) {
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioBooleanControlPropertyValue: *out = true; break;
        default: *out = false;
    }
    return noErr;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qual,
                                    UInt32 *size) {
    (void)pid;
    if (d != DRIVER) return kAudioHardwareBadObjectError;
    if (!a || !size) return kAudioHardwareIllegalOperationError;
    return get_property(object, a, qsize, qual, 0, size, NULL);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qual, UInt32 cap,
                                UInt32 *size, void *out) {
    (void)pid;
    if (d != DRIVER) return kAudioHardwareBadObjectError;
    if (!a || !size || !out) return kAudioHardwareIllegalOperationError;
    return get_property(object, a, qsize, qual, cap, size, out);
}

// The DAC is switched first. Its confirmation arrives through on_info(), which
// then reconfigures this device, so nothing here waits for another process.
static OSStatus request_rate(Float64 rate) {
    pthread_mutex_lock(&g.lock);
    bool known = false, same = rate == g.dev.rate;
    for (UInt32 i = 0; i < g.dev.rate_count; i++) known |= g.dev.rates[i] == rate;
    pthread_mutex_unlock(&g.lock);
    if (!known) return kAudioDeviceUnsupportedFormatError;
    if (!same) su1_link_set_rate(g.link, rate);
    return noErr;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID object, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qual, UInt32 size,
                                const void *data) {
    (void)pid, (void)qsize, (void)qual;
    Boolean settable = false;
    OSStatus err = IsPropertySettable(d, object, 0, a, &settable);
    if (err) return err;
    if (!settable || !data) return kAudioHardwareIllegalOperationError;

    UInt32 expected;
    get_property(object, a, 0, NULL, 0, &expected, NULL);
    if (size != expected) return kAudioHardwareBadPropertySizeError;

    switch (a->mSelector) {
        case kAudioDevicePropertyNominalSampleRate: return request_rate(*(const Float64 *)data);
        case kAudioLevelControlPropertyScalarValue: set_volume(*(const Float32 *)data); return noErr;
        case kAudioLevelControlPropertyDecibelValue:
            set_volume(su1_db_to_scalar(*(const Float32 *)data));
            return noErr;
        case kAudioBooleanControlPropertyValue: set_mute(*(const UInt32 *)data != 0); return noErr;
        default: { // stream format: only the sample rate can differ
            const AudioStreamBasicDescription *want = data, ours = format_for(want->mSampleRate);
            if (want->mFormatID != ours.mFormatID || want->mFormatFlags != ours.mFormatFlags ||
                want->mBytesPerFrame != ours.mBytesPerFrame || want->mChannelsPerFrame != ours.mChannelsPerFrame ||
                want->mBitsPerChannel != ours.mBitsPerChannel)
                return kAudioDeviceUnsupportedFormatError;
            return request_rate(want->mSampleRate);
        }
    }
}

// -------------------------------------------------------------------------- IO

// Waits for the DAC clock so that playback begins on the final timeline. If the
// helper is slow or gone, IO still starts on the fallback clock (silent) and
// moves over by itself once the DAC clock shows up.
static void wait_for_clock(uint64_t stale) {
    su1_clock c;
    for (int ms = 0; ms < START_TIMEOUT_MS; ms++) {
        if (su1_clock_read(g.shm, &c) && c.epoch != stale) return;
        usleep(1000);
    }
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
    (void)client;
    if (d != DRIVER || device != OBJ_DEVICE) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&g.lock);
    if (!g.dev.present) {
        pthread_mutex_unlock(&g.lock);
        return kAudioHardwareNotRunningError;
    }
    bool first = g.io_count++ == 0;
    Float64 rate = g.dev.rate;
    pthread_mutex_unlock(&g.lock);
    if (!first) return noErr;

    su1_clock c = {0};
    su1_clock_read(g.shm, &c);
    os_unfair_lock_lock(&g.clock_lock);
    g.stale_epoch = c.epoch;
    g.fallback = (su1_clock){.host = mach_absolute_time(), .tpf = ticks_per_second() / rate};
    g.seed++;
    g.zero_index = 0;
    g.zero_host = g.fallback.host;
    atomic_store_explicit(&g.epoch, 0, memory_order_relaxed);
    os_unfair_lock_unlock(&g.clock_lock);

    su1_link_run(g.link, true);
    wait_for_clock(c.epoch);
    return noErr;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
    (void)client;
    if (d != DRIVER || device != OBJ_DEVICE) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g.lock);
    bool last = g.io_count == 1;
    if (g.io_count) g.io_count--;
    pthread_mutex_unlock(&g.lock);
    if (last) su1_link_run(g.link, false);
    return noErr;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, Float64 *sample,
                                 UInt64 *host, UInt64 *seed) {
    (void)client;
    if (d != DRIVER || device != OBJ_DEVICE) return kAudioHardwareBadObjectError;

    su1_clock c;
    bool have = su1_clock_read(g.shm, &c);

    os_unfair_lock_lock(&g.clock_lock);
    if (have) {
        if (c.epoch == g.stale_epoch) c = g.fallback;
        bool restarted = c.epoch != atomic_load_explicit(&g.epoch, memory_order_relaxed);
        if (restarted) {
            g.seed++;
            atomic_store_explicit(&g.epoch, c.epoch, memory_order_relaxed);
        }
        // Latest period boundary that is not in the future. An announced boundary
        // is never revised, only followed by the next one.
        double elapsed = (double)(int64_t)(mach_absolute_time() - c.host);
        double frame = c.frame + elapsed / c.tpf;
        uint64_t index = frame > 0 ? (uint64_t)(frame / ZERO_TS_PERIOD) : 0;
        if (restarted || index > g.zero_index) {
            g.zero_index = index;
            g.zero_host = c.host + (uint64_t)(int64_t)llround(((double)(index * ZERO_TS_PERIOD) - c.frame) * c.tpf);
        }
    }
    *sample = (Float64)(g.zero_index * ZERO_TS_PERIOD);
    *host = g.zero_host;
    *seed = g.seed;
    os_unfair_lock_unlock(&g.clock_lock);
    return noErr;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 op,
                                  Boolean *will, Boolean *in_place) {
    (void)client;
    if (d != DRIVER || device != OBJ_DEVICE) return kAudioHardwareBadObjectError;
    if (will) *will = op == kAudioServerPlugInIOOperationWriteMix;
    if (in_place) *in_place = true;
    return noErr;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 op,
                                 UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
    (void)client, (void)op, (void)frames, (void)cycle;
    return d == DRIVER && device == OBJ_DEVICE ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, AudioObjectID stream, UInt32 client,
                              UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main_buffer,
                              void *secondary) {
    (void)client, (void)secondary;
    if (d != DRIVER || device != OBJ_DEVICE || stream != OBJ_STREAM) return kAudioHardwareBadObjectError;
    if (op == kAudioServerPlugInIOOperationWriteMix && cycle->mOutputTime.mSampleTime >= 0)
        su1_ring_write(g.shm, atomic_load_explicit(&g.epoch, memory_order_relaxed),
                       (uint64_t)llround(cycle->mOutputTime.mSampleTime), main_buffer, frames);
    return noErr;
}

// ------------------------------------------------------------------- lifecycle

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    if (d != DRIVER) return kAudioHardwareBadObjectError;
    void *mem = mmap(NULL, sizeof(su1_shm), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (mem == MAP_FAILED) return kAudioHardwareUnspecifiedError;
    su1_shm_init(mem);
    g.host = host;
    g.shm = mem;
    load_state();
    apply_gain_locked();
    g.link = su1_link_open(g.shm, on_info); // the device appears once the helper reports the DAC
    return noErr;
}

static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID device, UInt64 action,
                                                 void *info) {
    (void)action, (void)info;
    if (d != DRIVER || device != OBJ_DEVICE) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g.lock);
    g.dev = g.pending;
    pthread_mutex_unlock(&g.lock);
    return noErr;
}

static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID device, UInt64 action,
                                               void *info) {
    (void)action, (void)info;
    return d == DRIVER && device == OBJ_DEVICE ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                             const AudioServerPlugInClientInfo *client, AudioObjectID *out) {
    (void)d, (void)desc, (void)client, (void)out;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID device) {
    (void)d, (void)device;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DeviceClient(AudioServerPlugInDriverRef d, AudioObjectID device,
                             const AudioServerPlugInClientInfo *client) {
    (void)client;
    return d == DRIVER && device == OBJ_DEVICE ? noErr : kAudioHardwareBadObjectError;
}

static ULONG AddRef(void *d) { return d == DRIVER ? atomic_fetch_add(&g.refs, 1) + 1 : 0; }

static ULONG Release(void *d) {
    if (d != DRIVER || atomic_load(&g.refs) == 0) return 0;
    return atomic_fetch_sub(&g.refs, 1) - 1;
}

static HRESULT QueryInterface(void *d, REFIID iid, LPVOID *out) {
    if (d != DRIVER) return kAudioHardwareBadObjectError;
    if (!out) return kAudioHardwareIllegalOperationError;
    CFUUIDRef uuid = CFUUIDCreateFromUUIDBytes(NULL, iid);
    bool known = CFEqual(uuid, IUnknownUUID) || CFEqual(uuid, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(uuid);
    *out = known ? DRIVER : NULL;
    if (!known) return E_NOINTERFACE;
    AddRef(d);
    return S_OK;
}

static AudioServerPlugInDriverInterface g_interface = {
    ._reserved = NULL,
    .QueryInterface = QueryInterface,
    .AddRef = AddRef,
    .Release = Release,
    .Initialize = Initialize,
    .CreateDevice = CreateDevice,
    .DestroyDevice = DestroyDevice,
    .AddDeviceClient = DeviceClient,
    .RemoveDeviceClient = DeviceClient,
    .PerformDeviceConfigurationChange = PerformDeviceConfigurationChange,
    .AbortDeviceConfigurationChange = AbortDeviceConfigurationChange,
    .HasProperty = HasProperty,
    .IsPropertySettable = IsPropertySettable,
    .GetPropertyDataSize = GetPropertyDataSize,
    .GetPropertyData = GetPropertyData,
    .SetPropertyData = SetPropertyData,
    .StartIO = StartIO,
    .StopIO = StopIO,
    .GetZeroTimeStamp = GetZeroTimeStamp,
    .WillDoIOOperation = WillDoIOOperation,
    .BeginIOOperation = BeginIOOperation,
    .DoIOOperation = DoIOOperation,
    .EndIOOperation = BeginIOOperation,
};

__attribute__((visibility("default"))) void *SU1VolumeFactory(CFAllocatorRef allocator, CFUUIDRef type);
void *SU1VolumeFactory(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    AddRef(DRIVER);
    return DRIVER;
}
