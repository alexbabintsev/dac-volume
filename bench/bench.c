#include <mach/mach_time.h>
#include <math.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernels.h"
#include "su1_dsp.h"
#include "su1_shm.h"

typedef void (*scale_fn)(float *restrict, const float *restrict, uint32_t, float);
typedef void (*ramp_fn)(float *restrict, const float *restrict, uint32_t, float, float);

static float src[8192] __attribute__((aligned(128))), dst[8192] __attribute__((aligned(128)));
static double ns_per_tick;

// Best of many short runs: the least disturbed measurement.
#define BEST(result, expr)                                              \
    do {                                                                \
        double best = 1e9;                                              \
        for (int r = 0; r < 3000; r++) {                                \
            uint64_t t = mach_absolute_time();                          \
            for (int k = 0; k < 200; k++) {                             \
                expr;                                                   \
                __asm__ volatile("" ::: "memory");                      \
            }                                                           \
            double ns_ = (double)(mach_absolute_time() - t) * ns_per_tick / 200; \
            if (ns_ < best) best = ns_;                                  \
        }                                                               \
        result = best;                                                  \
    } while (0)

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    ns_per_tick = (double)tb.numer / tb.denom;
    for (int i = 0; i < 8192; i++) src[i] = sinf((float)i * 0.01f);

    const char *names[] = {"C", "NEON", "asm"};
    scale_fn scales[] = {su1_dsp_scale, scale_neon, scale_asm};
    ramp_fn ramps[] = {su1_dsp_ramp, ramp_neon, ramp_asm};
    const uint32_t sizes[] = {14, 64, 256, 1024};

    printf("%-8s %-6s", "kernel", "impl");
    for (int s = 0; s < 4; s++) printf("%7u fr", sizes[s]);
    printf("   (ns per block)\n");
    for (int i = 0; i < 3; i++) {
        printf("%-8s %-6s", "scale", names[i]);
        for (int s = 0; s < 4; s++) { double ns; BEST(ns, scales[i](dst, src, sizes[s], 0.3f)); printf("%10.1f", ns); }
        printf("\n");
    }
    for (int i = 0; i < 3; i++) {
        printf("%-8s %-6s", "ramp", names[i]);
        for (int s = 0; s < 4; s++) { double ns; BEST(ns, ramps[i](dst, src, sizes[s], 0.3f, 1e-4f)); printf("%10.1f", ns); }
        printf("\n");
    }

    su1_shm *shm = aligned_alloc(SU1_PAGE, sizeof *shm);
    su1_shm_init(shm);
    su1_fader f;
    su1_gain_set(shm, 0.3f);
    su1_fader_init(&f, 0.3f, 441);
    uint64_t at = 0;
    double ns;
    BEST(ns, (su1_ring_write(shm, 1, at, src, 64), su1_ring_read(shm, 1, at, &f, dst, 64), at += 64));
    printf("\nwhole path, 64 frames (write + read with gain): %.1f ns = %.5f%% of one core at 44.1 kHz\n", ns,
           ns / (64 / 44100.0 * 1e9) * 100);
    return 0;
}
