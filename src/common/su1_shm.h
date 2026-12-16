// Shared memory between the HAL plug-in (writer) and the helper (reader).
//
// The ring is addressed by absolute frame number on the DAC's own timeline, so
// there are no read/write cursors to drift apart: frame N written by the
// plug-in is frame N played by the DAC. No resampling, no FIFO to tune.
#pragma once

#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SU1_SHM_MAGIC 0x53553156u // 'SU1V'
#define SU1_SHM_VERSION 1u
#define SU1_CHANNELS 2u
#define SU1_RING_FRAMES 32768u // power of two
#define SU1_CACHE_LINE 128     // Apple silicon
#define SU1_PAGE 16384

typedef struct {
    uint64_t epoch; // changes whenever the timeline restarts; 0 = no clock
    uint64_t host;  // mach time at `frame`
    double frame;   // position on the DAC timeline
    double tpf;     // mach ticks per frame, measured
} su1_clock;

typedef struct {
    uint32_t magic;
    uint32_t version;

    // Plug-in -> helper: linear gain (float bits). Zero-filled memory = silence.
    alignas(SU1_CACHE_LINE) _Atomic uint32_t gain;

    // Plug-in -> helper: frames [w_start, w_end) of timeline w_epoch are valid.
    alignas(SU1_CACHE_LINE) _Atomic uint64_t w_epoch;
    _Atomic uint64_t w_start;
    _Atomic uint64_t w_end;

    // Helper -> plug-in: DAC clock, protected by a seqlock.
    alignas(SU1_CACHE_LINE) _Atomic uint64_t c_seq;
    _Atomic uint64_t c_epoch;
    _Atomic uint64_t c_host;
    _Atomic uint64_t c_frame;
    _Atomic uint64_t c_tpf;

    // Helper statistics.
    alignas(SU1_CACHE_LINE) _Atomic uint64_t s_cycles;
    _Atomic uint64_t s_missed_frames;

    alignas(SU1_PAGE) float ring[SU1_RING_FRAMES * SU1_CHANNELS];
} su1_shm;

_Static_assert((SU1_RING_FRAMES & (SU1_RING_FRAMES - 1)) == 0, "ring must be a power of two");
_Static_assert(sizeof(su1_shm) % SU1_PAGE == 0, "shm must be whole pages");
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "64-bit atomics must be lock-free");

// Smooths gain changes. One per reader.
typedef struct {
    float gain;
    float target;
    float step;
    uint32_t left; // frames until target is reached
    uint32_t ramp; // ramp length in frames
} su1_fader;

void su1_shm_init(su1_shm *shm);
bool su1_shm_valid(const su1_shm *shm, size_t size);

void su1_gain_set(su1_shm *shm, float gain);
float su1_gain_get(su1_shm *shm);

void su1_clock_publish(su1_shm *shm, su1_clock c);
bool su1_clock_read(su1_shm *shm, su1_clock *out); // false if torn (writer busy)

void su1_fader_init(su1_fader *f, float gain, uint32_t ramp_frames);

// Real-time safe. Writes frames at `frame` on timeline `epoch`.
void su1_ring_write(su1_shm *shm, uint64_t epoch, uint64_t frame, const float *src, uint32_t frames);

// Real-time safe. Always fills dst; anything not written in time is silence.
// Returns the number of frames that had valid audio.
uint32_t su1_ring_read(su1_shm *shm, uint64_t epoch, uint64_t frame, su1_fader *f, float *dst, uint32_t frames);
