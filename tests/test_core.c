// Volume curve, gain kernels, ring buffer, clock and message encoding.
#include <pthread.h>

#include "su1_dsp.h"
#include "su1_proto.h"
#include "su1_shm.h"
#include "su1_volume.h"
#include "test.h"

static su1_shm *shm;
static float in[8192 * 2], out[8192 * 2];

static void fresh(float gain) {
    if (!shm) shm = aligned_alloc(SU1_PAGE, sizeof *shm);
    su1_shm_init(shm);
    su1_gain_set(shm, gain);
    for (int i = 0; i < 8192 * 2; i++) in[i] = (float)(i + 1) / 16384.0f, out[i] = 99.0f;
}

static void volume_curve(void) {
    CHECK(su1_scalar_to_db(1) == 0 && !signbit(su1_scalar_to_db(1)));
    CHECK(su1_scalar_to_db(0) == SU1_DB_MIN);
    CHECK(su1_db_to_scalar(0) == 1 && su1_db_to_scalar(SU1_DB_MIN) == 0);
    CHECK(su1_scalar_to_gain(0) == 0 && su1_scalar_to_gain(1) == 1);
    float last_db = -1000, last_gain = -1;
    for (int i = 0; i <= 1000; i++) {
        float s = (float)i / 1000, db = su1_scalar_to_db(s), gain = su1_scalar_to_gain(s);
        CHECK(db > last_db && gain > last_gain);
        CHECK_NEAR(su1_db_to_scalar(db), s, 1e-5);
        last_db = db, last_gain = gain;
    }
    // Every press of a volume key (1/16) must be audible but never a leap.
    for (int i = 2; i <= 16; i++) {
        float step = su1_scalar_to_db((float)i / 16) - su1_scalar_to_db((float)(i - 1) / 16);
        CHECK(step >= 0.99f && step <= 6.01f);
    }
}

static void volume_rejects_bad_input(void) {
    CHECK(su1_scalar_to_db(-1) == SU1_DB_MIN && su1_scalar_to_db(2) == 0 && su1_scalar_to_db(NAN) == SU1_DB_MIN);
    CHECK(su1_db_to_scalar(-500) == 0 && su1_db_to_scalar(20) == 1 && su1_db_to_scalar(NAN) == 0);
    CHECK(su1_scalar_to_gain(-1) == 0 && su1_scalar_to_gain(NAN) == 0 && su1_scalar_to_gain(7) == 1);
}

static void kernels_match_reference(void) {
    fresh(1);
    for (uint32_t n = 0; n <= 130; n++) { // every vector tail length
        memset(out, 0x7f, sizeof out);
        float guard = out[n * 2];
        su1_dsp_scale(out, in, n, 0.37f);
        for (uint32_t i = 0; i < n * 2; i++) CHECK(out[i] == in[i] * 0.37f);
        CHECK(!memcmp(&guard, &out[n * 2], 4));
        su1_dsp_ramp(out, in, n, 0.2f, 0.001f);
        for (uint32_t i = 0; i < n * 2; i++) CHECK_NEAR(out[i], in[i] * (0.2 + 0.001 * (i / 2 + 1)), 1e-6);
        CHECK(!memcmp(&guard, &out[n * 2], 4));
    }
}

static void shm_validation(void) {
    fresh(1);
    CHECK(su1_shm_valid(shm, sizeof *shm));
    CHECK(!su1_shm_valid(NULL, sizeof *shm) && !su1_shm_valid(shm, sizeof *shm - 1));
    shm->version++;
    CHECK(!su1_shm_valid(shm, sizeof *shm));
    shm->version--, shm->magic++;
    CHECK(!su1_shm_valid(shm, sizeof *shm));
}

static void gain_never_amplifies(void) {
    fresh(0);
    CHECK(su1_gain_get(shm) == 0);
    const float bad[][2] = {{2, 1}, {INFINITY, 1}, {-1, 0}, {-INFINITY, 0}, {NAN, 0}, {0.5f, 0.5f}};
    for (int i = 0; i < 6; i++) {
        su1_gain_set(shm, bad[i][0]);
        CHECK(su1_gain_get(shm) == bad[i][1]);
    }
}

static void unity_is_bit_exact(void) {
    fresh(1);
    for (int i = 0; i < 512; i++) { uint32_t u = (uint32_t)rand() & 0xbf7fffffu; memcpy(&in[i], &u, 4); }
    su1_fader f;
    su1_fader_init(&f, 1, 441);
    su1_ring_write(shm, 1, 1000, in, 256);
    CHECK(su1_ring_read(shm, 1, 1000, &f, out, 256) == 256);
    CHECK(!memcmp(in, out, 256 * 8));
}

static void zero_gain_is_silence(void) {
    fresh(0);
    su1_fader f;
    su1_fader_init(&f, 0, 441);
    su1_ring_write(shm, 1, 0, in, 64);
    CHECK(su1_ring_read(shm, 1, 0, &f, out, 64) == 64);
    for (int i = 0; i < 128; i++) CHECK(out[i] == 0);
}

static void ring_wraps(void) {
    fresh(0.5f);
    su1_fader f;
    su1_fader_init(&f, 0.5f, 441);
    uint64_t at = 5ull * SU1_RING_FRAMES - 30;
    su1_ring_write(shm, 1, at, in, 100);
    CHECK(su1_ring_read(shm, 1, at, &f, out, 100) == 100);
    for (int i = 0; i < 200; i++) CHECK(out[i] == in[i] * 0.5f);
}

static void only_written_frames_are_heard(void) {
    fresh(1);
    su1_fader f;
    su1_fader_init(&f, 1, 441);
    su1_ring_write(shm, 1, 1000, in, 100);
    CHECK(su1_ring_read(shm, 1, 990, &f, out, 120) == 100); // silence on both sides
    for (int i = 0; i < 20; i++) CHECK(out[i] == 0);
    CHECK(!memcmp(out + 20, in, 100 * 8));
    for (int i = 220; i < 240; i++) CHECK(out[i] == 0);
    CHECK(su1_ring_read(shm, 1, 2000, &f, out, 10) == 0 && out[0] == 0); // too late
    CHECK(su1_ring_read(shm, 1, 100, &f, out, 10) == 0 && out[0] == 0);  // too early
    CHECK(su1_ring_read(shm, 2, 1000, &f, out, 10) == 0);                // other timeline
    CHECK(su1_ring_read(shm, 0, 1000, &f, out, 10) == 0);                // no timeline
}

static void old_laps_are_not_replayed(void) {
    fresh(1);
    su1_fader f;
    su1_fader_init(&f, 1, 441);
    uint64_t at = 0;
    for (; at < 3 * SU1_RING_FRAMES; at += 4096) su1_ring_write(shm, 1, at, in, 4096);
    CHECK(su1_ring_read(shm, 1, at - SU1_RING_FRAMES - 64, &f, out, 64) == 0 && out[0] == 0);
    CHECK(su1_ring_read(shm, 1, at - SU1_RING_FRAMES, &f, out, 64) == 64);
    CHECK(su1_ring_read(shm, 1, at, &f, out, 64) == 0); // writer stopped: silence, no loop
}

static void gaps_overlaps_and_jumps(void) {
    fresh(1);
    su1_fader f;
    su1_fader_init(&f, 1, 441);
    uint64_t near_end = SU1_RING_FRAMES - 20;
    su1_ring_write(shm, 1, near_end - 10, in, 10);
    su1_ring_write(shm, 1, near_end + 50, in, 10); // gap across the wrap is zero-filled
    CHECK(su1_ring_read(shm, 1, near_end, &f, out, 60) == 60);
    for (int i = 0; i < 100; i++) CHECK(out[i] == 0);
    CHECK(!memcmp(out + 100, in, 10 * 8));

    su1_ring_write(shm, 1, near_end + 55, in + 20, 2); // rewrite inside the valid range
    CHECK(su1_ring_read(shm, 1, near_end + 50, &f, out, 10) == 10);
    CHECK(out[10] == in[20] && out[14] == in[14]);

    su1_ring_write(shm, 1, near_end + 10 * SU1_RING_FRAMES, in, 10); // far forward: restart
    CHECK(su1_ring_read(shm, 1, near_end + 50, &f, out, 10) == 0);
    CHECK(su1_ring_read(shm, 1, near_end + 10 * SU1_RING_FRAMES, &f, out, 10) == 10);

    su1_ring_write(shm, 1, 5, in, 10); // far back: restart
    CHECK(su1_ring_read(shm, 1, 5, &f, out, 10) == 10);
    for (int i = 0; i < 4; i++) su1_ring_write(shm, 1, 15 + 8192 * (uint64_t)i, in, 8192);
    su1_ring_write(shm, 1, 100, in, 10); // back by more than half a ring, yet after start
    CHECK(atomic_load(&shm->w_end) == 110);

    su1_ring_write(shm, 0, 5, in, 10); // ignored
    su1_ring_write(shm, 1, 5, in, 0);
    su1_ring_write(shm, 1, 5, in, SU1_RING_FRAMES);
    CHECK(atomic_load(&shm->w_end) == 110);

    su1_ring_write(shm, 7, 100, in, 10); // new timeline
    CHECK(su1_ring_read(shm, 1, 100, &f, out, 10) == 0 && su1_ring_read(shm, 7, 100, &f, out, 10) == 10);
}

static void short_gap_is_silent(void) {
    fresh(1);
    for (int i = 0; i < 200; i++) shm->ring[i] = 42; // junk from an earlier lap
    su1_fader f;
    su1_fader_init(&f, 1, 441);
    su1_ring_write(shm, 1, 0, in, 10);
    su1_ring_write(shm, 1, 30, in, 10);
    CHECK(su1_ring_read(shm, 1, 10, &f, out, 20) == 20);
    for (int i = 0; i < 40; i++) CHECK(out[i] == 0);
}

static void volume_change_has_no_steps(void) {
    fresh(0);
    for (int i = 0; i < 8192 * 2; i++) in[i] = 1;
    su1_fader f;
    su1_fader_init(&f, 0, 441);
    su1_ring_write(shm, 1, 0, in, 4096);
    su1_gain_set(shm, 1);
    for (uint32_t at = 0; at < 4096; at += 64) su1_ring_read(shm, 1, at, &f, out + at * 2, 64);
    float last = 0;
    for (int i = 0; i < 4096; i++) {
        CHECK(out[2 * i] == out[2 * i + 1]);
        CHECK(out[2 * i] >= last - 1e-6f && out[2 * i] - last < 1.5f / 441);
        last = out[2 * i];
    }
    CHECK(out[2 * 441] == 1 && f.gain == 1 && f.left == 0); // lands exactly on target
    // A fade keeps time through silence as well.
    su1_gain_set(shm, 0);
    CHECK(su1_ring_read(shm, 1, 9000, &f, out, 441) == 0 && f.gain == 0);
    su1_fader_init(&f, 1, 0);
    CHECK(f.ramp == 1);
}

static void clock_roundtrip(void) {
    fresh(1);
    su1_clock c;
    CHECK(su1_clock_read(shm, &c) && c.epoch == 0);
    su1_clock_publish(shm, (su1_clock){3, 123456789, 1000.25, 544.2});
    CHECK(su1_clock_read(shm, &c) && c.epoch == 3 && c.host == 123456789 && c.frame == 1000.25 && c.tpf == 544.2);
    atomic_fetch_add(&shm->c_seq, 1); // writer died in the middle
    CHECK(!su1_clock_read(shm, &c));
    su1_clock_publish(shm, (su1_clock){4, 1, 2, 3}); // the next writer repairs it
    CHECK(su1_clock_read(shm, &c) && c.epoch == 4);
}

static atomic_bool done;
static void *clock_writer(void *arg) {
    (void)arg;
    for (uint64_t i = 1; i < 400000; i++) su1_clock_publish(shm, (su1_clock){i, i * 3, (double)i * 5, (double)i * 7});
    atomic_store(&done, true);
    return NULL;
}
static void clock_is_never_torn(void) {
    fresh(1);
    pthread_t t;
    pthread_create(&t, NULL, clock_writer, NULL);
    uint64_t last = 0;
    while (!atomic_load(&done)) {
        su1_clock c;
        if (!su1_clock_read(shm, &c)) continue;
        CHECK(c.host == c.epoch * 3 && c.frame == (double)c.epoch * 5 && c.tpf == (double)c.epoch * 7);
        CHECK(c.epoch >= last);
        last = c.epoch;
    }
    pthread_join(t, NULL);
}

// Writer keeps switching timelines while the reader runs. Values encode their
// timeline, so a stale block would be noticed.
__attribute__((unused)) static void *epoch_writer(void *arg) {
    (void)arg;
    float block[128];
    for (uint64_t e = 1; e < 60000; e++) {
        for (int i = 0; i < 128; i++) block[i] = (float)e;
        su1_ring_write(shm, e, 1000 + e * 64 * 100, block, 64);
    }
    atomic_store(&done, true);
    return NULL;
}
__attribute__((unused)) static void restart_during_read_is_safe(void) {
    fresh(1);
    atomic_store(&done, false);
    su1_fader f;
    su1_fader_init(&f, 1, 441);
    pthread_t t;
    pthread_create(&t, NULL, epoch_writer, NULL);
    while (!atomic_load(&done)) {
        uint64_t e = atomic_load(&shm->w_epoch);
        if (!e || !su1_ring_read(shm, e, 1000 + e * 64 * 100, &f, out, 64)) continue;
        for (int i = 0; i < 128; i++) CHECK(out[i] == (float)e);
    }
    pthread_join(t, NULL);
}

static void info_roundtrip(void) {
    su1_info a = {.present = true, .latency = 13, .safety = 109, .rate = 44100, .rate_count = 2, .rates = {44100, 48000}};
    su1_info b;
    xpc_object_t msg = su1_info_encode(&a);
    CHECK(xpc_dictionary_get_uint64(msg, "op") == SU1_OP_INFO);
    CHECK(su1_info_decode(msg, &b) && su1_info_equal(&a, &b));
    xpc_release(msg);

    su1_info absent = {0};
    msg = su1_info_encode(&absent);
    CHECK(su1_info_decode(msg, &b) && su1_info_equal(&absent, &b));
    xpc_release(msg);

    su1_info c;
    c = a, c.present = false; CHECK(!su1_info_equal(&a, &c));
    c = a, c.latency++; CHECK(!su1_info_equal(&a, &c));
    c = a, c.safety++; CHECK(!su1_info_equal(&a, &c));
    c = a, c.rate = 48000; CHECK(!su1_info_equal(&a, &c));
    c = a, c.rate_count--; CHECK(!su1_info_equal(&a, &c));
    c = a, c.rates[1]++; CHECK(!su1_info_equal(&a, &c));
}

static void malformed_info_is_rejected(void) {
    su1_info good = {.present = true, .rate = 44100, .rate_count = 1, .rates = {44100}}, b;
    double many[SU1_MAX_RATES + 1] = {0};
    xpc_object_t msg = su1_info_encode(&good);
    xpc_dictionary_set_data(msg, "rates", many, sizeof many); CHECK(!su1_info_decode(msg, &b));
    xpc_dictionary_set_data(msg, "rates", many, 5); CHECK(!su1_info_decode(msg, &b));
    xpc_dictionary_set_data(msg, "rates", many, 0); CHECK(!su1_info_decode(msg, &b));
    xpc_release(msg);
    msg = su1_info_encode(&good);
    xpc_dictionary_set_double(msg, "rate", NAN); CHECK(!su1_info_decode(msg, &b));
    xpc_dictionary_set_double(msg, "rate", -1); CHECK(!su1_info_decode(msg, &b));
    xpc_release(msg);
}

int main(void) {
    RUN(volume_curve);
    RUN(volume_rejects_bad_input);
    RUN(kernels_match_reference);
    RUN(shm_validation);
    RUN(gain_never_amplifies);
    RUN(unity_is_bit_exact);
    RUN(zero_gain_is_silence);
    RUN(ring_wraps);
    RUN(only_written_frames_are_heard);
    RUN(old_laps_are_not_replayed);
    RUN(gaps_overlaps_and_jumps);
    RUN(short_gap_is_silent);
    RUN(volume_change_has_no_steps);
    RUN(clock_roundtrip);
    RUN(clock_is_never_torn);
#if !__has_feature(thread_sanitizer) // samples are raced on purpose and then discarded, as in any seqlock
    RUN(restart_during_read_is_safe);
#endif
    RUN(info_roundtrip);
    RUN(malformed_info_is_rejected);
    return 0;
}
