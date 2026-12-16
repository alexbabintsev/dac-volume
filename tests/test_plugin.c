// The plug-in as Core Audio sees it, with the helper connection faked.
#include <mach/mach_time.h>
#include <sys/mman.h>

#include "fake_host.h"
#include "link.h"
#include "dv_volume.h"
#include "test.h"

#define G kAudioObjectPropertyScopeGlobal
#define OUT kAudioObjectPropertyScopeOutput
#define IN kAudioObjectPropertyScopeInput
#define D host_driver

// ---- fake link
static dv_shm *shm;
static dv_link_list_fn tell_list;
static int runs, stops;
static uint32_t run_slot;
static char run_key[DV_TEXT];
static double asked_rate;
static bool clock_on_run;
static uint64_t next_epoch = 1;

dv_link *dv_link_open(dv_shm *s, dv_link_list_fn fn) {
    shm = s, tell_list = fn;
    return (dv_link *)1;
}
void dv_link_run(dv_link *l, uint32_t slot, const char *key, bool run) {
    (void)l;
    run ? runs++ : stops++;
    run_slot = slot;
    strlcpy(run_key, key, DV_TEXT);
    if (run && clock_on_run)
        dv_clock_publish(&shm[slot], (dv_clock){next_epoch++, mach_absolute_time(), 0.5, 24e6 / 44100});
}
void dv_link_set_rate(dv_link *l, const char *key, double rate) { (void)l, (void)key, asked_rate = rate; }

// ---- mmap that can fail on demand
static bool no_memory;
static void *test_mmap(size_t size) {
    static _Alignas(DV_PAGE) char pool[16][DV_MAX_DEVICES * sizeof(dv_shm)];
    static int used;
    CHECK(size == sizeof pool[0] && used < 16);
    return no_memory ? MAP_FAILED : pool[used++];
}
void *mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset) {
    (void)addr, (void)prot, (void)offset;
    CHECK((flags & MAP_SHARED) && (flags & MAP_ANON) && fd == -1);
    return test_mmap(size);
}

#define KEY "SMSL USB AUDIO:152A:85DD"
#define VIRTUAL_UID "com.alexbabintsev.dacvolume:" KEY
static const dv_device kInfo = {
    .key = KEY, .name = "SMSL USB AUDIO", .latency = 13, .safety = 109, .rate = 44100, .rate_count = 3, .rates = {44100, 48000, 96000}};
static void tell(const dv_device *dev) { // NULL = nothing connected
    dv_list list = {0};
    if (dev) list = (dv_list){.count = 1, .devices = {*dev}};
    tell_list(&list);
}

static double tick_rate(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return 1e9 * tb.denom / tb.numer;
}

static void factory_and_com(void) {
    CHECK(!DACVolumeFactory(NULL, kAudioServerPlugInDriverInterfaceUUID)); // wrong type
    void *itf = NULL;
    CHECK((*D)->QueryInterface(D, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), &itf) == S_OK && itf == D);
    CHECK((*D)->QueryInterface(D, CFUUIDGetUUIDBytes(IUnknownUUID), &itf) == S_OK);
    CHECK((*D)->QueryInterface(D, CFUUIDGetUUIDBytes(kAudioServerPlugInTypeUUID), &itf) == E_NOINTERFACE && !itf);
    CHECK((*D)->QueryInterface(D, CFUUIDGetUUIDBytes(IUnknownUUID), NULL) != S_OK);
    CHECK((*D)->QueryInterface(NULL, CFUUIDGetUUIDBytes(IUnknownUUID), &itf) != S_OK);
    CHECK((*D)->AddRef(D) == 4);
    for (ULONG n = 3; n > 0; n--) CHECK((*D)->Release(D) == n);
    CHECK((*D)->Release(D) == 0 && (*D)->Release(D) == 0 && (*D)->Release(NULL) == 0 && (*D)->AddRef(NULL) == 0);
    AudioObjectID id;
    CHECK((*D)->CreateDevice(D, NULL, NULL, &id) != noErr && (*D)->DestroyDevice(D, 2) != noErr);
}

static void starts_quiet_and_hidden(void) {
    CHECK(host_device_count() == 0);
    CHECK(dv_gain_get(shm) == 0);
    CHECK((*D)->StartIO(D, 2, 1) == kAudioHardwareBadObjectError);
    CFStringRef uid = CFSTR(VIRTUAL_UID);
    AudioObjectPropertyAddress a = {kAudioPlugInPropertyTranslateUIDToDevice, G, 0};
    AudioObjectID id = 99;
    UInt32 size;
    CHECK((*D)->GetPropertyData(D, 1, 0, &a, sizeof uid, &uid, 4, &size, &id) == noErr && id == 0);
    CHECK(host_get(1, kAudioPlugInPropertyDeviceList, G, 0, &size, &id) == noErr && size == 0);
}

static void out_of_memory(void) {
    no_memory = true;
    CHECK((*D)->Initialize(D, &fake_host) != noErr);
    no_memory = false;
}

static void appears_with_the_dac(void) {
    int before = host_list_changes;
    tell(NULL);
    CHECK(host_list_changes == before); // nothing new
    tell(&kInfo);
    CHECK(host_list_changes == before + 1 && host_device_count() == 1);
    tell(&kInfo);
    CHECK(host_list_changes == before + 1 && host_config_requests == 0);
    CHECK(host_f32(4, kAudioLevelControlPropertyScalarValue) == DV_DEFAULT_SCALAR); // the first start is quiet
    CHECK(dv_gain_get(shm) == dv_scalar_to_gain(DV_DEFAULT_SCALAR) && dv_gain_get(shm) < 0.1f);
}

static CFStringRef get_string(AudioObjectID id, AudioObjectPropertySelector sel) {
    CFStringRef s = NULL;
    UInt32 size = 0;
    CHECK(host_get(id, sel, G, sizeof s, &size, &s) == noErr && size == sizeof s && s);
    CHECK(host_get(id, sel, G, 4, &size, &s) == kAudioHardwareBadPropertySizeError);
    return s;
}

static void device_description(void) {
    CFStringRef name = get_string(2, kAudioObjectPropertyName), uid = get_string(2, kAudioDevicePropertyDeviceUID);
    CHECK(CFEqual(name, CFSTR("SMSL USB AUDIO \u2013 Volume")) && CFEqual(uid, CFSTR(VIRTUAL_UID)));
    CFRelease(get_string(2, kAudioObjectPropertyManufacturer));
    CFRelease(get_string(2, kAudioDevicePropertyModelUID));
    CFRelease(get_string(1, kAudioObjectPropertyManufacturer));
    CFRelease(get_string(1, kAudioPlugInPropertyResourceBundle));

    AudioObjectPropertyAddress a = {kAudioPlugInPropertyTranslateUIDToDevice, G, 0};
    AudioObjectID id = 99;
    UInt32 size = 0;
    CHECK((*D)->GetPropertyDataSize(D, 1, 0, &a, sizeof uid, &uid, &size) == noErr && size == 4);
    CHECK((*D)->GetPropertyData(D, 1, 0, &a, sizeof uid, &uid, 4, &size, &id) == noErr && id == 2);
    CHECK((*D)->GetPropertyData(D, 1, 0, &a, sizeof name, &name, 4, &size, &id) == noErr && id == 0);
    CHECK((*D)->GetPropertyData(D, 1, 0, &a, 0, NULL, 4, &size, &id) != noErr);
    CHECK((*D)->GetPropertyData(D, 1, 0, &a, sizeof uid, NULL, 4, &size, &id) != noErr);
    CFStringRef strange[] = {CFSTR("com.alexbabintsev.dacvolume:other"), CFSTR("BuiltInSpeakerDevice"),
                             CFStringCreateWithFormat(NULL, NULL, CFSTR("%0500d"), 1)};
    for (int i = 0; i < 3; i++)
        CHECK((*D)->GetPropertyData(D, 1, 0, &a, 8, &strange[i], 4, &size, &id) == noErr && id == 0);
    CFRelease(strange[2]);
    CFStringRef none = NULL;
    CHECK((*D)->GetPropertyData(D, 1, 0, &a, sizeof none, &none, 4, &size, &id) != noErr);
    CFRelease(name), CFRelease(uid);

    CHECK(host_u32(2, kAudioDevicePropertyTransportType, G) == kAudioDeviceTransportTypeVirtual);
    CHECK(host_u32(2, kAudioDevicePropertyClockDomain, G) == 0);
    CHECK(host_u32(2, kAudioDevicePropertyDeviceIsAlive, G) == 1);
    CHECK(host_u32(2, kAudioDevicePropertyIsHidden, G) == 0);
    CHECK(host_u32(2, kAudioDevicePropertyRelatedDevices, G) == 2);
    CHECK(host_u32(2, kAudioDevicePropertyZeroTimeStampPeriod, G) >= 10923);
    CHECK(host_u32(2, kAudioDevicePropertyClockAlgorithm, G) == kAudioDeviceClockAlgorithmRaw);
    CHECK(host_u32(2, kAudioDevicePropertyClockIsStable, G) == 1);
    CHECK(host_u32(2, kAudioDevicePropertyLatency, OUT) == 13 && host_u32(2, kAudioDevicePropertyLatency, IN) == 0);
    CHECK(host_u32(2, kAudioDevicePropertySafetyOffset, OUT) == 109);
    CHECK(host_u32(2, kAudioDevicePropertySafetyOffset, IN) == 0);
    CHECK(host_u32(2, kAudioDevicePropertyDeviceCanBeDefaultDevice, OUT) == 1);
    CHECK(host_u32(2, kAudioDevicePropertyDeviceCanBeDefaultDevice, IN) == 0);
    CHECK(host_u32(2, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, OUT) == 1);
    CHECK(host_f64(2, kAudioDevicePropertyNominalSampleRate) == 44100);

    AudioValueRange ranges[8];
    CHECK(host_get(2, kAudioDevicePropertyAvailableNominalSampleRates, G, sizeof ranges, &size, ranges) == noErr);
    CHECK(size == 3 * sizeof *ranges && ranges[2].mMinimum == 96000 && ranges[2].mMaximum == 96000);
    UInt32 stereo[2];
    CHECK(host_get(2, kAudioDevicePropertyPreferredChannelsForStereo, OUT, 8, &size, stereo) == noErr);
    CHECK(stereo[0] == 1 && stereo[1] == 2);
    AudioChannelLayout layout;
    CHECK(host_get(2, kAudioDevicePropertyPreferredChannelLayout, OUT, sizeof layout, &size, &layout) == noErr);
    CHECK(layout.mChannelLayoutTag == kAudioChannelLayoutTag_Stereo);
}

static void object_tree(void) {
    const struct { AudioObjectID id; AudioClassID base, cls; AudioObjectID owner; } t[] = {
        {1, kAudioObjectClassID, kAudioPlugInClassID, kAudioObjectUnknown},
        {2, kAudioObjectClassID, kAudioDeviceClassID, 1},
        {3, kAudioObjectClassID, kAudioStreamClassID, 2},
        {4, kAudioLevelControlClassID, kAudioVolumeControlClassID, 2},
        {5, kAudioBooleanControlClassID, kAudioMuteControlClassID, 2},
    };
    for (int i = 0; i < 5; i++) {
        CHECK(host_u32(t[i].id, kAudioObjectPropertyBaseClass, G) == t[i].base);
        CHECK(host_u32(t[i].id, kAudioObjectPropertyClass, G) == t[i].cls);
        CHECK(host_u32(t[i].id, kAudioObjectPropertyOwner, G) == t[i].owner);
    }
    AudioObjectID ids[8];
    UInt32 size;
    const struct { AudioObjectID id; AudioObjectPropertySelector sel; AudioObjectPropertyScope scope; UInt32 n, first; } l[] = {
        {1, kAudioObjectPropertyOwnedObjects, G, 1, 2}, {2, kAudioObjectPropertyOwnedObjects, G, 3, 3},
        {2, kAudioObjectPropertyOwnedObjects, IN, 0, 0}, {2, kAudioDevicePropertyStreams, OUT, 1, 3},
        {2, kAudioDevicePropertyStreams, IN, 0, 0},      {2, kAudioObjectPropertyControlList, G, 2, 4},
        {3, kAudioObjectPropertyOwnedObjects, G, 0, 0},  {4, kAudioObjectPropertyOwnedObjects, G, 0, 0}};
    for (int i = 0; i < 8; i++) {
        CHECK(host_get(l[i].id, l[i].sel, l[i].scope, sizeof ids, &size, ids) == noErr && size == l[i].n * 4);
        if (l[i].n) CHECK(ids[0] == l[i].first);
    }
    CHECK(host_get(2, kAudioObjectPropertyOwnedObjects, G, 8, &size, ids) == noErr && size == 8); // truncated list
}

static void stream_formats(void) {
    CHECK(host_u32(3, kAudioStreamPropertyIsActive, G) == 1);
    CHECK(host_u32(3, kAudioStreamPropertyDirection, G) == 0);
    CHECK(host_u32(3, kAudioStreamPropertyTerminalType, G) == kAudioStreamTerminalTypeLine);
    CHECK(host_u32(3, kAudioStreamPropertyStartingChannel, G) == 1);
    CHECK(host_u32(3, kAudioStreamPropertyLatency, G) == 0);
    UInt32 size;
    AudioStreamBasicDescription f;
    CHECK(host_get(3, kAudioStreamPropertyVirtualFormat, G, sizeof f, &size, &f) == noErr);
    CHECK(f.mSampleRate == 44100 && f.mChannelsPerFrame == 2 && f.mBytesPerFrame == 8 && f.mFormatFlags == 9);
    AudioStreamRangedDescription list[8];
    CHECK(host_get(3, kAudioStreamPropertyAvailablePhysicalFormats, G, sizeof list, &size, list) == noErr);
    CHECK(size == 3 * sizeof *list && list[1].mFormat.mSampleRate == 48000);
    CHECK(host_get(3, kAudioStreamPropertyAvailableVirtualFormats, G, sizeof list, &size, list) == noErr);

    asked_rate = 0;
    f.mSampleRate = 96000;
    CHECK(host_set(3, kAudioStreamPropertyPhysicalFormat, sizeof f, &f) == noErr && asked_rate == 96000);
    f.mSampleRate = 11025;
    CHECK(host_set(3, kAudioStreamPropertyVirtualFormat, sizeof f, &f) == kAudioDeviceUnsupportedFormatError);
    AudioStreamBasicDescription ok;
    CHECK(host_get(3, kAudioStreamPropertyVirtualFormat, G, sizeof ok, &size, &ok) == noErr);
#define REJECT(field) \
    f = ok, f.field++; \
    CHECK(host_set(3, kAudioStreamPropertyVirtualFormat, sizeof f, &f) == kAudioDeviceUnsupportedFormatError)
    REJECT(mFormatID); REJECT(mFormatFlags); REJECT(mBytesPerFrame); REJECT(mChannelsPerFrame); REJECT(mBitsPerChannel);
}

static void volume_control(void) {
    CHECK(host_u32(4, kAudioControlPropertyScope, G) == OUT && host_u32(5, kAudioControlPropertyScope, G) == OUT);
    CHECK(host_u32(4, kAudioControlPropertyElement, G) == 0);
    AudioValueRange range;
    UInt32 size;
    CHECK(host_get(4, kAudioLevelControlPropertyDecibelRange, G, sizeof range, &size, &range) == noErr);
    CHECK(range.mMinimum == DV_DB_MIN && range.mMaximum == 0);

    int before = host_volume_changes;
    Float32 v = 0.75f;
    CHECK(host_set(4, kAudioLevelControlPropertyScalarValue, 4, &v) == noErr && host_volume_changes == before + 1);
    CHECK(host_f32(4, kAudioLevelControlPropertyScalarValue) == 0.75f);
    CHECK_NEAR(host_f32(4, kAudioLevelControlPropertyDecibelValue), -8, 1e-4);
    CHECK_NEAR(dv_gain_get(shm), pow(10, -8.0 / 20), 1e-5);
    CHECK(host_set(4, kAudioLevelControlPropertyScalarValue, 4, &v) == noErr && host_volume_changes == before + 1);

    v = -8;
    CHECK(host_get(4, kAudioLevelControlPropertyConvertDecibelsToScalar, G, 4, &size, &v) == noErr);
    CHECK_NEAR(v, 0.75, 1e-5);
    CHECK(host_get(4, kAudioLevelControlPropertyConvertScalarToDecibels, G, 4, &size, &v) == noErr);
    CHECK_NEAR(v, -8, 1e-3);

    const float odd[][2] = {{5, 1}, {-5, 0}, {NAN, 0}};
    for (int i = 0; i < 3; i++) {
        v = 0.5f, host_set(4, kAudioLevelControlPropertyScalarValue, 4, &v);
        v = odd[i][0], host_set(4, kAudioLevelControlPropertyScalarValue, 4, &v);
        CHECK(dv_gain_get(shm) == odd[i][1]);
    }
    v = 0;
    CHECK(host_set(4, kAudioLevelControlPropertyDecibelValue, 4, &v) == noErr && dv_gain_get(shm) == 1);

    before = host_mute_changes;
    UInt32 on = 1, off = 0;
    CHECK(host_set(5, kAudioBooleanControlPropertyValue, 4, &on) == noErr && dv_gain_get(shm) == 0);
    CHECK(host_u32(5, kAudioBooleanControlPropertyValue, G) == 1);
    CHECK(host_set(5, kAudioBooleanControlPropertyValue, 4, &on) == noErr && host_mute_changes == before + 1);
    v = 0.25f;
    host_set(4, kAudioLevelControlPropertyScalarValue, 4, &v);
    CHECK(dv_gain_get(shm) == 0); // still muted
    CHECK(host_set(5, kAudioBooleanControlPropertyValue, 4, &off) == noErr);
    CHECK(dv_gain_get(shm) == dv_scalar_to_gain(0.25f));
}

static void bad_requests(void) {
    AudioObjectPropertyAddress a = {kAudioObjectPropertyClass, G, 0}, odd = {'what', G, 0};
    UInt32 size, v = 0;
    Boolean b;
    for (AudioObjectID id = 1; id <= 6; id++) {
        CHECK((*D)->HasProperty(D, id, 0, &a) == (id < 6) && !(*D)->HasProperty(D, id, 0, &odd));
        CHECK(((*D)->IsPropertySettable(D, id, 0, &a, &b) == noErr) == (id < 6));
        if (id < 6) CHECK(!b);
        CHECK((*D)->IsPropertySettable(D, id, 0, &odd, &b) != noErr);
        CHECK((*D)->GetPropertyDataSize(D, id, 0, &odd, 0, NULL, &size) != noErr);
        CHECK(host_get(id, 'what', G, 4, &size, &v) != noErr);
        CHECK(host_set(id, 'what', 4, &v) != noErr && host_set(id, kAudioObjectPropertyClass, 4, &v) != noErr);
    }
    CHECK(!(*D)->HasProperty(NULL, 1, 0, &a) && !(*D)->HasProperty(D, 1, 0, NULL));
    CHECK((*D)->IsPropertySettable(NULL, 1, 0, &a, &b) && (*D)->IsPropertySettable(D, 1, 0, NULL, &b));
    CHECK((*D)->IsPropertySettable(D, 1, 0, &a, NULL));
    CHECK((*D)->GetPropertyDataSize(NULL, 1, 0, &a, 0, NULL, &size) && (*D)->GetPropertyDataSize(D, 1, 0, NULL, 0, NULL, &size));
    CHECK((*D)->GetPropertyDataSize(D, 1, 0, &a, 0, NULL, NULL));
    CHECK((*D)->GetPropertyData(NULL, 1, 0, &a, 0, NULL, 4, &size, &v) && (*D)->GetPropertyData(D, 1, 0, NULL, 0, NULL, 4, &size, &v));
    CHECK((*D)->GetPropertyData(D, 1, 0, &a, 0, NULL, 4, NULL, &v) && (*D)->GetPropertyData(D, 1, 0, &a, 0, NULL, 4, &size, NULL));
    CHECK(host_get(1, kAudioObjectPropertyClass, G, 3, &size, &v) == kAudioHardwareBadPropertySizeError);
    CHECK(host_get(4, kAudioLevelControlPropertyConvertDecibelsToScalar, G, 3, &size, &v) != noErr);
    CHECK(host_set(99, kAudioLevelControlPropertyScalarValue, 4, &v) == kAudioHardwareBadObjectError);
    CHECK((*D)->SetPropertyData(NULL, 4, 0, &a, 0, NULL, 4, &v));
    CHECK(host_set(4, kAudioLevelControlPropertyScalarValue, 2, &v) == kAudioHardwareBadPropertySizeError);
    CHECK(host_set(4, kAudioLevelControlPropertyScalarValue, 4, NULL) != noErr);

    AudioServerPlugInIOCycleInfo cycle = {0};
    Float64 s;
    UInt64 h, seed;
    CHECK((*D)->Initialize(NULL, &fake_host) && (*D)->AddDeviceClient(D, 9, NULL) && (*D)->RemoveDeviceClient(NULL, 2, NULL));
    CHECK((*D)->AddDeviceClient(D, 2, NULL) == noErr && (*D)->RemoveDeviceClient(D, 2, NULL) == noErr);
    CHECK((*D)->PerformDeviceConfigurationChange(D, 9, 0, NULL) && (*D)->PerformDeviceConfigurationChange(NULL, 2, 0, NULL));
    CHECK((*D)->AbortDeviceConfigurationChange(D, 9, 0, NULL) && (*D)->AbortDeviceConfigurationChange(NULL, 2, 0, NULL));
    CHECK((*D)->AbortDeviceConfigurationChange(D, 2, 0, NULL) == noErr);
    CHECK((*D)->StartIO(NULL, 2, 0) && (*D)->StartIO(D, 9, 0) && (*D)->StopIO(NULL, 2, 0) && (*D)->StopIO(D, 9, 0));
    CHECK((*D)->GetZeroTimeStamp(NULL, 2, 0, &s, &h, &seed) && (*D)->GetZeroTimeStamp(D, 9, 0, &s, &h, &seed));
    CHECK((*D)->WillDoIOOperation(NULL, 2, 0, 0, &b, &b) && (*D)->WillDoIOOperation(D, 9, 0, 0, &b, &b));
    CHECK((*D)->BeginIOOperation(NULL, 2, 0, 0, 0, &cycle) && (*D)->EndIOOperation(D, 9, 0, 0, 0, &cycle));
    CHECK((*D)->DoIOOperation(NULL, 2, 3, 0, 0, 0, &cycle, NULL, NULL) && (*D)->DoIOOperation(D, 9, 3, 0, 0, 0, &cycle, NULL, NULL));
    CHECK((*D)->DoIOOperation(D, 2, 9, 0, 0, 0, &cycle, NULL, NULL));
}

static void io_operations(void) {
    Boolean will, in_place;
    CHECK((*D)->WillDoIOOperation(D, 2, 1, kAudioServerPlugInIOOperationWriteMix, &will, &in_place) == noErr);
    CHECK(will && in_place);
    CHECK((*D)->WillDoIOOperation(D, 2, 1, kAudioServerPlugInIOOperationReadInput, &will, NULL) == noErr && !will);
    CHECK((*D)->WillDoIOOperation(D, 2, 1, kAudioServerPlugInIOOperationReadInput, NULL, NULL) == noErr);
}

static void playback(void) {
    clock_on_run = true;
    CHECK(host_u32(2, kAudioDevicePropertyDeviceIsRunning, G) == 0);
    CHECK((*D)->StartIO(D, 2, 1) == noErr && runs == 1);
    CHECK((*D)->StartIO(D, 2, 2) == noErr && runs == 1); // one helper session for all apps
    CHECK(host_u32(2, kAudioDevicePropertyDeviceIsRunning, G) == 1);

    dv_clock c;
    CHECK(dv_clock_read(shm, &c));
    Float64 s;
    UInt64 h, seed, seed2;
    CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &s, &h, &seed) == noErr && s == 0);
    CHECK_NEAR((double)h, (double)c.host - 0.5 * c.tpf, 1); // frame 0 lies half a frame earlier

    // Pretend the DAC has advanced: boundaries follow its measured clock.
    const uint32_t period = host_u32(2, kAudioDevicePropertyZeroTimeStampPeriod, G);
    uint64_t now = mach_absolute_time();
    dv_clock_publish(shm, (dv_clock){c.epoch, now, 2.5 * period, c.tpf});
    CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &s, &h, &seed2) == noErr && s == 2.0 * period && seed2 == seed);
    CHECK_NEAR((double)h, (double)now - 0.5 * period * c.tpf, 1);
    // Clock refinements never move a boundary that was already announced.
    UInt64 h2;
    dv_clock_publish(shm, (dv_clock){c.epoch, now, 2.5 * period + 3, c.tpf});
    CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &s, &h2, &seed2) == noErr && h2 == h && s == 2.0 * period);

    // A torn clock keeps the last answer.
    atomic_fetch_add(&shm->c_seq, 1);
    CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &s, &h2, &seed2) == noErr && h2 == h && s == 2.0 * period);

    float block[128];
    for (int i = 0; i < 128; i++) block[i] = (float)i;
    AudioServerPlugInIOCycleInfo cycle = {.mOutputTime.mSampleTime = 40000};
    const UInt32 write = kAudioServerPlugInIOOperationWriteMix;
    CHECK((*D)->BeginIOOperation(D, 2, 1, write, 64, &cycle) == noErr);
    CHECK((*D)->DoIOOperation(D, 2, 3, 1, write, 64, &cycle, block, NULL) == noErr);
    CHECK((*D)->DoIOOperation(D, 2, 3, 1, 'othr', 64, &cycle, NULL, NULL) == noErr);
    CHECK((*D)->EndIOOperation(D, 2, 1, write, 64, &cycle) == noErr);
    CHECK(atomic_load(&shm->w_epoch) == c.epoch && atomic_load(&shm->w_end) == 40064);
    CHECK(shm->ring[(40000 % DV_RING_FRAMES) * 2 + 5] == 5); // gain is applied later, next to the DAC
    cycle.mOutputTime.mSampleTime = -64;
    CHECK((*D)->DoIOOperation(D, 2, 3, 1, write, 64, &cycle, block, NULL) == noErr);
    CHECK(atomic_load(&shm->w_end) == 40064);

    // The helper restarted: new timeline, new seed.
    dv_clock_publish(shm, (dv_clock){next_epoch++, mach_absolute_time(), 0, c.tpf});
    CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &s, &h, &seed2) == noErr && s == 0 && seed2 == seed + 1);

    CHECK((*D)->StopIO(D, 2, 2) == noErr && stops == 0);
    CHECK((*D)->StopIO(D, 2, 1) == noErr && stops == 1);
    CHECK((*D)->StopIO(D, 2, 1) == noErr && stops == 1); // unbalanced stop is harmless
}

static void dead_helper_means_silence_not_failure(void) {
    clock_on_run = false;
    uint64_t t0 = mach_absolute_time();
    CHECK((*D)->StartIO(D, 2, 1) == noErr);
    CHECK((double)(mach_absolute_time() - t0) < 3 * tick_rate()); // bounded wait
    Float64 s;
    UInt64 h, h2, seed, seed2;
    CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &s, &h, &seed) == noErr);
    double expect = floor((double)(mach_absolute_time() - t0) / tick_rate() * 44100 / 16384) * 16384;
    CHECK(s == expect && s > 0 && h > t0); // the clock runs at the nominal rate
    uint64_t end = atomic_load(&shm->w_end);
    float block[128] = {0};
    AudioServerPlugInIOCycleInfo cycle = {.mOutputTime.mSampleTime = 50000};
    (*D)->DoIOOperation(D, 2, 3, 1, kAudioServerPlugInIOOperationWriteMix, 64, &cycle, block, NULL);
    CHECK(atomic_load(&shm->w_end) == end); // nothing is queued for later
    dv_clock_publish(shm, (dv_clock){next_epoch++, mach_absolute_time(), 0, 24e6 / 44100}); // it came back
    CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &s, &h2, &seed2) == noErr && seed2 == seed + 1 && s == 0);
    CHECK((*D)->StopIO(D, 2, 1) == noErr);
}

static void sample_rate_follows_the_dac(void) {
    Float64 rate = 48000;
    asked_rate = 0;
    CHECK(host_set(2, kAudioDevicePropertyNominalSampleRate, 8, &rate) == noErr && asked_rate == 48000);
    CHECK(host_f64(2, kAudioDevicePropertyNominalSampleRate) == 44100); // until the DAC confirms
    dv_device info = kInfo;
    info.rate = 48000;
    host_defer_config = true;
    tell(&info);
    CHECK(host_config_requests == 1 && host_f64(2, kAudioDevicePropertyNominalSampleRate) == 44100);
    (*D)->PerformDeviceConfigurationChange(D, 2, 0, NULL);
    CHECK(host_f64(2, kAudioDevicePropertyNominalSampleRate) == 48000);

    // Changed and changed back before the host got round to it: the latest wins.
    tell(&kInfo);
    tell(&info);
    (*D)->PerformDeviceConfigurationChange(D, 2, 0, NULL);
    CHECK(host_f64(2, kAudioDevicePropertyNominalSampleRate) == 48000);
    host_defer_config = false;
    tell(&kInfo);
    CHECK(host_f64(2, kAudioDevicePropertyNominalSampleRate) == 44100);

    asked_rate = 0, rate = 44100;
    CHECK(host_set(2, kAudioDevicePropertyNominalSampleRate, 8, &rate) == noErr && asked_rate == 0); // already there
    rate = 12345;
    CHECK(host_set(2, kAudioDevicePropertyNominalSampleRate, 8, &rate) == kAudioDeviceUnsupportedFormatError);
}

static void unplugging_resets_io(void) {
    clock_on_run = true;
    CHECK((*D)->StartIO(D, 2, 1) == noErr);
    int before = runs, stopped = stops;
    tell(NULL);
    CHECK(host_device_count() == 0 && stops == stopped + 1); // so that a restarted helper is not told to play
    CHECK((*D)->StopIO(D, 2, 1) == kAudioHardwareBadObjectError);
    tell(&kInfo);
    const AudioObjectID id = host_find("SMSL USB AUDIO \u2013 Volume");
    CHECK(host_device_count() == 1 && id > 5); // a new object, never a recycled ID
    CHECK(host_u32(id, kAudioDevicePropertyDeviceIsRunning, G) == 0);
    CHECK((*D)->StartIO(D, id, 1) == noErr && runs == before + 1);
    CHECK((*D)->StopIO(D, id, 1) == noErr && stops == stopped + 2);
    tell(NULL);
    CHECK(stops == stopped + 2); // was not playing
}

static void every_dac_has_its_own_volume(void) {
    host_load();
    dv_list two = {.count = 2, .devices = {kInfo, kInfo}};
    strcpy(two.devices[1].key, "E30:152A:8750");
    strcpy(two.devices[1].name, "Topping E30");
    two.devices[1].rate = 96000;
    tell_list(&two);
    const AudioObjectID a = host_find("SMSL USB AUDIO \u2013 Volume"), b = host_find("Topping E30 \u2013 Volume");
    CHECK(host_device_count() == 2 && a && b && a != b);
    Float32 va = 0.25f, vb = 0.75f;
    UInt32 on = 1, off = 0;
    host_set(a + 3, kAudioBooleanControlPropertyValue, 4, &off); // was left muted above
    host_set(a + 2, kAudioLevelControlPropertyScalarValue, 4, &va);
    host_set(b + 2, kAudioLevelControlPropertyScalarValue, 4, &vb);
    CHECK(dv_gain_get(&shm[0]) == dv_scalar_to_gain(0.25f) && dv_gain_get(&shm[1]) == dv_scalar_to_gain(0.75f));
    host_set(a + 3, kAudioBooleanControlPropertyValue, 4, &on);
    CHECK(dv_gain_get(&shm[0]) == 0 && dv_gain_get(&shm[1]) > 0);
    CHECK(host_f64(a, kAudioDevicePropertyNominalSampleRate) == 44100 && host_f64(b, kAudioDevicePropertyNominalSampleRate) == 96000);

    clock_on_run = true;
    CHECK((*D)->StartIO(D, b, 1) == noErr && run_slot == 1 && !strcmp(run_key, "E30:152A:8750"));
    CHECK(host_u32(a, kAudioDevicePropertyDeviceIsRunning, G) == 0);
    Float64 s;
    UInt64 h, seed;
    float block[128] = {0};
    AudioServerPlugInIOCycleInfo cycle = {.mOutputTime.mSampleTime = 100};
    CHECK((*D)->GetZeroTimeStamp(D, b, 1, &s, &h, &seed) == noErr);
    CHECK((*D)->DoIOOperation(D, b, a + 1, 1, kAudioServerPlugInIOOperationWriteMix, 64, &cycle, block, NULL) != noErr);
    CHECK((*D)->DoIOOperation(D, b, b + 1, 1, kAudioServerPlugInIOOperationWriteMix, 64, &cycle, block, NULL) == noErr);
    CHECK(atomic_load(&shm[1].w_end) == 164 && atomic_load(&shm[0].w_end) == 0);

    // One is unplugged, the other plays on. Its volume is back with it.
    dv_list one = {.count = 1, .devices = {two.devices[1]}};
    tell_list(&one);
    CHECK(host_device_count() == 1 && host_u32(b, kAudioDevicePropertyDeviceIsRunning, G) == 1);
    tell_list(&two);
    const AudioObjectID again = host_find("SMSL USB AUDIO \u2013 Volume");
    CHECK(again > b && host_f32(again + 2, kAudioLevelControlPropertyScalarValue) == 0.25f);
    CHECK(host_u32(again + 3, kAudioBooleanControlPropertyValue, G) == 1);

    // Both survive a reboot, also the one that is absent while the other is changed.
    tell_list(&one);
    int before = host_writes;
    vb = 0.875f;
    host_set(b + 2, kAudioLevelControlPropertyScalarValue, 4, &vb);
    EVENTUALLY(host_writes > before);
    usleep(50000);
    host_load();
    tell_list(&two);
    CHECK(host_f32(4, kAudioLevelControlPropertyScalarValue) == 0.25f && host_f32(8, kAudioLevelControlPropertyScalarValue) == 0.875f);
}

static void all_slots_can_be_used(void) {
    dv_list many = {.count = DV_MAX_DEVICES};
    for (int i = 0; i < DV_MAX_DEVICES; i++) {
        many.devices[i] = kInfo;
        snprintf(many.devices[i].key, DV_TEXT, "dac %d", i);
    }
    host_load();
    tell_list(&many);
    CHECK(host_device_count() == DV_MAX_DEVICES);
    for (int i = 0; i < DV_MAX_DEVICES; i++) many.devices[i].key[0] = 'D'; // all replaced at once
    tell_list(&many);
    CHECK(host_device_count() == DV_MAX_DEVICES && host_find("SMSL USB AUDIO \u2013 Volume") > 2 + 4 * DV_MAX_DEVICES);
}

static void volume_is_remembered(void) {
    Float32 v = 0.625f;
    UInt32 on = 1;
    EVENTUALLY(host_writes > 0);
    usleep(700000); // let earlier writes settle before starting over
    int before = host_writes;
    host_load();
    tell(&kInfo);
    for (int i = 0; i < 20; i++) v = 0.6f + 0.00125f * (float)(i + 1), host_set(4, kAudioLevelControlPropertyScalarValue, 4, &v);
    host_set(5, kAudioBooleanControlPropertyValue, 4, &on);
    EVENTUALLY(host_writes > before);
    usleep(100000);
    CHECK(host_writes == before + 1); // one write for the whole gesture

    host_load(); // as after a reboot
    tell(&kInfo);
    CHECK_NEAR(host_f32(4, kAudioLevelControlPropertyScalarValue), v, 1e-7);
    CHECK(host_u32(5, kAudioBooleanControlPropertyValue, G) == 1 && dv_gain_get(shm) == 0);
}

static void broken_storage_means_quiet(void) {
    Float32 huge = 50, below = -1;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberFloat32Type, &huge);
    CFNumberRef negative = CFNumberCreate(NULL, kCFNumberFloat32Type, &below);
    const void *dac_key = CFSTR(KEY), *key = CFSTR("volume"), *values[] = {number, CFSTR("loud"), negative};
    CFPropertyListRef bad[] = {
        CFDictionaryCreate(NULL, &key, &values[0], 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks),
        CFDictionaryCreate(NULL, &key, &values[1], 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks),
        CFDictionaryCreate(NULL, &key, &values[2], 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks),
        CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks),
        CFSTR("not a dictionary"), NULL};
    for (int i = 0; i < 4; i++) { // each as the entry of our DAC
        CFPropertyListRef entry = bad[i];
        bad[i] = CFDictionaryCreate(NULL, &dac_key, &entry, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(entry);
    }
    const void *text = CFSTR("loud");
    bad[5] = CFDictionaryCreate(NULL, &dac_key, &text, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (int i = 0; i < 7; i++) {
        host_storage_fails = i == 6;
        host_storage = i < 6 ? bad[i] : NULL;
        host_load();
        tell(&kInfo);
        CHECK(host_f32(4, kAudioLevelControlPropertyScalarValue) == DV_DEFAULT_SCALAR);
        CHECK(host_u32(5, kAudioBooleanControlPropertyValue, G) == 0);
    }
    for (int i = 0; i < 4; i++) CFRelease(bad[i]);
    CFRelease(number), CFRelease(negative);
}

int main(void) {
    host_load();
    RUN(out_of_memory);
    RUN(starts_quiet_and_hidden);
    RUN(appears_with_the_dac);
    RUN(factory_and_com);
    RUN(device_description);
    RUN(object_tree);
    RUN(stream_formats);
    RUN(volume_control);
    RUN(bad_requests);
    RUN(io_operations);
    RUN(playback);
    RUN(dead_helper_means_silence_not_failure);
    RUN(sample_rate_follows_the_dac);
    RUN(unplugging_resets_io);
    RUN(volume_is_remembered);
    RUN(every_dac_has_its_own_volume);
    RUN(all_slots_can_be_used);
    RUN(broken_storage_means_quiet);
    return 0;
}
