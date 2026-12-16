// DAC-side rendering: timeline tracking and shutdown.
#include "relay.h"
#include "test.h"

static dv_shm *shm;
static dv_relay r;
static float in[512], out[514];

static void render(double sample, uint64_t host, double scalar, double when, uint32_t frames) {
    AudioTimeStamp now = {.mSampleTime = sample, .mHostTime = host, .mRateScalar = scalar,
                          .mFlags = kAudioTimeStampSampleHostTimeValid | (scalar ? kAudioTimeStampRateScalarValid : 0)};
    AudioTimeStamp at = {.mSampleTime = when};
    for (int i = 0; i < 512; i++) out[i] = 99;
    dv_relay_render(&r, &now, &at, out, frames);
}

static dv_clock clk(void) {
    dv_clock c;
    CHECK(dv_clock_read(shm, &c));
    return c;
}

int main(void) {
    for (int i = 0; i < 512; i++) in[i] = (float)(i + 1);
    shm = aligned_alloc(DV_PAGE, sizeof *shm);
    dv_shm_init(shm);
    dv_gain_set(shm, 1);
    dv_relay_init(&r);

    puts("  silent while detached");
    render(0, 0, 1, 0, 64);
    for (int i = 0; i < 128; i++) CHECK(out[i] == 0);
    CHECK(atomic_load(&shm->s_cycles) == 0);

    puts("  publishes a clock that starts at zero");
    shm->c_epoch = 41; // left by an earlier helper
    dv_relay_begin(&r, shm, 48000, 256);
    const double tpf = r.nominal_tpf;
    render(1e9 - 300, 1, 1, 1e9, 257); // too large a block: left over from the idle stream
    for (int i = 0; i < 512; i++) CHECK(out[i] == 0);
    CHECK(clk().epoch != 42 && atomic_load(&shm->s_cycles) == 0);
    render(1e9 + 0.25, 1000000, 1.00002, 1e9 + 77, 64);
    dv_clock c = clk();
    CHECK(c.epoch == 42 && c.host == 1000000 && c.frame == 0.25 && c.tpf == tpf * 1.00002);
    CHECK(out[0] == 0 && atomic_load(&shm->s_missed_frames) == 0); // not streaming yet is not a miss

    puts("  plays frame N at frame N");
    dv_ring_write(shm, 42, 141, in, 64);
    render(1e9 + 64.25, 1000000 + (uint64_t)(64 * tpf), 0, 1e9 + 141, 64);
    CHECK(!memcmp(in, out, 512) && clk().tpf == tpf && clk().epoch == 42);

    puts("  counts what came too late");
    dv_ring_write(shm, 42, 205, in, 16);
    render(1e9 + 128.25, 1000000 + (uint64_t)(128 * tpf), 1, 1e9 + 205, 64);
    CHECK(atomic_load(&shm->s_missed_frames) == 48 && atomic_load(&shm->s_cycles) == 3);

    puts("  tolerates a skipped cycle, restarts after a clock jump");
    render(1e9 + 640.25, 1000000 + (uint64_t)(640 * tpf), 1, 1e9 + 717, 64);
    CHECK(clk().epoch == 42);
    render(1e9 + 704.25, 1000000 + (uint64_t)(704 * tpf) + 24000000, 1, 1e9 + 781, 64); // one second lost
    CHECK(clk().epoch == 43 && clk().frame == 0.25);
    render(500, 1000000 + (uint64_t)(768 * tpf) + 24000000, 1, 577, 64); // the DAC's counter was reset
    CHECK(clk().epoch == 44 && clk().frame == 0);

    puts("  survives nonsense time stamps");
    render(564, 1000000 + (uint64_t)(832 * tpf) + 24000000, 1, 10, 64);
    for (int i = 0; i < 128; i++) CHECK(out[i] == 0);

    puts("  lets go of the memory");
    os_unfair_lock_lock(&r.lock); // being reconfigured right now
    render(0, 0, 1, 0, 64);
    for (int i = 0; i < 128; i++) CHECK(out[i] == 0);
    os_unfair_lock_unlock(&r.lock);
    dv_relay_end(&r);
    uint64_t cycles = atomic_load(&shm->s_cycles);
    render(0, 0, 1, 0, 64);
    CHECK(atomic_load(&shm->s_cycles) == cycles);
    return 0;
}
