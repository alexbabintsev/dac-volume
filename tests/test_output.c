// DAC discovery and lifecycle against a fake Core Audio.
#include "fake_hal.h"
#include "output.h"
#include "test.h"

#define KEY "SMSL USB AUDIO:152A:85DD"

static dispatch_queue_t q;
static dv_shm *shm, *shm2;
static dv_list reported;
static _Atomic int changes, resets;

static void on_change(const dv_list *l) { reported = *l, changes++; }
static void on_reset(void) { resets++; }
#define ON_QUEUE(code) dispatch_sync(q, ^{ code; })

// The last report, read on the helper's queue.
static dv_list *snapshot(void) {
    static dv_list copy;
    ON_QUEUE(copy = reported);
    return &copy;
}
#define last (*snapshot())
#define first (snapshot()->devices[0])

static void begin_prepared(void) {
    changes = 0;
    memset(&reported, 0, sizeof reported);
    ON_QUEUE(dv_output_init(q, on_change, on_reset));
}
static void begin(bool plugged) {
    hal_reset();
    dac.plugged = plugged;
    begin_prepared();
}
static void end(void) {
    usleep(550000); // let pending rechecks pass
    ON_QUEUE(dv_output_shutdown());
    for (int i = 0; i < DACS; i++) CHECK(!dacs[i].created && !dacs[i].started);
    CHECK(hal_listeners == 0);
}

static void buffer_sizes(void) {
    const double rates[] = {44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000};
    const uint32_t want[] = {32, 32, 64, 64, 128, 128, 256, 256, 512, 512};
    for (int i = 0; i < 10; i++)
        CHECK(dv_buffer_frames(rates[i]) == want[i] && dv_margin_frames(rates[i]) == want[i] / 2);
    CHECK(dv_buffer_frames(1e9) == 512);
}

static void finds_a_dac(void) {
    begin(false);
    CHECK(changes == 1 && last.count == 0); // the microphone and the virtual device are not for us
    ON_QUEUE(dv_output_set_rate(KEY, 48000));
    ON_QUEUE(dv_output_run(KEY, shm)); // not there: ignored
    hal_plug(0);
    CHECK(changes == 2 && last.count == 1 && first.rate == 44100 && first.rate_count == 10);
    CHECK(!strcmp(first.key, KEY) && !strcmp(first.name, "SMSL USB AUDIO")); // trailing space removed
    CHECK(first.latency == 13 && first.safety == 2 * 32 + 13 + 16 && dac.buffer == 32);
    hal_notify(dac.id, kAudioDevicePropertyLatency);
    CHECK(changes == 2); // nothing new, nothing sent
    dac.latency = 20, dac.stream_latency = 5;
    hal_notify(dac.id, kAudioDevicePropertyLatency);
    CHECK(changes == 3 && first.latency == 25);
    static dv_list list;
    ON_QUEUE(CHECK(dv_output_list(&list)));
    CHECK(dv_list_equal(&list, snapshot()));
    end();
}

static void runs_only_on_demand(void) {
    begin(true);
    CHECK(dac.created && !dac.started);
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(dac.started && dac.starts == 1);
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(dac.starts == 1);
    float block[128];
    hal_render(0, 0, 1, 1, 77, block, 32);
    CHECK(atomic_load(&shm->s_cycles) == 1);
    ON_QUEUE(dv_output_run(KEY, shm2)); // moved to other memory
    hal_render(0, 0, 1, 1, 77, block, 32);
    CHECK(atomic_load(&shm->s_cycles) == 1 && atomic_load(&shm2->s_cycles) == 1);
    CHECK(dac.started && dac.starts == 1);
    ON_QUEUE(dv_output_stop_all());
    CHECK(!dac.started && dac.created);
    end();
}

// DACs click when their stream starts or stops, so it goes on with silence.
static void pauses_without_a_click(void) {
    begin(true);
    CHECK(hal_sleep_allowed && dac.starts == 0); // an unused DAC is left alone
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(dac.buffer == 32);
    const uint64_t cycles = atomic_load(&shm->s_cycles);
    float block[2048];
    for (int i = 0; i < 3; i++) {
        ON_QUEUE(dv_output_run(KEY, NULL));
        CHECK(dac.started && dac.buffer == 1024); // few wake-ups while there is nothing to play
        block[0] = block[2047] = 99;
        hal_render(0, 0, 1, 1, 77, block, 1024);
        CHECK(block[0] == 0 && block[2047] == 0);
        hal_notify(dac.id, kAudioDevicePropertyLatency); // looking at the DAC again does not disturb it
        CHECK(dac.buffer == 1024 && first.safety == 2 * 32 + 13 + 16);

        ON_QUEUE(dv_output_run(KEY, shm));
        CHECK(dac.buffer == 32);
        hal_render(0, 0, 1, 1, 77, block, 1024); // a large block was still under way
        CHECK(atomic_load(&shm->s_cycles) == cycles + (uint64_t)i);
        hal_render(0, 0, 1, 1, 77, block, 32);
        CHECK(atomic_load(&shm->s_cycles) == cycles + (uint64_t)i + 1);
    }
    CHECK(dac.starts == 1 && dac.stops == 0);

    ON_QUEUE(dv_output_run(KEY, NULL));
    ON_QUEUE(dv_output_set_rate(KEY, 96000)); // while idle
    EVENTUALLY(first.rate == 96000);
    CHECK(first.safety == 2 * 64 + 13 + 32 && dac.buffer == 2048 && dac.starts == 1);
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(dac.buffer == 64 && dac.starts == 1);

    ON_QUEUE(dv_output_run(KEY, NULL));
    dac.min_buffer = 100; // the small buffer is refused for a moment
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(dac.buffer == 100);
    dac.min_buffer = 14;
    EVENTUALLY(dac.buffer == 64);
    end();
}

static void recovers_from_exclusive_access(void) {
    begin(true);
    ON_QUEUE(dv_output_run(KEY, shm));
    ON_QUEUE(dv_output_run(KEY, NULL));
    dac.taken = true; // Core Audio has stopped our stream without a word
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(dac.started && !dac.taken && dac.starts == 2);
    end();
}

static void changes_rate(void) {
    begin(true);
    ON_QUEUE(dv_output_run(KEY, shm));
    ON_QUEUE(dv_output_set_rate(KEY, 192000));
    EVENTUALLY(first.rate == 192000);
    CHECK(first.safety == 2 * 128 + 13 + 64 && dac.buffer == 128 && dac.started && dac.starts == 1);
    ON_QUEUE(dv_output_set_rate(KEY, 12345)); // unsupported
    CHECK(dac.rate == 192000);
    dac.fail_set_rate = true;
    ON_QUEUE(dv_output_set_rate(KEY, 48000));
    CHECK(dac.rate == 192000 && dac.started);
    end();
}

static void unplug_and_replug(void) {
    begin(true);
    ON_QUEUE(dv_output_run(KEY, shm));
    hal_unplug(0);
    CHECK(last.count == 0 && !dac.started && !dac.created);
    dac.id += 1000;
    dac.uid = "AppleUSBAudioEngine:SMSL:SMSL USB AUDIO:999:1"; // another port
    hal_plug(0);
    CHECK(last.count == 1 && !strcmp(first.key, KEY)); // same settings apply
    CHECK(dac.created && !dac.started);                // waits for the host to start again
    end();
}

static void several_dacs(void) {
    hal_reset();
    dacs[1].name = "Topping E30", dacs[1].model = "E30:152A:8750", dacs[1].uid = "zzz";
    dacs[0].plugged = dacs[1].plugged = true;
    begin_prepared();
    CHECK(changes == 1 && last.count == 2);
    CHECK(!strcmp(last.devices[1].name, "Topping E30") && !strcmp(last.devices[1].key, "E30:152A:8750"));
    ON_QUEUE(dv_output_run(KEY, shm));
    ON_QUEUE(dv_output_run("E30:152A:8750", shm2));
    CHECK(dacs[0].started && dacs[1].started);
    ON_QUEUE(dv_output_set_rate("E30:152A:8750", 96000));
    EVENTUALLY(last.devices[1].rate == 96000);
    CHECK(dacs[0].rate == 44100 && dacs[0].starts == 1); // the other one plays on undisturbed
    hal_unplug(0);
    CHECK(last.count == 1 && dacs[1].started);
    end();
}

static void identical_dacs_are_numbered(void) {
    hal_reset();
    dacs[0].uid = "port 2", dacs[1].uid = "port 1", dacs[2].uid = "port 3";
    dacs[0].plugged = dacs[1].plugged = dacs[2].plugged = true;
    begin_prepared();
    CHECK(last.count == 3);
    const char *keys[] = {KEY, KEY "#2", KEY "#3"}, *names[] = {"SMSL USB AUDIO", "SMSL USB AUDIO 2", "SMSL USB AUDIO 3"};
    for (int i = 0; i < 3; i++)
        CHECK(!strcmp(last.devices[i].key, keys[i]) && !strcmp(last.devices[i].name, names[i]));
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(dacs[1].started); // numbered by UID, not by list order
    hal_unplug(1);
    CHECK(last.count == 2 && !strcmp(first.key, KEY "#2")); // the others keep their identity
    hal_notify(dacs[0].id, kAudioDevicePropertyLatency);
    CHECK(!strcmp(first.name, "SMSL USB AUDIO 2"));
    end();
}

static void more_dacs_than_slots(void) {
    hal_reset();
    for (int i = 0; i < DACS; i++) dacs[i].plugged = true;
    begin_prepared();
    CHECK(last.count == DV_MAX_DEVICES);
    end();
}

static void keeps_trying(void) {
    begin(true);
    dac.fail_start = true; // another app has exclusive access
    ON_QUEUE(dv_output_run(KEY, shm));
    CHECK(!dac.started);
    dac.fail_start = false;
    EVENTUALLY(dac.started);
    end();

    hal_reset();
    dac.plugged = true, dac.fail_create = true;
    begin_prepared();
    CHECK(last.count == 0);
    dac.fail_create = false;
    EVENTUALLY(last.count == 1);
    const int before = changes;

    dac.fail_get = kAudioDevicePropertyNominalSampleRate; // hiccup: keep the last good state
    hal_notify(dac.id, kAudioDevicePropertyNominalSampleRate);
    hal_notify(dac.id, kAudioDevicePropertyNominalSampleRate);
    CHECK(changes == before && last.count == 1);
    dac.rate = 48000, dac.fail_get = 0;
    EVENTUALLY(first.rate == 48000);

    hal_fail_list = true; // must not look like "everything was unplugged"
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyDevices);
    CHECK(last.count == 1 && dac.created);
    dac.plugged = false, hal_fail_list = false;
    EVENTUALLY(last.count == 0);
    end();
}

// After a restart, "not known yet" must not be reported as "nothing connected":
// the outputs would vanish and macOS would fall back to the DAC at full level.
static void unknown_is_not_empty(void) {
    hal_reset();
    dac.plugged = true, hal_fail_list = true;
    begin_prepared();
    static dv_list list;
    ON_QUEUE(CHECK(!dv_output_list(&list)));
    CHECK(changes == 0);
    hal_fail_list = false;
    EVENTUALLY(last.count == 1);
    CHECK(changes == 1);
    end();
}

// Core Audio blocks questions about a virtual device while it starts. Asking one
// then delayed every start by a second.
static void starting_never_asks_virtual_devices(void) {
    begin(true);
    CHECK(hal_virtual_queries == 1);
    ON_QUEUE(dv_output_run(KEY, shm));
    ON_QUEUE(dv_output_run(KEY, NULL));
    hal_notify(dac.id, kAudioDevicePropertyLatency);
    dacs[1].transport = kAudioDeviceTransportTypeHDMI; // remembered, then forgotten
    hal_plug(1);
    hal_unplug(1);
    dacs[1].transport = kAudioDeviceTransportTypeUSB; // the ID now belongs to something else
    hal_plug(1);
    CHECK(last.count == 2 && hal_virtual_queries == 1);
    end();
}

static void leaves_volume_controls_alone(void) {
    for (int element = 0; element <= 2; element++) {
        hal_reset();
        dac.plugged = true, dac.volume_element = element;
        begin_prepared();
        CHECK(last.count == 0 && dac.buffer == 512); // not even touched
        end();
    }
    hal_reset();
    dac.plugged = true, dac.volume_element = 0, dac.volume_read_only = true; // shown but useless
    begin_prepared();
    CHECK(last.count == 1);
    dac.volume_read_only = false; // e.g. a firmware mode switch
    hal_notify(dac.id, kAudioDevicePropertyLatency);
    CHECK(last.count == 0 && !dac.created);
    end();
}

static void unusual_devices(void) {
    hal_reset();
    dac.plugged = true, dac.model = NULL; // falls back to the UID
    dac.rate_count = 1, dac.rates[0] = (AudioValueRange){8000, 96000}; // continuous
    dac.rate = 32000;
    dac.min_buffer = 48;
    begin_prepared();
    CHECK(!strcmp(first.key, "AppleUSBAudioEngine:SMSL:SMSL USB AUDIO:123320:1"));
    const double want[] = {44100, 48000, 88200, 96000, 32000};
    CHECK(first.rate_count == 5 && !memcmp(first.rates, want, sizeof want));
    CHECK(dac.buffer == 48 && first.safety == 2 * 48 + 13 + 16); // what the device really does
    end();

    hal_reset();
    dac.plugged = true, dac.max_buffer = 20, dac.rate_count = 30; // more rates than we carry
    for (int i = 0; i < 30; i++) dac.rates[i] = (AudioValueRange){1000 + i, 1000 + i};
    begin_prepared();
    CHECK(dac.buffer == 20 && first.rate_count == DV_MAX_RATES && first.rates[DV_MAX_RATES - 1] == 44100);
    end();

    hal_reset();
    dac.plugged = true, dac.fail_get = kAudioDevicePropertyBufferFrameSizeRange;
    char name[300] = "";
    for (int i = 0; i < 100; i++) strcat(name, "я"); // two bytes each: must not be cut in half
    dac.name = name;
    begin_prepared();
    CHECK(last.count == 1 && strlen(first.name) == 126 && dac.buffer == 32);
    end();
}

static void expect_all_rejected(int count) {
    for (int i = 0; i < count; i++) dacs[i].plugged = true;
    begin_prepared();
    CHECK(last.count == 0);
    end();
    CHECK(changes == 1 && reported.count == 0); // nor on a second look
}

static void rejects_what_it_cannot_play(void) {
    const UInt32 broken[] = {kAudioDevicePropertyTransportType, kAudioDevicePropertyDeviceUID,
                             kAudioDevicePropertyStreams, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyName,
                             kAudioDevicePropertyNominalSampleRate, kAudioDevicePropertyBufferFrameSize};
    hal_reset();
    for (int i = 0; i < 7; i++) dacs[i].fail_get = broken[i];
    expect_all_rejected(7);

    hal_reset();
    dacs[0].transport = kAudioDeviceTransportTypeHDMI;
    dacs[1].short_reads = true;
    dacs[2].streams = 0;
    dacs[3].streams = 2;
    dacs[4].rate = 0;
    dacs[5].name = "  ";
    dacs[6].format.mFormatID = 'ac-3';
    dacs[7].format.mFormatFlags = 0xc;
    dacs[8].format.mChannelsPerFrame = 8;
    dacs[9].format.mBytesPerFrame = 16;
    expect_all_rejected(10);
}

static void audio_server_restart(void) {
    begin(true);
    hal_notify(kAudioObjectSystemObject, kAudioHardwarePropertyServiceRestarted);
    CHECK(resets == 1);
    end();
}

int main(void) {
    q = dispatch_queue_create("helper", NULL);
    shm = aligned_alloc(DV_PAGE, sizeof *shm);
    shm2 = aligned_alloc(DV_PAGE, sizeof *shm);
    dv_shm_init(shm);
    dv_shm_init(shm2);
    RUN(buffer_sizes);
    RUN(finds_a_dac);
    RUN(runs_only_on_demand);
    RUN(pauses_without_a_click);
    RUN(recovers_from_exclusive_access);
    RUN(changes_rate);
    RUN(unplug_and_replug);
    RUN(several_dacs);
    RUN(identical_dacs_are_numbered);
    RUN(more_dacs_than_slots);
    RUN(keeps_trying);
    RUN(unknown_is_not_empty);
    RUN(starting_never_asks_virtual_devices);
    RUN(leaves_volume_controls_alone);
    RUN(unusual_devices);
    RUN(audio_server_restart);
    RUN(rejects_what_it_cannot_play);
    return 0;
}
