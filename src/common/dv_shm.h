// Shared memory between the HAL plug-in (writer) and the helper (reader).
// There is one dv_shm per DAC.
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

#define DV_SHM_MAGIC 0x44564F4Cu // 'DVOL'
#define DV_SHM_VERSION 1u
#define DV_CHANNELS 2u
#define DV_RING_FRAMES 32768u // power of two
#define DV_CACHE_LINE 128     // Apple silicon
#define DV_PAGE 16384

typedef struct {
    uint64_t epoch; // changes whenever the timeline restarts; 0 = no clock
    uint64_t host;  // mach time at `frame`
    double frame;   // position on the DAC timeline
    double tpf;     // mach ticks per frame, measured
} dv_clock;

typedef struct {
    uint32_t magic;
    uint32_t version;

    // Plug-in -> helper: linear gain (float bits). Zero-filled memory = silence.
    alignas(DV_CACHE_LINE) _Atomic uint32_t gain;

    // Plug-in -> helper: frames [w_start, w_end) of timeline w_epoch are valid.
    alignas(DV_CACHE_LINE) _Atomic uint64_t w_epoch;
    _Atomic uint64_t w_start;
    _Atomic uint64_t w_end;

    // Helper -> plug-in: DAC clock, protected by a seqlock.
    alignas(DV_CACHE_LINE) _Atomic uint64_t c_seq;
    _Atomic uint64_t c_epoch;
    _Atomic uint64_t c_host;
    _Atomic uint64_t c_frame;
    _Atomic uint64_t c_tpf;

    // Helper statistics.
    alignas(DV_CACHE_LINE) _Atomic uint64_t s_cycles;
    _Atomic uint64_t s_missed_frames;

    alignas(DV_PAGE) float ring[DV_RING_FRAMES * DV_CHANNELS];
} dv_shm;

_Static_assert((DV_RING_FRAMES & (DV_RING_FRAMES - 1)) == 0, "ring must be a power of two");
_Static_assert(sizeof(dv_shm) % DV_PAGE == 0, "shm must be whole pages");
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "64-bit atomics must be lock-free");

// Smooths gain changes. One per reader.
typedef struct {
    float gain;
    float target;
    float step;
    uint32_t left; // frames until target is reached
    uint32_t ramp; // ramp length in frames
} dv_fader;

void dv_shm_init(dv_shm *shm);
bool dv_shm_valid(const dv_shm *shm, size_t size);

void dv_gain_set(dv_shm *shm, float gain);
float dv_gain_get(dv_shm *shm);

void dv_clock_publish(dv_shm *shm, dv_clock c);
bool dv_clock_read(dv_shm *shm, dv_clock *out); // false if torn (writer busy)

void dv_fader_init(dv_fader *f, float gain, uint32_t ramp_frames);

// Real-time safe. Writes frames at `frame` on timeline `epoch`.
void dv_ring_write(dv_shm *shm, uint64_t epoch, uint64_t frame, const float *src, uint32_t frames);

// Real-time safe. Always fills dst; anything not written in time is silence.
// Returns the number of frames that had valid audio.
uint32_t dv_ring_read(dv_shm *shm, uint64_t epoch, uint64_t frame, dv_fader *f, float *dst, uint32_t frames);
