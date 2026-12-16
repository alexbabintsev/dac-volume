// Volume curve, gain kernels, ring buffer, clock and message encoding.
#include <pthread.h>

#include "dv_dsp.h"
#include "dv_proto.h"
#include "dv_shm.h"
#include "dv_volume.h"
#include "test.h"

static dv_shm *shm;
static float in[8192 * 2], out[8192 * 2];

static void fresh(float gain) {
    if (!shm) shm = aligned_alloc(DV_PAGE, sizeof *shm);
    dv_shm_init(shm);
    dv_gain_set(shm, gain);
    for (int i = 0; i < 8192 * 2; i++) in[i] = (float)(i + 1) / 16384.0f, out[i] = 99.0f;
}

static void volume_curve(void) {
    CHECK(dv_scalar_to_db(1) == 0 && !signbit(dv_scalar_to_db(1)));
    CHECK(dv_scalar_to_db(0) == DV_DB_MIN);
    CHECK(dv_db_to_scalar(0) == 1 && dv_db_to_scalar(DV_DB_MIN) == 0);
    CHECK(dv_scalar_to_gain(0) == 0 && dv_scalar_to_gain(1) == 1);
    float last_db = -1000, last_gain = -1;
    for (int i = 0; i <= 1000; i++) {
        float s = (float)i / 1000, db = dv_scalar_to_db(s), gain = dv_scalar_to_gain(s);
        CHECK(db > last_db && gain > last_gain);
        CHECK_NEAR(dv_db_to_scalar(db), s, 1e-5);
        last_db = db, last_gain = gain;
    }
    // Every press of a volume key (1/16) must be audible but never a leap.
    for (int i = 2; i <= 16; i++) {
        float step = dv_scalar_to_db((float)i / 16) - dv_scalar_to_db((float)(i - 1) / 16);
        CHECK(step >= 0.99f && step <= 6.01f);
    }
}

static void volume_rejects_bad_input(void) {
    CHECK(dv_scalar_to_db(-1) == DV_DB_MIN && dv_scalar_to_db(2) == 0 && dv_scalar_to_db(NAN) == DV_DB_MIN);
    CHECK(dv_db_to_scalar(-500) == 0 && dv_db_to_scalar(20) == 1 && dv_db_to_scalar(NAN) == 0);
    CHECK(dv_scalar_to_gain(-1) == 0 && dv_scalar_to_gain(NAN) == 0 && dv_scalar_to_gain(7) == 1);
}

static void kernels_match_reference(void) {
    fresh(1);
    for (uint32_t n = 0; n <= 130; n++) { // every vector tail length
        memset(out, 0x7f, sizeof out);
        float guard = out[n * 2];
        dv_dsp_scale(out, in, n, 0.37f);
        for (uint32_t i = 0; i < n * 2; i++) CHECK(out[i] == in[i] * 0.37f);
        CHECK(!memcmp(&guard, &out[n * 2], 4));
        dv_dsp_ramp(out, in, n, 0.2f, 0.001f);
        for (uint32_t i = 0; i < n * 2; i++) CHECK_NEAR(out[i], in[i] * (0.2 + 0.001 * (i / 2 + 1)), 1e-6);
        CHECK(!memcmp(&guard, &out[n * 2], 4));
    }
}

static void shm_validation(void) {
    fresh(1);
    CHECK(dv_shm_valid(shm, sizeof *shm));
    CHECK(!dv_shm_valid(NULL, sizeof *shm) && !dv_shm_valid(shm, sizeof *shm - 1));
    shm->version++;
    CHECK(!dv_shm_valid(shm, sizeof *shm));
    shm->version--, shm->magic++;
    CHECK(!dv_shm_valid(shm, sizeof *shm));
}

static void gain_never_amplifies(void) {
    fresh(0);
    CHECK(dv_gain_get(shm) == 0);
    const float bad[][2] = {{2, 1}, {INFINITY, 1}, {-1, 0}, {-INFINITY, 0}, {NAN, 0}, {0.5f, 0.5f}};
    for (int i = 0; i < 6; i++) {
        dv_gain_set(shm, bad[i][0]);
        CHECK(dv_gain_get(shm) == bad[i][1]);
    }
}

static void unity_is_bit_exact(void) {
    fresh(1);
    for (int i = 0; i < 512; i++) { uint32_t u = (uint32_t)rand() & 0xbf7fffffu; memcpy(&in[i], &u, 4); }
    dv_fader f;
    dv_fader_init(&f, 1, 441);
    dv_ring_write(shm, 1, 1000, in, 256);
    CHECK(dv_ring_read(shm, 1, 1000, &f, out, 256) == 256);
    CHECK(!memcmp(in, out, 256 * 8));
}

static void zero_gain_is_silence(void) {
    fresh(0);
    dv_fader f;
    dv_fader_init(&f, 0, 441);
    dv_ring_write(shm, 1, 0, in, 64);
    CHECK(dv_ring_read(shm, 1, 0, &f, out, 64) == 64);
    for (int i = 0; i < 128; i++) CHECK(out[i] == 0);
}

static void ring_wraps(void) {
    fresh(0.5f);
    dv_fader f;
    dv_fader_init(&f, 0.5f, 441);
    uint64_t at = 5ull * DV_RING_FRAMES - 30;
    dv_ring_write(shm, 1, at, in, 100);
    CHECK(dv_ring_read(shm, 1, at, &f, out, 100) == 100);
    for (int i = 0; i < 200; i++) CHECK(out[i] == in[i] * 0.5f);
}

static void only_written_frames_are_heard(void) {
    fresh(1);
    dv_fader f;
    dv_fader_init(&f, 1, 441);
    dv_ring_write(shm, 1, 1000, in, 100);
    CHECK(dv_ring_read(shm, 1, 990, &f, out, 120) == 100); // silence on both sides
    for (int i = 0; i < 20; i++) CHECK(out[i] == 0);
    CHECK(!memcmp(out + 20, in, 100 * 8));
    for (int i = 220; i < 240; i++) CHECK(out[i] == 0);
    CHECK(dv_ring_read(shm, 1, 2000, &f, out, 10) == 0 && out[0] == 0); // too late
    CHECK(dv_ring_read(shm, 1, 100, &f, out, 10) == 0 && out[0] == 0);  // too early
    CHECK(dv_ring_read(shm, 2, 1000, &f, out, 10) == 0);                // other timeline
    CHECK(dv_ring_read(shm, 0, 1000, &f, out, 10) == 0);                // no timeline
}

static void old_laps_are_not_replayed(void) {
    fresh(1);
    dv_fader f;
    dv_fader_init(&f, 1, 441);
    uint64_t at = 0;
    for (; at < 3 * DV_RING_FRAMES; at += 4096) dv_ring_write(shm, 1, at, in, 4096);
    CHECK(dv_ring_read(shm, 1, at - DV_RING_FRAMES - 64, &f, out, 64) == 0 && out[0] == 0);
    CHECK(dv_ring_read(shm, 1, at - DV_RING_FRAMES, &f, out, 64) == 64);
    CHECK(dv_ring_read(shm, 1, at, &f, out, 64) == 0); // writer stopped: silence, no loop
}

static void gaps_overlaps_and_jumps(void) {
    fresh(1);
    dv_fader f;
    dv_fader_init(&f, 1, 441);
    uint64_t near_end = DV_RING_FRAMES - 20;
    dv_ring_write(shm, 1, near_end - 10, in, 10);
    dv_ring_write(shm, 1, near_end + 50, in, 10); // gap across the wrap is zero-filled
    CHECK(dv_ring_read(shm, 1, near_end, &f, out, 60) == 60);
    for (int i = 0; i < 100; i++) CHECK(out[i] == 0);
    CHECK(!memcmp(out + 100, in, 10 * 8));

    dv_ring_write(shm, 1, near_end + 55, in + 20, 2); // rewrite inside the valid range
    CHECK(dv_ring_read(shm, 1, near_end + 50, &f, out, 10) == 10);
    CHECK(out[10] == in[20] && out[14] == in[14]);

    dv_ring_write(shm, 1, near_end + 10 * DV_RING_FRAMES, in, 10); // far forward: restart
    CHECK(dv_ring_read(shm, 1, near_end + 50, &f, out, 10) == 0);
    CHECK(dv_ring_read(shm, 1, near_end + 10 * DV_RING_FRAMES, &f, out, 10) == 10);

    dv_ring_write(shm, 1, 5, in, 10); // far back: restart
    CHECK(dv_ring_read(shm, 1, 5, &f, out, 10) == 10);
    for (int i = 0; i < 4; i++) dv_ring_write(shm, 1, 15 + 8192 * (uint64_t)i, in, 8192);
    dv_ring_write(shm, 1, 100, in, 10); // back by more than half a ring, yet after start
    CHECK(atomic_load(&shm->w_end) == 110);

    dv_ring_write(shm, 0, 5, in, 10); // ignored
    dv_ring_write(shm, 1, 5, in, 0);
    dv_ring_write(shm, 1, 5, in, DV_RING_FRAMES);
    CHECK(atomic_load(&shm->w_end) == 110);

    dv_ring_write(shm, 7, 100, in, 10); // new timeline
    CHECK(dv_ring_read(shm, 1, 100, &f, out, 10) == 0 && dv_ring_read(shm, 7, 100, &f, out, 10) == 10);
}

static void short_gap_is_silent(void) {
    fresh(1);
    for (int i = 0; i < 200; i++) shm->ring[i] = 42; // junk from an earlier lap
    dv_fader f;
    dv_fader_init(&f, 1, 441);
    dv_ring_write(shm, 1, 0, in, 10);
    dv_ring_write(shm, 1, 30, in, 10);
    CHECK(dv_ring_read(shm, 1, 10, &f, out, 20) == 20);
    for (int i = 0; i < 40; i++) CHECK(out[i] == 0);
}

static void volume_change_has_no_steps(void) {
    fresh(0);
    for (int i = 0; i < 8192 * 2; i++) in[i] = 1;
    dv_fader f;
    dv_fader_init(&f, 0, 441);
    dv_ring_write(shm, 1, 0, in, 4096);
    dv_gain_set(shm, 1);
    for (uint32_t at = 0; at < 4096; at += 64) dv_ring_read(shm, 1, at, &f, out + at * 2, 64);
    float last = 0;
    for (int i = 0; i < 4096; i++) {
        CHECK(out[2 * i] == out[2 * i + 1]);
        CHECK(out[2 * i] >= last - 1e-6f && out[2 * i] - last < 1.5f / 441);
        last = out[2 * i];
    }
    CHECK(out[2 * 441] == 1 && f.gain == 1 && f.left == 0); // lands exactly on target
    // A fade keeps time through silence as well.
    dv_gain_set(shm, 0);
    CHECK(dv_ring_read(shm, 1, 9000, &f, out, 441) == 0 && f.gain == 0);
    dv_fader_init(&f, 1, 0);
    CHECK(f.ramp == 1);
}

static void clock_roundtrip(void) {
    fresh(1);
    dv_clock c;
    CHECK(dv_clock_read(shm, &c) && c.epoch == 0);
    dv_clock_publish(shm, (dv_clock){3, 123456789, 1000.25, 544.2});
    CHECK(dv_clock_read(shm, &c) && c.epoch == 3 && c.host == 123456789 && c.frame == 1000.25 && c.tpf == 544.2);
    atomic_fetch_add(&shm->c_seq, 1); // writer died in the middle
    CHECK(!dv_clock_read(shm, &c));
    dv_clock_publish(shm, (dv_clock){4, 1, 2, 3}); // the next writer repairs it
    CHECK(dv_clock_read(shm, &c) && c.epoch == 4);
}

static atomic_bool done;
static void *clock_writer(void *arg) {
    (void)arg;
    for (uint64_t i = 1; i < 400000; i++) dv_clock_publish(shm, (dv_clock){i, i * 3, (double)i * 5, (double)i * 7});
    atomic_store(&done, true);
    return NULL;
}
static void clock_is_never_torn(void) {
    fresh(1);
    pthread_t t;
    pthread_create(&t, NULL, clock_writer, NULL);
    uint64_t last = 0;
    while (!atomic_load(&done)) {
        dv_clock c;
        if (!dv_clock_read(shm, &c)) continue;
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
        dv_ring_write(shm, e, 1000 + e * 64 * 100, block, 64);
    }
    atomic_store(&done, true);
    return NULL;
}
__attribute__((unused)) static void restart_during_read_is_safe(void) {
    fresh(1);
    atomic_store(&done, false);
    dv_fader f;
    dv_fader_init(&f, 1, 441);
    pthread_t t;
    pthread_create(&t, NULL, epoch_writer, NULL);
    while (!atomic_load(&done)) {
        uint64_t e = atomic_load(&shm->w_epoch);
        if (!e || !dv_ring_read(shm, e, 1000 + e * 64 * 100, &f, out, 64)) continue;
        for (int i = 0; i < 128; i++) CHECK(out[i] == (float)e);
    }
    pthread_join(t, NULL);
}

static const dv_device kDevice = {
    .key = "SMSL:1:2", .name = "SMSL", .latency = 13, .safety = 93, .rate = 44100, .rate_count = 2, .rates = {44100, 48000}};

static void list_roundtrip(void) {
    dv_list a = {.count = 2, .devices = {kDevice, kDevice}}, b;
    strcpy(a.devices[1].key, "Другой:3:4");
    xpc_object_t msg = dv_list_encode(&a);
    CHECK(xpc_dictionary_get_uint64(msg, "op") == DV_OP_LIST);
    CHECK(dv_list_decode(msg, &b) && dv_list_equal(&a, &b));
    xpc_release(msg);

    dv_list empty = {0};
    msg = dv_list_encode(&empty);
    CHECK(dv_list_decode(msg, &b) && dv_list_equal(&empty, &b) && !dv_list_equal(&a, &b));
    xpc_release(msg);

    dv_device c;
#define DIFFERS(change) c = kDevice, change; CHECK(!dv_device_equal(&kDevice, &c))
    DIFFERS(c.key[0]++);
    DIFFERS(c.name[0]++);
    DIFFERS(c.latency++);
    DIFFERS(c.safety++);
    DIFFERS(c.rate = 48000);
    DIFFERS(c.rate_count--);
    DIFFERS(c.rates[1]++);
    b = a, b.devices[1].latency++;
    CHECK(!dv_list_equal(&a, &b));
}

// Encodes one good device, lets the test damage it, expects a refusal.
static void expect_rejected(void (^damage)(xpc_object_t msg, xpc_object_t item)) {
    dv_list good = {.count = 1, .devices = {kDevice}}, decoded;
    xpc_object_t msg = dv_list_encode(&good);
    damage(msg, xpc_array_get_value(xpc_dictionary_get_value(msg, "devices"), 0));
    CHECK(!dv_list_decode(msg, &decoded));
    xpc_release(msg);
}

static void malformed_lists_are_rejected(void) {
    static double many[DV_MAX_RATES + 1];
    static char text[DV_TEXT + 1];
    memset(text, 'x', DV_TEXT);
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)i, xpc_dictionary_set_value(m, "devices", NULL); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)i, xpc_dictionary_set_bool(m, "devices", true); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { // the same DAC twice
      xpc_array_append_value(xpc_dictionary_get_value(m, "devices"), i);
    });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { // too many
      for (int n = 0; n < DV_MAX_DEVICES; n++) xpc_array_append_value(xpc_dictionary_get_value(m, "devices"), i);
    });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) {
      (void)i, xpc_array_set_bool(xpc_dictionary_get_value(m, "devices"), 0, true);
    });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_value(i, "key", NULL); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_string(i, "key", ""); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_string(i, "name", text); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_value(i, "rates", NULL); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_data(i, "rates", many, 0); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_data(i, "rates", many, 5); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_data(i, "rates", many, sizeof many); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_double(i, "rate", NAN); });
    expect_rejected(^(xpc_object_t m, xpc_object_t i) { (void)m, xpc_dictionary_set_double(i, "rate", -1); });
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
    RUN(list_roundtrip);
    RUN(malformed_lists_are_rejected);
    return 0;
}
