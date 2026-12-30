/*
 * AArch64 NEON bit-exact S16_LE -> S32_LE MSB-aligned converter
 * Tuned for ARM Cortex-A53: 16 samples/iter (32 B in -> 64 B out), single subs+b.ne branch.
 *
 * Signature:
 *   void dsp_s16_to_s32(const int16_t *src, int32_t *dst, size_t samples);
 *   x0 = src, x1 = dst, x2 = samples
 */
    .arch armv8-a
    .text
    .align 4
    .global dsp_s16_to_s32
    .type dsp_s16_to_s32, %function

dsp_s16_to_s32:
    and     x3, x2, #-16
    cbz     x3, .Ls16_tail8
    and     x2, x2, #15

    .p2align 4
.Ls16_loop16:
    ldp     q0, q1, [x0], #32
    subs    x3, x3, #16
    shll2   v2.4s, v0.8h, #16
    shll    v0.4s, v0.4h, #16
    shll2   v3.4s, v1.8h, #16
    shll    v1.4s, v1.4h, #16
    stp     q0, q2, [x1], #32
    stp     q1, q3, [x1], #32
    b.ne    .Ls16_loop16

.Ls16_tail8:
    cmp     x2, #8
    b.lo    .Ls16_tail1
    ldr     q0, [x0], #16
    shll2   v2.4s, v0.8h, #16
    shll    v0.4s, v0.4h, #16
    stp     q0, q2, [x1], #32
    sub     x2, x2, #8

.Ls16_tail1:
    cbz     x2, .Ls16_done
.Ls16_scalar:
    ldrh    w3, [x0], #2
    lsl     w3, w3, #16
    str     w3, [x1], #4
    subs    x2, x2, #1
    b.ne    .Ls16_scalar

.Ls16_done:
    ret
    .size dsp_s16_to_s32, .-dsp_s16_to_s32

    .section .note.GNU-stack,"",%progbits
