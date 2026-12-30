#include "dsp_kernels.h"

/* C11 UB-free bit-exact S16_LE -> S32_LE MSB alignment (bits [31:16] = src, [15:0] = 0). */
void dsp_s16_to_s32_ref(const int16_t *__restrict src, int32_t *__restrict dst, size_t samples) {
    for (size_t i = 0; i < samples; i++) {
        dst[i] = (int32_t)((uint32_t)(uint16_t)src[i] << 16);
    }
}

/* Bit-exact 24-bit little-endian -> S32_LE MSB alignment (bits [31:8] = src, [7:0] = 0). */
void dsp_pcm24le_to_s32_ref(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples) {
    for (size_t i = 0; i < samples; i++) {
        const uint8_t *p = src + i * 3U;
        uint32_t u = ((uint32_t)p[0] << 8)
                   | ((uint32_t)p[1] << 16)
                   | ((uint32_t)p[2] << 24);
        dst[i] = (int32_t)u;
    }
}

/* Bit-exact 24-bit big-endian (RFC 3190 RTP L24) -> S32_LE MSB alignment. */
void dsp_pcm24be_to_s32_ref(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples) {
    for (size_t i = 0; i < samples; i++) {
        const uint8_t *p = src + i * 3U;
        uint32_t u = ((uint32_t)p[0] << 24)
                   | ((uint32_t)p[1] << 16)
                   | ((uint32_t)p[2] << 8);
        dst[i] = (int32_t)u;
    }
}

#if !defined(__aarch64__)
void dsp_s16_to_s32(const int16_t *__restrict src, int32_t *__restrict dst, size_t samples) {
    dsp_s16_to_s32_ref(src, dst, samples);
}

void dsp_pcm24le_to_s32(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples) {
    dsp_pcm24le_to_s32_ref(src, dst, samples);
}

void dsp_pcm24be_to_s32(const uint8_t *__restrict src, int32_t *__restrict dst, size_t samples) {
    dsp_pcm24be_to_s32_ref(src, dst, samples);
}
#endif
