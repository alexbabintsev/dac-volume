// Moves audio from shared memory to the DAC's buffer and publishes its clock.
#pragma once

#include <CoreAudio/CoreAudioTypes.h>
#include <os/lock.h>

#include "dv_shm.h"

typedef struct {
    os_unfair_lock lock; // the render side only ever tries it
    dv_shm *shm;        // NULL = render silence
    uint32_t max_frames; // per block; see below
    uint64_t epoch;
    double base;        // DAC sample time of frame 0 on the shared timeline
    double nominal_tpf; // mach ticks per frame at the nominal rate
    double max_jump;    // ticks; a larger clock error starts a new timeline
    double last_frame;
    uint64_t last_host;
    bool locked_on; // base and last_* are valid
    dv_fader fader;
} dv_relay;

void dv_relay_init(dv_relay *r);
// Stays silent, without a clock, as long as blocks are larger than max_frames:
// they are fetched earlier than the plug-in has been told to deliver.
void dv_relay_begin(dv_relay *r, dv_shm *shm, double rate, uint32_t max_frames);
void dv_relay_end(dv_relay *r); // after it returns, shm is no longer touched
void dv_relay_render(dv_relay *r, const AudioTimeStamp *now, const AudioTimeStamp *when, float *out,
                      uint32_t frames);
