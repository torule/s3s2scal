/*
 * s3s2mark_main.c -> S3S2MARK.COM - S3S2SCAL Backend Performance Benchmark
 *
 * Benchmarks the currently active S3S2SCAL backend (`savage_ix_s2`, `ct_hiqv`,
 * or `cpu`) across representative DOS text, Chain-4, Mode Q, Mode X, and planar
 * EGA/VGA resolutions at 100% dirty, 20% dirty, and 0% idle skip.
 *
 * Measurement design:
 *   1. Calibrates `RDTSC` cycles/ms by spinning across 6 `BDA 0x46C` PIT tick
 *      edges (~330 ms, never calling `HLT` so Pentium III TSC never pauses),
 *      then measures live panel refresh rate and frame budget over 12 VBlanks.
 *   2. Times the exact `0x3DA` VBlank rising-edge `inb` (`measure_vblank_inb_tsc`),
 *      where Ring-0 `vga_io_read8(0x3DA)` synchronously executes `render_frame_now()`
 *      (VGA rasterize + scaler + LFB/S2 flip), separately tracking the bare
 *      non-edge `0x3DA` I/O trap latency and verifying `g_vv.front_buf` flips
 *      via `DBG[27]` after every frame.
 *   3. Prints a compact screen-fitting summary (<= 22 lines x <= 78 chars) to
 *      `stdout` so nothing scrolls off an 80x25 DOS screen, while writing the
 *      full detailed report (min/median/max, us idle table, and `/S` SIMD tier
 *      comparison) to `/O:file` (or to `stdout` when `/V` is passed).
 *
 * Usage:
 *   S3S2MARK [/C] [/S] [/V] [/F:N] [/O:file] [/?]
 */
#include "com16_rt.h"
#include "cmd_parse.h"
#include "version.h"

static const char g_ver_ident[] __attribute__((used, section(".rodata.ver_ident"))) =
    "$VER: S3S2MARK.COM " S3_VER_STR;

#define KEY_ESC            0x1Bu
#define DEFAULT_FRAMES     16u
#define MIN_FRAMES         4u
#define MAX_FRAMES         120u
#define WARMUP_FRAMES      3u
#define MAX_BENCH_ROWS     24u
#define MAX_SIMD_ROWS      6u

enum BenchModeId {
    BM_160X100_13H = 0,
    BM_256X256_Q,
    BM_320X200_13H,
    BM_320X200_0DH,
    BM_320X240_X,
    BM_360X240_X,
    BM_640X400_T3,
    BM_640X480_12H,
    BM_640X480_VBE8,
    BM_640X480_VBE16,
    BM_COUNT
};

enum ModeMemKind {
    MK_CHAIN4 = 0,
    MK_MODEX,
    MK_PLANAR16,
    MK_TEXT03,
    MK_VBE8,
    MK_VBE16
};

struct ModeInfo {
    const char *label;      /* 12-char column label */
    uint16_t    w;
    uint16_t    h;
    uint8_t     mem_kind;
};

static const struct ModeInfo g_modes[BM_COUNT] = {
    { "160x100 13h*", 160u, 100u, MK_CHAIN4   },
    { "256x256 ModQ", 256u, 256u, MK_CHAIN4   },
    { "320x200 13h",  320u, 200u, MK_CHAIN4   },
    { "320x200 0Dh",  320u, 200u, MK_PLANAR16 },
    { "320x240 ModX", 320u, 240u, MK_MODEX    },
    { "360x240 ModX", 360u, 240u, MK_MODEX    },
    { "640x400 Txt3", 640u, 400u, MK_TEXT03   },
    { "640x480 12h",  640u, 480u, MK_PLANAR16 },
    { "640x480 VBE8", 640u, 480u, MK_VBE8     },
    { "640x480 VB16", 640u, 480u, MK_VBE16    }
};

struct BenchSpec {
    uint8_t mode_id;
    uint8_t scaler_mask;
};

struct TimingStat {
    uint32_t med_cyc;
    uint32_t min_cyc;
    uint32_t max_cyc;
    uint32_t med_ms100;
    uint32_t min_ms100;
    uint32_t max_ms100;
    uint32_t med_us;
    uint8_t  flips_ok;
};

struct BenchRow {
    uint8_t           mode_id;
    uint8_t           act_kind;
    uint8_t           eff_simd;
    uint16_t          src_w;
    uint16_t          src_h;
    uint16_t          surf_w;
    uint16_t          surf_h;
    uint16_t          view_w;
    uint16_t          view_h;
    struct TimingStat full;
    struct TimingStat part20;
    uint32_t          budget_pct10; /* 100.0% = 1000 */
};

struct IdleCheck {
    uint8_t           mode_id;
    const char       *short_tag;
    struct TimingStat idle;
};

struct SimdCmpRow {
    uint8_t  mode_id;
    uint8_t  scaler_mask;
    uint8_t  act_kind;
    uint16_t surf_w;
    uint16_t surf_h;
    uint8_t  has_tier[3];   /* 0=Scalar, 1=MMX, 2=MMX2 */
    uint32_t ms100[3];
    uint8_t  flips_ok[3];
};

/* --- CLI Options --- */
static uint8_t  g_cur_cfg_only   = 0u;
static uint8_t  g_simd_sweep     = 0u;
static uint8_t  g_verbose_stdout = 0u;
static uint16_t g_frames_per_run = DEFAULT_FRAMES;
static char     g_out_file[64];

/* --- CPU & Display / S3S2SCAL State --- */
static char     g_cpu_vendor[13];
static char     g_cpu_brand[49];
static uint8_t  g_cpu_fam        = 0u;
static uint8_t  g_cpu_mod        = 0u;
static uint8_t  g_cpu_step       = 0u;
static uint8_t  g_has_tsc        = 0u;
static uint32_t g_cycles_per_ms  = 700000u;
static uint32_t g_cpu_mhz        = 700u;

static uint8_t  g_init_scaling   = 0u;
static uint8_t  g_init_lb1610    = 0u;
static uint8_t  g_init_vsync70   = 0u;
static uint32_t g_bar0           = 0u;
static uint32_t g_init_ext_eax   = 0u;
static uint32_t g_init_ext_ebp   = 0u;

static uint8_t  g_act_backend    = BACKEND_SAVAGE_IX_S2;
static uint8_t  g_hw_fp          = 0u;
static uint8_t  g_max_ovrd       = 0u;
static uint8_t  g_init_sc_mask   = SCALER_DEFAULT_MASK;
static uint8_t  g_cfg_mmx        = 1u;
static uint8_t  g_cfg_mmx2       = 1u;
static uint8_t  g_hw_mmx         = 0u;
static uint8_t  g_hw_mmx2        = 0u;
static uint8_t  g_wc_on          = 0u;
static uint8_t  g_s3_fp          = 0u;
static uint8_t  g_ct_fp          = 0u;
static uint8_t  g_eff_simd       = 0u;
static uint8_t  g_pte_ok         = 0u;
static uint16_t g_panel_w        = 1024u;
static uint16_t g_panel_h        = 768u;
static uint16_t g_max_w          = 1024u;
static uint16_t g_max_h          = 768u;
static uint16_t g_vbe_mode       = 0u;
static uint16_t g_vbe_bpp        = 16u;
static uint32_t g_lfb_phys       = 0u;

static uint32_t g_refresh_hz_x10 = 600u;
static uint32_t g_budget_ms_x100 = 1667u;
static uint8_t  g_refresh_meas   = 0u;
static uint32_t g_min_trap_cyc   = 0xFFFFFFFFu;
static uint8_t  g_aborted        = 0u;
static uint8_t  g_vbe_virt_ok    = 0u;
static uint32_t g_vbe_xms_phys   = 0u;
static uint8_t  g_in_vbe_mode    = 0u;
static uint8_t  g_vbe_is_555     = 0u;
static uint16_t g_vbe_cur_bank   = 0xFFFFu;
static uint16_t g_vbe_pitch      = 640u;
static uint16_t g_vbe_bank_mul   = 1u;
static uint8_t  g_vbe_info[256];

/* --- Benchmark Buffers & Results (kept well inside 64 KB .COM segment) --- */
static struct BenchRow   g_rows[MAX_BENCH_ROWS];
static uint8_t           g_row_cnt = 0u;
static struct IdleCheck  g_idle[3];
static uint8_t           g_idle_cnt = 0u;
static struct SimdCmpRow g_simd_rows[MAX_SIMD_ROWS];
static uint8_t           g_simd_cnt = 0u;

static uint32_t g_samples[MAX_FRAMES];
static uint8_t  g_tile_buf[32u * 360u]; /* 11,520 B: 32-row sliding tile (16 rows/copy) */
static uint16_t g_text_row[80u];
static char     g_full_buf[8192];
static char     g_short_buf[2560];

/* --- 64-Bit / 32-Bit Unsigned Division (libgcc-free, #DE overflow-proof) --- */
static uint64_t div64_u32(uint64_t n, uint32_t d) {
    if (d == 0u)
        return 0u;
    uint32_t hi = (uint32_t)(n >> 32);
    uint32_t lo = (uint32_t)n;
    uint32_t q_hi = hi / d;
    uint32_t r_hi = hi % d;
    uint32_t q_lo, r_lo;
    __asm__("divl %3" : "=a"(q_lo), "=d"(r_lo) : "a"(lo), "r"(d), "d"(r_hi) : "cc");
    return ((uint64_t)q_hi << 32) | q_lo;
}

static uint32_t cyc_to_ms100(uint32_t cyc) {
    return (uint32_t)div64_u32((uint64_t)cyc * 100ULL + (g_cycles_per_ms >> 1), g_cycles_per_ms);
}

static uint32_t cyc_to_us(uint32_t cyc) {
    return (uint32_t)div64_u32((uint64_t)cyc * 1000ULL + (g_cycles_per_ms >> 1), g_cycles_per_ms);
}

/* --- String & Number Formatting Helpers --- */
static char *ap_ch(char *p, char c) {
    *p++ = c;
    *p = '\0';
    return p;
}

static char *ap_str(char *p, const char *s) {
    while (*s)
        *p++ = *s++;
    *p = '\0';
    return p;
}

static char *ap_str_max(char *p, const char *s, int max_n) {
    int i = 0;
    while (*s && i < max_n) {
        *p++ = *s++;
        i++;
    }
    *p = '\0';
    return p;
}

static char *ap_pad_r(char *p, const char *s, int width) {
    int i = 0;
    while (*s && i < width) {
        *p++ = *s++;
        i++;
    }
    while (i < width) {
        *p++ = ' ';
        i++;
    }
    *p = '\0';
    return p;
}

static char *ap_u32(char *p, uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0u) {
        *p++ = '0';
        *p = '\0';
        return p;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0)
        *p++ = tmp[--n];
    *p = '\0';
    return p;
}

static char *ap_u32_w(char *p, uint32_t v, int width) {
    char tmp[16];
    ap_u32(tmp, v);
    int len = 0;
    while (tmp[len])
        len++;
    while (len < width) {
        *p++ = ' ';
        len++;
    }
    return ap_str(p, tmp);
}

static char *ap_hex16(char *p, uint16_t v) {
    static const char hex[] = "0123456789ABCDEF";
    for (int sh = 12; sh >= 0; sh -= 4)
        *p++ = hex[(v >> sh) & 0x0Fu];
    *p = '\0';
    return p;
}

static char *ap_hex32(char *p, uint32_t v) {
    static const char hex[] = "0123456789ABCDEF";
    *p++ = '0';
    *p++ = 'x';
    for (int sh = 28; sh >= 0; sh -= 4)
        *p++ = hex[(v >> sh) & 0x0Fu];
    *p = '\0';
    return p;
}

/* Format hundredths (e.g. 235 -> " 2.35", int_w = integer field width) */
static char *ap_fixed2(char *p, uint32_t v100, int int_w) {
    p = ap_u32_w(p, v100 / 100u, int_w);
    *p++ = '.';
    uint32_t frac = v100 % 100u;
    *p++ = (char)('0' + (frac / 10u));
    *p++ = (char)('0' + (frac % 10u));
    *p = '\0';
    return p;
}

/* Format tenths (e.g. 323 -> " 32.3", int_w = integer field width) */
static char *ap_fixed1(char *p, uint32_t v10, int int_w) {
    p = ap_u32_w(p, v10 / 10u, int_w);
    *p++ = '.';
    *p++ = (char)('0' + (v10 % 10u));
    *p = '\0';
    return p;
}

static char *ap_dims_pad(char *p, uint16_t w, uint16_t h, int width) {
    char tmp[16];
    char *t = ap_u32(tmp, w);
    t = ap_ch(t, 'x');
    ap_u32(t, h);
    return ap_pad_r(p, tmp, width);
}

static char *ap_sep(char *p, char ch) {
    for (int i = 0; i < 78; i++)
        *p++ = ch;
    *p++ = '\r';
    *p++ = '\n';
    *p = '\0';
    return p;
}

/* --- CPU Identification & TSC Calibration --- */
static void store_reg_chars(char *dst, uint32_t v) {
    dst[0] = (char)(v & 0xFFu);
    dst[1] = (char)((v >> 8) & 0xFFu);
    dst[2] = (char)((v >> 16) & 0xFFu);
    dst[3] = (char)((v >> 24) & 0xFFu);
}

static int str_starts(const char *s, const char *pfx) {
    while (*pfx) {
        if (*s++ != *pfx++)
            return 0;
    }
    return 1;
}

static const char *friendly_cpu_name(void) {
    if (g_cpu_brand[0])
        return g_cpu_brand;
    if (str_starts(g_cpu_vendor, "GenuineIntel")) {
        if (g_cpu_fam == 6u) {
            if (g_cpu_mod == 7u || g_cpu_mod == 8u || g_cpu_mod == 10u || g_cpu_mod == 11u)
                return "Pentium III";
            if (g_cpu_mod == 6u)
                return "Celeron";
            if (g_cpu_mod == 3u || g_cpu_mod == 5u)
                return "Pentium II";
            if (g_cpu_mod == 9u || g_cpu_mod == 13u)
                return "Pentium M";
            return "P6 Family";
        }
        if (g_cpu_fam == 5u)
            return (g_cpu_mod >= 4u) ? "Pentium MMX" : "Pentium";
        if (g_cpu_fam == 15u)
            return "Pentium 4";
    } else if (str_starts(g_cpu_vendor, "AuthenticAMD")) {
        if (g_cpu_fam == 5u)
            return (g_cpu_mod >= 8u) ? "AMD K6-2/III" : "AMD K5/K6";
        if (g_cpu_fam == 6u)
            return "AMD Athlon/Duron";
    }
    return g_cpu_vendor[0] ? g_cpu_vendor : "x86 CPU";
}

static void probe_cpu_info(void) {
    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    if (!cpu_cpuid(0u, &eax, &ebx, &ecx, &edx))
        return;

    store_reg_chars(&g_cpu_vendor[0], ebx);
    store_reg_chars(&g_cpu_vendor[4], edx);
    store_reg_chars(&g_cpu_vendor[8], ecx);
    g_cpu_vendor[12] = '\0';

    if (eax >= 1u) {
        uint32_t a1 = 0u, b1 = 0u, c1 = 0u, d1 = 0u;
        cpu_cpuid(1u, &a1, &b1, &c1, &d1);
        g_cpu_step = (uint8_t)(a1 & 0x0Fu);
        g_cpu_mod  = (uint8_t)((a1 >> 4) & 0x0Fu);
        g_cpu_fam  = (uint8_t)((a1 >> 8) & 0x0Fu);
        if (g_cpu_fam == 6u || g_cpu_fam == 15u)
            g_cpu_mod |= (uint8_t)(((a1 >> 16) & 0x0Fu) << 4);
        if (g_cpu_fam == 15u)
            g_cpu_fam = (uint8_t)(g_cpu_fam + ((a1 >> 20) & 0xFFu));
        g_has_tsc = (d1 & (1u << 4)) ? 1u : 0u;
    }

    uint32_t ext_max = 0u, eb = 0u, ec = 0u, ed = 0u;
    if (cpu_cpuid(0x80000000u, &ext_max, &eb, &ec, &ed) && ext_max >= 0x80000004u) {
        char raw[49];
        for (uint32_t i = 0u; i < 3u; i++) {
            uint32_t ra = 0u, rb = 0u, rc = 0u, rd = 0u;
            cpu_cpuid(0x80000002u + i, &ra, &rb, &rc, &rd);
            store_reg_chars(&raw[i * 16u + 0u],  ra);
            store_reg_chars(&raw[i * 16u + 4u],  rb);
            store_reg_chars(&raw[i * 16u + 8u],  rc);
            store_reg_chars(&raw[i * 16u + 12u], rd);
        }
        raw[48] = '\0';
        const char *s = raw;
        while (*s == ' ')
            s++;
        int o = 0;
        while (*s && o < 40) {
            if (s[0] == '(' && (s[1] == 'R' || s[1] == 'r') && s[2] == ')') {
                s += 3;
                continue;
            }
            if (s[0] == '(' && (s[1] == 'T' || s[1] == 't') &&
                (s[2] == 'M' || s[2] == 'm') && s[3] == ')') {
                s += 4;
                continue;
            }
            if (*s == ' ' && (o == 0 || g_cpu_brand[o - 1] == ' ')) {
                s++;
                continue;
            }
            g_cpu_brand[o++] = *s++;
        }
        while (o > 0 && g_cpu_brand[o - 1] == ' ')
            o--;
        g_cpu_brand[o] = '\0';
    }
}

static uint32_t get_bda_ticks(void) {
    return far_peek32(0x0040u, 0x006Cu);
}

static int wait_next_bda_tick(void) {
    uint32_t t0 = get_bda_ticks();
    for (uint32_t guard = 0u; guard < 50000000u; guard++) {
        if (get_bda_ticks() != t0)
            return 1;
    }
    return 0;
}

static int calibrate_tsc_khz(void) {
    /* Let one tick pass first so any pending screen write settles before timing */
    if (!wait_next_bda_tick())
        return 0;
    if (!wait_next_bda_tick())
        return 0;

    uint32_t lo0 = 0u, hi0 = 0u, lo1 = 0u, hi1 = 0u;
    rdtsc_read(&lo0, &hi0);
    /* Spin across 6 PIT/BDA ticks (~329.55 ms) without HLT */
    for (uint8_t t = 0u; t < 6u; t++) {
        if (!wait_next_bda_tick())
            return 0;
    }
    rdtsc_read(&lo1, &hi1);

    uint64_t t0 = ((uint64_t)hi0 << 32) | lo0;
    uint64_t t1 = ((uint64_t)hi1 << 32) | lo1;
    if (t1 <= t0)
        return 0;

    uint64_t dt = t1 - t0;
    /* 6 ticks = 6 * 65536 = 393,216 PIT clocks at 1,193,181.667 Hz */
    uint32_t khz = (uint32_t)div64_u32(dt * 1193182ULL + 196608000ULL, 393216000u);
    if (khz < 8000u)
        khz = 8000u;
    g_cycles_per_ms = khz;
    g_cpu_mhz = (khz + 500u) / 1000u;
    return 1;
}

/* --- S3S2SCAL JLM Control & State Helpers --- */
static void s3_set_cfg(uint8_t backend, uint8_t scaler_mask, uint8_t mmx_on, uint8_t mmx2_on) {
    struct S3ApiRegs r = { 0 };
    r.eax = 7u;
    r.ebx = s3_pack_cfg_ebx(backend, scaler_mask, mmx_on, mmx2_on, 0u);
    s3_call(&r);
}

static void s3_restore_initial_all(void) {
    if (!g_init_scaling)
        s3_cmd(2u, 0);
    struct S3ApiRegs r = { 0 };
    r.eax = 7u;
    r.ebx = s3_pack_cfg_ebx(s3_ext_cfg_backend_ex(g_init_ext_eax, g_init_ext_ebp),
                            (uint8_t)((g_init_ext_eax >> 2) & 0x1Fu),
                            (g_init_ext_eax & (1u << 7)) ? 1u : 0u,
                            (g_init_ext_eax & (1u << 8)) ? 1u : 0u, 0u);
    r.ebx = s3_pack_cfg_vsync70(r.ebx, (int8_t)g_init_vsync70);
    s3_call(&r);
    s3_cmd(g_init_lb1610 ? 3u : 4u, 0);
    if (g_init_scaling)
        s3_cmd(1u, 0);
}

static uint8_t query_front_buf_and_sb(uint8_t *out_sb) {
    struct S3ApiRegs r = { 0 };
    r.eax = 9u;
    r.ebx = 27u;
    s3_call(&r);
    if (out_sb)
        *out_sb = (uint8_t)((r.ecx >> 17) & 1u);
    return (uint8_t)((r.ecx >> 16) & 1u);
}

static void query_live_geom(uint16_t *out_src_w, uint16_t *out_src_h,
                            uint8_t *out_kind, uint8_t *out_simd,
                            uint16_t *out_view_w, uint16_t *out_view_h,
                            uint16_t *out_surf_w, uint16_t *out_surf_h) {
    struct S3ApiRegs d0 = { 0 };
    d0.eax = 9u;
    d0.ebx = 0u;
    s3_call(&d0);
    uint16_t sw = (uint16_t)(d0.ecx >> 16);
    uint16_t sh = (uint16_t)(d0.ecx & 0xFFFFu);

    struct S3ApiRegs ext = { 0 };
    ext.eax = 6u;
    s3_call(&ext);
    uint8_t kind = (uint8_t)((ext.eax >> 12) & 7u);
    uint8_t simd = (uint8_t)((ext.eax >> 16) & 3u);
    uint16_t vw  = (uint16_t)(ext.edi >> 16);
    uint16_t vh  = (uint16_t)(ext.edi & 0xFFFFu);

    uint16_t sfw = vw, sfh = vh;
    if (s3_backend_is_hw_overlay(g_act_backend)) {
        if ((kind == ACT_SCALER_BILINEAR || kind == ACT_SCALER_NN) && (sw > vw || sh > vh)) {
            sfw = vw;
            sfh = vh;
        } else {
            uint16_t k = 1u;
            if (kind == ACT_SCALER_SCALE2X) k = 2u;
            else if (kind == ACT_SCALER_SCALE3X) k = 3u;
            else if (kind == ACT_SCALER_SCALE4X) k = 4u;
            sfw = (uint16_t)(sw * k);
            sfh = (uint16_t)(sh * k);
        }
    }

    *out_src_w  = sw;
    *out_src_h  = sh;
    *out_kind   = kind;
    *out_simd   = simd;
    *out_view_w = vw;
    *out_view_h = vh;
    *out_surf_w = sfw;
    *out_surf_h = sfh;
}

static const char *scaler_label(uint8_t kind) {
    if (g_act_backend == BACKEND_SAVAGE_IX_S2) {
        switch (kind) {
        case ACT_SCALER_S2_DIRECT: return "S2-Direct";
        case ACT_SCALER_SCALE2X:   return "Scale2x+S2";
        case ACT_SCALER_SCALE3X:   return "Scale3x+S2";
        case ACT_SCALER_SCALE4X:   return "Scale4x+S2";
        default:                   break;
        }
    } else if (g_act_backend == BACKEND_CT_HIQV) {
        switch (kind) {
        case ACT_SCALER_CT_HIQV_DIRECT: return "HiQV-Direct";
        case ACT_SCALER_NN:             return "HiQV-NN";
        case ACT_SCALER_BILINEAR:       return "Bilin+HiQV";
        case ACT_SCALER_SCALE2X:        return "S2x+HiQV";
        case ACT_SCALER_SCALE3X:        return "S3x+HiQV";
        case ACT_SCALER_SCALE4X:        return "S4x+HiQV";
        default:                        break;
        }
    } else if (s3_backend_is_hw_overlay(g_act_backend)) {
        switch (kind) {
        case ACT_SCALER_HW_DIRECT: return "HW-Direct";
        case ACT_SCALER_SCALE2X:   return "S2x+HW";
        case ACT_SCALER_SCALE3X:   return "S3x+HW";
        case ACT_SCALER_SCALE4X:   return "S4x+HW";
        default:                   break;
        }
    }
    switch (kind) {
    case ACT_SCALER_S2_DIRECT:      return "S2-Direct";
    case ACT_SCALER_CT_HIQV_DIRECT: return "HiQV-Direct";
    case ACT_SCALER_NN:             return "NN";
    case ACT_SCALER_BILINEAR:       return "Bilinear";
    case ACT_SCALER_SCALE2X:        return "Scale2x";
    case ACT_SCALER_SCALE3X:        return "Scale3x";
    case ACT_SCALER_SCALE4X:        return "Scale4x";
    default:                        return "Unknown";
    }
}

/* --- Video Mode Entry & Realistic Procedural Workload --- */
static void outw_tbl(uint16_t port, const uint16_t *tbl, uint8_t n) {
    for (uint8_t i = 0u; i < n; i++)
        outw(port, tbl[i]);
}

static void park_text_cursor_offscreen(void) {
    int10_set_cursor_shape(0x2000u);
    int10_set_blink(0u);
    outw(0x3D4u, 0x3F0Eu);
    outw(0x3D4u, 0xFF0Fu);
}

static uint16_t vbe_call_bios(uint16_t ax, uint16_t bx, uint16_t cx, uint16_t dx, uint16_t di) {
    struct S3ApiRegs r = { 0 };
    uint16_t ds;
    __asm__ volatile("movw %%ds, %0" : "=r"(ds));
    r.eax = ax;
    r.ebx = bx;
    r.ecx = cx;
    r.edx = dx;
    r.edi = di;
    int10_call(&r, ds);
    return (uint16_t)(r.eax & 0xFFFFu);
}

static void vbe_set_bank(uint16_t bank) {
    if (bank != g_vbe_cur_bank) {
        vbe_call_bios(0x4F05u, 0u, 0u, (uint16_t)(bank * g_vbe_bank_mul), 0u);
        g_vbe_cur_bank = bank;
    }
}

static void vbe_memcpy_to(uint32_t lin_off, const void *src, uint16_t len) {
    const uint8_t *s = (const uint8_t *)src;
    while (len > 0u) {
        uint16_t bank  = (uint16_t)(lin_off >> 16);
        uint16_t off   = (uint16_t)(lin_off & 0xFFFFu);
        uint32_t room  = 65536u - (uint32_t)off;
        uint16_t chunk = (len <= room) ? len : (uint16_t)room;
        vbe_set_bank(bank);
        far_memcpy_to(0xA000u, off, s, chunk);
        s += chunk;
        lin_off += chunk;
        len = (uint16_t)(len - chunk);
    }
}

static int vbe_try_enter(uint16_t mode, uint16_t min_pitch) {
    if (!g_vbe_virt_ok)
        return 0;
    if (int10_vbe_query(0x4F01u, mode, g_vbe_info) != 0x004Fu)
        return 0;
    uint32_t phys = *(uint32_t *)&g_vbe_info[0x28];
    if (phys != g_vbe_xms_phys)
        return 0;
    uint16_t gran  = *(uint16_t *)&g_vbe_info[0x04];
    uint16_t pitch = *(uint16_t *)&g_vbe_info[0x10];
    g_vbe_bank_mul = (gran > 0u && gran <= 64u) ? (uint16_t)(64u / gran) : 1u;
    g_vbe_pitch    = (pitch >= min_pitch) ? pitch : min_pitch;
    g_vbe_cur_bank = 0xFFFFu;
    if (vbe_call_bios(0x4F02u, mode, 0u, 0u, 0u) != 0x004Fu)
        return 0;
    g_in_vbe_mode = 1u;
    return 1;
}

static int enter_bench_mode(uint8_t mode_id) {
    switch (mode_id) {
    case BM_160X100_13H: {
        int10_set_mode(0x13u);
        static const uint16_t crtc[] = {
            0x0E11u, 0x2701u, 0x4309u, 0x1413u, 0x8E11u
        };
        outw_tbl(0x3D4u, crtc, 5u);
        break;
    }
    case BM_256X256_Q: {
        int10_set_mode(0x13u);
        static const uint16_t crtc[] = {
            0x2C11u, 0x5F00u, 0x3F01u, 0x4002u, 0x8203u, 0x4E04u, 0x9A05u, 0x2406u,
            0xBA07u, 0x4109u, 0x0010u, 0x8411u, 0xFF12u, 0x2013u, 0xFF15u, 0x2016u
        };
        outb(0x3C2u, 0xE3u);
        outw_tbl(0x3D4u, crtc, 16u);
        break;
    }
    case BM_320X200_13H:
        int10_set_mode(0x13u);
        break;
    case BM_320X200_0DH:
        int10_set_mode(0x0Du);
        break;
    case BM_320X240_X: {
        int10_set_mode(0x13u);
        static const uint16_t crtc[] = {
            0x2C11u, 0x0D06u, 0x3E07u, 0x4109u, 0xEA10u, 0xAC11u,
            0xDF12u, 0x0014u, 0xE715u, 0x0616u, 0xE317u
        };
        outw(0x3C4u, 0x0604u);
        outb(0x3C2u, 0xE3u);
        outw_tbl(0x3D4u, crtc, 11u);
        outw(0x3C4u, 0x0F02u);
        break;
    }
    case BM_360X240_X: {
        int10_set_mode(0x13u);
        static const uint16_t crtc[] = {
            0x2C11u, 0x6B00u, 0x5901u, 0x5A02u, 0x8E03u, 0x5E04u, 0x8A05u, 0x0D06u, 0x3E07u,
            0x4109u, 0xEA10u, 0xAC11u, 0xDF12u, 0x2D13u, 0x0014u, 0xE715u, 0x0616u, 0xE317u
        };
        outw(0x3C4u, 0x0604u);
        outb(0x3C2u, 0xE7u);
        outw_tbl(0x3D4u, crtc, 18u);
        outw(0x3C4u, 0x0F02u);
        break;
    }
    case BM_640X400_T3:
        int10_set_scanlines(2u);
        int10_set_mode(0x03u);
        park_text_cursor_offscreen();
        break;
    case BM_640X480_12H:
        int10_set_mode(0x12u);
        break;
    case BM_640X480_VBE8:
        g_vbe_is_555 = 0u;
        return vbe_try_enter(0x0101u, 640u);
    case BM_640X480_VBE16:
        g_vbe_is_555 = 0u;
        if (vbe_try_enter(0x0111u, 1280u))
            return 1;
        g_vbe_is_555 = 1u;
        return vbe_try_enter(0x0110u, 1280u);
    default:
        int10_set_mode(0x12u);
        break;
    }
    g_in_vbe_mode = 0u;
    return 1;
}

/*
 * Synthesize a mixed-detail pixel value combining 16px flat blocks (~60% flat
 * neighborhoods) with diagonal edges, sprite-frame boxes, and smooth gradients
 * (~40% edge-active neighborhoods) so Scale2x/3x/4x exercise both flat-skip and
 * full 3x3 edge-interpolation paths realistically while adjacent rows always differ.
 */
static uint8_t synth_pixel8(uint16_t x, uint16_t y, uint8_t plane_bias) {
    uint16_t xr = (uint16_t)(x + plane_bias * 13u);
    uint8_t  zone = (uint8_t)((xr >> 4) & 3u);
    if (zone == 0u || zone == 2u) {
        /* Mostly flat 16x8 color tiles with 1px diagonal border accent */
        if (((xr + y) & 15u) == 0u)
            return (uint8_t)(0x28u + ((xr >> 3) & 0x1Fu) + (y & 7u));
        return (uint8_t)(0x10u + (((xr >> 4) * 5u + (y >> 3) * 3u + (y & 1u)) & 0x3Fu));
    }
    if (zone == 1u) {
        /* 2px stepped diagonal + shaded ramp */
        uint8_t diag = (uint8_t)(((xr + y * 2u) >> 1) & 0x1Fu);
        return (uint8_t)(0x40u + diag + ((y * 7u) & 3u));
    }
    /* Framed sprite-box motif */
    uint8_t bx = (uint8_t)(xr & 15u);
    uint8_t by = (uint8_t)(y & 15u);
    if (bx == 0u || bx == 15u || by == 0u || by == 15u || bx == by)
        return (uint8_t)(0x0Fu - (y & 3u));
    return (uint8_t)(0x60u + ((bx >> 1) + by * 2u));
}

static void prep_mode_tiles(uint8_t mode_id) {
    const struct ModeInfo *mi = &g_modes[mode_id];
    uint16_t w = mi->w;
    uint16_t h = mi->h;

    if (mi->mem_kind == MK_CHAIN4) {
        for (uint16_t r = 0u; r < 32u; r++) {
            uint8_t *dst = &g_tile_buf[r * w];
            for (uint16_t x = 0u; x < w; x++)
                dst[x] = synth_pixel8(x, r, (uint8_t)(r * 3u + 1u));
        }
        for (uint16_t y = 0u; y < h; y += 16u) {
            uint16_t rows = (y + 16u <= h) ? 16u : (uint16_t)(h - y);
            far_memcpy_to(0xA000u, (uint16_t)(y * w),
                          &g_tile_buf[((y >> 4) & 1u) * 16u * w], (uint16_t)(rows * w));
        }
        return;
    }

    if (mi->mem_kind == MK_MODEX) {
        uint16_t bpr = (uint16_t)(w >> 2);
        for (uint8_t p = 0u; p < 4u; p++) {
            outw(0x3C4u, (uint16_t)(0x0002u | ((uint16_t)(1u << p) << 8)));
            for (uint16_t r = 0u; r < 32u; r++) {
                uint8_t *dst = &g_tile_buf[r * bpr];
                for (uint16_t q = 0u; q < bpr; q++)
                    dst[q] = synth_pixel8((uint16_t)(q * 4u + p), r, (uint8_t)(p * 7u + r));
            }
            for (uint16_t y = 0u; y < h; y += 16u) {
                uint16_t rows = (y + 16u <= h) ? 16u : (uint16_t)(h - y);
                far_memcpy_to(0xA000u, (uint16_t)(y * bpr), &g_tile_buf[0], (uint16_t)(rows * bpr));
            }
        }
        /* Keep Plane-0 32-row sliding tile ready in g_tile_buf for fast per-frame updates */
        for (uint16_t r = 0u; r < 32u; r++) {
            uint8_t *dst = &g_tile_buf[r * bpr];
            for (uint16_t q = 0u; q < bpr; q++)
                dst[q] = (uint8_t)(synth_pixel8((uint16_t)(q * 4u), r, (uint8_t)(r * 5u + 3u)) ^ (uint8_t)(r * 9u + 1u));
        }
        outw(0x3C4u, 0x0102u);
        return;
    }

    if (mi->mem_kind == MK_PLANAR16) {
        uint16_t bpr = (uint16_t)(w >> 3);
        outw(0x3CEu, 0x0005u); /* Write Mode 0 */
        outw(0x3CEu, 0x0001u);
        outw(0x3CEu, 0x0003u);
        outw(0x3CEu, 0xFF08u);

        for (uint8_t p = 0u; p < 4u; p++) {
            outw(0x3C4u, (uint16_t)(0x0002u | ((uint16_t)(1u << p) << 8)));
            for (uint16_t r = 0u; r < 32u; r++) {
                uint8_t *dst = &g_tile_buf[r * bpr];
                for (uint16_t bx = 0u; bx < bpr; bx++) {
                    uint8_t bits = 0u;
                    for (uint8_t bit = 0u; bit < 8u; bit++) {
                        uint8_t c4 = synth_pixel8((uint16_t)(bx * 8u + bit), r, 0u) & 0x0Fu;
                        if ((c4 >> p) & 1u)
                            bits |= (uint8_t)(0x80u >> bit);
                    }
                    dst[bx] = (uint8_t)(bits ^ ((p == 0u) ? (uint8_t)(r * 13u + bx) : 0u));
                }
            }
            for (uint16_t y = 0u; y < h; y += 16u) {
                uint16_t rows = (y + 16u <= h) ? 16u : (uint16_t)(h - y);
                far_memcpy_to(0xA000u, (uint16_t)(y * bpr), &g_tile_buf[0], (uint16_t)(rows * bpr));
            }
        }
        /* Rebuild Plane-0 sliding tile with guaranteed distinct adjacent rows */
        for (uint16_t r = 0u; r < 32u; r++) {
            uint8_t *dst = &g_tile_buf[r * bpr];
            for (uint16_t bx = 0u; bx < bpr; bx++) {
                uint8_t base = ((bx & 3u) < 2u) ? (uint8_t)(0xF0u ^ (uint8_t)(r * 17u))
                                                : (uint8_t)((0xAAu >> (r & 1u)) ^ (uint8_t)(r * 29u + bx * 3u));
                dst[bx] = base;
            }
        }
        outw(0x3C4u, 0x0102u);
        return;
    }

    if (mi->mem_kind == MK_VBE8) {
        for (uint16_t r = 0u; r < 16u; r++) {
            uint8_t *dst = &g_tile_buf[r * 640u];
            for (uint16_t x = 0u; x < 640u; x++)
                dst[x] = synth_pixel8(x, r, (uint8_t)(r * 5u + 1u));
        }
        for (uint16_t y = 0u; y < h; y += 8u) {
            uint16_t rows = (y + 8u <= h) ? 8u : (uint16_t)(h - y);
            uint16_t src_r = ((y >> 3) & 1u) ? 8u : 0u;
            if (g_vbe_pitch == 640u) {
                vbe_memcpy_to((uint32_t)y * g_vbe_pitch, &g_tile_buf[src_r * 640u], (uint16_t)(rows * 640u));
            } else {
                for (uint16_t r = 0u; r < rows; r++)
                    vbe_memcpy_to((uint32_t)(y + r) * g_vbe_pitch, &g_tile_buf[(src_r + r) * 640u], 640u);
            }
        }
        return;
    }

    if (mi->mem_kind == MK_VBE16) {
        for (uint16_t r = 0u; r < 8u; r++) {
            uint16_t *dst16 = (uint16_t *)&g_tile_buf[r * 1280u];
            for (uint16_t x = 0u; x < 640u; x++) {
                uint8_t c = synth_pixel8(x, r, (uint8_t)(r * 7u + 3u));
                uint16_t r5 = (uint16_t)((c ^ (uint8_t)x) & 0x1Fu);
                uint16_t g6 = (uint16_t)((c + r * 9u) & 0x3Fu);
                uint16_t b5 = (uint16_t)(((c >> 2) ^ (uint8_t)(x >> 3)) & 0x1Fu);
                dst16[x] = g_vbe_is_555
                         ? (uint16_t)((r5 << 10) | ((g6 >> 1) << 5) | b5)
                         : (uint16_t)((r5 << 11) | (g6 << 5) | b5);
            }
        }
        for (uint16_t y = 0u; y < h; y += 4u) {
            uint16_t rows = (y + 4u <= h) ? 4u : (uint16_t)(h - y);
            uint16_t src_r = ((y >> 2) & 1u) ? 4u : 0u;
            if (g_vbe_pitch == 1280u) {
                vbe_memcpy_to((uint32_t)y * g_vbe_pitch, &g_tile_buf[src_r * 1280u], (uint16_t)(rows * 1280u));
            } else {
                for (uint16_t r = 0u; r < rows; r++)
                    vbe_memcpy_to((uint32_t)(y + r) * g_vbe_pitch, &g_tile_buf[(src_r + r) * 1280u], 1280u);
            }
        }
        return;
    }

    /* MK_TEXT03: 80x25 cells at 0xB800:0000 */
    for (uint8_t row = 0u; row < 25u; row++) {
        for (uint8_t col = 0u; col < 80u; col++) {
            uint8_t ch = ((col & 7u) < 2u) ? ' ' : (uint8_t)('!' + ((row * 7u + col * 3u) % 90u));
            uint8_t fg = (uint8_t)(1u + ((row + col) % 15u));
            uint8_t bg = (uint8_t)((row >> 2) & 7u);
            if (fg == bg)
                fg = 15u;
            g_text_row[col] = (uint16_t)ch | ((uint16_t)((bg << 4) | fg) << 8);
        }
        far_memcpy_to(0xB800u, (uint16_t)(row * 160u), g_text_row, 160u);
    }
}

static void update_mode_vram(uint8_t mode_id, uint8_t pct_dirty, uint16_t frame_idx) {
    if (pct_dirty == 0u)
        return;

    const struct ModeInfo *mi = &g_modes[mode_id];
    uint16_t w = mi->w;
    uint16_t h = mi->h;
    uint16_t shift = (uint16_t)((frame_idx + 1u) & 15u);

    if (mi->mem_kind == MK_TEXT03) {
        uint8_t r0 = (pct_dirty >= 100u) ? 0u : 10u;
        uint8_t r1 = (pct_dirty >= 100u) ? 25u : 15u; /* 5/25 = 20% (80 scanlines) */
        for (uint8_t row = r0; row < r1; row++) {
            uint8_t phase = (uint8_t)((frame_idx + row * 5u) % 89u);
            for (uint8_t col = 0u; col < 80u; col++) {
                uint8_t ch = ((col & 7u) < 2u) ? ' ' : (uint8_t)('!' + ((phase + col * 3u) % 90u));
                uint8_t fg = (uint8_t)(1u + ((row + col + frame_idx) % 15u));
                uint8_t bg = (uint8_t)((row >> 2) & 7u);
                if (fg == bg)
                    fg = 14u;
                g_text_row[col] = (uint16_t)ch | ((uint16_t)((bg << 4) | fg) << 8);
            }
            far_memcpy_to(0xB800u, (uint16_t)(row * 160u), g_text_row, 160u);
        }
        return;
    }

    uint16_t y0 = 0u;
    uint16_t yh = h;
    if (pct_dirty < 100u) {
        yh = (uint16_t)((h + 2u) / 5u); /* 20% of scanlines */
        y0 = (uint16_t)((h - yh) >> 1);
    }
    uint16_t y1 = (uint16_t)(y0 + yh);

    if (mi->mem_kind == MK_VBE8) {
        for (uint16_t y = y0; y < y1; y += 8u) {
            uint16_t rows = (y + 8u <= y1) ? 8u : (uint16_t)(y1 - y);
            uint16_t tile_r = (uint16_t)((frame_idx + (y >> 3)) & 7u);
            if (g_vbe_pitch == 640u) {
                vbe_memcpy_to((uint32_t)y * g_vbe_pitch, &g_tile_buf[tile_r * 640u], (uint16_t)(rows * 640u));
            } else {
                for (uint16_t r = 0u; r < rows; r++)
                    vbe_memcpy_to((uint32_t)(y + r) * g_vbe_pitch, &g_tile_buf[(tile_r + r) * 640u], 640u);
            }
        }
        return;
    }

    if (mi->mem_kind == MK_VBE16) {
        for (uint16_t y = y0; y < y1; y += 4u) {
            uint16_t rows = (y + 4u <= y1) ? 4u : (uint16_t)(y1 - y);
            uint16_t tile_r = (uint16_t)((frame_idx + (y >> 2)) & 3u);
            if (g_vbe_pitch == 1280u) {
                vbe_memcpy_to((uint32_t)y * g_vbe_pitch, &g_tile_buf[tile_r * 1280u], (uint16_t)(rows * 1280u));
            } else {
                for (uint16_t r = 0u; r < rows; r++)
                    vbe_memcpy_to((uint32_t)(y + r) * g_vbe_pitch, &g_tile_buf[(tile_r + r) * 1280u], 1280u);
            }
        }
        return;
    }

    uint16_t bpr = w;
    if (mi->mem_kind == MK_MODEX) {
        bpr = (uint16_t)(w >> 2);
        outw(0x3C4u, 0x0102u);
    } else if (mi->mem_kind == MK_PLANAR16) {
        bpr = (uint16_t)(w >> 3);
        outw(0x3C4u, 0x0102u);
    }

    for (uint16_t y = y0; y < y1; y += 16u) {
        uint16_t rows = (y + 16u <= y1) ? 16u : (uint16_t)(y1 - y);
        uint16_t tile_r = (uint16_t)((shift + ((y >> 4) * 3u)) & 15u);
        far_memcpy_to(0xA000u, (uint16_t)(y * bpr),
                      &g_tile_buf[tile_r * bpr], (uint16_t)(rows * bpr));
    }
}

/* --- Frame Timing & Statistics --- */
static void sort_u32(uint32_t *arr, uint16_t n) {
    for (uint16_t i = 1u; i < n; i++) {
        uint32_t key = arr[i];
        int j = (int)i - 1;
        while (j >= 0 && arr[j] > key) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

static void measure_workload(uint8_t mode_id, uint8_t pct_dirty, uint16_t nframes,
                             struct TimingStat *out) {
    prep_mode_tiles(mode_id);

    /* Warmup 0: full-screen sync; Warmup 1..2: steady-state dirty band so
       both ping-pong buffers converge (`other_buf_stale == 0`) before timing. */
    uint32_t base_cyc = 0xFFFFFFFFu;
    (void)measure_vblank_inb_tsc(0x3DAu, &base_cyc);
    for (uint8_t w = 1u; w < WARMUP_FRAMES; w++) {
        update_mode_vram(mode_id, pct_dirty, w);
        uint32_t b = 0xFFFFFFFFu;
        (void)measure_vblank_inb_tsc(0x3DAu, &b);
        if (b < g_min_trap_cyc)
            g_min_trap_cyc = b;
    }

    uint8_t all_flips_ok = 1u;
    uint16_t got = 0u;
    for (uint16_t f = 0u; f < nframes; f++) {
        update_mode_vram(mode_id, pct_dirty, (uint16_t)(WARMUP_FRAMES + f));
        uint8_t sb0 = 0u, sb1 = 0u;
        uint8_t fb0 = query_front_buf_and_sb(&sb0);
        uint32_t b = 0xFFFFFFFFu;
        uint32_t cyc = measure_vblank_inb_tsc(0x3DAu, &b);
        uint8_t fb1 = query_front_buf_and_sb(&sb1);
        if (b < g_min_trap_cyc)
            g_min_trap_cyc = b;
        if (cyc == 0xFFFFFFFFu) {
            all_flips_ok = 0u;
            break;
        }
        if (pct_dirty == 0u) {
            if (fb1 != fb0)
                all_flips_ok = 0u;
        } else if (!(sb0 | sb1)) {
            if (fb1 == fb0)
                all_flips_ok = 0u;
        }
        g_samples[got++] = cyc;
    }

    if (got == 0u) {
        out->med_cyc   = 0u;
        out->min_cyc   = 0u;
        out->max_cyc   = 0u;
        out->med_ms100 = 0u;
        out->min_ms100 = 0u;
        out->max_ms100 = 0u;
        out->med_us    = 0u;
        out->flips_ok  = 0u;
        return;
    }

    sort_u32(g_samples, got);
    uint32_t med = (got & 1u)
                 ? g_samples[got >> 1]
                 : (uint32_t)(((uint64_t)g_samples[(got >> 1) - 1u] + g_samples[got >> 1]) >> 1);
    uint32_t mn = g_samples[0];
    uint32_t mx = g_samples[got - 1u];

    out->med_cyc   = med;
    out->min_cyc   = mn;
    out->max_cyc   = mx;
    out->med_ms100 = cyc_to_ms100(med);
    out->min_ms100 = cyc_to_ms100(mn);
    out->max_ms100 = cyc_to_ms100(mx);
    out->med_us    = cyc_to_us(med);
    out->flips_ok  = all_flips_ok;
}

static void measure_refresh_rate(void) {
    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    park_text_cursor_offscreen();

    uint32_t b = 0xFFFFFFFFu;
    if (measure_vblank_inb_tsc(0x3DAu, &b) == 0xFFFFFFFFu)
        return;
    if (measure_vblank_inb_tsc(0x3DAu, &b) == 0xFFFFFFFFu)
        return;

    uint32_t lo0 = 0u, hi0 = 0u, lo1 = 0u, hi1 = 0u;
    rdtsc_read(&lo0, &hi0);
    for (uint8_t i = 0u; i < 12u; i++) {
        uint32_t bt = 0xFFFFFFFFu;
        if (measure_vblank_inb_tsc(0x3DAu, &bt) == 0xFFFFFFFFu)
            return;
        if (bt < g_min_trap_cyc)
            g_min_trap_cyc = bt;
    }
    rdtsc_read(&lo1, &hi1);

    uint64_t t0 = ((uint64_t)hi0 << 32) | lo0;
    uint64_t t1 = ((uint64_t)hi1 << 32) | lo1;
    if (t1 <= t0)
        return;

    uint64_t vb_cyc64 = div64_u32((t1 - t0) + 6ULL, 12u);
    if (vb_cyc64 == 0ULL || (vb_cyc64 >> 32) != 0ULL)
        return;
    uint32_t vb_cyc = (uint32_t)vb_cyc64;
    uint32_t hz10 = (uint32_t)div64_u32((uint64_t)g_cycles_per_ms * 10000ULL + (vb_cyc >> 1), vb_cyc);
    uint32_t ms100 = (uint32_t)div64_u32((uint64_t)vb_cyc * 100ULL + (g_cycles_per_ms >> 1), g_cycles_per_ms);
    if (hz10 >= 200u && hz10 <= 2400u && ms100 >= 400u) {
        g_refresh_hz_x10 = hz10;
        g_budget_ms_x100 = ms100;
        g_refresh_meas   = 1u;
    }
}

static int check_user_abort(void) {
    while (kbhit()) {
        uint16_t k = getch_bios();
        if ((k & 0xFFu) == KEY_ESC) {
            g_aborted = 1u;
            return 1;
        }
    }
    return 0;
}

static int already_have_row(uint8_t mode_id, uint8_t act_kind, uint16_t surf_w, uint16_t surf_h) {
    for (uint8_t i = 0u; i < g_row_cnt; i++) {
        if (g_rows[i].mode_id == mode_id &&
            g_rows[i].act_kind == act_kind &&
            g_rows[i].surf_w == surf_w &&
            g_rows[i].surf_h == surf_h)
            return 1;
    }
    return 0;
}

static void run_bench_spec(uint8_t mode_id, uint8_t scaler_mask) {
    if (g_row_cnt >= MAX_BENCH_ROWS || g_aborted)
        return;

    s3_set_cfg(g_act_backend, scaler_mask, g_cfg_mmx, g_cfg_mmx2);
    if (!enter_bench_mode(mode_id))
        return;

    uint16_t sw = 0u, sh = 0u, vw = 0u, vh = 0u, sfw = 0u, sfh = 0u;
    uint8_t kind = 0u, simd = 0u;
    query_live_geom(&sw, &sh, &kind, &simd, &vw, &vh, &sfw, &sfh);

    if (already_have_row(mode_id, kind, sfw, sfh))
        return;

    struct BenchRow *row = &g_rows[g_row_cnt];
    row->mode_id  = mode_id;
    row->act_kind = kind;
    row->eff_simd = simd;
    row->src_w    = sw;
    row->src_h    = sh;
    row->surf_w   = sfw;
    row->surf_h   = sfh;
    row->view_w   = vw;
    row->view_h   = vh;

    measure_workload(mode_id, 100u, g_frames_per_run, &row->full);
    measure_workload(mode_id, 20u,  g_frames_per_run, &row->part20);
    row->budget_pct10 = (g_budget_ms_x100 > 0u)
                      ? ((row->full.med_ms100 * 1000u + (g_budget_ms_x100 >> 1)) / g_budget_ms_x100)
                      : 0u;
    g_row_cnt++;
    (void)check_user_abort();
}

static void run_idle_checks(uint8_t scaler_mask) {
    static const uint8_t idle_modes[3] = { BM_320X200_13H, BM_640X400_T3, BM_640X480_12H };
    static const char * const tags[3]  = { "13h", "Txt3", "12h" };

    s3_set_cfg(g_act_backend, scaler_mask, g_cfg_mmx, g_cfg_mmx2);
    g_idle_cnt = 0u;
    for (uint8_t i = 0u; i < 3u && !g_aborted; i++) {
        if (!enter_bench_mode(idle_modes[i]))
            continue;
        g_idle[g_idle_cnt].mode_id   = idle_modes[i];
        g_idle[g_idle_cnt].short_tag = tags[i];
        measure_workload(idle_modes[i], 0u, g_frames_per_run, &g_idle[g_idle_cnt].idle);
        g_idle_cnt++;
        (void)check_user_abort();
    }
}

static void run_simd_sweep(void) {
    struct SimdSpec {
        uint8_t mode_id;
        uint8_t scaler_mask;
    };
    static const struct SimdSpec cpu_specs[5] = {
        { BM_160X100_13H, SCALER_BITS_SCALENX | SCALER_BIT_BILINEAR | SCALER_BIT_NN },
        { BM_320X200_13H, SCALER_BIT_SCALE2X  | SCALER_BIT_BILINEAR | SCALER_BIT_NN },
        { BM_320X200_13H, SCALER_BITS_SCALENX | SCALER_BIT_BILINEAR | SCALER_BIT_NN },
        { BM_640X480_12H, SCALER_BIT_BILINEAR | SCALER_BIT_NN },
        { BM_640X480_12H, SCALER_BIT_NN }
    };
    static const struct SimdSpec s2_specs[3] = {
        { BM_160X100_13H, SCALER_BITS_SCALENX | SCALER_BIT_BILINEAR | SCALER_BIT_NN },
        { BM_256X256_Q,   SCALER_BITS_SCALENX | SCALER_BIT_BILINEAR | SCALER_BIT_NN },
        { BM_320X200_13H, SCALER_BITS_SCALENX | SCALER_BIT_BILINEAR | SCALER_BIT_NN }
    };

    uint8_t is_ov = s3_backend_is_hw_overlay(g_act_backend);
    const struct SimdSpec *specs = is_ov ? s2_specs : cpu_specs;
    uint8_t nspecs = is_ov ? 3u : 5u;

    g_simd_cnt = 0u;
    for (uint8_t s = 0u; s < nspecs && g_simd_cnt < MAX_SIMD_ROWS && !g_aborted; s++) {
        struct SimdCmpRow *sr = &g_simd_rows[g_simd_cnt];
        sr->mode_id     = specs[s].mode_id;
        sr->scaler_mask = specs[s].scaler_mask;
        sr->act_kind    = 0xFFu;
        sr->surf_w      = 0u;
        sr->surf_h      = 0u;
        for (int t = 0; t < 3; t++) {
            sr->has_tier[t] = 0u;
            sr->ms100[t]    = 0u;
            sr->flips_ok[t] = 0u;
        }

        for (int tier = 2; tier >= 0 && !g_aborted; tier--) {
            if (tier == 2 && !(g_hw_mmx && g_hw_mmx2))
                continue;
            if (tier == 1 && !g_hw_mmx)
                continue;
            uint8_t m1 = (tier >= 1) ? 1u : 0u;
            uint8_t m2 = (tier >= 2) ? 1u : 0u;
            s3_set_cfg(g_act_backend, sr->scaler_mask, m1, m2);
            if (!enter_bench_mode(sr->mode_id))
                break;

            uint16_t sw = 0u, sh = 0u, vw = 0u, vh = 0u, sfw = 0u, sfh = 0u;
            uint8_t kind = 0u, eff = 0u;
            query_live_geom(&sw, &sh, &kind, &eff, &vw, &vh, &sfw, &sfh);
            if (s3_scaler_is_hw_direct(kind) || (is_ov && kind == ACT_SCALER_NN)) {
                sr->act_kind = kind;
                break;
            }
            sr->act_kind = kind;
            sr->surf_w   = sfw;
            sr->surf_h   = sfh;

            /* Reuse already-measured 100% dirty result when effective tier matches main run */
            int reused = 0;
            for (uint8_t r = 0u; r < g_row_cnt; r++) {
                if (g_rows[r].eff_simd == (uint8_t)tier &&
                    g_rows[r].mode_id == sr->mode_id &&
                    g_rows[r].act_kind == kind &&
                    g_rows[r].surf_w == sfw &&
                    g_rows[r].surf_h == sfh) {
                    sr->has_tier[tier] = 1u;
                    sr->ms100[tier]    = g_rows[r].full.med_ms100;
                    sr->flips_ok[tier] = g_rows[r].full.flips_ok;
                    reused = 1;
                    break;
                }
            }
            if (!reused) {
                struct TimingStat st;
                measure_workload(sr->mode_id, 100u, g_frames_per_run, &st);
                sr->has_tier[tier] = 1u;
                sr->ms100[tier]    = st.med_ms100;
                sr->flips_ok[tier] = st.flips_ok;
            }
            (void)check_user_abort();
        }

        if ((!sr->has_tier[0] && !sr->has_tier[1] && !sr->has_tier[2]) ||
            sr->act_kind == 0xFFu || s3_scaler_is_hw_direct(sr->act_kind) ||
            (is_ov && sr->act_kind == ACT_SCALER_NN))
            continue;
        int dup = 0;
        for (uint8_t prev = 0u; prev < g_simd_cnt; prev++) {
            if (g_simd_rows[prev].mode_id == sr->mode_id &&
                g_simd_rows[prev].act_kind == sr->act_kind &&
                g_simd_rows[prev].surf_w == sr->surf_w)
                dup = 1;
        }
        if (!dup)
            g_simd_cnt++;
    }
}

static void run_benchmark_suite(void) {
    uint8_t m_s2dir = SCALER_BIT_BILINEAR | SCALER_BIT_NN;
    uint8_t m_snx   = SCALER_BITS_SCALENX | SCALER_BIT_BILINEAR | SCALER_BIT_NN;
    uint8_t m_s2x   = SCALER_BIT_SCALE2X  | SCALER_BIT_BILINEAR | SCALER_BIT_NN;
    uint8_t m_bil   = SCALER_BIT_BILINEAR | SCALER_BIT_NN;
    uint8_t m_nn    = SCALER_BIT_NN;

    if (g_cur_cfg_only) {
        static const uint8_t cur_modes[BM_COUNT] = {
            BM_160X100_13H, BM_256X256_Q, BM_320X200_13H, BM_320X200_0DH,
            BM_320X240_X,   BM_360X240_X, BM_640X400_T3,  BM_640X480_12H,
            BM_640X480_VBE8, BM_640X480_VBE16
        };
        for (uint8_t i = 0u; i < BM_COUNT && !g_aborted; i++) {
            if (i == 0u && (g_init_sc_mask & SCALER_BITS_SCALENX) == 0u)
                continue;
            run_bench_spec(cur_modes[i], g_init_sc_mask);
        }
        run_idle_checks(g_init_sc_mask);
    } else if (g_act_backend == BACKEND_SAVAGE_IX_S2) {
        struct BenchSpec s2_plan[14] = {
            { BM_320X200_13H,   m_s2dir },
            { BM_320X200_0DH,   m_s2dir },
            { BM_256X256_Q,     m_s2dir },
            { BM_320X240_X,     m_s2dir },
            { BM_360X240_X,     m_s2dir },
            { BM_640X400_T3,    m_s2dir },
            { BM_640X480_12H,   m_s2dir },
            { BM_640X480_VBE8,  m_s2dir },
            { BM_640X480_VBE16, m_s2dir },
            { BM_160X100_13H,   m_snx   },
            { BM_256X256_Q,     m_snx   },
            { BM_320X200_13H,   m_snx   },
            { BM_320X240_X,     m_snx   },
            { BM_360X240_X,     m_snx   }
        };
        for (uint8_t i = 0u; i < 14u && !g_aborted; i++)
            run_bench_spec(s2_plan[i].mode_id, s2_plan[i].scaler_mask);
        run_idle_checks(m_s2dir);
    } else if (s3_backend_is_hw_overlay(g_act_backend)) {
        struct BenchSpec ct_plan[16] = {
            { BM_320X200_13H,   m_s2dir },
            { BM_320X200_0DH,   m_s2dir },
            { BM_256X256_Q,     m_s2dir },
            { BM_320X240_X,     m_s2dir },
            { BM_360X240_X,     m_s2dir },
            { BM_640X400_T3,    m_s2dir },
            { BM_640X480_12H,   m_s2dir },
            { BM_640X480_VBE8,  m_s2dir },
            { BM_640X480_VBE16, m_s2dir },
            { BM_320X200_13H,   m_nn    },
            { BM_640X400_T3,    m_nn    },
            { BM_160X100_13H,   m_snx   },
            { BM_256X256_Q,     m_snx   },
            { BM_320X200_13H,   m_snx   },
            { BM_320X240_X,     m_snx   },
            { BM_360X240_X,     m_snx   }
        };
        for (uint8_t i = 0u; i < 16u && !g_aborted; i++)
            run_bench_spec(ct_plan[i].mode_id, ct_plan[i].scaler_mask);
        run_idle_checks(m_s2dir);
    } else {
        /* BACKEND_CPU: ScaleNx -> Bilinear -> NN */
        run_bench_spec(BM_160X100_13H, m_snx);
        run_bench_spec(BM_320X200_13H, m_s2x);
        run_bench_spec(BM_320X200_13H, m_snx);
        run_bench_spec(BM_320X240_X,   m_snx);
        run_bench_spec(BM_360X240_X,   m_snx);
        if (g_panel_w >= 1280u && g_panel_h >= 800u)
            run_bench_spec(BM_640X400_T3, m_snx);
        if (g_panel_w >= 1280u && g_panel_h >= 960u) {
            run_bench_spec(BM_640X480_12H,   m_snx);
            run_bench_spec(BM_640X480_VBE8,  m_snx);
            run_bench_spec(BM_640X480_VBE16, m_snx);
        }

        run_bench_spec(BM_320X200_13H,   m_bil);
        run_bench_spec(BM_320X200_0DH,   m_bil);
        run_bench_spec(BM_320X240_X,     m_bil);
        run_bench_spec(BM_640X400_T3,    m_bil);
        run_bench_spec(BM_640X480_12H,   m_bil);
        run_bench_spec(BM_640X480_VBE8,  m_bil);
        run_bench_spec(BM_640X480_VBE16, m_bil);

        run_bench_spec(BM_320X200_13H,   m_nn);
        run_bench_spec(BM_640X400_T3,    m_nn);
        run_bench_spec(BM_640X480_12H,   m_nn);
        run_bench_spec(BM_640X480_VBE8,  m_nn);
        run_bench_spec(BM_640X480_VBE16, m_nn);

        run_idle_checks(m_bil);
    }

    if (g_simd_sweep && !g_aborted)
        run_simd_sweep();
}

/* --- Report Formatters (<= 78 chars/line; short report <= 22 lines for 80x25) --- */

static void compute_summary_stats(uint8_t *out_within, uint8_t *out_flips_ok,
                                  uint32_t *out_min100, uint32_t *out_max100) {
    uint8_t within = 0u, flips = 1u;
    uint32_t mn = 0xFFFFFFFFu, mx = 0u;
    for (uint8_t i = 0u; i < g_row_cnt; i++) {
        uint32_t ms = g_rows[i].full.med_ms100;
        if (ms <= g_budget_ms_x100)
            within++;
        if (!g_rows[i].full.flips_ok || !g_rows[i].part20.flips_ok)
            flips = 0u;
        if (ms < mn) mn = ms;
        if (ms > mx) mx = ms;
    }
    for (uint8_t i = 0u; i < g_idle_cnt; i++) {
        if (!g_idle[i].idle.flips_ok)
            flips = 0u;
    }
    if (mn == 0xFFFFFFFFu)
        mn = 0u;
    *out_within   = within;
    *out_flips_ok = flips;
    *out_min100   = mn;
    *out_max100   = mx;
}

static char *ap_hw_simd_pair(char *p) {
    if (g_hw_mmx && g_hw_mmx2) return ap_str(p, "MMX+MMX2");
    if (g_hw_mmx)              return ap_str(p, "MMX");
    return ap_str(p, "None");
}

static uint16_t format_short_report(char *buf, int file_saved_ok) {
    char *p = buf;

    /* Line 1: Backend, VBE mode, LFB caching, refresh & frame budget (<= 78 chars) */
    p = ap_str(p, "S3S2MARK: ");
    p = ap_str(p, s3_backend_name(g_act_backend));
    p = ap_str(p, " | VBE 0x");
    p = ap_hex16(p, g_vbe_mode);
    p = ap_ch(p, ' ');
    p = ap_u32(p, g_panel_w);
    p = ap_ch(p, 'x');
    p = ap_u32(p, g_panel_h);
    p = ap_ch(p, 'x');
    p = ap_u32(p, g_vbe_bpp);
    p = ap_ch(p, ' ');
    p = ap_str(p, g_wc_on ? "WC" : "WT");
    p = ap_str(p, " | ");
    p = ap_fixed1(p, g_refresh_hz_x10, 2);
    p = ap_str(p, " Hz (");
    p = ap_fixed2(p, g_budget_ms_x100, 1);
    p = ap_str(p, " ms)\r\n");

    /* Line 2: CPU, MHz, SIMD, LB1610, frames */
    p = ap_str(p, "CPU: ");
    p = ap_str_max(p, friendly_cpu_name(), 22);
    p = ap_str(p, " ~");
    p = ap_u32(p, g_cpu_mhz);
    p = ap_str(p, " MHz | SIMD: ");
    p = ap_str(p, s3_simd_level_name(g_eff_simd));
    p = ap_str(p, " | LB1610: ");
    p = ap_str(p, g_init_lb1610 ? "ON" : "OFF");
    p = ap_str(p, " | N=");
    p = ap_u32(p, g_frames_per_run);
    p = ap_str(p, "\r\n");

    /* Lines 3..4: Header + separator */
    p = ap_str(p, "Mode          Active Scaler  Surface     100% Dirty   20% Dirty    Budget\r\n");
    p = ap_sep(p, '-');

    /* Cap screen rows to 15 (14 when /S adds a SIMD line) so stdout <= 22 lines */
    uint8_t max_vis = (g_simd_cnt > 0u) ? 14u : 15u;
    uint8_t shown = 0u;
    for (uint8_t i = 0u; i < g_row_cnt && shown < max_vis; i++, shown++) {
        const struct BenchRow *r = &g_rows[i];
        p = ap_pad_r(p, g_modes[r->mode_id].label, 14);
        p = ap_pad_r(p, scaler_label(r->act_kind), 15);
        p = ap_dims_pad(p, r->surf_w, r->surf_h, 12);
        p = ap_fixed2(p, r->full.med_ms100, 3);
        p = ap_str(p, " ms    ");
        p = ap_fixed2(p, r->part20.med_ms100, 3);
        p = ap_str(p, " ms   ");
        p = ap_fixed1(p, r->budget_pct10, 4);
        p = ap_ch(p, '%');
        if (r->full.med_ms100 > g_budget_ms_x100)
            p = ap_ch(p, '!');
        p = ap_str(p, "\r\n");
    }

    p = ap_sep(p, '-');

    uint8_t within = 0u, flips_ok = 1u;
    uint32_t mn100 = 0u, mx100 = 0u;
    compute_summary_stats(&within, &flips_ok, &mn100, &mx100);

    /* Idle + budget summary line */
    p = ap_str(p, "Idle 0%:");
    for (uint8_t i = 0u; i < g_idle_cnt; i++) {
        p = ap_ch(p, ' ');
        p = ap_str(p, g_idle[i].short_tag);
        p = ap_ch(p, '=');
        p = ap_u32(p, g_idle[i].idle.med_us);
        p = ap_str(p, "us");
    }
    p = ap_str(p, " | ");
    p = ap_u32(p, within);
    p = ap_ch(p, '/');
    p = ap_u32(p, g_row_cnt);
    p = ap_str(p, " <= budget (");
    p = ap_str(p, flips_ok ? "flips OK" : "FLIP ERR");
    if (g_aborted)
        p = ap_str(p, ", ESC");
    p = ap_str(p, ")\r\n");

    /* Optional 1-line compact SIMD digest when /S is passed */
    if (g_simd_cnt > 0u) {
        p = ap_str(p, "SIMD (MMX2/MMX/Scl):");
        for (uint8_t i = 0u; i < g_simd_cnt && i < 3u; i++) {
            const struct SimdCmpRow *sr = &g_simd_rows[i];
            p = ap_ch(p, ' ');
            if (sr->act_kind == ACT_SCALER_SCALE4X)      p = ap_str(p, "S4x=");
            else if (sr->act_kind == ACT_SCALER_SCALE3X) p = ap_str(p, "S3x=");
            else if (sr->act_kind == ACT_SCALER_SCALE2X) p = ap_str(p, "S2x=");
            else if (sr->act_kind == ACT_SCALER_BILINEAR)p = ap_str(p, "Bil=");
            else                                         p = ap_str(p, "NN=");
            for (int t = 2; t >= 0; t--) {
                if (sr->has_tier[t])
                    p = ap_fixed1(p, (sr->ms100[t] + 5u) / 10u, 1);
                else
                    p = ap_str(p, "-");
                if (t > 0)
                    p = ap_ch(p, '/');
            }
        }
        p = ap_str(p, " ms\r\n");
    }

    /* Footer line: file save status or tip */
    if (g_out_file[0]) {
        if (file_saved_ok) {
            p = ap_str(p, "Full report saved to ");
            p = ap_str_max(p, g_out_file, 54);
            p = ap_str(p, "\r\n");
        } else {
            p = ap_str(p, "ERROR: Failed to write report file ");
            p = ap_str_max(p, g_out_file, 40);
            p = ap_str(p, "\r\n");
        }
    } else if (g_row_cnt > max_vis) {
        p = ap_str(p, "Shown ");
        p = ap_u32(p, shown);
        p = ap_ch(p, '/');
        p = ap_u32(p, g_row_cnt);
        p = ap_str(p, " modes. Use S3S2MARK /V or /O:BENCH.TXT to view all rows.\r\n");
    } else {
        p = ap_str(p, "Tip: S3S2MARK /O:BENCH.TXT saves full min/max, idle & SIMD report.\r\n");
    }

    return (uint16_t)(p - buf);
}

static uint16_t format_full_report(char *buf) {
    char *p = buf;

    p = ap_sep(p, '=');
    p = ap_str(p, "S3S2MARK v" S3_VER_STR " - S3S2SCAL BACKEND PERFORMANCE BENCHMARK REPORT\r\n");
    p = ap_sep(p, '=');

    p = ap_str(p, "Version      : CLI v" S3_VER_STR ", DLL ");
    {
        struct S3ApiRegs ver = { 0 };
        ver.eax = 0x0Au;
        s3_call(&ver);
        if ((ver.eax & 0xFFFF0000u) == S3_VER_API_MAGIC) {
            char dll_ver[17];
            s3_ver_unpack_str(ver.ecx, ver.edx, ver.esi, ver.edi, dll_ver);
            p = ap_ch(p, 'v');
            p = ap_str(p, dll_ver);
        } else {
            p = ap_str(p, "unknown");
        }
    }
    p = ap_str(p, "\r\n");

    p = ap_str(p, "CPU          : ");
    p = ap_str_max(p, friendly_cpu_name(), 32);
    p = ap_str(p, " (Fam ");
    p = ap_u32(p, g_cpu_fam);
    p = ap_str(p, " Mod ");
    p = ap_u32(p, g_cpu_mod);
    p = ap_str(p, " Step ");
    p = ap_u32(p, g_cpu_step);
    p = ap_str(p, ") ~");
    p = ap_u32(p, g_cpu_mhz);
    p = ap_str(p, " MHz\r\n");

    p = ap_str(p, "Backend      : ");
    if (g_act_backend == BACKEND_SAVAGE_IX_S2) {
        p = ap_str(p, "savage_ix_s2 (S3 Secondary Stream)");
    } else if (g_act_backend == BACKEND_CT_HIQV) {
        p = ap_str(p, "ct_hiqv (C&T HiQV Overlay)");
    } else if (g_act_backend == BACKEND_CPU) {
        p = ap_str(p, "cpu (Software Primary LFB)");
    } else {
        p = ap_str(p, s3_backend_name(g_act_backend));
        p = ap_str(p, " (Hardware Overlay)");
    }
    if (g_bar0 != 0u || s3_backend_is_hw_overlay(g_act_backend)) {
        p = ap_str(p, ", BAR0=");
        p = ap_hex32(p, g_bar0);
    }
    p = ap_str(p, "\r\n");

    p = ap_str(p, "Display VBE  : 0x");
    p = ap_hex16(p, g_vbe_mode);
    p = ap_ch(p, ' ');
    p = ap_u32(p, g_panel_w);
    p = ap_ch(p, 'x');
    p = ap_u32(p, g_panel_h);
    p = ap_ch(p, 'x');
    p = ap_u32(p, g_vbe_bpp);
    p = ap_str(p, ", LFB=");
    p = ap_str(p, g_wc_on ? "WC " : "WT ");
    p = ap_hex32(p, g_lfb_phys);
    p = ap_str(p, ", Max=");
    p = ap_u32(p, g_max_w);
    p = ap_ch(p, 'x');
    p = ap_u32(p, g_max_h);
    if (g_max_ovrd)
        p = ap_str(p, " (Bound)\r\n");
    else if (g_s3_fp)
        p = ap_str(p, " (S3 FP)\r\n");
    else if (g_ct_fp)
        p = ap_str(p, " (CT_HIQV FP)\r\n");
    else
        p = ap_str(p, g_hw_fp ? " (HW FP)\r\n" : " (Bound)\r\n");

    p = ap_str(p, "Configuration: LB1610=");
    p = ap_str(p, g_init_lb1610 ? "ON" : "OFF");
    p = ap_str(p, ", SIMD=");
    p = ap_str(p, s3_simd_level_name(g_eff_simd));
    p = ap_str(p, " (HW=");
    p = ap_hw_simd_pair(p);
    p = ap_str(p, "), PTE P_DIRTY=");
    p = ap_str(p, g_pte_ok ? "ON\r\n" : "OFF\r\n");

    uint32_t trap_us = (g_min_trap_cyc != 0xFFFFFFFFu) ? cyc_to_us(g_min_trap_cyc) : 0u;
    p = ap_str(p, "Timing Sync  : ");
    p = ap_fixed1(p, g_refresh_hz_x10, 2);
    p = ap_str(p, g_refresh_meas ? " Hz VBlank (" : " Hz assumed (");
    p = ap_fixed2(p, g_budget_ms_x100, 1);
    p = ap_str(p, " ms), N=");
    p = ap_u32(p, g_frames_per_run);
    p = ap_str(p, ", 0x3DA trap=");
    p = ap_u32(p, trap_us);
    p = ap_str(p, " us\r\n");

    p = ap_sep(p, '-');
    /* 13 + 12 + 10 + 23 + 11 + 9 = 78 chars */
    p = ap_str(p, "Mode         Scaler      Surface   100% Med (Min..Max)     20% Med    Budget\r\n");
    p = ap_sep(p, '-');

    for (uint8_t i = 0u; i < g_row_cnt; i++) {
        const struct BenchRow *r = &g_rows[i];
        p = ap_pad_r(p, g_modes[r->mode_id].label, 13);
        p = ap_pad_r(p, scaler_label(r->act_kind), 12);
        p = ap_dims_pad(p, r->surf_w, r->surf_h, 10);
        p = ap_fixed2(p, r->full.med_ms100, 2);
        p = ap_str(p, " (");
        p = ap_fixed2(p, r->full.min_ms100, 2);
        p = ap_str(p, "..");
        p = ap_fixed2(p, r->full.max_ms100, 2);
        p = ap_str(p, ") ms  ");
        p = ap_fixed2(p, r->part20.med_ms100, 2);
        p = ap_str(p, " ms  ");
        p = ap_fixed1(p, r->budget_pct10, 4);
        p = ap_ch(p, '%');
        p = ap_ch(p, (r->full.med_ms100 > g_budget_ms_x100) ? '!' : ' ');
        p = ap_str(p, "\r\n");
    }

    p = ap_sep(p, '-');
    p = ap_str(p, "Idle Skip (0% Dirty, V86 PTE P_DIRTY / Planar Gate):\r\n");
    for (uint8_t i = 0u; i < g_idle_cnt; i++) {
        const struct IdleCheck *ic = &g_idle[i];
        p = ap_str(p, "  ");
        p = ap_pad_r(p, g_modes[ic->mode_id].label, 14);
        p = ap_str(p, ": ");
        p = ap_u32_w(p, ic->idle.med_us, 4);
        p = ap_str(p, " us (");
        p = ap_fixed2(p, ic->idle.med_ms100, 2);
        p = ap_str(p, " ms, min=");
        p = ap_u32(p, cyc_to_us(ic->idle.min_cyc));
        p = ap_str(p, " us, max=");
        p = ap_u32(p, cyc_to_us(ic->idle.max_cyc));
        p = ap_str(p, " us)  ");
        p = ap_str(p, ic->idle.flips_ok ? "[SKIP VERIFIED]\r\n" : "[UNEXPECTED FLIP]\r\n");
    }

    if (g_simd_cnt > 0u) {
        p = ap_sep(p, '-');
        p = ap_str(p, "SIMD Tier Comparison (100% Dirty, median ms):\r\n");
        p = ap_str(p, "Mode          Scaler        Surface      MMX2         MMX          Scalar\r\n");
        p = ap_sep(p, '-');
        for (uint8_t i = 0u; i < g_simd_cnt; i++) {
            const struct SimdCmpRow *sr = &g_simd_rows[i];
            p = ap_pad_r(p, g_modes[sr->mode_id].label, 14);
            p = ap_pad_r(p, scaler_label(sr->act_kind), 14);
            p = ap_dims_pad(p, sr->surf_w, sr->surf_h, 13);
            for (int t = 2; t >= 0; t--) {
                if (sr->has_tier[t]) {
                    p = ap_fixed2(p, sr->ms100[t], 3);
                    p = ap_str(p, " ms");
                } else {
                    p = ap_str(p, "   N/A   ");
                }
                if (t > 0)
                    p = ap_str(p, "    ");
            }
            p = ap_str(p, "\r\n");
        }
    }

    uint8_t within = 0u, flips_ok = 1u;
    uint32_t mn100 = 0u, mx100 = 0u;
    compute_summary_stats(&within, &flips_ok, &mn100, &mx100);

    p = ap_sep(p, '-');
    p = ap_str(p, "SUMMARY: ");
    p = ap_u32(p, within);
    p = ap_ch(p, '/');
    p = ap_u32(p, g_row_cnt);
    p = ap_str(p, " modes within ");
    p = ap_fixed2(p, g_budget_ms_x100, 1);
    p = ap_str(p, " ms budget (100% range ");
    p = ap_fixed2(p, mn100, 1);
    p = ap_str(p, "..");
    p = ap_fixed2(p, mx100, 1);
    p = ap_str(p, " ms)\r\n");

    p = ap_str(p, "AUDIT  : ");
    p = ap_str(p, flips_ok ? "All dirty frame flips & idle skips verified via Ring-0 front_buf"
                           : "WARNING: Frame flip / idle gate mismatch detected");
    if (g_aborted)
        p = ap_str(p, " [ABORTED]");
    p = ap_str(p, "\r\n");
    p = ap_sep(p, '=');
    return (uint16_t)(p - buf);
}

/* --- Command-Line Parsing --- */
static char up_ch(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static void print_usage(void) {
    static const char msg[] =
        "S3S2MARK.COM v" S3_VER_STR " - S3S2SCAL Backend Performance Benchmark\r\n"
        "Usage: S3S2MARK [/C] [/S] [/V] [/F:N] [/O:file] [/?]\r\n"
        "  (default) Benchmark current backend across representative modes; print\r\n"
        "            an 80x25 screen-fitting summary to stdout\r\n"
        "  /O:file   Write full detailed report (min/max, us idle, SIMD) to file\r\n"
        "  /C        Benchmark only the currently enabled scaler configuration\r\n"
        "  /S        Also sweep hardware SIMD tiers (MMX2 / MMX / Scalar)\r\n"
        "  /V        Print full detailed report to stdout instead of summary\r\n"
        "  /F:N      Measured frames per workload (4..120, default 16)\r\n"
        "  /?        Show this help\r\n";
    dos_write(msg, (uint16_t)(sizeof(msg) - 1u));
}

static int parse_cmdline(void) {
    uint8_t len = g_psp_cmd[0];
    if (len > 127u)
        len = 127u;
    const char *cmd = (const char *)&g_psp_cmd[1];

    uint8_t i = 0u;
    while (i < len) {
        while (i < len && (uint8_t)cmd[i] <= ' ')
            i++;
        if (i >= len)
            break;

        if (cmd[i] == '/' || cmd[i] == '-') {
            i++;
            if (i >= len) {
                print_usage();
                return -1;
            }
            char opt = up_ch(cmd[i]);
            if (opt == '?' || opt == 'H' ||
                (opt == '-' && i + 1u < len && up_ch(cmd[i + 1u]) == 'H')) {
                print_usage();
                return 1;
            }
            if (opt == 'C' && (i + 1u >= len || (uint8_t)cmd[i + 1u] <= ' ' || cmd[i + 1u] == '/')) {
                g_cur_cfg_only = 1u;
                i++;
                continue;
            }
            if (opt == 'S' && (i + 1u >= len || (uint8_t)cmd[i + 1u] <= ' ' || cmd[i + 1u] == '/')) {
                g_simd_sweep = 1u;
                i++;
                continue;
            }
            if (opt == 'V' && (i + 1u >= len || (uint8_t)cmd[i + 1u] <= ' ' || cmd[i + 1u] == '/')) {
                g_verbose_stdout = 1u;
                i++;
                continue;
            }
            if (opt == 'F') {
                i++;
                if (i >= len || (cmd[i] != ':' && cmd[i] != '=')) {
                    print_usage();
                    return -1;
                }
                i++;
                uint32_t v = 0u;
                uint8_t digits = 0u;
                while (i < len && (uint8_t)cmd[i] > ' ' && cmd[i] != '/') {
                    if (cmd[i] < '0' || cmd[i] > '9') {
                        print_usage();
                        return -1;
                    }
                    v = v * 10u + (uint32_t)(cmd[i] - '0');
                    if (v > 1000u) {
                        print_usage();
                        return -1;
                    }
                    digits++;
                    i++;
                }
                if (digits == 0u || v < MIN_FRAMES || v > MAX_FRAMES) {
                    print_usage();
                    return -1;
                }
                g_frames_per_run = (uint16_t)v;
                continue;
            }
            if (opt == 'O') {
                while (i < len && (uint8_t)cmd[i] > ' ' && cmd[i] != ':' && cmd[i] != '=')
                    i++;
                if (i >= len || (cmd[i] != ':' && cmd[i] != '=')) {
                    print_usage();
                    return -1;
                }
                i++;
                uint8_t fn = 0u;
                while (i < len && (uint8_t)cmd[i] > ' ' && cmd[i] != '/') {
                    if (fn < sizeof(g_out_file) - 1u)
                        g_out_file[fn++] = cmd[i];
                    i++;
                }
                g_out_file[fn] = '\0';
                if (fn == 0u) {
                    print_usage();
                    return -1;
                }
                continue;
            }
            print_usage();
            return -1;
        }

        /* Bare positional filename sets full-report output path */
        if (!g_out_file[0]) {
            uint8_t fn = 0u;
            while (i < len && (uint8_t)cmd[i] > ' ' && cmd[i] != '/') {
                if (fn < sizeof(g_out_file) - 1u)
                    g_out_file[fn++] = cmd[i];
                i++;
            }
            g_out_file[fn] = '\0';
        } else {
            print_usage();
            return -1;
        }
    }
    return 0;
}

static void write_err(const char *msg) {
    uint16_t n = 0u;
    while (msg[n])
        n++;
    dos_write(msg, n);
}

/* --- Main Entry --- */
int com16_main(void) {
    int prc = parse_cmdline();
    if (prc > 0)
        return 0;
    if (prc < 0)
        return 1;

    if (!cpu_is_v86()) {
        write_err("S3S2MARK: Not running in V86 mode (requires JEMM386 + S3S2SCAL.DLL).\r\n");
        return 1;
    }
    if (!s3_detect()) {
        write_err("S3S2MARK: JLM (S3S2SCAL.DLL) is not loaded.\r\n");
        return 1;
    }

    probe_cpu_info();
    if (!g_has_tsc) {
        write_err("S3S2MARK: CPU does not support RDTSC.\r\n");
        return 1;
    }

    uint32_t eax0 = s3_cmd(0u, &g_bar0);
    g_init_scaling = (eax0 & 1u) ? 1u : 0u;
    g_init_lb1610  = (eax0 & 2u) ? 1u : 0u;

    struct S3ApiRegs ext0 = { 0 };
    ext0.eax = 6u;
    s3_call(&ext0);
    g_init_ext_eax = ext0.eax;
    g_init_ext_ebp = ext0.ebp;
    g_init_vsync70 = s3_ext_is_vsync70(ext0.ebp);

    if (!calibrate_tsc_khz()) {
        write_err("S3S2MARK: BDA timer tick stalled during TSC calibration.\r\n");
        return 1;
    }

    /* Activate scaling on the currently configured backend if currently OFF */
    if ((s3_cmd(0u, 0) & 8u) == 0u) {
        uint32_t err = s3_cmd(1u, 0);
        if (err != 0u) {
            char emsg[64];
            char *ep = ap_str(emsg, "S3S2MARK: Failed to activate backend (err ");
            ep = ap_hex32(ep, err);
            ep = ap_str(ep, ").\r\n");
            write_err(emsg);
            return 1;
        }
    }

    /* Snapshot live active backend, VBE mode, panel bounds, SIMD caps, and PTE gate */
    struct S3ApiRegs ext = { 0 };
    ext.eax = 6u;
    s3_call(&ext);
    g_act_backend  = s3_ext_act_backend_ex(ext.eax, ext.ebp);
    g_init_sc_mask = (uint8_t)(((ext.eax >> 2) & 0x1Fu) | SCALER_BIT_NN);
    g_cfg_mmx      = (ext.eax & (1u << 7))  ? 1u : 0u;
    g_cfg_mmx2     = (ext.eax & (1u << 8))  ? 1u : 0u;
    g_hw_mmx       = (ext.eax & (1u << 9))  ? 1u : 0u;
    g_hw_mmx2      = (ext.eax & (1u << 10)) ? 1u : 0u;
    g_wc_on        = (ext.eax & (1u << 11)) ? 1u : 0u;
    g_eff_simd     = (uint8_t)((ext.eax >> 16) & 3u);
    g_s3_fp        = (ext.eax & (1u << 18)) ? 1u : 0u;
    g_ct_fp        = (ext.eax & (1u << 24)) ? 1u : 0u;
    g_max_ovrd     = s3_ext_has_max_override(ext.ebp);
    g_hw_fp        = ((ext.ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC && (ext.ebp & S3_EXT_EBP_HW_FP))
                   ? 1u : ((g_s3_fp || g_ct_fp) ? 1u : 0u);
    g_panel_w      = (uint16_t)(ext.ebx >> 16);
    g_panel_h      = (uint16_t)(ext.ebx & 0xFFFFu);
    g_max_w        = (uint16_t)(ext.ecx >> 16);
    g_max_h        = (uint16_t)(ext.ecx & 0xFFFFu);
    g_vbe_mode     = (uint16_t)(ext.edx >> 16);
    g_vbe_bpp      = (uint16_t)(ext.edx & 0xFFFFu);
    g_lfb_phys     = ext.esi;

    struct S3ApiRegs d27 = { 0 };
    d27.eax = 9u;
    d27.ebx = 27u;
    s3_call(&d27);
    g_pte_ok = (d27.ecx & 0x01000000u) ? 1u : 0u;

    struct S3ApiRegs vbe = { 0 };
    vbe.eax = 8u;
    s3_call(&vbe);
    g_vbe_virt_ok  = ((vbe.eax & 5u) == 5u && vbe.ebx != 0u) ? 1u : 0u;
    g_vbe_xms_phys = vbe.ebx;

    /* Force physical VBlank pacing during benchmark verification so every frame flip is measured. */
    if (g_init_vsync70) {
        struct S3ApiRegs c0 = { 0 };
        c0.eax = 7u;
        c0.ebx = s3_pack_cfg_vsync70(
            s3_pack_cfg_ebx(s3_ext_cfg_backend_ex(g_init_ext_eax, g_init_ext_ebp),
                            g_init_sc_mask, g_cfg_mmx, g_cfg_mmx2, 0u), 0);
        s3_call(&c0);
    }

    measure_refresh_rate();
    run_benchmark_suite();

    /* Restore original S3S2SCAL config + clean 80x25 Mode 03h screen */
    outb(0x3C6u, 0xFFu);
    if (g_in_vbe_mode) {
        int10_set_mode(0x03u);
        g_in_vbe_mode = 0u;
    }
    s3_restore_initial_all();
    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x0607u);

    int file_ok = 1;
    uint16_t full_len = 0u;
    if (g_out_file[0] || g_verbose_stdout)
        full_len = format_full_report(g_full_buf);

    if (g_out_file[0])
        file_ok = dos_write_file(g_out_file, g_full_buf, full_len);

    if (g_verbose_stdout) {
        dos_write(g_full_buf, full_len);
        if (g_out_file[0] && !file_ok)
            write_err("ERROR: Failed to write full benchmark report file.\r\n");
    } else {
        uint16_t short_len = format_short_report(g_short_buf, file_ok);
        dos_write(g_short_buf, short_len);
    }

    if (g_out_file[0] && !file_ok)
        return 2;
    return g_aborted ? 3 : 0;
}
