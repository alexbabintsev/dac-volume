// Stands in for the Core Audio client API, with one scriptable SU-1.
#pragma once
#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>
#include <stdbool.h>

typedef struct {
    bool plugged;
    AudioObjectID id; // changes on every replug, as in real life
    _Atomic double rate;
    _Atomic UInt32 buffer, min_buffer, safety, latency, stream_latency;
    UInt32 streams;
    AudioStreamBasicDescription format;
    UInt32 rate_count;
    double rates[32];
    _Atomic UInt32 fail_get; // selector that fails
    _Atomic bool fail_list, fail_create, fail_start, fail_set_rate, no_model, short_reads;
    // observed
    _Atomic bool created, started;
    _Atomic int starts, stops, listeners;
    AudioDeviceIOProc proc;
    void *ctx;
} fake_dac;

extern fake_dac dac;

void dac_reset(void);
void hal_notify(AudioObjectID id, AudioObjectPropertySelector sel); // runs listeners on their queue, waits
void dac_plug(void);
void dac_unplug(void);
void dac_render(double now_sample, uint64_t now_host, double scalar, double out_sample, float *out, UInt32 frames);
