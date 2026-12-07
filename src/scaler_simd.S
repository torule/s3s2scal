/*
 * scaler_simd.S - Ring-0 CPUID/PAT/FPU helpers & MMX/MMX2 scanline kernels
 *
 * Strictly uses 64-bit MMX registers (%mm0..%mm7) plus SSE1 integer-MMX/streaming
 * extensions ("MMX2": pmovmskb, pshufw, movntq, sfence, prefetchnta).
 * Zero %xmm or %cr4 instructions are used anywhere so JEMM386's 4-byte-aligned
 * ~4 KB Ring-0 stack and CR4.OSFXSR=0 state remain completely untouched.
 */
.code32
.section .text

/* uint32_t simd_detect_caps(void) */
.globl _simd_detect_caps
_simd_detect_caps:
    pushl   %ebx
    xorl    %ecx, %ecx

    /* Verify CPUID availability via EFLAGS.ID (bit 21) */
    pushfl
    popl    %eax
    movl    %eax, %edx
    xorl    $0x00200000, %eax
    pushl   %eax
    popfl
    pushfl
    popl    %eax
    pushl   %edx
    popfl
    xorl    %edx, %eax
    testl   $0x00200000, %eax
    jz      .Lcaps_done

    xorl    %eax, %eax
    cpuid
    xorl    %ecx, %ecx          /* cpuid leaf 0 overwrites %ecx with vendor ID */
    cmpl    $1, %eax
    jb      .Lcaps_ext

    movl    $1, %eax
    pushl   %ecx
    cpuid
    popl    %ecx
    testl   $(1 << 23), %edx    /* MMX */
    jz      1f
    orl     $0x01, %ecx
1:
    testl   $(1 << 25), %edx    /* SSE -> enables MMX2 / MOVNTQ / SFENCE */
    jz      2f
    orl     $0x02, %ecx
2:
    testl   $(1 << 16), %edx    /* PAT */
    jz      .Lcaps_ext
    orl     $0x04, %ecx

.Lcaps_ext:
    movl    $0x80000000, %eax
    pushl   %ecx
    cpuid
    popl    %ecx
    cmpl    $0x80000001, %eax
    jb      .Lcaps_done

    movl    $0x80000001, %eax
    pushl   %ecx
    cpuid
    popl    %ecx
    testl   $(1 << 22), %edx    /* AMD MmxExt */
    jz      .Lcaps_done
    orl     $0x02, %ecx

.Lcaps_done:
    movl    %ecx, %eax
    popl    %ebx
    ret

/* void pat_init_wc_pa5(uint32_t *saved_lo, uint32_t *saved_hi) */
.globl _pat_init_wc_pa5
_pat_init_wc_pa5:
    pushl   %ebp
    movl    %esp, %ebp
    pushfl
    cli
    wbinvd
    movl    %cr3, %eax
    movl    %eax, %cr3

    movl    $0x00000277, %ecx   /* IA32_PAT */
    rdmsr
    movl    8(%ebp), %ecx
    movl    %eax, (%ecx)
    movl    12(%ebp), %ecx
    movl    %edx, (%ecx)

    andl    $0xFFFF00FF, %edx   /* PA5 = EDX[15:8] */
    orl     $0x00000100, %edx   /* 0x01 = Write-Combining (WC) */
    movl    $0x00000277, %ecx
    wrmsr

    wbinvd
    movl    %cr3, %eax
    movl    %eax, %cr3
    popfl
    popl    %ebp
    ret

/* void pat_restore(uint32_t saved_lo, uint32_t saved_hi) */
.globl _pat_restore
_pat_restore:
    pushfl
    cli
    wbinvd
    movl    %cr3, %eax
    movl    %eax, %cr3

    movl    8(%esp), %eax       /* saved_lo (+4 eflags, +4 ret) */
    movl    12(%esp), %edx      /* saved_hi */
    movl    $0x00000277, %ecx
    wrmsr

    wbinvd
    movl    %cr3, %eax
    movl    %eax, %cr3
    popfl
    ret

/* void simd_fpu_begin(struct SimdFpuCtx *ctx) */
.globl _simd_fpu_begin
_simd_fpu_begin:
    movl    4(%esp), %ecx
    movl    %cr0, %eax
    movl    %eax, 0(%ecx)
    testl   $0x0C, %eax         /* EM (bit 2) | TS (bit 3) */
    jz      1f
    andl    $~0x0C, %eax
    movl    %eax, %cr0
1:
    fnsave  4(%ecx)
    ret

/* void simd_fpu_end(const struct SimdFpuCtx *ctx, int used_nt) */
.globl _simd_fpu_end
_simd_fpu_end:
    cmpl    $0, 8(%esp)
    je      1f
    sfence
    jmp     2f
1:
    lock
    addl    $0, (%esp)
2:
    emms
    movl    4(%esp), %ecx
    frstor  4(%ecx)
    movl    0(%ecx), %eax
    testl   $0x0C, %eax
    jz      3f
    movl    %eax, %cr0
3:
    ret

/*
 * void scale2x_line_mmx(uint16_t *dst0, uint16_t *dst1, const uint16_t *row_b,
 *                       const uint16_t *row_e, const uint16_t *row_h, uint32_t count4)
 * Always writes WB staging (caller streams finished rows sequentially to WC LFB).
 */
.globl _scale2x_line_mmx
_scale2x_line_mmx:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp

    /* stack: ebp(4) edi(4) esi(4) ebx(4) ret(4) -> args at +20..+40 */
    movl    20(%esp), %edi      /* dst0 */
    movl    24(%esp), %ebp      /* dst1 */
    movl    28(%esp), %ebx      /* row_b */
    movl    32(%esp), %esi      /* row_e */
    movl    36(%esp), %edx      /* row_h */
    movl    40(%esp), %ecx      /* count4 */
    testl   %ecx, %ecx
    jz      .L2x_done

.L2x_loop:
    movq    (%ebx), %mm3        /* B */
    movq    (%edx), %mm4        /* H */
    movq    -2(%esi), %mm1      /* D */
    movq    2(%esi), %mm2       /* F */
    movq    (%esi), %mm7        /* E */

    movq    %mm3, %mm0          /* B */
    movq    %mm1, %mm5          /* D */
    pcmpeqw %mm4, %mm0          /* B == H */
    pcmpeqw %mm2, %mm5          /* D == F */
    por     %mm5, %mm0          /* mm0 = not_cond = (B==H)|(D==F) */

    /* E0 = (~not_cond & (D == B)) ? D : E ; E1 = (~not_cond & (B == F)) ? F : E */
    movq    %mm1, %mm5          /* D */
    pcmpeqw %mm3, %mm5          /* D == B */
    pcmpeqw %mm2, %mm3          /* B == F (clobbers mm3=B safely after D==B) */
    movq    %mm0, %mm6
    pandn   %mm5, %mm6          /* mask0 */
    movq    %mm1, %mm5
    pxor    %mm7, %mm5
    pand    %mm6, %mm5
    movq    %mm0, %mm6
    pandn   %mm3, %mm6          /* mask1 */
    pxor    %mm7, %mm5          /* mm5 = E0 */
    movq    %mm2, %mm3
    pxor    %mm7, %mm3
    pand    %mm6, %mm3
    addl    $8, %ebx
    pxor    %mm7, %mm3          /* mm3 = E1 */

    movq    %mm5, %mm6
    punpcklwd %mm3, %mm6        /* [E0_0, E1_0, E0_1, E1_1] */
    punpckhwd %mm3, %mm5        /* [E0_2, E1_2, E0_3, E1_3] */
    addl    $8, %esi
    addl    $8, %edx
    movq    %mm6, 0(%edi)

    /* E2 = (~not_cond & (D == H)) ? D : E ; E3 = (~not_cond & (H == F)) ? F : E */
    movq    %mm1, %mm3          /* D */
    pcmpeqw %mm4, %mm3          /* D == H */
    movq    %mm5, 8(%edi)
    pcmpeqw %mm2, %mm4          /* H == F (clobbers H) */
    movq    %mm0, %mm6
    pandn   %mm3, %mm6          /* mask2 */
    pandn   %mm4, %mm0          /* mask3 (clobbers not_cond) */
    pxor    %mm7, %mm1          /* D ^ E */
    pxor    %mm7, %mm2          /* F ^ E */
    pand    %mm6, %mm1
    pand    %mm0, %mm2
    addl    $16, %edi
    pxor    %mm7, %mm1          /* mm1 = E2 */
    pxor    %mm7, %mm2          /* mm2 = E3 */

    movq    %mm1, %mm6
    punpcklwd %mm2, %mm6        /* [E2_0, E3_0, E2_1, E3_1] */
    punpckhwd %mm2, %mm1        /* [E2_2, E3_2, E2_3, E3_3] */
    movq    %mm6, 0(%ebp)
    movq    %mm1, 8(%ebp)
    addl    $16, %ebp
    decl    %ecx
    jnz     .L2x_loop

.L2x_done:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/*
 * Helper macro for Scale3x: pack (mm0=a, mm1=b, mm2=c) -> 3 qwords at WB dst
 * Preserves mm2 (c); clobbers mm0, mm1, mm3, mm4, mm5, mm6, mm7.
 */
.macro STORE_3X_ROW dst_reg
    movq    %mm0, %mm3
    punpcklwd %mm1, %mm3        /* [a0, b0, a1, b1] */
    movq    %mm0, %mm4
    punpckhwd %mm1, %mm4        /* [a2, b2, a3, b3] */

    movq    %mm0, %mm6
    psrlq   $16, %mm6           /* [a1, a2, a3, 0] */
    movq    %mm2, %mm5
    punpcklwd %mm6, %mm5        /* [c0, a1, c1, a2] */
    movq    %mm3, %mm6
    punpckldq %mm5, %mm6        /* [a0, b0, c0, a1] */

    movq    %mm1, %mm7
    punpcklwd %mm2, %mm7        /* [b0, c0, b1, c1] */
    psrlq   $32, %mm7           /* [b1, c1, 0, 0] */
    punpckldq %mm4, %mm7        /* [b1, c1, a2, b2] */

    movq    %mm2, %mm5
    psrlq   $32, %mm5
    psllq   $48, %mm5
    psrlq   $48, %mm5           /* [c2, 0, 0, 0] */
    psrlq   $32, %mm4
    psllq   $16, %mm4           /* [0, a3, b3, 0] */
    movq    %mm2, %mm0
    psrlq   $48, %mm0
    psllq   $48, %mm0           /* [0, 0, 0, c3] */
    por     %mm5, %mm4
    por     %mm0, %mm4          /* [c2, a3, b3, c3] */

    movq    %mm6, 0(\dst_reg)
    movq    %mm7, 8(\dst_reg)
    movq    %mm4, 16(\dst_reg)
.endm

/*
 * void scale3x_line_*(uint16_t *dst0, uint16_t *dst1, uint16_t *dst2,
 *                     const uint16_t *row_b, const uint16_t *row_e,
 *                     const uint16_t *row_h, uint32_t count4)
 * Writes directly to dst0..dst2 (WC LFB for MMX/MMX2 using movq without prefetchnta:
 * movq to PAT=WC already bypasses cache allocation while letting 24-byte bursts overlap heavy
 * Scale3x ALU, and L1-resident get_padded_row() inputs need no prefetchnta decode overhead;
 * WB staging for Scalar).
 * Stack locals (8-byte aligned at %esp):
 *   0(%esp)  : not_cond
 *   8(%esp)  : eq_DB
 *   16(%esp) : eq_BF
 *   24(%esp) : eq_DH
 *   32(%esp) : eq_HF
 *   40(%esp) : E
 *   48(%esp) : temp E2 / E8
 *   56(%esp) : count4
 */
.macro SCALE3X_BODY use_mmx2
    pushl   %ebp
    movl    %esp, %ebp
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    subl    $64, %esp
    andl    $-8, %esp

    /* args relative to %ebp:
       dst0=+8, dst1=+12, dst2=+16, row_b=+20, row_e=+24, row_h=+28, count4=+32 */
    movl    8(%ebp), %edi       /* dst0 */
    movl    20(%ebp), %ebx      /* row_b */
    movl    24(%ebp), %esi      /* row_e */
    movl    28(%ebp), %edx      /* row_h */
    movl    32(%ebp), %ecx      /* count4 */
    testl   %ecx, %ecx
    jz      .L3x_done\@

.L3x_loop\@:
    movl    %ecx, 56(%esp)

    movq    (%ebx), %mm3        /* B */
    movq    (%edx), %mm4        /* H */
    movq    -2(%esi), %mm1      /* D */
    movq    2(%esi), %mm2       /* F */
    movq    (%esi), %mm7        /* E */

    movq    %mm3, %mm0
    pcmpeqw %mm4, %mm0          /* B == H */
    movq    %mm1, %mm5
    pcmpeqw %mm2, %mm5          /* D == F */
    por     %mm5, %mm0          /* mm0 = not_cond */

    .if \use_mmx2
    pmovmskb %mm0, %eax
    cmpl    $0x000000FF, %eax
    je      .L3x_flat\@
    .endif

    movq    %mm0, 0(%esp)       /* not_cond */
    movq    %mm7, 40(%esp)      /* E */

    /* Precompute eq_DB, eq_BF, eq_DH, eq_HF */
    movq    %mm1, %mm5
    pcmpeqw %mm3, %mm5
    movq    %mm5, 8(%esp)       /* eq_DB */

    movq    %mm3, %mm5
    pcmpeqw %mm2, %mm5
    movq    %mm5, 16(%esp)      /* eq_BF */

    movq    %mm1, %mm5
    pcmpeqw %mm4, %mm5
    movq    %mm5, 24(%esp)      /* eq_DH */

    movq    %mm4, %mm5
    pcmpeqw %mm2, %mm5
    movq    %mm5, 32(%esp)      /* eq_HF */

    /* --- Row 0: E0, E1, E2 -> dst0 (%edi) --- */
    /* E0 = (~not_cond & eq_DB) ? D : E */
    movq    0(%esp), %mm6
    pandn   8(%esp), %mm6
    movq    %mm1, %mm0
    pxor    %mm7, %mm0
    pand    %mm6, %mm0
    pxor    %mm7, %mm0          /* mm0 = E0 */

    /* E2 = (~not_cond & eq_BF) ? F : E */
    movq    0(%esp), %mm6
    pandn   16(%esp), %mm6
    movq    %mm2, %mm5
    pxor    %mm7, %mm5
    pand    %mm6, %mm5
    pxor    %mm7, %mm5
    movq    %mm5, 48(%esp)      /* stash E2 temporarily */

    /* E1 = (~not_cond & ((eq_DB & ~(E==C)) | (eq_BF & ~(E==A)))) ? B : E */
    movq    2(%ebx), %mm5       /* C */
    pcmpeqw %mm7, %mm5          /* E == C */
    pandn   8(%esp), %mm5       /* eq_DB & ~(E == C) */
    movq    -2(%ebx), %mm6      /* A */
    pcmpeqw %mm7, %mm6          /* E == A */
    pandn   16(%esp), %mm6      /* eq_BF & ~(E == A) */
    por     %mm6, %mm5
    movq    0(%esp), %mm6
    pandn   %mm5, %mm6          /* mask E1 */
    movq    %mm3, %mm1          /* B */
    pxor    %mm7, %mm1
    pand    %mm6, %mm1
    pxor    %mm7, %mm1          /* mm1 = E1 */

    movq    48(%esp), %mm2      /* mm2 = E2 */
    STORE_3X_ROW %edi

    /* --- Row 1: E3, E4, E5 -> dst1 (12(%ebp)) --- */
    movq    -2(%esi), %mm3      /* D */
    movq    2(%esi), %mm4       /* F */
    movq    40(%esp), %mm7      /* E */

    /* E3 = (~not_cond & ((eq_DB & ~(E==G)) | (eq_DH & ~(E==A)))) ? D : E */
    movq    -2(%edx), %mm5      /* G */
    pcmpeqw %mm7, %mm5          /* E == G */
    pandn   8(%esp), %mm5       /* eq_DB & ~(E == G) */
    movq    -2(%ebx), %mm6      /* A */
    pcmpeqw %mm7, %mm6          /* E == A */
    pandn   24(%esp), %mm6      /* eq_DH & ~(E == A) */
    por     %mm6, %mm5
    movq    0(%esp), %mm6
    pandn   %mm5, %mm6
    movq    %mm3, %mm0
    pxor    %mm7, %mm0
    pand    %mm6, %mm0
    pxor    %mm7, %mm0          /* mm0 = E3 */

    /* E5 = (~not_cond & ((eq_BF & ~(E==I)) | (eq_HF & ~(E==C)))) ? F : E */
    movq    2(%edx), %mm5       /* I */
    pcmpeqw %mm7, %mm5          /* E == I */
    pandn   16(%esp), %mm5      /* eq_BF & ~(E == I) */
    movq    2(%ebx), %mm6       /* C */
    pcmpeqw %mm7, %mm6          /* E == C */
    pandn   32(%esp), %mm6      /* eq_HF & ~(E == C) */
    por     %mm6, %mm5
    movq    0(%esp), %mm6
    pandn   %mm5, %mm6
    movq    %mm4, %mm2
    pxor    %mm7, %mm2
    pand    %mm6, %mm2
    pxor    %mm7, %mm2          /* mm2 = E5 */

    movq    %mm7, %mm1          /* mm1 = E4 = E */
    movl    12(%ebp), %eax      /* dst1 */
    STORE_3X_ROW %eax

    /* --- Row 2: E6, E7, E8 -> dst2 (16(%ebp)) --- */
    movq    -2(%esi), %mm3      /* D */
    movq    2(%esi), %mm4       /* F */
    movq    40(%esp), %mm7      /* E */
    movq    (%edx), %mm2        /* H */

    /* E6 = (~not_cond & eq_DH) ? D : E */
    movq    0(%esp), %mm6
    pandn   24(%esp), %mm6
    movq    %mm3, %mm0
    pxor    %mm7, %mm0
    pand    %mm6, %mm0
    pxor    %mm7, %mm0          /* mm0 = E6 */

    /* E8 = (~not_cond & eq_HF) ? F : E */
    movq    0(%esp), %mm6
    pandn   32(%esp), %mm6
    movq    %mm4, %mm5
    pxor    %mm7, %mm5
    pand    %mm6, %mm5
    pxor    %mm7, %mm5          /* mm5 = E8 */
    movq    %mm5, 48(%esp)

    /* E7 = (~not_cond & ((eq_DH & ~(E==I)) | (eq_HF & ~(E==G)))) ? H : E */
    movq    2(%edx), %mm5       /* I */
    pcmpeqw %mm7, %mm5          /* E == I */
    pandn   24(%esp), %mm5      /* eq_DH & ~(E == I) */
    movq    -2(%edx), %mm6      /* G */
    pcmpeqw %mm7, %mm6          /* E == G */
    pandn   32(%esp), %mm6      /* eq_HF & ~(E == G) */
    por     %mm6, %mm5
    movq    0(%esp), %mm6
    pandn   %mm5, %mm6
    movq    %mm2, %mm1
    pxor    %mm7, %mm1
    pand    %mm6, %mm1
    pxor    %mm7, %mm1          /* mm1 = E7 */

    movq    48(%esp), %mm2      /* mm2 = E8 */
    movl    16(%ebp), %eax      /* dst2 */
    STORE_3X_ROW %eax

    .if \use_mmx2
    jmp     .L3x_next\@
.L3x_flat\@:
    pshufw  $0x40, %mm7, %mm5   /* [e0, e0, e0, e1] */
    pshufw  $0xA5, %mm7, %mm6   /* [e1, e1, e2, e2] */
    pshufw  $0xFE, %mm7, %mm7   /* [e2, e3, e3, e3] */
    movq    %mm5, 0(%edi)
    movq    %mm6, 8(%edi)
    movq    %mm7, 16(%edi)
    movl    12(%ebp), %eax
    movq    %mm5, 0(%eax)
    movq    %mm6, 8(%eax)
    movq    %mm7, 16(%eax)
    movl    16(%ebp), %eax
    movq    %mm5, 0(%eax)
    movq    %mm6, 8(%eax)
    movq    %mm7, 16(%eax)
.L3x_next\@:
    .endif

    addl    $8, %esi
    addl    $8, %ebx
    addl    $8, %edx
    addl    $24, %edi
    addl    $24, 12(%ebp)
    addl    $24, 16(%ebp)
    movl    56(%esp), %ecx
    decl    %ecx
    jnz     .L3x_loop\@

.L3x_done\@:
    leal    -12(%ebp), %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    popl    %ebp
    ret
.endm

.globl _scale3x_line_mmx
_scale3x_line_mmx:
    SCALE3X_BODY 0

.globl _scale3x_line_mmx2
_scale3x_line_mmx2:
    SCALE3X_BODY 1

/*
 * void copy_line_mmx(uint16_t *dst, const uint16_t *src, uint32_t count4)
 * void copy_line_nt_mmx2(uint16_t *dst, const uint16_t *src, uint32_t count4)
 * Unrolled 32 bytes (4 qwords = 1 WC cache line) per iteration.
 */
.macro COPY_LINE_BODY use_nt
    pushl   %esi
    pushl   %edi
    movl    12(%esp), %edi
    movl    16(%esp), %esi
    movl    20(%esp), %ecx
    movl    %ecx, %edx
    shrl    $2, %ecx
    jz      .Lcp_tail\@
.Lcp_loop4\@:
    movq    0(%esi), %mm0
    movq    8(%esi), %mm1
    movq    16(%esi), %mm2
    movq    24(%esi), %mm3
    .if \use_nt
    movntq  %mm0, 0(%edi)
    movntq  %mm1, 8(%edi)
    movntq  %mm2, 16(%edi)
    movntq  %mm3, 24(%edi)
    .else
    movq    %mm0, 0(%edi)
    movq    %mm1, 8(%edi)
    movq    %mm2, 16(%edi)
    movq    %mm3, 24(%edi)
    .endif
    addl    $32, %esi
    addl    $32, %edi
    decl    %ecx
    jnz     .Lcp_loop4\@
.Lcp_tail\@:
    andl    $3, %edx
    jz      .Lcp_done\@
.Lcp_loop1\@:
    movq    (%esi), %mm0
    .if \use_nt
    movntq  %mm0, (%edi)
    .else
    movq    %mm0, (%edi)
    .endif
    addl    $8, %esi
    addl    $8, %edi
    decl    %edx
    jnz     .Lcp_loop1\@
.Lcp_done\@:
    popl    %edi
    popl    %esi
    ret
.endm

.globl _copy_line_mmx
_copy_line_mmx:
    COPY_LINE_BODY 0

.globl _copy_line_nt_mmx2
_copy_line_nt_mmx2:
    COPY_LINE_BODY 1

/*
 * void bilin_horiz_*_mmx(uint16_t *dst_r, uint32_t plane_stride,
 *                          const uint16_t *srow, const uint16_t *x0_bytes,
 *                          const uint16_t *wx16, uint32_t count4)
 * Pure base MMX (no pshufw/movntq). Outputs planar Q2 channels:
 *   c_out = (c0 * 64 + (c1 - c0) * w1 + 8) >> 4
 * Matches scalar `(c0 * (64 - w1) + c1 * w1 + 8) >> 4` bit-for-bit.
 */
.macro BILIN_HORIZ_BODY is_555
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp

    /* args at +20..+40: dst_r=+20, plane_stride=+24, srow=+28, x0_bytes=+32, wx16=+36, count4=+40 */
    movl    20(%esp), %edi      /* dst_r */
    movl    24(%esp), %ebp      /* plane_stride */
    movl    28(%esp), %esi      /* srow */
    movl    32(%esp), %ebx      /* x0_bytes */
    movl    36(%esp), %edx      /* wx16 */
    movl    40(%esp), %ecx      /* count4 */
    testl   %ecx, %ecx
    jz      .Lbh_done\@

    movl    $0x001F001F, %eax
    movd    %eax, %mm4
    punpckldq %mm4, %mm4        /* mm4 = 0x001F x4 */
    .if \is_555
    movq    %mm4, %mm5          /* mm5 = 0x001F x4 */
    .else
    movl    $0x003F003F, %eax
    movd    %eax, %mm5
    punpckldq %mm5, %mm5        /* mm5 = 0x003F x4 */
    .endif
    movl    $0x00080008, %eax
    movd    %eax, %mm6
    punpckldq %mm6, %mm6        /* mm6 = 0x0008 x4 */

.Lbh_loop\@:
    movzwl  0(%ebx), %eax
    movd    (%esi, %eax), %mm0
    movzwl  2(%ebx), %eax
    movd    (%esi, %eax), %mm2
    punpckldq %mm2, %mm0        /* [p0_0, p1_0, p0_1, p1_1] */

    movzwl  4(%ebx), %eax
    movd    (%esi, %eax), %mm1
    movzwl  6(%ebx), %eax
    movd    (%esi, %eax), %mm3
    punpckldq %mm3, %mm1        /* [p0_2, p1_2, p0_3, p1_3] */

    /* Transpose 4 (p0, p1) pairs into mm0 = P0, mm1 = P1 */
    movq    %mm0, %mm2
    punpcklwd %mm1, %mm0
    punpckhwd %mm1, %mm2
    movq    %mm0, %mm1
    punpcklwd %mm2, %mm0        /* mm0 = P0 */
    punpckhwd %mm2, %mm1        /* mm1 = P1 */

    movq    (%edx), %mm7        /* mm7 = [w0, w1, w2, w3] */

    /* R channel -> 0(%edi) */
    movq    %mm0, %mm2
    movq    %mm1, %mm3
    .if \is_555
    psrlw   $10, %mm2
    psrlw   $10, %mm3
    pand    %mm4, %mm2
    pand    %mm4, %mm3
    .else
    psrlw   $11, %mm2
    psrlw   $11, %mm3
    .endif
    psubw   %mm2, %mm3
    pmullw  %mm7, %mm3
    psllw   $6, %mm2
    paddw   %mm6, %mm3
    paddw   %mm2, %mm3
    psrlw   $4, %mm3
    movq    %mm3, 0(%edi)

    /* G channel -> (%edi, %ebp) */
    movq    %mm0, %mm2
    movq    %mm1, %mm3
    psrlw   $5, %mm2
    psrlw   $5, %mm3
    pand    %mm5, %mm2
    pand    %mm5, %mm3
    psubw   %mm2, %mm3
    pmullw  %mm7, %mm3
    psllw   $6, %mm2
    paddw   %mm6, %mm3
    paddw   %mm2, %mm3
    psrlw   $4, %mm3
    movq    %mm3, (%edi, %ebp)

    /* B channel -> (%edi, %ebp, 2) */
    pand    %mm4, %mm0
    pand    %mm4, %mm1
    psubw   %mm0, %mm1
    pmullw  %mm7, %mm1
    psllw   $6, %mm0
    paddw   %mm6, %mm1
    paddw   %mm0, %mm1
    psrlw   $4, %mm1
    movq    %mm1, (%edi, %ebp, 2)

    addl    $8, %ebx
    addl    $8, %edx
    addl    $8, %edi
    decl    %ecx
    jnz     .Lbh_loop\@

.Lbh_done\@:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret
.endm

.globl _bilin_horiz_565_mmx
_bilin_horiz_565_mmx:
    BILIN_HORIZ_BODY 0

.globl _bilin_horiz_555_mmx
_bilin_horiz_555_mmx:
    BILIN_HORIZ_BODY 1

/*
 * Helper macro for BILIN_HORIZ_5TO8_BODY:
 * Interpolates 4 Q2 pixels using P0=%mm0, P1=%mm1, W0=%mm6, W1=%mm7,
 * masks %mm4 (0x1F x4) and %mm5 (0x1F or 0x3F x4), rounding 32(%esp),
 * storing R/G/B planes at \disp(%edi), \disp(%edi,%ebp), \disp(%edi,%ebp,2).
 * Clobbers %mm0..%mm3.
 */
.macro BILIN_5TO8_COMPUTE_STORE disp, is_555
    /* R channel */
    movq    %mm0, %mm2
    movq    %mm1, %mm3
    .if \is_555
    psrlw   $10, %mm2
    psrlw   $10, %mm3
    pand    %mm4, %mm2
    pand    %mm4, %mm3
    .else
    psrlw   $11, %mm2
    psrlw   $11, %mm3
    .endif
    pmullw  %mm6, %mm2
    pmullw  %mm7, %mm3
    paddw   %mm3, %mm2
    paddw   32(%esp), %mm2
    psrlw   $4, %mm2
    movq    %mm2, \disp(%edi)

    /* G channel */
    movq    %mm0, %mm2
    movq    %mm1, %mm3
    psrlw   $5, %mm2
    psrlw   $5, %mm3
    pand    %mm5, %mm2
    pand    %mm5, %mm3
    pmullw  %mm6, %mm2
    pmullw  %mm7, %mm3
    paddw   %mm3, %mm2
    paddw   32(%esp), %mm2
    psrlw   $4, %mm2
    movq    %mm2, \disp(%edi, %ebp)

    /* B channel */
    pand    %mm4, %mm0
    pand    %mm4, %mm1
    pmullw  %mm6, %mm0
    pmullw  %mm7, %mm1
    paddw   %mm1, %mm0
    paddw   32(%esp), %mm0
    psrlw   $4, %mm0
    movq    %mm0, \disp(%edi, %ebp, 2)
.endm

/*
 * void bilin_horiz_5to8_*_mmx*(uint16_t *dst_r, uint32_t plane_stride,
 *                              const uint16_t *srow, uint32_t groups)
 * Fixed 5:8 horizontal bilinear for interior groups (s[-1]..s[5] in bounds).
 * Computes ((c0 * W0) + (c1 * W1) + 8) >> 4 bit-identical to Scalar & generic MMX:
 * dual-multiply eliminates psllw $6 and psubw per channel (relieving Pentium III Port-1 shift
 * and pshufw contention while pmullw pipelines on Port 0; max 63*64 + 8 = 4040 < 32767).
 * Stack locals (8-byte aligned at %esp):
 *   0(%esp)  : W0_lo = [12, 36, 60, 20]
 *   8(%esp)  : W1_lo = [52, 28,  4, 44]
 *   16(%esp) : W0_hi = [44,  4, 28, 52]
 *   24(%esp) : W1_hi = [20, 60, 36, 12]
 *   32(%esp) : RND8  = [ 8,  8,  8,  8]
 */
.macro BILIN_HORIZ_5TO8_BODY is_555, use_mmx2
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movl    %esp, %ebx
    subl    $40, %esp
    andl    $-8, %esp

    /* args relative to %ebx: dst_r=+20, plane_stride=+24, srow=+28, groups=+32 */
    movl    20(%ebx), %edi      /* dst_r */
    movl    24(%ebx), %ebp      /* plane_stride */
    movl    28(%ebx), %esi      /* srow */
    movl    32(%ebx), %ecx      /* groups */
    testl   %ecx, %ecx
    jz      .Lbh58_done\@

    /* Populate constant weights and rounding vector on 8-byte aligned stack */
    movl    $0x0024000C, 0(%esp)    /* W0_lo: [12, 36, 60, 20] */
    movl    $0x0014003C, 4(%esp)
    movl    $0x001C0034, 8(%esp)    /* W1_lo: [52, 28,  4, 44] */
    movl    $0x002C0004, 12(%esp)
    movl    $0x0004002C, 16(%esp)   /* W0_hi: [44,  4, 28, 52] */
    movl    $0x0034001C, 20(%esp)
    movl    $0x003C0014, 24(%esp)   /* W1_hi: [20, 60, 36, 12] */
    movl    $0x000C0024, 28(%esp)
    movl    $0x00080008, 32(%esp)   /* RND8:  [ 8,  8,  8,  8] */
    movl    $0x00080008, 36(%esp)

    movl    $0x001F001F, %eax
    movd    %eax, %mm4
    punpckldq %mm4, %mm4            /* mm4 = 0x001F x4 */
    .if \is_555
    movq    %mm4, %mm5              /* mm5 = 0x001F x4 */
    .else
    movl    $0x003F003F, %eax
    movd    %eax, %mm5
    punpckldq %mm5, %mm5            /* mm5 = 0x003F x4 */
    .endif

.Lbh58_loop\@:
    /* Chunk A (pixels 0..3): P0=[s[-1],s[0],s[1],s[1]], P1=[s[0],s[1],s[2],s[2]] */
    .if \use_mmx2
    movq    -2(%esi), %mm2          /* [s[-1], s[0], s[1], s[2]] */
    pshufw  $0xA4, %mm2, %mm0
    pshufw  $0xF9, %mm2, %mm1
    .else
    movq    -2(%esi), %mm0          /* [s[-1], s[0], s[1], s[2]] */
    movq    %mm0, %mm2
    punpckhwd %mm0, %mm2            /* [s[1], s[1], s[2], s[2]] */
    punpckldq %mm2, %mm0            /* [s[-1], s[0], s[1], s[1]] */
    psrlq   $32, %mm2               /* [s[2], s[2], 0, 0] */
    movd    0(%esi), %mm1           /* [s[0], s[1], 0, 0] */
    punpckldq %mm2, %mm1            /* [s[0], s[1], s[2], s[2]] */
    .endif
    movq    0(%esp), %mm6           /* W0_lo */
    movq    8(%esp), %mm7           /* W1_lo */
    BILIN_5TO8_COMPUTE_STORE 0, \is_555

    /* Chunk B (pixels 4..7): P0=[s[2],s[2],s[3],s[4]], P1=[s[3],s[3],s[4],s[5]] */
    .if \use_mmx2
    movq    4(%esi), %mm2           /* [s[2], s[3], s[4], s[5]] */
    pshufw  $0x90, %mm2, %mm0
    pshufw  $0xE5, %mm2, %mm1
    .else
    movq    4(%esi), %mm2           /* [s[2], s[3], s[4], s[5]] */
    movq    %mm2, %mm0
    punpcklwd %mm2, %mm0            /* [s[2], s[2], s[3], s[3]] */
    movq    %mm0, %mm1
    psrlq   $32, %mm1               /* [s[3], s[3], 0, 0] */
    movd    6(%esi), %mm3           /* [s[3], s[4], 0, 0] */
    punpckldq %mm3, %mm0            /* [s[2], s[2], s[3], s[4]] */
    psrlq   $32, %mm2               /* [s[4], s[5], 0, 0] */
    punpckldq %mm2, %mm1            /* [s[3], s[3], s[4], s[5]] */
    .endif
    movq    16(%esp), %mm6          /* W0_hi */
    movq    24(%esp), %mm7          /* W1_hi */
    BILIN_5TO8_COMPUTE_STORE 8, \is_555

    addl    $10, %esi
    addl    $16, %edi
    decl    %ecx
    jnz     .Lbh58_loop\@

.Lbh58_done\@:
    movl    %ebx, %esp
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret
.endm

.globl _bilin_horiz_5to8_565_mmx
_bilin_horiz_5to8_565_mmx:
    BILIN_HORIZ_5TO8_BODY 0, 0

.globl _bilin_horiz_5to8_565_mmx2
_bilin_horiz_5to8_565_mmx2:
    BILIN_HORIZ_5TO8_BODY 0, 1

.globl _bilin_horiz_5to8_555_mmx
_bilin_horiz_5to8_555_mmx:
    BILIN_HORIZ_5TO8_BODY 1, 0

.globl _bilin_horiz_5to8_555_mmx2
_bilin_horiz_5to8_555_mmx2:
    BILIN_HORIZ_5TO8_BODY 1, 1

/*
 * void bilin_vert_*(uint16_t *dst, const uint16_t *s0_r, const uint16_t *s1_r,
 *                   uint32_t plane_stride, uint32_t wy, uint32_t count4)
 * Computes: out_c = (h0 + (((h1 - h0) * wy + 32) >> 6)) >> 2
 * Bit-identical across Scalar, MMX, and MMX2.
 */
.macro BILIN_VERT_BODY is_555, use_nt
    pushl   %ebx
    pushl   %esi
    pushl   %edi

    /* args at +16..+36: dst=+16, s0_r=+20, s1_r=+24, plane_stride=+28, wy=+32, count4=+36 */
    movl    32(%esp), %eax
    movd    %eax, %mm7
    punpcklwd %mm7, %mm7
    punpckldq %mm7, %mm7        /* mm7 = [wy, wy, wy, wy] */

    movl    $0x00200020, %eax
    movd    %eax, %mm6
    punpckldq %mm6, %mm6        /* mm6 = [32, 32, 32, 32] */

    movl    16(%esp), %edi      /* dst */
    movl    20(%esp), %esi      /* s0_r */
    movl    24(%esp), %ebx      /* s1_r */
    movl    28(%esp), %eax      /* plane_stride */
    movl    36(%esp), %ecx      /* count4 */
    testl   %ecx, %ecx
    jz      .Lbv_done\@

.Lbv_loop\@:
    /* R channel */
    movq    0(%esi), %mm0
    movq    0(%ebx), %mm1
    psubw   %mm0, %mm1
    pmullw  %mm7, %mm1
    paddw   %mm6, %mm1
    psraw   $6, %mm1
    paddw   %mm1, %mm0
    psrlw   $2, %mm0
    .if \is_555
    psllw   $10, %mm0
    .else
    psllw   $11, %mm0
    .endif

    /* G channel */
    movq    (%esi, %eax), %mm2
    movq    (%ebx, %eax), %mm3
    psubw   %mm2, %mm3
    pmullw  %mm7, %mm3
    paddw   %mm6, %mm3
    psraw   $6, %mm3
    paddw   %mm3, %mm2
    psrlw   $2, %mm2
    psllw   $5, %mm2
    por     %mm2, %mm0

    /* B channel */
    movq    (%esi, %eax, 2), %mm4
    movq    (%ebx, %eax, 2), %mm5
    psubw   %mm4, %mm5
    pmullw  %mm7, %mm5
    paddw   %mm6, %mm5
    psraw   $6, %mm5
    paddw   %mm5, %mm4
    psrlw   $2, %mm4
    por     %mm4, %mm0

    .if \use_nt
    movntq  %mm0, 0(%edi)
    .else
    movq    %mm0, 0(%edi)
    .endif

    addl    $8, %esi
    addl    $8, %ebx
    addl    $8, %edi
    decl    %ecx
    jnz     .Lbv_loop\@

.Lbv_done\@:
    popl    %edi
    popl    %esi
    popl    %ebx
    ret
.endm

.globl _bilin_vert_565_mmx
_bilin_vert_565_mmx:
    BILIN_VERT_BODY 0, 0

.globl _bilin_vert_565_mmx2_nt
_bilin_vert_565_mmx2_nt:
    BILIN_VERT_BODY 0, 1

.globl _bilin_vert_555_mmx
_bilin_vert_555_mmx:
    BILIN_VERT_BODY 1, 0

.globl _bilin_vert_555_mmx2_nt
_bilin_vert_555_mmx2_nt:
    BILIN_VERT_BODY 1, 1

/*
 * void nn_horiz_5to8_mmx2(uint16_t *dst, const uint16_t *src, uint32_t groups)
 * Expands 5 source pixels -> 8 output pixels matching `src[(i * 5) >> 3]`.
 */
.globl _nn_horiz_5to8_mmx2
_nn_horiz_5to8_mmx2:
    pushl   %esi
    pushl   %edi
    movl    12(%esp), %edi
    movl    16(%esp), %esi
    movl    20(%esp), %ecx
    testl   %ecx, %ecx
    jz      2f
1:
    movq    0(%esi), %mm0       /* [p0, p1, p2, p3] */
    movq    2(%esi), %mm1       /* [p1, p2, p3, p4] */
    pshufw  $0x50, %mm0, %mm2   /* [p0, p0, p1, p1] */
    pshufw  $0xE9, %mm1, %mm3   /* [p2, p3, p3, p4] */
    movq    %mm2, 0(%edi)
    movq    %mm3, 8(%edi)
    addl    $10, %esi
    addl    $16, %edi
    decl    %ecx
    jnz     1b
2:
    popl    %edi
    popl    %esi
    ret

/*
 * void nn_horiz_5to16_mmx2(uint16_t *dst, const uint16_t *src, uint32_t groups)
 * Expands 5 source pixels -> 16 output pixels matching `src[(i * 5) >> 4]`.
 */
.globl _nn_horiz_5to16_mmx2
_nn_horiz_5to16_mmx2:
    pushl   %esi
    pushl   %edi
    movl    12(%esp), %edi
    movl    16(%esp), %esi
    movl    20(%esp), %ecx
    testl   %ecx, %ecx
    jz      2f
1:
    movq    0(%esi), %mm0       /* [p0, p1, p2, p3] */
    movq    2(%esi), %mm1       /* [p1, p2, p3, p4] */
    pshufw  $0x00, %mm0, %mm2   /* [p0, p0, p0, p0] */
    pshufw  $0x95, %mm0, %mm3   /* [p1, p1, p1, p2] */
    pshufw  $0xFA, %mm0, %mm4   /* [p2, p2, p3, p3] */
    pshufw  $0xFE, %mm1, %mm5   /* [p3, p4, p4, p4] */
    movq    %mm2, 0(%edi)
    movq    %mm3, 8(%edi)
    movq    %mm4, 16(%edi)
    movq    %mm5, 24(%edi)
    addl    $10, %esi
    addl    $32, %edi
    decl    %ecx
    jnz     1b
2:
    popl    %edi
    popl    %esi
    ret

/*
 * void blit_8to16_row(uint32_t *dst32, const uint32_t *src32,
 *                     const uint32_t *dac32, uint32_t quads)
 * Converts 4 8bpp pixels/iter -> 2 RGB565/555 dwords using split 2 KB LUT:
 *   dac32[0..255] = c, dac32[256..511] = c << 16 (at +1024).
 * Zero 66h prefixes, zero movzx partial-reg stalls, zero Pentium P55C AGIs.
 */
.globl _blit_8to16_row
_blit_8to16_row:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp

    /* stack: ebp(4) edi(4) esi(4) ebx(4) ret(4) -> args at +20..+32 */
    movl    20(%esp), %edi      /* dst32 */
    movl    24(%esp), %esi      /* src32 */
    movl    28(%esp), %ebp      /* dac32 */
    movl    32(%esp), %ecx      /* quads */
    testl   %ecx, %ecx
    jz      .L8t16_done

.L8t16_loop:
    movzbl  0(%esi), %eax
    movzbl  1(%esi), %ebx
    movzbl  2(%esi), %edx
    movl    0(%ebp,%eax,4), %eax
    movl    1024(%ebp,%ebx,4), %ebx
    orl     %ebx, %eax
    movl    0(%ebp,%edx,4), %edx
    movzbl  3(%esi), %ebx
    movl    %eax, 0(%edi)
    addl    $4, %esi
    movl    1024(%ebp,%ebx,4), %ebx
    addl    $8, %edi
    orl     %ebx, %edx
    movl    %edx, -4(%edi)
    decl    %ecx
    jnz     .L8t16_loop

.L8t16_done:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/*
 * void vbe_hash_row_mmx(const uint32_t *raw32, uint32_t n_dwords,
 *                       uint32_t *out_h1, uint32_t *out_h2)
 * Base MMX1 64-bit row digest (caller holds simd_fpu_begin; zero .rodata relocs).
 */
.globl _vbe_hash_row_mmx
_vbe_hash_row_mmx:
    pushl   %esi
    pushl   %ebx
    movl    12(%esp), %esi      /* raw32 */
    movl    16(%esp), %ecx      /* n_dwords */

    movl    $0x85EBCA6B, %eax
    movl    $0x9E3779B9, %ebx
    movd    %eax, %mm0
    movd    %ebx, %mm4
    movl    $0x27D4EB4F, %eax
    movl    $0xC2B2AE35, %ebx
    psllq   $32, %mm4
    movd    %eax, %mm1
    por     %mm4, %mm0          /* mm0 = [0x9E3779B9, 0x85EBCA6B] */
    movd    %ebx, %mm5
    movl    $1, %eax
    movl    $2, %ebx
    psllq   $32, %mm5
    movd    %eax, %mm7
    por     %mm5, %mm1          /* mm1 = [0xC2B2AE35, 0x27D4EB4F] */
    movd    %ebx, %mm5
    pxor    %mm6, %mm6          /* mm6 = [0, 0] position counter */
    psllq   $32, %mm5
    por     %mm5, %mm7          /* mm7 = [2, 1] */

    movl    %ecx, %edx
    shrl    $2, %ecx
    jz      .Lvh_tail

.Lvh_loop4:
    movq    0(%esi), %mm2
    movq    %mm0, %mm4
    pslld   $7, %mm0
    paddd   %mm7, %mm6
    psrld   $25, %mm4
    movq    %mm1, %mm5
    por     %mm4, %mm0
    movq    8(%esi), %mm3
    pslld   $13, %mm1
    paddd   %mm2, %mm0
    psrld   $19, %mm5
    pxor    %mm6, %mm3
    por     %mm5, %mm1
    addl    $16, %esi
    pxor    %mm3, %mm1
    paddd   %mm3, %mm0
    paddd   %mm2, %mm1
    decl    %ecx
    jnz     .Lvh_loop4

.Lvh_tail:
    movq    %mm0, %mm4
    psrlq   $32, %mm4
    movq    %mm1, %mm5
    psrlq   $32, %mm5
    movd    %mm0, %eax
    movd    %mm4, %ebx
    roll    $5, %ebx
    xorl    %ebx, %eax
    movd    %mm1, %ecx
    movd    %mm5, %ebx
    roll    $11, %ebx
    addl    %ebx, %ecx

    andl    $3, %edx
    jz      .Lvh_finalize
.Lvh_tail_loop:
    movl    (%esi), %ebx
    roll    $7, %eax
    addl    $4, %esi
    addl    %ebx, %eax
    roll    $13, %ecx
    xorl    %ebx, %ecx
    decl    %edx
    jnz     .Lvh_tail_loop

.Lvh_finalize:
    movl    %eax, %ebx
    shrl    $16, %ebx
    xorl    %ebx, %eax
    movl    %ecx, %ebx
    shrl    $15, %ebx
    xorl    %ebx, %ecx

    movl    20(%esp), %esi      /* out_h1 */
    movl    24(%esp), %edx      /* out_h2 */
    movl    %eax, (%esi)
    movl    %ecx, (%edx)
    popl    %ebx
    popl    %esi
    ret
