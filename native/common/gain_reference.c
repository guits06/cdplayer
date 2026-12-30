#include "dsp_kernels.h"

/* Exact scalar semantics of ARMv8-A SQDMULH (Signed Saturating Doubling Multiply High):
 * result = SignedSat32((2 * (int64_t)a * (int64_t)b) >> 32).
 * Uses arithmetic right shift (floor division by 2^32) matching ARMv8 SQDMULH bit-for-bit. */
static inline int32_t q31_sqdmulh_scalar(int32_t a, int32_t b) {
    if (a == INT32_MIN && b == INT32_MIN) {
        return INT32_MAX;
    }
    int64_t prod = 2LL * (int64_t)a * (int64_t)b;
    /* Portable exact arithmetic right shift by 32 (floor toward -infinity). */
    int64_t hi = (prod >= 0) ? (prod >> 32) : ~((~prod) >> 32);
    return (int32_t)hi;
}

void dsp_gain_s32_stereo_q31_ref(int32_t *buf, size_t frames, int32_t gain_l_q31, int32_t gain_r_q31) {
    if (gain_l_q31 == DSP_GAIN_BYPASS && gain_r_q31 == DSP_GAIN_BYPASS) {
        return;
    }
    for (size_t f = 0; f < frames; f++) {
        if (gain_l_q31 != DSP_GAIN_BYPASS) {
            buf[f * 2U + 0U] = q31_sqdmulh_scalar(buf[f * 2U + 0U], gain_l_q31);
        }
        if (gain_r_q31 != DSP_GAIN_BYPASS) {
            buf[f * 2U + 1U] = q31_sqdmulh_scalar(buf[f * 2U + 1U], gain_r_q31);
        }
    }
}

#if !defined(__aarch64__)
void dsp_gain_s32_stereo_q31(int32_t *buf, size_t frames, int32_t gain_l_q31, int32_t gain_r_q31) {
    dsp_gain_s32_stereo_q31_ref(buf, frames, gain_l_q31, gain_r_q31);
}
#endif
