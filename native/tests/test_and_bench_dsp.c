#define _POSIX_C_SOURCE 200809L
#include "../common/dsp_kernels.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t xorshift32(uint32_t *st) {
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x;
    return x;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int test_s16(void) {
    /* Exhaustive test over ALL 65,536 int16_t values */
    int16_t *in = malloc(65536 * sizeof(int16_t));
    int32_t *ref = malloc(65536 * sizeof(int32_t));
    int32_t *opt = malloc(65536 * sizeof(int32_t));
    if (!in || !ref || !opt) return 1;

    for (int i = 0; i < 65536; i++) {
        in[i] = (int16_t)(i - 32768);
    }

    size_t lens[] = {0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 47, 48, 49, 1024, 1025, 65536};
    for (size_t k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        size_t n = lens[k];
        memset(ref, 0xAA, 65536 * sizeof(int32_t));
        memset(opt, 0xAA, 65536 * sizeof(int32_t));
        dsp_s16_to_s32_ref(in, ref, n);
        dsp_s16_to_s32(in, opt, n);
        if (memcmp(ref, opt, 65536 * sizeof(int32_t)) != 0) {
            fprintf(stderr, "FAIL test_s16 at n=%zu\n", n);
            return 1;
        }
    }

    free(in);
    free(ref);
    free(opt);
    printf("PASS test_s16 (exhaustive 65,536 int16 values + 19 lengths, memcmp == 0)\n");
    return 0;
}

static int test_pcm24(void) {
    const size_t N = 100000;
    uint8_t *in = malloc(N * 3);
    int32_t *ref = malloc(N * sizeof(int32_t));
    int32_t *opt = malloc(N * sizeof(int32_t));
    if (!in || !ref || !opt) return 1;

    /* Edge patterns first */
    const uint8_t edges[][3] = {
        {0x00, 0x00, 0x00},
        {0xFF, 0xFF, 0xFF},
        {0x00, 0x00, 0x80},
        {0xFF, 0xFF, 0x7F},
        {0x01, 0x00, 0x00},
        {0x80, 0x00, 0x00},
        {0x12, 0x34, 0x56},
        {0xFE, 0xDC, 0xBA},
    };
    size_t n_edges = sizeof(edges) / sizeof(edges[0]);
    for (size_t i = 0; i < n_edges; i++) {
        memcpy(in + i * 3, edges[i], 3);
    }
    uint32_t rng = 0x12345678U;
    for (size_t i = n_edges * 3; i < N * 3; i++) {
        in[i] = (uint8_t)(xorshift32(&rng) & 0xFFU);
    }

    size_t lens[] = {0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 480, 481, N};
    for (size_t k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        size_t n = lens[k];
        memset(ref, 0x55, N * sizeof(int32_t));
        memset(opt, 0x55, N * sizeof(int32_t));
        dsp_pcm24le_to_s32_ref(in, ref, n);
        dsp_pcm24le_to_s32(in, opt, n);
        if (memcmp(ref, opt, N * sizeof(int32_t)) != 0) {
            fprintf(stderr, "FAIL test_pcm24le at n=%zu\n", n);
            return 1;
        }
        memset(ref, 0x55, N * sizeof(int32_t));
        memset(opt, 0x55, N * sizeof(int32_t));
        dsp_pcm24be_to_s32_ref(in, ref, n);
        dsp_pcm24be_to_s32(in, opt, n);
        if (memcmp(ref, opt, N * sizeof(int32_t)) != 0) {
            fprintf(stderr, "FAIL test_pcm24be at n=%zu\n", n);
            return 1;
        }
    }

    free(in);
    free(ref);
    free(opt);
    printf("PASS test_pcm24 (LE + BE, edge patterns + 100,000 samples + 16 lengths, memcmp == 0)\n");
    return 0;
}

static int test_gain(void) {
    const size_t F = 1029;
    int32_t *orig = malloc(F * 2 * sizeof(int32_t));
    int32_t *ref = malloc(F * 2 * sizeof(int32_t));
    int32_t *opt = malloc(F * 2 * sizeof(int32_t));
    if (!orig || !ref || !opt) return 1;

    orig[0] = INT32_MIN; orig[1] = INT32_MAX;
    orig[2] = -1;        orig[3] = 1;
    orig[4] = 0;         orig[5] = -65536;
    uint32_t rng = 0xDEADBEEFU;
    for (size_t i = 6; i < F * 2; i++) {
        orig[i] = (int32_t)xorshift32(&rng);
    }

    const int vols[][4] = {
        {100, 100, 0, 0}, /* pure bit-perfect bypass */
        {100,  50, 0, 0}, /* L bypass, R scaled */
        { 50, 100, 0, 0}, /* L scaled, R bypass */
        { 75,  25, 0, 0}, /* both scaled */
        {100, 100, 1, 0}, /* L muted, R bypass */
        {100, 100, 0, 1}, /* L bypass, R muted */
        {  0,   0, 0, 0}, /* both zero */
        { 99,   1, 0, 0}, /* extreme non-unity */
    };
    size_t flens[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 240, 1024, F};

    for (size_t c = 0; c < sizeof(vols) / sizeof(vols[0]); c++) {
        int32_t gl = dsp_vol_to_q31(vols[c][0], vols[c][2] != 0);
        int32_t gr = dsp_vol_to_q31(vols[c][1], vols[c][3] != 0);
        for (size_t k = 0; k < sizeof(flens) / sizeof(flens[0]); k++) {
            size_t nf = flens[k];
            memcpy(ref, orig, F * 2 * sizeof(int32_t));
            memcpy(opt, orig, F * 2 * sizeof(int32_t));
            dsp_gain_s32_stereo_q31_ref(ref, nf, gl, gr);
            dsp_gain_s32_stereo_q31(opt, nf, gl, gr);
            if (memcmp(ref, opt, F * 2 * sizeof(int32_t)) != 0) {
                fprintf(stderr, "FAIL test_gain case=%zu frames=%zu\n", c, nf);
                return 1;
            }
            if (c == 0 && memcmp(orig, opt, F * 2 * sizeof(int32_t)) != 0) {
                fprintf(stderr, "FAIL test_gain bypass modified samples!\n");
                return 1;
            }
        }
    }

    free(orig);
    free(ref);
    free(opt);
    printf("PASS test_gain (bypass 100%% + L/R/mute/Q31 combinations, memcmp == 0)\n");
    return 0;
}

static int test_plc_and_fades(void) {
    const size_t F = 515;
    int32_t *orig = malloc(F * 2 * sizeof(int32_t));
    int32_t *ref = malloc(F * 2 * sizeof(int32_t));
    int32_t *opt = malloc(F * 2 * sizeof(int32_t));
    if (!orig || !ref || !opt) return 1;

    uint32_t rng = 0xCAFEBABEU;
    for (size_t i = 0; i < F * 2; i++) orig[i] = (int32_t)xorshift32(&rng);

    size_t flens[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 96, 240, 480, F};
    for (size_t k = 0; k < sizeof(flens) / sizeof(flens[0]); k++) {
        size_t nf = flens[k];
        memset(ref, 0x33, F * 2 * sizeof(int32_t));
        memset(opt, 0x33, F * 2 * sizeof(int32_t));
        dsp_plc_bridge_s32_ref(ref, nf, INT32_MIN, 123456789, INT32_MAX, -987654321);
        dsp_plc_bridge_s32(opt, nf, INT32_MIN, 123456789, INT32_MAX, -987654321);
        if (memcmp(ref, opt, F * 2 * sizeof(int32_t)) != 0) {
            fprintf(stderr, "FAIL test_plc_bridge nf=%zu\n", nf);
            return 1;
        }
        memset(ref, 0x44, F * 2 * sizeof(int32_t));
        memset(opt, 0x44, F * 2 * sizeof(int32_t));
        dsp_fade_out_const_s32_ref(ref, nf, -700000000, 900000000);
        dsp_fade_out_const_s32(opt, nf, -700000000, 900000000);
        if (memcmp(ref, opt, F * 2 * sizeof(int32_t)) != 0) {
            fprintf(stderr, "FAIL test_fade_out nf=%zu\n", nf);
            return 1;
        }
        memcpy(ref, orig, F * 2 * sizeof(int32_t));
        memcpy(opt, orig, F * 2 * sizeof(int32_t));
        dsp_fade_in_s32_ref(ref, nf);
        dsp_fade_in_s32(opt, nf);
        if (memcmp(ref, opt, F * 2 * sizeof(int32_t)) != 0) {
            fprintf(stderr, "FAIL test_fade_in nf=%zu\n", nf);
            return 1;
        }
    }

    free(orig);
    free(ref);
    free(opt);
    printf("PASS test_plc_and_fades (PLC bridge + fade-out + fade-in Q31, memcmp == 0)\n");
    return 0;
}

static void run_bench(void) {
    const size_t FRAMES = 1024;
    const size_t SAMPLES = FRAMES * 2;
    const int ITERS = 20000;

    int16_t *s16 = malloc(SAMPLES * sizeof(int16_t));
    uint8_t *s24 = malloc(SAMPLES * 3);
    int32_t *s32 = malloc(SAMPLES * sizeof(int32_t));
    if (!s16 || !s24 || !s32) return;
    memset(s16, 0x3A, SAMPLES * sizeof(int16_t));
    memset(s24, 0x5C, SAMPLES * 3);
    memset(s32, 0x12, SAMPLES * sizeof(int32_t));

    uint64_t t0, t1, t2;

    t0 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_s16_to_s32_ref(s16, s32, SAMPLES);
    t1 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_s16_to_s32(s16, s32, SAMPLES);
    t2 = now_ns();
    printf("BENCH S16->S32 (%zu samples x %d): C_ref=%.1f ns/batch | ASM=%.1f ns/batch | speedup=%.2fx\n",
           SAMPLES, ITERS, (double)(t1 - t0) / ITERS, (double)(t2 - t1) / ITERS,
           (double)(t1 - t0) / (double)(t2 - t1));

    t0 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_pcm24le_to_s32_ref(s24, s32, SAMPLES);
    t1 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_pcm24le_to_s32(s24, s32, SAMPLES);
    t2 = now_ns();
    printf("BENCH PCM24_LE->S32 (%zu samples x %d): C_ref=%.1f ns/batch | ASM=%.1f ns/batch | speedup=%.2fx\n",
           SAMPLES, ITERS, (double)(t1 - t0) / ITERS, (double)(t2 - t1) / ITERS,
           (double)(t1 - t0) / (double)(t2 - t1));

    t0 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_pcm24be_to_s32_ref(s24, s32, SAMPLES);
    t1 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_pcm24be_to_s32(s24, s32, SAMPLES);
    t2 = now_ns();
    printf("BENCH PCM24_BE->S32 (%zu samples x %d): C_ref=%.1f ns/batch | ASM=%.1f ns/batch | speedup=%.2fx\n",
           SAMPLES, ITERS, (double)(t1 - t0) / ITERS, (double)(t2 - t1) / ITERS,
           (double)(t1 - t0) / (double)(t2 - t1));

    int32_t gl = dsp_vol_to_q31(70, false);
    int32_t gr = dsp_vol_to_q31(85, false);
    t0 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_gain_s32_stereo_q31_ref(s32, FRAMES, gl, gr);
    t1 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_gain_s32_stereo_q31(s32, FRAMES, gl, gr);
    t2 = now_ns();
    printf("BENCH GAIN_Q31 (%zu frames x %d): C_ref=%.1f ns/batch | ASM=%.1f ns/batch | speedup=%.2fx\n",
           FRAMES, ITERS, (double)(t1 - t0) / ITERS, (double)(t2 - t1) / ITERS,
           (double)(t1 - t0) / (double)(t2 - t1));

    t0 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_plc_bridge_s32_ref(s32, 480, -500000000, 400000000, 600000000, -300000000);
    t1 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_plc_bridge_s32(s32, 480, -500000000, 400000000, 600000000, -300000000);
    t2 = now_ns();
    printf("BENCH PLC_BRIDGE (480 frames x %d): C_ref=%.1f ns/batch | ASM=%.1f ns/batch | speedup=%.2fx\n",
           ITERS, (double)(t1 - t0) / ITERS, (double)(t2 - t1) / ITERS,
           (double)(t1 - t0) / (double)(t2 - t1));

    t0 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_fade_in_s32_ref(s32, 480);
    t1 = now_ns();
    for (int i = 0; i < ITERS; i++) dsp_fade_in_s32(s32, 480);
    t2 = now_ns();
    printf("BENCH FADE_IN (480 frames x %d): C_ref=%.1f ns/batch | ASM=%.1f ns/batch | speedup=%.2fx\n",
           ITERS, (double)(t1 - t0) / ITERS, (double)(t2 - t1) / ITERS,
           (double)(t1 - t0) / (double)(t2 - t1));

    free(s16);
    free(s24);
    free(s32);
}

int main(void) {
    if (test_s16() != 0) return 1;
    if (test_pcm24() != 0) return 1;
    if (test_gain() != 0) return 1;
    if (test_plc_and_fades() != 0) return 1;
    run_bench();
    return 0;
}
