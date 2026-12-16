#include "relay.h"

#include <mach/mach_time.h>
#include <math.h>
#include <string.h>

#define FADE_SECONDS 0.010 // long enough to hide volume steps, short enough to feel instant
#define MAX_JUMP_SECONDS 0.001

void dv_relay_init(dv_relay *r) { *r = (dv_relay){.lock = OS_UNFAIR_LOCK_INIT}; }

void dv_relay_begin(dv_relay *r, dv_shm *shm, double rate, uint32_t max_frames) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    const double ticks = 1e9 * tb.denom / tb.numer;

    os_unfair_lock_lock(&r->lock);
    r->shm = shm;
    r->max_frames = max_frames;
    // Epochs only ever grow, also across helper restarts: the plug-in owns the memory.
    r->epoch = atomic_load_explicit(&shm->c_epoch, memory_order_relaxed);
    r->locked_on = false;
    r->nominal_tpf = ticks / rate;
    r->max_jump = ticks * MAX_JUMP_SECONDS;
    dv_fader_init(&r->fader, dv_gain_get(shm), (uint32_t)(rate * FADE_SECONDS));
    os_unfair_lock_unlock(&r->lock);
}

void dv_relay_end(dv_relay *r) {
    os_unfair_lock_lock(&r->lock);
    r->shm = NULL;
    os_unfair_lock_unlock(&r->lock);
}

static void render_locked(dv_relay *r, const AudioTimeStamp *now, const AudioTimeStamp *when, float *out,
                          uint32_t frames) {
    const double scalar = (now->mFlags & kAudioTimeStampRateScalarValid) ? now->mRateScalar : 1.0;
    const double tpf = r->nominal_tpf * scalar;

    if (r->locked_on) {
        double frame = now->mSampleTime - r->base;
        double error = (double)(int64_t)(now->mHostTime - r->last_host) - (frame - r->last_frame) * tpf;
        if (fabs(error) > r->max_jump) r->locked_on = false; // sleep, USB reset, rate glitch
    }
    if (!r->locked_on) {
        r->epoch++;
        r->base = floor(now->mSampleTime);
        r->locked_on = true;
    }
    r->last_frame = now->mSampleTime - r->base;
    r->last_host = now->mHostTime;
    dv_clock_publish(r->shm, (dv_clock){r->epoch, now->mHostTime, r->last_frame, tpf});

    const double first = when->mSampleTime - r->base;
    // `when` is never before `now`; treat a nonsensical time stamp as "no data".
    const uint64_t epoch = first >= 0 ? r->epoch : 0;
    const uint64_t frame = epoch ? (uint64_t)llround(first) : 0;
    // Silence before the first block is expected, silence after it is a late block.
    const bool streaming = atomic_load_explicit(&r->shm->w_epoch, memory_order_acquire) == r->epoch &&
                           atomic_load_explicit(&r->shm->w_start, memory_order_relaxed) <= frame;
    const uint32_t got = dv_ring_read(r->shm, epoch, frame, &r->fader, out, frames);

    atomic_fetch_add_explicit(&r->shm->s_cycles, 1, memory_order_relaxed);
    if (streaming && got < frames)
        atomic_fetch_add_explicit(&r->shm->s_missed_frames, frames - got, memory_order_relaxed);
}

void dv_relay_render(dv_relay *r, const AudioTimeStamp *now, const AudioTimeStamp *when, float *out,
                      uint32_t frames) {
    if (os_unfair_lock_trylock(&r->lock)) {
        const bool active = r->shm != NULL && frames <= r->max_frames;
        if (active) render_locked(r, now, when, out, frames);
        os_unfair_lock_unlock(&r->lock);
        if (active) return;
    }
    memset(out, 0, frames * DV_CHANNELS * sizeof(float));
}
