// Stereo gain kernels. dst and src must not overlap.
#pragma once
#include <stdint.h>

// dst = src * gain
void su1_dsp_scale(float *restrict dst, const float *restrict src, uint32_t frames, float gain);

// Frame i is multiplied by gain + step * (i + 1), same for both channels.
void su1_dsp_ramp(float *restrict dst, const float *restrict src, uint32_t frames, float gain, float step);
