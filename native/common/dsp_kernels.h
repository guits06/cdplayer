#ifndef CDPLAYER_DSP_KERNELS_H
#define CDPLAYER_DSP_KERNELS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sentinel meaning "do not touch this channel at all (100% bit-perfect bypass)". */
#define DSP_GAIN_BYPASS ((int32_t)-1)

/* Convert volume percentage (0..100) + mute flag to Q31 gain or DSP_GAIN_BYPASS.
 * Strictly returns DSP_GAIN_BYPASS only when !muted && vol_pct == 100. */
static inline int32_t dsp_vol_to_q31(int vol_pct, bool muted) {
    if (muted || vol_pct <= 0) return 0;
    if (vol_pct == 100) return DSP_GAIN_BYPASS;
    if (vol_pct > 100) return DSP_GAIN_BYPASS;
    return (int32_t)(((int64_t)vol_pct * 0x80000000LL) / 100LL);
}

/* --- Always-compiled C11 scalar reference implementations (0 UB, golden tests) --- */
void dsp_s16_to_s32_ref(const int16_t *__restrict src, int32_t *__restrict dst, size_t samples);
void dsp_pcm24le_to_s32_ref(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples);
void dsp_pcm24be_to_s32_ref(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples);
void dsp_gain_s32_stereo_q31_ref(int32_t *buf, size_t frames, int32_t gain_l_q31, int32_t gain_r_q31);
void dsp_plc_bridge_s32_ref(int32_t *dst, size_t frames, int32_t prev_l, int32_t prev_r, int32_t next_l, int32_t next_r);
void dsp_fade_out_const_s32_ref(int32_t *dst, size_t frames, int32_t last_l, int32_t last_r);
void dsp_fade_in_s32_ref(int32_t *buf, size_t frames);

/* --- Active optimized implementations (AArch64 .S on arm64, C11 ref on other arches) --- */
void dsp_s16_to_s32(const int16_t *__restrict src, int32_t *__restrict dst, size_t samples);
void dsp_pcm24le_to_s32(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples);
void dsp_pcm24be_to_s32(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples);
void dsp_gain_s32_stereo_q31(int32_t *buf, size_t frames, int32_t gain_l_q31, int32_t gain_r_q31);
void dsp_plc_bridge_s32(int32_t *dst, size_t frames, int32_t prev_l, int32_t prev_r, int32_t next_l, int32_t next_r);
void dsp_fade_out_const_s32(int32_t *dst, size_t frames, int32_t last_l, int32_t last_r);
void dsp_fade_in_s32(int32_t *buf, size_t frames);

#ifdef __cplusplus
}
#endif

#endif /* CDPLAYER_DSP_KERNELS_H */
