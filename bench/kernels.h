// Candidate implementations compared by `make bench`.
#pragma once
#include <stdint.h>
void scale_neon(float *restrict dst, const float *restrict src, uint32_t frames, float gain);
void ramp_neon(float *restrict dst, const float *restrict src, uint32_t frames, float gain, float step);
void scale_asm(float *restrict dst, const float *restrict src, uint32_t frames, float gain);
void ramp_asm(float *restrict dst, const float *restrict src, uint32_t frames, float gain, float step);
