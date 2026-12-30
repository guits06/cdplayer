#include "dsp_kernels.h"

static inline int32_t plc_sqdmulh_scalar(int32_t a, int32_t b) {
    if (a == INT32_MIN && b == INT32_MIN) {
        return INT32_MAX;
    }
    int64_t prod = 2LL * (int64_t)a * (int64_t)b;
    int64_t hi = (prod >= 0) ? (prod >> 32) : ~((~prod) >> 32);
    return (int32_t)hi;
}

static inline int32_t plc_sqadd_scalar(int32_t a, int32_t b) {
    int64_t s = (int64_t)a + (int64_t)b;
    if (s > INT32_MAX) return INT32_MAX;
    if (s < INT32_MIN) return INT32_MIN;
    return (int32_t)s;
}

void dsp_plc_bridge_s32_ref(
    int32_t *dst,
    size_t frames,
    int32_t prev_l,
    int32_t prev_r,
    int32_t next_l,
    int32_t next_r
) {
    if (frames == 0) return;
    int32_t step = (int32_t)(0x80000000ULL / (uint64_t)(frames + 1U));
    int32_t t = step;
    for (size_t i = 0; i < frames; i++) {
        int32_t inv = 0x7FFFFFFF - t;
        int32_t l = plc_sqadd_scalar(plc_sqdmulh_scalar(prev_l, inv), plc_sqdmulh_scalar(next_l, t));
        int32_t r = plc_sqadd_scalar(plc_sqdmulh_scalar(prev_r, inv), plc_sqdmulh_scalar(next_r, t));
        dst[i * 2U + 0U] = l;
        dst[i * 2U + 1U] = r;
        t += step;
    }
}

void dsp_fade_out_const_s32_ref(int32_t *dst, size_t frames, int32_t last_l, int32_t last_r) {
    if (frames == 0) return;
    int32_t step = (int32_t)(0x7FFFFFFFULL / (uint64_t)frames);
    int32_t g = 0x7FFFFFFF;
    for (size_t i = 0; i < frames; i++) {
        dst[i * 2U + 0U] = plc_sqdmulh_scalar(last_l, g);
        dst[i * 2U + 1U] = plc_sqdmulh_scalar(last_r, g);
        g -= step;
    }
}

void dsp_fade_in_s32_ref(int32_t *buf, size_t frames) {
    if (frames == 0) return;
    int32_t step = (int32_t)(0x7FFFFFFFULL / (uint64_t)frames);
    int32_t g = step;
    for (size_t i = 0; i < frames; i++) {
        buf[i * 2U + 0U] = plc_sqdmulh_scalar(buf[i * 2U + 0U], g);
        buf[i * 2U + 1U] = plc_sqdmulh_scalar(buf[i * 2U + 1U], g);
        g += step;
    }
}

#if !defined(__aarch64__)
void dsp_plc_bridge_s32(
    int32_t *dst,
    size_t frames,
    int32_t prev_l,
    int32_t prev_r,
    int32_t next_l,
    int32_t next_r
) {
    dsp_plc_bridge_s32_ref(dst, frames, prev_l, prev_r, next_l, next_r);
}

void dsp_fade_out_const_s32(int32_t *dst, size_t frames, int32_t last_l, int32_t last_r) {
    dsp_fade_out_const_s32_ref(dst, frames, last_l, last_r);
}

void dsp_fade_in_s32(int32_t *buf, size_t frames) {
    dsp_fade_in_s32_ref(buf, frames);
}
#endif
