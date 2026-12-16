// AudioServerPlugIn: one virtual output with a volume control per USB DAC.
//
// Runs inside Core Audio's driver host. The audio path is one memcpy into
// shared memory; gain is applied by the helper just before the DAC so that
// volume changes are heard at once.

#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#include "dv_volume.h"
#include "link.h"

// Each published device owns four consecutive object IDs.
enum { DEVICE, STREAM, VOLUME, MUTE, IDS_PER_DEVICE };
#define OBJ_PLUGIN kAudioObjectPlugInObject

#define UID_PREFIX DV_BUNDLE_ID ":"
#define NAME_SUFFIX " \xE2\x80\x93 Volume" // " – Volume"
#define ZERO_TS_PERIOD 16384u // frames; the HAL requires at least 10923
#define START_TIMEOUT_MS 1000
#define STORAGE_KEY CFSTR("state")
#define STORAGE_DELAY_NS (NSEC_PER_SEC / 2)
#define BYTES_PER_FRAME (DV_CHANNELS * (UInt32)sizeof(float))

typedef struct {
    // Object ID of the device, 0 while its DAC is absent. IDs are never reused.
    _Atomic AudioObjectID id;
    dv_shm *shm;

    // Protected by g.lock.
    dv_device dev;     // what the host currently sees
    dv_device pending; // applied in PerformDeviceConfigurationChange
    UInt32 io_count;
    Float32 volume; // slider position
    bool mute;

    os_unfair_lock clock_lock; // protects this block; taken on the IO thread, held for nanoseconds
    dv_clock fallback;         // free-running clock used until the DAC reports its own
    uint64_t stale_epoch;      // epoch left over from before StartIO
    uint64_t seed;
    uint64_t zero_index;
    uint64_t zero_host;

    _Atomic uint64_t epoch; // timeline the host is currently on
} slot_t;

static struct {
    AudioServerPlugInHostRef host;
    dv_link *link;
    _Atomic UInt32 refs;
    slot_t slots[DV_MAX_DEVICES];

    pthread_mutex_t lock; // never held while calling the host
    AudioObjectID next_id;
    CFMutableDictionaryRef saved; // DAC key -> {volume, mute}, also for absent DACs
    bool save_scheduled;
} g = {.lock = PTHREAD_MUTEX_INITIALIZER};

static AudioServerPlugInDriverInterface g_interface;
static AudioServerPlugInDriverInterface *g_interface_ptr = &g_interface;
#define DRIVER ((AudioServerPlugInDriverRef)&g_interface_ptr)

// Finds the device an object belongs to. `part` is DEVICE, STREAM, ...
static slot_t *find_object(AudioObjectID object, UInt32 *part) {
    for (int i = 0; i < DV_MAX_DEVICES; i++) {
        AudioObjectID id = atomic_load_explicit(&g.slots[i].id, memory_order_acquire);
        if (id && object >= id && object - id < IDS_PER_DEVICE) {
            *part = object - id;
            return &g.slots[i];
        }
    }
    return NULL;
}

static slot_t *find_device(AudioServerPlugInDriverRef d, AudioObjectID object) {
    UInt32 part;
    slot_t *s = d == DRIVER ? find_object(object, &part) : NULL;
    return s && part == DEVICE ? s : NULL;
}

static double ticks_per_second(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return 1e9 * tb.denom / tb.numer;
}

// ---------------------------------------------------------------- volume state

static void apply_gain_locked(slot_t *s) { dv_gain_set(s->shm, s->mute ? 0.0f : dv_scalar_to_gain(s->volume)); }

static CFStringRef copy_key(const slot_t *s) {
    return CFStringCreateWithCString(NULL, s->dev.key, kCFStringEncodingUTF8);
}

static void remember_locked(const slot_t *s) {
    CFStringRef key = copy_key(s);
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberFloat32Type, &s->volume);
    const void *keys[] = {CFSTR("volume"), CFSTR("mute")};
    const void *values[] = {number, s->mute ? kCFBooleanTrue : kCFBooleanFalse};
    CFDictionaryRef state = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(g.saved, key, state);
    CFRelease(state);
    CFRelease(number);
    CFRelease(key);
}

static void recall_locked(slot_t *s) {
    s->volume = DV_DEFAULT_SCALAR;
    s->mute = false;
    CFStringRef key = copy_key(s);
    CFTypeRef state = CFDictionaryGetValue(g.saved, key);
    CFRelease(key);
    if (!state || CFGetTypeID(state) != CFDictionaryGetTypeID()) return;
    CFTypeRef volume = CFDictionaryGetValue(state, CFSTR("volume"));
    Float32 v;
    if (volume && CFGetTypeID(volume) == CFNumberGetTypeID() &&
        CFNumberGetValue(volume, kCFNumberFloat32Type, &v) && v >= 0.0f && v <= 1.0f)
        s->volume = v;
    s->mute = CFDictionaryGetValue(state, CFSTR("mute")) == kCFBooleanTrue;
}

static void save_state(void) {
    pthread_mutex_lock(&g.lock);
    g.save_scheduled = false;
    for (int i = 0; i < DV_MAX_DEVICES; i++)
        if (g.slots[i].id) remember_locked(&g.slots[i]);
    CFDictionaryRef copy = CFDictionaryCreateCopy(NULL, g.saved);
    pthread_mutex_unlock(&g.lock);
    g.host->WriteToStorage(g.host, STORAGE_KEY, copy);
    CFRelease(copy);
}

static void load_state(void) {
    CFPropertyListRef data = NULL;
    OSStatus err = g.host->CopyFromStorage(g.host, STORAGE_KEY, &data);
    if (!err && data && CFGetTypeID(data) == CFDictionaryGetTypeID())
        g.saved = CFDictionaryCreateMutableCopy(NULL, 0, data);
    else
        g.saved = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (data) CFRelease(data);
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

static void set_volume(slot_t *s, AudioObjectID object, Float32 scalar) {
    if (!(scalar >= 0.0f)) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;
    pthread_mutex_lock(&g.lock);
    bool changed = object == s->id + VOLUME && scalar != s->volume; // the slot may just have changed hands
    if (changed) {
        s->volume = scalar;
        apply_gain_locked(s);
        schedule_save_locked();
    }
    pthread_mutex_unlock(&g.lock);
    if (!changed) return;
    const AudioObjectPropertyAddress what[] = {
        {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    };
    g.host->PropertiesChanged(g.host, object, 2, what);
}

static void set_mute(slot_t *s, AudioObjectID object, bool mute) {
    pthread_mutex_lock(&g.lock);
    bool changed = object == s->id + MUTE && mute != s->mute;
    if (changed) {
        s->mute = mute;
        apply_gain_locked(s);
        schedule_save_locked();
    }
    pthread_mutex_unlock(&g.lock);
    if (!changed) return;
    const AudioObjectPropertyAddress what = {kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    g.host->PropertiesChanged(g.host, object, 1, &what);
}

// -------------------------------------------------------------- helper updates

static const dv_device *find_key(const dv_list *list, const char *key) {
    for (uint32_t i = 0; i < list->count; i++)
        if (!strcmp(list->devices[i].key, key)) return &list->devices[i];
    return NULL;
}

static slot_t *find_published(const char *key) {
    for (int i = 0; i < DV_MAX_DEVICES; i++)
        if (g.slots[i].id && !strcmp(g.slots[i].dev.key, key)) return &g.slots[i];
    return NULL;
}

static void publish_locked(const dv_device *dev) {
    slot_t *s = g.slots; // there are as many slots as a list can have devices, so one is free
    while (s->id) s++;
    s->dev = *dev;
    s->pending = *dev;
    s->io_count = 0;
    recall_locked(s);
    apply_gain_locked(s);
    atomic_store_explicit(&s->id, g.next_id, memory_order_release);
    g.next_id += IDS_PER_DEVICE;
}

static void on_list(const dv_list *list) {
    AudioObjectID reconfigure[DV_MAX_DEVICES];
    int count = 0;
    bool changed = false;

    pthread_mutex_lock(&g.lock);
    for (int i = 0; i < DV_MAX_DEVICES; i++) {
        slot_t *s = &g.slots[i];
        if (!s->id || find_key(list, s->dev.key)) continue;
        remember_locked(s);
        if (s->io_count) dv_link_run(g.link, (uint32_t)i, s->dev.key, false); // the host will not say so any more
        atomic_store_explicit(&s->id, 0, memory_order_release);
        changed = true;
    }
    for (uint32_t i = 0; i < list->count; i++) {
        const dv_device *dev = &list->devices[i];
        slot_t *s = find_published(dev->key);
        if (!s) {
            publish_locked(dev);
            changed = true;
        } else {
            s->pending = *dev; // always the latest, even if a reconfiguration is already under way
            if (!dv_device_equal(dev, &s->dev)) reconfigure[count++] = s->id;
        }
    }
    pthread_mutex_unlock(&g.lock);

    if (changed) {
        const AudioObjectPropertyAddress what[] = {
            {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
            {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        };
        g.host->PropertiesChanged(g.host, OBJ_PLUGIN, 2, what);
    }
    for (int i = 0; i < count; i++) g.host->RequestDeviceConfigurationChange(g.host, reconfigure[i], 0, NULL);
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
        .mChannelsPerFrame = DV_CHANNELS,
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
// The caller owns the string, so it is only created when it can be handed over.
#define PUT_STRING(text)                                                                                     \
    PUT(CFStringRef, out && cap >= sizeof(CFStringRef)                                                       \
                         ? CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8)                      \
                         : NULL)

static bool wants_output(AudioObjectPropertyScope scope) {
    return scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput;
}

static AudioObjectID device_for_uid(CFStringRef uid) {
    char text[sizeof UID_PREFIX + DV_TEXT];
    AudioObjectID id = kAudioObjectUnknown;
    if (!CFStringGetCString(uid, text, sizeof text, kCFStringEncodingUTF8) ||
        strncmp(text, UID_PREFIX, strlen(UID_PREFIX)))
        return id;
    pthread_mutex_lock(&g.lock);
    const slot_t *s = find_published(text + strlen(UID_PREFIX));
    if (s) id = s->id;
    pthread_mutex_unlock(&g.lock);
    return id;
}

static OSStatus get_plugin(const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qual, UInt32 cap,
                           UInt32 *size, void *out) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT_STRING("alexbabintsev");
        case kAudioPlugInPropertyResourceBundle: PUT_STRING("");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID ids[DV_MAX_DEVICES];
            UInt32 count = 0;
            for (int i = 0; i < DV_MAX_DEVICES; i++) {
                AudioObjectID id = g.slots[i].id;
                if (id) ids[count++] = id;
            }
            PUT_LIST(ids, count);
        }
        case kAudioPlugInPropertyTranslateUIDToDevice:
            if (!out) PUT(AudioObjectID, kAudioObjectUnknown);
            if (qsize != sizeof(CFStringRef) || !qual || !*(const CFStringRef *)qual)
                return kAudioHardwareBadPropertySizeError;
            PUT(AudioObjectID, device_for_uid(*(const CFStringRef *)qual));
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus get_device(AudioObjectID id, const AudioObjectPropertyAddress *a, const dv_device *dev, bool running,
                           UInt32 cap, UInt32 *size, void *out) {
    const AudioObjectID owned[] = {id + STREAM, id + VOLUME, id + MUTE};
    const bool output = wants_output(a->mScope);
    char text[sizeof UID_PREFIX + sizeof NAME_SUFFIX + DV_TEXT];
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, OBJ_PLUGIN);
        case kAudioObjectPropertyName:
            snprintf(text, sizeof text, "%s" NAME_SUFFIX, dev->name);
            PUT_STRING(text);
        case kAudioObjectPropertyManufacturer: PUT_STRING("alexbabintsev");
        case kAudioDevicePropertyDeviceUID:
            snprintf(text, sizeof text, UID_PREFIX "%s", dev->key);
            PUT_STRING(text);
        case kAudioDevicePropertyModelUID: PUT_STRING(DV_BUNDLE_ID ".model");
        case kAudioObjectPropertyOwnedObjects: PUT_LIST(owned, output ? 3 : 0);
        case kAudioDevicePropertyStreams: PUT_LIST(owned, output ? 1 : 0);
        case kAudioObjectPropertyControlList: PUT_LIST(owned + 1, 2);
        case kAudioDevicePropertyRelatedDevices: PUT(AudioObjectID, id);
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeVirtual);
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: PUT(UInt32, running);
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
            AudioValueRange ranges[DV_MAX_RATES];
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

static OSStatus get_stream(AudioObjectID device, const AudioObjectPropertyAddress *a, const dv_device *dev, UInt32 cap,
                           UInt32 *size, void *out) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, device);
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
            AudioStreamRangedDescription formats[DV_MAX_RATES];
            for (UInt32 i = 0; i < dev->rate_count; i++)
                formats[i] = (AudioStreamRangedDescription){format_for(dev->rates[i]), {dev->rates[i], dev->rates[i]}};
            PUT_LIST(formats, dev->rate_count);
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus get_control(AudioObjectID device, bool is_volume, Float32 volume, bool mute,
                            const AudioObjectPropertyAddress *a, UInt32 cap, UInt32 *size, void *out) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
            PUT(AudioClassID, is_volume ? kAudioLevelControlClassID : kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:
            PUT(AudioClassID, is_volume ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, device);
        case kAudioObjectPropertyOwnedObjects: PUT_LIST((const AudioObjectID *)&(AudioObjectID){0}, 0);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
    }
    if (is_volume) {
        Float32 in = out && cap >= sizeof(Float32) ? *(Float32 *)out : 0; // the two conversions work in place
        switch (a->mSelector) {
            case kAudioLevelControlPropertyScalarValue: PUT(Float32, volume);
            case kAudioLevelControlPropertyDecibelValue: PUT(Float32, dv_scalar_to_db(volume));
            case kAudioLevelControlPropertyDecibelRange: PUT(AudioValueRange, {DV_DB_MIN, DV_DB_MAX});
            case kAudioLevelControlPropertyConvertScalarToDecibels: PUT(Float32, dv_scalar_to_db(in));
            case kAudioLevelControlPropertyConvertDecibelsToScalar: PUT(Float32, dv_db_to_scalar(in));
        }
    } else if (a->mSelector == kAudioBooleanControlPropertyValue) {
        PUT(UInt32, mute);
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus get_property(AudioObjectID object, const AudioObjectPropertyAddress *a, UInt32 qsize,
                             const void *qual, UInt32 cap, UInt32 *size, void *out) {
    if (object == OBJ_PLUGIN) return get_plugin(a, qsize, qual, cap, size, out);

    UInt32 part;
    pthread_mutex_lock(&g.lock);
    const slot_t *s = find_object(object, &part);
    if (!s) {
        pthread_mutex_unlock(&g.lock);
        return kAudioHardwareBadObjectError;
    }
    const dv_device dev = s->dev;
    const Float32 volume = s->volume;
    const bool mute = s->mute, running = s->io_count > 0;
    pthread_mutex_unlock(&g.lock);

    const AudioObjectID device = object - part;
    switch (part) {
        case DEVICE: return get_device(device, a, &dev, running, cap, size, out);
        case STREAM: return get_stream(device, a, &dev, cap, size, out);
        default: return get_control(device, part == VOLUME, volume, mute, a, cap, size, out);
    }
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

// The DAC is switched first. Its confirmation arrives through on_list(), which
// then reconfigures this device, so nothing here waits for another process.
static OSStatus request_rate(const slot_t *s, Float64 rate) {
    char key[DV_TEXT];
    pthread_mutex_lock(&g.lock);
    bool known = false, same = rate == s->dev.rate;
    for (UInt32 i = 0; i < s->dev.rate_count; i++) known |= s->dev.rates[i] == rate;
    strlcpy(key, s->dev.key, sizeof key);
    pthread_mutex_unlock(&g.lock);
    if (!known) return kAudioDeviceUnsupportedFormatError;
    if (!same) dv_link_set_rate(g.link, key, rate);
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

    UInt32 part;
    slot_t *s = find_object(object, &part);
    if (!s) return kAudioHardwareBadObjectError; // unplugged this very moment

    switch (a->mSelector) {
        case kAudioDevicePropertyNominalSampleRate: return request_rate(s, *(const Float64 *)data);
        case kAudioLevelControlPropertyScalarValue: set_volume(s, object, *(const Float32 *)data); return noErr;
        case kAudioLevelControlPropertyDecibelValue:
            set_volume(s, object, dv_db_to_scalar(*(const Float32 *)data));
            return noErr;
        case kAudioBooleanControlPropertyValue: set_mute(s, object, *(const UInt32 *)data != 0); return noErr;
        default: { // stream format: only the sample rate can differ
            const AudioStreamBasicDescription *want = data, ours = format_for(want->mSampleRate);
            if (want->mFormatID != ours.mFormatID || want->mFormatFlags != ours.mFormatFlags ||
                want->mBytesPerFrame != ours.mBytesPerFrame || want->mChannelsPerFrame != ours.mChannelsPerFrame ||
                want->mBitsPerChannel != ours.mBitsPerChannel)
                return kAudioDeviceUnsupportedFormatError;
            return request_rate(s, want->mSampleRate);
        }
    }
}

// -------------------------------------------------------------------------- IO

// Waits for the DAC clock so that playback begins on the final timeline. If the
// helper is slow or gone, IO still starts on the fallback clock (silent) and
// moves over by itself once the DAC clock shows up.
static void wait_for_clock(dv_shm *shm, uint64_t stale) {
    dv_clock c;
    for (int ms = 0; ms < START_TIMEOUT_MS; ms++) {
        if (dv_clock_read(shm, &c) && c.epoch != stale) return;
        usleep(1000);
    }
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
    (void)client;
    pthread_mutex_lock(&g.lock);
    slot_t *s = find_device(d, device);
    if (!s) {
        pthread_mutex_unlock(&g.lock);
        return kAudioHardwareBadObjectError;
    }
    const bool first = s->io_count++ == 0;
    const Float64 rate = s->dev.rate;
    char key[DV_TEXT];
    strlcpy(key, s->dev.key, sizeof key);
    pthread_mutex_unlock(&g.lock);
    if (!first) return noErr;

    dv_clock c = {0};
    dv_clock_read(s->shm, &c);
    os_unfair_lock_lock(&s->clock_lock);
    s->stale_epoch = c.epoch;
    s->fallback = (dv_clock){.host = mach_absolute_time(), .tpf = ticks_per_second() / rate};
    s->seed++;
    s->zero_index = 0;
    s->zero_host = s->fallback.host;
    atomic_store_explicit(&s->epoch, 0, memory_order_relaxed);
    os_unfair_lock_unlock(&s->clock_lock);

    dv_link_run(g.link, (uint32_t)(s - g.slots), key, true);
    wait_for_clock(s->shm, c.epoch);
    return noErr;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client) {
    (void)client;
    char key[DV_TEXT];
    pthread_mutex_lock(&g.lock);
    slot_t *s = find_device(d, device);
    if (!s) {
        pthread_mutex_unlock(&g.lock);
        return kAudioHardwareBadObjectError;
    }
    const bool last = s->io_count == 1;
    if (s->io_count) s->io_count--;
    strlcpy(key, s->dev.key, sizeof key);
    pthread_mutex_unlock(&g.lock);
    if (last) dv_link_run(g.link, (uint32_t)(s - g.slots), key, false);
    return noErr;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, Float64 *sample,
                                 UInt64 *host, UInt64 *seed) {
    (void)client;
    slot_t *s = find_device(d, device);
    if (!s) return kAudioHardwareBadObjectError;

    dv_clock c;
    bool have = dv_clock_read(s->shm, &c);

    os_unfair_lock_lock(&s->clock_lock);
    if (have) {
        if (c.epoch == s->stale_epoch) c = s->fallback;
        bool restarted = c.epoch != atomic_load_explicit(&s->epoch, memory_order_relaxed);
        if (restarted) {
            s->seed++;
            atomic_store_explicit(&s->epoch, c.epoch, memory_order_relaxed);
        }
        // Latest period boundary that is not in the future. An announced boundary
        // is never revised, only followed by the next one.
        double elapsed = (double)(int64_t)(mach_absolute_time() - c.host);
        double frame = c.frame + elapsed / c.tpf;
        uint64_t index = frame > 0 ? (uint64_t)(frame / ZERO_TS_PERIOD) : 0;
        if (restarted || index > s->zero_index) {
            s->zero_index = index;
            s->zero_host = c.host + (uint64_t)(int64_t)llround(((double)(index * ZERO_TS_PERIOD) - c.frame) * c.tpf);
        }
    }
    *sample = (Float64)(s->zero_index * ZERO_TS_PERIOD);
    *host = s->zero_host;
    *seed = s->seed;
    os_unfair_lock_unlock(&s->clock_lock);
    return noErr;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 op,
                                  Boolean *will, Boolean *in_place) {
    (void)client;
    if (!find_device(d, device)) return kAudioHardwareBadObjectError;
    if (will) *will = op == kAudioServerPlugInIOOperationWriteMix;
    if (in_place) *in_place = true;
    return noErr;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, UInt32 client, UInt32 op,
                                 UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
    (void)client, (void)op, (void)frames, (void)cycle;
    return find_device(d, device) ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID device, AudioObjectID stream, UInt32 client,
                              UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main_buffer,
                              void *secondary) {
    (void)client, (void)secondary;
    slot_t *s = find_device(d, device);
    if (!s || stream != device + STREAM) return kAudioHardwareBadObjectError;
    if (op == kAudioServerPlugInIOOperationWriteMix && cycle->mOutputTime.mSampleTime >= 0)
        dv_ring_write(s->shm, atomic_load_explicit(&s->epoch, memory_order_relaxed),
                      (uint64_t)llround(cycle->mOutputTime.mSampleTime), main_buffer, frames);
    return noErr;
}

// ------------------------------------------------------------------- lifecycle

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    if (d != DRIVER) return kAudioHardwareBadObjectError;
    void *mem = mmap(NULL, DV_MAX_DEVICES * sizeof(dv_shm), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (mem == MAP_FAILED) return kAudioHardwareUnspecifiedError;
    for (int i = 0; i < DV_MAX_DEVICES; i++) {
        g.slots[i] = (slot_t){.shm = (dv_shm *)mem + i, .clock_lock = OS_UNFAIR_LOCK_INIT};
        dv_shm_init(g.slots[i].shm);
    }
    g.host = host;
    g.next_id = OBJ_PLUGIN + 1;
    load_state();
    g.link = dv_link_open(mem, on_list); // devices appear once the helper reports them
    return noErr;
}

static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID device, UInt64 action,
                                                 void *info) {
    (void)action, (void)info;
    pthread_mutex_lock(&g.lock);
    slot_t *s = find_device(d, device);
    if (s) s->dev = s->pending;
    pthread_mutex_unlock(&g.lock);
    return s ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID device, UInt64 action,
                                               void *info) {
    (void)action, (void)info;
    return find_device(d, device) ? noErr : kAudioHardwareBadObjectError;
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
    return find_device(d, device) ? noErr : kAudioHardwareBadObjectError;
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

__attribute__((visibility("default"))) void *DACVolumeFactory(CFAllocatorRef allocator, CFUUIDRef type);
void *DACVolumeFactory(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    AddRef(DRIVER);
    return DRIVER;
}
