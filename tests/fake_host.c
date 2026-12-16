#include "fake_host.h"

#include "test.h"

_Atomic int host_list_changes, host_volume_changes, host_mute_changes, host_config_requests, host_writes;
_Atomic bool host_defer_config;
bool host_storage_fails;
CFPropertyListRef host_storage;
AudioServerPlugInDriverRef host_driver;

static OSStatus PropertiesChanged(AudioServerPlugInHostRef h, AudioObjectID id, UInt32 n,
                                  const AudioObjectPropertyAddress *a) {
    CHECK(h == &fake_host && n > 0 && a);
    if (id == 1) host_list_changes++;
    if (id > 1 && (id - 2) % 4 == 2) host_volume_changes++;
    if (id > 1 && (id - 2) % 4 == 3) host_mute_changes++;
    // A real host may come straight back for the new values. Must not deadlock.
    UInt32 size;
    for (UInt32 i = 0; i < n; i++)
        CHECK((*host_driver)->GetPropertyDataSize(host_driver, id, 0, &a[i], 0, NULL, &size) == noErr);
    return noErr;
}

static OSStatus CopyFromStorage(AudioServerPlugInHostRef h, CFStringRef key, CFPropertyListRef *out) {
    CHECK(h == &fake_host && key);
    *out = host_storage ? CFRetain(host_storage) : NULL;
    return host_storage_fails ? -1 : noErr;
}

static OSStatus WriteToStorage(AudioServerPlugInHostRef h, CFStringRef key, CFPropertyListRef data) {
    CHECK(h == &fake_host && key && CFPropertyListIsValid(data, kCFPropertyListBinaryFormat_v1_0));
    if (host_storage) CFRelease(host_storage);
    host_storage = CFRetain(data);
    host_writes++;
    return noErr;
}

static OSStatus DeleteFromStorage(AudioServerPlugInHostRef h, CFStringRef key) {
    (void)h, (void)key;
    return noErr;
}

static OSStatus RequestDeviceConfigurationChange(AudioServerPlugInHostRef h, AudioObjectID id, UInt64 action,
                                                 void *info) {
    CHECK(h == &fake_host && id > 1 && (id - 2) % 4 == 0);
    host_config_requests++;
    if (host_defer_config) return noErr;
    return (*host_driver)->PerformDeviceConfigurationChange(host_driver, id, action, info);
}

AudioServerPlugInHostInterface fake_host = {PropertiesChanged, CopyFromStorage, WriteToStorage, DeleteFromStorage,
                                            RequestDeviceConfigurationChange};

AudioServerPlugInDriverRef host_load(void) {
    host_driver = DACVolumeFactory(NULL, kAudioServerPlugInTypeUUID);
    CHECK(host_driver);
    CHECK((*host_driver)->Initialize(host_driver, &fake_host) == noErr);
    return host_driver;
}

OSStatus host_get(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 cap,
                  UInt32 *size, void *out) {
    AudioObjectPropertyAddress a = {sel, scope, 0};
    return (*host_driver)->GetPropertyData(host_driver, id, 0, &a, 0, NULL, cap, size, out);
}

OSStatus host_set(AudioObjectID id, AudioObjectPropertySelector sel, UInt32 size, const void *data) {
    AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, 0};
    return (*host_driver)->SetPropertyData(host_driver, id, 0, &a, 0, NULL, size, data);
}

#define GETTER(type, name, args, scope)                                              \
    type name args {                                                                 \
        type v = 0;                                                                  \
        UInt32 size = 0;                                                             \
        CHECK(host_get(id, sel, scope, sizeof v, &size, &v) == noErr && size == sizeof v); \
        return v;                                                                    \
    }
GETTER(UInt32, host_u32, (AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope sc), sc)
GETTER(double, host_f64, (AudioObjectID id, AudioObjectPropertySelector sel), kAudioObjectPropertyScopeGlobal)
GETTER(float, host_f32, (AudioObjectID id, AudioObjectPropertySelector sel), kAudioObjectPropertyScopeGlobal)

static UInt32 device_list(AudioObjectID ids[8]) {
    UInt32 size = 0;
    CHECK(host_get(1, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 32, &size, ids) == noErr);
    return size / sizeof *ids;
}

UInt32 host_device_count(void) {
    AudioObjectID ids[8];
    return device_list(ids);
}

AudioObjectID host_find(const char *name) {
    AudioObjectID ids[8], found = 0;
    for (UInt32 i = 0, n = device_list(ids); i < n; i++) {
        CFStringRef text = NULL, want = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
        UInt32 size;
        if (host_get(ids[i], kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, 8, &size, &text) == noErr) {
            if (CFEqual(text, want)) found = ids[i];
            CFRelease(text);
        }
        CFRelease(want);
    }
    return found;
}
