#include <arm_neon.h>

#include "kernels.h"

void scale_neon(float *restrict dst, const float *restrict src, uint32_t frames, float gain) {
    uint32_t n = frames * 2;
    for (; n >= 16; n -= 16, src += 16, dst += 16) {
        float32x4x4_t v = vld1q_f32_x4(src);
        v.val[0] = vmulq_n_f32(v.val[0], gain);
        v.val[1] = vmulq_n_f32(v.val[1], gain);
        v.val[2] = vmulq_n_f32(v.val[2], gain);
        v.val[3] = vmulq_n_f32(v.val[3], gain);
        vst1q_f32_x4(dst, v);
    }
    for (; n; n--) *dst++ = *src++ * gain;
}

void ramp_neon(float *restrict dst, const float *restrict src, uint32_t frames, float gain, float step) {
    static const float k0[4] = {1, 1, 2, 2}, k1[4] = {3, 3, 4, 4}, k2[4] = {5, 5, 6, 6}, k3[4] = {7, 7, 8, 8};
    const float32x4_t o0 = vld1q_f32(k0), o1 = vld1q_f32(k1), o2 = vld1q_f32(k2), o3 = vld1q_f32(k3);
    uint32_t i = 0;
    for (; i + 8 <= frames; i += 8, src += 16, dst += 16) {
        float32x4_t base = vdupq_n_f32((float)i), g = vdupq_n_f32(gain);
        float32x4x4_t v = vld1q_f32_x4(src);
        v.val[0] = vmulq_f32(v.val[0], vfmaq_n_f32(g, vaddq_f32(base, o0), step));
        v.val[1] = vmulq_f32(v.val[1], vfmaq_n_f32(g, vaddq_f32(base, o1), step));
        v.val[2] = vmulq_f32(v.val[2], vfmaq_n_f32(g, vaddq_f32(base, o2), step));
        v.val[3] = vmulq_f32(v.val[3], vfmaq_n_f32(g, vaddq_f32(base, o3), step));
        vst1q_f32_x4(dst, v);
    }
    for (; i < frames; i++, src += 2, dst += 2) {
        float g = __builtin_fmaf(step, (float)(i + 1), gain);
        dst[0] = src[0] * g;
        dst[1] = src[1] * g;
    }
}
