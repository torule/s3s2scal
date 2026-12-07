/*
 * s3s2test_main.c -> S3S2TEST.COM - Automated 24-Check VGA / S3S2SCAL Self-Test
 *
 * Programmatically verifies every non-visual hardware and virtualization contract
 * (BIOS modes/BDA, S3S2SCAL JLM V86 API, Plane-2 0xA0000+0xB8000 aliases & ALU,
 * optional /M Mode 07h 0xB0000/0x3BA, 0x3DA/AC flip-flop, CR11 write-protect lock,
 * 6-bit DAC/0x3C6/0x3C7/REP OUTSB, BIOS AH=10h incl. trapped 0xA0000 guest buffers,
 * AH=1Bh/1Ch + VBE 4F00h/4F01h, CGA 04h/06h, Chain-4 <-> Mode X sync, Planar Write
 * Modes 0..3 & Read Mode 1, Mode 11h BIOS teletype/scroll, Ring-0 #PF x86 opcodes,
 * S3S2SCAL DBG unhandled #PF delta == 0, and VBE 1.2/2.0 API virtualization) and
 * produces a structured report.
 *
 * Usage:
 *   S3S2TEST [/I] [/M] [/O:file] [/?]
 *     (default)  Run all 24 checks, print report to stdout, exit 0=PASS / 1=FAIL
 *     /I         Display interactive 25-row color-coded results UI ([W] save, [R] re-run)
 *     /M         Enable ST07 Mode 07h (0xB0000 mono) check (avoid if UMBs use B000-B7FF)
 *     /O:file    Also write the plain-text report to file (exit 2 on write error)
 *     /?         Show usage help
 *
 * UI color convention: red backgrounds (0x4F) are reserved strictly for errors/failures.
 */
#include "com16_rt.h"
#include "cmd_parse.h"
#include "version.h"

static const char g_ver_ident[] __attribute__((used, section(".rodata.ver_ident"))) =
    "$VER: S3S2TEST.COM " S3_VER_STR;

#define KEY_ESC   0x1Bu
#define KEY_ENTER 0x0Du

enum { ST_PASS = 0, ST_FAIL = 1, ST_SKIP = 2 };
#define NUM_SELFTESTS 24

static const char * const g_st_names[NUM_SELFTESTS] = {
    "CPU, Timer & ROM 8x8 Font",
    "S3S2SCAL API, IVT10 & PTE",
    "BIOS Mode 03h (80x25 Text)",
    "BIOS Mode 01h (40x25 Text)",
    "Text 80x50, 80x43 & 200-Line",
    "Text Plane-2 Font RAM & ALU",
    "Mode 07h Mono (0xB0000 / 0x3BA)",
    "VGA Status 0x3DA & AC PAS/Flip",
    "CRTC R/W & CR11 Protect Lock",
    "DAC 6-Bit RAM, Pel Mask & OUTSB",
    "BIOS Palette, GraySum & BL=31h",
    "BIOS AH=1Bh State & VBE 4F00/01",
    "CGA Modes 04h & 06h (0xB8000)",
    "Chain-4, Mode Y/X & #PF Chain4",
    "Planar WM0, ALU/Rot & Odd/Even",
    "Planar Write Mode 1 & Fast Copy",
    "Planar Write Modes 2/3 & RM1",
    "Modes 0Fh & 11h Mono/2-Col Gfx",
    "#PF V86 Opcode Suite (Core+Ext)",
    "Ring-0 Unhandled #PF Audit",
    "VBE 1.2/2.0 4F00/4F01/4F0A",
    "VBE 0101h Banked 4F05 & WinFunc",
    "VBE 4F06/4F07/4F08 & 4F09 BGRX",
    "VBE 16/15bpp Modes & Return 03h"
};

/* --- Global State --- */
static uint8_t  g_s3_loaded = 0;
static uint8_t  g_savage_hw = 0;
static uint8_t  g_ct_hiqv_hw = 0;
static uint8_t  g_init_scaling = 0;
static uint8_t  g_init_lb1610 = 0;
static uint8_t  g_init_vbe_virt = 1;
static uint8_t  g_init_vsync70 = 0;
static uint32_t g_bar0 = 0;
static uint32_t g_init_ext_eax = 0;
static uint32_t g_init_ext_ebp = 0;

static uint16_t g_font_seg = 0xF000u;
static uint16_t g_font_off = 0xFA6Eu;

static uint8_t  g_enable_mono = 0;
static uint8_t  g_interactive = 0;
static char     g_out_file[64];

static uint8_t  g_st_v86 = 0;
static uint8_t  g_st_status[NUM_SELFTESTS];
static char     g_st_detail[NUM_SELFTESTS][32];
static uint8_t  g_st_pass_cnt = 0;
static uint8_t  g_st_fail_cnt = 0;
static uint8_t  g_st_skip_cnt = 0;

static uint8_t  g_vbe_buf[512];
static uint8_t  g_vbe_pal4[16];
static uint8_t  g_dac_buf[64];
static uint32_t g_dbg_u32[64];
static char     g_report_buf[4096];
static uint8_t  g_ui_scroll = 0;

/* --- String & Formatting Helpers --- */
static char *append_str(char *dst, const char *src) {
    while (*src) *dst++ = *src++;
    *dst = '\0';
    return dst;
}

static char *append_str_max(char *dst, const char *src, int max_len) {
    int i = 0;
    while (*src && i < max_len) {
        *dst++ = *src++;
        i++;
    }
    *dst = '\0';
    return dst;
}

static char *append_uint(char *dst, uint32_t v) {
    char tmp[12];
    int i = 0;
    if (v == 0u) {
        *dst++ = '0';
        *dst = '\0';
        return dst;
    }
    while (v > 0u) {
        tmp[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i > 0) *dst++ = tmp[--i];
    *dst = '\0';
    return dst;
}

static char *append_hex16(char *dst, uint16_t v) {
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 12; i >= 0; i -= 4)
        *dst++ = hex[(v >> i) & 0x0Fu];
    *dst = '\0';
    return dst;
}

static char *append_hex32(char *dst, uint32_t v) {
    static const char hex[] = "0123456789ABCDEF";
    *dst++ = '0';
    *dst++ = 'x';
    for (int i = 28; i >= 0; i -= 4)
        *dst++ = hex[(v >> i) & 0x0Fu];
    *dst = '\0';
    return dst;
}

static uint16_t get_cs_ds(void) {
    uint16_t seg;
    __asm__ volatile("movw %%ds, %0" : "=r"(seg));
    return seg;
}

static uint32_t get_ticks(void) {
    return far_peek32(0x0040u, 0x006Cu);
}

static uint8_t bda8(uint8_t off) {
    return far_peek8(0x0040u, off);
}

static uint16_t bda16(uint8_t off) {
    return far_peek16(0x0040u, off);
}

static void apoke8(uint16_t off, uint8_t val) {
    far_poke8(0xA000u, off, val);
}

static uint8_t apeek8(uint16_t off) {
    return far_peek8(0xA000u, off);
}

/* --- VGA Register & S3S2SCAL Helpers --- */
static void s3_apply_state(uint8_t enable, uint8_t lb1610) {
    if (!g_s3_loaded)
        return;
    s3_cmd(lb1610 ? 3u : 4u, 0);
    s3_cmd(enable ? 1u : 2u, 0);
}

static void s3_restore_initial(void) {
    if (!g_s3_loaded)
        return;
    struct S3ApiRegs r = { 0 };
    r.eax = 7u;
    r.ebx = s3_pack_cfg_ebx(s3_ext_cfg_backend_ex(g_init_ext_eax, g_init_ext_ebp),
                            (uint8_t)((g_init_ext_eax >> 2) & 0x1Fu),
                            (g_init_ext_eax & (1u << 7)) ? 1u : 0u,
                            (g_init_ext_eax & (1u << 8)) ? 1u : 0u, 0u);
    r.ebx = s3_pack_cfg_vbe(r.ebx, (int8_t)g_init_vbe_virt);
    r.ebx = s3_pack_cfg_vsync70(r.ebx, (int8_t)g_init_vsync70);
    s3_call(&r);
    s3_apply_state(g_init_scaling, g_init_lb1610);
}

static int vbe_list_has_mode(uint32_t farp, uint16_t target) {
    uint16_t seg = (uint16_t)(farp >> 16);
    uint16_t off = (uint16_t)(farp & 0xFFFFu);
    if ((seg | off) == 0u)
        return 0;
    for (uint16_t i = 0u; i < 96u; i++) {
        uint16_t m = far_peek16(seg, (uint16_t)(off + i * 2u));
        if (m == 0xFFFFu)
            break;
        if ((m & 0x1FFu) == (target & 0x1FFu))
            return 1;
    }
    return 0;
}

static uint16_t vga_status_port(void) {
    return (inb(0x3CCu) & 0x01u) ? 0x3DAu : 0x3BAu;
}

static uint16_t vga_crtc_port(void) {
    return (inb(0x3CCu) & 0x01u) ? 0x3D4u : 0x3B4u;
}

static uint8_t vga_r_crtc(uint8_t idx) {
    uint16_t p = vga_crtc_port();
    outb(p, idx);
    return inb((uint16_t)(p + 1u));
}

static void vga_w_crtc(uint8_t idx, uint8_t val) {
    outw(vga_crtc_port(), (uint16_t)(((uint16_t)val << 8) | idx));
}

static uint8_t vga_r_seq(uint8_t idx) {
    outb(0x3C4u, idx);
    return inb(0x3C5u);
}

static void vga_w_seq(uint8_t idx, uint8_t val) {
    outw(0x3C4u, (uint16_t)(((uint16_t)val << 8) | idx));
}

static uint8_t vga_r_gc(uint8_t idx) {
    outb(0x3CEu, idx);
    return inb(0x3CFu);
}

static void vga_w_gc(uint8_t idx, uint8_t val) {
    outw(0x3CEu, (uint16_t)(((uint16_t)val << 8) | idx));
}

static uint8_t vga_r_ac(uint8_t idx) {
    uint16_t st = vga_status_port();
    (void)inb(st);
    outb(0x3C0u, idx & 0x1Fu);
    uint8_t v = inb(0x3C1u);
    (void)inb(st);
    outb(0x3C0u, 0x20u); /* keep PAS active on real VGA hardware */
    return v;
}

static void vga_w_ac(uint8_t idx, uint8_t val) {
    uint16_t st = vga_status_port();
    (void)inb(st);
    outb(0x3C0u, idx & 0x1Fu);
    outb(0x3C0u, val);
    (void)inb(st);
    outb(0x3C0u, 0x20u); /* re-enable PAS after CPU AC write */
}

static void plane2_begin_access(void) {
    outw(0x3C4u, 0x0402u); /* SR02: Plane 2 write enable */
    outw(0x3C4u, 0x0704u); /* SR04: Sequential addressing */
    outw(0x3CEu, 0x0204u); /* GC04: Read Map = Plane 2 */
    outw(0x3CEu, 0x0005u); /* GC05: Write Mode 0, Odd/Even off */
    outw(0x3CEu, 0x0406u); /* GC06: Map 0xA0000-0xAFFFF, chain off */
}

static void plane2_end_access(void) {
    outw(0x3C4u, 0x0302u); /* SR02: Planes 0+1 */
    outw(0x3C4u, 0x0304u); /* SR04: Odd/Even text */
    outw(0x3CEu, 0x0004u); /* GC04: Read Map 0 */
    outw(0x3CEu, 0x1005u); /* GC05: Odd/Even text */
    outw(0x3CEu, 0x0E06u); /* GC06: Map 0xB8000-0xBFFFF */
}

static int poll_status_transitions(uint16_t port, uint8_t mask) {
    uint8_t seen0 = 0u, seen1 = 0u;
    for (uint32_t i = 0; i < 60000u; i++) {
        if (inb(port) & mask) seen1 = 1u;
        else                  seen0 = 1u;
        if (seen0 && seen1) return 1;
    }
    return 0;
}

static uint16_t call_i10(struct S3ApiRegs *r, uint16_t ax, uint16_t bx,
                         uint16_t cx, uint16_t dx, uint16_t es_seg) {
    r->eax = ax;
    r->ebx = bx;
    r->ecx = cx;
    r->edx = dx;
    r->esi = 0u;
    r->ebp = 0u;
    return int10_call(r, es_seg);
}

static void query_s3_dbg(uint32_t *dst56) {
    for (uint32_t idx = 0u; idx < 28u; idx++) {
        struct S3ApiRegs r = { 0 };
        r.eax = 9u;
        r.ebx = idx;
        s3_call(&r);
        dst56[idx * 2u]      = r.ebx;
        dst56[idx * 2u + 1u] = r.ecx;
    }
}

/* --- Result Recording --- */
static void st_record(uint8_t idx, uint8_t status, const char *detail) {
    g_st_status[idx] = status;
    append_str_max(g_st_detail[idx], detail, 30);
    if (status == ST_PASS) g_st_pass_cnt++;
    else if (status == ST_SKIP) g_st_skip_cnt++;
    else g_st_fail_cnt++;
}

/* --- 24-Check Automated Self-Test Suite --- */
static void run_selftest_suite(void) {
    g_st_pass_cnt = 0u;
    g_st_fail_cnt = 0u;
    g_st_skip_cnt = 0u;
    uint16_t ds_seg = get_cs_ds();
    uint32_t pf_before = 0u;
    struct S3ApiRegs r = { 0 };

    /* ST01: CPU mode, BDA timer tick liveness, and 8x8 ROM font table */
    {
        g_st_v86 = (uint8_t)cpu_is_v86();
        uint32_t t0 = get_ticks();
        for (uint8_t w = 0; w < 12u && get_ticks() == t0; w++) {
            wait_vblank(0x3DAu);
            cpu_hlt();
        }
        uint16_t fsum = 0u;
        for (uint8_t y = 0; y < 8u; y++)
            fsum += far_peek8(g_font_seg, (uint16_t)(g_font_off + 0x41u * 8u + y));

        if (get_ticks() == t0) {
            st_record(0u, ST_FAIL, "BDA 0040:006Ch tick stalled");
        } else if ((g_font_seg == 0u && g_font_off == 0u) || fsum == 0u || fsum == 8u * 0xFFu) {
            st_record(0u, ST_FAIL, "ROM 8x8 font glyph invalid");
        } else {
            char msg[32];
            char *p = append_str(msg, g_st_v86 ? "V86 tick+ font=" : "Real tick+ font=");
            p = append_hex16(p, g_font_seg);
            *p++ = ':';
            append_hex16(p, g_font_off);
            st_record(0u, ST_PASS, msg);
        }
    }

    /* ST02: S3S2SCAL JLM API & state transitions (if loaded, leaves S3S2SCAL ON for ST03..ST19) */
    if (!g_s3_loaded) {
        st_record(1u, ST_SKIP, "S3S2SCAL.DLL not loaded");
    } else {
        uint32_t bar0 = 0u;
        (void)s3_cmd(0u, &bar0);
        const char *err = 0;
        if ((g_savage_hw && (bar0 == 0u || (bar0 & 0x00FFFFFFu) != 0u)) ||
            (g_ct_hiqv_hw && (bar0 == 0u || (bar0 & 0x000FFFFFu) != 0u))) {
            err = "BAR0 unaligned or zero";
        } else {
            s3_cmd(2u, 0);
            if ((s3_cmd(0u, 0) & 1u) != 0u) err = "OFF state mismatch";
        }
        if (!err) {
            s3_apply_state(1u, 0u);
            if ((s3_cmd(0u, 0) & 3u) != 1u) err = "ON 4:3 state mismatch";
        }
        if (!err) {
            s3_apply_state(1u, 1u);
            if ((s3_cmd(0u, 0) & 3u) != 3u) err = "ON LB1610 state mismatch";
        }
        if (!err) {
            s3_apply_state(1u, 0u);
            if ((s3_cmd(0u, 0) & 3u) != 1u) err = "NOLB1610 state mismatch";
        }
        if (!err) {
            /* Verify bottom-of-IVT[0x10] TSR chain order & internal VBE TSR isolation */
            ivt10_probe_install();
            int10_set_mode(0x03u);
            if (ivt10_probe_hits() != 1u)
                err = "IVT[0x10] TSR hook bypassed";
            s3_cmd(2u, 0); /* OFF */
            s3_apply_state(1u, 0u); /* ON (runs internal VBE 0x4117) */
            if (!err && ivt10_probe_hits() != 1u)
                err = "Internal VBE leaked to TSR";
            ivt10_probe_remove();
        }
        if (!err) {
            /* Verify extended config API (0x06/0x07) & CPU backend activation + PTE P_DIRTY */
            struct S3ApiRegs ext0 = { 0 };
            ext0.eax = 6u;
            s3_call(&ext0);
            uint32_t cfg_err;
            {
                struct S3ApiRegs c0 = { 0 };
                c0.eax = 7u;
                c0.ebx = s3_pack_cfg_vsync70(s3_pack_cfg_ebx(1u, 0x1Du, 0u, 0u, 0u), 0);
                s3_call(&c0);
                cfg_err = c0.eax;
            }
            struct S3ApiRegs ext1 = { 0 };
            ext1.eax = 6u;
            s3_call(&ext1);
            if (cfg_err != 0u || (ext1.eax & 0x1FFu) != (1u | (1u << 1) | (0x1Du << 2)) ||
                s3_ext_cfg_backend_ex(ext1.eax, ext1.ebp) != BACKEND_CPU ||
                s3_ext_act_backend_ex(ext1.eax, ext1.ebp) != BACKEND_CPU) {
                err = "Ext API 0x06/0x07 mismatch";
            } else {
                int10_set_mode(0x13u);
                wait_vblank(0x3DAu);
                query_s3_dbg(g_dbg_u32);
                uint32_t c0 = (g_dbg_u32[27 * 2 + 1] >> 16) & 1u;
                wait_vblank(0x3DAu);
                query_s3_dbg(g_dbg_u32);
                uint32_t c1 = (g_dbg_u32[27 * 2 + 1] >> 16) & 1u;
                apoke8(0x0010u, 0x3Cu);
                wait_vblank(0x3DAu);
                query_s3_dbg(g_dbg_u32);
                uint32_t c2 = (g_dbg_u32[27 * 2 + 1] >> 16) & 1u;
                if (c1 != c0 || c2 != (c1 ^ 1u))
                    err = "CPU backend P_DIRTY fail";
            }
            {
                struct S3ApiRegs cr = { 0 };
                cr.eax = 7u;
                cr.ebx = s3_pack_cfg_vsync70(
                    s3_pack_cfg_ebx(s3_ext_cfg_backend_ex(ext0.eax, ext0.ebp),
                                    (uint8_t)((ext0.eax >> 2) & 0x1Fu),
                                    (ext0.eax & (1u << 7)) ? 1u : 0u,
                                    (ext0.eax & (1u << 8)) ? 1u : 0u, 0u), 0);
                s3_call(&cr);
            }
            if (!err) {
                /* Verify JEMM386 ?PAGEMAP V86 PTE P_DIRTY idle skip & dirty wake */
                int10_set_mode(0x13u);
                query_s3_dbg(g_dbg_u32);
                if ((g_dbg_u32[27 * 2 + 1] & 0x01000000u) == 0u) {
                    err = "V86 PTE map probe failed";
                } else {
                    wait_vblank(0x3DAu);
                    query_s3_dbg(g_dbg_u32);
                    uint32_t fb0 = (g_dbg_u32[27 * 2 + 1] >> 16) & 1u;
                    wait_vblank(0x3DAu);
                    query_s3_dbg(g_dbg_u32);
                    uint32_t fb1 = (g_dbg_u32[27 * 2 + 1] >> 16) & 1u;
                    apoke8(0x0010u, 0x5Au);
                    wait_vblank(0x3DAu);
                    query_s3_dbg(g_dbg_u32);
                    uint32_t fb2 = (g_dbg_u32[27 * 2 + 1] >> 16) & 1u;
                    if (fb1 != fb0 || fb2 != (fb1 ^ 1u))
                        err = "PTE P_DIRTY gate/flip fail";
                }
            }
            if (!err) {
                /* Verify VSYNC70/NOVSYNC70 API toggle and synthetic 70Hz 0x3DA transitions */
                struct S3ApiRegs c70 = { 0 };
                c70.eax = 7u;
                c70.ebx = s3_pack_cfg_vsync70(
                    s3_pack_cfg_ebx(s3_ext_cfg_backend_ex(ext0.eax, ext0.ebp),
                                    (uint8_t)((ext0.eax >> 2) & 0x1Fu),
                                    (ext0.eax & (1u << 7)) ? 1u : 0u,
                                    (ext0.eax & (1u << 8)) ? 1u : 0u, 0u), 1);
                s3_call(&c70);
                struct S3ApiRegs ext70 = { 0 };
                ext70.eax = 6u;
                s3_call(&ext70);
                if (c70.eax != 0u || !s3_ext_is_vsync70(ext70.ebp)) {
                    err = "VSYNC70 ON API mismatch";
                } else if (!poll_status_transitions(0x3DAu, 0x08u) ||
                           !poll_status_transitions(0x3DAu, 0x01u)) {
                    err = "VSYNC70 0x3DA synth stuck";
                } else {
                    wait_vblank(0x3DAu);
                    uint32_t t0 = get_ticks();
                    for (uint32_t vi = 0u; vi < 14u; vi++)
                        wait_vblank(0x3DAu);
                    uint32_t dt = get_ticks() - t0;
                    if (dt < 2u || dt > 6u)
                        err = "VSYNC70 cadence out of range";
                }
                c70.eax = 7u;
                c70.ebx = s3_pack_cfg_vsync70(
                    s3_pack_cfg_ebx(s3_ext_cfg_backend_ex(ext0.eax, ext0.ebp),
                                    (uint8_t)((ext0.eax >> 2) & 0x1Fu),
                                    (ext0.eax & (1u << 7)) ? 1u : 0u,
                                    (ext0.eax & (1u << 8)) ? 1u : 0u, 0u), 0);
                s3_call(&c70);
                ext70.eax = 6u;
                s3_call(&ext70);
                if (!err && (c70.eax != 0u || s3_ext_is_vsync70(ext70.ebp)))
                    err = "NOVSYNC70 API mismatch";
            }
        }
        query_s3_dbg(g_dbg_u32);
        pf_before = g_dbg_u32[26 * 2];
        st_record(1u, err ? ST_FAIL : ST_PASS, err ? err : "API/IVT10/PTE-dirty/DBG ok");
    }

    /* ST03: BIOS Mode 03h (80x25 Text), BDA, cursor, AH=08h/09h, and AH=06h scroll */
    {
        int10_set_scanlines(2u);
        int10_set_mode(0x03u);
        const char *err = 0;
        if (bda8(0x49u) != 0x03u || bda16(0x4Au) != 80u || bda8(0x84u) != 24u ||
            bda16(0x85u) != 16u || bda16(0x63u) != 0x03D4u || (bda8(0x87u) & 0x08u) != 0u) {
            err = "Mode 03h BDA fields mismatch";
        } else {
            int10_set_cursor_shape(0x0607u);
            int10_set_cursor_pos(12u, 34u);
            r.edi = 0u;
            call_i10(&r, 0x0300u, 0u, 0u, 0u, ds_seg);
            if (((r.edx >> 8) & 0xFFu) != 12u || (r.edx & 0xFFu) != 34u)
                err = "AH=03h cursor pos mismatch";
        }
        if (!err) {
            call_i10(&r, 0x095Au, 0x002Eu, 2u, 0u, ds_seg);
            if (far_peek16(0xB800u, (12u * 80u + 34u) * 2u) != 0x2E5Au) {
                err = "AH=09h VRAM cell mismatch";
            } else {
                call_i10(&r, 0x0800u, 0u, 0u, 0u, ds_seg);
                if ((r.eax & 0xFFFFu) != 0x2E5Au) {
                    err = "AH=08h readback mismatch";
                } else {
                    int10_scroll(0x06u, 1u, 0x17u, 11u, 34u, 13u, 35u);
                    if (far_peek16(0xB800u, (11u * 80u + 34u) * 2u) != 0x2E5Au ||
                        far_peek16(0xB800u, (13u * 80u + 34u) * 2u) != 0x1720u)
                        err = "AH=06h scroll mismatch";
                }
            }
        }
        st_record(2u, err ? ST_FAIL : ST_PASS, err ? err : "80x25x16 cur/rw/scroll ok");
    }

    /* ST04: BIOS Mode 01h (40x25 Text, char_h=16) */
    {
        int10_set_scanlines(2u);
        int10_set_mode(0x01u);
        far_poke16(0xB800u, 0x0050u, 0x1E41u);
        int ok = (bda8(0x49u) == 0x01u && bda16(0x4Au) == 40u && bda8(0x84u) == 24u &&
                  bda16(0x85u) == 16u && far_peek16(0xB800u, 0x0050u) == 0x1E41u);
        st_record(3u, ok ? ST_PASS : ST_FAIL, ok ? "40x25 BDA char_h=16 ok" : "Mode 01h BDA/VRAM mismatch");
    }

    /* ST05: Text 80x50 (400-line), 80x43->80x25 (350-line), & 200-line double-scan */
    {
        const char *err = 0;
        int10_set_scanlines(2u);
        int10_set_mode(0x03u);
        int10_set_8x8_font();
        if (bda8(0x84u) != 49u || bda16(0x85u) != 8u) {
            err = "80x50 BDA rows/font mismatch";
        } else {
            int10_set_scanlines(1u);
            int10_set_mode(0x03u);
            int10_set_8x8_font();
            uint16_t vde = (uint16_t)vga_r_crtc(0x12u)
                         | (((uint16_t)vga_r_crtc(0x07u) & 0x02u) << 7)
                         | (((uint16_t)vga_r_crtc(0x07u) & 0x40u) << 3);
            if (bda8(0x84u) != 42u || bda16(0x85u) != 8u || vde != 343u) {
                err = "80x43 BDA or VDE=343 mismatch";
            } else {
                call_i10(&r, 0x1111u, 0u, 0u, 0u, ds_seg);
                uint16_t vde14 = (uint16_t)vga_r_crtc(0x12u)
                               | (((uint16_t)vga_r_crtc(0x07u) & 0x02u) << 7)
                               | (((uint16_t)vga_r_crtc(0x07u) & 0x40u) << 3);
                if (bda8(0x84u) != 24u || bda16(0x85u) != 14u || vde14 != 349u)
                    err = "AX=1111h VDE=349 restore fail";
            }
        }
        if (!err) {
            int10_set_scanlines(0u);
            int10_set_mode(0x03u);
            uint16_t vde200 = (uint16_t)vga_r_crtc(0x12u)
                            | (((uint16_t)vga_r_crtc(0x07u) & 0x02u) << 7)
                            | (((uint16_t)vga_r_crtc(0x07u) & 0x40u) << 3);
            if (bda8(0x84u) != 24u || bda16(0x85u) != 8u ||
                (vga_r_crtc(0x09u) & 0x9Fu) != 0x87u || vde200 != 399u)
                err = "200-line dbl-scan CR09/VDE";
        }
        int10_set_scanlines(2u);
        int10_set_mode(0x03u);
        if (!err && bda8(0x84u) != 24u)
            err = "Restore to 80x25 failed";
        st_record(4u, err ? ST_FAIL : ST_PASS, err ? err : "80x50/43/200L CR09+VDE ok");
    }

    /* ST06: Text Plane-2 Font RAM (0xA0000 + 0xB8000 sequential alias) & ALU OR */
    {
        int10_set_mode(0x03u);
        const char *err = 0;
        plane2_begin_access();
        apoke8(0x4200u, 0xA5u);
        apoke8(0x4201u, 0x3Cu);
        if (apeek8(0x4200u) != 0xA5u || apeek8(0x4201u) != 0x3Cu)
            err = "0xA0000 Plane-2 R/W mismatch";
        apoke8(0x4210u, 0x50u);
        (void)apeek8(0x4210u);
        vga_w_gc(0x03u, 0x10u);
        apoke8(0x4210u, 0x0Au);
        vga_w_gc(0x03u, 0x00u);
        if (!err && apeek8(0x4210u) != 0x5Au)
            err = "Plane-2 GC03 ALU OR mismatch";
        plane2_end_access();

        /* Sequential 0xB8000 Plane-2 alias (GC06=0Ch, e.g. Future Crew YO.EXE) */
        vga_w_gc(0x06u, 0x0Cu);
        vga_w_gc(0x05u, 0x00u);
        vga_w_seq(0x04u, 0x06u);
        vga_w_gc(0x04u, 0x02u);
        vga_w_seq(0x02u, 0x04u);
        far_poke8(0xB800u, 0x4220u, 0x69u);
        plane2_begin_access();
        if (!err && apeek8(0x4220u) != 0x69u)
            err = "0xB8000 Plane-2 alias fail";
        plane2_end_access();

        far_poke16(0xB800u, 0x0000u, 0x1F58u);
        if (!err && far_peek16(0xB800u, 0x0000u) != 0x1F58u)
            err = "Text VRAM restore failed";
        st_record(5u, err ? ST_FAIL : ST_PASS, err ? err : "A000/B800 P2 + ALU OR ok");
    }

    /* ST07: Mode 07h Monochrome (0xB0000 / 0x3BA) & Mode 03h BDA cleanup */
    if (!g_enable_mono) {
        st_record(6u, ST_SKIP, "Pass /M to test 0xB0000");
    } else {
        const char *err = 0;
        int10_set_scanlines(2u);
        int10_set_mode(0x07u);
        far_poke16(0xB000u, 0x0100u, 0x704Du);
        if (bda8(0x49u) != 0x07u || bda16(0x63u) != 0x03B4u ||
            far_peek16(0xB000u, 0x0100u) != 0x704Du) {
            err = "Mode 07h BDA/0xB0000 fail";
        } else if (!poll_status_transitions(0x3BAu, 0x08u)) {
            err = "0x3BA VBlank stuck";
        }
        int10_set_mode(0x03u);
        if (!err && (bda8(0x49u) != 0x03u || bda16(0x63u) != 0x03D4u || (bda8(0x87u) & 0x0Au) != 0u))
            err = "Mode 03h BDA cleanup fail";
        st_record(6u, err ? ST_FAIL : ST_PASS, err ? err : "B000/03BA & 03h restore ok");
    }

    /* ST08: 0x3DA VBlank/DE transitions & AC 0x3C0/0x3C1 flip-flop R/W */
    {
        int10_set_mode(0x03u);
        const char *err = 0;
        if (!poll_status_transitions(0x3DAu, 0x08u)) {
            err = "0x3DA bit 3 VBlank stuck";
        } else if (!poll_status_transitions(0x3DAu, 0x01u)) {
            err = "0x3DA bit 0 DE stuck";
        } else {
            uint8_t orig3 = vga_r_ac(0x03u);
            vga_w_ac(0x03u, 0x2Au);
            uint8_t rd3 = vga_r_ac(0x03u);
            /* Leave flip-flop in data state with PAS=0, verify 0x3DA read resets to index */
            (void)inb(0x3DAu);
            outb(0x3C0u, 0x05u);
            (void)inb(0x3DAu);
            outb(0x3C0u, 0x03u);
            outb(0x3C0u, 0x15u);
            uint8_t rd3_b = vga_r_ac(0x03u);
            vga_w_ac(0x03u, orig3);
            if (rd3 != 0x2Au || rd3_b != 0x15u)
                err = "AC 0x3C0/0x3C1 R/W mismatch";
        }
        st_record(7u, err ? ST_FAIL : ST_PASS, err ? err : "03DA VBlank/DE + PAS/AC ok");
    }

    /* ST09: CRTC R/W & CRTC 0x11 bit 7 write-protection (incl. writable CR07 bit 4 LC8) */
    {
        int10_set_mode(0x03u);
        const char *err = 0;
        int virt_active = (g_s3_loaded && (s3_cmd(0u, 0) & 8u) != 0u) ? 1 : 0;
        vga_w_crtc(0x0Cu, 0x12u);
        vga_w_crtc(0x0Du, 0x34u);
        if (vga_r_crtc(0x0Cu) != 0x12u || vga_r_crtc(0x0Du) != 0x34u)
            err = "CRTC 0C/0D R/W mismatch";
        vga_w_crtc(0x0Cu, 0x00u);
        vga_w_crtc(0x0Du, 0x00u);

        uint8_t c0 = vga_r_crtc(0x00u);
        uint8_t c6 = vga_r_crtc(0x06u);

        if (virt_active) {
            /* Mutating CR00/06/07/11 or probing extended SVGA indices on bare vendor hardware triggers
               chipset-specific locks/PLL/banking side effects (e.g. S3 CR35/SR12 lockup across warm reboot,
               C&T HiQV flat-panel CR11 protection); only test those contracts against S3S2SCAL. */
            uint8_t cr11 = vga_r_crtc(0x11u);
            vga_w_crtc(0x11u, (uint8_t)(cr11 | 0x80u));
            c0 = vga_r_crtc(0x00u);
            c6 = vga_r_crtc(0x06u);
            uint8_t c7 = vga_r_crtc(0x07u);
            vga_w_crtc(0x00u, (uint8_t)(c0 ^ 0x1Fu));
            vga_w_crtc(0x06u, (uint8_t)(c6 ^ 0x1Fu));
            vga_w_crtc(0x07u, (uint8_t)(c7 ^ 0xFFu));
            if (!err && (vga_r_crtc(0x00u) != c0 || vga_r_crtc(0x06u) != c6 ||
                         vga_r_crtc(0x07u) != (uint8_t)(c7 ^ 0x10u)))
                err = "CR11 lock / CR07 LC8 failed";

            vga_w_crtc(0x11u, (uint8_t)(cr11 & ~0x80u));
            vga_w_crtc(0x00u, c0);
            vga_w_crtc(0x07u, c7);
            vga_w_crtc(0x06u, (uint8_t)(c6 ^ 0x01u));
            if (!err && vga_r_crtc(0x06u) != (uint8_t)(c6 ^ 0x01u))
                err = "CR11 unlock write failed";
            vga_w_crtc(0x06u, c6);
            vga_w_crtc(0x11u, cr11);

            /* Extended SVGA probe indices must read 0x00 and never alias IBM VGA registers;
               SR08 wraps to a 2-bit R/W shadow (default 0x03) without aliasing SR00 */
            {
                uint8_t sr00 = vga_r_seq(0x00u);
                uint8_t sr02 = vga_r_seq(0x02u);
                uint8_t sr08 = vga_r_seq(0x08u);
                uint8_t gc01 = vga_r_gc(0x01u);
                uint8_t gc02 = vga_r_gc(0x02u);
                vga_w_seq(0x08u, 0xFFu);
                uint8_t sr08_ff = vga_r_seq(0x08u);
                vga_w_seq(0x08u, 0x00u);
                uint8_t sr08_00 = vga_r_seq(0x08u);
                vga_w_seq(0x08u, sr08);
                vga_w_seq(0xEDu, 0x5Au);
                vga_w_seq(0xEEu, 0x5Au);
                vga_w_seq(0x12u, 0x5Au);
                vga_w_gc(0x31u, 0x5Au);
                vga_w_gc(0x32u, 0x5Au);
                vga_w_crtc(0x1Fu, 0x5Au);
                vga_w_crtc(0x35u, 0x5Au);
                if (!err && (sr08_ff != 0x03u || sr08_00 != 0x00u || vga_r_seq(0x00u) != sr00 ||
                             vga_r_seq(0xEDu) != 0u || vga_r_seq(0xEEu) != 0u ||
                             vga_r_seq(0x12u) != 0u || vga_r_gc(0x31u) != 0u ||
                             vga_r_gc(0x32u) != 0u || vga_r_crtc(0x1Fu) != 0u ||
                             vga_r_crtc(0x35u) != 0u || vga_r_seq(0x02u) != sr02 ||
                             vga_r_gc(0x01u) != gc01 || vga_r_gc(0x02u) != gc02))
                    err = "SVGA ext reg aliased";
                vga_w_seq(0x02u, sr02);
                vga_w_gc(0x01u, gc01);
                vga_w_gc(0x02u, gc02);
            }
        }

        if (!err && (c0 == 0u || c6 == 0u || vga_r_crtc(0x02u) == 0u ||
                     vga_r_crtc(0x04u) == 0u || vga_r_crtc(0x10u) == 0u ||
                     vga_r_crtc(0x15u) == 0u || vga_r_crtc(0x16u) == 0u))
            err = "CR00..18 VPT timings zero";

        st_record(8u, err ? ST_FAIL : ST_PASS,
                  err ? err : (virt_active ? "VPT CR00..18 + CR11 + no-alias"
                                           : "CR0C/0D + CR00..16 ok (native)"));
    }

    /* ST10: DAC 6-bit RAM, 0x3C6 Pel Mask, 0x3C7 state bits, and REP OUTSB burst */
    {
        const char *err = 0;
        outb(0x3C6u, 0x5Au);
        if (inb(0x3C6u) != 0x5Au) err = "0x3C6 Pel Mask R/W mismatch";
        outb(0x3C6u, 0xFFu);

        outb(0x3C8u, 32u);
        if (!err && (inb(0x3C7u) & 3u) != 0u) err = "0x3C7 write-state != 0";
        outb(0x3C7u, 32u);
        if (!err && (inb(0x3C7u) & 3u) != 3u) err = "0x3C7 read-state != 3";

        for (uint8_t i = 0; i < 48u; i++)
            g_dac_buf[i] = (uint8_t)((i * 7u + 3u) & 0x3Fu);
        outb(0x3C8u, 32u);
        outsb_rep(0x3C9u, g_dac_buf, 48u);
        outb(0x3C7u, 32u);
        for (uint8_t i = 0; i < 48u && !err; i++) {
            if ((inb(0x3C9u) & 0x3Fu) != g_dac_buf[i])
                err = "REP OUTSB DAC readback fail";
        }
        st_record(9u, err ? ST_FAIL : ST_PASS, err ? err : "PelMask/3C7/REP OUTSB ok");
    }

    /* ST11: BIOS INT 10h AH=10h AC/DAC palette + trapped 0xA0000 guest pointer */
    {
        int10_set_mode(0x0Du);
        const char *err = 0;
        r.edi = 0u;
        call_i10(&r, 0x1000u, 0x2504u, 0u, 0u, ds_seg);
        call_i10(&r, 0x1007u, 0x0004u, 0u, 0u, ds_seg);
        if (((r.ebx >> 8) & 0xFFu) != 0x25u)
            err = "AX=1000h/1007h mismatch";

        for (uint8_t i = 0; i < 16u; i++) g_vbe_buf[i] = (uint8_t)(15u - i);
        g_vbe_buf[16] = 0x03u;
        call_i10(&r, 0x1002u, 0u, 0u, (uint16_t)(uintptr_t)g_vbe_buf, ds_seg);
        for (uint8_t i = 0; i < 17u; i++) g_vbe_buf[32 + i] = 0xFFu;
        call_i10(&r, 0x1009u, 0u, 0u, (uint16_t)(uintptr_t)&g_vbe_buf[32], ds_seg);
        for (uint8_t i = 0; i < 17u && !err; i++) {
            if (g_vbe_buf[32 + i] != g_vbe_buf[i])
                err = "AX=1002h/1009h block mismatch";
        }

        call_i10(&r, 0x1010u, 40u, 0x2A3Fu, 0x1500u, ds_seg);
        call_i10(&r, 0x1015u, 40u, 0u, 0u, ds_seg);
        if (!err && (((r.edx >> 8) & 0x3Fu) != 0x15u ||
                     ((r.ecx >> 8) & 0x3Fu) != 0x2Au ||
                     (r.ecx & 0x3Fu) != 0x3Fu))
            err = "AX=1010h/1015h DAC mismatch";

        /* Guest palette table placed inside trapped planar 0xA000:F200 */
        vga_w_seq(0x02u, 0x01u);
        vga_w_gc(0x04u, 0x00u);
        vga_w_gc(0x05u, 0x00u);
        for (uint8_t i = 0; i < 16u; i++) apoke8((uint16_t)(0xF200u + i), i);
        apoke8(0xF210u, 0u);
        call_i10(&r, 0x1002u, 0u, 0u, 0xF200u, 0xA000u);
        call_i10(&r, 0x1007u, 0x0005u, 0u, 0u, ds_seg);
        if (!err && ((r.ebx >> 8) & 0xFFu) != 5u)
            err = "Trapped 0xA0000 ES:DX fail";

        /* AX=101Bh gray-scale summing: (0.30*60 + 0.59*20 + 0.11*10) ~= 31 */
        call_i10(&r, 0x1010u, 40u, 0x140Au, 0x3C00u, ds_seg);
        call_i10(&r, 0x101Bu, 40u, 1u, 0u, ds_seg);
        call_i10(&r, 0x1015u, 40u, 0u, 0u, ds_seg);
        {
            uint8_t gr = (uint8_t)((r.edx >> 8) & 0x3Fu);
            uint8_t gg = (uint8_t)((r.ecx >> 8) & 0x3Fu);
            uint8_t gb = (uint8_t)(r.ecx & 0x3Fu);
            if (!err && (gr != gg || gg != gb || gr < 28u || gr > 33u))
                err = "AX=101Bh gray-scale sum fail";
        }

        /* AH=12h BL=31h AL=01h disables default AC/DAC reload across INT 10h AH=00h */
        call_i10(&r, 0x1000u, 0x2504u, 0u, 0u, ds_seg);
        call_i10(&r, 0x1010u, 40u, 0x2A3Fu, 0x1500u, ds_seg);
        call_i10(&r, 0x1201u, 0x0031u, 0u, 0u, ds_seg);
        if (!err && (r.eax & 0xFFu) != 0x12u)
            err = "BL=31h disable failed";
        int10_set_mode(0x0Du);
        uint8_t pac4 = vga_r_ac(0x04u);
        call_i10(&r, 0x1015u, 40u, 0u, 0u, ds_seg);
        {
            uint8_t pr = (uint8_t)((r.edx >> 8) & 0x3Fu);
            uint8_t pg = (uint8_t)((r.ecx >> 8) & 0x3Fu);
            uint8_t pb = (uint8_t)(r.ecx & 0x3Fu);
            call_i10(&r, 0x1200u, 0x0031u, 0u, 0u, ds_seg);
            if (!err && (pac4 != 0x25u || pr != 0x15u || pg != 0x2Au || pb != 0x3Fu))
                err = "BL=31h AC/DAC preserve fail";
        }

        /* AH=12h BL=33h AL=00h auto-sums default DAC to grayscale during INT 10h AH=00h */
        call_i10(&r, 0x1200u, 0x0033u, 0u, 0u, ds_seg);
        int10_set_mode(0x13u);
        call_i10(&r, 0x1015u, 4u, 0u, 0u, ds_seg);
        {
            uint8_t sr = (uint8_t)((r.edx >> 8) & 0x3Fu);
            uint8_t sg = (uint8_t)((r.ecx >> 8) & 0x3Fu);
            uint8_t sb = (uint8_t)(r.ecx & 0x3Fu);
            call_i10(&r, 0x1201u, 0x0033u, 0u, 0u, ds_seg);
            if (!err && (sr == 0u || sr != sg || sg != sb))
                err = "BL=33h mode-set graysum fail";
        }

        st_record(10u, err ? ST_FAIL : ST_PASS, err ? err : "AH=10h/101Bh/BL=31+33h ok");
    }

    /* ST12: BIOS INT 10h AH=1Bh dynamic state, AH=1Ch stub, and VBE 4F00h/4F01h */
    {
        int10_set_scanlines(2u);
        int10_set_mode(0x03u);
        const char *err = 0;
        for (uint8_t i = 0; i < 64u; i++) g_vbe_buf[i] = 0u;
        r.edi = (uint16_t)(uintptr_t)g_vbe_buf;
        call_i10(&r, 0x1B00u, 0u, 0u, 0u, ds_seg);
        uint32_t sft = *(uint32_t *)g_vbe_buf;
        /* Note: AH=1Bh offset 22h is total character rows (25 in 80x25), not BDA 484h (24) */
        if ((r.eax & 0xFFu) != 0x1Bu || sft == 0u ||
            (far_peek8((uint16_t)(sft >> 16), (uint16_t)sft) & 0x08u) == 0u) {
            err = "AH=1Bh AL or SFT ptr invalid";
        } else if (g_vbe_buf[4] != 0x03u || *(uint16_t *)&g_vbe_buf[5] != 80u ||
                   g_vbe_buf[0x22] != 25u || *(uint16_t *)&g_vbe_buf[0x23] != 16u) {
            err = "AH=1Bh mode/80x25x16 mismatch";
        }
        call_i10(&r, 0x1C00u, 0u, 0x0007u, 0u, ds_seg);

        *(uint32_t *)g_vbe_buf = 0x32454256u; /* 'VBE2' */
        uint16_t vbe0 = int10_vbe_query(0x4F00u, 0u, g_vbe_buf);
        if (!err) {
            if (g_s3_loaded) {
                uint16_t check_mode = 0x0117u;
                struct S3ApiRegs extv = { 0 };
                extv.eax = 6u;
                s3_call(&extv);
                if ((extv.edx >> 16) != 0u)
                    check_mode = (uint16_t)(extv.edx >> 16);
                else if (g_ct_hiqv_hw)
                    check_mode = 0x0105u;
                if (vbe0 != 0x004Fu || *(uint32_t *)g_vbe_buf != 0x41534556u) /* 'VESA' */
                    err = "VBE 4F00h query failed";
                else if (int10_vbe_query(0x4F01u, check_mode, g_vbe_buf) != 0x004Fu ||
                         *(uint32_t *)&g_vbe_buf[0x28] == 0u)
                    err = "VBE 4F01h active mode failed";
            } else if (vbe0 == 0x004Fu && *(uint32_t *)g_vbe_buf != 0x41534556u) {
                err = "VBE 4F00h VESA sig invalid";
            }
        }
        st_record(11u, err ? ST_FAIL : ST_PASS,
                  err ? err : ((vbe0 == 0x004Fu) ? "AH=1Bh + VBE 4F00/4F01 ok"
                                                 : "AH=1Bh ok (no VBE BIOS)"));
    }

    /* ST13: CGA Modes 04h & 06h register contracts and 0xB8000 odd/even banks */
    {
        const char *err = 0;
        int10_set_mode(0x04u);
        far_poke8(0xB800u, 0x0010u, 0xE4u);
        far_poke8(0xB800u, 0x2010u, 0x1Bu);
        if (bda8(0x49u) != 0x04u || (vga_r_gc(0x06u) & 0x0Cu) != 0x0Cu ||
            (vga_r_gc(0x05u) & 0x20u) == 0u || far_peek8(0xB800u, 0x0010u) != 0xE4u ||
            far_peek8(0xB800u, 0x2010u) != 0x1Bu)
            err = "Mode 04h GC05/banks mismatch";

        int10_set_mode(0x06u);
        far_poke8(0xB800u, 0x0010u, 0xAAu);
        far_poke8(0xB800u, 0x2010u, 0x55u);
        if (!err && (bda8(0x49u) != 0x06u || (vga_r_gc(0x06u) & 0x0Cu) != 0x0Cu ||
                     (vga_r_gc(0x05u) & 0x20u) != 0u || far_peek8(0xB800u, 0x0010u) != 0xAAu ||
                     far_peek8(0xB800u, 0x2010u) != 0x55u))
            err = "Mode 06h GC05/banks mismatch";
        st_record(12u, err ? ST_FAIL : ST_PASS, err ? err : "Mode 04h/06h GC05 & banks ok");
    }

    /* ST14: Mode 13h Chain-4 linear R/W & Mode X 4-plane deinterleave / isolation */
    {
        int10_set_mode(0x13u);
        const char *err = 0;
        for (uint8_t i = 0; i < 8u; i++) apoke8(i, (uint8_t)(0x12u + i * 0x21u));
        for (uint8_t i = 0; i < 4u; i++) apoke8((uint16_t)(0x4000u + i), (uint8_t)(0x61u + i * 7u));
        for (uint8_t i = 0; i < 8u && !err; i++) {
            if (apeek8(i) != (uint8_t)(0x12u + i * 0x21u))
                err = "Mode 13h linear R/W fail";
        }
        vga_w_seq(0x04u, 0x06u);
        /* Verify Mode Y (unchained with CR14=0x40 DW still active) and Chain-4 A15:14->P1:0 layout */
        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x0000u) != (uint8_t)(0x12u + p * 0x21u))
                err = "Chain-4->ModeY off 0 fail";
            if (apeek8(0x0004u) != (uint8_t)(0x12u + (4u + p) * 0x21u))
                err = "Chain-4->ModeY off 4 fail";
            if (apeek8(0x4001u) != (uint8_t)(0x61u + p * 7u))
                err = "Chain-4->ModeY 4001h fail";
        }
        /* Switch to Byte mode (CR14=0, CR17=0xE3) and verify Word-mode CR17 R/W */
        vga_w_crtc(0x14u, 0x00u);
        vga_w_crtc(0x17u, 0xA3u); /* Word mode */
        if (!err && (vga_r_crtc(0x17u) & 0x60u) != 0x20u)
            err = "CR17 Word-mode write fail";
        vga_w_crtc(0x17u, 0xE3u); /* Byte mode */
        /* Verify #PF-trapped Chain-4 (SR04=0x0E while CR14=0x00 DW=0) A15:14->P1:0 steering */
        vga_w_seq(0x02u, 0x0Fu);
        vga_w_seq(0x04u, 0x0Eu);
        for (uint8_t i = 0; i < 8u; i++)
            apoke8((uint16_t)(0x8080u + i), (uint8_t)(0x30u + i * 9u));
        for (uint8_t i = 0; i < 8u && !err; i++) {
            if (apeek8((uint16_t)(0x8080u + i)) != (uint8_t)(0x30u + i * 9u))
                err = "#PF Chain-4 (DW=0) R/W fail";
        }
        vga_w_seq(0x04u, 0x06u);
        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x8082u) != (uint8_t)(0x30u + p * 9u) ||
                apeek8(0x8086u) != (uint8_t)(0x30u + (4u + p) * 9u))
                err = "#PF Chain-4->Planar fail";
        }
        for (uint8_t p = 0; p < 4u; p++) {
            vga_w_seq(0x02u, (uint8_t)(1u << p));
            apoke8(0x0200u, (uint8_t)(0x41u + p * 0x11u));
        }
        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x0200u) != (uint8_t)(0x41u + p * 0x11u))
                err = "Mode X 4-plane isolation fail";
        }
        st_record(13u, err ? ST_FAIL : ST_PASS, err ? err : "Chain4/DW0/ModeY/X/Word ok");
    }

    /* ST15: Planar Write Mode 0 (SR02/GC04, Set/Reset, ROR rotate, AND/OR/XOR, GC08 mask) */
    {
        int10_set_mode(0x0Du);
        const char *err = 0;
        vga_w_gc(0x05u, 0x00u); vga_w_gc(0x01u, 0x00u); vga_w_gc(0x03u, 0x00u); vga_w_gc(0x08u, 0xFFu);
        for (uint8_t p = 0; p < 4u; p++) {
            vga_w_seq(0x02u, (uint8_t)(1u << p));
            apoke8(0x0100u, (uint8_t)(0xA1u + p * 0x11u));
        }
        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x0100u) != (uint8_t)(0xA1u + p * 0x11u))
                err = "SR02/GC04 plane R/W fail";
        }
        vga_w_seq(0x02u, 0x0Fu); vga_w_gc(0x00u, 0x0Au); vga_w_gc(0x01u, 0x0Fu);
        apoke8(0x0102u, 0x00u);
        vga_w_gc(0x01u, 0x00u);
        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x0102u) != (((0x0Au >> p) & 1u) ? 0xFFu : 0x00u))
                err = "GC00/GC01 Set/Reset fail";
        }
        vga_w_seq(0x02u, 0x01u); vga_w_gc(0x04u, 0x00u); vga_w_gc(0x03u, 0x03u);
        apoke8(0x0104u, 0x85u);
        vga_w_gc(0x03u, 0x00u);
        if (!err && apeek8(0x0104u) != 0xB0u) err = "GC03 barrel rotate fail";

        apoke8(0x0106u, 0xAAu);
        (void)apeek8(0x0106u); vga_w_gc(0x03u, 0x08u); apoke8(0x0106u, 0xCCu);
        if (!err && apeek8(0x0106u) != 0x88u) err = "GC03 ALU AND fail";
        (void)apeek8(0x0106u); vga_w_gc(0x03u, 0x10u); apoke8(0x0106u, 0x22u);
        if (!err && apeek8(0x0106u) != 0xAAu) err = "GC03 ALU OR fail";
        (void)apeek8(0x0106u); vga_w_gc(0x03u, 0x18u); vga_w_gc(0x08u, 0xF0u); apoke8(0x0106u, 0xFFu);
        vga_w_gc(0x03u, 0x00u); vga_w_gc(0x08u, 0xFFu);
        if (!err && apeek8(0x0106u) != 0x5Au) err = "GC03 XOR + GC08 mask fail";

        /* Host Odd/Even CPU addressing (SR04[2]=0, GC05[4]=1, GC06[1]=1): even->p0/p2, odd->p1/p3 at off&~1 */
        vga_w_seq(0x02u, 0x03u);
        vga_w_seq(0x04u, 0x02u);
        vga_w_gc(0x04u, 0x00u);
        vga_w_gc(0x05u, 0x10u);
        vga_w_gc(0x06u, 0x07u);
        apoke8(0x0120u, 0x33u);
        apoke8(0x0121u, 0xCCu);
        if (!err && (apeek8(0x0120u) != 0x33u || apeek8(0x0121u) != 0xCCu))
            err = "Odd/Even p0/p1 R/W fail";
        vga_w_seq(0x02u, 0x0Cu);
        vga_w_gc(0x04u, 0x02u);
        apoke8(0x0122u, 0x55u);
        apoke8(0x0123u, 0xAAu);
        if (!err && (apeek8(0x0122u) != 0x55u || apeek8(0x0123u) != 0xAAu))
            err = "Odd/Even p2/p3 R/W fail";
        vga_w_seq(0x04u, 0x06u);
        vga_w_gc(0x05u, 0x00u);
        vga_w_gc(0x06u, 0x05u);
        vga_w_gc(0x04u, 0x00u);
        if (!err && apeek8(0x0120u) != 0x33u) err = "Odd/Even plane 0 steer fail";
        vga_w_gc(0x04u, 0x01u);
        if (!err && apeek8(0x0120u) != 0xCCu) err = "Odd/Even plane 1 steer fail";
        vga_w_gc(0x04u, 0x02u);
        if (!err && apeek8(0x0122u) != 0x55u) err = "Odd/Even plane 2 steer fail";
        vga_w_gc(0x04u, 0x03u);
        if (!err && apeek8(0x0122u) != 0xAAu) err = "Odd/Even plane 3 steer fail";
        st_record(14u, err ? ST_FAIL : ST_PASS, err ? err : "SR/Rot/ALU/GC08/OE p0..3 ok");
    }

    /* ST16: Planar Write Mode 1 32-bit latch copy & REP MOVSB (same-seg + offset-seg) */
    {
        int10_set_mode(0x0Du);
        const char *err = 0;
        vga_w_gc(0x05u, 0x00u);
        for (uint8_t p = 0; p < 4u; p++) {
            vga_w_seq(0x02u, (uint8_t)(1u << p));
            for (uint8_t i = 0; i < 64u; i++)
                apoke8((uint16_t)(0x0200u + i), (uint8_t)(p * 0x31u + i + 7u));
        }
        vga_w_seq(0x02u, 0x0Fu);
        vga_w_gc(0x05u, 0x01u);
        (void)apeek8(0x0200u);
        apoke8(0x0280u, 0x00u);
        far_vram_copy(0xA000u, 0x0300u, 0x0200u, 64u);
        far_vram_copy_seg(0xA000u, 0x0400u, 0xA020u, 0x0000u, 64u);
        vga_w_gc(0x05u, 0x00u);

        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x0280u) != (uint8_t)(p * 0x31u + 7u))
                err = "WM1 single-byte latch fail";
            for (uint8_t i = 0; i < 64u && !err; i++) {
                uint8_t exp = (uint8_t)(p * 0x31u + i + 7u);
                if (apeek8((uint16_t)(0x0300u + i)) != exp)
                    err = "WM1 REP MOVSB same-seg fail";
                if (apeek8((uint16_t)(0x0400u + i)) != exp)
                    err = "WM1 REP MOVSB diff-seg fail";
            }
        }
        st_record(15u, err ? ST_FAIL : ST_PASS, err ? err : "WM1 byte + REP MOVSB ok");
    }

    /* ST17: Planar Write Modes 2 & 3 + Read Mode 1 Color Compare */
    {
        int10_set_mode(0x0Du);
        const char *err = 0;
        vga_w_seq(0x02u, 0x0Fu); vga_w_gc(0x05u, 0x02u); vga_w_gc(0x08u, 0xFFu);
        apoke8(0x0500u, 0x05u);
        (void)apeek8(0x0500u); vga_w_gc(0x08u, 0x0Fu); apoke8(0x0500u, 0x0Au);
        vga_w_gc(0x08u, 0xFFu); vga_w_gc(0x05u, 0x00u);

        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x0500u) != ((p & 1u) ? 0x0Fu : 0xF0u))
                err = "Write Mode 2 + GC08 fail";
        }
        vga_w_gc(0x05u, 0x08u);
        vga_w_gc(0x02u, 0x05u); vga_w_gc(0x07u, 0x0Fu);
        if (!err && apeek8(0x0500u) != 0xF0u) err = "RM1 compare color 05h fail";
        vga_w_gc(0x02u, 0x0Au);
        if (!err && apeek8(0x0500u) != 0x0Fu) err = "RM1 compare color 0Ah fail";
        vga_w_gc(0x07u, 0x00u);
        if (!err && apeek8(0x0500u) != 0xFFu) err = "RM1 GC07 don't-care fail";
        vga_w_gc(0x07u, 0x0Fu);

        vga_w_gc(0x05u, 0x02u); apoke8(0x0510u, 0x00u); (void)apeek8(0x0510u);
        vga_w_gc(0x05u, 0x03u); vga_w_gc(0x00u, 0x09u); vga_w_gc(0x08u, 0xF0u);
        apoke8(0x0510u, 0xCCu);
        vga_w_gc(0x08u, 0xFFu); vga_w_gc(0x05u, 0x00u);
        for (uint8_t p = 0; p < 4u && !err; p++) {
            vga_w_gc(0x04u, p);
            if (apeek8(0x0510u) != ((p == 0u || p == 3u) ? 0xC0u : 0x00u))
                err = "Write Mode 3 + GC08 fail";
        }

        /* Write Mode 3 + GC03 barrel rotate + GC03 ALU (AND / OR / XOR) */
        vga_w_seq(0x02u, 0x0Fu); vga_w_gc(0x03u, 0x00u); vga_w_gc(0x08u, 0xFFu);
        apoke8(0x0512u, 0xAAu); (void)apeek8(0x0512u);
        vga_w_gc(0x05u, 0x03u);
        vga_w_gc(0x00u, 0x05u); vga_w_gc(0x08u, 0xF0u); vga_w_gc(0x03u, 0x09u); /* AND + ROR 1 */
        apoke8(0x0512u, 0xCCu); /* eff_mask = 0x66 & 0xF0 = 0x60 -> p0,2=0xAA, p1,3=0x8A */
        (void)apeek8(0x0512u);
        vga_w_gc(0x00u, 0x03u); vga_w_gc(0x08u, 0x0Fu); vga_w_gc(0x03u, 0x10u); /* OR */
        apoke8(0x0512u, 0x05u); /* eff_mask = 0x05 -> p0=0xAF, p1=0x8F, p2=0xAA, p3=0x8A */
        (void)apeek8(0x0512u);
        vga_w_gc(0x00u, 0x0Fu); vga_w_gc(0x08u, 0xFFu); vga_w_gc(0x03u, 0x18u); /* XOR */
        apoke8(0x0512u, 0xF0u); /* eff_mask = 0xF0 -> p0=0x5F, p1=0x7F, p2=0x5A, p3=0x7A */
        vga_w_gc(0x03u, 0x00u); vga_w_gc(0x05u, 0x00u);
        {
            static const uint8_t exp_wm3[4] = { 0x5Fu, 0x7Fu, 0x5Au, 0x7Au };
            for (uint8_t p = 0; p < 4u && !err; p++) {
                vga_w_gc(0x04u, p);
                if (apeek8(0x0512u) != exp_wm3[p])
                    err = "Write Mode 3 + GC03 ALU fail";
            }
        }
        st_record(16u, err ? ST_FAIL : ST_PASS, err ? err : "WM2 + WM3/ALU + RM1 ok");
    }

    /* ST18: Mode 0Fh (640x350 EGA mono planar) & Mode 11h (640x480 2-col) BIOS gfx */
    {
        const char *err = 0;
        int10_set_mode(0x0Fu);
        uint8_t m0f_ac12 = vga_r_ac(0x12u) & 0x0Fu;
        int10_set_cursor_pos(2u, 3u);
        int10_teletype('M', 0x05u);
        vga_w_gc(0x05u, 0x00u);
        uint16_t m0f_p0 = 0u, m0f_p1 = 0u, m0f_p2 = 0u;
        for (uint8_t y = 0; y < 14u; y++) {
            uint16_t off = (uint16_t)((28u + y) * 80u + 3u);
            vga_w_gc(0x04u, 0x00u); m0f_p0 += apeek8(off);
            vga_w_gc(0x04u, 0x01u); m0f_p1 += apeek8(off);
            vga_w_gc(0x04u, 0x02u); m0f_p2 += apeek8(off);
        }
        int10_set_page(1u);
        uint8_t m0f_pg1 = bda8(0x62u);
        uint8_t m0f_cr0c = vga_r_crtc(0x0Cu);
        int10_set_page(0u);
        if (bda8(0x49u) != 0x0Fu || m0f_ac12 != 0x05u)
            err = "Mode 0Fh BDA/AC12!=05h";
        else if (m0f_p0 == 0u || m0f_p0 != m0f_p2 || m0f_p1 != 0u)
            err = "Mode 0Fh P0+P2 AH=0Eh fail";
        else if (m0f_pg1 != 1u || m0f_cr0c == 0u)
            err = "Mode 0Fh AH=05h flip fail";

        int10_set_mode(0x11u);
        uint8_t sr02 = vga_r_seq(0x02u);
        int10_scroll(0x06u, 0u, 0x00u, 3u, 2u, 5u, 4u);
        int10_set_cursor_pos(4u, 2u);
        int10_teletype('H', 1u);
        vga_w_gc(0x04u, 0x00u);
        vga_w_gc(0x05u, 0x00u);
        uint16_t sum_r4 = 0u, sum_r3 = 0u, sum_r5 = 0u;
        for (uint8_t y = 0; y < 16u; y++)
            sum_r4 += apeek8((uint16_t)((64u + y) * 80u + 2u));
        int10_scroll(0x06u, 1u, 0x00u, 3u, 2u, 5u, 4u);
        for (uint8_t y = 0; y < 16u; y++) {
            sum_r3 += apeek8((uint16_t)((48u + y) * 80u + 2u));
            sum_r5 += apeek8((uint16_t)((80u + y) * 80u + 2u));
        }
        if (!err) {
            err = ((sr02 & 0x0Fu) != 0x0Fu) ? "Mode 11h SR02 != 0Fh"
                : ((sum_r4 == 0u) ? "AH=0Eh drew blank glyph"
                : ((sum_r3 != sum_r4 || sum_r5 != 0u) ? "AH=06h gfx scroll fail" : 0));
        }
        st_record(17u, err ? ST_FAIL : ST_PASS, err ? err : "0Fh P0+2/flip + 11h scroll ok");
    }

    /* ST19: Ring-0 #PF V86 Opcode Suite (BT*, BSF/BSR, SHLD>16/32, SETcc, MOVZX/SX, XLATB, SCASB) */
    {
        int10_set_mode(0x0Du);
        vga_w_seq(0x02u, 0x01u); vga_w_gc(0x04u, 0x00u); vga_w_gc(0x05u, 0x00u);
        vga_w_gc(0x01u, 0x00u);  vga_w_gc(0x03u, 0x00u); vga_w_gc(0x08u, 0xFFu);
        int ok = pf_opcodes_selftest(0xF000u);
        st_record(18u, ok ? ST_PASS : ST_FAIL,
                  ok ? "BT*/BSF/SHLD/SETcc/SCASB ok" : "V86 #PF opcode check failed");
    }

    /* ST21..ST24: Virtual VBE 1.2/2.0 BIOS, Bank Switching, Palette & High-Color */
    {
        int vbe_run = 0;
        const char *skip_msg = "S3S2SCAL.DLL not loaded";
        uint32_t xms_lfb = 0u;
        if (g_s3_loaded) {
            struct S3ApiRegs vs = { 0 };
            vs.eax = 8u;
            s3_call(&vs);
            if (!(vs.eax & 1u)) {
                skip_msg = "VBE virt disabled (NOVBE)";
            } else if (!(vs.eax & 4u) || vs.ebx == 0u) {
                skip_msg = "No XMS VBE LFB available";
            } else {
                struct S3ApiRegs extv = { 0 };
                extv.eax = 6u;
                s3_call(&extv);
                uint16_t pan_w = (uint16_t)(extv.ebx >> 16);
                uint16_t pan_h = (uint16_t)(extv.ebx & 0xFFFFu);
                if (pan_w != 0u && pan_w <= 640u && pan_h != 0u && pan_h <= 480u) {
                    skip_msg = "Panel <=640x480 (0101 native)";
                } else {
                    vbe_run = 1;
                    xms_lfb = vs.ebx;
                }
            }
        }

        if (!vbe_run) {
            st_record(20u, ST_SKIP, skip_msg);
            st_record(21u, ST_SKIP, skip_msg);
            st_record(22u, ST_SKIP, skip_msg);
            st_record(23u, ST_SKIP, skip_msg);
        } else {
            /* ST21: VBE 1.2 (256-byte canary) & VBE 2.0 4F00/4F01/4F0A */
            const char *err21 = 0;
            int10_set_mode(0x03u);
            for (uint16_t i = 0u; i < 256u; i++) g_vbe_buf[i] = 0u;
            g_vbe_buf[256] = 0xAAu; g_vbe_buf[257] = 0x55u;
            g_vbe_buf[258] = 0xDEu; g_vbe_buf[259] = 0xADu;
            uint16_t r12 = int10_vbe_query(0x4F00u, 0u, g_vbe_buf);
            uint32_t mlp12 = *(uint32_t *)&g_vbe_buf[0x0Eu];
            if (r12 != 0x004Fu || *(uint32_t *)g_vbe_buf != 0x41534556u)
                err21 = "4F00 VBE 1.2 query failed";
            else if (g_vbe_buf[256] != 0xAAu || g_vbe_buf[257] != 0x55u ||
                     g_vbe_buf[258] != 0xDEu || g_vbe_buf[259] != 0xADu)
                err21 = "VBE 1.2 overwrote >256 bytes";
            else if (!vbe_list_has_mode(mlp12, 0x0101u))
                err21 = "VBE 1.2 mode list missing 0101";

            if (!err21) {
                for (uint16_t i = 0u; i < 512u; i++) g_vbe_buf[i] = 0u;
                *(uint32_t *)g_vbe_buf = 0x32454256u; /* 'VBE2' */
                uint16_t r20 = int10_vbe_query(0x4F00u, 0u, g_vbe_buf);
                uint32_t mlp20 = *(uint32_t *)&g_vbe_buf[0x0Eu];
                if (r20 != 0x004Fu || *(uint32_t *)g_vbe_buf != 0x41534556u ||
                    *(uint16_t *)&g_vbe_buf[4] < 0x0200u ||
                    !vbe_list_has_mode(mlp20, 0x0101u))
                    err21 = "4F00 VBE2 header/modes fail";
            }
            if (!err21) {
                uint16_t rm = int10_vbe_query(0x4F01u, 0x0101u, g_vbe_buf);
                if (rm != 0x004Fu || *(uint16_t *)&g_vbe_buf[0x12] != 640u ||
                    *(uint16_t *)&g_vbe_buf[0x14] != 480u || g_vbe_buf[0x19] != 8u ||
                    *(uint32_t *)&g_vbe_buf[0x0C] == 0u ||
                    *(uint32_t *)&g_vbe_buf[0x28] != xms_lfb)
                    err21 = "4F01(0101) InfoBlock mismatch";
            }
            if (!err21) {
                r.edi = 0u;
                uint16_t pm_es = call_i10(&r, 0x4F0Au, 0u, 0u, 0u, ds_seg);
                uint16_t pm_di = (uint16_t)(r.edi & 0xFFFFu);
                uint16_t pm_len = (uint16_t)(r.ecx & 0xFFFFu);
                if ((r.eax & 0xFFFFu) != 0x004Fu || pm_es < 0x0050u ||
                    pm_di > 0xFF00u || pm_len < 16u || pm_len > 256u) {
                    err21 = "4F0A PM iface failed";
                } else {
                    uint16_t o_win = far_peek16(pm_es, pm_di);
                    uint16_t o_dsp = far_peek16(pm_es, (uint16_t)(pm_di + 2u));
                    uint16_t o_pal = far_peek16(pm_es, (uint16_t)(pm_di + 4u));
                    uint16_t o_iop = far_peek16(pm_es, (uint16_t)(pm_di + 6u));
                    if (o_win < 8u || o_dsp <= o_win || o_pal <= o_dsp ||
                        o_pal >= pm_len || o_iop != 0u ||
                        (uint16_t)(o_dsp - o_win) > 80u ||
                        far_peek8(pm_es, (uint16_t)(pm_di + o_dsp - 1u)) != 0xC3u ||
                        far_peek8(pm_es, (uint16_t)(pm_di + pm_len - 1u)) != 0xC3u) {
                        err21 = "4F0A PM table malformed";
                    } else {
                        for (uint16_t k = o_win; k < (uint16_t)(o_dsp - 1u); k++) {
                            if (far_peek8(pm_es, (uint16_t)(pm_di + k)) == 0xC3u) {
                                err21 = "4F0A SetWin embedded C3";
                                break;
                            }
                        }
                    }
                    if (!err21) {
                        call_i10(&r, 0x4F0Au, 0x0001u, 0u, 0u, ds_seg);
                        if ((r.eax & 0xFFFFu) == 0x004Fu)
                            err21 = "4F0A(BL=1) accepted";
                    }
                }
            }
            st_record(20u, err21 ? ST_FAIL : ST_PASS,
                      err21 ? err21 : "4F00(1.2/2.0)/4F01/4F0A ok");

            /* ST22: VBE 0101h Banked 4F05 & WinFuncPtr far-call */
            const char *err22 = 0;
            uint32_t wf = 0u;
            if (int10_vbe_query(0x4F01u, 0x0101u, g_vbe_buf) == 0x004Fu)
                wf = *(uint32_t *)&g_vbe_buf[0x0C];
            call_i10(&r, 0x4F02u, 0x0101u, 0u, 0u, ds_seg);
            if ((r.eax & 0xFFFFu) != 0x004Fu) {
                err22 = "4F02(0101) mode set failed";
            } else {
                call_i10(&r, 0x4F03u, 0u, 0u, 0u, ds_seg);
                if ((r.eax & 0xFFFFu) != 0x004Fu || (r.ebx & 0x1FFu) != 0x0101u)
                    err22 = "4F03 != 0101h";
            }
            if (!err22) {
                call_i10(&r, 0x4F05u, 0x0000u, 0u, 0u, ds_seg);
                apoke8(0x0010u, 0xA5u);
                if ((r.eax & 0xFFFFu) != 0x004Fu || wf == 0u ||
                    vbe_call_winfunc(wf, 0x0000u, 1u) != 0x004Fu) {
                    err22 = "WinFunc(bank 1) failed";
                } else {
                    call_i10(&r, 0x4F05u, 0x0100u, 0u, 0u, ds_seg);
                    apoke8(0x0010u, 0x5Au);
                    if ((r.eax & 0xFFFFu) != 0x004Fu || (r.edx & 0xFFFFu) != 1u)
                        err22 = "4F05(BH=1) bank get mismatch";
                    else if (vbe_call_winfunc(wf, 0x0000u, 0u) != 0x004Fu ||
                             apeek8(0x0010u) != 0xA5u)
                        err22 = "Bank 0 memory corrupted";
                    else {
                        call_i10(&r, 0x4F05u, 0x0000u, 0u, 1u, ds_seg);
                        if (apeek8(0x0010u) != 0x5Au)
                            err22 = "Bank 1 memory corrupted";
                    }
                }
            }
            st_record(21u, err22 ? ST_FAIL : ST_PASS,
                      err22 ? err22 : "0101h 4F05/WinFunc banks 0/1 ok");

            /* ST23: VBE 4F06 pitch, 4F07 disp start, 4F08 DAC width & 4F09 BGRX palette */
            const char *err23 = 0;
            call_i10(&r, 0x4F08u, 0x0000u, 0u, 0u, ds_seg);
            if ((r.eax & 0xFFFFu) != 0x004Fu || ((r.ebx >> 8) & 0xFFu) != 6u)
                err23 = "4F08 DAC bits != 6";
            if (!err23) {
                call_i10(&r, 0x4F06u, 0x0000u, 800u, 0u, ds_seg);
                if ((r.eax & 0xFFFFu) != 0x004Fu || (r.ebx & 0xFFFFu) < 800u)
                    err23 = "4F06 pitch set fail";
                call_i10(&r, 0x4F06u, 0x0000u, 640u, 0u, ds_seg);
            }
            if (!err23) {
                call_i10(&r, 0x4F07u, 0x0000u, 4u, 2u, ds_seg);
                uint16_t set7 = (uint16_t)(r.eax & 0xFFFFu);
                call_i10(&r, 0x4F07u, 0x0001u, 0u, 0u, ds_seg);
                if (set7 != 0x004Fu || (r.eax & 0xFFFFu) != 0x004Fu ||
                    (r.ecx & 0xFFFFu) != 4u || (r.edx & 0xFFFFu) != 2u)
                    err23 = "4F07 disp start fail";
                call_i10(&r, 0x4F07u, 0x0000u, 0u, 0u, ds_seg);
            }
            if (!err23) {
                /* VBE 2.0 PM offset (DX:CX = (2*640 + 4) >> 2 = 321) */
                call_i10(&r, 0x4F07u, 0x5300u, 321u, 0u, ds_seg);
                uint16_t set7pm = (uint16_t)(r.eax & 0xFFFFu);
                call_i10(&r, 0x4F07u, 0x0001u, 0u, 0u, ds_seg);
                if (set7pm != 0x004Fu || (r.eax & 0xFFFFu) != 0x004Fu ||
                    (r.ecx & 0xFFFFu) != 4u || (r.edx & 0xFFFFu) != 2u)
                    err23 = "4F07 PM disp start fail";
                call_i10(&r, 0x4F07u, 0x0000u, 0u, 0u, ds_seg);
            }
            if (!err23) {
                g_vbe_pal4[0] = 11u; g_vbe_pal4[1] = 22u; g_vbe_pal4[2] = 33u; g_vbe_pal4[3] = 0x55u;
                g_vbe_pal4[4] = 44u; g_vbe_pal4[5] = 55u; g_vbe_pal4[6] = 12u; g_vbe_pal4[7] = 0x77u;
                r.edi = (uint16_t)(uintptr_t)g_vbe_pal4;
                call_i10(&r, 0x4F09u, 0x0000u, 2u, 10u, ds_seg);
                if ((r.eax & 0xFFFFu) != 0x004Fu) {
                    err23 = "4F09 set palette fail";
                } else {
                    for (uint8_t i = 0u; i < 8u; i++) g_vbe_pal4[8u + i] = 0u;
                    r.edi = (uint16_t)(uintptr_t)&g_vbe_pal4[8];
                    call_i10(&r, 0x4F09u, 0x0001u, 2u, 10u, ds_seg);
                    if ((r.eax & 0xFFFFu) != 0x004Fu ||
                        g_vbe_pal4[8] != 11u || g_vbe_pal4[9] != 22u || g_vbe_pal4[10] != 33u ||
                        g_vbe_pal4[12] != 44u || g_vbe_pal4[13] != 55u || g_vbe_pal4[14] != 12u)
                        err23 = "4F09 BGRX get mismatch";
                    call_i10(&r, 0x1015u, 10u, 0u, 0u, ds_seg);
                    if (!err23 && (((r.edx >> 8) & 0x3Fu) != 33u ||
                                   ((r.ecx >> 8) & 0x3Fu) != 22u || (r.ecx & 0x3Fu) != 11u))
                        err23 = "4F09 vs 1015h RGB mismatch";
                }
            }
            st_record(22u, err23 ? ST_FAIL : ST_PASS,
                      err23 ? err23 : "4F06/4F07/4F08/4F09 BGRX ok");

            /* ST24: VBE 16/15bpp mode (0111/0110/010E/010D) + clean return to Mode 03h */
            static const uint16_t try_hicol[4] = { 0x0111u, 0x0110u, 0x010Eu, 0x010Du };
            uint16_t pick_m = 0u;
            for (uint8_t i = 0u; i < 4u; i++) {
                if (int10_vbe_query(0x4F01u, try_hicol[i], g_vbe_buf) == 0x004Fu) {
                    pick_m = try_hicol[i];
                    break;
                }
            }
            if (pick_m == 0u) {
                int10_set_mode(0x03u);
                st_record(23u, ST_SKIP, "No <panel 15/16bpp mode");
            } else {
                const char *err24 = 0;
                uint8_t bpp = g_vbe_buf[0x19];
                uint8_t gsz = g_vbe_buf[0x21];
                if (!((bpp == 16u && gsz == 6u) || (bpp == 15u && gsz == 5u)))
                    err24 = "4F01 15/16bpp mask invalid";
                if (!err24) {
                    call_i10(&r, 0x4F02u, pick_m, 0u, 0u, ds_seg);
                    if ((r.eax & 0xFFFFu) != 0x004Fu)
                        err24 = "4F02 15/16bpp failed";
                }
                if (!err24) {
                    call_i10(&r, 0x4F05u, 0x0000u, 0u, 0u, ds_seg);
                    far_poke16(0xA000u, 0x0020u, 0xF800u);
                    call_i10(&r, 0x4F05u, 0x0000u, 0u, 1u, ds_seg);
                    far_poke16(0xA000u, 0x0020u, 0x07E0u);
                    call_i10(&r, 0x4F05u, 0x0000u, 0u, 0u, ds_seg);
                    if (far_peek16(0xA000u, 0x0020u) != 0xF800u)
                        err24 = "15/16bpp bank 0/1 mismatch";
                }
                int10_set_mode(0x03u);
                call_i10(&r, 0x4F03u, 0u, 0u, 0u, ds_seg);
                if (!err24 && ((r.ebx & 0xFFFFu) != 0x0003u || bda8(0x49u) != 0x03u))
                    err24 = "Return from VBE to 03h failed";
                st_record(23u, err24 ? ST_FAIL : ST_PASS,
                          err24 ? err24 : "15/16bpp VBE + 03h return ok");
            }
        }
    }

    /* ST20: Ring-0 unhandled #PF counter audit via S3S2SCAL DBG snapshot */
    if (!g_s3_loaded) {
        st_record(19u, ST_SKIP, "S3S2SCAL.DLL not loaded");
    } else {
        query_s3_dbg(g_dbg_u32);
        uint32_t pf_after = g_dbg_u32[26 * 2];
        uint32_t csip     = g_dbg_u32[26 * 2 + 1];
        uint32_t op       = g_dbg_u32[27 * 2];
        uint32_t delta    = pf_after - pf_before;
        char msg[32];
        if (delta != 0u) {
            char *p = append_str(msg, "d=");
            p = append_uint(p, delta);
            p = append_str(p, " @");
            p = append_hex16(p, (uint16_t)(csip >> 16));
            *p++ = ':';
            p = append_hex16(p, (uint16_t)csip);
            *p++ = ' ';
            append_hex16(p, (uint16_t)op);
            st_record(19u, ST_FAIL, msg);
        } else {
            char *p = append_str(msg, "delta=0 (total=");
            p = append_uint(p, pf_after);
            append_str(p, ")");
            st_record(19u, ST_PASS, msg);
        }
    }

    outb(0x3C6u, 0xFFu);
    int10_set_scanlines(2u);
    s3_restore_initial();
    int10_set_mode(0x03u);
}

/* --- Plain-Text Report Formatter --- */
static char *rpt_pad(char *p, const char *s, int width) {
    int i = 0;
    while (*s && i < width) { *p++ = *s++; i++; }
    while (i < width) { *p++ = ' '; i++; }
    return p;
}

static char *rpt_line_sep(char *p, char ch) {
    for (int i = 0; i < 78; i++) *p++ = ch;
    *p++ = '\r';
    *p++ = '\n';
    return p;
}

static uint16_t format_selftest_report(char *buf) {
    char *p = buf;
    p = rpt_line_sep(p, '=');
    p = append_str(p, "S3S2TEST v" S3_VER_STR " - S3S2SCAL / VGA AUTOMATED NON-VISUAL SELF-TEST REPORT\r\n");
    p = rpt_line_sep(p, '=');
    p = append_str(p, "CPU Mode     : ");
    p = append_str(p, g_st_v86 ? "V86 (Protected/Paging active)\r\n" : "Real Mode\r\n");
    p = append_str(p, "S3S2SCAL.DLL : ");
    if (g_s3_loaded) {
        struct S3ApiRegs exts = { 0 };
        exts.eax = 6u;
        s3_call(&exts);
        struct S3ApiRegs ver = { 0 };
        ver.eax = 0x0Au;
        s3_call(&ver);
        p = append_str(p, "LOADED (");
        if ((ver.eax & 0xFFFF0000u) == S3_VER_API_MAGIC) {
            char dll_ver[17];
            s3_ver_unpack_str(ver.ecx, ver.edx, ver.esi, ver.edi, dll_ver);
            p = append_str(p, "v");
            p = append_str(p, dll_ver);
            p = append_str(p, ", ");
        }
        p = append_str(p, "Backend=");
        p = append_str(p, s3_backend_name(s3_ext_act_backend_ex(exts.eax, exts.ebp)));
        p = append_str(p, ", BAR0=");
        p = append_hex32(p, g_bar0);
        p = append_str(p, ")\r\nTarget Path  : Virtualized VGA (S3S2SCAL ON) + JLM V86 API\r\n");
    } else {
        p = append_str(p, "NOT LOADED\r\nTarget Path  : Physical VGA Hardware / System VBIOS\r\n");
    }
    p = append_str(p, "Mode 07h (/M): ");
    p = append_str(p, g_enable_mono ? "ENABLED\r\n" : "SKIPPED (pass /M to test 0xB0000)\r\n");
    p = rpt_line_sep(p, '-');
    p = append_str(p, "ID    Check Name                        Result  Details\r\n");
    p = rpt_line_sep(p, '-');

    for (int i = 0; i < NUM_SELFTESTS; i++) {
        uint8_t st = g_st_status[i];
        *p++ = 'S'; *p++ = 'T';
        *p++ = (char)('0' + ((i + 1) / 10));
        *p++ = (char)('0' + ((i + 1) % 10));
        *p++ = ' '; *p++ = ' ';
        p = rpt_pad(p, g_st_names[i], 34);
        p = append_str(p, (st == ST_PASS) ? "PASS    " : ((st == ST_SKIP) ? "SKIP    " : "FAIL    "));
        p = append_str(p, g_st_detail[i]);
        *p++ = '\r'; *p++ = '\n';
    }

    p = rpt_line_sep(p, '-');
    p = append_str(p, "SUMMARY: ");
    p = append_uint(p, g_st_pass_cnt);
    p = append_str(p, " PASSED, ");
    p = append_uint(p, g_st_fail_cnt);
    p = append_str(p, " FAILED, ");
    p = append_uint(p, g_st_skip_cnt);
    p = append_str(p, " SKIPPED (24 total)\r\nRESULT : ");
    p = append_str(p, (g_st_fail_cnt == 0u) ? "PASS\r\n" : "FAIL\r\n");
    p = rpt_line_sep(p, '=');
    *p = '\0';
    return (uint16_t)(p - buf);
}

/* --- Interactive 25-Row Text UI (/I) --- */
static void txt_put_cell(int row, int col, uint8_t ch, uint8_t attr) {
    if ((unsigned)row >= 25u || (unsigned)col >= 80u) return;
    far_poke16(0xB800u, (uint16_t)((row * 80 + col) * 2), (uint16_t)ch | ((uint16_t)attr << 8));
}

static void txt_fill_rect(int r0, int c0, int r1, int c1, uint8_t ch, uint8_t attr) {
    uint16_t cell = (uint16_t)ch | ((uint16_t)attr << 8);
    for (int r = r0; r <= r1; r++) {
        for (int c = c0; c <= c1; c++)
            far_poke16(0xB800u, (uint16_t)((r * 80 + c) * 2), cell);
    }
}

static void txt_draw_str(int row, int col, const char *s, uint8_t attr) {
    for (int i = 0; s[i] && col + i < 80; i++)
        txt_put_cell(row, col + i, (uint8_t)s[i], attr);
}

static void txt_draw_str_pad(int row, int col, int width, const char *s, uint8_t attr) {
    for (int i = 0; i < width && col + i < 80; i++) {
        uint8_t ch = (*s) ? (uint8_t)(*s++) : ' ';
        txt_put_cell(row, col + i, ch, attr);
    }
}

static void draw_selftest_screen(const char *note, uint8_t note_attr) {
    int10_set_cursor_shape(0x2000u);
    txt_fill_rect(0, 0, 24, 79, ' ', 0x07u);

    uint8_t hdr_attr = (g_st_fail_cnt == 0u) ? 0x2Fu : 0x4Fu;
    txt_fill_rect(0, 0, 1, 79, ' ', hdr_attr);
    txt_draw_str(0, 2, (g_st_fail_cnt == 0u)
                       ? "S3S2TEST AUTOMATED SELF-TEST: ALL CHECKS PASSED"
                       : "S3S2TEST AUTOMATED SELF-TEST: FAILURES DETECTED", hdr_attr);

    char sum[72];
    char *p = append_str(sum, "PASS:");
    p = append_uint(p, g_st_pass_cnt);
    p = append_str(p, "  FAIL:");
    p = append_uint(p, g_st_fail_cnt);
    p = append_str(p, "  SKIP:");
    p = append_uint(p, g_st_skip_cnt);
    append_str(p, g_s3_loaded ? "  |  Target: S3S2SCAL ON (Virtual VGA)"
                              : "  |  Target: Native VGA Hardware");
    txt_draw_str(1, 2, sum, hdr_attr);

    txt_draw_str(2, 1, "ID    Self-Test Check                   Result  Details", 0x0Eu);

    if (g_ui_scroll > (uint8_t)(NUM_SELFTESTS - 20))
        g_ui_scroll = (uint8_t)(NUM_SELFTESTS - 20);
    for (int row_i = 0; row_i < 20; row_i++) {
        int i = row_i + (int)g_ui_scroll;
        if (i >= NUM_SELFTESTS) break;
        int r = 3 + row_i;
        uint8_t st = g_st_status[i];
        int is_fail = (st == ST_FAIL);
        uint8_t row_attr = is_fail ? 0x4Fu : 0x07u;
        uint8_t res_attr = (st == ST_PASS) ? 0x0Au : (is_fail ? 0x4Fu : 0x0Bu);
        if (is_fail)
            txt_fill_rect(r, 0, r, 79, ' ', 0x4Fu);

        char id[5];
        id[0] = 'S'; id[1] = 'T';
        id[2] = (char)('0' + ((i + 1) / 10));
        id[3] = (char)('0' + ((i + 1) % 10));
        id[4] = '\0';
        txt_draw_str(r, 1, id, is_fail ? 0x4Fu : 0x0Fu);
        txt_draw_str_pad(r, 7, 33, g_st_names[i], row_attr);
        txt_draw_str(r, 41, (st == ST_PASS) ? "[PASS]" : (is_fail ? "[FAIL]" : "[SKIP]"), res_attr);
        txt_draw_str_pad(r, 49, 30, g_st_detail[i], row_attr);
    }

    if (note && note[0]) {
        txt_draw_str_pad(23, 1, 78, note, note_attr);
    } else {
        txt_draw_str(23, 1, "All non-visual BIOS, BDA, port, planar, VBE, and #PF paths verified.", 0x08u);
    }
    txt_fill_rect(24, 0, 24, 79, ' ', 0x70u);
    txt_draw_str(24, 2, "[UP/DN] Scroll  [W] Save Report  [R] Re-run  [ENTER/ESC] Exit", 0x70u);
}

/* --- Command-Line Parsing --- */
static void print_test_usage(void) {
    dos_puts("S3S2TEST.COM v" S3_VER_STR " - Automated 24-Check VGA / VBE / S3S2SCAL Self-Test\r\n"
             "Usage: S3S2TEST [/I] [/M] [/O:file] [/?]\r\n"
             "  (default) Run all 24 checks, print report to stdout (0=PASS, 1=FAIL)\r\n"
             "  /I        Interactive 25-row color-coded results UI ([W] save, [R] re-run)\r\n"
             "  /M        Enable ST07 Mode 07h (0xB0000 mono) check (avoid if UMBs use B000)\r\n"
             "  /O:file   Also save plain-text report to file (exit 2 on write error)\r\n"
             "  /?        Show this help\r\n$");
}

static int parse_cmdline(void) {
    uint8_t len = g_psp_cmd[0];
    if (len > 127u) len = 127u;
    const uint8_t *cmd = &g_psp_cmd[1];

    uint8_t i = 0;
    while (i < len) {
        while (i < len && (cmd[i] == ' ' || cmd[i] == '\t' || cmd[i] == '\r'))
            i++;
        if (i >= len) break;

        if (cmd[i] == '/' || cmd[i] == '-') {
            i++;
            if (i >= len) {
                print_test_usage();
                return -1;
            }
            char opt = (char)cmd[i];
            if (opt >= 'a' && opt <= 'z') opt = (char)(opt - 32);
            if (opt == '?' || opt == 'H' ||
                (opt == '-' && i + 1 < len && (cmd[i + 1] == 'h' || cmd[i + 1] == 'H'))) {
                print_test_usage();
                return 1;
            }
            if (opt == 'I' && (i + 1u >= len || cmd[i + 1u] <= ' ' || cmd[i + 1u] == '/')) {
                g_interactive = 1u;
                i++;
                continue;
            }
            if (opt == 'M' && (i + 1u >= len || cmd[i + 1u] <= ' ' || cmd[i + 1u] == '/')) {
                g_enable_mono = 1u;
                i++;
                continue;
            }
            if (opt == 'O') {
                while (i < len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r' &&
                       cmd[i] != ':' && cmd[i] != '=')
                    i++;
                if (i < len && (cmd[i] == ':' || cmd[i] == '=')) {
                    i++;
                    uint8_t fn = 0u;
                    while (i < len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r' &&
                           cmd[i] != '/') {
                        if (fn < sizeof(g_out_file) - 1u)
                            g_out_file[fn++] = (char)cmd[i];
                        i++;
                    }
                    g_out_file[fn] = '\0';
                }
                continue;
            }
            print_test_usage();
            return -1;
        }

        /* Bare positional filename sets report output path */
        if (!g_out_file[0]) {
            uint8_t fn = 0u;
            while (i < len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r' && cmd[i] != '/') {
                if (fn < sizeof(g_out_file) - 1u)
                    g_out_file[fn++] = (char)cmd[i];
                i++;
            }
            g_out_file[fn] = '\0';
        } else {
            while (i < len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r')
                i++;
        }
    }
    return 0;
}

/* --- Main Entry --- */
int com16_main(void) {
    int prc = parse_cmdline();
    if (prc > 0)
        return 0;
    if (prc < 0)
        return 1;

    uint16_t fseg = 0u, foff = 0u;
    int10_get_font_8x8(&fseg, &foff);
    if (fseg != 0u || foff != 0u) {
        g_font_seg = fseg;
        g_font_off = foff;
    }

    g_s3_loaded = (uint8_t)s3_detect();
    if (g_s3_loaded) {
        uint32_t eax = s3_cmd(0u, &g_bar0);
        g_init_scaling = (eax & 1u) ? 1u : 0u;
        g_init_lb1610  = (eax & 2u) ? 1u : 0u;
        g_savage_hw    = (eax & 4u) ? 1u : 0u;
        g_ct_hiqv_hw   = (eax & 16u) ? 1u : 0u;
        struct S3ApiRegs ext = { 0 };
        ext.eax = 6u;
        s3_call(&ext);
        g_init_ext_eax = ext.eax;
        g_init_ext_ebp = ext.ebp;
        g_init_vsync70 = s3_ext_is_vsync70(ext.ebp);
        struct S3ApiRegs vs = { 0 };
        vs.eax = 8u;
        s3_call(&vs);
        g_init_vbe_virt = (vs.eax & 1u) ? 1u : 0u;
    }

    run_selftest_suite();

    if (g_interactive) {
        const char *save_name = g_out_file[0] ? g_out_file : "SELFTEST.TXT";
        draw_selftest_screen(0, 0x07u);
        for (;;) {
            uint16_t k = getch_bios();
            uint8_t ascii = (uint8_t)(k & 0xFFu);
            uint8_t scan  = (uint8_t)(k >> 8);
            if (ascii == KEY_ESC || ascii == KEY_ENTER) {
                break;
            } else if ((ascii == 0u || ascii == 0xE0u) && scan == 0x48u) {
                if (g_ui_scroll > 0u) {
                    g_ui_scroll--;
                    draw_selftest_screen(0, 0x07u);
                }
            } else if ((ascii == 0u || ascii == 0xE0u) && scan == 0x50u) {
                if (g_ui_scroll < (uint8_t)(NUM_SELFTESTS - 20)) {
                    g_ui_scroll++;
                    draw_selftest_screen(0, 0x07u);
                }
            } else if (ascii == 'r' || ascii == 'R') {
                run_selftest_suite();
                draw_selftest_screen("Re-ran all 24 automated checks.", 0x0Au);
            } else if (ascii == 'w' || ascii == 'W') {
                uint16_t len = format_selftest_report(g_report_buf);
                char note[76];
                if (dos_write_file(save_name, g_report_buf, len)) {
                    char *np = append_str(note, "Saved report to ");
                    append_str_max(np, save_name, 56);
                    draw_selftest_screen(note, 0x0Au);
                } else {
                    char *np = append_str(note, "ERROR: Failed to write ");
                    append_str_max(np, save_name, 50);
                    draw_selftest_screen(note, 0x4Fu);
                }
            }
        }
        s3_restore_initial();
        int10_set_scanlines(2u);
        int10_set_mode(0x03u);
        return (g_st_fail_cnt == 0u) ? 0 : 1;
    }

    uint16_t len = format_selftest_report(g_report_buf);
    dos_write(g_report_buf, len);
    if (g_out_file[0]) {
        if (!dos_write_file(g_out_file, g_report_buf, len)) {
            dos_puts("ERROR: Failed to write self-test report file.\r\n$");
            return 2;
        }
    }
    return (g_st_fail_cnt == 0u) ? 0 : 1;
}
