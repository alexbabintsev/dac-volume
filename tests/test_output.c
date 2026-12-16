// DAC discovery and lifecycle against a fake Core Audio.
#include "fake_hal.h"
#include "output.h"
#include "test.h"

static dispatch_queue_t q;
static su1_shm *shm;
static su1_info reported;
static _Atomic int changes, resets;

static void on_change(const su1_info *i) { reported = *i, changes++; }
static void on_reset(void) { resets++; }
#define ON_QUEUE(code) dispatch_sync(q, ^{ code; })

// The last report, read on the helper's queue.
static su1_info *snapshot(void) {
    static su1_info copy;
    ON_QUEUE(copy = reported);
    return &copy;
}
#define last (*snapshot())

static void begin(bool plugged) {
    dac_reset();
    dac.plugged = plugged;
    changes = 0;
    memset(&reported, 0, sizeof reported);
    ON_QUEUE(su1_output_init(q, on_change, on_reset));
}
static void end(void) {
    ON_QUEUE(su1_output_shutdown());
    CHECK(!dac.created && !dac.started && dac.listeners == 0);
}

static void buffer_sizes(void) {
    const double rates[] = {44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000};
    const uint32_t want[] = {32, 32, 64, 64, 128, 128, 256, 256, 512, 512};
    for (int i = 0; i < 10; i++)
        CHECK(su1_buffer_frames(rates[i]) == want[i] && su1_margin_frames(rates[i]) == want[i] / 2);
    CHECK(su1_buffer_frames(1e9) == 512);
}

static void finds_the_dac(void) {
    begin(false);
    CHECK(changes == 0 && !last.present);
    ON_QUEUE(su1_output_set_rate(48000)); // nothing to set
    dac_plug();
    CHECK(changes == 1 && last.present && last.rate == 44100 && last.rate_count == 10 && last.rates[9] == 44100);
    CHECK(last.latency == 13 && last.safety == 2 * 32 + 13 + 16 && dac.buffer == 32);
    hal_notify(dac.id, kAudioDevicePropertyLatency);
    CHECK(changes == 1); // nothing new, nothing sent
    dac.latency = 20, dac.stream_latency = 5;
    hal_notify(dac.id, kAudioDevicePropertyLatency);
    CHECK(changes == 2 && last.latency == 25);
    su1_info info;
    su1_output_info(&info);
    CHECK(su1_info_equal(&info, &last));
    end();
}

static void runs_only_on_demand(void) {
    begin(true);
    CHECK(!dac.started);
    ON_QUEUE(su1_output_run(true));
    CHECK(!dac.started); // no plug-in yet
    ON_QUEUE(su1_output_attach(shm, false));
    CHECK(!dac.started);
    ON_QUEUE(su1_output_run(true));
    CHECK(dac.started && dac.starts == 1);
    ON_QUEUE(su1_output_run(true));
    CHECK(dac.starts == 1);

    float block[128];
    dac_render(0, 1, 1, 77, block, 64);
    CHECK(atomic_load(&shm->s_cycles) == 1);

    ON_QUEUE(su1_output_run(false));
    CHECK(!dac.started && dac.stops == 1);
    ON_QUEUE(su1_output_attach(shm, true));
    CHECK(dac.started);
    ON_QUEUE(su1_output_attach(NULL, true));
    CHECK(!dac.started);
    end();
}

static void changes_rate(void) {
    begin(true);
    ON_QUEUE(su1_output_attach(shm, true));
    ON_QUEUE(su1_output_set_rate(192000));
    ON_QUEUE((void)0); // let the notification through
    EVENTUALLY(last.rate == 192000);
    CHECK(last.safety == 2 * 128 + 13 + 64 && dac.buffer == 128 && dac.started && dac.starts == 2);
    ON_QUEUE(su1_output_set_rate(12345)); // unsupported
    CHECK(dac.rate == 192000);
    dac.fail_set_rate = true;
    ON_QUEUE(su1_output_set_rate(48000));
    CHECK(dac.rate == 192000 && dac.started);
    end();
}

static void unplug_and_replug(void) {
    begin(true);
    ON_QUEUE(su1_output_attach(shm, true));
    dac_unplug();
    CHECK(!last.present && !dac.started && !dac.created);
    dac.id += 1000;
    dac_plug();
    CHECK(last.present && dac.created && !dac.started); // waits for the host to start again
    ON_QUEUE(su1_output_run(true));
    CHECK(dac.started);
    end();
}

static void keeps_trying(void) {
    begin(true);
    dac.fail_start = true; // another app has exclusive access
    ON_QUEUE(su1_output_attach(shm, true));
    CHECK(!dac.started);
    dac.fail_start = false;
    EVENTUALLY(dac.started);
    end();

    dac_reset();
    dac.plugged = true, dac.fail_create = true;
    changes = 0;
    ON_QUEUE(su1_output_init(q, on_change, on_reset));
    CHECK(changes == 0);
    dac.fail_create = false;
    EVENTUALLY(changes == 1 && last.present);

    dac.fail_get = kAudioDevicePropertyNominalSampleRate; // hiccup: keep the last good state
    hal_notify(dac.id, kAudioDevicePropertyNominalSampleRate);
    hal_notify(dac.id, kAudioDevicePropertyNominalSampleRate);
    CHECK(changes == 1 && last.present);
    dac.fail_get = 0, dac.rate = 48000;
    EVENTUALLY(last.rate == 48000);
    end();
}

static void expect_unusable(void) {
    dac.plugged = true;
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyDevices);
    CHECK(!last.present);
}

static void rejects_what_it_cannot_play(void) {
    const UInt32 broken[] = {kAudioDevicePropertyTransportType, kAudioDevicePropertyModelUID,
                             kAudioDevicePropertyStreams, kAudioStreamPropertyVirtualFormat,
                             kAudioDevicePropertyAvailableNominalSampleRates, kAudioDevicePropertyNominalSampleRate,
                             kAudioDevicePropertyBufferFrameSize};
    for (int i = 0; i < 7; i++) {
        begin(false);
        dac.fail_get = broken[i];
        expect_unusable();
        end();
    }
#define CASE(change) begin(false), change, expect_unusable(), end()
    CASE(dac.fail_list = true);
    CASE(dac.no_model = true);
    CASE(dac.short_reads = true);
    CASE(dac.streams = 2);
    CASE(dac.rate = 0);
    CASE(dac.rate_count = 0);
    CASE(dac.format.mFormatID = 'ac-3');
    CASE(dac.format.mFormatFlags = 0xc);
    CASE(dac.format.mChannelsPerFrame = 1);
    CASE(dac.format.mBytesPerFrame = 16);

    begin(false);
    dac.rate_count = 30; // more than we carry
    dac_plug();
    CHECK(last.present && last.rate_count == SU1_MAX_RATES);
    end();
}

static void audio_server_restart(void) {
    begin(true);
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyServiceRestarted);
    CHECK(resets == 1);
    end();
}

int main(void) {
    q = dispatch_queue_create("helper", NULL);
    shm = aligned_alloc(SU1_PAGE, sizeof *shm);
    su1_shm_init(shm);
    RUN(buffer_sizes);
    RUN(finds_the_dac);
    RUN(runs_only_on_demand);
    RUN(changes_rate);
    RUN(unplug_and_replug);
    RUN(keeps_trying);
    RUN(rejects_what_it_cannot_play);
    RUN(audio_server_restart);
    return 0;
}
