#include "su1_shm.h"

#include <string.h>

#include "su1_dsp.h"

#define MASK (SU1_RING_FRAMES - 1u)
#define CH SU1_CHANNELS
#define FRAME_BYTES (CH * sizeof(float))

static inline uint64_t load(_Atomic uint64_t *p) { return atomic_load_explicit(p, memory_order_acquire); }
static inline void store(_Atomic uint64_t *p, uint64_t v) { atomic_store_explicit(p, v, memory_order_release); }
static inline uint64_t d2u(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static inline double u2d(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }

void su1_shm_init(su1_shm *shm) {
    memset(shm, 0, sizeof *shm);
    shm->magic = SU1_SHM_MAGIC;
    shm->version = SU1_SHM_VERSION;
}

bool su1_shm_valid(const su1_shm *shm, size_t size) {
    return shm && size >= sizeof *shm && shm->magic == SU1_SHM_MAGIC && shm->version == SU1_SHM_VERSION;
}

void su1_gain_set(su1_shm *shm, float gain) {
    uint32_t u;
    memcpy(&u, &gain, 4);
    atomic_store_explicit(&shm->gain, u, memory_order_relaxed);
}

float su1_gain_get(su1_shm *shm) {
    uint32_t u = atomic_load_explicit(&shm->gain, memory_order_relaxed);
    float g;
    memcpy(&g, &u, 4);
    // Never amplify, whatever is in shared memory. Also maps NaN to silence.
    return g >= 0.0f ? (g <= 1.0f ? g : 1.0f) : 0.0f;
}

// Seqlock. Fields use release stores / acquire loads: a reader that sees any
// new field is then guaranteed to see the odd sequence number that preceded it.
void su1_clock_publish(su1_shm *shm, su1_clock c) {
    uint64_t seq = atomic_load_explicit(&shm->c_seq, memory_order_relaxed) | 1u;
    atomic_store_explicit(&shm->c_seq, seq, memory_order_relaxed);
    store(&shm->c_epoch, c.epoch);
    store(&shm->c_host, c.host);
    store(&shm->c_frame, d2u(c.frame));
    store(&shm->c_tpf, d2u(c.tpf));
    store(&shm->c_seq, seq + 1);
}

bool su1_clock_read(su1_shm *shm, su1_clock *out) {
    for (int i = 0; i < 64; i++) {
        uint64_t seq = load(&shm->c_seq);
        su1_clock c = {load(&shm->c_epoch), load(&shm->c_host), u2d(load(&shm->c_frame)), u2d(load(&shm->c_tpf))};
        if (!(seq & 1) && seq == atomic_load_explicit(&shm->c_seq, memory_order_relaxed)) {
            *out = c;
            return true;
        }
    }
    return false;
}

void su1_fader_init(su1_fader *f, float gain, uint32_t ramp_frames) {
    *f = (su1_fader){.gain = gain, .target = gain, .ramp = ramp_frames ? ramp_frames : 1};
}

static void ring_zero(su1_shm *shm, uint64_t frame, uint32_t frames) {
    uint32_t at = (uint32_t)frame & MASK, first = SU1_RING_FRAMES - at;
    if (first > frames) first = frames;
    memset(shm->ring + at * CH, 0, first * FRAME_BYTES);
    memset(shm->ring, 0, (frames - first) * FRAME_BYTES);
}

void su1_ring_write(su1_shm *shm, uint64_t epoch, uint64_t frame, const float *src, uint32_t frames) {
    if (epoch == 0 || frames == 0 || frames > SU1_RING_FRAMES / 2) return;

    uint64_t start = atomic_load_explicit(&shm->w_start, memory_order_relaxed);
    uint64_t end = atomic_load_explicit(&shm->w_end, memory_order_relaxed);
    bool reset = atomic_load_explicit(&shm->w_epoch, memory_order_relaxed) != epoch || frame < start ||
                 frame + SU1_RING_FRAMES / 2 < end || frame > end + SU1_RING_FRAMES / 2;

    if (reset) {
        store(&shm->w_epoch, 0); // readers see silence until the new range is in place
        store(&shm->w_start, frame);
        end = frame;
    } else if (frame > end) {
        ring_zero(shm, end, (uint32_t)(frame - end)); // the host skipped a cycle
    }

    uint32_t at = (uint32_t)frame & MASK, first = SU1_RING_FRAMES - at;
    if (first > frames) first = frames;
    memcpy(shm->ring + at * CH, src, first * FRAME_BYTES);
    memcpy(shm->ring, src + first * CH, (frames - first) * FRAME_BYTES);

    if (reset || frame + frames > end) store(&shm->w_end, frame + frames);
    if (reset) store(&shm->w_epoch, epoch);
}

static void fade_advance(su1_fader *f, uint32_t frames) {
    if (frames >= f->left) {
        f->left = 0;
        f->gain = f->target;
    } else {
        f->left -= frames;
        f->gain += f->step * (float)frames;
    }
}

// Copies src to dst applying the fader. src == NULL means silence.
static void fade_copy(su1_fader *f, const float *src, float *dst, uint32_t frames) {
    while (frames) {
        uint32_t n = f->left && f->left < frames ? f->left : frames;
        if (!src)
            memset(dst, 0, n * FRAME_BYTES);
        else if (f->left)
            su1_dsp_ramp(dst, src, n, f->gain, f->step);
        else if (f->gain == 1.0f)
            memcpy(dst, src, n * FRAME_BYTES); // 100%: bit-exact
        else if (f->gain == 0.0f)
            memset(dst, 0, n * FRAME_BYTES);
        else
            su1_dsp_scale(dst, src, n, f->gain);
        if (f->left) fade_advance(f, n);
        if (src) src += n * CH;
        dst += n * CH;
        frames -= n;
    }
}

uint32_t su1_ring_read(su1_shm *shm, uint64_t epoch, uint64_t frame, su1_fader *f, float *dst, uint32_t frames) {
    float target = su1_gain_get(shm);
    if (target != f->target) {
        f->target = target;
        f->left = f->ramp;
        f->step = (target - f->gain) / (float)f->ramp;
    }

    // Intersect the request with what has been written.
    uint64_t lo = frame, hi = frame;
    if (epoch && load(&shm->w_epoch) == epoch) {
        uint64_t end = load(&shm->w_end), start = load(&shm->w_start);
        if (end > SU1_RING_FRAMES && start < end - SU1_RING_FRAMES) start = end - SU1_RING_FRAMES;
        lo = frame > start ? frame : start;
        hi = frame + frames < end ? frame + frames : end;
        if (lo >= hi) lo = hi = frame;
    }

    uint32_t head = (uint32_t)(lo - frame), body = (uint32_t)(hi - lo);
    uint32_t at = (uint32_t)lo & MASK, first = SU1_RING_FRAMES - at;
    if (first > body) first = body;

    fade_copy(f, NULL, dst, head);
    fade_copy(f, shm->ring + at * CH, dst + head * CH, first);
    fade_copy(f, shm->ring, dst + (head + first) * CH, body - first);
    fade_copy(f, NULL, dst + (head + body) * CH, frames - head - body);

    // The writer restarted underneath us: drop the block rather than play junk.
    if (body && load(&shm->w_epoch) != epoch) {
        memset(dst, 0, frames * FRAME_BYTES);
        return 0;
    }
    return body;
}
