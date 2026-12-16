// Hand-written arm64. x0 = dst, x1 = src, w2 = frames, s0 = gain, s1 = step
.text
.p2align 4
.globl _scale_asm
_scale_asm:
    lsl     w2, w2, #1
    subs    w2, w2, #32
    b.lo    2f
.p2align 4
1:  ldp     q16, q17, [x1]
    ldp     q18, q19, [x1, #32]
    ldp     q20, q21, [x1, #64]
    ldp     q22, q23, [x1, #96]
    add     x1, x1, #128
    fmul    v16.4s, v16.4s, v0.s[0]
    fmul    v17.4s, v17.4s, v0.s[0]
    fmul    v18.4s, v18.4s, v0.s[0]
    fmul    v19.4s, v19.4s, v0.s[0]
    fmul    v20.4s, v20.4s, v0.s[0]
    fmul    v21.4s, v21.4s, v0.s[0]
    fmul    v22.4s, v22.4s, v0.s[0]
    fmul    v23.4s, v23.4s, v0.s[0]
    stp     q16, q17, [x0]
    stp     q18, q19, [x0, #32]
    stp     q20, q21, [x0, #64]
    stp     q22, q23, [x0, #96]
    add     x0, x0, #128
    subs    w2, w2, #32
    b.hs    1b
2:  adds    w2, w2, #32
    b.eq    4f
3:  ldr     d16, [x1], #8
    fmul    v16.2s, v16.2s, v0.s[0]
    str     d16, [x0], #8
    subs    w2, w2, #2
    b.ne    3b
4:  ret

.p2align 4
.globl _ramp_asm
_ramp_asm:
    adrp    x3, Lidx@PAGE
    add     x3, x3, Lidx@PAGEOFF
    ldp     q4, q5, [x3]
    ldp     q6, q7, [x3, #32]
    fmov    v3.4s, #8.0
    dup     v2.4s, v0.s[0]
    subs    w2, w2, #8
    b.lo    2f
.p2align 4
1:  mov     v24.16b, v2.16b
    mov     v25.16b, v2.16b
    mov     v26.16b, v2.16b
    mov     v27.16b, v2.16b
    fmla    v24.4s, v4.4s, v1.s[0]
    fmla    v25.4s, v5.4s, v1.s[0]
    fmla    v26.4s, v6.4s, v1.s[0]
    fmla    v27.4s, v7.4s, v1.s[0]
    ldp     q16, q17, [x1]
    ldp     q18, q19, [x1, #32]
    add     x1, x1, #64
    fadd    v4.4s, v4.4s, v3.4s
    fadd    v5.4s, v5.4s, v3.4s
    fadd    v6.4s, v6.4s, v3.4s
    fadd    v7.4s, v7.4s, v3.4s
    fmul    v16.4s, v16.4s, v24.4s
    fmul    v17.4s, v17.4s, v25.4s
    fmul    v18.4s, v18.4s, v26.4s
    fmul    v19.4s, v19.4s, v27.4s
    stp     q16, q17, [x0]
    stp     q18, q19, [x0, #32]
    add     x0, x0, #64
    subs    w2, w2, #8
    b.hs    1b
2:  adds    w2, w2, #8
    b.eq    4f
    fmov    v3.2s, #1.0
3:  mov     v24.8b, v2.8b
    fmla    v24.2s, v4.2s, v1.s[0]
    ldr     d16, [x1], #8
    fmul    v16.2s, v16.2s, v24.2s
    str     d16, [x0], #8
    fadd    v4.2s, v4.2s, v3.2s
    subs    w2, w2, #1
    b.ne    3b
4:  ret

.section __TEXT,__const
.p2align 4
Lidx:
    .float 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8
