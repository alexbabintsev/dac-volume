#include "su1_dsp.h"

// Plain C on purpose: clang vectorises these loops, and `make bench` shows the
// steady-state kernel is as fast as hand-written arm64 assembly.

void su1_dsp_scale(float *restrict dst, const float *restrict src, uint32_t frames, float gain) {
    for (uint32_t i = 0; i < frames * 2; i++) dst[i] = src[i] * gain;
}

void su1_dsp_ramp(float *restrict dst, const float *restrict src, uint32_t frames, float gain, float step) {
    for (uint32_t i = 0; i < frames; i++) {
        float g = gain + step * (float)(i + 1);
        dst[2 * i] = src[2 * i] * g;
        dst[2 * i + 1] = src[2 * i + 1] * g;
    }
}
