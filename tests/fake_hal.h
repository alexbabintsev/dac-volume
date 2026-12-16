// Stands in for the Core Audio client API, with scriptable USB DACs.
#pragma once
#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>
#include <stdbool.h>

#define DACS 12

typedef struct {
    _Atomic bool plugged;
    AudioObjectID id; // changes on every replug, as in real life
    const char *name, *model, *uid; // NULL = property missing
    UInt32 transport;
    _Atomic double rate;
    _Atomic UInt32 buffer, min_buffer, max_buffer, safety, latency, stream_latency;
    UInt32 streams;
    AudioStreamBasicDescription format;
    UInt32 rate_count;
    AudioValueRange rates[32];
    _Atomic int volume_element; // -1 = no volume control
    bool volume_read_only;
    _Atomic UInt32 fail_get; // selector that fails
    _Atomic bool fail_create, fail_start, fail_set_rate, short_reads;
    // observed
    _Atomic bool created, started;
    _Atomic bool taken; // started, but another app has exclusive access
    _Atomic int starts, stops;
    AudioDeviceIOProc proc;
    void *ctx;
} fake_dac;

extern fake_dac dacs[DACS]; // [0] looks like an SMSL SU-1
#define dac dacs[0]
extern _Atomic bool hal_fail_list;
extern _Atomic bool hal_sleep_allowed;
extern _Atomic int hal_listeners;
extern _Atomic int hal_virtual_queries; // questions about our own virtual device

void hal_reset(void);
void hal_notify(AudioObjectID id, AudioObjectPropertySelector sel); // runs listeners on their queue, waits
void hal_plug(int index);
void hal_unplug(int index);
void hal_render(int index, double now_sample, uint64_t now_host, double scalar, double out_sample, float *out,
                UInt32 frames);
