/*
 * AArch64 NEON fixed-point Q31 Packet-Loss Concealment (PLC) and fade-in / fade-out kernels
 * Tuned for ARM Cortex-A53: 4 stereo frames/iter using sqdmulh + sqadd + st2/ld2,
 * zero floating-point instructions, exact bit-for-bit match against plc_reference.c.
 */
    .arch armv8-a
    .text

/* =========================================================================
 * void dsp_plc_bridge_s32(int32_t *dst, size_t frames,
 *                         int32_t prev_l, int32_t prev_r,
 *                         int32_t next_l, int32_t next_r);
 * x0=dst, x1=frames, w2=prev_l, w3=prev_r, w4=next_l, w5=next_r
 * ========================================================================= */
    .align 4
    .global dsp_plc_bridge_s32
    .type dsp_plc_bridge_s32, %function

dsp_plc_bridge_s32:
    cbz     x1, .Lplc_done

    /* step = (int32_t)(0x80000000ULL / (frames + 1)) */
    mov     x6, #0x80000000
    add     x7, x1, #1
    udiv    x6, x6, x7          /* w6 = step */

    mov     w7, #0x7FFFFFFF     /* w7 = Q31 max */
    dup     v2.4s, w2           /* prev_l */
    dup     v3.4s, w3           /* prev_r */
    dup     v4.4s, w4           /* next_l */
    dup     v5.4s, w5           /* next_r */

    /* Build initial t vector = {1*step, 2*step, 3*step, 4*step} */
    mov     w9, w6
    ins     v0.s[0], w9
    add     w10, w9, w6
    ins     v0.s[1], w10
    add     w11, w10, w6
    ins     v0.s[2], w11
    add     w12, w11, w6
    ins     v0.s[3], w12

    dup     v7.4s, w7           /* {0x7FFFFFFF} */
    sub     v1.4s, v7.4s, v0.4s /* inv = 0x7FFFFFFF - t */
    lsl     w12, w6, #2         /* 4 * step */
    dup     v6.4s, w12          /* step4 */

    and     x13, x1, #-4
    cbz     x13, .Lplc_tail
    and     x1, x1, #3

    .p2align 4
.Lplc_loop4:
    sqdmulh v16.4s, v2.4s, v1.4s
    sqdmulh v18.4s, v4.4s, v0.4s
    sqdmulh v17.4s, v3.4s, v1.4s
    sqdmulh v19.4s, v5.4s, v0.4s
    sqadd   v16.4s, v16.4s, v18.4s
    sqadd   v17.4s, v17.4s, v19.4s
    st2     {v16.4s, v17.4s}, [x0], #32
    add     v0.4s, v0.4s, v6.4s
    sub     v1.4s, v1.4s, v6.4s
    subs    x13, x13, #4
    b.ne    .Lplc_loop4

.Lplc_tail:
    cbz     x1, .Lplc_done
    mov     w9, v0.s[0]         /* current scalar t */
.Lplc_scalar:
    sub     w10, w7, w9         /* inv = 0x7FFFFFFF - t */
    fmov    s0, w9
    fmov    s1, w10
    sqdmulh s16, s2, s1
    sqdmulh s17, s4, s0
    sqadd   s16, s16, s17
    sqdmulh s18, s3, s1
    sqdmulh s19, s5, s0
    sqadd   s18, s18, s19
    str     s16, [x0]
    str     s18, [x0, #4]
    add     x0, x0, #8
    add     w9, w9, w6
    subs    x1, x1, #1
    b.ne    .Lplc_scalar

.Lplc_done:
    ret
    .size dsp_plc_bridge_s32, .-dsp_plc_bridge_s32

/* =========================================================================
 * void dsp_fade_out_const_s32(int32_t *dst, size_t frames,
 *                             int32_t last_l, int32_t last_r);
 * x0=dst, x1=frames, w2=last_l, w3=last_r
 * ========================================================================= */
    .align 4
    .global dsp_fade_out_const_s32
    .type dsp_fade_out_const_s32, %function

dsp_fade_out_const_s32:
    cbz     x1, .Lfo_done

    mov     w6, #0x7FFFFFFF
    udiv    x7, x6, x1          /* w7 = step = 0x7FFFFFFF / frames */

    dup     v2.4s, w2           /* last_l */
    dup     v3.4s, w3           /* last_r */

    /* g = {0x7FFFFFFF, 0x7FFFFFFF-step, 0x7FFFFFFF-2*step, 0x7FFFFFFF-3*step} */
    mov     w9, w6
    ins     v0.s[0], w9
    sub     w10, w9, w7
    ins     v0.s[1], w10
    sub     w11, w10, w7
    ins     v0.s[2], w11
    sub     w12, w11, w7
    ins     v0.s[3], w12

    lsl     w12, w7, #2
    dup     v6.4s, w12          /* step4 */

    and     x13, x1, #-4
    cbz     x13, .Lfo_tail
    and     x1, x1, #3

    .p2align 4
.Lfo_loop4:
    sqdmulh v16.4s, v2.4s, v0.4s
    sqdmulh v17.4s, v3.4s, v0.4s
    st2     {v16.4s, v17.4s}, [x0], #32
    sub     v0.4s, v0.4s, v6.4s
    subs    x13, x13, #4
    b.ne    .Lfo_loop4

.Lfo_tail:
    cbz     x1, .Lfo_done
    mov     w9, v0.s[0]
.Lfo_scalar:
    fmov    s0, w9
    sqdmulh s16, s2, s0
    sqdmulh s18, s3, s0
    str     s16, [x0]
    str     s18, [x0, #4]
    add     x0, x0, #8
    sub     w9, w9, w7
    subs    x1, x1, #1
    b.ne    .Lfo_scalar

.Lfo_done:
    ret
    .size dsp_fade_out_const_s32, .-dsp_fade_out_const_s32

/* =========================================================================
 * void dsp_fade_in_s32(int32_t *buf, size_t frames);
 * x0=buf, x1=frames
 * ========================================================================= */
    .align 4
    .global dsp_fade_in_s32
    .type dsp_fade_in_s32, %function

dsp_fade_in_s32:
    cbz     x1, .Lfi_done

    mov     w6, #0x7FFFFFFF
    udiv    x7, x6, x1          /* w7 = step = 0x7FFFFFFF / frames */

    mov     w9, w7
    ins     v0.s[0], w9
    add     w10, w9, w7
    ins     v0.s[1], w10
    add     w11, w10, w7
    ins     v0.s[2], w11
    add     w12, w11, w7
    ins     v0.s[3], w12

    lsl     w12, w7, #2
    dup     v6.4s, w12          /* step4 */

    and     x13, x1, #-4
    cbz     x13, .Lfi_tail
    and     x1, x1, #3

    .p2align 4
.Lfi_loop4:
    ld2     {v16.4s, v17.4s}, [x0]
    sqdmulh v16.4s, v16.4s, v0.4s
    sqdmulh v17.4s, v17.4s, v0.4s
    st2     {v16.4s, v17.4s}, [x0], #32
    add     v0.4s, v0.4s, v6.4s
    subs    x13, x13, #4
    b.ne    .Lfi_loop4

.Lfi_tail:
    cbz     x1, .Lfi_done
    mov     w9, v0.s[0]
.Lfi_scalar:
    fmov    s0, w9
    ldr     s16, [x0]
    ldr     s18, [x0, #4]
    sqdmulh s16, s16, s0
    sqdmulh s18, s18, s0
    str     s16, [x0]
    str     s18, [x0, #4]
    add     x0, x0, #8
    add     w9, w9, w7
    subs    x1, x1, #1
    b.ne    .Lfi_scalar

.Lfi_done:
    ret
    .size dsp_fade_in_s32, .-dsp_fade_in_s32

    .section .note.GNU-stack,"",%progbits
