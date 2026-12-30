/*
 * AArch64 NEON Q31 stereo L/R gain/mute processor (in-place S32_LE stereo frames)
 * Tuned for ARM Cortex-A53: zero-instruction bypass when both channels are DSP_GAIN_BYPASS (-1),
 * and specialized branchless inner loops when only L, only R, or both channels are attenuated.
 *
 * Signature:
 *   void dsp_gain_s32_stereo_q31(int32_t *buf, size_t frames, int32_t gain_l_q31, int32_t gain_r_q31);
 *   x0 = buf, x1 = frames, w2 = gain_l_q31, w3 = gain_r_q31
 */
    .arch armv8-a
    .text
    .align 4
    .global dsp_gain_s32_stereo_q31
    .type dsp_gain_s32_stereo_q31, %function

dsp_gain_s32_stereo_q31:
    cbz     x1, .Lg_done

    /* Fast path: both channels bypassed (100% bit-perfect) */
    and     w4, w2, w3
    tbnz    w4, #31, .Lg_done

    dup     v2.4s, w2
    dup     v3.4s, w3

    /* Dispatch to branchless inner loop */
    tbnz    w2, #31, .Lg_only_r
    tbnz    w3, #31, .Lg_only_l

    /* --- Both L and R scaled --- */
    cmp     x1, #4
    b.lo    .Lg_both_tail
    .p2align 4
.Lg_both_loop4:
    ld2     {v0.4s, v1.4s}, [x0]
    sqdmulh v0.4s, v0.4s, v2.4s
    sqdmulh v1.4s, v1.4s, v3.4s
    st2     {v0.4s, v1.4s}, [x0], #32
    sub     x1, x1, #4
    cmp     x1, #4
    b.hs    .Lg_both_loop4
.Lg_both_tail:
    cbz     x1, .Lg_done
.Lg_both_scalar:
    ldr     s0, [x0]
    ldr     s1, [x0, #4]
    sqdmulh s0, s0, s2
    sqdmulh s1, s1, s3
    str     s0, [x0]
    str     s1, [x0, #4]
    add     x0, x0, #8
    subs    x1, x1, #1
    b.ne    .Lg_both_scalar
    ret

    /* --- Only L scaled (R stays 100% bit-perfect) --- */
.Lg_only_l:
    cmp     x1, #4
    b.lo    .Lg_l_tail
    .p2align 4
.Lg_l_loop4:
    ld2     {v0.4s, v1.4s}, [x0]
    sqdmulh v0.4s, v0.4s, v2.4s
    st2     {v0.4s, v1.4s}, [x0], #32
    sub     x1, x1, #4
    cmp     x1, #4
    b.hs    .Lg_l_loop4
.Lg_l_tail:
    cbz     x1, .Lg_done
.Lg_l_scalar:
    ldr     s0, [x0]
    sqdmulh s0, s0, s2
    str     s0, [x0]
    add     x0, x0, #8
    subs    x1, x1, #1
    b.ne    .Lg_l_scalar
    ret

    /* --- Only R scaled (L stays 100% bit-perfect) --- */
.Lg_only_r:
    cmp     x1, #4
    b.lo    .Lg_r_tail
    .p2align 4
.Lg_r_loop4:
    ld2     {v0.4s, v1.4s}, [x0]
    sqdmulh v1.4s, v1.4s, v3.4s
    st2     {v0.4s, v1.4s}, [x0], #32
    sub     x1, x1, #4
    cmp     x1, #4
    b.hs    .Lg_r_loop4
.Lg_r_tail:
    cbz     x1, .Lg_done
.Lg_r_scalar:
    ldr     s1, [x0, #4]
    sqdmulh s1, s1, s3
    str     s1, [x0, #4]
    add     x0, x0, #8
    subs    x1, x1, #1
    b.ne    .Lg_r_scalar

.Lg_done:
    ret
    .size dsp_gain_s32_stereo_q31, .-dsp_gain_s32_stereo_q31

    .section .note.GNU-stack,"",%progbits
