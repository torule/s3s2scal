/*
 * s3s2scal_main.c -> S3S2SCAL.COM - Real-Mode CLI for S3S2SCAL.DLL (JEMM386 JLM)
 *
 * Uses the shared freestanding `cmd_parse.h` parser so all configuration flags
 * (`ON`/`OFF`, `LB1610`/`NOLB1610`, `AUTO`/`SAVAGE_IX_S2`/`S2`/`CT_HIQV`/`CPU`,
 * `SCALE4X`/`3X`/`2X`, `SCALENX`, `BILINEAR`, `MMX`, `MMX2`, `[NO]VBE`, `[NO]VSYNC70`, `MAXW`, `MAXH`)
 * match `JLOAD S3S2SCAL.DLL`.
 */
#include "com16_rt.h"
#include "cmd_parse.h"
#include "version.h"

static const char g_ver_ident[] __attribute__((used, section(".rodata.ver_ident"))) =
    "$VER: S3S2SCAL.COM " S3_VER_STR;

static char g_out_buf[256];
static uint16_t g_out_len = 0;

static void out_flush(void) {
    if (g_out_len > 0u) {
        dos_write(g_out_buf, g_out_len);
        g_out_len = 0u;
    }
}

static void out_ch(char c) {
    if (g_out_len >= sizeof(g_out_buf))
        out_flush();
    g_out_buf[g_out_len++] = c;
}

static void out_str(const char *s) {
    while (*s)
        out_ch(*s++);
}

static void out_hex8(uint8_t v) {
    static const char hex[] = "0123456789ABCDEF";
    out_ch(hex[(v >> 4) & 0x0Fu]);
    out_ch(hex[v & 0x0Fu]);
}

static void out_hex16(uint16_t v) {
    out_hex8((uint8_t)(v >> 8));
    out_hex8((uint8_t)(v & 0xFFu));
}

static void out_hex32(uint32_t v) {
    for (int sh = 28; sh >= 0; sh -= 4) {
        static const char hex[] = "0123456789ABCDEF";
        out_ch(hex[(v >> sh) & 0x0Fu]);
    }
}

static void out_u32(uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0u) {
        out_ch('0');
        return;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0)
        out_ch(tmp[--n]);
}

static const char *active_scaler_name(uint8_t kind, uint8_t act_backend) {
    if (act_backend == BACKEND_CT_HIQV) {
        switch (kind) {
        case ACT_SCALER_CT_HIQV_DIRECT: return "CT_HIQV-Direct";
        case ACT_SCALER_NN:             return "CT_HIQV-NN";
        case ACT_SCALER_BILINEAR:       return "Bilin+CT_HIQV";
        case ACT_SCALER_SCALE2X:        return "Scale2x+CT_HIQV";
        case ACT_SCALER_SCALE3X:        return "Scale3x+CT_HIQV";
        case ACT_SCALER_SCALE4X:        return "Scale4x+CT_HIQV";
        default:                        return "Unknown";
        }
    }
    switch (kind) {
    case ACT_SCALER_S2_DIRECT:
        return (act_backend != BACKEND_SAVAGE_IX_S2 && s3_backend_is_hw_overlay(act_backend))
             ? "HW-Direct" : "S2-Direct";
    case ACT_SCALER_CT_HIQV_DIRECT: return "CT_HIQV-Direct";
    case ACT_SCALER_NN:             return "NN";
    case ACT_SCALER_BILINEAR:       return "Bilinear";
    case ACT_SCALER_SCALE2X:        return "Scale2x";
    case ACT_SCALER_SCALE3X:        return "Scale3x";
    case ACT_SCALER_SCALE4X:        return "Scale4x";
    default:                        return "Unknown";
    }
}

static void out_simd_pair(uint8_t has_mmx, uint8_t has_mmx2) {
    if (has_mmx && has_mmx2) out_str("MMX+MMX2");
    else if (has_mmx)        out_str("MMX");
    else if (has_mmx2)       out_str("MMX2-only");
    else                     out_str("None");
}

static void print_usage(void) {
    out_str("S3S2SCAL v" S3_VER_STR " - Virtual VGA/VBE LCD Scaler CLI\r\n"
            "Usage: S3S2SCAL [ON | OFF | LB1610 | NOLB1610 | APPLY | STATUS | DBG]\r\n"
            "  Backend : AUTO | SAVAGE_IX_S2 (S2) | CT_HIQV | CPU\r\n"
            "  Scalers : [NO]SCALE4X | [NO]SCALE3X | [NO]SCALE2X | [NO]SCALENX | [NO]BILINEAR\r\n"
            "  SIMD    : [NO]MMX | [NO]MMX2\r\n"
            "  Virtual : [NO]VBE (DOS/4GW & VBE 1.2/2.0 virt, default ON)\r\n"
            "            [NO]VSYNC70 (synth 70Hz 0x3DA for 200/400L, default OFF)\r\n"
            "  Bounds  : MAXW:320..2048 | MAXH:200..2048\r\n");
}

static void run_status(void) {
    struct S3ApiRegs r = { 0 };
    s3_call(&r);

    struct S3ApiRegs ext = { 0 };
    ext.eax = 6u;
    s3_call(&ext);

    uint8_t  cfg_be     = s3_ext_cfg_backend_ex(ext.eax, ext.ebp);
    uint8_t  act_be     = s3_ext_act_backend_ex(ext.eax, ext.ebp);
    uint8_t  cfg_sc     = (uint8_t)((ext.eax >> 2) & 0x1Fu);
    uint8_t  cfg_mmx    = (ext.eax & (1u << 7)) ? 1u : 0u;
    uint8_t  cfg_mmx2   = (ext.eax & (1u << 8)) ? 1u : 0u;
    uint8_t  hw_mmx     = (ext.eax & (1u << 9)) ? 1u : 0u;
    uint8_t  hw_mmx2    = (ext.eax & (1u << 10)) ? 1u : 0u;
    uint8_t  wc_on      = (ext.eax & (1u << 11)) ? 1u : 0u;
    uint8_t  act_kind   = (uint8_t)((ext.eax >> 12) & 7u);
    uint8_t  eff_simd   = (uint8_t)((ext.eax >> 16) & 3u);
    uint8_t  s3_fp      = (ext.eax & (1u << 18)) ? 1u : 0u;
    uint8_t  ct_fp      = (ext.eax & (1u << 24)) ? 1u : 0u;
    uint32_t vram_kb    = ((ext.eax >> 25) & 0x7Fu) * 128u;

    uint16_t pan_w      = (uint16_t)(ext.ebx >> 16);
    uint16_t pan_h      = (uint16_t)(ext.ebx & 0xFFFFu);
    uint16_t max_w      = (uint16_t)(ext.ecx >> 16);
    uint16_t max_h      = (uint16_t)(ext.ecx & 0xFFFFu);
    uint16_t vbe_mode   = (uint16_t)(ext.edx >> 16);
    uint16_t vbe_bpp    = (uint16_t)(ext.edx & 0xFFFFu);
    uint16_t dst_w      = (uint16_t)(ext.edi >> 16);
    uint16_t dst_h      = (uint16_t)(ext.edi & 0xFFFFu);

    struct S3ApiRegs ver = { 0 };
    ver.eax = 0x0Au;
    s3_call(&ver);

    out_str("S3S2SCAL v" S3_VER_STR " Status: Scaling=");
    out_str((r.eax & 1u) ? "ON" : "OFF");
    out_str(", Backend=");
    out_str(s3_backend_name(act_be));
    if (cfg_be != act_be) {
        out_str(" (cfg=");
        out_str(s3_backend_name(cfg_be));
        out_ch(')');
    }
    out_str(", LB1610=");
    out_str((r.eax & 2u) ? "ON" : "OFF");
    out_str("\r\n");

    if ((ver.eax & 0xFFFF0000u) == S3_VER_API_MAGIC) {
        char dll_ver[17];
        uint16_t dll_api = (uint16_t)(ver.eax & 0xFFFFu);
        s3_ver_unpack_str(ver.ecx, ver.edx, ver.esi, ver.edi, dll_ver);
        if (dll_api != S3_API_VERSION || !s3_ver_str_eq(dll_ver, S3_VER_STR)) {
            out_str("  WARNING: Resident S3S2SCAL.DLL is v");
            out_str(dll_ver);
            out_str(" (API ");
            out_u32(dll_api);
            out_str("), CLI is v" S3_VER_STR " (API ");
            out_u32(S3_API_VERSION);
            out_str(")\r\n");
        }
    } else {
        out_str("  WARNING: Resident S3S2SCAL.DLL did not report a version (CLI v"
                S3_VER_STR ")\r\n");
    }

    out_str("  Display: VBE=0x");
    out_hex16(vbe_mode);
    out_ch(' ');
    out_u32(pan_w); out_ch('x'); out_u32(pan_h); out_ch('x'); out_u32(vbe_bpp);
    out_str(", Max=");
    out_u32(max_w); out_ch('x'); out_u32(max_h);
    if (s3_ext_has_max_override(ext.ebp)) {
        out_str(" (Bound)");
    } else if (s3_fp) {
        out_str(" (S3 FP)");
    } else if (ct_fp) {
        out_str(" (CT_HIQV FP)");
    } else if ((ext.ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC && (ext.ebp & S3_EXT_EBP_HW_FP)) {
        out_str(" (HW FP)");
    } else {
        out_str(" (Bound)");
    }
    if (dst_w && dst_h) {
        out_str(", View=");
        out_u32(dst_w); out_ch('x'); out_u32(dst_h);
    }
    out_str("\r\n");

    out_str("  Scalers: Active=");
    out_str(active_scaler_name(act_kind, act_be));
    out_str(", Enabled=");
    if (cfg_sc & SCALER_BIT_SCALE4X)  out_str("Scale4x/");
    if (cfg_sc & SCALER_BIT_SCALE3X)  out_str("Scale3x/");
    if (cfg_sc & SCALER_BIT_SCALE2X)  out_str("Scale2x/");
    if (cfg_sc & SCALER_BIT_BILINEAR) out_str("Bilinear/");
    out_str("NN\r\n");

    out_str("  SIMD   : Active=");
    out_str(s3_simd_level_name(eff_simd));
    out_str(" (Cfg="); out_simd_pair(cfg_mmx, cfg_mmx2);
    out_str(", HW=");   out_simd_pair(hw_mmx, hw_mmx2);
    out_str("), LFB=");
    out_str(wc_on ? "WC" : "WT");
    out_str(" (0x"); out_hex32(ext.esi);
    if (vram_kb) {
        out_str(", ");
        out_u32(vram_kb);
        out_str("K");
    }
    out_str(")\r\n");

    if (r.eax & 4u) {
        out_str("  Savage : BAR0=0x"); out_hex32(r.ebx);
        out_str(", CR53/67/92/93=0x"); out_hex32(r.esi);
        out_str("\r\n           MM8190=0x"); out_hex32(r.edi);
        out_str(", MM81A0=0x"); out_hex32(r.ebp);
        out_str("\r\n");
    } else if (r.eax & 16u) {
        out_str("  CT_HIQV: BAR0=0x"); out_hex32(r.ebx);
        out_str(", DevRevFR01=0x"); out_hex32(r.esi);
        out_str("\r\n           MR1E/1F/20/3C=0x"); out_hex32(r.edi);
        out_str(", MR32/33/28/34=0x"); out_hex32(r.ebp);
        out_str("\r\n");
    }

    out_str("  Stats  : Applies=0x"); out_hex32(r.ecx);
    out_str(", Traps=0x"); out_hex32(r.edx);
    out_str(", VSync70="); out_str(s3_ext_is_vsync70(ext.ebp) ? "ON" : "OFF");
    out_str("\r\n");

    struct S3ApiRegs vbe = { 0 };
    vbe.eax = 8u;
    s3_call(&vbe);
    out_str("  VBE/PM : Virt=");
    out_str((vbe.eax & 1u) ? "ON" : "OFF");
    out_str(", XmsLFB=");
    if ((vbe.eax & 4u) && vbe.ebx != 0u) {
        out_str("0x"); out_hex32(vbe.ebx);
        out_ch('('); out_u32(vbe.ecx >> 10); out_str("K)");
    } else {
        out_str("NONE");
    }
    if (vbe.eax & 2u) {
        out_str(", Mode=0x"); out_hex16((uint16_t)(vbe.eax >> 16));
        out_ch('('); out_u32((vbe.eax >> 8) & 0xFFu); out_str("bpp");
        if (vbe.eax & 32u) out_str(" 555");
        out_ch(')');
    }
    out_str(", VCPI=");
    out_str((vbe.eax & 8u) ? "PT0" : "NO");
    if (vbe.esi) {
        out_str(" e/s="); out_u32(vbe.esi >> 16);
        out_ch('/'); out_u32(vbe.esi & 0xFFFFu);
    }
    out_str("\r\n");
}

static void run_dbg(void) {
    struct S3ApiRegs st = { 0 };
    s3_call(&st);
    uint32_t hiqv = (st.eax & 16u) ? 1u : 0u;
    uint32_t col = 0u;
    out_str("S3S2SCAL Virtual VGA Debug Dump:\r\n");
    for (uint32_t idx = 0u; idx < 36u; idx++) {
        if (!hiqv && idx >= 28u && idx <= 31u)
            continue;
        struct S3ApiRegs r = { 0 };
        r.eax = 9u;
        r.ebx = idx;
        s3_call(&r);

        out_ch('[');
        out_hex8((uint8_t)idx);
        out_str("] ");
        out_hex32(r.ebx);
        out_str(" -> ");
        out_hex32(r.ecx);
        out_str((col & 1u) ? "\r\n" : "  ");
        col++;
    }
    if (col & 1u)
        out_str("\r\n");
    out_str("DBG dump complete.\r\n");
}

static int run_simple_cmd(uint32_t cmd_id, const char *ok_msg) {
    uint32_t err = s3_cmd(cmd_id, 0);
    if (err != 0u) {
        out_str("S3S2SCAL: Command failed, error 0x");
        out_hex32(err);
        out_str("\r\n");
        return -1;
    }
    out_str(ok_msg);
    return 0;
}

int com16_main(void) {
    uint8_t cmd_len = g_psp_cmd[0];
    if (cmd_len > 127u)
        cmd_len = 127u;
    const char *cmd = (const char *)&g_psp_cmd[1];

    struct S3CmdActions act;
    s3p_parse_cmdline(cmd, cmd_len, 0, &act);

    if (act.has_cli_help) {
        print_usage();
        out_flush();
        return 0;
    }
    if (act.error) {
        print_usage();
        out_flush();
        return 1;
    }

    if (!cpu_is_v86()) {
        out_str("S3S2SCAL: Not running in V86 mode.\r\n");
        out_flush();
        return 1;
    }
    if (!s3_detect()) {
        out_str("S3S2SCAL: JLM (S3S2SCAL.DLL) not loaded.\r\n");
        out_flush();
        return 1;
    }

    /* Deactivate first when OFF is requested so `S3S2SCAL OFF CPU` updates config passively */
    if (act.act_enable == 0) {
        if (run_simple_cmd(2u, "S3S2SCAL: Scaling DISABLED.\r\n") != 0) {
            out_flush();
            return 1;
        }
    }

    if (act.has_any_cfg) {
        struct S3ApiRegs st = { 0 };
        s3_call(&st);

        struct S3ApiRegs ext = { 0 };
        ext.eax = 6u;
        s3_call(&ext);

        uint8_t cur_backend = s3_ext_cfg_backend_ex(ext.eax, ext.ebp);
        uint8_t cur_scalers = (uint8_t)(((ext.eax >> 2) & 0x1Fu) | SCALER_BIT_NN);
        uint8_t cur_simd    = (uint8_t)(((ext.eax & (1u << 7)) ? SIMD_CAP_MMX : 0u) |
                                        ((ext.eax & (1u << 8)) ? SIMD_CAP_MMX2 : 0u));
        uint16_t cur_maxw   = (uint16_t)(ext.ecx >> 16);
        uint16_t cur_maxh   = (uint16_t)(ext.ecx & 0xFFFFu);

        uint8_t new_backend = cur_backend;
        uint32_t auto_flag = 0u;
        if (act.set_backend == BACKEND_AUTO) {
            new_backend = (st.eax & 4u) ? BACKEND_SAVAGE_IX_S2
                        : ((st.eax & 16u) ? BACKEND_CT_HIQV : BACKEND_CPU);
            auto_flag = S3_CFG_FLAG_AUTO_BACKEND;
        } else if (act.set_backend >= 0) {
            new_backend = (uint8_t)act.set_backend;
        }
        uint8_t new_scalers = (uint8_t)(((cur_scalers & ~act.scaler_clr_mask) | act.scaler_set_mask) | SCALER_BIT_NN);
        uint8_t new_simd    = (uint8_t)((cur_simd & ~act.simd_clr_mask) | act.simd_set_mask);

        struct S3ApiRegs cfg = { 0 };
        cfg.eax = 7u;
        uint8_t set_max = (act.set_maxw || act.set_maxh) ? 1u : 0u;
        cfg.ebx = s3_pack_cfg_ebx(new_backend, new_scalers,
                                  (new_simd & SIMD_CAP_MMX) ? 1u : 0u,
                                  (new_simd & SIMD_CAP_MMX2) ? 1u : 0u, set_max) | auto_flag;
        cfg.ebx = s3_pack_cfg_vbe(cfg.ebx, act.act_vbe);
        cfg.ebx = s3_pack_cfg_vsync70(cfg.ebx, act.act_vsync70);
        if (set_max) {
            uint16_t nw = act.set_maxw ? act.maxw : cur_maxw;
            uint16_t nh = act.set_maxh ? act.maxh : cur_maxh;
            cfg.ecx = ((uint32_t)nw << 16) | (uint32_t)nh;
        }
        s3_call(&cfg);
        if (cfg.eax != 0u) {
            out_str("S3S2SCAL: Configuration failed, error 0x");
            out_hex32(cfg.eax);
            out_str("\r\n");
            out_flush();
            return 1;
        }
        out_str("S3S2SCAL: Configuration updated.\r\n");
    }

    if (act.act_lb1610 == 1) {
        if (run_simple_cmd(3u, "S3S2SCAL: LB1610 mode ON (200/400-line 16:10 letterbox).\r\n") != 0) {
            out_flush();
            return 1;
        }
    } else if (act.act_lb1610 == 0) {
        if (run_simple_cmd(4u, "S3S2SCAL: LB1610 mode OFF (4:3 framing).\r\n") != 0) {
            out_flush();
            return 1;
        }
    }

    if (act.act_enable == 1) {
        if (run_simple_cmd(1u, "S3S2SCAL: Scaling ENABLED.\r\n") != 0) {
            out_flush();
            return 1;
        }
    }

    if (act.has_cli_apply) {
        if (run_simple_cmd(5u, "S3S2SCAL: Scaling registers re-applied.\r\n") != 0) {
            out_flush();
            return 1;
        }
    }

    if (act.has_cli_status || !act.has_any_token)
        run_status();

    if (act.has_cli_dbg)
        run_dbg();

    out_flush();
    return 0;
}
