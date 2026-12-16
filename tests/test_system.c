// Everything together: plug-in <-XPC-> helper, in simulated time.
// Fakes: the host, the DAC, the clock and the caller's user id.
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/mman.h>

#include "fake_hal.h"
#include "fake_host.h"
#include "link.h"
#include "server.h"
#include "su1_volume.h"
#include "test.h"

#define D host_driver
#define OUT kAudioObjectPropertyScopeOutput
#define WRITE kAudioServerPlugInIOOperationWriteMix

static _Atomic uint64_t sim_now = 1000000000;
uint64_t mach_absolute_time(void) { return sim_now; }

static _Atomic uid_t sim_uid = 202;
uid_t geteuid(void) { return sim_uid; }
uid_t xpc_connection_get_euid(xpc_connection_t c) { (void)c; return 202; }

static xpc_connection_t listener;
static dispatch_queue_t helper_queue;
static _Atomic int resets;
static void on_reset(void) { resets++; }

static xpc_connection_t connect_helper(dispatch_queue_t queue) {
    xpc_endpoint_t e = xpc_endpoint_create(listener);
    xpc_connection_t c = xpc_connection_create_from_endpoint(e);
    xpc_connection_set_target_queue(c, queue);
    xpc_release(e);
    return c;
}

static void set_volume(float v) { CHECK(host_set(4, kAudioLevelControlPropertyScalarValue, 4, &v) == noErr); }

static double nominal_tpf(double rate) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return 1e9 * tb.denom / tb.numer / rate;
}

// ---- simulation
static struct {
    double tpf, scalar; // the DAC's true clock
    double s0;          // DAC sample at time t0
    uint64_t t0;
} sim;
static uint64_t time_of(double sample) { return sim.t0 + (uint64_t)llround((sample - sim.s0) * sim.tpf); }
static float value_of(uint64_t frame) { return (float)((frame & 0xfffff) + 1) / 1048576.0f; }

static void *start_io(void *arg) {
    (void)arg;
    CHECK((*D)->StartIO(D, 2, 1) == noErr);
    return NULL;
}

static void render_at(double x, uint32_t frames, double jitter, float *out) {
    double now = x - frames - dac.safety + jitter;
    sim_now = time_of(now);
    dac_render(now, sim_now, sim.scalar, x, out, frames);
}

// Plays `seconds` of audio. Every block is delivered `late` frames after the
// last moment the safety offset allows. Returns the number of wrong frames.
static uint32_t play(uint32_t host_frames, double seconds, double late) {
    const double rate = host_f64(2, kAudioDevicePropertyNominalSampleRate);
    const uint32_t safety = host_u32(2, kAudioDevicePropertySafetyOffset, OUT), dac_frames = dac.buffer;
    sim.scalar = 1.00004; // a crystal that is 40 ppm off
    sim.tpf = nominal_tpf(rate) * sim.scalar;
    sim.t0 = sim_now;
    sim.s0 = 7e6 + 0.375;
    static float out[2048], block[8192];

    int starts = dac.starts;
    pthread_t t;
    pthread_create(&t, NULL, start_io, NULL);
    EVENTUALLY(dac.starts > starts);
    double x = floor(sim.s0) + dac_frames + dac.safety + 1; // first DAC block
    const double base = floor(x - dac_frames - dac.safety);
    render_at(x, dac_frames, 0, out);
    pthread_join(t, NULL);
    x += dac_frames;

    Float64 zs;
    UInt64 zh, seed, first_seed = 0;
    uint64_t v = host_frames + safety + 2 * dac_frames; // first host block
    const uint64_t first = v, last = (uint64_t)(seconds * rate);
    uint32_t wrong = 0, n = 0;
    while (x - base + dac_frames < (double)last) {
        CHECK((*D)->GetZeroTimeStamp(D, 2, 1, &zs, &zh, &seed) == noErr);
        if (!first_seed) first_seed = seed;
        CHECK(seed == first_seed); // one uninterrupted timeline
        uint64_t write_at = zh + (uint64_t)llround(((double)(v - safety) + late - zs) * sim.tpf);
        double jitter = (double)(n++ % 5) / 4.0; // the DAC thread wakes up a little late at times
        uint64_t read_at = time_of(x - dac_frames - dac.safety + jitter);
        if (write_at <= read_at) {
            sim_now = write_at;
            for (uint32_t i = 0; i < host_frames; i++) block[2 * i] = value_of(v + i), block[2 * i + 1] = -value_of(v + i);
            AudioServerPlugInIOCycleInfo c = {.mOutputTime.mSampleTime = (double)v};
            CHECK((*D)->DoIOOperation(D, 2, 3, 1, WRITE, host_frames, &c, block, NULL) == noErr);
            v += host_frames;
        } else {
            render_at(x, dac_frames, jitter, out);
            for (uint32_t i = 0; i < dac_frames; i++) {
                uint64_t f = (uint64_t)(x - base) + i;
                float want = f < first ? 0 : value_of(f);
                wrong += out[2 * i] != want || out[2 * i + 1] != -want;
            }
            x += dac_frames;
        }
    }
    int stops = dac.stops;
    CHECK((*D)->StopIO(D, 2, 1) == noErr);
    EVENTUALLY(dac.stops > stops);
    return wrong;
}

static void set_rate(double rate) {
    CHECK(host_set(2, kAudioDevicePropertyNominalSampleRate, sizeof rate, &rate) == noErr);
    EVENTUALLY(host_f64(2, kAudioDevicePropertyNominalSampleRate) == rate && dac.rate == rate);
}

static void device_appears(void) {
    CHECK(host_device_count() == 0);
    dac_plug();
    EVENTUALLY(host_device_count() == 1);
    CHECK(host_u32(2, kAudioDevicePropertySafetyOffset, OUT) == 2 * 32 + 13 + 16);
}

static void bit_perfect_at_every_rate(void) {
    set_volume(1);
    const double rates[] = {44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000};
    const uint32_t sizes[] = {14, 64, 480, 512, 4096};
    for (int r = 0; r < 10; r++) {
        set_rate(rates[r]);
        for (int s = 0; s < 5; s++) CHECK(play(sizes[s], 2.0, 0) == 0);
    }
    set_rate(44100);
}

static void an_hour_without_drift(void) { CHECK(play(512, 3600, 0) == 0); }

static void margin_is_real(void) {
    CHECK(play(512, 1, 14) == 0);  // within the margin: still perfect
    CHECK(play(512, 1, 200) > 0);  // control: the simulation does notice late blocks
}

static void volume_reaches_the_dac(void) {
    set_volume(0);
    CHECK(play(512, 0.5, 0) > 0);
    float out[128];
    for (int i = 0; i < 128; i++) out[i] = 1;
    int starts = dac.starts;
    pthread_t t;
    pthread_create(&t, NULL, start_io, NULL);
    EVENTUALLY(dac.starts > starts);
    sim.s0 = 100, sim.t0 = sim_now;
    render_at(400, 64, 0, out);
    pthread_join(t, NULL);
    Float64 s;
    UInt64 h, seed;
    (*D)->GetZeroTimeStamp(D, 2, 1, &s, &h, &seed);
    const double base = floor(400.0 - 64 - dac.safety);
    float ones[8192];
    for (int i = 0; i < 8192; i++) ones[i] = 1;
    AudioServerPlugInIOCycleInfo c = {.mOutputTime.mSampleTime = 464 - base};
    (*D)->DoIOOperation(D, 2, 3, 1, WRITE, 4096, &c, ones, NULL);
    render_at(464, 64, 0, out);
    for (int i = 0; i < 128; i++) CHECK(out[i] == 0);
    set_volume(0.5f);
    for (int k = 2; k < 12; k++) render_at(400 + 64 * k, 64, 0, out);
    for (int i = 0; i < 128; i++) CHECK(out[i] == su1_scalar_to_gain(0.5f)); // 10 ms later it is there
    CHECK((*D)->StopIO(D, 2, 1) == noErr);
    EVENTUALLY(!dac.started);
}

static void rate_changed_elsewhere(void) { // e.g. in Audio MIDI Setup
    dac.rate = 96000;
    hal_notify(dac.id, kAudioDevicePropertyNominalSampleRate);
    EVENTUALLY(host_f64(2, kAudioDevicePropertyNominalSampleRate) == 96000);
    CHECK(host_u32(2, kAudioDevicePropertySafetyOffset, OUT) == 2 * 64 + 13 + 32);
    set_volume(1);
    CHECK(play(512, 0.5, 0) == 0);
    set_rate(44100);
}

static void unplug_and_replug(void) {
    dac_unplug();
    EVENTUALLY(host_device_count() == 0);
    dac.id += 1000;
    dac_plug();
    EVENTUALLY(host_device_count() == 1);
    CHECK(play(512, 0.5, 0) == 0);
}

// ---- protocol abuse, spoken directly to the helper
static _Atomic int replies, errors;
static xpc_connection_t raw_client(void) {
    xpc_connection_t c = connect_helper(dispatch_get_global_queue(0, 0));
    xpc_connection_set_event_handler(c, ^(xpc_object_t e) {
      xpc_get_type(e) == XPC_TYPE_ERROR ? errors++ : replies++;
    });
    xpc_connection_resume(c);
    return c;
}
static void raw_send(xpc_connection_t c, uint64_t op, xpc_object_t shm) {
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(m, "op", op);
    xpc_dictionary_set_bool(m, "run", true);
    xpc_dictionary_set_double(m, "rate", 48000);
    if (shm) xpc_dictionary_set_value(m, "shm", shm);
    xpc_connection_send_message(c, m);
    xpc_release(m);
}
static void settle(xpc_connection_t c) {
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    xpc_connection_send_barrier(c, ^{ dispatch_semaphore_signal(s); });
    dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
    usleep(50000);
    dispatch_sync(helper_queue, ^{});
}

static void strangers_are_refused(void) {
    sim_uid = 501;
    errors = 0;
    xpc_connection_t c = raw_client();
    raw_send(c, SU1_OP_RUN, NULL);
    EVENTUALLY(errors > 0);
    sim_uid = 202;
    xpc_connection_cancel(c);
}

static void bad_clients_change_nothing(void) {
    int starts = dac.starts;
    replies = 0;
    xpc_connection_t c = raw_client();
    raw_send(c, SU1_OP_RUN, NULL); // without hello
    raw_send(c, SU1_OP_RATE, NULL);
    raw_send(c, SU1_OP_HELLO, NULL);
    xpc_object_t text = xpc_string_create("memory?");
    raw_send(c, SU1_OP_HELLO, text);
    void *mem = mmap(NULL, sizeof(su1_shm), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    xpc_object_t wrong = xpc_shmem_create(mem, sizeof(su1_shm)); // no magic
    raw_send(c, SU1_OP_HELLO, wrong);
    settle(c);
    CHECK(replies == 0 && dac.starts == starts && dac.rate == 44100 && host_device_count() == 1);

    // A proper client takes over; when it leaves, the DAC is released.
    su1_shm_init(mem);
    raw_send(c, SU1_OP_HELLO, wrong);
    EVENTUALLY(replies == 1);
    CHECK(dac.started);
    xpc_connection_cancel(c);
    EVENTUALLY(!dac.started);
    dac_unplug(); // nobody to tell
    dac_plug();
}

static void audio_server_restart(void) {
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyServiceRestarted);
    CHECK(resets == 1);
    xpc_connection_cancel(listener); // the listener hears about its own end
    usleep(50000);
}

int main(void) {
    dac_reset();
    helper_queue = dispatch_queue_create("helper", NULL);
    listener = xpc_connection_create(NULL, helper_queue);
    dispatch_sync(helper_queue, ^{ su1_server_start(listener, helper_queue, on_reset); });
    su1_link_connect = connect_helper;
    host_load();

    RUN(device_appears);
    RUN(bit_perfect_at_every_rate);
    RUN(an_hour_without_drift);
    RUN(margin_is_real);
    RUN(volume_reaches_the_dac);
    RUN(rate_changed_elsewhere);
    RUN(unplug_and_replug);
    RUN(strangers_are_refused);
    RUN(bad_clients_change_nothing);
    RUN(audio_server_restart);
    return 0;
}
