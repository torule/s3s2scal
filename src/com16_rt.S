/*
 * com16_rt.S - Shared real-mode 16-bit DOS .COM startup and BIOS/PCI/VGA/JLM runtime
 *
 * Linked at 0x0100 via com16.ld alongside freestanding `gcc -m16` C programs.
 * Note on `.code16gcc` ABI:
 *   GCC `-m16` uses 32-bit `calll`/`retl` (pushing 4-byte return addresses) and
 *   32-bit stack arguments, and expects the upper 16 bits of `%esp` to be zero so
 *   `(%esp)` addressing matches `%sp`. Each routine below sits in its own `.text.*`
 *   section so `ld --gc-sections` drops unused helpers from smaller `.COM` binaries.
 */
.code16gcc

.section .text.start, "ax"
.globl _start
_start:
    cld
    pushw   %cs
    popw    %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movzwl  %sp, %esp

    /* Ensure at least 1 KB of stack remains above NOLOAD .bss in constrained MCBs */
    cmpl    $(__bss_end + 1024), %esp
    jae     1f
    movl    $.Lmsg_oom, %edx
    movb    $0x09, %ah
    int     $0x21
    movw    $0x4C01, %ax
    int     $0x21
1:
    /* Zero .bss (DOS .COM loads only file bytes, not NOLOAD BSS) */
    movl    $__bss_start, %edi
    movl    $__bss_end, %ecx
    subl    %edi, %ecx
    xorb    %al, %al
    rep stosb

    /* Copy PSP command tail (0x0080..0x00FF) into g_psp_cmd */
    movl    $0x0080, %esi
    movl    $g_psp_cmd, %edi
    movl    $128, %ecx
    rep movsb

    call    com16_main

    movb    $0x4C, %ah
    int     $0x21

.Lmsg_oom:
    .ascii  "Insufficient conventional memory.\r\n$"

/* --- Port I/O (8/16-bit outb/outw/inb are inline in com16_rt.h) --- */

.section .text.outl, "ax"
.globl outl
outl:
    movw    4(%esp), %dx
    movl    8(%esp), %eax
    outl    %eax, %dx
    ret

.section .text.inl, "ax"
.globl inl
inl:
    movw    4(%esp), %dx
    inl     %dx, %eax
    ret

.section .text.outsb_rep, "ax"
.globl outsb_rep
outsb_rep:
    pushl   %esi
    movw    8(%esp), %dx
    movl    12(%esp), %esi
    movzwl  16(%esp), %ecx
    rep outsb
    popl    %esi
    ret

/* --- Far Memory Access (regparm(3): %ax = seg, %dx = off, %cl/%cx = val) --- */

.section .text.far_poke8, "ax"
.globl far_poke8
far_poke8:
    pushw   %es
    movw    %ax, %es
    movzwl  %dx, %edx
    movb    %cl, %es:(%edx)
    popw    %es
    ret

.section .text.far_poke16, "ax"
.globl far_poke16
far_poke16:
    pushw   %es
    movw    %ax, %es
    movzwl  %dx, %edx
    movw    %cx, %es:(%edx)
    popw    %es
    ret

.section .text.far_peek8, "ax"
.globl far_peek8
far_peek8:
    pushw   %es
    movw    %ax, %es
    movzwl  %dx, %edx
    movzbl  %es:(%edx), %eax
    popw    %es
    ret

.section .text.far_peek16, "ax"
.globl far_peek16
far_peek16:
    pushw   %es
    movw    %ax, %es
    movzwl  %dx, %edx
    movzwl  %es:(%edx), %eax
    popw    %es
    ret

.section .text.far_peek32, "ax"
.globl far_peek32
far_peek32:
    pushw   %es
    movw    %ax, %es
    movzwl  %dx, %edx
    movl    %es:(%edx), %eax
    popw    %es
    ret

.section .text.far_memset, "ax"
.globl far_memset
far_memset:
    pushl   %edi
    pushw   %es
    movw    10(%esp), %es
    movzwl  14(%esp), %edi
    movb    18(%esp), %al
    movzwl  22(%esp), %ecx
    rep stosb
    popw    %es
    popl    %edi
    ret

.section .text.far_memset16, "ax"
.globl far_memset16
far_memset16:
    pushl   %edi
    pushw   %es
    movw    10(%esp), %es
    movzwl  14(%esp), %edi
    movw    18(%esp), %ax
    movzwl  22(%esp), %ecx
    rep stosw
    popw    %es
    popl    %edi
    ret

.section .text.far_memcpy_to, "ax"
.globl far_memcpy_to
far_memcpy_to:
    pushl   %esi
    pushl   %edi
    pushw   %es
    movw    14(%esp), %es
    movzwl  18(%esp), %edi
    movl    22(%esp), %esi
    movzwl  26(%esp), %ecx
    rep movsb
    popw    %es
    popl    %edi
    popl    %esi
    ret

.section .text.far_vram_copy, "ax"
.globl far_vram_copy
far_vram_copy:
    pushl   %esi
    pushl   %edi
    pushw   %ds
    pushw   %es
    movw    16(%esp), %ax
    movzwl  20(%esp), %edi
    movzwl  24(%esp), %esi
    movzwl  28(%esp), %ecx
    movw    %ax, %ds
    movw    %ax, %es
    rep movsb
    popw    %es
    popw    %ds
    popl    %edi
    popl    %esi
    ret

.section .text.far_vram_copy_seg, "ax"
.globl far_vram_copy_seg
far_vram_copy_seg:
    pushl   %esi
    pushl   %edi
    pushw   %ds
    pushw   %es
    movw    16(%esp), %es
    movzwl  20(%esp), %edi
    movw    24(%esp), %ds
    movzwl  28(%esp), %esi
    movzwl  32(%esp), %ecx
    rep movsb
    popw    %es
    popw    %ds
    popl    %edi
    popl    %esi
    ret

/* --- S3S2SCAL.DLL V86 API --- */

.section .text.cpu_is_v86, "ax"
.globl cpu_is_v86
cpu_is_v86:
    smsw    %ax
    andl    $1, %eax
    ret

.section .text.s3_detect, "ax"
.globl s3_detect
s3_detect:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es

    /* Must be running in V86 mode (SMSW bit 0) */
    smsw    %ax
    testw   $1, %ax
    jz      1f

    xorw    %di, %di
    movw    %di, %es
    movw    $0x1684, %ax
    movw    $0x6668, %bx
    int     $0x2F
    cmpb    $0, %al
    jne     1f
    movw    %es, %ax
    orw     %di, %ax
    jz      1f

    movw    %di, api_off
    movw    %es, api_seg
    movl    $1, %eax
    jmp     2f
1:
    xorl    %eax, %eax
2:
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.s3_cmd, "ax"
.globl s3_cmd
s3_cmd:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es

    /* stack: es(2) ebp(4) edi(4) esi(4) ebx(4) ret(4) cmd(4) out_ebx(4) => +22 */
    movl    22(%esp), %eax
    lcallw  *api_off

    movl    26(%esp), %ecx
    testl   %ecx, %ecx
    jz      1f
    movl    %ebx, (%ecx)
1:
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.s3_call, "ax"
.globl s3_call
s3_call:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es

    /* stack: es(2) ebp(4) edi(4) esi(4) ebx(4) ret(4) regs_ptr(+22) */
    movl    22(%esp), %ecx
    movl    0(%ecx), %eax
    movl    4(%ecx), %ebx
    movl    12(%ecx), %edx
    movl    16(%ecx), %esi
    movl    20(%ecx), %edi
    movl    24(%ecx), %ebp
    movl    8(%ecx), %ecx
    lcallw  *api_off

    pushl   %ecx
    movl    26(%esp), %ecx
    movl    %eax, 0(%ecx)
    movl    %ebx, 4(%ecx)
    movl    %edx, 12(%ecx)
    movl    %esi, 16(%ecx)
    movl    %edi, 20(%ecx)
    movl    %ebp, 24(%ecx)
    popl    %eax
    movl    %eax, 8(%ecx)

    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/* --- PCI BIOS --- */

.section .text.pci_bios_present, "ax"
.globl pci_bios_present
pci_bios_present:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movw    $0xB101, %ax
    xorl    %edi, %edi
    pushw   %es
    int     $0x1A
    popw    %es
    jc      1f
    cmpb    $0, %ah
    jne     1f
    cmpl    $0x20494350, %edx       /* 'PCI ' */
    jne     1f
    movl    $1, %eax
    jmp     2f
1:
    xorl    %eax, %eax
2:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.pci_bios_read32, "ax"
.globl pci_bios_read32
pci_bios_read32:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movw    20(%esp), %bx
    movzbw  24(%esp), %di
    movw    $0xB10A, %ax
    pushw   %es
    int     $0x1A
    popw    %es
    jc      1f
    cmpb    $0, %ah
    jne     1f
    movl    28(%esp), %edx
    movl    %ecx, (%edx)
    movl    $1, %eax
    jmp     2f
1:
    xorl    %eax, %eax
2:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/* --- Video BIOS (INT 10h) --- */

.section .text.int10_set_mode, "ax"
.globl int10_set_mode
int10_set_mode:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movzbw  22(%esp), %ax
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_set_page, "ax"
.globl int10_set_page
int10_set_page:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movb    $0x05, %ah
    movb    22(%esp), %al
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_set_cursor_pos, "ax"
.globl int10_set_cursor_pos
int10_set_cursor_pos:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movb    $0x02, %ah
    xorb    %bh, %bh
    movb    22(%esp), %dh
    movb    26(%esp), %dl
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_set_cursor_shape, "ax"
.globl int10_set_cursor_shape
int10_set_cursor_shape:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movb    $0x01, %ah
    movw    22(%esp), %cx
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_set_8x8_font, "ax"
.globl int10_set_8x8_font
int10_set_8x8_font:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movw    $0x1112, %ax
    xorw    %bx, %bx
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_set_blink, "ax"
.globl int10_set_blink
int10_set_blink:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movw    $0x1003, %ax
    movb    22(%esp), %bl
    xorb    %bh, %bh
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_get_font_8x8, "ax"
.globl int10_get_font_8x8
int10_get_font_8x8:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    xorw    %ax, %ax
    movw    %ax, %es
    xorl    %ebp, %ebp
    movw    $0x1130, %ax
    movw    $0x0300, %bx
    int     $0x10
    movw    %es, %ax
    movw    %bp, %dx
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    movl    4(%esp), %ecx
    movw    %ax, (%ecx)
    movl    8(%esp), %ecx
    movw    %dx, (%ecx)
    ret

.section .text.int10_teletype, "ax"
.globl int10_teletype
int10_teletype:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movb    22(%esp), %al
    movb    26(%esp), %bl
    movb    $0x0E, %ah
    xorb    %bh, %bh
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_set_scanlines, "ax"
.globl int10_set_scanlines
int10_set_scanlines:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movb    $0x12, %ah
    movb    22(%esp), %al
    movb    $0x30, %bl
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_scroll, "ax"
.globl int10_scroll
int10_scroll:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    /* stack: es(2) ebp(4) edi(4) esi(4) ebx(4) ret(4) ah(+22) lines(+26) attr(+30) top(+34) left(+38) bot(+42) right(+46) */
    movb    22(%esp), %ah
    movb    26(%esp), %al
    movb    30(%esp), %bh
    movb    34(%esp), %ch
    movb    38(%esp), %cl
    movb    42(%esp), %dh
    movb    46(%esp), %dl
    int     $0x10
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_vbe_query, "ax"
.globl int10_vbe_query
int10_vbe_query:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movw    %ds, %ax
    movw    %ax, %es
    movw    22(%esp), %ax
    movw    26(%esp), %cx
    movw    30(%esp), %di
    int     $0x10
    movzwl  %ax, %eax
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.int10_call, "ax"
.globl int10_call
int10_call:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    pushw   %es
    movw    26(%esp), %es
    movl    22(%esp), %ecx
    movl    0(%ecx), %eax
    movl    4(%ecx), %ebx
    movl    12(%ecx), %edx
    movl    16(%ecx), %esi
    movl    20(%ecx), %edi
    movl    24(%ecx), %ebp
    movl    8(%ecx), %ecx
    int     $0x10
    pushl   %ecx
    movl    26(%esp), %ecx
    movl    %eax, 0(%ecx)
    movl    %ebx, 4(%ecx)
    movl    %edx, 12(%ecx)
    movl    %esi, 16(%ecx)
    movl    %edi, 20(%ecx)
    movl    %ebp, 24(%ecx)
    popl    %eax
    movl    %eax, 8(%ecx)
    movw    %es, %ax
    movzwl  %ax, %eax
    popw    %es
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/* Exercise planar #PF x86 opcode decoding on 0xA000:off (uses 4 bytes at off..off+3) */
.section .text.pf_opcodes_selftest, "ax"
.globl pf_opcodes_selftest
pf_opcodes_selftest:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushw   %ds
    pushw   %es
    movw    $0xA000, %ax
    movw    %ax, %es
    /* stack: es(2) + ds(2) + edi(4) + esi(4) + ebx(4) + ret(4) = 20 -> off at 20(%esp) */
    movzwl  20(%esp), %ebx

    /* Duplicate 0x66 prefix 32-bit write + readback */
    .byte   0x66
    movl    $0x00011234, %es:(%bx)
    cmpl    $0x00011234, %es:(%bx)
    jne     .Lpf_fail

    /* BTS imm8: bit 0 was 0 -> CF=0, val=0x1235 */
    btsw    $0, %es:(%bx)
    jc      .Lpf_fail
    /* BTR imm8: bit 2 was 1 -> CF=1, val=0x1231 */
    btrw    $2, %es:(%bx)
    jnc     .Lpf_fail
    /* BTC reg: bit 12 was 1 -> CF=1, val=0x0231 */
    movw    $12, %ax
    btcw    %ax, %es:(%bx)
    jnc     .Lpf_fail
    /* BT reg: bit 9 is 1 -> CF=1 */
    movw    $9, %ax
    btw     %ax, %es:(%bx)
    jnc     .Lpf_fail
    /* Negative bit offset BT: off=0x0231, off+2=0x0001; bit -7 from off+2 is bit 9 of off (=1) */
    movw    $-7, %ax
    btw     %ax, %es:2(%bx)
    jnc     .Lpf_fail
    cmpw    $0x0231, %es:(%bx)
    jne     .Lpf_fail

    /* BSF / BSR on 0x0231 (lowest set bit = 0, highest set bit = 9) + zero-input ZF=1 */
    bsfw    %es:(%bx), %dx
    cmpw    $0, %dx
    jne     .Lpf_fail
    bsrw    %es:(%bx), %dx
    cmpw    $9, %dx
    jne     .Lpf_fail
    movw    $0x0000, %es:2(%bx)
    movw    $0x7777, %dx
    bsfw    %es:2(%bx), %dx
    jnz     .Lpf_fail
    cmpw    $0x7777, %dx
    jne     .Lpf_fail

    /* SHLD imm8: (0x0231 << 4) | (0xABCD >> 12) = 0x231A */
    movw    $0xABCD, %ax
    shldw   $4, %ax, %es:(%bx)
    cmpw    $0x231A, %es:(%bx)
    jne     .Lpf_fail

    /* SHRD CL: (0x231A >> 4) | (0x5678 << 12) = 0x8231 */
    movb    $4, %cl
    movw    $0x5678, %ax
    shrdw   %cl, %ax, %es:(%bx)
    cmpw    $0x8231, %es:(%bx)
    jne     .Lpf_fail

    /* 16-bit SHLD with CL=20 (> 16) must not fault */
    movb    $20, %cl
    movw    $0x1357, %ax
    shldw   %cl, %ax, %es:(%bx)
    movw    $0x8231, %es:(%bx)

    /* MOVZX & MOVSX from planar memory (0x31 -> 0x0031, 0x82 -> 0xFF82) */
    movzbw  %es:(%bx), %ax
    cmpw    $0x0031, %ax
    jne     .Lpf_fail
    movsbw  %es:1(%bx), %ax
    cmpw    $0xFF82, %ax
    jne     .Lpf_fail

    /* XLATB from DS:BX+AL (0xA000:off + 1 -> high byte 0x82) */
    movw    %es, %ax
    movw    %ax, %ds
    movb    $1, %al
    xlatb
    cmpb    $0x82, %al
    jne     .Lpf_fail

    /* XCHG, INC/DEC (must preserve CF=1), NOT/NEG, ADC/SBB, ROR, and REPNE SCASB */
    movw    $0x1122, %ax
    xchgw   %ax, %es:2(%bx)
    cmpw    $0x0000, %ax
    jne     .Lpf_fail
    stc
    incw    %es:2(%bx)
    jnc     .Lpf_fail
    stc
    decw    %es:2(%bx)
    jnc     .Lpf_fail
    cmpw    $0x1122, %es:2(%bx)
    jne     .Lpf_fail
    notw    %es:2(%bx)
    cmpw    $0xEEDD, %es:2(%bx)
    jne     .Lpf_fail
    negw    %es:2(%bx)
    jnc     .Lpf_fail
    cmpw    $0x1123, %es:2(%bx)
    jne     .Lpf_fail
    stc
    adcw    $0x000C, %es:2(%bx)
    cmpw    $0x1130, %es:2(%bx)
    jne     .Lpf_fail
    rorw    $4, %es:2(%bx)
    cmpw    $0x0113, %es:2(%bx)
    jne     .Lpf_fail

    /* REPNE SCASB across off..off+3 (bytes: 31, 82, 13, 01 -> match 0x13 at index 2, CX=1 left) */
    movw    %bx, %di
    movb    $0x13, %al
    movw    $4, %cx
    repne scasb
    jne     .Lpf_fail
    cmpw    $1, %cx
    jne     .Lpf_fail

    /* PUSH [0xA000:off] -> DX == 0x8231 */
    pushw   %es:(%bx)
    popw    %dx
    cmpw    $0x8231, %dx
    jne     .Lpf_fail

    /* POP [0xA000:off] <- 0x5AA5 */
    pushw   $0x5AA5
    popw    %es:(%bx)
    cmpw    $0x5AA5, %es:(%bx)
    jne     .Lpf_fail

    /* SETcc [0xA000:off]: ZF=1 -> sete=1, setne=0; signed -1 < 0 -> setl=1, setg=0;
       unsigned CF=1 -> setb=1, setae=0; unsigned 2 > 1 -> seta=1, setbe=0 */
    xorw    %ax, %ax
    sete    %es:(%bx)
    setne   %es:1(%bx)
    cmpw    $0x0001, %es:(%bx)
    jne     .Lpf_fail
    movw    $-1, %ax
    cmpw    $0, %ax
    setl    %es:(%bx)
    setg    %es:1(%bx)
    cmpw    $0x0001, %es:(%bx)
    jne     .Lpf_fail
    stc
    setb    %es:2(%bx)
    setae   %es:3(%bx)
    cmpw    $0x0001, %es:2(%bx)
    jne     .Lpf_fail
    movw    $2, %ax
    cmpw    $1, %ax
    seta    %es:2(%bx)
    setbe   %es:3(%bx)
    cmpw    $0x0001, %es:2(%bx)
    jne     .Lpf_fail

    /* 32-bit SHLD / SHRD on [0xA000:off] */
    movl    $0x12345678, %es:(%bx)
    movl    $0x9ABCDEF0, %eax
    shldl   $8, %eax, %es:(%bx)
    cmpl    $0x3456789A, %es:(%bx)
    jne     .Lpf_fail
    shrdl   $8, %eax, %es:(%bx)
    cmpl    $0xF0345678, %es:(%bx)
    jne     .Lpf_fail

    movl    $0x00000000, %es:(%bx)
    movl    $1, %eax
    jmp     .Lpf_done
.Lpf_fail:
    movl    $0x00000000, %es:(%bx)
    xorl    %eax, %eax
.Lpf_done:
    popw    %es
    popw    %ds
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/* --- Keyboard, DOS I/O & Sync --- */

.section .text.kbhit, "ax"
.globl kbhit
kbhit:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movb    $0x01, %ah
    int     $0x16
    jz      1f
    movl    $1, %eax
    jmp     2f
1:
    xorl    %eax, %eax
2:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.getch_bios, "ax"
.globl getch_bios
getch_bios:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    xorb    %ah, %ah
    int     $0x16
    movzwl  %ax, %eax
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.dos_puts, "ax"
.globl dos_puts
dos_puts:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movl    20(%esp), %edx
    movb    $0x09, %ah
    int     $0x21
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.dos_write, "ax"
.globl dos_write
dos_write:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movw    $1, %bx
    movl    20(%esp), %edx
    movw    24(%esp), %cx
    movb    $0x40, %ah
    int     $0x21
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.dos_write_file, "ax"
.globl dos_write_file
dos_write_file:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movl    20(%esp), %edx
    xorw    %cx, %cx
    movb    $0x3C, %ah
    int     $0x21
    jc      1f
    movw    %ax, %bx
    movl    24(%esp), %edx
    movw    28(%esp), %cx
    movb    $0x40, %ah
    int     $0x21
    pushfw
    movw    %ax, %dx
    movb    $0x3E, %ah
    int     $0x21
    popfw
    jc      1f
    cmpw    28(%esp), %dx
    jne     1f
    movl    $1, %eax
    jmp     2f
1:
    xorl    %eax, %eax
2:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.cpu_hlt, "ax"
.globl cpu_hlt
cpu_hlt:
    sti
    hlt
    ret

/*
 * Wait for a fresh vertical retrace rising edge (bit 3 of status_port: 0x3DA in
 * color modes, 0x3BA in Mode 07h):
 *   1. Spin until bit 3 is 0 (in case we entered mid-vblank) so we never advance
 *      multiple frames within the same vblank pulse.
 *   2. Spin until bit 3 becomes 1 (start of vertical retrace).
 *   Bounded by a 60,000-iteration timeout so stuck/absent status bits never hang DOS.
 */
.section .text.wait_vblank, "ax"
.globl wait_vblank
wait_vblank:
    movw    4(%esp), %dx
    movl    $60000, %ecx
1:
    inb     %dx, %al
    testb   $0x08, %al
    jz      2f
    decl    %ecx
    jnz     1b
    ret
2:
    movl    $60000, %ecx
3:
    inb     %dx, %al
    testb   $0x08, %al
    jnz     4f
    decl    %ecx
    jnz     3b
4:
    ret

/* --- CPUID, RDTSC, & VBlank Rising-Edge Scanout Timing (used by S3S2MARK.COM) --- */

.section .text.cpu_cpuid, "ax"
.globl cpu_cpuid
cpu_cpuid:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    /* stack: edi(4) + esi(4) + ebx(4) + ret(4) = 16 -> leaf=16, eax=20, ebx=24, ecx=28, edx=32 */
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
    jz      1f

    movl    16(%esp), %eax
    cpuid
    movl    20(%esp), %esi
    testl   %esi, %esi
    jz      3f
    movl    %eax, (%esi)
3:  movl    24(%esp), %esi
    testl   %esi, %esi
    jz      4f
    movl    %ebx, (%esi)
4:  movl    28(%esp), %esi
    testl   %esi, %esi
    jz      5f
    movl    %ecx, (%esi)
5:  movl    32(%esp), %esi
    testl   %esi, %esi
    jz      6f
    movl    %edx, (%esi)
6:  movl    $1, %eax
    jmp     2f
1:
    xorl    %eax, %eax
2:
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .text.rdtsc_read, "ax"
.globl rdtsc_read
rdtsc_read:
    rdtsc
    movl    4(%esp), %ecx
    movl    %eax, (%ecx)
    movl    8(%esp), %ecx
    movl    %edx, (%ecx)
    ret

/*
 * uint32_t measure_vblank_inb_tsc(uint16_t status_port, uint32_t *out_base_tsc)
 *   1. Spins until (inb(status_port) & 0x08) == 0 so Ring-0 g_vv.sync.prev_vsync
 *      resets cleanly to 0 outside vertical retrace.
 *   2. Brackets each `inb(status_port)` with `rdtsc` until bit 3 rises (0 -> 1),
 *      returning the exact cycle count spent inside the rising-edge `inb` (which
 *      executes Ring-0 `render_frame_now()` synchronously) while recording the
 *      minimum non-edge `inb` trap cost in `*out_base_tsc`.
 *   Returns 0xFFFFFFFF on timeout.
 */
.section .text.measure_vblank_inb_tsc, "ax"
.globl measure_vblank_inb_tsc
measure_vblank_inb_tsc:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    /* stack: ebp(4) + edi(4) + esi(4) + ebx(4) + ret(4) = 20 -> port=20, out_base=24 */
    movzwl  20(%esp), %ebx
    movw    %bx, %dx
    movl    $2000000, %edi
.Lmvb_wait_low:
    inb     %dx, %al
    testb   $0x08, %al
    jz      .Lmvb_prep_high
    decl    %edi
    jnz     .Lmvb_wait_low
    movl    $0xFFFFFFFF, %eax
    jmp     .Lmvb_done

.Lmvb_prep_high:
    movl    $0xFFFFFFFF, %ebp
    movl    $4000000, %edi
.Lmvb_poll_high:
    rdtsc
    movl    %eax, %esi
    movw    %bx, %dx
    inb     %dx, %al
    movb    %al, %cl
    rdtsc
    subl    %esi, %eax
    testb   $0x08, %cl
    jnz     .Lmvb_got_edge
    cmpl    %ebp, %eax
    jae     1f
    movl    %eax, %ebp
1:
    decl    %edi
    jnz     .Lmvb_poll_high
    movl    $0xFFFFFFFF, %eax
    jmp     .Lmvb_done

.Lmvb_got_edge:
    movl    24(%esp), %ecx
    testl   %ecx, %ecx
    jz      .Lmvb_done
    cmpl    $0xFFFFFFFF, %ebp
    je      .Lmvb_done
    movl    %ebp, (%ecx)

.Lmvb_done:
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/* --- Temporary Real-Mode / V86 IVT[0x10] TSR Chain Probe (used by S3S2TEST ST02) --- */
.section .text.ivt10_probe, "ax"
.code16
ivt10_probe_isr:
    pushfw
    incl    %cs:ivt10_hits
    popfw
    ljmpw   *%cs:ivt10_prev
.code16gcc

.globl ivt10_probe_install
ivt10_probe_install:
    pushw   %es
    xorw    %ax, %ax
    movw    %ax, %es
    movl    $0, ivt10_hits
    pushfl
    cli
    movl    %es:0x0040, %eax
    movl    %eax, ivt10_prev
    movw    $ivt10_probe_isr, %es:0x0040
    movw    %cs, %es:0x0042
    popfl
    popw    %es
    ret

.globl ivt10_probe_hits
ivt10_probe_hits:
    movl    ivt10_hits, %eax
    ret

.globl ivt10_probe_remove
ivt10_probe_remove:
    pushw   %es
    xorw    %ax, %ax
    movw    %ax, %es
    pushfl
    cli
    movl    ivt10_prev, %eax
    movl    %eax, %es:0x0040
    popfl
    popw    %es
    ret

.section .data.ivt10_probe, "aw"
ivt10_prev: .long 0
ivt10_hits: .long 0

.section .data.s3api, "aw"
api_off: .word 0
api_seg: .word 0

.section .text.vbe_call_winfunc, "ax"
.globl vbe_call_winfunc
vbe_call_winfunc:
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    movl    20(%esp), %eax
    movw    %ax, wf_off
    shrl    $16, %eax
    movw    %ax, wf_seg
    movw    24(%esp), %bx
    movw    28(%esp), %dx
    pushw   %es
    movw    $0x4F05, %ax
    lcallw  *wf_off
    cld
    popw    %es
    movzwl  %ax, %eax
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

.section .data.vbe_wf, "aw"
wf_off: .word 0
wf_seg: .word 0

.section .bss.psp, "aw", @nobits
.globl g_psp_cmd
g_psp_cmd: .space 128
