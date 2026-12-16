#include "output.h"

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>

#include "relay.h"

#define RETRY_NS (NSEC_PER_SEC / 2)
#define MAX_HAL_DEVICES 128
#define LARGE_BLOCKS 32 // times the normal size: 23 ms, some 40 wake-ups per second

#define GLOBAL kAudioObjectPropertyScopeGlobal
#define OUTPUT kAudioObjectPropertyScopeOutput

typedef struct {
    AudioObjectID id; // kAudioObjectUnknown = free
    AudioDeviceIOProcID proc;
    dv_device dev;
    UInt32 buffer;    // frames per block while playing, 0 = not negotiated yet
    dv_shm *shm;      // where to play from, NULL = nothing to play
    bool running;     // the DAC receives a stream, be it silence
    bool large;       // large blocks are in use, to save power
    bool attached;    // the relay plays from shm
    dv_relay relay;
} output_t;

static struct {
    dispatch_queue_t queue;
    void (*on_change)(const dv_list *list);
    void (*on_audio_reset)(void);
    AudioObjectPropertyListenerBlock on_devices;
    AudioObjectPropertyListenerBlock on_property;
    AudioObjectPropertyListenerBlock on_reset;
    bool recheck_scheduled;
    AudioObjectID ignored[MAX_HAL_DEVICES]; // known not to be USB
    UInt32 ignored_count;
    output_t outputs[DV_MAX_DEVICES];
    bool listed;  // `list` is known
    dv_list list; // as last reported
} o;

static const AudioObjectPropertyAddress kDeviceList = {kAudioHardwarePropertyDevices, GLOBAL, 0};
static const AudioObjectPropertyAddress kSleepingIsAllowed = {kAudioHardwarePropertySleepingIsAllowed, GLOBAL, 0};
static const AudioObjectPropertyAddress kServiceRestarted = {kAudioHardwarePropertyServiceRestarted, GLOBAL, 0};
static const AudioObjectPropertyAddress kWatched[] = {
    {kAudioDevicePropertyNominalSampleRate, GLOBAL, 0},
    {kAudioDevicePropertyLatency, OUTPUT, 0},
    {kAudioDevicePropertySafetyOffset, OUTPUT, 0},
};
#define WATCHED (sizeof kWatched / sizeof *kWatched)
#define EACH_OUTPUT(p) (output_t *p = o.outputs; p < o.outputs + DV_MAX_DEVICES; p++)

static void reconcile(void);
static void schedule_recheck(void);

static uint32_t rate_scale(double rate) {
    uint32_t scale = 1;
    while (scale < 16 && scale * 48000.0 < rate) scale *= 2; // 1 at 48k, 2 at 96k, ...
    return scale;
}

uint32_t dv_buffer_frames(double rate) { return DV_BASE_FRAMES * rate_scale(rate); }

uint32_t dv_margin_frames(double rate) { return dv_buffer_frames(rate) / 2; }

// ------------------------------------------------------------ asking Core Audio

static bool get(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 size,
                void *out) {
    AudioObjectPropertyAddress a = {sel, scope, 0};
    UInt32 got = size;
    return AudioObjectGetPropertyData(id, &a, 0, NULL, &got, out) == noErr && got == size;
}

// Returns the number of items, 0 on failure.
static UInt32 get_list(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 item,
                       UInt32 max, void *out) {
    AudioObjectPropertyAddress a = {sel, scope, 0};
    UInt32 size = item * max;
    return AudioObjectGetPropertyData(id, &a, 0, NULL, &size, out) == noErr ? size / item : 0;
}

// Copies a string property, cut to whole characters and without outer spaces.
static bool get_text(AudioObjectID id, AudioObjectPropertySelector sel, char out[DV_TEXT]) {
    CFStringRef value = NULL;
    if (!get(id, sel, GLOBAL, sizeof value, &value) || !value) return false;
    CFMutableStringRef text = CFStringCreateMutableCopy(NULL, 0, value);
    CFRelease(value);
    CFStringTrimWhitespace(text);
    CFIndex used = 0;
    CFStringGetBytes(text, CFRangeMake(0, CFStringGetLength(text)), kCFStringEncodingUTF8, '?', false, (UInt8 *)out,
                     DV_TEXT - 1, &used);
    out[used] = 0;
    CFRelease(text);
    return used > 0;
}

static bool has_volume(AudioObjectID id) {
    for (AudioObjectPropertyElement element = 0; element <= DV_CHANNELS; element++) {
        const AudioObjectPropertyAddress a = {kAudioDevicePropertyVolumeScalar, OUTPUT, element};
        Boolean settable = false;
        if (AudioObjectHasProperty(id, &a) && AudioObjectIsPropertySettable(id, &a, &settable) == noErr && settable)
            return true;
    }
    return false;
}

static bool has_rate(const dv_device *dev, double rate) {
    for (uint32_t i = 0; i < dev->rate_count; i++)
        if (dev->rates[i] == rate) return true;
    return false;
}

static void add_rate(dv_device *dev, double rate) {
    if (dev->rate_count < DV_MAX_RATES && !has_rate(dev, rate)) dev->rates[dev->rate_count++] = rate;
}

static void read_rates(AudioObjectID id, dv_device *dev) {
    static const double standard[] = {44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000};
    AudioValueRange ranges[64];
    UInt32 count = get_list(id, kAudioDevicePropertyAvailableNominalSampleRates, GLOBAL, sizeof *ranges, 64, ranges);
    for (UInt32 i = 0; i < count; i++) {
        if (ranges[i].mMinimum == ranges[i].mMaximum) add_rate(dev, ranges[i].mMaximum);
        else // a continuous range
            for (size_t k = 0; k < sizeof standard / sizeof *standard; k++)
                if (standard[k] >= ranges[i].mMinimum && standard[k] <= ranges[i].mMaximum) add_rate(dev, standard[k]);
    }
    // The current rate must be on the list, whatever the device claims.
    if (dev->rate_count == DV_MAX_RATES && !has_rate(dev, dev->rate)) dev->rate_count--;
    add_rate(dev, dev->rate);
}

// Asks for a buffer size and returns what the device settled on, 0 on failure.
// It applies to this process only and can be changed without a gap.
static UInt32 negotiate_buffer(AudioObjectID id, UInt32 frames) {
    AudioValueRange range;
    if (get(id, kAudioDevicePropertyBufferFrameSizeRange, OUTPUT, sizeof range, &range)) {
        if (frames < range.mMinimum) frames = (UInt32)range.mMinimum;
        if (frames > range.mMaximum) frames = (UInt32)range.mMaximum;
    }
    const AudioObjectPropertyAddress a = {kAudioDevicePropertyBufferFrameSize, OUTPUT, 0};
    AudioObjectSetPropertyData(id, &a, 0, NULL, sizeof frames, &frames);
    return get(id, kAudioDevicePropertyBufferFrameSize, OUTPUT, sizeof frames, &frames) ? frames : 0;
}

// Fills in everything but the key. Fails unless the device plays plain stereo.
// `buffer` is negotiated when it is 0 or the rate has changed.
static bool read_device(AudioObjectID id, dv_device *dev, UInt32 *buffer) {
    const double old_rate = *buffer ? dev->rate : 0;
    AudioStreamID streams[2];
    AudioStreamBasicDescription f;
    if (get_list(id, kAudioDevicePropertyStreams, OUTPUT, sizeof *streams, 2, streams) != 1 ||
        !get(streams[0], kAudioStreamPropertyVirtualFormat, GLOBAL, sizeof f, &f) ||
        f.mFormatID != kAudioFormatLinearPCM || !(f.mFormatFlags & kAudioFormatFlagIsFloat) ||
        f.mChannelsPerFrame != DV_CHANNELS || f.mBytesPerFrame != DV_CHANNELS * sizeof(float))
        return false;

    if (!get_text(id, kAudioObjectPropertyName, dev->name) ||
        !get(id, kAudioDevicePropertyNominalSampleRate, GLOBAL, sizeof dev->rate, &dev->rate) || !(dev->rate > 0))
        return false;
    dev->rate_count = 0;
    read_rates(id, dev);

    if (dev->rate != old_rate) *buffer = negotiate_buffer(id, dv_buffer_frames(dev->rate));
    if (!*buffer) return false;
    UInt32 latency = 0, stream_latency = 0, safety = 0;
    get(id, kAudioDevicePropertyLatency, OUTPUT, sizeof latency, &latency);
    get(id, kAudioDevicePropertySafetyOffset, OUTPUT, sizeof safety, &safety);
    get(streams[0], kAudioStreamPropertyLatency, GLOBAL, sizeof stream_latency, &stream_latency);
    dev->latency = latency + stream_latency;
    // The DAC fetches a block one buffer plus its own safety offset ahead. A frame
    // at the end of that block is fetched yet another buffer before it is due.
    dev->safety = 2 * *buffer + safety + dv_margin_frames(dev->rate);
    return true;
}

// --------------------------------------------------------------------- playback

static OSStatus io_proc(AudioObjectID device, const AudioTimeStamp *now, const AudioBufferList *in,
                        const AudioTimeStamp *in_time, AudioBufferList *out, const AudioTimeStamp *out_time,
                        void *ctx) {
    (void)device, (void)in, (void)in_time;
    AudioBuffer *buffer = &out->mBuffers[0];
    dv_relay_render(ctx, now, out_time, buffer->mData, buffer->mDataByteSize / (DV_CHANNELS * sizeof(float)));
    return noErr;
}

static void detach(output_t *p) {
    if (p->attached) dv_relay_end(&p->relay); // from here on it renders silence
    p->attached = false;
}

static void stop(output_t *p) {
    detach(p);
    if (p->running) AudioDeviceStop(p->id, p->proc);
    p->running = false;
}

static void use_blocks(output_t *p, bool large) {
    if (p->large == large) return;
    const UInt32 got = negotiate_buffer(p->id, large ? LARGE_BLOCKS * p->buffer : p->buffer);
    p->large = large || got != p->buffer;
    if (p->large != large) schedule_recheck(); // the relay stays silent until it works
}

static void play(output_t *p) {
    UInt32 really = 0; // another app may have taken the DAC away for a while
    if (p->running && get(p->id, kAudioDevicePropertyDeviceIsRunning, GLOBAL, sizeof really, &really) && !really)
        stop(p);
    use_blocks(p, false);
    if (!p->attached) dv_relay_begin(&p->relay, p->shm, p->dev.rate, p->buffer);
    p->attached = true;
    if (p->running) return;
    OSStatus err = AudioDeviceStart(p->id, p->proc);
    p->running = !err;
    if (!err) return;
    os_log_error(OS_LOG_DEFAULT, "dac-volume: cannot start the DAC: %d", (int)err);
    detach(p);
    schedule_recheck(); // e.g. another app holds the DAC exclusively
}

// Many DACs click when their stream starts or stops. So once there has been
// something to play, the stream goes on with silence until the DAC is unplugged.
static void idle(output_t *p) {
    detach(p);
    if (p->running) use_blocks(p, true);
}

// -------------------------------------------------------------------- discovery

static output_t *find_output(AudioObjectID id) {
    for EACH_OUTPUT(p) if (p->id == id) return p;
    return NULL;
}

static output_t *find_key(const char *key) {
    for EACH_OUTPUT(p) if (p->id && !strcmp(p->dev.key, key)) return p;
    return NULL;
}

// The key is the model, so that settings survive a change of USB port. A second
// DAC of the same model gets a number.
static void name_device(dv_device *dev, const char *model) {
    char name[DV_TEXT];
    strlcpy(name, dev->name, sizeof name);
    strlcpy(dev->key, model, DV_TEXT);
    for (int n = 2; find_key(dev->key); n++) {
        snprintf(dev->key, DV_TEXT, "%.*s#%d", DV_TEXT - 8, model, n);
        snprintf(dev->name, DV_TEXT, "%.*s %d", DV_TEXT - 8, name, n);
    }
}

static void close_device(output_t *p) {
    stop(p);
    for (size_t i = 0; i < WATCHED; i++)
        AudioObjectRemovePropertyListenerBlock(p->id, &kWatched[i], o.queue, o.on_property);
    AudioDeviceDestroyIOProcID(p->id, p->proc);
    p->id = kAudioObjectUnknown;
    p->shm = NULL; // the virtual device goes away too; the host starts anew
}

static void open_device(AudioObjectID id) {
    dv_device dev;
    UInt32 buffer = 0;
    char model[DV_TEXT];
    output_t *p = find_output(kAudioObjectUnknown);
    if (!p || has_volume(id) || !read_device(id, &dev, &buffer)) return;
    if (!get_text(id, kAudioDevicePropertyModelUID, model) && !get_text(id, kAudioDevicePropertyDeviceUID, model)) return;
    if (AudioDeviceCreateIOProcID(id, io_proc, &p->relay, &p->proc)) return;
    name_device(&dev, model);
    p->dev = dev;
    p->buffer = buffer;
    p->large = false;
    p->id = id;
    for (size_t i = 0; i < WATCHED; i++) AudioObjectAddPropertyListenerBlock(id, &kWatched[i], o.queue, o.on_property);
}

static bool contains(const AudioObjectID *ids, UInt32 count, AudioObjectID id) {
    for (UInt32 i = 0; i < count; i++)
        if (ids[i] == id) return true;
    return false;
}

// Asks every device for its type only once. Our own virtual outputs are among
// them, and Core Audio does not answer for a device that is just starting: it
// waits for the plug-in, which waits for us to start the DAC.
static bool may_be_usb(AudioObjectID id) {
    if (contains(o.ignored, o.ignored_count, id)) return false;
    UInt32 transport = 0;
    if (!get(id, kAudioDevicePropertyTransportType, GLOBAL, sizeof transport, &transport)) return false; // ask again
    if (transport == kAudioDeviceTransportTypeUSB) return true;
    o.ignored[o.ignored_count++] = id; // fits: forget_ignored() keeps only listed devices
    return false;
}

static void forget_ignored(const AudioObjectID *ids, UInt32 count) {
    UInt32 kept = 0;
    for (UInt32 i = 0; i < o.ignored_count; i++)
        if (contains(ids, count, o.ignored[i])) o.ignored[kept++] = o.ignored[i];
    o.ignored_count = kept;
}

// Opens new devices in the order of their UIDs, so that numbering does not
// depend on which one Core Audio happened to list first.
static void open_new_devices(const AudioObjectID *ids, UInt32 count) {
    struct { AudioObjectID id; char uid[DV_TEXT]; } found[MAX_HAL_DEVICES], *next;
    UInt32 n = 0;
    for (UInt32 i = 0; i < count; i++) {
        if (find_output(ids[i]) || !may_be_usb(ids[i])) continue;
        if (!get_text(ids[i], kAudioDevicePropertyDeviceUID, found[n].uid)) continue;
        found[n++].id = ids[i];
    }
    for (; n; *next = found[--n]) {
        next = found;
        for (UInt32 i = 1; i < n; i++)
            if (strcmp(found[i].uid, next->uid) < 0) next = &found[i];
        open_device(next->id);
    }
}

static void schedule_recheck(void) {
    if (o.recheck_scheduled) return;
    o.recheck_scheduled = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RETRY_NS), o.queue, ^{
      o.recheck_scheduled = false;
      reconcile();
    });
}

// Re-reads one open device and plays or idles as needed.
static void update(output_t *p) {
    dv_device dev = p->dev;
    if (!read_device(p->id, &dev, &p->buffer)) {
        schedule_recheck(); // half-configured: keep what we had and look again shortly
    } else {
        strlcpy(dev.name, p->dev.name, DV_TEXT); // may carry a number
        if (dev.rate != p->dev.rate) {
            detach(p); // the relay must begin anew at the new rate
            p->large = false;
        }
        p->dev = dev;
    }
    if (p->shm) play(p);
    else idle(p);
}

// Brings everything in line with the current state of the hardware and of the
// plug-in's wishes. Idempotent, so every event simply calls it.
static void reconcile(void) {
    dispatch_assert_queue(o.queue); // the only synchronisation there is
    AudioObjectID ids[MAX_HAL_DEVICES];
    UInt32 count = get_list(kAudioObjectSystemObject, kAudioHardwarePropertyDevices, GLOBAL, sizeof *ids,
                            MAX_HAL_DEVICES, ids);
    if (!count) { // never true of a healthy system: do not take it for "all unplugged"
        schedule_recheck();
        return;
    }

    for EACH_OUTPUT(p) if (p->id && (!contains(ids, count, p->id) || has_volume(p->id))) close_device(p);
    forget_ignored(ids, count);
    open_new_devices(ids, count);

    dv_list list = {0};
    for EACH_OUTPUT(p) {
        if (!p->id) continue;
        update(p);
        list.devices[list.count++] = p->dev;
    }
    if (o.listed && dv_list_equal(&list, &o.list)) return;
    o.listed = true;
    o.list = list;
    o.on_change(&o.list);
}

void dv_output_init(dispatch_queue_t queue, void (*on_change)(const dv_list *), void (*on_audio_reset)(void)) {
    memset(&o, 0, sizeof o);
    for EACH_OUTPUT(p) dv_relay_init(&p->relay);
    o.queue = queue;
    o.on_change = on_change;
    o.on_audio_reset = on_audio_reset;
    o.on_devices = Block_copy(^(UInt32 n, const AudioObjectPropertyAddress *a) {
      (void)n, (void)a;
      reconcile();
      schedule_recheck(); // a device may be listed before it is fully set up
    });
    o.on_property = Block_copy(^(UInt32 n, const AudioObjectPropertyAddress *a) {
      (void)n, (void)a;
      reconcile();
    });
    o.on_reset = Block_copy(^(UInt32 n, const AudioObjectPropertyAddress *a) {
      (void)n, (void)a;
      o.on_audio_reset();
    });
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kDeviceList, queue, o.on_devices);
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kServiceRestarted, queue, o.on_reset);
    // A silent stream must not keep the Mac awake. While there is something to
    // play, the app's own stream to the virtual device does.
    const UInt32 yes = 1;
    AudioObjectSetPropertyData(kAudioObjectSystemObject, &kSleepingIsAllowed, 0, NULL, sizeof yes, &yes);
    reconcile();
    schedule_recheck();
}

bool dv_output_list(dv_list *out) {
    *out = o.list;
    return o.listed;
}

void dv_output_run(const char *key, dv_shm *shm) {
    output_t *p = find_key(key);
    if (!p) return;
    if (p->shm != shm) detach(p); // after this the old memory is unused
    p->shm = shm;
    reconcile();
}

void dv_output_stop_all(void) {
    for EACH_OUTPUT(p) {
        stop(p);
        p->shm = NULL;
    }
}

void dv_output_set_rate(const char *key, double rate) {
    const output_t *p = find_key(key);
    if (!p || !has_rate(&p->dev, rate)) return;
    const AudioObjectPropertyAddress a = {kAudioDevicePropertyNominalSampleRate, GLOBAL, 0};
    OSStatus err = AudioObjectSetPropertyData(p->id, &a, 0, NULL, sizeof rate, &rate);
    if (err) os_log_error(OS_LOG_DEFAULT, "dac-volume: cannot set %.0f Hz: %d", rate, (int)err);
    // The DAC confirms through a property notification, which calls reconcile().
}

void dv_output_shutdown(void) {
    for EACH_OUTPUT(p) if (p->id) close_device(p);
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kDeviceList, o.queue, o.on_devices);
    AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kServiceRestarted, o.queue, o.on_reset);
    Block_release(o.on_devices);
    Block_release(o.on_property);
    Block_release(o.on_reset);
}
