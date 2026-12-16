// Moves audio from shared memory to the DAC's buffer and publishes its clock.
#pragma once

#include <CoreAudio/CoreAudioTypes.h>
#include <os/lock.h>

#include "su1_shm.h"

typedef struct {
    os_unfair_lock lock; // the render side only ever tries it
    su1_shm *shm;        // NULL = render silence
    uint64_t epoch;
    double base;        // DAC sample time of frame 0 on the shared timeline
    double nominal_tpf; // mach ticks per frame at the nominal rate
    double max_jump;    // ticks; a larger clock error starts a new timeline
    double last_frame;
    uint64_t last_host;
    bool locked_on; // base and last_* are valid
    su1_fader fader;
} su1_relay;

void su1_relay_init(su1_relay *r);
void su1_relay_begin(su1_relay *r, su1_shm *shm, double rate);
void su1_relay_end(su1_relay *r); // after it returns, shm is no longer touched
void su1_relay_render(su1_relay *r, const AudioTimeStamp *now, const AudioTimeStamp *when, float *out,
                      uint32_t frames);
