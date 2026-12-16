// A real DAC, the real Core Audio clock, digital silence only: the volume is pinned
// to zero, while the ring still carries data so that late blocks are counted.
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <mach/thread_act.h>
#include <mach/mach_init.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>

#include "fake_host.h"
#include "../src/plugin/plugin.c" // for a look at its shared memory
#include "output.h"
#include "server.h"
#include "test.h"

#define D host_driver
#define OUT kAudioObjectPropertyScopeOutput

static xpc_connection_t listener;
static xpc_connection_t connect_helper(dispatch_queue_t queue) {
    xpc_endpoint_t e = xpc_endpoint_create(listener);
    xpc_connection_t c = xpc_connection_create_from_endpoint(e);
    xpc_connection_set_target_queue(c, queue);
    xpc_release(e);
    return c;
}
static void on_reset(void) {}

static double cpu_seconds(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

static void go_realtime(double period_ticks) {
    thread_time_constraint_policy_data_t p = {(uint32_t)period_ticks, (uint32_t)(period_ticks * 0.1),
                                              (uint32_t)(period_ticks * 0.5), 1};
    thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p,
                      THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

int main(int argc, char **argv) {
    const double seconds = argc > 1 ? atof(argv[1]) : 10;
    const uint32_t frames = argc > 2 ? (uint32_t)atoi(argv[2]) : 512;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    const double ticks = 1e9 * tb.denom / tb.numer;

    dispatch_queue_t q = dispatch_queue_create("helper", NULL);
    listener = xpc_connection_create(NULL, q);
    dispatch_sync(q, ^{ dv_server_start(listener, q, on_reset); });
    dv_link_connect = connect_helper;

    __block dv_list list;
    dispatch_sync(q, ^{ dv_output_list(&list); });
    if (!list.count) { puts("no suitable USB DAC connected"); return 2; }
    for (uint32_t i = 0; i < list.count; i++)
        printf("  %s [%s], %u rates\n", list.devices[i].name, list.devices[i].key, list.devices[i].rate_count);
    // The first DAC wakes up muted.
    const void *mute = CFSTR("mute"), *yes = kCFBooleanTrue;
    const void *key = CFStringCreateWithCString(NULL, list.devices[0].key, kCFStringEncodingUTF8);
    const void *state = CFDictionaryCreate(NULL, &mute, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    host_storage = CFDictionaryCreate(NULL, &key, &state, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    host_load();
    for (int i = 0; i < 2000 && !host_device_count(); i++) usleep(1000);
    CHECK(host_device_count() > 0 && host_u32(5, kAudioBooleanControlPropertyValue, OUT) == 1);
    CHECK(dv_gain_get(g.slots[0].shm) == 0);

    const double rate = host_f64(2, kAudioDevicePropertyNominalSampleRate);
    const uint32_t safety = host_u32(2, kAudioDevicePropertySafetyOffset, OUT);
    printf("  %.0f Hz, DAC buffer %u, safety offset %u frames = %.2f ms, host buffer %u\n", rate, dv_buffer_frames(rate),
           safety, safety / rate * 1000, frames);

    for (int i = 0; i < 5; i++) { // pauses: the stream goes on, so only the first start is a cold one
        uint64_t t0 = mach_absolute_time();
        CHECK((*D)->StartIO(D, 2, 1) == noErr);
        printf("  %s: DAC clock ready after %.1f ms\n", i ? "resume" : "start", (double)(mach_absolute_time() - t0) / ticks * 1000);
        if (i == 4) break;
        usleep(300000);
        (*D)->StopIO(D, 2, 1);
        usleep(700000);
    }
    const uint64_t missed0 = atomic_load(&g.slots[0].shm->s_missed_frames), cycles0 = atomic_load(&g.slots[0].shm->s_cycles);

    float *block = malloc(frames * 8);
    for (uint32_t i = 0; i < frames * 2; i++) block[i] = 0.5f;
    Float64 zs;
    UInt64 zh, seed, seed0;
    (*D)->GetZeroTimeStamp(D, 2, 1, &zs, &zh, &seed0);
    go_realtime(ticks / rate * frames);
    double tpf = ticks / rate;
    uint64_t v = (uint64_t)((double)(mach_absolute_time() - zh) / tpf) + safety + 2 * frames;
    uint64_t end = v + (uint64_t)(seconds * rate), prev_zh = zh;
    double prev_zs = zs, cpu = cpu_seconds();
    while (v < end) {
        (*D)->GetZeroTimeStamp(D, 2, 1, &zs, &zh, &seed);
        if (zs > prev_zs) tpf = (double)(zh - prev_zh) / (zs - prev_zs), prev_zs = zs, prev_zh = zh;
        // Deliver at the very last moment the safety offset allows: the worst case.
        mach_wait_until(zh + (uint64_t)(int64_t)(((double)v - safety - zs) * tpf));
        AudioServerPlugInIOCycleInfo c = {.mOutputTime.mSampleTime = (double)v};
        (*D)->DoIOOperation(D, 2, 3, 1, kAudioServerPlugInIOOperationWriteMix, frames, &c, block, NULL);
        v += frames;
    }
    cpu = cpu_seconds() - cpu;
    uint64_t missed = atomic_load(&g.slots[0].shm->s_missed_frames) - missed0, cycles = atomic_load(&g.slots[0].shm->s_cycles) - cycles0;
    (*D)->StopIO(D, 2, 1);
    usleep(100000);
    printf("  measured rate %.3f Hz, %llu DAC cycles, %llu late frames, timeline restarts %llu, CPU %.2f%%\n", ticks / tpf,
           cycles, missed, seed - seed0, cpu / seconds * 100);
    free(block);
    dispatch_sync(q, ^{ dv_output_shutdown(); });
    CHECK(seed == seed0);
    return missed ? 1 : 0;
}
