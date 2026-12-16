// Stands in for Core Audio's driver host.
#pragma once
#include <CoreAudio/AudioServerPlugIn.h>
#include <stdatomic.h>

void *DACVolumeFactory(CFAllocatorRef allocator, CFUUIDRef type);

extern AudioServerPlugInHostInterface fake_host;
extern _Atomic int host_list_changes, host_volume_changes, host_mute_changes, host_config_requests, host_writes;
extern _Atomic bool host_defer_config;   // keep the request until the test performs it
extern bool host_storage_fails;
extern CFPropertyListRef host_storage;   // owned by the fake
extern AudioServerPlugInDriverRef host_driver;

AudioServerPlugInDriverRef host_load(void); // factory + Initialize

// Property helpers, global scope unless stated.
OSStatus host_get(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 cap,
                  UInt32 *size, void *out);
OSStatus host_set(AudioObjectID id, AudioObjectPropertySelector sel, UInt32 size, const void *data);
UInt32 host_u32(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope);
double host_f64(AudioObjectID id, AudioObjectPropertySelector sel);
float host_f32(AudioObjectID id, AudioObjectPropertySelector sel);
UInt32 host_device_count(void);
AudioObjectID host_find(const char *name); // 0 = no such device
