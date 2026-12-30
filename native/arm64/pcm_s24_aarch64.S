/*
 * AArch64 NEON bit-exact PCM24_LE and PCM24_BE (RFC 3190 RTP L24) -> S32_LE unpackers
 * Tuned for ARM Cortex-A53: loads 48 bytes (16 samples) via contiguous ld1 and unpacks
 * into 4x128-bit S32_LE vectors with only 4 tbl instructions (0xFF inserts 0x00 LSB).
 *
 * Signatures:
 *   void dsp_pcm24le_to_s32(const uint8_t *src, int32_t *dst, size_t samples);
 *   void dsp_pcm24be_to_s32(const uint8_t *src, int32_t *dst, size_t samples);
 *   x0 = src, x1 = dst, x2 = samples
 */
    .arch armv8-a
    .section .rodata
    .align 4

.Ltbl_pcm24le:
    .byte 0xFF,  0,  1,  2,  0xFF,  3,  4,  5,  0xFF,  6,  7,  8,  0xFF,  9, 10, 11
    .byte 0xFF, 12, 13, 14,  0xFF, 15, 16, 17,  0xFF, 18, 19, 20,  0xFF, 21, 22, 23
    .byte 0xFF, 24, 25, 26,  0xFF, 27, 28, 29,  0xFF, 30, 31, 32,  0xFF, 33, 34, 35
    .byte 0xFF, 36, 37, 38,  0xFF, 39, 40, 41,  0xFF, 42, 43, 44,  0xFF, 45, 46, 47

.Ltbl_pcm24be:
    .byte 0xFF,  2,  1,  0,  0xFF,  5,  4,  3,  0xFF,  8,  7,  6,  0xFF, 11, 10,  9
    .byte 0xFF, 14, 13, 12,  0xFF, 17, 16, 15,  0xFF, 20, 19, 18,  0xFF, 23, 22, 21
    .byte 0xFF, 26, 25, 24,  0xFF, 29, 28, 27,  0xFF, 32, 31, 30,  0xFF, 35, 34, 33
    .byte 0xFF, 38, 37, 36,  0xFF, 41, 40, 39,  0xFF, 44, 43, 42,  0xFF, 47, 46, 45

    .text
    .align 4
    .global dsp_pcm24le_to_s32
    .type dsp_pcm24le_to_s32, %function

dsp_pcm24le_to_s32:
    cmp     x2, #16
    b.lo    .L24le_tail

    adrp    x3, .Ltbl_pcm24le
    add     x3, x3, :lo12:.Ltbl_pcm24le
    ldp     q16, q17, [x3]
    ldp     q18, q19, [x3, #32]

    .p2align 4
.L24le_loop16:
    ld1     {v0.16b, v1.16b, v2.16b}, [x0], #48
    tbl     v4.16b, {v0.16b, v1.16b, v2.16b}, v16.16b
    tbl     v5.16b, {v0.16b, v1.16b, v2.16b}, v17.16b
    tbl     v6.16b, {v0.16b, v1.16b, v2.16b}, v18.16b
    tbl     v7.16b, {v0.16b, v1.16b, v2.16b}, v19.16b
    stp     q4, q5, [x1], #32
    stp     q6, q7, [x1], #32
    sub     x2, x2, #16
    cmp     x2, #16
    b.hs    .L24le_loop16

.L24le_tail:
    cbz     x2, .L24le_done
.L24le_scalar:
    ldrb    w3, [x0]
    ldrb    w4, [x0, #1]
    ldrb    w5, [x0, #2]
    add     x0, x0, #3
    lsl     w3, w3, #8
    orr     w3, w3, w4, lsl #16
    orr     w3, w3, w5, lsl #24
    str     w3, [x1], #4
    subs    x2, x2, #1
    b.ne    .L24le_scalar

.L24le_done:
    ret
    .size dsp_pcm24le_to_s32, .-dsp_pcm24le_to_s32

    .align 4
    .global dsp_pcm24be_to_s32
    .type dsp_pcm24be_to_s32, %function

dsp_pcm24be_to_s32:
    cmp     x2, #16
    b.lo    .L24be_tail

    adrp    x3, .Ltbl_pcm24be
    add     x3, x3, :lo12:.Ltbl_pcm24be
    ldp     q16, q17, [x3]
    ldp     q18, q19, [x3, #32]

    .p2align 4
.L24be_loop16:
    ld1     {v0.16b, v1.16b, v2.16b}, [x0], #48
    tbl     v4.16b, {v0.16b, v1.16b, v2.16b}, v16.16b
    tbl     v5.16b, {v0.16b, v1.16b, v2.16b}, v17.16b
    tbl     v6.16b, {v0.16b, v1.16b, v2.16b}, v18.16b
    tbl     v7.16b, {v0.16b, v1.16b, v2.16b}, v19.16b
    stp     q4, q5, [x1], #32
    stp     q6, q7, [x1], #32
    sub     x2, x2, #16
    cmp     x2, #16
    b.hs    .L24be_loop16

.L24be_tail:
    cbz     x2, .L24be_done
.L24be_scalar:
    ldrb    w3, [x0]
    ldrb    w4, [x0, #1]
    ldrb    w5, [x0, #2]
    add     x0, x0, #3
    lsl     w3, w3, #24
    orr     w3, w3, w4, lsl #16
    orr     w3, w3, w5, lsl #8
    str     w3, [x1], #4
    subs    x2, x2, #1
    b.ne    .L24be_scalar

.L24be_done:
    ret
    .size dsp_pcm24be_to_s32, .-dsp_pcm24be_to_s32

    .section .note.GNU-stack,"",%progbits
