/*
 * s3s2demo_main.c -> S3S2DEMO.COM - Interactive 33-Test VGA Regression Slide Deck
 *
 * Exercises standard and tweaked DOS video modes side-by-side across up to 4 pages
 * per test:
 *   1. Info       : Mode 03h summary card (resolution, registers/BIOS paths tested,
 *                   LB1610 eligibility, and live S3S2SCAL.DLL detection status).
 *   2. Native     : `S3S2SCAL OFF` unscaled hardware baseline for A/B comparison.
 *   3. Scaled 4:3 : `S3S2SCAL ON NOLB1610` full-panel 4:3 scaled output.
 *   4. LB1610     : `S3S2SCAL ON LB1610` 16:10 letterboxed scaling (shown
 *                   automatically for 200-line and 400-line modes).
 *
 * Design notes for fitting 33 animated tests inside a 64 KB DOS `.COM` image:
 *   - All backgrounds (`bg_pixel`) and the 3D Phong-shaded sphere (`build_ball_sprite`)
 *     are synthesized procedurally at runtime rather than storing static bitmaps.
 *   - Dirty-rectangle updates restore background pixels analytically around the
 *     moving sphere so animation stays locked to 60/70 Hz VBlank even in unchained
 *     planar modes that trap through Ring-0 `#PF`.
 */
#include "com16_rt.h"
#include "cmd_parse.h"
#include "version.h"

static const char g_ver_ident[] __attribute__((used, section(".rodata.ver_ident"))) =
    "$VER: S3S2DEMO.COM " S3_VER_STR;

/* --- Constants & Key Codes --- */
#define DEFAULT_DELAY_SECS 10u

#define KEY_ESC   0x1Bu
#define KEY_ENTER 0x0Du
#define KEY_SPACE 0x20u
#define SCAN_UP   0x48u
#define SCAN_LEFT 0x4Bu
#define SCAN_RIGHT 0x4Du
#define SCAN_DOWN 0x50u

enum {
    PAGE_INFO = 0,
    PAGE_NATIVE,
    PAGE_SCALED,
    PAGE_LB1610,
    NUM_PAGES
};

enum {
    /* Text group */
    TEST_TEXT_03 = 0,
    TEST_TEXT_40X25,
    TEST_TEXT_80X43,
    TEST_TEXT_80X50,
    TEST_TEXT_PRESET,
    TEST_TEXT_SPLIT_PAN,
    TEST_TEXT_160X100,
    TEST_TEXT_PLANE2,
    TEST_TEXT_40X30,
    TEST_TEXT_07_MONO,
    /* CGA group */
    TEST_CGA_04,
    TEST_CGA_06,
    /* EGA group */
    TEST_EGA_0D,
    TEST_EGA_0F,
    TEST_EGA_10,
    TEST_EGA_AC12_AC14,
    TEST_EGA_OE_WORD,
    TEST_EGA_SPLIT,
    /* VGA group */
    TEST_VGA_11,
    TEST_VGA_12,
    TEST_VGA_13,
    TEST_VGA_PEL,
    TEST_VGA_DW_PAL,
    TEST_MODE_Q,
    TEST_MODEX_200,
    TEST_MODEX_240,
    TEST_MODEX_STRETCH,
    TEST_MODEX_360,
    TEST_MODEX_400,
    TEST_MODEY_TRIPLE,
    TEST_SPLIT_PAN,
    /* Virtual VBE group */
    TEST_VBE_0101_8BPP,
    TEST_VBE_0111_16BPP,
    NUM_TESTS
};

struct TestDesc {
    const char *name;
    const char *short_name;
    const char *mode_str;
    const char *res_str;
    const char *feature_str;
    const char *detail_str;
    uint8_t lb1610_ok; /* 0 = 4:3 only, 1 = 200-line LB1610, 2 = 400-line LB1610 */
};

static const char * const g_lb1610_reasons[3] = {
    "NO  (non-200/400 -> 1024x768 4:3 only)",
    "YES (200-line -> 1024x640 16:10)",
    "YES (400-line -> 1024x640 16:10)"
};

static const struct TestDesc g_tests[NUM_TESTS] = {
    /* --- TEXT --- */
    {
        "Text Mode 03h (80x25, 16-Color)",
        "Text 03h 80x25",
        "BIOS Mode 03h (Text, 16 colors)",
        "640x400 (80x25, 8x16 font)",
        "0xB8000 attrs, blink, CGA cursor, VBE 4F00/01",
        "Tests cell diff, blink, 0607 cursor emu & VBE query.", 2
    },
    {
        "Text Mode 01h (40x25, 16-Color)",
        "Text 01h 40x25",
        "BIOS Mode 01h (40-col Text)",
        "320x400 (40x25, 8x16 font)",
        "40-col char_h=16 text, blink, cursor, 400-line",
        "Tests Mode 01h 320x400 geometry (char_h=16, not 8).", 2
    },
    {
        "Text Mode 80x43 (350-Line EGA)",
        "Text 80x43 350",
        "AH=12h BL=30h AL=01h + AX=1112h",
        "640x350 (80x43, 8x8 font)",
        "350-scanline text, 43 rows, VDE=343, 4:3 only",
        "Tests 80x43 350-line height, row 42 border & BDA 484h.", 0
    },
    {
        "Text Mode 80x50 (8x8 ROM Font)",
        "Text 80x50 8x8",
        "Mode 03h + INT 10h AX=1112h",
        "640x400 (80x50, 8x8 font)",
        "8x8 font load, 50 rows, forced redraw",
        "Tests AH=11h font switch, 80x50 scanout & 400-line scale.", 2
    },
    {
        "Text Smooth Scroll (CRTC 0x08)",
        "Text CRTC 08h",
        "Mode 03h + CRTC 08h Preset Row",
        "640x400 (80x25, 1px V-scroll)",
        "CRTC 0x08 Preset Row Scan + 0C/0D vertical wrap",
        "Tests 1-scanline smooth vertical text scroll via CRTC 0x08.", 2
    },
    {
        "Text Pan + Split Screen",
        "Text Pan+Split",
        "Mode 03h + CRTC 13h/18h + AC13",
        "640x400 (160-col pan + split)",
        "CRTC 0x13 pitch, AC13 9-dot pan, Line Compare + PPM",
        "Tests VDIAG-style smooth text pan + animated split curtain.", 2
    },
    {
        "160x100 16-Color Text Hack",
        "160x100 Text",
        "Mode 03h + CRTC 09=43h (ch=4)",
        "640x400 (80x100 cells, 160x100)",
        "char_h=4 text cells, 0xDD half-blocks, blink off",
        "Tests Paku Paku style 160x100 CRTC 09=43h + 16-col bg.", 2
    },
    {
        "Text Plane-2 Font + SR03 512",
        "Plane2 + SR03",
        "Mode 03h + 0xA0000 Plane 2 + SR03",
        "640x400 (512-glyph dual banks)",
        "Direct 0xA0000 Plane-2 font RAM + SR03 Bank A/B",
        "Tests text Plane-2 trap, live glyph anim & 512 glyphs.", 2
    },
    {
        "Tweaked 40x30 Tile-Map Text",
        "Text 40x30",
        "Mode 01h + CR09=87h + CR13=15h",
        "320x240 (40x30, 8x8 double-scan)",
        "Double-scan 40x30, 2D CR08+AC13 scroll, split, P2 OR",
        "Tests Tiny Demo 320x240 40x30 mode + Plane-2 ALU OR.", 0
    },
    {
        "Text Mode 07h (Mono 0xB0000)",
        "Mono 07h B000",
        "BIOS Mode 07h (MDA/Mono, /M)",
        "640x400 (80x25, 0xB0000, 0x3BA)",
        "0xB0000 mono map, underline, reverse, 0x3BA sync",
        "Tests Mode 07h mono attrs & 0x3BA (enable with /M).", 2
    },
    /* --- CGA --- */
    {
        "CGA Mode 04h (320x200, 4-Color)",
        "CGA 04h 320x200",
        "BIOS Mode 04h (CGA 4-color)",
        "320x200 (2bpp, odd/even banks)",
        "0xB8000 CGA bank interleave + 0x3D9 palette",
        "Tests CGA 0x0000/0x2000 bank interleave & bright pal.", 1
    },
    {
        "CGA Mode 06h (640x200, 2-Color)",
        "CGA 06h 640x200",
        "BIOS Mode 06h (CGA Hi-Res 2-col)",
        "640x200 (1bpp, odd/even banks)",
        "1-pixel H/V lines, interleave, bilinear sharpness",
        "Tests 640x200 1bpp interleave & fine 1px line scaling.", 1
    },
    /* --- EGA --- */
    {
        "EGA Mode 0Dh (320x200, 16-Color)",
        "EGA 0Dh 320x200",
        "BIOS Mode 0Dh (EGA 16-color)",
        "320x200 (4-plane #PF planar)",
        "0xA0000 4-plane #PF traps, Write Mode 0, SR02",
        "Tests 320x200 EGA #PF decode, palette & 200-line scale.", 1
    },
    {
        "EGA Mode 0Fh (640x350, Mono)",
        "EGA 0Fh Mono",
        "BIOS Mode 0Fh (EGA Mono Planar)",
        "640x350 (Planes 0+2, 0x3B4/3BA)",
        "Mode 0Fh VPT (AC12=05h, P0+P2), AH=0Eh & AH=05h flip",
        "Tests 640x350 mono planar VPT, 0x3BA sync & page flip.", 0
    },
    {
        "EGA Mode 10h (640x350, Page Flip)",
        "EGA 10h 640x350",
        "BIOS Mode 10h (EGA 16-color)",
        "640x350 (4-plane #PF, 2 pages)",
        "Planar #PF + INT 10h AH=05h double-buffered flip",
        "Tests 640x350 planar #PF & AH=05h CRTC page flipping.", 0
    },
    {
        "EGA 0Dh AC12/14 + 3C0 PAS Blank",
        "EGA AC12/PAS",
        "Mode 0Dh + AC10 P54S + AC12/PAS",
        "320x200 (bank swap + PAS blank)",
        "AC10 P54S, AC14 banks, AC12=00h & 3C0 PAS=0 blank",
        "Tests AC14 bank swap, AC12 mask & 0x3C0 PAS=0 blank.", 1
    },
    {
        "EGA 0Dh Odd/Even + Word CRTC",
        "EGA OE+Word",
        "Mode 0Dh + SR04/GC05 OE + CR17=A3h",
        "320x200 (Host O/E + Word MA<<1)",
        "Host Odd/Even (GC06=07h) + CRTC Word Mode (MA<<1)",
        "Tests 64KB EGA Odd/Even CPU steering + Word scanout.", 1
    },
    {
        "EGA 0Dh Split+Pan+WM3/ALU/RM1",
        "Keen EGA Split",
        "Mode 0Dh (Split + AC13 + WM3)",
        "320x200 (640px scroll + HUD)",
        "EGA Line Compare, AC13, WM3/XOR/RM1, BT*/BSF/SETcc",
        "Tests Keen EGA scroll/HUD + WM3/XOR/RM1 + #PF ops.", 1
    },
    /* --- VGA --- */
    {
        "VGA Mode 11h + BIOS Gfx Scroll",
        "VGA 11h Scroll",
        "BIOS Mode 11h + AH=06h/07h/0Eh",
        "640x480 (2-color planar VGA)",
        "Mode 11h VPT init + AH=06h/07h/0Eh scroll",
        "Tests Mode 11h 2-color VPT & BIOS gfx window scroll.", 0
    },
    {
        "VGA Mode 12h (640x480, 16-Color)",
        "VGA 12h 640x480",
        "BIOS Mode 12h (VGA 16-color)",
        "640x480 (4-plane #PF, 4:3)",
        "4:3 planar #PF, Write Mode 0 + Write Mode 2",
        "Tests 640x480 4:3 scale, GC05 Write Mode 2 & GC08 mask.", 0
    },
    {
        "VGA Mode 13h (320x200, 256-Color)",
        "VGA 13h 320x200",
        "BIOS Mode 13h (Chain-4 256-col)",
        "320x200 (linear 0xA0000, 8bpp)",
        "Linear Chain-4 + 6-bit VGA DAC palette ramp",
        "Tests linear A0000 mapping, DAC ramp & smooth 3D ball.", 1
    },
    {
        "VGA 13h 0x3C6 Pel Mask + Cycle",
        "13h 3C6 PelMask",
        "Mode 13h + 0x3C6 Pel Mask",
        "320x200 (DAC cycle + 3C6 mask)",
        "0x3C6 Pel Mask + REP OUTSB 0x3C9 DAC cycle",
        "Tests 0x3C6 Pel Mask & IO_STRING REP OUTSB palette.", 1
    },
    {
        "Mode Y DW + BL=31h & GraySum",
        "ModeY DW+Gray",
        "Mode 13h->SR04=06h (CR14=40h DW)",
        "320x200 (DW MA<<2 + BL=31h/101Bh)",
        "Chain-4->DW sync, BL=31h DAC keep & AX=101Bh gray",
        "Tests live Chain-4->DW Mode Y, BL=31h & grayscale sum.", 1
    },
    {
        "Mode Q (256x256, Square Chained)",
        "ModeQ 256",
        "Mode 13h CRTC 256x256 Tweak",
        "256x256 (linear Chain-4, 64KB)",
        "CRTC 0x01=3Fh, 0x13=20h, 256-line square pitch",
        "Tests non-standard 256x256 geometry & 1:1 offset math.", 0
    },
    {
        "Mode X Planar (320x200, Unchained)",
        "Mode X 320x200",
        "Mode 13h + SR04=06h (Unchained)",
        "320x200 (4-plane Mode X, 8bpp)",
        "Unchained 4-plane #PF writes + CRTC byte mode",
        "Tests SR04 Chain-4->Planar, 4-plane bars & 3D sphere.", 1
    },
    {
        "Mode X Square (320x240, Tweaked)",
        "Mode X 320x240",
        "Mode X CRTC 240-line tweak",
        "320x240 (4-plane square pixels)",
        "Tweaked VTotal/VDE 240 lines + bottom border",
        "Tests 240-line CRTC sync (no 200px clip or letterbox).", 0
    },
    {
        "Mode X Stretch (CRTC 0x09 1..7)",
        "ModeX Stretch",
        "Mode X 320x240 + CRTC 09=1..7",
        "320x240 <-> 320x60 (V-zoom 1-4x)",
        "CRTC 0x09 MAX_SCAN_LINE dynamic vertical stretch",
        "Tests CUTE_DEMO VGA_Stretch_VRAM (240..60 lines, no flash).", 0
    },
    {
        "Mode X Wide (360x240, 28MHz)",
        "Mode X 360x240",
        "Mode X 28MHz 360x240 CRTC",
        "360x240 (4-plane 90-byte/row)",
        "0x3C2=E7h 28MHz clock, CRTC 0x01=59h (360px)",
        "Tests Quake-style 360x240 horizontal CRTC geometry.", 0
    },
    {
        "Mode X Hi-Res (320x400, Unchained)",
        "Mode X 320x400",
        "Mode X CRTC 09=40h (400-line)",
        "320x400 (4-plane, 32KB/plane)",
        "Scan-doubling off (400 lines) + 400-line LB1610",
        "Tests Dazzle-style 320x400 planar & 400-line LB1610.", 2
    },
    {
        "Mode Y Triple-Buf + WM1 Latch",
        "ModeY 3-Page",
        "Mode Y + CRTC 0C/0D + WM1",
        "320x200 (3 planar pages)",
        "CRTC 0C/0D triple-buffer + Write Mode 1 copy",
        "Tests Doom/Wolf3D 3-page flip & 32-bit latch blits.", 1
    },
    {
        "Lost Vikings Split + Pel Pan",
        "Split+Pan 320x200",
        "Mode X (Line Compare + AC13)",
        "320x200 (640px virtual + HUD)",
        "CRTC 0x18/07/09 split panel + 0C/0D + AC13 pan",
        "Tests Lost Vikings top scroll & pel pan with fixed HUD.", 1
    },
    /* --- VIRTUAL VBE --- */
    {
        "VBE 0101h (640x480, 8bpp Banked)",
        "VBE 0101 8bpp",
        "VBE 1.2/2.0 AX=4F02h/4F05h/4F09h",
        "640x480 (256-color banked XMS)",
        "64KB 4F05h/WinFunc banks + 4F09h BGRX cycling",
        "Tests SimCity2000/War2 8bpp banked VBE & DAC ramp.", 0
    },
    {
        "VBE 0111h/0110h (640x480 HiColor)",
        "VBE 0111 16bpp",
        "VBE 2.0 AX=4F02h (RGB565 / 555)",
        "640x480 (15/16bpp direct color)",
        "10-bank 640x480x16/15 RGB ramps & high-color scan",
        "Tests 15/16bpp VBE 2.0 direct-color & 555->565 SWAR.", 0
    }
};

/* --- Global State --- */
static uint8_t  g_s3_loaded = 0;
static uint8_t  g_init_scaling = 0;
static uint8_t  g_init_lb1610 = 0;
static uint32_t g_bar0 = 0;

static uint16_t g_font_seg = 0xF000u;
static uint16_t g_font_off = 0xFA6Eu;

static uint32_t g_delay_secs = DEFAULT_DELAY_SECS;
static uint32_t g_ticks_per_slide = (DEFAULT_DELAY_SECS * 182u + 5u) / 10u;
static uint8_t  g_start_paused = 0;
static uint8_t  g_enable_mono = 0;
static uint8_t  g_menu_mono_warn = 0;

static int      g_cur_test = 0;
static int      g_cur_page = PAGE_INFO;
static uint8_t  g_paused = 0;
static int      g_menu_sel = 0;
static uint32_t g_slide_start_tick = 0;
static uint32_t g_paused_elapsed = 0;
static uint8_t  g_last_secs_shown = 0xFFu;
static const char *g_cur_badge = "NATIVE";

/* Ball sprite & animation state */
#define MAX_BALL_DIM 49
static uint8_t  g_ball_sprite[MAX_BALL_DIM * MAX_BALL_DIM];
static int      g_ball_rx = 16;
static int      g_ball_ry = 16;
static int      g_ball_w = 33;
static int      g_ball_h = 33;
static int32_t  g_ball_x_fp = 0;   /* Q8 fixed point */
static int32_t  g_ball_y_fp = 0;
static int32_t  g_ball_vx_fp = 0;
static int32_t  g_ball_vy_fp = 0;
static int      g_ball_min_x = 0, g_ball_max_x = 0;
static int      g_ball_min_y = 0, g_ball_max_y = 0;
static int      g_old_bx[3] = {-1000, -1000, -1000};
static int      g_old_by[3] = {-1000, -1000, -1000};
static uint8_t  g_active_page = 0;

/* Test Split+Pan horizontal scroll & dynamic palette/mask state */
static int      g_scroll_x = 0;
static int      g_scroll_dir = 1;
static int      g_split_lc = 398;
static uint8_t  g_t3_phase = 0;
static uint32_t g_hack_phase = 0;
static uint8_t  g_pel_mask_cur = 0xFFu;
static uint8_t  g_dac_rot = 0;
static uint8_t  g_vbe_slide_ok = 0;
static uint8_t  g_vbe_is_555 = 0;
static uint16_t g_vbe_cur_bank = 0xFFFFu;
static uint16_t g_vbe_pitch = 640u;
static uint16_t g_vbe_bank_mul = 1u;

/* Scratch buffers in .bss (mutually exclusive 2/16-color planar scratch,
   256-color DAC ramp, and T1 VBE query buffer share one 512-byte union;
   text-mode backgrounds are mirrored in offscreen VRAM at seg:0x4000) */
static union {
    uint8_t planar_scratch[1][9 * 56]; /* up to 72px wide (9 byte cols) x 56 rows per plane */
    uint8_t dac_buf[384];
    uint8_t vbe_buf[512];
} g_scratch;
#define g_planar_scratch (g_scratch.planar_scratch)
#define g_dac_buf        (g_scratch.dac_buf)
#define g_vbe_buf        (g_scratch.vbe_buf)
static uint8_t  g_m11_line_num = 0;

static const uint8_t g_bayer4[4][4] = {
    {  0,  8,  2, 10 },
    { 12,  4, 14,  6 },
    {  3, 11,  1,  9 },
    { 15,  7, 13,  5 }
};

/* --- Utility Helpers --- */
static uint32_t isqrt32(uint32_t x) {
    uint32_t res = 0;
    uint32_t bit = 1uL << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

static uint32_t get_ticks(void) {
    return far_peek32(0x0040u, 0x006Cu);
}

static uint32_t get_elapsed_ticks(void) {
    if (g_paused)
        return g_paused_elapsed;
    uint32_t now = get_ticks();
    if (now < g_slide_start_tick) {
        g_slide_start_tick = now;
        return 0;
    }
    return now - g_slide_start_tick;
}

static uint8_t get_secs_left(void) {
    if (g_ticks_per_slide == 0u) return 0u;
    uint32_t el = get_elapsed_ticks();
    if (el >= g_ticks_per_slide) return 0u;
    uint32_t rem = g_ticks_per_slide - el;
    uint32_t s = (rem * 10u + 181u) / 182u;
    if (s > g_delay_secs) s = g_delay_secs;
    return (uint8_t)s;
}

static __attribute__((noinline)) char *append_str(char *dst, const char *src) {
    while (*src) *dst++ = *src++;
    *dst = '\0';
    return dst;
}

static __attribute__((noinline)) char *append_uint(char *dst, uint32_t v) {
    char tmp[12];
    int i = 0;
    if (v == 0) {
        *dst++ = '0';
        *dst = '\0';
        return dst;
    }
    while (v > 0) {
        tmp[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i > 0) *dst++ = tmp[--i];
    *dst = '\0';
    return dst;
}

static __attribute__((noinline)) char *append_hex16(char *dst, uint16_t v) {
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 12; i >= 0; i -= 4)
        *dst++ = hex[(v >> i) & 0x0Fu];
    *dst = '\0';
    return dst;
}

static __attribute__((noinline)) char *append_hex32(char *dst, uint32_t v) {
    static const char hex[] = "0123456789ABCDEF";
    *dst++ = '0';
    *dst++ = 'x';
    for (int i = 28; i >= 0; i -= 4)
        *dst++ = hex[(v >> i) & 0x0Fu];
    *dst = '\0';
    return dst;
}

/* --- S3S2SCAL State Control --- */
static __attribute__((noinline)) void s3_apply_state(uint8_t enable, uint8_t lb1610) {
    if (!g_s3_loaded)
        return;
    s3_cmd(lb1610 ? 3u : 4u, 0);
    s3_cmd(enable ? 1u : 2u, 0);
}

static __attribute__((noinline)) void s3_restore_initial(void) {
    if (!g_s3_loaded)
        return;
    s3_apply_state(g_init_scaling, g_init_lb1610);
}

/* --- Text Mode 03h Drawing Helpers --- */
static __attribute__((noinline)) void txt_put_cell(int row, int col, uint8_t ch, uint8_t attr) {
    if ((unsigned)row >= 25u || (unsigned)col >= 80u) return;
    far_poke16(0xB800u, (uint16_t)((row * 80 + col) * 2), (uint16_t)ch | ((uint16_t)attr << 8));
}

static __attribute__((noinline)) void txt_fill_rect(int r0, int c0, int r1, int c1, uint8_t ch, uint8_t attr) {
    uint16_t cell = (uint16_t)ch | ((uint16_t)attr << 8);
    for (int r = r0; r <= r1; r++) {
        for (int c = c0; c <= c1; c++)
            far_poke16(0xB800u, (uint16_t)((r * 80 + c) * 2), cell);
    }
}

static __attribute__((noinline)) void txt_draw_str_max(int row, int col, int max_chars, const char *s, uint8_t attr) {
    int i = 0;
    while (*s && i < max_chars && col + i < 80) {
        txt_put_cell(row, col + i, (uint8_t)*s, attr);
        s++;
        i++;
    }
}

static __attribute__((noinline)) void txt_draw_str(int row, int col, const char *s, uint8_t attr) {
    txt_draw_str_max(row, col, 80 - col, s, attr);
}

static __attribute__((noinline)) void txt_draw_str_pad(int row, int col, int width, const char *s, uint8_t attr) {
    int i = 0;
    while (i < width && col + i < 80) {
        uint8_t ch = (*s) ? (uint8_t)(*s++) : ' ';
        txt_put_cell(row, col + i, ch, attr);
        i++;
    }
}

static __attribute__((noinline)) void txt_draw_box(int r0, int c0, int r1, int c1, uint8_t attr) {
    txt_put_cell(r0, c0, 0xC9u, attr); /* ╔ */
    txt_put_cell(r0, c1, 0xBBu, attr); /* ╗ */
    txt_put_cell(r1, c0, 0xC8u, attr); /* ╚ */
    txt_put_cell(r1, c1, 0xBCu, attr); /* ╝ */
    for (int c = c0 + 1; c < c1; c++) {
        txt_put_cell(r0, c, 0xCDu, attr); /* ═ */
        txt_put_cell(r1, c, 0xCDu, attr);
    }
    for (int r = r0 + 1; r < r1; r++) {
        txt_put_cell(r, c0, 0xBAu, attr); /* ║ */
        txt_put_cell(r, c1, 0xBAu, attr);
    }
}

/* --- 3D Shaded Sphere Builder & Ordered Dithering --- */

/*
 * Precompute a `g_ball_w x g_ball_h` 3D shaded sphere sprite in `g_ball_sprite[]`
 * using integer-only surface normals `(nx, ny, nz)` and a directional + specular
 * highlight term (`0..254` intensity, `0xFF` = transparent outside the ellipse).
 * Rebuilt per test to match each mode's pixel aspect ratio (`rx`, `ry`).
 */
static __attribute__((noinline)) void build_ball_sprite(int rx, int ry) {
    g_ball_rx = rx;
    g_ball_ry = ry;
    g_ball_w = rx * 2 + 1;
    g_ball_h = ry * 2 + 1;
    int32_t rx2 = rx * rx;
    int32_t ry2 = ry * ry;

    for (int dy = -ry; dy <= ry; dy++) {
        for (int dx = -rx; dx <= rx; dx++) {
            int idx = (dy + ry) * g_ball_w + (dx + rx);
            int32_t d2 = (dx * dx * 256) / rx2 + (dy * dy * 256) / ry2;
            if (d2 > 256) {
                g_ball_sprite[idx] = 0xFFu;
                continue;
            }
            int32_t nz = (int32_t)isqrt32((uint32_t)(256 - d2) * 256u); /* 0..256 */
            int32_t nx = (dx * 256) / rx;
            int32_t ny = (dy * 256) / ry;
            /* Light vector L = (-110, -110, 200) */
            int32_t dot = (-nx * 110 - ny * 110 + nz * 200) >> 8;
            if (dot < 0) dot = 0;
            int32_t val = 26 + ((dot * 155) >> 8);
            if (dot > 165) {
                int32_t sp = dot - 165;
                val += (sp * sp) / 36;
            }
            if (val > 254) val = 254;
            g_ball_sprite[idx] = (uint8_t)val;
        }
    }
}

static __attribute__((noinline)) void init_ball_physics(int min_x, int max_x, int min_y, int max_y, int vx_fp, int vy_fp) {
    g_ball_min_x = min_x;
    g_ball_max_x = max_x;
    g_ball_min_y = min_y;
    g_ball_max_y = max_y;
    g_ball_x_fp = ((min_x + max_x) / 2) << 8;
    g_ball_y_fp = ((min_y + max_y) / 2) << 8;
    g_ball_vx_fp = vx_fp;
    g_ball_vy_fp = vy_fp;
    g_old_bx[0] = -1000;
    g_old_by[0] = -1000;
    g_old_bx[1] = -1000;
    g_old_by[1] = -1000;
    g_old_bx[2] = -1000;
    g_old_by[2] = -1000;
}

static void step_ball_physics(int *out_x, int *out_y) {
    g_ball_x_fp += g_ball_vx_fp;
    g_ball_y_fp += g_ball_vy_fp;

    int x = g_ball_x_fp >> 8;
    int y = g_ball_y_fp >> 8;
    if (x < g_ball_min_x) {
        x = g_ball_min_x;
        g_ball_x_fp = x << 8;
        if (g_ball_vx_fp < 0) g_ball_vx_fp = -g_ball_vx_fp;
    } else if (x > g_ball_max_x) {
        x = g_ball_max_x;
        g_ball_x_fp = x << 8;
        if (g_ball_vx_fp > 0) g_ball_vx_fp = -g_ball_vx_fp;
    }
    if (y < g_ball_min_y) {
        y = g_ball_min_y;
        g_ball_y_fp = y << 8;
        if (g_ball_vy_fp < 0) g_ball_vy_fp = -g_ball_vy_fp;
    } else if (y > g_ball_max_y) {
        y = g_ball_max_y;
        g_ball_y_fp = y << 8;
        if (g_ball_vy_fp > 0) g_ball_vy_fp = -g_ball_vy_fp;
    }
    *out_x = x;
    *out_y = y;
}

/* Map 0..254 sphere intensity to 4x4 Bayer-dithered 16-color / CGA / 256-color indices */
static __attribute__((noinline)) uint8_t dither_ball_16(uint8_t inten, int x, int y) {
    static const uint8_t ramp16[5] = { 0, 4, 12, 14, 15 };
    uint32_t scaled = (uint32_t)inten * 4u * 16u / 254u; /* 0..64 */
    uint32_t base = scaled >> 4;
    if (base >= 4u) return 15u;
    uint32_t rem = scaled & 15u;
    uint32_t idx = (rem > g_bayer4[y & 3][x & 3]) ? (base + 1u) : base;
    return ramp16[idx];
}

static uint8_t dither_ball_cga4(uint8_t inten, int x, int y) {
    static const uint8_t ramp4[4] = { 0, 2, 1, 3 }; /* black, magenta, cyan, white */
    uint32_t scaled = (uint32_t)inten * 3u * 16u / 254u; /* 0..48 */
    uint32_t base = scaled >> 4;
    if (base >= 3u) return 3u;
    uint32_t rem = scaled & 15u;
    uint32_t idx = (rem > g_bayer4[y & 3][x & 3]) ? (base + 1u) : base;
    return ramp4[idx];
}

static uint8_t dither_ball_cga2(uint8_t inten, int x, int y) {
    uint32_t scaled = (uint32_t)inten * 16u / 254u;
    return (scaled > g_bayer4[y & 3][x & 3]) ? 1u : 0u;
}

static uint8_t dither_ball_mono0f(uint8_t inten, int x, int y) {
    static const uint8_t ramp0f[3] = { 0u, 1u, 5u }; /* black, Plane-0 normal, Planes 0+2 bright */
    uint32_t scaled = (uint32_t)inten * 2u * 16u / 254u; /* 0..32 */
    uint32_t base = scaled >> 4;
    if (base >= 2u) return 5u;
    uint32_t rem = scaled & 15u;
    uint32_t idx = (rem > g_bayer4[y & 3][x & 3]) ? (base + 1u) : base;
    return ramp0f[idx];
}

static uint8_t color_ball_256(uint8_t inten) {
    return (uint8_t)(208u + ((uint32_t)inten * 31u) / 254u);
}

/* --- Custom 256-Color VGA DAC Palette --- */
static void fill_rainbow_buf(uint8_t rot) {
    for (int idx = 0; idx < 128; idx++) {
        int i = (idx + rot) & 127;
        uint8_t r = 0, g = 0, b = 0;
        int ph = (i * 6) / 128;
        int f  = ((i * 6) % 128) * 63 / 127;
        switch (ph) {
        case 0: r = 63; g = (uint8_t)f; b = 0; break;
        case 1: r = (uint8_t)(63 - f); g = 63; b = 0; break;
        case 2: r = 0; g = 63; b = (uint8_t)f; break;
        case 3: r = 0; g = (uint8_t)(63 - f); b = 63; break;
        case 4: r = (uint8_t)f; g = 0; b = 63; break;
        default: r = 63; g = 0; b = (uint8_t)(63 - f); break;
        }
        g_dac_buf[idx * 3 + 0] = r;
        g_dac_buf[idx * 3 + 1] = g;
        g_dac_buf[idx * 3 + 2] = b;
    }
}

static void sphere_dac_entry(int i, uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    uint8_t r, g, b;
    if (i < 12) {
        r = (uint8_t)(10 + i * 4);
        g = (uint8_t)(i / 2);
        b = (uint8_t)(i / 2);
    } else if (i < 24) {
        int k = i - 12;
        r = (uint8_t)(58 + k / 3);
        g = (uint8_t)(6 + k * 4);
        b = (uint8_t)(6 + k * 2);
    } else {
        int k = i - 24;
        r = 63;
        g = (uint8_t)(54 + (k * 9) / 7);
        b = (uint8_t)(30 + (k * 33) / 7);
    }
    if (r > 63) r = 63;
    if (g > 63) g = 63;
    if (b > 63) b = 63;
    *out_r = r;
    *out_g = g;
    *out_b = b;
}

static __attribute__((noinline)) void load_256_palette(void) {
    /* Indices 16..143: 128-step smooth rainbow via REP OUTSB (exercises IO_STRING) */
    fill_rainbow_buf(0u);
    outb(0x3C8u, 16u);
    outsb_rep(0x3C9u, g_dac_buf, 384u);

    /* Indices 208..239: 32-step 3D sphere shading ramp (dark burgundy -> red -> gold -> white) */
    outb(0x3C8u, 208u);
    for (int i = 0; i < 32; i++) {
        uint8_t r, g, b;
        sphere_dac_entry(i, &r, &g, &b);
        outb(0x3C9u, r);
        outb(0x3C9u, g);
        outb(0x3C9u, b);
    }
}

static __attribute__((noinline)) void outw_tbl(uint16_t port, const uint16_t *tbl, uint8_t n) {
    for (uint8_t i = 0; i < n; i++)
        outw(port, tbl[i]);
}

/* --- VGA Mode X Hardware Programming --- */
static void enter_modex_200(void) {
    static const uint16_t crtc[] = { 0x0014u, 0xE317u };
    outw(0x3C4u, 0x0604u);
    outw_tbl(0x3D4u, crtc, 2u);
    outw(0x3C4u, 0x0F02u);
    far_memset(0xA000u, 0u, 0u, 16000u);
}

static void enter_modex_240(void) {
    static const uint16_t crtc[] = {
        0x2C11u, 0x0D06u, 0x3E07u, 0x4109u, 0xEA10u, 0xAC11u,
        0xDF12u, 0x0014u, 0xE715u, 0x0616u, 0xE317u
    };
    outw(0x3C4u, 0x0604u);
    outb(0x3C2u, 0xE3u);
    outw_tbl(0x3D4u, crtc, 11u);
    outw(0x3C4u, 0x0F02u);
    far_memset(0xA000u, 0u, 0u, 19200u);
}

static void enter_mode_q_256(void) {
    static const uint16_t crtc[] = {
        0x2C11u, 0x5F00u, 0x3F01u, 0x4002u, 0x8203u, 0x4E04u, 0x9A05u, 0x2406u,
        0xBA07u, 0x4109u, 0x0010u, 0x8411u, 0xFF12u, 0x2013u, 0xFF15u, 0x2016u
    };
    outb(0x3C2u, 0xE3u);
    outw_tbl(0x3D4u, crtc, 16u);
    far_memset16(0xA000u, 0u, 0u, 32768u);
}

static void enter_modex_360x240(void) {
    static const uint16_t crtc[] = {
        0x2C11u, 0x6B00u, 0x5901u, 0x5A02u, 0x8E03u, 0x5E04u, 0x8A05u, 0x0D06u, 0x3E07u,
        0x4109u, 0xEA10u, 0xAC11u, 0xDF12u, 0x2D13u, 0x0014u, 0xE715u, 0x0616u, 0xE317u
    };
    outw(0x3C4u, 0x0604u);
    outb(0x3C2u, 0xE7u);
    outw_tbl(0x3D4u, crtc, 18u);
    outw(0x3C4u, 0x0F02u);
    far_memset(0xA000u, 0u, 0u, 21600u);
}

static void enter_modex_400(void) {
    static const uint16_t crtc[] = { 0x4009u, 0x0014u, 0xE317u };
    outw(0x3C4u, 0x0604u);
    outw_tbl(0x3D4u, crtc, 3u);
    outw(0x3C4u, 0x0F02u);
    far_memset(0xA000u, 0u, 0u, 32000u);
}

static void setup_split_pan_regs(void) {
    /* Virtual canvas width = 640px (CRTC 0x13 = 80 -> 160 bytes/plane/row) */
    outw(0x3D4u, 0x5013u);
    /* Line Compare = 287 (0x11F) -> split_y = (287+1)/2 = 144 */
    outw(0x3D4u, 0x1F18u);
    outb(0x3D4u, 0x07u);
    uint8_t cr07 = inb(0x3D5u);
    outb(0x3D5u, (uint8_t)(cr07 | 0x10u));
    outb(0x3D4u, 0x09u);
    uint8_t cr09 = inb(0x3D5u);
    outb(0x3D5u, (uint8_t)(cr09 & ~0x40u));

    /* AC10 = 0x61: 256-col + graphics + Pixel Panning Mode (bit 5 = 0x20) */
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x30u); /* Index 0x10 | 0x20 (PAS) */
    outb(0x3C0u, 0x61u);
}

static __attribute__((noinline)) void vga_set_start_addr(uint16_t start) {
    outw(0x3D4u, (uint16_t)((start & 0xFF00u) | 0x0Cu));
    outw(0x3D4u, (uint16_t)(((start & 0xFFu) << 8) | 0x0Du));
}

static void set_split_scroll(int scroll_x) {
    vga_set_start_addr((uint16_t)(0x2400u + ((uint16_t)scroll_x >> 2)));
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x33u); /* Index 0x13 | 0x20 (PAS) */
    outb(0x3C0u, (uint8_t)((scroll_x & 3) << 1));
}

static void setup_ega_split_regs(void) {
    /* Virtual canvas width = 640px (CRTC 0x13 = 40 -> 80 bytes/plane/row) */
    outw(0x3D4u, 0x2813u);
    /* Line Compare = 287 (0x11F) -> split_y = (287+1)/2 = 144 */
    outw(0x3D4u, 0x1F18u);
    outb(0x3D4u, 0x07u);
    uint8_t cr07 = inb(0x3D5u);
    outb(0x3D5u, (uint8_t)(cr07 | 0x10u));
    outb(0x3D4u, 0x09u);
    uint8_t cr09 = inb(0x3D5u);
    outb(0x3D5u, (uint8_t)(cr09 & ~0x40u));
    /* AC10 = 0x21: 16-col graphics + Pixel Panning Mode (bit 5 = 0x20) */
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x30u);
    outb(0x3C0u, 0x21u);
}

static void set_ega_split_scroll(int scroll_x) {
    vga_set_start_addr((uint16_t)(0x1200u + ((uint16_t)scroll_x >> 3)));
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x33u);
    outb(0x3C0u, (uint8_t)(scroll_x & 7));
}

/* --- Analytical Background Patterns --- */
static __attribute__((noinline)) uint8_t bg_pixel(int test_id, int x, int y) {
    switch (test_id) {
    case TEST_TEXT_160X100: {
        if (x == 0 || x == 159 || y == 0 || y == 99 || y == 4) return 15u;
        if (y < 4) return 1u;
        if (y < 20) return (uint8_t)(x / 10);
        int d = (x * 5) >> 3;
        if (d == y || (99 - d) == y) return 15u;
        return (uint8_t)((((x >> 3) ^ (y >> 2)) & 1) ? 1u : 8u);
    }
    case TEST_CGA_04: {
        if (x == 0 || x == 319 || y == 0 || y == 199 || y == 12) return 3u;
        if (y < 12) return 0u;
        if (y >= 164 && y < 196) return (uint8_t)((x / 80) & 3);
        int d = (x * 5) >> 3;
        if (d == y || (199 - d) == y) return 3u;
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 1u : 2u);
    }
    case TEST_CGA_06: {
        if (x == 0 || x == 639 || y == 0 || y == 199 || y == 12) return 1u;
        if (y < 12) return 0u;
        if (y < 100) return (uint8_t)((x < 320) ? (x & 1) : (y & 1));
        int d = (x * 5) >> 4;
        if (d == y || (199 - d) == y) return 1u;
        return (uint8_t)(((x >> 4) ^ (y >> 3)) & 1);
    }
    case TEST_EGA_0D:
    case TEST_EGA_OE_WORD: {
        if (x == 0 || x == 319 || y == 0 || y == 199 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y < 96) return (uint8_t)(x / 20);
        int d = (x * 5) >> 3;
        if (d == y || (199 - d) == y) return 15u;
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? ((test_id == TEST_EGA_OE_WORD) ? 3u : 1u) : 8u);
    }
    case TEST_EGA_0F: {
        if (x == 0 || x == 639 || y == 0 || y == 349 || y == 12) return 5u;
        if (y < 12) return 0u;
        if (y < 76) return (x < 214) ? 0u : ((x < 428) ? 1u : 5u);
        int d = (x * 35) >> 6;
        if (d == y || (349 - d) == y) return 5u;
        if ((x & 31) == 0 || (y & 31) == 0) return 1u;
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 1u : 0u);
    }
    case TEST_EGA_10: {
        if (x == 0 || x == 639 || y == 0 || y == 349 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y < 88) return (uint8_t)((x / 40) & 15);
        int d = (x * 35) >> 6;
        if (d == y || (349 - d) == y) return 14u;
        if ((x & 31) == 0 || (y & 31) == 0) return 7u;
        return (uint8_t)((((x >> 5) ^ (y >> 5)) & 1) ? 1u : 0u);
    }
    case TEST_VGA_12: {
        if (x == 0 || x == 639 || y == 0 || y == 479 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y < 84) return (uint8_t)((x / 40) & 15);
        if ((x & 31) == 0 || (y & 31) == 0) return 8u;
        if (x >= 200 && x < 440 && y >= 140 && y < 380) {
            int dx = x - 320, dy = y - 260;
            int r2 = dx * dx + dy * dy;
            if (r2 >= 9800 && r2 <= 10200) return 15u;
            if (x == 200 || x == 439 || y == 140 || y == 379) return 11u;
        }
        return (uint8_t)((((x >> 5) ^ (y >> 5)) & 1) ? 1u : 0u);
    }
    case TEST_VGA_13: {
        if (x == 0 || x == 319 || y == 0 || y == 199 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y >= 160) return (uint8_t)(16 + ((x * 127) / 319));
        int d = (x * 5) >> 3;
        if (d == y || (199 - d) == y) return 15u;
        return (uint8_t)(32 + ((((x >> 4) ^ (y >> 4)) & 1) ? 18 : 74));
    }
    case TEST_EGA_SPLIT: {
        /* 640x144 EGA 16-col scrolling playfield */
        if (y == 0 || y == 143 || x == 0 || x == 639) return 15u;
        if ((x & 63) <= 1) return 14u;
        if (y >= 112) {
            int ty = y - 112;
            if ((x & 15) == 0 || (ty & 15) == 0) return 6u;
            return (uint8_t)((((x >> 4) ^ (ty >> 4)) & 1) ? 2u : 10u);
        }
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 1u : 9u);
    }
    case TEST_EGA_AC12_AC14: {
        if (x == 0 || x == 319 || y == 0 || y == 199 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y < 88) return (uint8_t)(x / 20);
        if (y >= 140 && y < 188) {
            if (x >= 20 && x < 80) return 1u;
            if (x >= 90 && x < 150) return 2u;
            if (x >= 160 && x < 220) return 4u;
            if (x >= 230 && x < 290) return 8u;
        }
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 3u : 6u);
    }
    case TEST_VGA_PEL:
    case TEST_VGA_DW_PAL: {
        if (x == 0 || x == 319 || y == 0 || y == 199 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y >= 144) return (uint8_t)(16 + ((x * 127) / 319));
        if (test_id == TEST_VGA_DW_PAL && (x == 160 || y == 80)) return 15u;
        return (uint8_t)(16 + (((x + y) >> 1) & 127));
    }
    case TEST_MODE_Q: {
        if (x == 0 || x == 255 || y == 0 || y == 255 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y >= 216) return (uint8_t)(16 + ((x >> 1) & 127));
        int dx = x - 128, dy = y - 114;
        int r2 = dx * dx + dy * dy;
        if (r2 >= 3400 && r2 <= 3600) return 15u;
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 18u : 90u);
    }
    case TEST_MODEX_200: {
        if (x == 0 || x == 319 || y == 0 || y == 199 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y >= 160) return (uint8_t)(16 + ((x * 127) / 319));
        static const uint8_t bar_y0[4] = { 26, 54, 82, 110 };
        static const uint8_t bar_x0[4] = { 24, 40, 56, 72 };
        static const uint8_t bar_col[4] = { 4u, 2u, 11u, 14u };
        for (int b = 0; b < 4; b++) {
            int y0 = bar_y0[b], y1 = y0 + 21;
            int x0 = bar_x0[b];
            if (y >= y0 && y <= y1 && x >= x0 && x <= 295) {
                if (y == y0 || y == y1 || x == x0 || x == 295) return 15u;
                return bar_col[b];
            }
        }
        if (y >= 140 && y <= 151 && x >= 24 && x <= 295) {
            if (y == 140 || y == 151 || x == 24 || x == 295) return 15u;
            return ((x >> 2) & 1) ? 15u : 0u;
        }
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 1u : 8u);
    }
    case TEST_MODEY_TRIPLE: {
        if (x == 0 || x == 319 || y == 0 || y == 199 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y >= 164) return (uint8_t)(16 + ((x * 127) / 319));
        int d = (x * 5) >> 3;
        if (d == y || (199 - d) == y) return 14u;
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 34u : 98u);
    }
    case TEST_SPLIT_PAN: {
        if (y == 0 || y == 143 || x == 0 || x == 639) return 15u;
        if ((x & 63) <= 1) return 14u;
        if (y >= 112) {
            int ty = y - 112;
            if ((x & 15) == 0 || (ty & 15) == 0) return 6u;
            return (uint8_t)(24 + (((x >> 4) ^ (ty >> 4)) & 1) * 8);
        }
        return (uint8_t)(80 + (y / 3) + ((((x >> 4) ^ (y >> 4)) & 1) ? 4 : 0));
    }
    case TEST_MODEX_240: {
        if (x == 0 || x == 319 || y == 0 || y == 239 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y == 200) return 15u;
        if (y > 200) return (uint8_t)(16 + ((x * 127) / 319));
        int dx = x - 160, dy = y - 106;
        int r2 = dx * dx + dy * dy;
        if (r2 >= 3500 && r2 <= 3700) return 15u;
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 17u : 92u);
    }
    case TEST_MODEX_360: {
        if (x == 0 || x == 359 || y == 0 || y == 239 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (x == 320 || y == 200) return 15u;
        if (x > 320) return (uint8_t)(16 + ((y * 127) / 239));
        if (y > 200) return (uint8_t)(16 + ((x * 127) / 359));
        int dx = x - 160, dy = y - 106;
        int r2 = dx * dx + dy * dy;
        if (r2 >= 3500 && r2 <= 3700) return 14u;
        return (uint8_t)((((x >> 4) ^ (y >> 4)) & 1) ? 20u : 76u);
    }
    case TEST_MODEX_400: {
        if (x == 0 || x == 319 || y == 0 || y == 399 || y == 12) return 15u;
        if (y < 12) return 1u;
        if (y == 200) return 15u;
        if (y >= 340) return (uint8_t)(16 + ((x * 127) / 319));
        int d = (x * 5) >> 2;
        if (d == y || (399 - d) == y) return 14u;
        return (uint8_t)((((x >> 4) ^ (y >> 5)) & 1) ? 28u : 84u);
    }
    case TEST_VGA_11: {
        if (x == 0 || x == 639 || y == 0 || y == 479 || y == 12) return 1u;
        if (y < 12) return 0u;
        if (x >= 30 && x <= 353 && y >= 46 && y <= 193) {
            if (x == 30 || x == 353 || y == 46 || y == 193) return 1u;
            return 0u;
        }
        if (x >= 400 && x < 600 && y >= 40 && y < 240) {
            int dx = x - 500, dy = y - 140;
            int r2 = dx * dx + dy * dy;
            if (r2 >= 7600 && r2 <= 8200) return 1u;
        }
        if ((x & 31) == 0 || (y & 31) == 0) return 1u;
        return 0u;
    }
    default:
        return 0u;
    }
}

/* --- Graphics 8x8 Badge Text Drawing --- */
static __attribute__((noinline)) void gfx_draw_badge_8bpp_linear(uint16_t stride, int x, int y, const char *s, uint8_t fg, uint8_t bg) {
    for (; *s; s++, x += 8) {
        uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*s) * 8u);
        for (int row = 0; row < 8; row++) {
            uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
            uint16_t dst = (uint16_t)((y + row) * stride + x);
            for (int col = 0; col < 8; col++)
                far_poke8(0xA000u, (uint16_t)(dst + col), (bits & (0x80u >> col)) ? fg : bg);
        }
    }
}

static __attribute__((noinline)) void gfx_draw_badge_modex(uint16_t base, uint16_t stride, int x, int y, const char *s, uint8_t fg, uint8_t bg) {
    int dw = (g_cur_test == TEST_VGA_DW_PAL);
    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        int cx = x;
        for (const char *p = s; *p; p++, cx += 8) {
            uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*p) * 8u);
            for (int row = 0; row < 8; row++) {
                uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
                uint16_t ma = (uint16_t)(base + (y + row) * stride + (cx >> 2));
                for (int col = plane; col < 8; col += 4) {
                    uint16_t m = (uint16_t)(ma + (col >> 2));
                    uint16_t off = dw ? (uint16_t)((m << 2) | ((m >> 12) & 3u)) : m;
                    far_poke8(0xA000u, off, (bits & (0x80u >> col)) ? fg : bg);
                }
            }
        }
    }
}

static __attribute__((noinline)) void gfx_draw_badge_oe_word(int x, int y, const char *s, uint8_t fg, uint8_t bg) {
    /* Host Odd/Even (GC05=10h, GC06=07h, SR04=02h) + Word CRTC: even->p0/p2, odd->p1/p3 at bx*2 */
    for (int pair = 0; pair < 2; pair++) {
        outw(0x3C4u, pair ? 0x0C02u : 0x0302u);
        uint8_t fe = (uint8_t)((fg >> (pair * 2)) & 1u), be = (uint8_t)((bg >> (pair * 2)) & 1u);
        uint8_t fo = (uint8_t)((fg >> (pair * 2 + 1)) & 1u), bo = (uint8_t)((bg >> (pair * 2 + 1)) & 1u);
        int col_byte = x >> 3;
        for (const char *p = s; *p; p++, col_byte++) {
            uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*p) * 8u);
            for (int row = 0; row < 8; row++) {
                uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
                uint8_t ve = (fe && be) ? 0xFFu : (fe ? bits : (be ? (uint8_t)~bits : 0u));
                uint8_t vo = (fo && bo) ? 0xFFu : (fo ? bits : (bo ? (uint8_t)~bits : 0u));
                far_poke16(0xA000u, (uint16_t)((y + row) * 80 + col_byte * 2),
                           (uint16_t)ve | ((uint16_t)vo << 8));
            }
        }
    }
}

static __attribute__((noinline)) void gfx_draw_badge_planar16(uint16_t base, uint16_t stride, int x, int y, const char *s, uint8_t fg, uint8_t bg) {
    /* Byte-aligned x required (x % 8 == 0) */
    outw(0x3CEu, 0x0005u);
    outw(0x3CEu, 0x0001u);
    outw(0x3CEu, 0xFF08u);
    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        uint8_t fbit = (uint8_t)((fg >> plane) & 1u);
        uint8_t bbit = (uint8_t)((bg >> plane) & 1u);
        int col_byte = x >> 3;
        for (const char *p = s; *p; p++, col_byte++) {
            uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*p) * 8u);
            for (int row = 0; row < 8; row++) {
                uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
                uint8_t val = 0u;
                if (fbit && !bbit) val = bits;
                else if (!fbit && bbit) val = (uint8_t)~bits;
                else if (fbit && bbit) val = 0xFFu;
                far_poke8(0xA000u, (uint16_t)(base + (y + row) * stride + col_byte), val);
            }
        }
    }
}

static void gfx_draw_badge_cga4(int x, int y, const char *s, uint8_t fg, uint8_t bg) {
    /* x must be multiple of 4 */
    for (; *s; s++, x += 8) {
        uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*s) * 8u);
        for (int row = 0; row < 8; row++) {
            int yy = y + row;
            uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
            uint16_t off = (uint16_t)(((yy & 1) ? 0x2000u : 0u) + (yy >> 1) * 80 + (x >> 2));
            for (int half = 0; half < 2; half++) {
                uint8_t byte_val = 0;
                for (int k = 0; k < 4; k++) {
                    uint8_t c = (bits & (0x80u >> (half * 4 + k))) ? fg : bg;
                    byte_val = (uint8_t)((byte_val << 2) | (c & 3u));
                }
                far_poke8(0xB800u, (uint16_t)(off + half), byte_val);
            }
        }
    }
}

static void gfx_draw_badge_cga2(int x, int y, const char *s) {
    /* x must be multiple of 8 */
    for (; *s; s++, x += 8) {
        uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*s) * 8u);
        for (int row = 0; row < 8; row++) {
            int yy = y + row;
            uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
            uint16_t off = (uint16_t)(((yy & 1) ? 0x2000u : 0u) + (yy >> 1) * 80 + (x >> 3));
            far_poke8(0xB800u, off, bits);
        }
    }
}

static void gfx_draw_badge_mode11(int x, int y, const char *s) {
    /* Mode 11h 1-plane monochrome at 0xA0000, stride 80, x multiple of 8 */
    outw(0x3CEu, 0x0005u);
    outw(0x3CEu, 0x0001u);
    outw(0x3CEu, 0xFF08u);
    outw(0x3C4u, 0x0102u);
    int col_byte = x >> 3;
    for (; *s; s++, col_byte++) {
        uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*s) * 8u);
        for (int row = 0; row < 8; row++) {
            uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
            far_poke8(0xA000u, (uint16_t)((y + row) * 80 + col_byte), bits);
        }
    }
}

static void format_gfx_status(char *buf, int test_id, const char *badge) {
    char *p = append_str(buf, "T");
    p = append_uint(p, (uint32_t)(test_id + 1));
    p = append_str(p, " ");
    p = append_str(p, g_tests[test_id].short_name);
    p = append_str(p, " [");
    p = append_str(p, badge);
    p = append_str(p, "] ");
    if (g_paused) {
        p = append_str(p, "PAUSE");
    } else {
        uint8_t s = get_secs_left();
        if (s < 10u)
            *p++ = ' ';
        p = append_uint(p, s);
        p = append_str(p, "s  ");
    }
}

static void vbe_set_bank(uint16_t bank);

static void update_gfx_badge(void) {
    char buf[48];
    format_gfx_status(buf, g_cur_test, g_cur_badge);
    switch (g_cur_test) {
    case TEST_TEXT_03:
    case TEST_TEXT_80X50:
    case TEST_TEXT_80X43:
    case TEST_TEXT_SPLIT_PAN:
    case TEST_TEXT_PLANE2: {
        char line[80];
        char *p = append_str(line, " ");
        p = append_str(p, buf);
        p = append_str(p, "  [SPACE]Pause [</> ]Nav [ESC]List");
        /* For Plane-2 SR03 test, keep attr bit 3=0 (0x17) so row 0 uses ROM Bank 0 */
        uint8_t bar_attr = (g_cur_test == TEST_TEXT_PLANE2) ? 0x17u : 0x1Fu;
        txt_draw_str_pad(0, 0, 80, line, bar_attr);
        break;
    }
    case TEST_TEXT_40X25:
    case TEST_TEXT_40X30: {
        char line[44];
        char *p = append_str(line, " ");
        append_str(p, buf);
        const char *s = line;
        for (int i = 0; i < 40; i++) {
            uint8_t ch = *s ? (uint8_t)(*s++) : ' ';
            far_poke16(0xB800u, (uint16_t)(i * 2), (uint16_t)ch | 0x1F00u);
        }
        break;
    }
    case TEST_TEXT_07_MONO: {
        char line[80];
        char *p = append_str(line, " ");
        p = append_str(p, buf);
        p = append_str(p, "  [SPACE]Pause [</> ]Nav [ESC]List");
        for (int i = 0; i < 80; i++) {
            uint8_t ch = line[i] ? (uint8_t)line[i] : ' ';
            far_poke16(0xB000u, (uint16_t)(i * 2), (uint16_t)ch | 0x7000u);
            if (!line[i]) {
                for (int j = i + 1; j < 80; j++)
                    far_poke16(0xB000u, (uint16_t)(j * 2), 0x7020u);
                break;
            }
        }
        break;
    }
    case TEST_TEXT_PRESET:
        /* Scrolling text banners carry the status/timer smoothly */
        break;
    case TEST_TEXT_160X100: {
        /* 160x100: draw crisp top countdown progress bar on row y=2 (cyan when paused) */
        int secs = g_paused ? 0 : (int)get_secs_left();
        int bar_end = (secs > 0) ? (4 + ((secs * 150) / (int)(g_delay_secs ? g_delay_secs : 1u))) : 4;
        if (bar_end > 155) bar_end = 155;
        for (int col = 2; col < 78; col++) {
            int x0 = col * 2, x1 = col * 2 + 1;
            uint8_t c0 = g_paused ? 3u : ((x0 <= bar_end) ? 14u : 8u);
            uint8_t c1 = g_paused ? 3u : ((x1 <= bar_end) ? 14u : 8u);
            far_poke16(0xB800u, (uint16_t)((2 * 80 + col) * 2),
                       (uint16_t)(0xDDu | (((uint16_t)((c1 << 4) | c0)) << 8)));
        }
        break;
    }
    case TEST_CGA_04:
        gfx_draw_badge_cga4(4, 2, buf, 3u, 0u);
        break;
    case TEST_CGA_06:
        gfx_draw_badge_cga2(8, 2, buf);
        break;
    case TEST_EGA_0D:
    case TEST_EGA_AC12_AC14:
        gfx_draw_badge_planar16(0u, 40u, 8, 2, buf, 15u, 1u);
        break;
    case TEST_EGA_OE_WORD:
        gfx_draw_badge_oe_word(8, 2, buf, 15u, 1u);
        break;
    case TEST_EGA_0F:
        gfx_draw_badge_planar16(0x0000u, 80u, 8, 2, buf, 5u, 0u);
        gfx_draw_badge_planar16(0x8000u, 80u, 8, 2, buf, 5u, 0u);
        break;
    case TEST_EGA_SPLIT:
        gfx_draw_badge_planar16(0u, 80u, 8, 6, buf, 15u, 1u);
        break;
    case TEST_EGA_10:
        gfx_draw_badge_planar16(0x0000u, 80u, 8, 2, buf, 15u, 1u);
        gfx_draw_badge_planar16(0x8000u, 80u, 8, 2, buf, 15u, 1u);
        break;
    case TEST_VGA_12:
        gfx_draw_badge_planar16(0u, 80u, 8, 2, buf, 15u, 1u);
        break;
    case TEST_VGA_13:
    case TEST_VGA_PEL:
        gfx_draw_badge_8bpp_linear(320u, 4, 2, buf, 15u, 1u);
        break;
    case TEST_MODE_Q:
        gfx_draw_badge_8bpp_linear(256u, 4, 2, buf, 15u, 1u);
        break;
    case TEST_VGA_DW_PAL:
    case TEST_MODEX_200:
    case TEST_MODEX_240:
    case TEST_MODEX_STRETCH:
    case TEST_MODEX_400:
        gfx_draw_badge_modex(0u, 80u, 4, 2, buf, 15u, 1u);
        break;
    case TEST_MODEY_TRIPLE:
        gfx_draw_badge_modex(0x0000u, 80u, 4, 2, buf, 15u, 1u);
        gfx_draw_badge_modex(0x4000u, 80u, 4, 2, buf, 15u, 1u);
        gfx_draw_badge_modex(0x8000u, 80u, 4, 2, buf, 15u, 1u);
        break;
    case TEST_MODEX_360:
        gfx_draw_badge_modex(0u, 90u, 4, 2, buf, 15u, 1u);
        break;
    case TEST_SPLIT_PAN:
        /* Drawn inside stationary bottom HUD! */
        gfx_draw_badge_modex(0u, 160u, 8, 6, buf, 15u, 1u);
        break;
    case TEST_VGA_11:
        gfx_draw_badge_mode11(8, 2, buf);
        break;
    case TEST_VBE_0101_8BPP:
        if (g_vbe_slide_ok) {
            vbe_set_bank(0u);
            gfx_draw_badge_8bpp_linear(g_vbe_pitch, 8, 2, buf, 15u, 1u);
        }
        break;
    case TEST_VBE_0111_16BPP:
        if (g_vbe_slide_ok) {
            vbe_set_bank(0u);
            uint16_t fg = g_vbe_is_555 ? 0x7FFFu : 0xFFFFu;
            uint16_t bg = 0x0010u;
            const char *s = buf;
            for (int x = 8; *s; s++, x += 8) {
                uint16_t goff = (uint16_t)(g_font_off + (uint8_t)(*s) * 8u);
                for (int row = 0; row < 8; row++) {
                    uint8_t bits = far_peek8(g_font_seg, (uint16_t)(goff + row));
                    uint16_t dst = (uint16_t)((2 + row) * (uint32_t)g_vbe_pitch + (uint32_t)x * 2u);
                    for (int col = 0; col < 8; col++)
                        far_poke16(0xA000u, (uint16_t)(dst + col * 2),
                                   (bits & (0x80u >> col)) ? fg : bg);
                }
            }
        }
        break;
    }
}

/* --- Mode Setup + Static Pattern Drawing --- */
/* --- Shared Offscreen Text Background Builders (mirrored at seg:0x4000) --- */
static __attribute__((noinline)) void tbg_put(uint16_t seg, int idx, uint16_t cell) {
    far_poke16(seg, (uint16_t)(0x4000u + (uint16_t)idx * 2u), cell);
}

static __attribute__((noinline)) void tbg_init_box(uint16_t seg, int cols, int rows, uint8_t attr) {
    uint16_t hi = (uint16_t)attr << 8;
    far_memset16(seg, 0x4000u, 0x0720u, (uint16_t)(cols * rows));
    tbg_put(seg, 1 * cols + 0,          0x00C9u | hi);
    tbg_put(seg, 1 * cols + cols - 1,   0x00BBu | hi);
    tbg_put(seg, (rows - 1) * cols + 0,        0x00C8u | hi);
    tbg_put(seg, (rows - 1) * cols + cols - 1, 0x00BCu | hi);
    for (int c = 1; c < cols - 1; c++) {
        tbg_put(seg, 1 * cols + c,          0x00CDu | hi);
        tbg_put(seg, (rows - 1) * cols + c, 0x00CDu | hi);
    }
    for (int r = 2; r < rows - 1; r++) {
        tbg_put(seg, r * cols + 0,        0x00BAu | hi);
        tbg_put(seg, r * cols + cols - 1, 0x00BAu | hi);
    }
}

static __attribute__((noinline)) void tbg_puts(uint16_t seg, int cols, int row, int col,
                                               const char *s, uint8_t attr) {
    uint16_t hi = (uint16_t)attr << 8;
    int base = row * cols + col;
    for (int i = 0; s[i] && (col + i) < cols - 1; i++)
        tbg_put(seg, base + i, (uint16_t)(uint8_t)s[i] | hi);
}

static void setup_text_03_test(void) {
    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x0607u);

    g_vbe_buf[0] = 'V'; g_vbe_buf[1] = 'B'; g_vbe_buf[2] = 'E'; g_vbe_buf[3] = '2';
    uint16_t r0 = int10_vbe_query(0x4F00u, 0u, g_vbe_buf);
    int vbe_ok = (r0 == 0x004Fu && g_vbe_buf[0] == 'V' && g_vbe_buf[1] == 'E' &&
                  g_vbe_buf[2] == 'S' && g_vbe_buf[3] == 'A');
    uint16_t query_mode = 0x0117u;
    if (g_s3_loaded) {
        struct S3ApiRegs extv = { 0 };
        extv.eax = 6u;
        s3_call(&extv);
        if ((extv.edx >> 16) != 0u)
            query_mode = (uint16_t)(extv.edx >> 16);
    }
    uint32_t vbe_lfb = 0u;
    if (vbe_ok) {
        uint16_t r1 = int10_vbe_query(0x4F01u, query_mode, g_vbe_buf);
        if (r1 == 0x004Fu) {
            vbe_lfb = (uint32_t)g_vbe_buf[0x28] | ((uint32_t)g_vbe_buf[0x29] << 8)
                    | ((uint32_t)g_vbe_buf[0x2A] << 16) | ((uint32_t)g_vbe_buf[0x2B] << 24);
        } else {
            vbe_ok = 0;
        }
    }

    tbg_init_box(0xB800u, 80, 25, 0x1Bu);
    tbg_puts(0xB800u, 80, 3, 4, "16 FG x 8 BG Attribute Matrix:", 0x0Eu);
    for (int bg = 0; bg < 8; bg++) {
        for (int fg = 0; fg < 16; fg++) {
            uint16_t attr = (uint16_t)(((bg << 4) | fg) << 8);
            int idx = (4 + bg) * 80 + 4 + fg * 4;
            tbg_put(0xB800u, idx + 0, (uint16_t)(' ' | attr));
            tbg_put(0xB800u, idx + 1, (uint16_t)('A' | attr));
            tbg_put(0xB800u, idx + 2, (uint16_t)('a' | attr));
            tbg_put(0xB800u, idx + 3, (uint16_t)(' ' | attr));
        }
    }
    tbg_puts(0xB800u, 80, 13, 4, "BLINKING ATTRIBUTE TEST (0x80 bit in AC10 blink mode)", 0x9Eu);

    static const uint8_t cp437_sample[] = {
        0xB0, 0xB1, 0xB2, 0xDB, 0xDC, 0xDF, 0xDD, 0xDE, 0xFE, 0x07, 0x04, 0x0F, 0x01, 0x02, 0x03, 0
    };
    tbg_puts(0xB800u, 80, 15, 4, "CP437 Glyphs: ", 0x0Bu);
    for (int i = 0; cp437_sample[i]; i++)
        tbg_put(0xB800u, 15 * 80 + 18 + i * 2, (uint16_t)(cp437_sample[i] | 0x0F00u));

    tbg_puts(0xB800u, 80, 17, 4, "Hardware Blinking Cursor (CGA 0607h emu) -> [ ]", 0x0Au);

    char vbe_msg[72];
    char *vp = append_str(vbe_msg, "VBE 4F00/4F01 Query : ");
    if (vbe_ok && vbe_lfb != 0u) {
        vp = append_str(vp, "OK (Mode ");
        vp = append_hex16(vp, query_mode);
        vp = append_str(vp, "h LFB=");
        vp = append_hex32(vp, vbe_lfb);
        append_str(vp, ")");
    } else {
        append_str(vp, "UNAVAILABLE / ERR");
    }
    tbg_puts(0xB800u, 80, 19, 4, vbe_msg, (vbe_ok && vbe_lfb != 0u) ? 0x0Au : 0x4Fu);
    tbg_puts(0xB800u, 80, 21, 4, "640x400 Text Mode: 3D Half-Block Bouncing Ball (80x50 virtual res)", 0x07u);

    far_vram_copy(0xB800u, 0x0000u, 0x4000u, 80u * 25u * 2u);
    int10_set_cursor_pos(17u, 49u);

    build_ball_sprite(4, 4);
    init_ball_physics(2, 77 - g_ball_w, 4, 47 - g_ball_h, 22, 18);
}

static void setup_text_80x50_test(void) {
    int10_set_mode(0x03u);
    int10_set_8x8_font();
    int10_set_cursor_shape(0x0607u);

    tbg_init_box(0xB800u, 80, 50, 0x1Bu);
    tbg_puts(0xB800u, 80, 3, 4, "80x50 Text Mode (INT 10h AX=1112h 8x8 ROM Font, 640x400):", 0x0Eu);

    for (int bg = 0; bg < 8; bg++) {
        for (int fg = 0; fg < 16; fg++) {
            uint16_t attr = (uint16_t)(((bg << 4) | fg) << 8);
            for (int r = 0; r < 2; r++) {
                int idx = (5 + bg * 2 + r) * 80 + 4 + fg * 4;
                tbg_put(0xB800u, idx + 0, (uint16_t)(' ' | attr));
                tbg_put(0xB800u, idx + 1, (uint16_t)('#' | attr));
                tbg_put(0xB800u, idx + 2, (uint16_t)('+' | attr));
                tbg_put(0xB800u, idx + 3, (uint16_t)(' ' | attr));
            }
        }
    }
    for (int r = 23; r < 40; r++) {
        for (int c = 4; c < 76; c++) {
            uint8_t col = (uint8_t)(((r >> 1) ^ (c >> 2)) & 1 ? 1u : 8u);
            tbg_put(0xB800u, r * 80 + c, (uint16_t)(0xB1u | ((uint16_t)col << 8)));
        }
    }
    tbg_puts(0xB800u, 80, 42, 4, "80x50 Blinking Cursor Row 42 -> [ ]", 0x0Au);
    tbg_puts(0xB800u, 80, 44, 4, "BLINKING ROW IN 80x50 MODE", 0x9Eu);

    far_vram_copy(0xB800u, 0x0000u, 0x4000u, 80u * 50u * 2u);
    int10_set_cursor_pos(42u, 37u);

    build_ball_sprite(4, 6);
    init_ball_physics(2, 77 - g_ball_w, 4, 97 - g_ball_h, 22, 24);
}

/* Non-red banner background cycle (Blue, Green, Cyan, Magenta, Brown) */
static const uint8_t g_banner_bgs[5] = { 1u, 2u, 3u, 5u, 6u };

/* Update T5 0xB0 block phase identically across both 25-row halves so 25->0 wraps seamlessly */
static void update_text_preset_blocks(uint8_t phase) {
    for (int r = 0; r < 50; r++) {
        int pat_r = r % 25;
        if ((pat_r % 5) == 0)
            continue;
        uint8_t bg = g_banner_bgs[pat_r % 5];
        uint16_t attr_hi = (uint16_t)(((uint16_t)((bg << 4) | 0x0Fu)) << 8);
        for (int c = 1; c < 79; c++) {
            uint8_t ch = (((c + pat_r + 4 - (int)phase) & 3) == 0) ? 0xB0u : ' ';
            far_poke16(0xB800u, (uint16_t)((r * 80 + c) * 2), (uint16_t)(ch | attr_hi));
        }
    }
}

static void setup_text_preset_test(void) {
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x2000u);

    /* Fill 50 rows (2x25 rows) of seamless repeating banners in 0xB800:0000 */
    for (int r = 0; r < 50; r++) {
        int pat_r = r % 25;
        uint8_t bg = g_banner_bgs[pat_r % 5];
        uint8_t attr = (uint8_t)((bg << 4) | 0x0Fu);
        for (int c = 0; c < 80; c++) {
            uint8_t ch = ' ';
            if (c == 0 || c == 79) ch = 0xBAu;
            else if ((pat_r % 5) == 0 && c == 1) ch = 0xCDu;
            far_poke16(0xB800u, (uint16_t)((r * 80 + c) * 2), (uint16_t)(ch | ((uint16_t)attr << 8)));
        }
        if ((pat_r % 5) == 0) {
            char row_msg[76];
            char *p = append_str(row_msg, " T");
            p = append_uint(p, (uint32_t)(TEST_TEXT_PRESET + 1));
            p = append_str(p, " CRTC 0x08 PRESET ROW SCAN SMOOTH SCROLL  ROW=");
            p = append_uint(p, (uint32_t)pat_r);
            p = append_str(p, " [");
            p = append_str(p, g_cur_badge);
            p = append_str(p, "] ");
            for (int i = 0; row_msg[i] && (4 + i) < 78; i++)
                far_poke16(0xB800u, (uint16_t)((r * 80 + 4 + i) * 2),
                           (uint16_t)((uint8_t)row_msg[i] | (((uint16_t)attr << 8) & 0xF000u) | 0x0E00u));
        }
    }

    g_scroll_x = 0;
    g_t3_phase = 0;
    update_text_preset_blocks(g_t3_phase);
    outw(0x3D4u, 0x0008u);
    outw(0x3D4u, 0x000Cu);
    outw(0x3D4u, 0x000Du);
}

static void set_text_line_compare(uint16_t lc) {
    outw(0x3D4u, (uint16_t)(((lc & 0xFFu) << 8) | 0x18u));
    outb(0x3D4u, 0x07u);
    uint8_t cr07 = (uint8_t)((inb(0x3D5u) & ~0x10u) | ((lc & 0x100u) ? 0x10u : 0u));
    outb(0x3D5u, cr07);
    outb(0x3D4u, 0x09u);
    uint8_t cr09 = (uint8_t)((inb(0x3D5u) & ~0x40u) | ((lc & 0x200u) ? 0x40u : 0u));
    outb(0x3D5u, cr09);
}

static __attribute__((noinline)) void text_put_stride(uint16_t base_words, uint16_t stride,
                                                      int row, int col, uint8_t ch, uint8_t attr) {
    uint16_t off = (uint16_t)((base_words + (uint16_t)row * stride + (uint16_t)col) * 2u);
    far_poke16(0xB800u, off, (uint16_t)ch | ((uint16_t)attr << 8));
}

static __attribute__((noinline)) void text_str_stride(uint16_t base_words, uint16_t stride,
                                                      int row, int col, const char *s, uint8_t attr) {
    for (; *s; s++, col++)
        text_put_stride(base_words, stride, row, col, (uint8_t)*s, attr);
}

static void text_put_wide(uint16_t base_words, int row, int col, uint8_t ch, uint8_t attr) {
    text_put_stride(base_words, 160u, row, col, ch, attr);
}

static void text_str_wide(uint16_t base_words, int row, int col, const char *s, uint8_t attr) {
    text_str_stride(base_words, 160u, row, col, s, attr);
}

static __attribute__((noinline)) void setup_text_split_pan_test(void) {
    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x2000u);

    /* Virtual 160-column wide canvas (CRTC 0x13 = 80 words -> 160 chars/row) */
    outw(0x3D4u, 0x5013u);

    /* Enable AC10 bit 5 (PPM=1): suppress AC13 pel panning below Line Compare */
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x10u);
    uint8_t ac10 = inb(0x3C1u);
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x30u); /* AC10 | PAS */
    outb(0x3C0u, (uint8_t)(ac10 | 0x20u));

    /* Clear both 160x25 regions: 0x0000 (split curtain) & 0x1000 (panning background) */
    far_memset16(0xB800u, 0x0000u, 0x0720u, 0x2000u);

    /* --- Stationary Split-Screen Curtain at VRAM word offset 0x0000 (cols 0..79) --- */
    for (int r = 0; r < 25; r++) {
        uint8_t bg = (r == 0) ? 0x1Fu : 0x17u;
        for (int c = 0; c < 80; c++)
            text_put_wide(0x0000u, r, c, ' ', bg);
    }
    text_put_wide(0x0000u, 1, 0,  0xC9u, 0x1Bu);
    text_put_wide(0x0000u, 1, 79, 0xBBu, 0x1Bu);
    text_put_wide(0x0000u, 24, 0,  0xC8u, 0x1Bu);
    text_put_wide(0x0000u, 24, 79, 0xBCu, 0x1Bu);
    for (int c = 1; c < 79; c++) {
        text_put_wide(0x0000u, 1,  c, 0xCDu, 0x1Bu);
        text_put_wide(0x0000u, 24, c, 0xCDu, 0x1Bu);
    }
    for (int r = 2; r < 24; r++) {
        text_put_wide(0x0000u, r, 0,  0xBAu, 0x1Bu);
        text_put_wide(0x0000u, r, 79, 0xBAu, 0x1Bu);
    }
    text_str_wide(0x0000u, 3, 4,  "STATIONARY SPLIT-SCREEN CURTAIN (VRAM 0x0000, AC10 PPM = 1)", 0x1Eu);
    text_str_wide(0x0000u, 5, 4,  "CRTC 0x13 = 0x50 (160 cols/row)  |  Line Compare = 398 <-> 0", 0x1Fu);
    text_str_wide(0x0000u, 7, 4,  "This panel must stay rock-solid horizontally (no pel-pan leak)", 0x1Bu);
    text_str_wide(0x0000u, 8, 4,  "as it rises smoothly from scanline 398 -> 0 and back down.", 0x1Bu);
    text_str_wide(0x0000u, 11, 4, "Stationary Column Alignment Ruler (AC10 PPM Verification):", 0x1Au);
    text_str_wide(0x0000u, 12, 4, "|00       |10       |20       |30       |40       |50       |60       |", 0x1Fu);
    text_str_wide(0x0000u, 13, 4, "+---------+---------+---------+---------+---------+---------+---------+", 0x1Eu);
    for (int fg = 0; fg < 16; fg++) {
        uint8_t at = (uint8_t)(0x10u | (uint8_t)fg);
        for (int k = 0; k < 4; k++)
            text_put_wide(0x0000u, 16, 8 + fg * 4 + k, 0xDBu, at);
    }
    text_str_wide(0x0000u, 19, 4, "Above split line: Mode 03h 9-dot AC13 (8,0..7) smooth horizontal pan", 0x17u);
    text_str_wide(0x0000u, 21, 4, "Matches Tseng VDIAG.EXE Panning/Split Scrn Test register sequence.", 0x1Fu);

    /* --- Horizontally Panning Background at VRAM word offset 0x1000 (160x25, 80-col tile) --- */
    static const char pan_msg[] = "  PANNING/SPLIT SCRN TEST  *  AC13 9-DOT PEL PAN  *  CRTC 0x13=80  *  ";
    for (int r = 0; r < 25; r++) {
        uint8_t bg_idx = g_banner_bgs[r % 5];
        uint8_t attr_txt = (uint8_t)((bg_idx << 4) | 0x0Fu);
        uint8_t attr_rul = (uint8_t)((bg_idx << 4) | 0x0Eu);
        uint8_t attr_dim = (uint8_t)((bg_idx << 4) | 0x07u);
        for (int c = 0; c < 80; c++) {
            uint8_t ch, at;
            if ((r % 5) == 0) {
                if ((c % 10) == 0)      { ch = '|'; at = attr_rul; }
                else if ((c % 10) == 1) { ch = (uint8_t)('0' + (c / 10)); at = attr_rul; }
                else if ((c % 10) == 2) { ch = '0'; at = attr_rul; }
                else                    { ch = 0xCDu; at = attr_txt; }
            } else if ((r % 5) == 2) {
                int idx = (c + r * 3) % (int)(sizeof(pan_msg) - 1u);
                ch = (uint8_t)pan_msg[idx];
                at = attr_txt;
            } else {
                ch = (((c + r) & 3) == 0) ? 0xB1u : (((c % 10) == 0) ? 0xB3u : ' ');
                at = ((c % 10) == 0) ? attr_rul : attr_dim;
            }
            /* Duplicate across cols 0..79 and 80..159 so 80-col scroll wraps seamlessly */
            text_put_wide(0x1000u, r, c,      ch, at);
            text_put_wide(0x1000u, r, c + 80, ch, at);
        }
    }

    g_scroll_x = 0;
    g_split_lc = 398;
    g_scroll_dir = -1;

    outw(0x3D4u, 0x100Cu); /* Start = 0x1000 */
    outw(0x3D4u, 0x000Du);
    set_text_line_compare((uint16_t)g_split_lc);
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x33u); /* AC13 | PAS */
    outb(0x3C0u, 8u);    /* 9-dot 0px shift */
}

static void setup_text_160x100_test(void) {
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x2000u);
    int10_set_blink(0u);
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x30u);
    outb(0x3C0u, 0x04u); /* AC10: text, line graphics on, blink OFF (16-col bg) */
    outw(0x3D4u, 0x4309u); /* CRTC 0x09: max_scan = 3 (char_h = 4 -> 80x100 cells) */

    for (int y = 0; y < 100; y++) {
        for (int col = 0; col < 80; col++) {
            uint8_t c0 = bg_pixel(TEST_TEXT_160X100, col * 2, y);
            uint8_t c1 = bg_pixel(TEST_TEXT_160X100, col * 2 + 1, y);
            uint16_t cell = (uint16_t)(0xDDu | (((uint16_t)((c1 << 4) | c0)) << 8));
            far_poke16(0xB800u, (uint16_t)((y * 80 + col) * 2), cell);
        }
    }
    build_ball_sprite(8, 8);
    init_ball_physics(2, 157 - g_ball_w, 6, 97 - g_ball_h, 110, 85);
}

static void setup_cga_04_test(void) {
    int10_set_mode(0x04u);
    outb(0x3D9u, 0x30u);
    for (int y = 0; y < 200; y++) {
        uint16_t off = (uint16_t)(((y & 1) ? 0x2000u : 0u) + (y >> 1) * 80);
        for (int bx = 0; bx < 80; bx++) {
            int x = bx * 4;
            uint8_t b = 0;
            for (int k = 0; k < 4; k++)
                b = (uint8_t)((b << 2) | (bg_pixel(TEST_CGA_04, x + k, y) & 3u));
            far_poke8(0xB800u, (uint16_t)(off + bx), b);
        }
    }
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 197 - g_ball_h, 480, 360);
}

static void setup_cga_06_test(void) {
    int10_set_mode(0x06u);
    outb(0x3D9u, 0x0Fu);
    for (int y = 0; y < 200; y++) {
        uint16_t off = (uint16_t)(((y & 1) ? 0x2000u : 0u) + (y >> 1) * 80);
        for (int bx = 0; bx < 80; bx++) {
            int x = bx * 8;
            uint8_t b = 0;
            for (int k = 0; k < 8; k++)
                b = (uint8_t)((b << 1) | (bg_pixel(TEST_CGA_06, x + k, y) & 1u));
            far_poke8(0xB800u, (uint16_t)(off + bx), b);
        }
    }
    build_ball_sprite(24, 12);
    init_ball_physics(2, 637 - g_ball_w, 14, 197 - g_ball_h, 720, 320);
}

static __attribute__((noinline)) void draw_planar16_bg(int test_id, uint16_t base, int w, int h) {
    uint8_t row_buf[80];
    int cols = w >> 3;
    outw(0x3CEu, 0x0005u);
    outw(0x3CEu, 0x0001u);
    outw(0x3CEu, 0x0003u);
    outw(0x3CEu, 0xFF08u);
    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        for (int y = 0; y < h; y++) {
            for (int bx = 0; bx < cols; bx++) {
                int x = bx * 8;
                uint8_t b = 0;
                for (int k = 0; k < 8; k++) {
                    uint8_t c = bg_pixel(test_id, x + k, y);
                    b = (uint8_t)((b << 1) | ((c >> plane) & 1u));
                }
                row_buf[bx] = b;
            }
            far_memcpy_to(0xA000u, (uint16_t)(base + y * cols), row_buf, (uint16_t)cols);
        }
    }
}

static void draw_wm2_diag_box_12h(void) {
    /* Exercise Write Mode 2 (GC05=2) + Bit Mask (GC08) on Mode 12h X lines */
    outw(0x3C4u, 0x0F02u);
    outw(0x3CEu, 0x0205u);
    for (int i = 88; i < 464; i++) {
        int x1 = 60 + i;
        int x2 = 580 - i;
        uint16_t off1 = (uint16_t)(i * 80 + (x1 >> 3));
        uint16_t off2 = (uint16_t)(i * 80 + (x2 >> 3));
        outw(0x3CEu, (uint16_t)(0x0008u | ((0x80u >> (x1 & 7)) << 8)));
        (void)far_peek8(0xA000u, off1);
        far_poke8(0xA000u, off1, 14u);
        outw(0x3CEu, (uint16_t)(0x0008u | ((0x80u >> (x2 & 7)) << 8)));
        (void)far_peek8(0xA000u, off2);
        far_poke8(0xA000u, off2, 11u);
    }
    outw(0x3CEu, 0x0005u);
    outw(0x3CEu, 0xFF08u);
}

static uint8_t bg_pixel_ball(int test_id, int x, int y) {
    if (test_id == TEST_VGA_12 && y >= 88 && y < 464) {
        if (x == 60 + y) return 14u;
        if (x == 580 - y) return 11u;
    }
    return bg_pixel(test_id, x, y);
}

static void setup_ega_split_test(void) {
    int10_set_mode(0x0Du);
    setup_ega_split_regs();

    /* Clear 64KB across all 4 planes */
    outw(0x3CEu, 0x0005u);
    outw(0x3CEu, 0x0001u);
    outw(0x3CEu, 0x0003u);
    outw(0x3CEu, 0xFF08u);
    outw(0x3C4u, 0x0F02u);
    far_memset16(0xA000u, 0u, 0u, 32768u);

    /* Stationary 320x56 HUD at offset 0x0000 (stride = 80 bytes/row) */
    uint8_t row_buf[40];
    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        for (int y = 0; y < 56; y++) {
            for (int bx = 0; bx < 40; bx++) {
                uint8_t b = 0;
                for (int k = 0; k < 8; k++) {
                    int x = bx * 8 + k;
                    uint8_t c = (y <= 1 || y == 55 || x == 0 || x == 319) ? 15u
                              : ((y >= 20 && y < 48 && x >= 8 && x < 224) ? 0u : 1u);
                    if (y == 20 || y == 47 || x == 8 || x == 223) {
                        if (y >= 20 && y <= 47 && x >= 8 && x <= 223) c = 14u;
                    }
                    b = (uint8_t)((b << 1) | ((c >> plane) & 1u));
                }
                row_buf[bx] = b;
            }
            far_memcpy_to(0xA000u, (uint16_t)(y * 80), row_buf, 40u);
        }
    }

    /* Exercise Read Mode 1 (GC05=8, GC02=15, GC07=15):
       byte 0 has x=0 white(15) & x=1..7 white(15) since y=0 is all white -> 0xFF;
       byte (y=2, x=0..7) has x=0 white(15) & x=1..7 blue(1) -> 0x80 */
    outw(0x3CEu, 0x0805u);
    outw(0x3CEu, 0x0F02u);
    outw(0x3CEu, 0x0F07u);
    uint8_t rm1_top = far_peek8(0xA000u, 0u);
    uint8_t rm1_edge = far_peek8(0xA000u, 2u * 80u);
    int rm1_ok = (rm1_top == 0xFFu && rm1_edge == 0x80u);

    /* Exercise Write Mode 3 (GC05=3, GC00=Set/Reset, GC08=mask) diamond in HUD */
    outw(0x3C4u, 0x0F02u);
    outw(0x3CEu, 0x0305u);
    outw(0x3CEu, 0x0E00u); /* Yellow Set/Reset */
    outw(0x3CEu, 0xFF08u);
    for (int dy = -7; dy <= 7; dy++) {
        int hw = 7 - (dy < 0 ? -dy : dy);
        uint16_t mask = (uint16_t)(((0xFFu >> (7 - hw)) & 0xFFu) << (8 - hw));
        uint16_t off = (uint16_t)((34 + dy) * 80 + 30);
        (void)far_peek8(0xA000u, off);
        far_poke8(0xA000u, off, (uint8_t)(mask >> 8));
        (void)far_peek8(0xA000u, (uint16_t)(off + 1u));
        far_poke8(0xA000u, (uint16_t)(off + 1u), (uint8_t)(mask & 0xFFu));
    }

    /* Exercise ALU XOR (GC05=0, GC03=0x18) on a 16x16 box in HUD */
    outw(0x3CEu, 0x0005u);
    outw(0x3CEu, 0x0001u);
    outw(0x3CEu, 0x1803u); /* ALU = XOR */
    outw(0x3CEu, 0xFF08u);
    outw(0x3C4u, 0x0F02u);
    for (int y = 26; y < 42; y++) {
        for (int bx = 33; bx < 35; bx++) {
            uint16_t off = (uint16_t)(y * 80 + bx);
            (void)far_peek8(0xA000u, off);
            far_poke8(0xA000u, off, 0xAAu);
        }
    }
    outw(0x3CEu, 0x0003u);
    outw(0x3CEu, 0xFF08u);

    /* Exercise BT/BTS/BTR/BTC, SHLD/SHRD, and PUSH/POP on off-screen planar 0xA000:F000 */
    outw(0x3C4u, 0x0102u); /* Plane 0 */
    outw(0x3CEu, 0x0004u); /* Read Map Select = Plane 0 */
    outw(0x3CEu, 0x0005u); /* Read Mode 0, Write Mode 0 */
    int op_ok = pf_opcodes_selftest(0xF000u);
    outw(0x3C4u, 0x0F02u);

    const char *hud_msg = (rm1_ok && op_ok) ? "KEEN HUD RM1:OK OP:OK"
                        : (rm1_ok ? "KEEN HUD RM1:OK OP:ERR" : "KEEN HUD RM1:ERR");
    gfx_draw_badge_planar16(0u, 80u, 16, 28, hud_msg,
                            (rm1_ok && op_ok) ? 10u : 15u,
                            (rm1_ok && op_ok) ? 0u : 4u);

    /* Draw 640x144 scrolling playfield at offset 0x1200 (stride = 80 bytes/plane/row) */
    uint8_t wbuf[80];
    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        for (int y = 0; y < 144; y++) {
            for (int bx = 0; bx < 80; bx++) {
                uint8_t b = 0;
                for (int k = 0; k < 8; k++) {
                    uint8_t c = bg_pixel(TEST_EGA_SPLIT, bx * 8 + k, y);
                    b = (uint8_t)((b << 1) | ((c >> plane) & 1u));
                }
                wbuf[bx] = b;
            }
            far_memcpy_to(0xA000u, (uint16_t)(0x1200u + y * 80), wbuf, 80u);
        }
    }

    g_scroll_x = 0;
    g_scroll_dir = 1;
    set_ega_split_scroll(0);
    build_ball_sprite(14, 14);
    init_ball_physics(4, 315 - g_ball_w, 4, 140 - g_ball_h, 480, 360);
}

static void apply_ac12_ac14(uint8_t ac12, uint8_t ac14) {
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x32u); /* AC12 | PAS */
    outb(0x3C0u, ac12 & 0x0Fu);
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x34u); /* AC14 | PAS */
    outb(0x3C0u, ac14 & 0x0Fu);
}

static void setup_ega_ac12_ac14_test(void) {
    int10_set_mode(0x0Du);
    /* Program 4 distinct 16-color DAC banks (0..63) */
    outb(0x3C8u, 0u);
    for (int bank = 0; bank < 4; bank++) {
        for (int i = 0; i < 16; i++) {
            uint8_t r = 0, g = 0, b = 0;
            uint8_t v = (uint8_t)((i * 63) / 15);
            if (i == 15) { r = 63; g = 63; b = 63; }
            else if (i == 0) { r = 0; g = 0; b = 0; }
            else if (bank == 0) { r = v; g = (uint8_t)(v >> 1); b = (uint8_t)(i * 2); }
            else if (bank == 1) { r = (uint8_t)(i * 2); g = (uint8_t)(v >> 1); b = v; }
            else if (bank == 2) { r = (uint8_t)(i * 2); g = v; b = (uint8_t)(v >> 2); }
            else                { r = v; g = (uint8_t)(i * 2); b = v; }
            outb(0x3C9u, r);
            outb(0x3C9u, g);
            outb(0x3C9u, b);
        }
    }
    /* Identity AC[0..15] = 0..15 and enable P54S (AC10 |= 0x80 -> 0x81) */
    for (int i = 0; i < 16; i++) {
        (void)inb(0x3DAu);
        outb(0x3C0u, (uint8_t)i);
        outb(0x3C0u, (uint8_t)i);
    }
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x30u);
    outb(0x3C0u, 0x81u); /* P54S = 1 */
    apply_ac12_ac14(0x0Fu, 0u);

    draw_planar16_bg(TEST_EGA_AC12_AC14, 0u, 320, 200);
    g_hack_phase = 0u;
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 197 - g_ball_h, 480, 360);
}
static void setup_ega_0d_test(void) {
    int10_set_mode(0x0Du);
    draw_planar16_bg(TEST_EGA_0D, 0u, 320, 200);
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 197 - g_ball_h, 480, 360);
}

static void setup_ega_0f_test(void) {
    int10_set_mode(0x0Fu);
    draw_planar16_bg(TEST_EGA_0F, 0x0000u, 640, 350);
    draw_planar16_bg(TEST_EGA_0F, 0x8000u, 640, 350);
    /* Stamp framed Mode 0Fh description banner onto both pages (Planes 0+2 bright = 0x05) */
    gfx_draw_badge_planar16(0x0000u, 80u, 16, 84, "MODE 0Fh 640x350 MONO PLANAR (P0+P2, 0x3B4/3BA, 2 PAGES)", 5u, 0u);
    gfx_draw_badge_planar16(0x8000u, 80u, 16, 84, "MODE 0Fh 640x350 MONO PLANAR (P0+P2, 0x3B4/3BA, 2 PAGES)", 5u, 0u);
    g_active_page = 0u;
    int10_set_page(0u);
    build_ball_sprite(22, 18);
    init_ball_physics(2, 637 - g_ball_w, 96, 347 - g_ball_h, 760, 500);
}

static void setup_ega_oe_word_test(void) {
    int10_set_mode(0x0Du);
    /* Configure CRTC Word Mode (CR17=A3h: Word MA<<1, AW=1 MA15->bit0, CR13=14h) */
    outb(0x3D4u, 0x11u);
    uint8_t cr11 = inb(0x3D5u);
    outw(0x3D4u, (uint16_t)(((cr11 & 0x7Fu) << 8) | 0x11u));
    outw(0x3D4u, 0x1413u);
    outw(0x3D4u, 0x0014u);
    outw(0x3D4u, 0xA317u);
    outw(0x3D4u, (uint16_t)(((cr11 | 0x80u) << 8) | 0x11u));

    /* Configure Host Odd/Even CPU steering (GC05=10h, GC06=07h, SR04=02h) */
    outw(0x3CEu, 0x0001u);
    outw(0x3CEu, 0x0003u);
    outw(0x3CEu, 0xFF08u);
    outw(0x3CEu, 0x1005u);
    outw(0x3CEu, 0x0706u);
    outw(0x3C4u, 0x0204u);

    for (int pair = 0; pair < 2; pair++) {
        outw(0x3C4u, pair ? 0x0C02u : 0x0302u);
        for (int y = 0; y < 200; y++) {
            for (int bx = 0; bx < 40; bx++) {
                uint8_t be = 0u, bo = 0u;
                for (int k = 0; k < 8; k++) {
                    uint8_t c = bg_pixel(TEST_EGA_OE_WORD, bx * 8 + k, y);
                    be = (uint8_t)((be << 1) | ((c >> (pair * 2)) & 1u));
                    bo = (uint8_t)((bo << 1) | ((c >> (pair * 2 + 1)) & 1u));
                }
                far_poke16(0xA000u, (uint16_t)(y * 80 + bx * 2),
                           (uint16_t)be | ((uint16_t)bo << 8));
            }
        }
    }

    /* Verify Odd/Even readback on off-screen word 0xFA00 */
    outw(0x3C4u, 0x0302u); outw(0x3CEu, 0x0004u);
    far_poke16(0xA000u, 0xFA00u, 0xCC33u);
    int oe_ok = (far_peek16(0xA000u, 0xFA00u) == 0xCC33u);
    outw(0x3C4u, 0x0C02u); outw(0x3CEu, 0x0204u);
    far_poke16(0xA000u, 0xFA02u, 0xAA55u);
    oe_ok = oe_ok && (far_peek16(0xA000u, 0xFA02u) == 0xAA55u);
    gfx_draw_badge_oe_word(8, 184, oe_ok ? "HOST ODD/EVEN + CR17 WORD MA<<1: OK"
                                         : "HOST ODD/EVEN + CR17 WORD: ERR",
                           oe_ok ? 10u : 15u, oe_ok ? 0u : 4u);

    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 180 - g_ball_h, 480, 340);
}

static void setup_vga_dw_pal_test(void) {
    struct S3ApiRegs r = { 0 };
    uint16_t ds;
    __asm__ volatile("movw %%ds, %0" : "=r"(ds));

    int10_set_mode(0x13u);
    load_256_palette();

    /* Exercise AH=12h BL=31h AL=01h: custom 256-color DAC must survive INT 10h AX=0013h */
    r.eax = 0x1201u; r.ebx = 0x0031u;
    int10_call(&r, ds);
    int10_set_mode(0x13u);
    r.eax = 0x1015u; r.ebx = 208u;
    int10_call(&r, ds);
    int bl31_ok = (((r.edx >> 8) & 0x3Fu) == 10u);
    r.eax = 0x1200u; r.ebx = 0x0031u;
    int10_call(&r, ds);

    /* Draw 320x200 background in linear Chain-4, then unchain (SR04=06h) while leaving
       CR14=40h (DW=1) active without rewriting VRAM -> tests sync_chain4_to_planar(MA<<2)
       and crtc_ma_to_vram(DW=1) simultaneously! */
    for (int y = 0; y < 200; y++) {
        uint16_t row = (uint16_t)(y * 320);
        for (int x = 0; x < 320; x++)
            far_poke8(0xA000u, (uint16_t)(row + x), bg_pixel(TEST_VGA_DW_PAL, x, y));
    }
    outw(0x3C4u, 0x0604u); /* Unchain to Mode Y while keeping CR14=0x40 DW=1! */

    gfx_draw_badge_modex(0u, 80u, 8, 184,
                         bl31_ok ? "BL=31h:OK  C4->DW:OK  [COLOR]"
                                 : "BL=31h:ERR C4->DW:OK",
                         bl31_ok ? 10u : 15u, bl31_ok ? 0u : 4u);
    g_hack_phase = 0u;
    g_dac_rot = (uint8_t)bl31_ok;
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 180 - g_ball_h, 520, 360);
}

static void setup_ega_10_test(void) {
    int10_set_mode(0x10u);
    draw_planar16_bg(TEST_EGA_10, 0x0000u, 640, 350);
    draw_planar16_bg(TEST_EGA_10, 0x8000u, 640, 350);
    g_active_page = 0u;
    int10_set_page(0u);
    build_ball_sprite(22, 18);
    init_ball_physics(2, 637 - g_ball_w, 14, 347 - g_ball_h, 760, 520);
}

static void setup_vga_12_test(void) {
    int10_set_mode(0x12u);
    draw_planar16_bg(TEST_VGA_12, 0u, 640, 480);
    draw_wm2_diag_box_12h();
    build_ball_sprite(24, 24);
    init_ball_physics(2, 637 - g_ball_w, 14, 477 - g_ball_h, 780, 580);
}

static void setup_vga_13_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    for (int y = 0; y < 200; y++) {
        uint16_t row = (uint16_t)(y * 320);
        for (int x = 0; x < 320; x++)
            far_poke8(0xA000u, (uint16_t)(row + x), bg_pixel(TEST_VGA_13, x, y));
    }
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 197 - g_ball_h, 520, 390);
}

static void write_rainbow_dac(uint8_t rot) {
    fill_rainbow_buf(rot);
    outb(0x3C8u, 16u);
    outsb_rep(0x3C9u, g_dac_buf, 384u);
}

static void setup_vga_pel_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    g_dac_rot = 0u;
    g_hack_phase = 0u;
    g_pel_mask_cur = 0xFFu;
    outb(0x3C6u, 0xFFu);
    for (int y = 0; y < 200; y++) {
        uint16_t row = (uint16_t)(y * 320);
        for (int x = 0; x < 320; x++)
            far_poke8(0xA000u, (uint16_t)(row + x), bg_pixel(TEST_VGA_PEL, x, y));
    }
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 197 - g_ball_h, 520, 390);
}

static void setup_mode_q_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_mode_q_256();
    for (int y = 0; y < 256; y++) {
        uint16_t row = (uint16_t)(y * 256);
        for (int x = 0; x < 256; x++)
            far_poke8(0xA000u, (uint16_t)(row + x), bg_pixel(TEST_MODE_Q, x, y));
    }
    build_ball_sprite(12, 12);
    init_ball_physics(2, 253 - g_ball_w, 14, 253 - g_ball_h, 460, 390);
}

static __attribute__((noinline)) void draw_modex_bg(int test_id, uint16_t base, uint16_t stride, int w, int h) {
    uint8_t row_buf[160];
    int qcols = w >> 2;
    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        for (int y = 0; y < h; y++) {
            for (int q = 0; q < qcols; q++)
                row_buf[q] = bg_pixel(test_id, q * 4 + plane, y);
            far_memcpy_to(0xA000u, (uint16_t)(base + y * stride), row_buf, (uint16_t)qcols);
        }
    }
}

static void setup_modex_200_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_modex_200();
    draw_modex_bg(TEST_MODEX_200, 0u, 80u, 320, 200);
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 197 - g_ball_h, 520, 390);
}

static void setup_modey_triple_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_modex_200();
    draw_modex_bg(TEST_MODEY_TRIPLE, 0x0000u, 80u, 320, 200);

    /* Copy Page 0 (0x0000) -> Page 1 (0x4000) & Page 2 (0x8000) using Write Mode 1 latch copy
       (Preserve GC05 bit 6 = 0x40 256-color shift mode on real VGA hardware!) */
    outw(0x3C4u, 0x0F02u); /* all 4 planes */
    outw(0x3CEu, 0x4105u); /* Write Mode 1 + 256-col shift */
    far_vram_copy(0xA000u, 0x4000u, 0x0000u, 16000u);
    far_vram_copy(0xA000u, 0x8000u, 0x0000u, 16000u);
    outw(0x3CEu, 0x4005u); /* restore Write Mode 0 + 256-col shift */

    g_active_page = 0u;
    outw(0x3D4u, 0x000Cu);
    outw(0x3D4u, 0x000Du);
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 197 - g_ball_h, 540, 410);
}

static void setup_split_pan_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_modex_200();
    setup_split_pan_regs();

    /* Clear 64KB across all 4 planes */
    outw(0x3C4u, 0x0F02u);
    far_memset16(0xA000u, 0u, 0u, 32768u);

    /* Draw 320x56 stationary HUD at offset 0x0000 (stride = 160 bytes/plane) */
    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        for (int y = 0; y < 56; y++) {
            uint16_t roff = (uint16_t)(y * 160);
            for (int x = plane; x < 320; x += 4) {
                uint8_t c = 1u;
                if (y <= 1 || y == 55 || x == 0 || x == 319) {
                    c = 15u;
                } else if (y >= 20 && y < 48) {
                    /* 3 Viking portrait / stat boxes */
                    int box = x / 106;
                    int bx = x % 106;
                    if (bx >= 8 && bx < 98) {
                        if (bx == 8 || bx == 97 || y == 20 || y == 47)
                            c = 14u;
                        else if (bx < 36)
                            c = (uint8_t)((box == 0) ? 4u : ((box == 1) ? 2u : 9u));
                        else if (y >= 28 && y < 34 && bx >= 42 && bx < 90)
                            c = 10u; /* HP bar */
                        else if (y >= 38 && y < 42 && bx >= 42 && bx < 78)
                            c = 11u;
                        else
                            c = 0u;
                    }
                }
                far_poke8(0xA000u, (uint16_t)(roff + (x >> 2)), c);
            }
        }
    }

    /* Draw 640x144 scrolling top playfield at offset 0x2400 (stride = 160 bytes/plane) */
    draw_modex_bg(TEST_SPLIT_PAN, 0x2400u, 160u, 640, 144);

    g_scroll_x = 0;
    g_scroll_dir = 1;
    set_split_scroll(0);

    build_ball_sprite(14, 14);
    init_ball_physics(4, 315 - g_ball_w, 4, 140 - g_ball_h, 520, 380);
}

static void setup_modex_240_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_modex_240();
    draw_modex_bg(TEST_MODEX_240, 0u, 80u, 320, 240);
    build_ball_sprite(16, 16);
    init_ball_physics(2, 317 - g_ball_w, 14, 237 - g_ball_h, 520, 420);
}

static __attribute__((noinline)) void setup_modex_stretch_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_modex_240();
    draw_modex_bg(TEST_MODEX_240, 0u, 80u, 320, 240);
    /* Bright yellow marker at y=59 (bottom edge at max 4x zoom CRTC 0x09 = 7 -> 60 lines) */
    outw(0x3C4u, 0x0F02u);
    far_memset(0xA000u, (uint16_t)(59u * 80u), 14u, 80u);
    g_scroll_x = 1;
    g_hack_phase = 0u;
    build_ball_sprite(14, 14);
    init_ball_physics(2, 317 - g_ball_w, 14, 57 - g_ball_h, 520, 260);
}

static void setup_modex_360_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_modex_360x240();
    draw_modex_bg(TEST_MODEX_360, 0u, 90u, 360, 240);
    build_ball_sprite(16, 16);
    init_ball_physics(2, 357 - g_ball_w, 14, 237 - g_ball_h, 560, 420);
}

static void setup_modex_400_test(void) {
    int10_set_mode(0x13u);
    load_256_palette();
    enter_modex_400();
    draw_modex_bg(TEST_MODEX_400, 0u, 80u, 320, 400);
    build_ball_sprite(16, 20);
    init_ball_physics(2, 317 - g_ball_w, 14, 397 - g_ball_h, 520, 640);
}

static void setup_text_40x25_test(void) {
    int10_set_scanlines(2u);
    int10_set_mode(0x01u);
    int10_set_cursor_shape(0x0607u);

    tbg_init_box(0xB800u, 40, 25, 0x1Bu);
    tbg_puts(0xB800u, 40, 3, 3, "Mode 01h 40x25 (320x400, 8x16):", 0x0Eu);

    for (int bg = 0; bg < 8; bg++) {
        for (int fg = 0; fg < 16; fg++) {
            uint16_t attr = (uint16_t)(((bg << 4) | fg) << 8);
            tbg_put(0xB800u, (5 + bg) * 40 + 4 + fg * 2 + 0, (uint16_t)('A' | attr));
            tbg_put(0xB800u, (5 + bg) * 40 + 4 + fg * 2 + 1, (uint16_t)('#' | attr));
        }
    }
    tbg_puts(0xB800u, 40, 15, 4, "BLINKING 40-COL ATTRIBUTE TEST", 0x9Eu);

    uint16_t bda_ch = far_peek8(0x0040u, 0x0085u);
    tbg_puts(0xB800u, 40, 17, 4,
             (bda_ch == 16u) ? "BDA 0485h char_h=16 : OK" : "BDA 0485h char_h!=16: ERR",
             (bda_ch == 16u) ? 0x0Au : 0x4Fu);
    tbg_puts(0xB800u, 40, 19, 4, "40x25 HW Cursor -> [ ]", 0x0Bu);

    far_vram_copy(0xB800u, 0x0000u, 0x4000u, 40u * 25u * 2u);
    int10_set_cursor_pos(19u, 24u);

    build_ball_sprite(3, 4);
    init_ball_physics(2, 37 - g_ball_w, 4, 47 - g_ball_h, 16, 18);
}

static void setup_text_80x43_test(void) {
    int10_set_scanlines(1u);
    int10_set_mode(0x03u);
    int10_set_8x8_font();
    int10_set_cursor_shape(0x0607u);

    tbg_init_box(0xB800u, 80, 43, 0x1Bu);
    tbg_puts(0xB800u, 80, 3, 4, "80x43 Text Mode (350-Scanline EGA/VGA: AH=12h BL=30h AL=01h + AX=1112h):", 0x0Eu);

    outb(0x3D4u, 0x12u);
    uint8_t cr12 = inb(0x3D5u);
    outb(0x3D4u, 0x07u);
    uint8_t cr07 = inb(0x3D5u);
    uint16_t vde43 = (uint16_t)cr12 | (((uint16_t)cr07 & 0x02u) << 7) | (((uint16_t)cr07 & 0x40u) << 3);
    int ok43 = (far_peek8(0x0040u, 0x0084u) == 42u && far_peek8(0x0040u, 0x0085u) == 8u && vde43 == 343u);
    tbg_puts(0xB800u, 80, 5, 4,
             ok43 ? "BDA/CRTC Check: Rows=43 (0x484=42), Font=8x8, VDE=343 (CR12=57h) -> OK"
                  : "BDA/CRTC Check: UNEXPECTED ROW/FONT/VDE!=343 -> ERR",
             ok43 ? 0x0Au : 0x4Fu);

    for (int bg = 0; bg < 8; bg++) {
        for (int fg = 0; fg < 16; fg++) {
            uint16_t attr = (uint16_t)(((bg << 4) | fg) << 8);
            int idx = (7 + bg * 2) * 80 + 4 + fg * 4;
            tbg_put(0xB800u, idx + 0, (uint16_t)(' ' | attr));
            tbg_put(0xB800u, idx + 1, (uint16_t)('4' | attr));
            tbg_put(0xB800u, idx + 2, (uint16_t)('3' | attr));
            tbg_put(0xB800u, idx + 3, (uint16_t)(' ' | attr));
        }
    }
    for (int r = 24; r < 36; r++) {
        for (int c = 4; c < 76; c++) {
            uint8_t col = (uint8_t)(((r >> 1) ^ (c >> 2)) & 1 ? 1u : 8u);
            tbg_put(0xB800u, r * 80 + c, (uint16_t)(0xB1u | ((uint16_t)col << 8)));
        }
    }
    tbg_puts(0xB800u, 80, 38, 4, "80x43 Blinking Cursor Row 38 -> [ ]", 0x0Au);
    tbg_puts(0xB800u, 80, 40, 4, "Row 41: Bottom double border sits on Row 42 (350-line 4:3, no clip)", 0x0Fu);

    far_vram_copy(0xB800u, 0x0000u, 0x4000u, 80u * 43u * 2u);
    int10_set_cursor_pos(38u, 37u);

    build_ball_sprite(4, 5);
    init_ball_physics(2, 77 - g_ball_w, 4, 83 - g_ball_h, 22, 22);
}

/*
 * Reprogram Sequencer and Graphics Controller registers to expose Plane 2
 * (character generator font RAM) as a linear 64 KB byte array at 0xA000:0000
 * while in text mode, then restore normal Odd/Even Plane 0+1 character/attribute
 * access at 0xB800:0000 in `plane2_end_access()`.
 */
static __attribute__((noinline)) void plane2_begin_access(void) {
    outw(0x3C4u, 0x0402u); /* SR02: Plane 2 write enable */
    outw(0x3C4u, 0x0704u); /* SR04: Sequential addressing */
    outw(0x3CEu, 0x0204u); /* GC04: Read Map = Plane 2 */
    outw(0x3CEu, 0x0005u); /* GC05: Write Mode 0, Odd/Even off */
    outw(0x3CEu, 0x0406u); /* GC06: Map 0xA0000-0xAFFFF, chain off */
}

static __attribute__((noinline)) void plane2_end_access(void) {
    outw(0x3C4u, 0x0302u); /* SR02: Planes 0+1 */
    outw(0x3C4u, 0x0304u); /* SR04: Odd/Even text */
    outw(0x3CEu, 0x0004u); /* GC04: Read Map 0 */
    outw(0x3CEu, 0x1005u); /* GC05: Odd/Even text */
    outw(0x3CEu, 0x0E06u); /* GC06: Map 0xB8000-0xBFFFF */
}

static void plane2_write_anim_glyph(uint8_t phase) {
    static const uint8_t wave[16] = {
        0x18, 0x3C, 0x66, 0xC3, 0x99, 0x3C, 0x7E, 0xFF,
        0xFF, 0x7E, 0x3C, 0x99, 0xC3, 0x66, 0x3C, 0x18
    };
    plane2_begin_access();
    /* IBM VGA Font Block 1 (SR03 = 0x04) lives at Plane 2 offset 0x4000 (16 KB) */
    uint16_t base = (uint16_t)(0x4000u + 0x84u * 32u);
    for (int y = 0; y < 16; y++)
        far_poke8(0xA000u, (uint16_t)(base + y), wave[(y + phase) & 15]);
    plane2_end_access();
}

static void setup_text_plane2_test(void) {
    static const uint8_t custom_glyphs[4][16] = {
        /* 0x80: Bold hollow diamond */
        { 0x18,0x3C,0x66,0xC3,0x81,0x81,0xC3,0x66,0x3C,0x18,0x00,0x18,0x3C,0x7E,0x3C,0x18 },
        /* 0x81: Diagonal barber stripes */
        { 0xE0,0x70,0x38,0x1C,0x0E,0x07,0x83,0xC1,0xE0,0x70,0x38,0x1C,0x0E,0x07,0x83,0xC1 },
        /* 0x82: Brick wall tile */
        { 0xFF,0x80,0x80,0x80,0xFF,0x08,0x08,0x08,0xFF,0x80,0x80,0x80,0xFF,0x08,0x08,0x08 },
        /* 0x83: Target crosshair */
        { 0x18,0x18,0x3C,0x66,0xC3,0x99,0xBD,0xFF,0xFF,0xBD,0x99,0xC3,0x66,0x3C,0x18,0x18 }
    };

    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x2000u);

    /* Copy ROM Block 0 (0x0000) -> Block 1 (0x4000) via direct 0xA0000 Plane-2 access */
    plane2_begin_access();
    far_vram_copy(0xA000u, 0x4000u, 0x0000u, 8192u);
    for (int g = 0; g < 3; g++) {
        uint16_t off = (uint16_t)(0x4000u + (0x80u + (uint16_t)g) * 32u);
        far_memcpy_to(0xA000u, off, custom_glyphs[g], 16u);
    }
    plane2_end_access();
    /* Also upload glyph 0x83 via 0xB8000 sequential Plane-2 window (GC06=0x0C, e.g. Future Crew YO.EXE) */
    outw(0x3CEu, 0x0C06u); /* GC06: 0xB8000 window, Chain O/E off, text */
    outw(0x3CEu, 0x0005u); /* GC05: Write Mode 0, Odd/Even off */
    outw(0x3C4u, 0x0604u); /* SR04: Sequential addressing */
    outw(0x3CEu, 0x0204u); /* GC04: Read Map = Plane 2 */
    outw(0x3C4u, 0x0402u); /* SR02: Plane 2 write enable */
    far_memcpy_to(0xB800u, (uint16_t)(0x4000u + 0x83u * 32u), custom_glyphs[3], 16u);
    plane2_end_access();
    plane2_write_anim_glyph(0u);

    /* SR03 = 0x04: Bank B (attr bit 3 = 0) = Block 0 (ROM), Bank A (attr bit 3 = 1) = Block 1 (Custom) */
    outw(0x3C4u, 0x0403u);

    /* Border using attr bit 3 = 0 (0x13) so ROM box-drawing chars come from Bank 0 */
    tbg_init_box(0xB800u, 80, 25, 0x13u);
    tbg_puts(0xB800u, 80, 3,  4, "Direct Plane-2 0xA0000 Font RAM + SR03 Dual 512-Glyph Banks:", 0x06u);
    tbg_puts(0xB800u, 80, 6,  4, "Bank 0 (attr bit3=0, ROM CP437 80h..84h): ", 0x07u);
    tbg_puts(0xB800u, 80, 8,  4, "Bank 1 (attr bit3=1, Plane-2 Custom)    : ", 0x07u);

    for (int g = 0; g < 5; g++) {
        uint8_t ch = (uint8_t)(0x80u + g);
        tbg_put(0xB800u, 6 * 80 + 46 + g * 4, (uint16_t)(ch | 0x0700u));
        tbg_put(0xB800u, 8 * 80 + 46 + g * 4, (uint16_t)(ch | 0x0E00u));
    }
    tbg_puts(0xB800u, 80, 11, 4, "Live Animated Plane-2 Tile (0x84 Bank 1) + Static Custom Tiles:", 0x03u);

    for (int r = 13; r < 19; r++) {
        for (int c = 4; c < 76; c++) {
            uint8_t ch = (uint8_t)(0x80u + ((c + r) % 5));
            uint8_t attr = (uint8_t)(0x09u + ((c + r) % 7));
            tbg_put(0xB800u, r * 80 + c, (uint16_t)(ch | ((uint16_t)attr << 8)));
        }
    }
    tbg_puts(0xB800u, 80, 21, 4, "Same char codes 0x80..0x84 render differently in Bank 0 vs Bank 1!", 0x02u);

    far_vram_copy(0xB800u, 0x0000u, 0x4000u, 80u * 25u * 2u);
    g_hack_phase = 0u;

    build_ball_sprite(4, 4);
    init_ball_physics(2, 77 - g_ball_w, 4, 47 - g_ball_h, 22, 18);
}

static void text_40x30_update_or_sprite(uint8_t phase) {
    /* Exercise Plane-2 hardware ALU OR (GC03 = 0x10) compositing a moving 8x8 star
       over the base brick tile (0x80 -> 0x84), matching Tiny Demo's Update_Sprite_Hardware(). */
    static const uint8_t star[8] = { 0x18, 0x3C, 0x7E, 0xFF, 0xFF, 0x7E, 0x3C, 0x18 };
    plane2_begin_access();
    uint16_t src = (uint16_t)(0x80u * 32u);
    uint16_t dst = (uint16_t)(0x84u * 32u);
    for (int y = 0; y < 8; y++)
        far_poke8(0xA000u, (uint16_t)(dst + y), far_peek8(0xA000u, (uint16_t)(src + y)));
    outw(0x3CEu, 0x1003u); /* GC03 = 0x10 (ALU OR with Plane-2 latches) */
    for (int y = 0; y < 8; y++) {
        uint8_t s = star[(y + phase) & 7];
        (void)far_peek8(0xA000u, (uint16_t)(dst + y));
        far_poke8(0xA000u, (uint16_t)(dst + y), s);
    }
    outw(0x3CEu, 0x0003u);
    plane2_end_access();
}

static __attribute__((noinline)) void setup_text_40x30_test(void) {
    static const uint16_t crtc_40x30[14] = {
        0x0011u, 0x0D06u, 0x2E07u, 0x0008u, 0x8709u, 0x000Au, 0x070Bu,
        0xEA10u, 0x8E11u, 0xDF12u, 0x1513u, 0x1F14u, 0xE715u, 0x0616u
    };
    static const uint8_t custom_tiles[4][8] = {
        { 0xFF, 0x81, 0x81, 0x99, 0x99, 0x81, 0x81, 0xFF }, /* 0x80: framed block */
        { 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55 }, /* 0x81: fine dither */
        { 0x18, 0x3C, 0x66, 0xC3, 0xC3, 0x66, 0x3C, 0x18 }, /* 0x82: diamond tile */
        { 0xE0, 0x70, 0x38, 0x1C, 0x0E, 0x07, 0x83, 0xC1 }  /* 0x83: diagonal stripe */
    };
    static const uint8_t dac_idx[16] = { 0,1,2,3,4,5,20,7,56,57,58,59,60,61,62,63 };
    static const uint8_t pal_40x30[16][3] = {
        { 0, 0, 4},{ 4,10,28},{ 6,28,16},{ 8,38,44},{36, 8,18},{32,12,44},{46,26, 8},{44,46,52},
        {14,18,28},{16,32,60},{18,56,30},{24,60,63},{60,22,26},{58,28,60},{63,56,18},{63,63,63}
    };

    int10_set_scanlines(2u);
    int10_set_mode(0x01u);

    /* Apply Tiny Demo's 40x30 (320x240 @ 60Hz) double-scanned CRTC/Seq/AC registers */
    for (int i = 0; i < 14; i++)
        outw(0x3D4u, crtc_40x30[i]);
    outw(0x3D4u, 0xA317u);
    outb(0x3C2u, (uint8_t)(inb(0x3CCu) & 0xF3u)); /* 25 MHz pixel clock */
    outw(0x3C4u, 0x0901u); /* SR01=09h: 8-dot chars, clock/2 */
    outw(0x3C4u, 0x0003u);
    outw(0x3C4u, 0x0204u);
    outw(0x3CEu, 0x1005u);
    outw(0x3CEu, 0x0E06u);

    /* AC10=24h: PPM=1 (stationary split below Line Compare) + blink OFF (16-color bg) */
    (void)inb(0x3DAu);
    outb(0x3C0u, 0x33u); outb(0x3C0u, 0x08u);
    outb(0x3C0u, 0x30u); outb(0x3C0u, 0x24u);

    /* Load custom 16-color VGA text palette via EGA->DAC slots */
    for (int i = 0; i < 16; i++) {
        outb(0x3C8u, dac_idx[i]);
        outb(0x3C9u, pal_40x30[i][0]);
        outb(0x3C9u, pal_40x30[i][1]);
        outb(0x3C9u, pal_40x30[i][2]);
    }

    /* Upload 8x8 ROM font + custom tile glyphs 0x80..0x83 into Plane 2 (0xA0000) */
    plane2_begin_access();
    for (int ch = 0; ch < 256; ch++) {
        uint16_t src_off = (uint16_t)(g_font_off + (uint16_t)ch * 8u);
        uint16_t dst_off = (uint16_t)((uint16_t)ch * 32u);
        for (int y = 0; y < 8; y++)
            far_poke8(0xA000u, (uint16_t)(dst_off + y), far_peek8(g_font_seg, (uint16_t)(src_off + y)));
    }
    for (int g = 0; g < 4; g++)
        far_memcpy_to(0xA000u, (uint16_t)((0x80u + (uint16_t)g) * 32u), custom_tiles[g], 8u);
    plane2_end_access();
    text_40x30_update_or_sprite(0u);

    far_memset16(0xB800u, 0x0000u, 0x0720u, 0x1000u);

    /* --- Stationary Split-Screen Panel at VRAM 0x0000 (rows 0..21 -> screen rows 8..29) --- */
    for (int r = 0; r < 22; r++) {
        uint8_t at = (r == 0) ? 0x1Fu : 0x17u;
        for (int c = 0; c < 40; c++)
            text_put_stride(0x0000u, 42u, r, c, ' ', at);
    }
    text_put_stride(0x0000u, 42u, 1,  0, 0xC9u, 0x1Bu);
    text_put_stride(0x0000u, 42u, 1, 39, 0xBBu, 0x1Bu);
    text_put_stride(0x0000u, 42u, 21, 0, 0xC8u, 0x1Bu);
    text_put_stride(0x0000u, 42u, 21, 39, 0xBCu, 0x1Bu);
    for (int c = 1; c < 39; c++) {
        text_put_stride(0x0000u, 42u, 1,  c, 0xCDu, 0x1Bu);
        text_put_stride(0x0000u, 42u, 21, c, 0xCDu, 0x1Bu);
    }
    for (int r = 2; r < 21; r++) {
        text_put_stride(0x0000u, 42u, r, 0,  0xBAu, 0x1Bu);
        text_put_stride(0x0000u, 42u, r, 39, 0xBAu, 0x1Bu);
    }
    text_str_stride(0x0000u, 42u, 3,  2, "40x30 TILE-MAP TEXT (320x240 4:3)", 0x1Eu);
    text_str_stride(0x0000u, 42u, 5,  2, "CR09=87h DBLSCAN  CR13=15h (42w)", 0x1Fu);
    text_str_stride(0x0000u, 42u, 6,  2, "SR01=09h 8-DOT    AC10=24h PPM+BG", 0x1Bu);
    text_str_stride(0x0000u, 42u, 8,  2, "Top 8 rows: 2D CR08+AC13 scroll", 0x1Au);
    text_str_stride(0x0000u, 42u, 9,  2, "Split LC=128 (y=64), bottom fixed", 0x1Fu);
    text_str_stride(0x0000u, 42u, 11, 2, "16-Color BG (blink OFF, AC10=24h):", 0x17u);
    for (int bg = 0; bg < 16; bg++) {
        uint8_t at = (uint8_t)((bg << 4) | ((bg < 8) ? 15 : 0));
        text_put_stride(0x0000u, 42u, 12, 4 + bg * 2,     0x82u, at);
        text_put_stride(0x0000u, 42u, 12, 4 + bg * 2 + 1, ' ',   at);
    }
    text_str_stride(0x0000u, 42u, 15, 2, "Plane-2 ALU OR Sprite -> [   ]", 0x1Eu);
    text_put_stride(0x0000u, 42u, 15, 29, 0x84u, 0x5Eu);
    text_str_stride(0x0000u, 42u, 17, 2, "8x8 Square HW Cursor  -> [ ]", 0x1Au);
    text_str_stride(0x0000u, 42u, 19, 2, "Bottom Border = Row 29 (y=239)", 0x1Fu);

    /* Position 8x8 solid square cursor at split-panel row 17, col 28 (stride 42) */
    uint16_t cpos = (uint16_t)(17u * 42u + 28u);
    outw(0x3D4u, (uint16_t)(((cpos >> 8) << 8) | 0x0Eu));
    outw(0x3D4u, (uint16_t)(((cpos & 0xFFu) << 8) | 0x0Fu));

    /* --- 2D Smoothly Scrolling Tile-Map at VRAM 0x0500 (42 cols x 20 rows, 8x8 tile period) --- */
    for (int r = 0; r < 20; r++) {
        for (int c = 0; c < 42; c++) {
            uint8_t pr = (uint8_t)(r & 7);
            uint8_t pc = (uint8_t)(c & 7);
            uint8_t tile = (uint8_t)(0x80u + (((pr >> 1) ^ (pc >> 1)) & 3u));
            uint8_t bg = (uint8_t)(8u + (((r >> 1) + (c >> 2)) & 7u));
            if (bg == 12u) bg = 9u; /* keep red/coral backgrounds reserved for errors */
            uint8_t fg = (uint8_t)(((pr + pc) & 3u) + 1u);
            if (pr == 0u || pc == 0u) { tile = 0x80u; fg = 14u; bg = 1u; }
            text_put_stride(0x0500u, 42u, r, c, tile, (uint8_t)((bg << 4) | fg));
        }
    }

    g_scroll_x = 0;
    g_split_lc = 0; /* reused as 2D scroll_y for T9 */
    g_hack_phase = 0u;

    /* Line Compare = 128 -> split_y = (128+1)/2 = 64 (top 8 rows scroll, bottom 22 stationary) */
    outw(0x3D4u, 0x8018u);
    outw(0x3D4u, 0x2E07u);
    outw(0x3D4u, 0x050Cu);
    outw(0x3D4u, 0x000Du);
}

static void m11_print_line(uint8_t row, const char *s) {
    int10_set_cursor_pos(row, 4u);
    while (*s)
        int10_teletype((uint8_t)(*s++), 1u);
}

static void setup_vga_11_test(void) {
    int10_set_mode(0x11u);
    /* Write Plane 0 only so Planes 1..3 remain 0 under IBM VPT SR02/AC12=0Fh */
    outw(0x3C4u, 0x0102u);
    uint8_t row_buf[80];
    for (int y = 0; y < 480; y++) {
        for (int bx = 0; bx < 80; bx++) {
            uint8_t b = 0;
            for (int k = 0; k < 8; k++)
                b = (uint8_t)((b << 1) | (bg_pixel(TEST_VGA_11, bx * 8 + k, y) & 1u));
            row_buf[bx] = b;
        }
        far_memcpy_to(0xA000u, (uint16_t)(y * 80), row_buf, 80u);
    }

    /* Clear & populate framed graphics console window (rows 3..11, cols 4..43) via AH=06h + AH=0Eh */
    int10_scroll(0x06u, 0u, 0x00u, 3u, 4u, 11u, 43u);
    m11_print_line(3u, "MODE 11h 640x480 2-COLOR BIOS SCROLL");
    m11_print_line(4u, "------------------------------------");
    m11_print_line(5u, "Exercises Mode 11h VPT (2-color) and");
    m11_print_line(6u, "INT 10h AH=06h/07h + AH=0Eh in gfx.");
    m11_print_line(8u, "Scroll line 00 (UP via AH=06h)");
    m11_print_line(9u, "Scroll line 01 (UP via AH=06h)");
    m11_print_line(10u, "Scroll line 02 (UP via AH=06h)");
    m11_print_line(11u, "Scroll line 03 (UP via AH=06h)");

    g_m11_line_num = 4u;
    g_hack_phase = 0u;
    build_ball_sprite(24, 24);
    init_ball_physics(4, 635 - g_ball_w, 210, 475 - g_ball_h, 760, 540);
}

static void setup_text_07_mono_test(void) {
    int10_set_scanlines(2u);
    int10_set_mode(0x07u);
    int10_set_cursor_shape(0x0607u);

    tbg_init_box(0xB000u, 80, 25, 0x07u);
    tbg_puts(0xB000u, 80, 3,  4, "Mode 07h Monochrome Text (0xB0000 VRAM, 0x3B4/0x3BA CRTC):", 0x0Fu);
    tbg_puts(0xB000u, 80, 6,  4, "Normal Video (0x07)         : Standard MDA white on black", 0x07u);
    tbg_puts(0xB000u, 80, 8,  4, "High Intensity (0x0F)       : Bright monochrome foreground", 0x0Fu);
    tbg_puts(0xB000u, 80, 10, 4, "Reverse Video (0x70)        : Black text on white background", 0x70u);
    tbg_puts(0xB000u, 80, 12, 4, "Underlined (0x01)           : MDA underline via CRTC 0x14", 0x01u);
    tbg_puts(0xB000u, 80, 14, 4, "Bright Underlined (0x09)    : High-intensity underlined text", 0x09u);
    tbg_puts(0xB000u, 80, 16, 4, "Blinking Normal (0x87)      : Attribute bit 7 blink test", 0x87u);
    tbg_puts(0xB000u, 80, 19, 4, "Mode 07h Blinking Cursor -> [ ]", 0x0Fu);

    far_vram_copy(0xB000u, 0x0000u, 0x4000u, 80u * 25u * 2u);
    int10_set_cursor_pos(19u, 33u);

    build_ball_sprite(4, 4);
    init_ball_physics(2, 77 - g_ball_w, 4, 47 - g_ball_h, 22, 18);
}

/*
 * Incremental bounding-box sphere updater for standard 40/80-column text modes:
 *   Each character cell is split vertically into two half-rows using CP437 upper
 *   half-block `0xDF` (foreground = top half, background = bottom half), giving
 *   80x50 (or 80x86 / 80x100) effective vertical ball motion. Because hardware
 *   blink (`AC10` bit 3) is active in standard text tests, background colors `8..15`
 *   would blink instead of showing bright colors, so `c_bot` is mapped to `0..7`.
 */
static __attribute__((noinline)) void ball_dirty_box(int ox, int oy, int nx, int ny,
                                                     int *x0, int *x1, int *y0, int *y1) {
    *x0 = (ox >= 0 && ox < nx) ? ox : nx;
    *x1 = (ox >= 0 && ox > nx) ? ox + g_ball_w - 1 : nx + g_ball_w - 1;
    *y0 = (oy >= 0 && oy < ny) ? oy : ny;
    *y1 = (oy >= 0 && oy > ny) ? oy + g_ball_h - 1 : ny + g_ball_h - 1;
}

static void update_text_frame(uint16_t seg, int cols, int mono, int nx, int ny) {
    int c0, c1, hy0, hy1;
    ball_dirty_box(g_old_bx[0], g_old_by[0], nx, ny, &c0, &c1, &hy0, &hy1);
    int r0 = hy0 >> 1;
    int r1 = hy1 >> 1;

    for (int r = r0; r <= r1; r++) {
        for (int c = c0; c <= c1; c++) {
            int cell_i = r * cols + c;
            uint16_t orig = far_peek16(seg, (uint16_t)(0x4000u + (uint16_t)cell_i * 2u));
            int in_top = (c >= nx && c < nx + g_ball_w && (r * 2) >= ny && (r * 2) < ny + g_ball_h);
            int in_bot = (c >= nx && c < nx + g_ball_w && (r * 2 + 1) >= ny && (r * 2 + 1) < ny + g_ball_h);
            uint8_t top_i = in_top ? g_ball_sprite[((r * 2) - ny) * g_ball_w + (c - nx)] : 0xFFu;
            uint8_t bot_i = in_bot ? g_ball_sprite[((r * 2 + 1) - ny) * g_ball_w + (c - nx)] : 0xFFu;

            if (top_i == 0xFFu && bot_i == 0xFFu) {
                far_poke16(seg, (uint16_t)(cell_i * 2), orig);
            } else if (mono) {
                uint8_t top_on = (top_i != 0xFFu && top_i > 70u);
                uint8_t bot_on = (bot_i != 0xFFu && bot_i > 70u);
                uint8_t hi = (top_on && top_i > 160u) || (bot_on && bot_i > 160u);
                uint8_t ch = (top_on && bot_on) ? 0xDBu : (top_on ? 0xDFu : (bot_on ? 0xDCu : ' '));
                uint8_t at = hi ? 0x0Fu : 0x07u;
                far_poke16(seg, (uint16_t)(cell_i * 2), (uint16_t)ch | ((uint16_t)at << 8));
            } else {
                uint8_t orig_bg = (uint8_t)((orig >> 12) & 0x07u);
                uint8_t c_top = (top_i != 0xFFu) ? dither_ball_16(top_i, c, r * 2) : orig_bg;
                uint8_t c_bot = (bot_i != 0xFFu) ? dither_ball_16(bot_i, c, r * 2 + 1) : orig_bg;
                /* Use half-block 0xDF: fg = top pixel, bg = bottom pixel (clamp bg to 0..7 to avoid blink) */
                if (c_bot > 7u) c_bot = (c_bot == 14u) ? 6u : ((c_bot == 12u) ? 4u : ((c_bot == 15u) ? 7u : (c_bot & 7u)));
                uint16_t cell = (uint16_t)(0xDFu | (((uint16_t)((c_bot << 4) | c_top)) << 8));
                far_poke16(seg, (uint16_t)(cell_i * 2), cell);
            }
        }
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void update_mode11_frame(int nx, int ny) {
    int x0, x1, y0, y1;
    ball_dirty_box(g_old_bx[0], g_old_by[0], nx, ny, &x0, &x1, &y0, &y1);
    int bx0 = x0 >> 3, bx1 = x1 >> 3;
    int bcols = bx1 - bx0 + 1;
    int rows = y1 - y0 + 1;
    if (bcols > 9) bcols = 9;
    if (rows > 56) rows = 56;

    for (int ry = 0; ry < rows; ry++) {
        int y = y0 + ry;
        for (int bc = 0; bc < bcols; bc++) {
            int px = (bx0 + bc) * 8;
            uint8_t b = 0;
            for (int k = 0; k < 8; k++) {
                int x = px + k;
                uint8_t c;
                if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                    uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                    c = (inten != 0xFFu) ? dither_ball_cga2(inten, x, y) : bg_pixel(TEST_VGA_11, x, y);
                } else {
                    c = bg_pixel(TEST_VGA_11, x, y);
                }
                b = (uint8_t)((b << 1) | (c & 1u));
            }
            g_planar_scratch[0][ry * 9 + bc] = b;
        }
    }
    outw(0x3C4u, 0x0102u);
    for (int ry = 0; ry < rows; ry++) {
        uint16_t dst = (uint16_t)((y0 + ry) * 80 + bx0);
        far_memcpy_to(0xA000u, dst, &g_planar_scratch[0][ry * 9], (uint16_t)bcols);
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void update_text_160x100_frame(int nx, int ny) {
    int x0, x1, y0, y1;
    ball_dirty_box(g_old_bx[0], g_old_by[0], nx, ny, &x0, &x1, &y0, &y1);
    int c0 = x0 >> 1, c1 = x1 >> 1;

    for (int y = y0; y <= y1; y++) {
        for (int col = c0; col <= c1; col++) {
            int px0 = col * 2, px1 = px0 + 1;
            uint8_t col0, col1;
            if (px0 >= nx && px0 < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (px0 - nx)];
                col0 = (inten != 0xFFu) ? dither_ball_16(inten, px0, y) : bg_pixel(TEST_TEXT_160X100, px0, y);
            } else {
                col0 = bg_pixel(TEST_TEXT_160X100, px0, y);
            }
            if (px1 >= nx && px1 < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (px1 - nx)];
                col1 = (inten != 0xFFu) ? dither_ball_16(inten, px1, y) : bg_pixel(TEST_TEXT_160X100, px1, y);
            } else {
                col1 = bg_pixel(TEST_TEXT_160X100, px1, y);
            }
            far_poke16(0xB800u, (uint16_t)((y * 80 + col) * 2),
                       (uint16_t)(0xDDu | (((uint16_t)((col1 << 4) | col0)) << 8)));
        }
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void update_cga4_frame(int nx, int ny) {
    int x0, x1, y0, y1;
    ball_dirty_box(g_old_bx[0], g_old_by[0], nx, ny, &x0, &x1, &y0, &y1);
    int bx0 = x0 >> 2, bx1 = x1 >> 2;

    for (int y = y0; y <= y1; y++) {
        uint16_t off = (uint16_t)(((y & 1) ? 0x2000u : 0u) + (y >> 1) * 80);
        for (int bx = bx0; bx <= bx1; bx++) {
            int px = bx * 4;
            uint8_t b = 0;
            for (int k = 0; k < 4; k++) {
                int x = px + k;
                uint8_t col;
                if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                    uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                    col = (inten != 0xFFu) ? dither_ball_cga4(inten, x, y) : bg_pixel(TEST_CGA_04, x, y);
                } else {
                    col = bg_pixel(TEST_CGA_04, x, y);
                }
                b = (uint8_t)((b << 2) | (col & 3u));
            }
            far_poke8(0xB800u, (uint16_t)(off + bx), b);
        }
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void update_cga2_frame(int nx, int ny) {
    int x0, x1, y0, y1;
    ball_dirty_box(g_old_bx[0], g_old_by[0], nx, ny, &x0, &x1, &y0, &y1);
    int bx0 = x0 >> 3, bx1 = x1 >> 3;

    for (int y = y0; y <= y1; y++) {
        uint16_t off = (uint16_t)(((y & 1) ? 0x2000u : 0u) + (y >> 1) * 80);
        for (int bx = bx0; bx <= bx1; bx++) {
            int px = bx * 8;
            uint8_t b = 0;
            for (int k = 0; k < 8; k++) {
                int x = px + k;
                uint8_t col;
                if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                    uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                    col = (inten != 0xFFu) ? dither_ball_cga2(inten, x, y) : bg_pixel(TEST_CGA_06, x, y);
                } else {
                    col = bg_pixel(TEST_CGA_06, x, y);
                }
                b = (uint8_t)((b << 1) | (col & 1u));
            }
            far_poke8(0xB800u, (uint16_t)(off + bx), b);
        }
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void update_planar16_rect(int test_id, uint16_t base, uint16_t stride,
                                   int ox, int oy, int nx, int ny) {
    int x0, x1, y0, y1;
    ball_dirty_box(ox, oy, nx, ny, &x0, &x1, &y0, &y1);
    int bx0 = x0 >> 3, bx1 = x1 >> 3;
    int bcols = bx1 - bx0 + 1;
    int rows = y1 - y0 + 1;
    if (bcols > 9) bcols = 9;
    if (rows > 56) rows = 56;

    for (int plane = 0; plane < 4; plane++) {
        for (int ry = 0; ry < rows; ry++) {
            int y = y0 + ry;
            for (int bc = 0; bc < bcols; bc++) {
                int px = (bx0 + bc) * 8;
                uint8_t pbyte = 0;
                for (int k = 0; k < 8; k++) {
                    int x = px + k;
                    uint8_t c;
                    if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                        uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                        c = (inten != 0xFFu)
                          ? ((test_id == TEST_EGA_0F) ? dither_ball_mono0f(inten, x, y) : dither_ball_16(inten, x, y))
                          : bg_pixel_ball(test_id, x, y);
                    } else {
                        c = bg_pixel_ball(test_id, x, y);
                    }
                    pbyte = (uint8_t)((pbyte << 1) | ((c >> plane) & 1u));
                }
                g_planar_scratch[0][ry * 9 + bc] = pbyte;
            }
        }
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        for (int ry = 0; ry < rows; ry++) {
            uint16_t dst = (uint16_t)(base + (y0 + ry) * stride + bx0);
            far_memcpy_to(0xA000u, dst, &g_planar_scratch[0][ry * 9], (uint16_t)bcols);
        }
    }
}

static void update_linear_256_frame(int test_id, uint16_t stride, int nx, int ny) {
    int ox = g_old_bx[0], oy = g_old_by[0];
    int x0, x1, y0, y1;
    ball_dirty_box(ox, oy, nx, ny, &x0, &x1, &y0, &y1);

    for (int y = y0; y <= y1; y++) {
        uint16_t roff = (uint16_t)(y * stride);
        for (int x = x0; x <= x1; x++) {
            uint8_t col;
            if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                col = (inten != 0xFFu) ? color_ball_256(inten) : bg_pixel(test_id, x, y);
            } else if (ox >= 0 && x >= ox && x < ox + g_ball_w && y >= oy && y < oy + g_ball_h) {
                col = bg_pixel(test_id, x, y);
            } else {
                continue;
            }
            far_poke8(0xA000u, (uint16_t)(roff + x), col);
        }
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void update_oe_word_rect(int ox, int oy, int nx, int ny) {
    int x0, x1, y0, y1;
    ball_dirty_box(ox, oy, nx, ny, &x0, &x1, &y0, &y1);
    int bx0 = x0 >> 3, bx1 = x1 >> 3;
    int bcols = bx1 - bx0 + 1;
    int rows = y1 - y0 + 1;
    if (bcols > 7) bcols = 7;
    if (rows > 36) rows = 36;

    for (int pair = 0; pair < 2; pair++) {
        outw(0x3C4u, pair ? 0x0C02u : 0x0302u);
        for (int ry = 0; ry < rows; ry++) {
            int y = y0 + ry;
            for (int bc = 0; bc < bcols; bc++) {
                int px = (bx0 + bc) * 8;
                uint8_t be = 0u, bo = 0u;
                for (int k = 0; k < 8; k++) {
                    int x = px + k;
                    uint8_t c;
                    if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                        uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                        c = (inten != 0xFFu) ? dither_ball_16(inten, x, y) : bg_pixel(TEST_EGA_OE_WORD, x, y);
                    } else {
                        c = bg_pixel(TEST_EGA_OE_WORD, x, y);
                    }
                    be = (uint8_t)((be << 1) | ((c >> (pair * 2)) & 1u));
                    bo = (uint8_t)((bo << 1) | ((c >> (pair * 2 + 1)) & 1u));
                }
                far_poke16(0xA000u, (uint16_t)(y * 80 + (bx0 + bc) * 2),
                           (uint16_t)be | ((uint16_t)bo << 8));
            }
        }
    }
}

static void update_modex_256_rect(int test_id, uint16_t base, uint16_t stride,
                                    int ox, int oy, int nx, int ny) {
    int x0, x1, y0, y1;
    ball_dirty_box(ox, oy, nx, ny, &x0, &x1, &y0, &y1);
    int dw = (test_id == TEST_VGA_DW_PAL);

    for (int plane = 0; plane < 4; plane++) {
        outw(0x3C4u, (uint16_t)(0x0002u | (1u << (plane + 8))));
        int sx = x0 + ((plane - (x0 & 3)) & 3);
        for (int y = y0; y <= y1; y++) {
            uint16_t roff = (uint16_t)(base + y * stride);
            for (int x = sx; x <= x1; x += 4) {
                uint8_t col;
                if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                    uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                    col = (inten != 0xFFu) ? color_ball_256(inten) : bg_pixel(test_id, x, y);
                } else if (ox >= 0 && x >= ox && x < ox + g_ball_w && y >= oy && y < oy + g_ball_h) {
                    col = bg_pixel(test_id, x, y);
                } else {
                    continue;
                }
                uint16_t ma = (uint16_t)(roff + (x >> 2));
                uint16_t off = dw ? (uint16_t)((ma << 2) | ((ma >> 12) & 3u)) : ma;
                far_poke8(0xA000u, off, col);
            }
        }
    }
}

static void wait_display_active(void) {
    for (uint32_t t = 0; t < 60000u; t++) {
        if ((inb(0x3DAu) & 0x08u) == 0u)
            break;
    }
}

static void step_scroll_pos_pingpong(void) {
    g_scroll_x += g_scroll_dir;
    if (g_scroll_x >= 319) {
        g_scroll_x = 319;
        g_scroll_dir = -1;
    } else if (g_scroll_x <= 0) {
        g_scroll_x = 0;
        g_scroll_dir = 1;
    }
}

/*
 * Two-stage VGA hardware scroll programming (used identically on Native and Scaled):
 *   On real IBM/S3 VGA CRTC hardware (and S3S2SCAL's VBlank latch emulation),
 *   Start Address High/Low (`CRTC 0x0C/0x0D`) is buffered and latched at the start
 *   of vertical retrace (vblank rising edge), whereas Pel Panning (`AC13`) and
 *   Preset Row Scan (`CRTC 0x08`) take effect during vertical blank for the
 *   upcoming frame. Writing `0x0C/0x0D` during active display before `wait_vblank()`
 *   and `AC13`/`CRTC 0x08` right after `wait_vblank()` aligns both on the same frame
 *   and directly regression-tests real-world two-stage scrollers (Keen, Lollypop).
 */
static void prepare_scroll_start(void) {
    uint16_t start;
    if (g_cur_test == TEST_TEXT_PRESET) {
        g_scroll_x++;
        if (g_scroll_x >= 25 * 16) g_scroll_x = 0;
        start = (uint16_t)((g_scroll_x >> 4) * 80);
    } else if (g_cur_test == TEST_TEXT_SPLIT_PAN) {
        g_scroll_x++;
        if (g_scroll_x >= 80 * 9) g_scroll_x = 0;
        start = (uint16_t)(0x1000u + (uint16_t)(g_scroll_x / 9));
    } else if (g_cur_test == TEST_TEXT_40X30) {
        g_scroll_x = (g_scroll_x + 1) & 63;
        g_split_lc = (g_split_lc + 1) & 63;
        start = (uint16_t)(0x0500u + (uint16_t)(g_split_lc >> 3) * 42u + (uint16_t)(g_scroll_x >> 3));
    } else if (g_cur_test == TEST_EGA_SPLIT) {
        step_scroll_pos_pingpong();
        start = (uint16_t)(0x1200u + ((uint16_t)g_scroll_x >> 3));
    } else if (g_cur_test == TEST_SPLIT_PAN) {
        step_scroll_pos_pingpong();
        start = (uint16_t)(0x2400u + ((uint16_t)g_scroll_x >> 2));
    } else {
        return;
    }
    wait_display_active();
    vga_set_start_addr(start);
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

static uint16_t vbe_pack16(uint32_t r5, uint32_t g6, uint32_t b5) {
    return g_vbe_is_555
         ? (uint16_t)(((r5 & 31u) << 10) | (((g6 >> 1) & 31u) << 5) | (b5 & 31u))
         : (uint16_t)(((r5 & 31u) << 11) | ((g6 & 63u) << 5) | (b5 & 31u));
}

static void vbe_show_unavail_msg(const char *msg) {
    g_vbe_slide_ok = 0u;
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x2000u);
    txt_fill_rect(0, 0, 24, 79, ' ', 0x07u);
    txt_draw_box(9, 10, 15, 69, 0x1Eu);
    txt_fill_rect(10, 11, 14, 68, ' ', 0x1Fu);
    txt_draw_str(11, 14, msg, 0x1Eu);
    txt_draw_str(13, 14, "Check XMS (HIMEMX) and VBE virt (default ON).", 0x1Bu);
}

static void vbe_write_dac_bgrx(uint16_t start, uint16_t count) {
    if (vbe_call_bios(0x4F09u, 0u, count, start, (uint16_t)(uintptr_t)g_vbe_buf) != 0x004Fu) {
        outb(0x3C8u, (uint8_t)start);
        for (uint16_t i = 0u; i < count; i++) {
            outb(0x3C9u, g_vbe_buf[i * 4u + 2u]);
            outb(0x3C9u, g_vbe_buf[i * 4u + 1u]);
            outb(0x3C9u, g_vbe_buf[i * 4u + 0u]);
        }
    }
}

static void vbe_load_sphere_pal(void) {
    for (int i = 0; i < 32; i++) {
        uint8_t r, g, b;
        sphere_dac_entry(i, &r, &g, &b);
        g_vbe_buf[i * 4 + 0] = b;
        g_vbe_buf[i * 4 + 1] = g;
        g_vbe_buf[i * 4 + 2] = r;
        g_vbe_buf[i * 4 + 3] = 0u;
    }
    vbe_write_dac_bgrx(208u, 32u);
}

static void vbe_set_pal_ramp(uint8_t rot) {
    for (uint16_t i = 0u; i < 64u; i++) {
        uint8_t ph = (uint8_t)((i + rot) & 63u);
        uint8_t p2 = (uint8_t)((ph + 21u) & 63u);
        uint8_t p3 = (uint8_t)((ph + 42u) & 63u);
        uint8_t r6 = (ph < 32u) ? (uint8_t)(ph * 2u) : (uint8_t)((63u - ph) * 2u);
        uint8_t g6 = (p2 < 32u) ? (uint8_t)(p2 * 2u) : (uint8_t)((63u - p2) * 2u);
        uint8_t b6 = (p3 < 32u) ? (uint8_t)(p3 * 2u) : (uint8_t)((63u - p3) * 2u);
        g_vbe_buf[i * 4u + 0u] = b6;
        g_vbe_buf[i * 4u + 1u] = g6;
        g_vbe_buf[i * 4u + 2u] = r6;
        g_vbe_buf[i * 4u + 3u] = 0u;
    }
    vbe_write_dac_bgrx(128u, 64u);
}

static uint16_t color_ball_16bpp(uint8_t inten) {
    uint32_t r6, g6, b6;
    if (inten < 96u) {
        r6 = 10u + ((uint32_t)inten * 48u) / 96u;
        g6 = (uint32_t)inten / 16u;
        b6 = (uint32_t)inten / 16u;
    } else if (inten < 192u) {
        uint32_t k = (uint32_t)inten - 96u;
        r6 = 58u + (k * 5u) / 96u;
        g6 = 6u + (k * 48u) / 96u;
        b6 = 6u + (k * 24u) / 96u;
    } else {
        uint32_t k = (uint32_t)inten - 192u;
        r6 = 63u;
        g6 = 54u + (k * 9u) / 62u;
        b6 = 30u + (k * 33u) / 62u;
    }
    if (r6 > 63u) r6 = 63u;
    if (g6 > 63u) g6 = 63u;
    if (b6 > 63u) b6 = 63u;
    return vbe_pack16(r6 >> 1, g6, b6 >> 1);
}

static uint8_t vbe_0101_bg(uint32_t x, uint32_t y) {
    if (x == 0u || x == 639u || y == 0u || y == 479u || y == 13u) return 15u;
    if (y < 13u) return 1u;
    if (y >= 340u && y < 440u) return (uint8_t)(128u + ((x >> 3) & 63u));
    if (y >= 444u && y < 476u) return (uint8_t)(16u + (x * 15u) / 639u);
    if (((x * 3u) >> 2) == y || (((639u - x) * 3u) >> 2) == y) return 14u;
    return (((x >> 5) ^ (y >> 5)) & 1u) ? 19u : 21u;
}

static uint16_t vbe_0111_bg(uint32_t x, uint32_t y) {
    if (x == 0u || x == 639u || y == 0u || y == 479u || y == 13u)
        return vbe_pack16(31u, 63u, 31u);
    if (y < 13u) return vbe_pack16(0u, 0u, 16u);
    if (y >= 48u && y < 148u) return vbe_pack16((x * 31u) / 639u, 0u, 0u);
    if (y >= 148u && y < 248u) return vbe_pack16(0u, (x * 63u) / 639u, 0u);
    if (y >= 248u && y < 348u) return vbe_pack16(0u, 0u, (x * 31u) / 639u);
    if (y >= 348u && y < 448u)
        return vbe_pack16((x * 31u) / 639u, ((y - 348u) * 63u) / 99u, 31u - (x * 31u) / 639u);
    if (y >= 452u && y < 476u) {
        uint32_t g5 = (x * 31u) / 639u;
        return vbe_pack16(g5, (x * 63u) / 639u, g5);
    }
    return ((x & 31u) == 0u || (y & 31u) == 0u) ? vbe_pack16(8u, 16u, 8u)
                                              : vbe_pack16(2u, 4u, 6u);
}

static void update_vbe_0101_frame(int nx, int ny) {
    int ox = g_old_bx[0], oy = g_old_by[0];
    int x0, x1, y0, y1;
    ball_dirty_box(ox, oy, nx, ny, &x0, &x1, &y0, &y1);
    for (int y = y0; y <= y1; y++) {
        uint32_t row = (uint32_t)y * (uint32_t)g_vbe_pitch;
        for (int x = x0; x <= x1; x++) {
            uint8_t col;
            if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                col = (inten != 0xFFu) ? color_ball_256(inten) : vbe_0101_bg((uint32_t)x, (uint32_t)y);
            } else if (ox >= 0 && x >= ox && x < ox + g_ball_w && y >= oy && y < oy + g_ball_h) {
                col = vbe_0101_bg((uint32_t)x, (uint32_t)y);
            } else {
                continue;
            }
            uint32_t lin = row + (uint32_t)x;
            vbe_set_bank((uint16_t)(lin >> 16));
            far_poke8(0xA000u, (uint16_t)(lin & 0xFFFFu), col);
        }
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void update_vbe_0111_frame(int nx, int ny) {
    int ox = g_old_bx[0], oy = g_old_by[0];
    int x0, x1, y0, y1;
    ball_dirty_box(ox, oy, nx, ny, &x0, &x1, &y0, &y1);
    for (int y = y0; y <= y1; y++) {
        uint32_t row = (uint32_t)y * (uint32_t)g_vbe_pitch;
        for (int x = x0; x <= x1; x++) {
            uint16_t px;
            if (x >= nx && x < nx + g_ball_w && y >= ny && y < ny + g_ball_h) {
                uint8_t inten = g_ball_sprite[(y - ny) * g_ball_w + (x - nx)];
                px = (inten != 0xFFu) ? color_ball_16bpp(inten) : vbe_0111_bg((uint32_t)x, (uint32_t)y);
            } else if (ox >= 0 && x >= ox && x < ox + g_ball_w && y >= oy && y < oy + g_ball_h) {
                px = vbe_0111_bg((uint32_t)x, (uint32_t)y);
            } else {
                continue;
            }
            uint32_t lin = row + (uint32_t)x * 2u;
            vbe_set_bank((uint16_t)(lin >> 16));
            far_poke16(0xA000u, (uint16_t)(lin & 0xFFFFu), px);
        }
    }
    g_old_bx[0] = nx;
    g_old_by[0] = ny;
}

static void setup_vbe_0101_test(void) {
    int qok = (int10_vbe_query(0x4F01u, 0x0101u, g_vbe_buf) == 0x004Fu);
    uint16_t gran  = qok ? *(uint16_t *)&g_vbe_buf[0x04] : 64u;
    uint16_t pitch = qok ? *(uint16_t *)&g_vbe_buf[0x10] : 640u;
    g_vbe_bank_mul = (gran > 0u && gran <= 64u) ? (uint16_t)(64u / gran) : 1u;
    g_vbe_pitch    = (pitch >= 640u) ? pitch : 640u;
    g_vbe_cur_bank = 0xFFFFu;
    if (!qok || vbe_call_bios(0x4F02u, 0x0101u, 0u, 0u, 0u) != 0x004Fu) {
        vbe_show_unavail_msg("VBE 0101h (640x480x8) unavailable in current config.");
        return;
    }
    g_vbe_slide_ok = 1u;
    g_dac_rot = 0u;
    vbe_load_sphere_pal();
    vbe_set_pal_ramp(0u);
    for (uint32_t y = 0u; y < 480u; y++) {
        uint32_t row = y * (uint32_t)g_vbe_pitch;
        for (uint32_t x = 0u; x < 640u; x++) {
            uint32_t lin = row + x;
            vbe_set_bank((uint16_t)(lin >> 16));
            far_poke8(0xA000u, (uint16_t)(lin & 0xFFFFu), vbe_0101_bg(x, y));
        }
    }
    vbe_set_bank(0u);
    build_ball_sprite(24, 24);
    init_ball_physics(2, 637 - g_ball_w, 16, 477 - g_ball_h, 780, 580);
}

static void setup_vbe_0111_test(void) {
    uint16_t mode = 0x0111u;
    int qok = (int10_vbe_query(0x4F01u, 0x0111u, g_vbe_buf) == 0x004Fu);
    if (!qok) {
        mode = 0x0110u;
        qok = (int10_vbe_query(0x4F01u, 0x0110u, g_vbe_buf) == 0x004Fu);
    }
    uint16_t gran  = qok ? *(uint16_t *)&g_vbe_buf[0x04] : 64u;
    uint16_t pitch = qok ? *(uint16_t *)&g_vbe_buf[0x10] : 1280u;
    g_vbe_bank_mul = (gran > 0u && gran <= 64u) ? (uint16_t)(64u / gran) : 1u;
    g_vbe_pitch    = (pitch >= 1280u) ? pitch : 1280u;
    g_vbe_cur_bank = 0xFFFFu;
    if (!qok || vbe_call_bios(0x4F02u, mode, 0u, 0u, 0u) != 0x004Fu) {
        vbe_show_unavail_msg("VBE 0111h/0110h (640x480x16/15) unavailable here.");
        return;
    }
    g_vbe_slide_ok = 1u;
    g_vbe_is_555 = (mode == 0x0110u) ? 1u : 0u;
    for (uint32_t y = 0u; y < 480u; y++) {
        uint32_t row = y * (uint32_t)g_vbe_pitch;
        for (uint32_t x = 0u; x < 640u; x++) {
            uint32_t lin = row + x * 2u;
            vbe_set_bank((uint16_t)(lin >> 16));
            far_poke16(0xA000u, (uint16_t)(lin & 0xFFFFu), vbe_0111_bg(x, y));
        }
    }
    vbe_set_bank(0u);
    build_ball_sprite(24, 24);
    init_ball_physics(2, 637 - g_ball_w, 16, 477 - g_ball_h, 780, 580);
}

static void step_active_test_frame(void) {
    int nx, ny;
    step_ball_physics(&nx, &ny);

    switch (g_cur_test) {
    case TEST_TEXT_03:
    case TEST_TEXT_80X50:
    case TEST_TEXT_80X43:
        update_text_frame(0xB800u, 80, 0, nx, ny);
        break;
    case TEST_TEXT_40X25:
        update_text_frame(0xB800u, 40, 0, nx, ny);
        break;
    case TEST_TEXT_PLANE2:
        g_hack_phase++;
        if ((g_hack_phase & 3u) == 0u)
            plane2_write_anim_glyph((uint8_t)((g_hack_phase >> 2) & 15u));
        update_text_frame(0xB800u, 80, 0, nx, ny);
        break;
    case TEST_TEXT_40X30: {
        /* Simultaneous 2D smooth scroll (AC13 + CRTC 0x08 in same VBlank, matching Tiny Demo) */
        (void)inb(0x3DAu);
        outb(0x3C0u, 0x33u); /* AC13 | PAS */
        outb(0x3C0u, (uint8_t)(g_scroll_x & 7));
        outw(0x3D4u, (uint16_t)(((uint16_t)(g_split_lc & 7) << 8) | 0x08u));
        g_hack_phase++;
        if ((g_hack_phase & 3u) == 0u)
            text_40x30_update_or_sprite((uint8_t)((g_hack_phase >> 2) & 7u));
        break;
    }
    case TEST_TEXT_07_MONO:
        update_text_frame(0xB000u, 80, 1, nx, ny);
        break;
    case TEST_TEXT_PRESET: {
        uint8_t preset = (uint8_t)(g_scroll_x & 15);
        outw(0x3D4u, (uint16_t)(((uint16_t)preset << 8) | 0x08u));
        if (preset == 0u) {
            g_t3_phase = (uint8_t)((g_t3_phase + 1u) & 3u);
            update_text_preset_blocks(g_t3_phase);
        }
        break;
    }
    case TEST_TEXT_SPLIT_PAN: {
        g_split_lc += g_scroll_dir * 2;
        if (g_split_lc <= 0) {
            g_split_lc = 0;
            g_scroll_dir = 1;
        } else if (g_split_lc >= 398) {
            g_split_lc = 398;
            g_scroll_dir = -1;
        }
        set_text_line_compare((uint16_t)g_split_lc);
        uint8_t sub = (uint8_t)(g_scroll_x % 9);
        uint8_t ac13 = (sub == 0u) ? 8u : (uint8_t)(sub - 1u);
        (void)inb(0x3DAu);
        outb(0x3C0u, 0x33u); /* AC13 | PAS */
        outb(0x3C0u, ac13);
        break;
    }
    case TEST_TEXT_160X100:
        update_text_160x100_frame(nx, ny);
        break;
    case TEST_CGA_04:
        update_cga4_frame(nx, ny);
        break;
    case TEST_CGA_06:
        update_cga2_frame(nx, ny);
        break;
    case TEST_EGA_0D:
        update_planar16_rect(TEST_EGA_0D, 0u, 40u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    case TEST_EGA_SPLIT: {
        (void)inb(0x3DAu);
        outb(0x3C0u, 0x33u);
        outb(0x3C0u, (uint8_t)(g_scroll_x & 7));
        int wx = g_scroll_x + nx;
        update_planar16_rect(TEST_EGA_SPLIT, 0x1200u, 80u, g_old_bx[0], g_old_by[0], wx, ny);
        g_old_bx[0] = wx;
        g_old_by[0] = ny;
        break;
    }
    case TEST_EGA_AC12_AC14: {
        static const uint8_t mask_tbl[7] = { 0x0Fu, 0x07u, 0x0Bu, 0x0Du, 0x0Fu, 0x00u, 0xFFu };
        g_hack_phase++;
        if ((g_hack_phase % 25u) == 0u) {
            uint32_t step = g_hack_phase / 25u;
            uint8_t ac14 = (uint8_t)(step & 3u);
            uint8_t ac12 = mask_tbl[(step >> 1) % 7u];
            if (ac12 == 0xFFu) {
                /* Blank display via 0x3C0 PAS=0 (leaving ac_flip=0) */
                (void)inb(0x3DAu);
                outb(0x3C0u, 0x00u);
                (void)inb(0x3DAu);
            } else {
                apply_ac12_ac14(ac12, ac14);
            }
        }
        update_planar16_rect(TEST_EGA_AC12_AC14, 0u, 40u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    }
    case TEST_EGA_OE_WORD:
        update_oe_word_rect(g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    case TEST_EGA_0F:
    case TEST_EGA_10: {
        uint8_t back = g_active_page ^ 1u;
        uint16_t base = back ? 0x8000u : 0x0000u;
        update_planar16_rect(g_cur_test, base, 80u, g_old_bx[back], g_old_by[back], nx, ny);
        g_old_bx[back] = nx;
        g_old_by[back] = ny;
        int10_set_page(back);
        g_active_page = back;
        break;
    }
    case TEST_VGA_12:
        update_planar16_rect(TEST_VGA_12, 0u, 80u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    case TEST_VGA_13:
        update_linear_256_frame(TEST_VGA_13, 320u, nx, ny);
        break;
    case TEST_VGA_PEL:
        g_dac_rot = (uint8_t)((g_dac_rot + 2u) & 127u);
        write_rainbow_dac(g_dac_rot);
        g_hack_phase++;
        if ((g_hack_phase % 45u) == 0u) {
            g_pel_mask_cur = (g_pel_mask_cur == 0xFFu) ? 0x7Fu : 0xFFu;
            outb(0x3C6u, g_pel_mask_cur);
        }
        update_linear_256_frame(TEST_VGA_PEL, 320u, nx, ny);
        break;
    case TEST_VGA_DW_PAL: {
        g_hack_phase++;
        if ((g_hack_phase % 65u) == 0u) {
            if (((g_hack_phase / 65u) & 1u) != 0u) {
                struct S3ApiRegs r = { 0 };
                uint16_t ds;
                __asm__ volatile("movw %%ds, %0" : "=r"(ds));
                r.eax = 0x101Bu; r.ebx = 16u; r.ecx = 240u;
                int10_call(&r, ds);
                gfx_draw_badge_modex(0u, 80u, 8, 184,
                                     g_dac_rot ? "BL=31h:OK  C4->DW:OK  [GRAY ]"
                                               : "BL=31h:ERR C4->DW:OK",
                                     15u, g_dac_rot ? 0u : 4u);
            } else {
                load_256_palette();
                gfx_draw_badge_modex(0u, 80u, 8, 184,
                                     g_dac_rot ? "BL=31h:OK  C4->DW:OK  [COLOR]"
                                               : "BL=31h:ERR C4->DW:OK",
                                     g_dac_rot ? 10u : 15u, g_dac_rot ? 0u : 4u);
            }
        }
        update_modex_256_rect(TEST_VGA_DW_PAL, 0u, 80u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    }
    case TEST_MODE_Q:
        update_linear_256_frame(TEST_MODE_Q, 256u, nx, ny);
        break;
    case TEST_MODEX_200:
        update_modex_256_rect(TEST_MODEX_200, 0u, 80u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    case TEST_MODEY_TRIPLE: {
        uint8_t next = (uint8_t)((g_active_page + 1u) % 3u);
        uint16_t base = (uint16_t)(next * 0x4000u);
        update_modex_256_rect(TEST_MODEY_TRIPLE, base, 80u, g_old_bx[next], g_old_by[next], nx, ny);
        g_old_bx[next] = nx;
        g_old_by[next] = ny;
        outw(0x3D4u, (uint16_t)(((base >> 8) << 8) | 0x0Cu));
        outw(0x3D4u, (uint16_t)(((base & 0xFFu) << 8) | 0x0Du));
        g_active_page = next;
        break;
    }
    case TEST_SPLIT_PAN: {
        (void)inb(0x3DAu);
        outb(0x3C0u, 0x33u);
        outb(0x3C0u, (uint8_t)((g_scroll_x & 3) << 1));
        int wx = g_scroll_x + nx;
        update_modex_256_rect(TEST_SPLIT_PAN, 0x2400u, 160u, g_old_bx[0], g_old_by[0], wx, ny);
        g_old_bx[0] = wx;
        g_old_by[0] = ny;
        break;
    }
    case TEST_MODEX_240:
        update_modex_256_rect(TEST_MODEX_240, 0u, 80u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    case TEST_MODEX_STRETCH: {
        static const uint8_t seq[20] = {
            1, 1, 1, 2, 3, 4, 5, 6, 7, 7, 7, 7, 6, 5, 4, 3, 2, 1, 1, 1
        };
        g_hack_phase++;
        if ((g_hack_phase % 6u) == 0u) {
            uint8_t st = seq[(g_hack_phase / 6u) % 20u];
            if ((int)st != g_scroll_x) {
                g_scroll_x = (int)st;
                outw(0x3D4u, (uint16_t)(((uint16_t)(0x40u | st) << 8) | 0x09u));
            }
        }
        update_modex_256_rect(TEST_MODEX_240, 0u, 80u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    }
    case TEST_MODEX_360:
        update_modex_256_rect(TEST_MODEX_360, 0u, 90u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    case TEST_MODEX_400:
        update_modex_256_rect(TEST_MODEX_400, 0u, 80u, g_old_bx[0], g_old_by[0], nx, ny);
        g_old_bx[0] = nx;
        g_old_by[0] = ny;
        break;
    case TEST_VGA_11:
        g_hack_phase++;
        if ((g_hack_phase % 40u) == 0u) {
            uint32_t step = (g_hack_phase / 40u) + 3u;
            int down = ((step & 4u) != 0u);
            int10_scroll(down ? 0x07u : 0x06u, 1u, 0x00u, 7u, 4u, 11u, 43u);
            char msg[40];
            char *mp = append_str(msg, "Scroll line ");
            *mp++ = (char)('0' + (g_m11_line_num / 10u));
            *mp++ = (char)('0' + (g_m11_line_num % 10u));
            append_str(mp, down ? " (DOWN via AH=07h)" : " (UP via AH=06h)  ");
            m11_print_line(down ? 7u : 11u, msg);
            g_m11_line_num = (uint8_t)((g_m11_line_num + 1u) % 100u);
        }
        update_mode11_frame(nx, ny);
        break;
    case TEST_VBE_0101_8BPP:
        if (g_vbe_slide_ok) {
            g_dac_rot = (uint8_t)((g_dac_rot + 1u) & 63u);
            vbe_set_pal_ramp(g_dac_rot);
            update_vbe_0101_frame(nx, ny);
        }
        break;
    case TEST_VBE_0111_16BPP:
        if (g_vbe_slide_ok)
            update_vbe_0111_frame(nx, ny);
        break;
    }

    uint8_t secs = g_paused ? 0xFEu : get_secs_left();
    if (secs != g_last_secs_shown) {
        g_last_secs_shown = secs;
        update_gfx_badge();
    }
}

/* --- Slide Deck Navigation --- */
static int page_is_valid(int test_idx, int page) {
    if (test_idx == TEST_TEXT_07_MONO && !g_enable_mono)
        return 0;
    if (page == PAGE_INFO || page == PAGE_NATIVE)
        return 1;
    if (!g_s3_loaded)
        return 0;
    if (page == PAGE_SCALED)
        return 1;
    if (page == PAGE_LB1610)
        return g_tests[test_idx].lb1610_ok ? 1 : 0;
    return 0;
}

static int count_valid_pages(int test_idx) {
    int cnt = 0;
    for (int p = 0; p < NUM_PAGES; p++) {
        if (page_is_valid(test_idx, p)) cnt++;
    }
    return cnt;
}

static void advance_slide(int dir) {
    int t = g_cur_test;
    int p = g_cur_page;
    for (int tries = 0; tries < NUM_TESTS * NUM_PAGES; tries++) {
        p += dir;
        if (p >= NUM_PAGES) {
            p = 0;
            t = (t + 1) % NUM_TESTS;
        } else if (p < 0) {
            p = NUM_PAGES - 1;
            t = (t + NUM_TESTS - 1) % NUM_TESTS;
        }
        if (page_is_valid(t, p)) {
            g_cur_test = t;
            g_cur_page = p;
            return;
        }
    }
}

/* --- Page 1: Info Text Screen --- */
static void update_info_timer_bar(void) {
    char buf[24];
    if (g_paused) {
        txt_draw_str_pad(1, 56, 22, " [PAUSED]             ", 0x3Fu);
    } else {
        uint8_t s = get_secs_left();
        char *p = append_str(buf, (s < 10u) ? " Auto-next in  " : " Auto-next in ");
        p = append_uint(p, s);
        p = append_str(p, "s    ");
        txt_draw_str_pad(1, 56, 22, buf, 0x1Eu);
    }
}

static void draw_info_page(void) {
    outb(0x3C6u, 0xFFu);
    if (g_vbe_slide_ok) {
        int10_set_mode(0x03u);
        g_vbe_slide_ok = 0u;
    }
    s3_restore_initial();
    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x2000u);

    txt_fill_rect(0, 0, 24, 79, ' ', 0x07u);
    txt_fill_rect(0, 0, 1, 79, ' ', 0x1Fu);
    txt_draw_box(2, 1, 22, 78, 0x1Bu);

    char hdr[64];
    char *p = append_str(hdr, "S3S2SCAL REGRESSION DECK  |  Test ");
    p = append_uint(p, (uint32_t)(g_cur_test + 1));
    p = append_str(p, " of ");
    p = append_uint(p, NUM_TESTS);
    txt_draw_str(0, 2, hdr, 0x1Fu);

    p = append_str(hdr, "Slide 1 of ");
    p = append_uint(p, (uint32_t)count_valid_pages(g_cur_test));
    p = append_str(p, " (Mode & Feature Overview)");
    txt_draw_str(1, 2, hdr, 0x1Bu);

    const struct TestDesc *td = &g_tests[g_cur_test];

    txt_draw_str(4, 4,  "Test Name      :", 0x0Bu);
    txt_draw_str_max(4, 21, 56, td->name, 0x0Fu);

    txt_draw_str(6, 4,  "Graphics Mode  :", 0x0Bu);
    txt_draw_str_max(6, 21, 56, td->mode_str, 0x0Eu);

    txt_draw_str(7, 4,  "Resolution     :", 0x0Bu);
    txt_draw_str_max(7, 21, 56, td->res_str, 0x07u);

    txt_draw_str(9, 4,  "Feature Tested :", 0x0Bu);
    txt_draw_str_max(9, 21, 56, td->feature_str, 0x0Au);
    txt_draw_str_max(10, 21, 56, td->detail_str, 0x07u);

    txt_draw_str(12, 4, "LB1610 Support :", 0x0Bu);
    txt_draw_str_max(12, 21, 56, g_lb1610_reasons[td->lb1610_ok], td->lb1610_ok ? 0x0Au : 0x0Cu);

    txt_draw_str(14, 4, "S3S2SCAL.DLL   :", 0x0Bu);
    if (g_s3_loaded) {
        struct S3ApiRegs ext = { 0 };
        ext.eax = 6u;
        s3_call(&ext);
        struct S3ApiRegs ver = { 0 };
        ver.eax = 0x0Au;
        s3_call(&ver);
        uint8_t act_be = s3_ext_act_backend_ex(ext.eax, ext.ebp);
        uint8_t is_ov  = s3_ext_is_hw_overlay(ext.eax, ext.ebp);
        char st[80];
        p = append_str(st, "LOADED (");
        if ((ver.eax & 0xFFFF0000u) == S3_VER_API_MAGIC) {
            char dll_ver[17];
            s3_ver_unpack_str(ver.ecx, ver.edx, ver.esi, ver.edi, dll_ver);
            p = append_str(p, "v");
            p = append_str(p, dll_ver);
            p = append_str(p, ", ");
        }
        p = append_str(p, "Backend=");
        p = append_str(p, s3_backend_name(act_be));
        p = append_str(p, ", BAR0=");
        p = append_hex32(p, g_bar0);
        p = append_str(p, ")");
        txt_draw_str_max(14, 21, 56, st, is_ov ? 0x0Au : 0x0Eu);
    } else {
        txt_draw_str_max(14, 21, 56, "NOT LOADED (scaling pages 3 & 4 will be skipped)", 0x0Cu);
    }

    txt_draw_str(17, 4, "Deck Sequence  :", 0x0Bu);
    txt_draw_str(17, 21, "[1: Info]", 0x1Fu);
    txt_draw_str(17, 31, "-> [2: Native]", 0x0Fu);
    txt_draw_str(17, 46, "-> [3: Scaled 4:3]", g_s3_loaded ? 0x0Au : 0x08u);
    txt_draw_str(18, 21, "-> [4: Scaled LB1610 16:10]",
                 (g_s3_loaded && td->lb1610_ok) ? 0x0Au : 0x08u);

    txt_draw_str(20, 4, "Motion Check   :", 0x0Bu);
    txt_draw_str(20, 21, "3D shaded bouncing sphere verifies smooth vsync pacing", 0x07u);

    txt_fill_rect(24, 0, 24, 79, ' ', 0x70u);
    txt_draw_str(24, 2, "[SPACE] Pause   [LEFT/RIGHT] Prev/Next Slide   [ESC] Test List / Exit", 0x70u);

    g_last_secs_shown = 0xFFu;
    update_info_timer_bar();
}

/* --- Enter Current Slide --- */
static void enter_current_slide(void) {
    g_slide_start_tick = get_ticks();
    g_paused_elapsed = 0u;
    g_last_secs_shown = 0xFFu;

    if (g_cur_page == PAGE_INFO) {
        draw_info_page();
        return;
    }

    if (g_vbe_slide_ok) {
        int10_set_mode(0x03u);
        g_vbe_slide_ok = 0u;
    }

    if (g_cur_page == PAGE_NATIVE) {
        if (g_s3_loaded)
            s3_cmd(2u, 0); /* OFF */
        g_cur_badge = "NATIVE";
    } else if (g_cur_page == PAGE_SCALED) {
        s3_apply_state(1u, 0u);
        g_cur_badge = "4:3";
    } else {
        s3_apply_state(1u, 1u);
        g_cur_badge = "LB1610";
    }

    if ((inb(0x3CCu) & 0x01u) == 0u)
        int10_set_mode(0x03u);
    outb(0x3C6u, 0xFFu);
    int10_set_scanlines(2u);

    switch (g_cur_test) {
    case TEST_TEXT_03:      setup_text_03_test(); break;
    case TEST_TEXT_80X50:   setup_text_80x50_test(); break;
    case TEST_TEXT_PRESET:    setup_text_preset_test(); break;
    case TEST_TEXT_SPLIT_PAN: setup_text_split_pan_test(); break;
    case TEST_TEXT_160X100:   setup_text_160x100_test(); break;
    case TEST_CGA_04:       setup_cga_04_test(); break;
    case TEST_CGA_06:       setup_cga_06_test(); break;
    case TEST_EGA_0D:       setup_ega_0d_test(); break;
    case TEST_EGA_0F:       setup_ega_0f_test(); break;
    case TEST_EGA_OE_WORD:  setup_ega_oe_word_test(); break;
    case TEST_EGA_SPLIT:    setup_ega_split_test(); break;
    case TEST_EGA_AC12_AC14:setup_ega_ac12_ac14_test(); break;
    case TEST_EGA_10:       setup_ega_10_test(); break;
    case TEST_VGA_12:       setup_vga_12_test(); break;
    case TEST_VGA_13:       setup_vga_13_test(); break;
    case TEST_VGA_PEL:      setup_vga_pel_test(); break;
    case TEST_VGA_DW_PAL:   setup_vga_dw_pal_test(); break;
    case TEST_MODE_Q:       setup_mode_q_test(); break;
    case TEST_MODEX_200:    setup_modex_200_test(); break;
    case TEST_MODEY_TRIPLE: setup_modey_triple_test(); break;
    case TEST_SPLIT_PAN:    setup_split_pan_test(); break;
    case TEST_MODEX_240:     setup_modex_240_test(); break;
    case TEST_MODEX_STRETCH: setup_modex_stretch_test(); break;
    case TEST_MODEX_360:     setup_modex_360_test(); break;
    case TEST_MODEX_400:    setup_modex_400_test(); break;
    case TEST_TEXT_40X25:   setup_text_40x25_test(); break;
    case TEST_TEXT_80X43:   setup_text_80x43_test(); break;
    case TEST_TEXT_PLANE2:  setup_text_plane2_test(); break;
    case TEST_TEXT_40X30:   setup_text_40x30_test(); break;
    case TEST_VGA_11:       setup_vga_11_test(); break;
    case TEST_TEXT_07_MONO: setup_text_07_mono_test(); break;
    case TEST_VBE_0101_8BPP:  setup_vbe_0101_test(); break;
    case TEST_VBE_0111_16BPP: setup_vbe_0111_test(); break;
    }

    update_gfx_badge();
}

/* --- Escape Menu (Scrollable Text Mode List of Tests) --- */
#define MENU_VISIBLE_ROWS 11
static int g_menu_top = 0;

static void draw_menu(void) {
    if (g_menu_sel < g_menu_top)
        g_menu_top = g_menu_sel;
    if (g_menu_sel >= g_menu_top + MENU_VISIBLE_ROWS)
        g_menu_top = g_menu_sel - MENU_VISIBLE_ROWS + 1;

    txt_fill_rect(0, 0, 24, 79, ' ', 0x07u);
    txt_fill_rect(0, 0, 1, 79, ' ', 0x1Fu);
    txt_draw_str(0, 2, "S3S2SCAL REGRESSION TEST LIST", 0x1Fu);
    txt_draw_str(0, 48, g_s3_loaded ? "S3S2SCAL.DLL: LOADED" : "S3S2SCAL.DLL: NOT LOADED",
                 g_s3_loaded ? 0x1Au : 0x1Cu);
    txt_draw_str(1, 2, "Select a test to run, or press ESC again to exit S3S2DEMO", 0x1Bu);

    txt_draw_str(3, 2, "#   Test Name                       Resolution     LB1610  Feature", 0x0Eu);
    for (int c = 1; c < 79; c++) txt_put_cell(4, c, 0xC4u, 0x08u);
    if (g_menu_top > 0) txt_draw_str(4, 72, "[UP ^]", 0x0Eu);

    for (int row = 0; row < MENU_VISIBLE_ROWS; row++) {
        int i = g_menu_top + row;
        if (i >= NUM_TESTS) break;
        int r = 5 + row;
        int sel = (i == g_menu_sel);
        int mono_locked = (i == TEST_TEXT_07_MONO && !g_enable_mono);
        uint8_t attr = sel ? (mono_locked ? 0x3Eu : 0x3Fu) : (mono_locked ? 0x08u : 0x07u);
        uint8_t lb_attr = mono_locked ? (sel ? 0x3Eu : 0x0Eu)
                        : (sel ? (g_tests[i].lb1610_ok ? 0x3Eu : 0x3Cu)
                               : (g_tests[i].lb1610_ok ? 0x0Au : 0x08u));

        txt_fill_rect(r, 1, r, 78, ' ', attr);
        char num[6];
        char *p = append_str(num, sel ? ">" : ((i == g_cur_test) ? "*" : " "));
        p = append_uint(p, (uint32_t)(i + 1));
        txt_draw_str_pad(r, 1, 4, num, attr);
        txt_draw_str_pad(r, 6, 31, g_tests[i].name, attr);
        txt_draw_str_pad(r, 38, 14, g_tests[i].short_name, attr);
        txt_draw_str_pad(r, 53, 7, mono_locked ? "[/M]" : (g_tests[i].lb1610_ok ? "YES" : "NO"), lb_attr);
        txt_draw_str_pad(r, 61, 18, mono_locked ? "Pass /M to enable" : g_tests[i].feature_str, attr);
    }

    txt_fill_rect(17, 1, 22, 78, ' ', 0x07u);
    txt_draw_box(16, 1, 22, 78, 0x08u);
    if (g_menu_top + MENU_VISIBLE_ROWS < NUM_TESTS) txt_draw_str(16, 72, "[DN v]", 0x0Eu);
    txt_draw_str(17, 3, "Selected Feature:", 0x0Bu);
    txt_draw_str_pad(17, 21, 56, g_tests[g_menu_sel].feature_str, 0x0Fu);
    txt_draw_str(18, 3, "Details         :", 0x0Bu);
    if (g_menu_sel == TEST_TEXT_07_MONO && !g_enable_mono) {
        txt_draw_str_pad(18, 21, 56, "Disabled by default (0xB0000 may conflict with UMBs).", 0x0Eu);
        txt_draw_str(20, 3, "How to Enable   :", 0x0Eu);
        txt_draw_str_pad(20, 21, 56,
                         g_menu_mono_warn ? "Restart with S3S2DEMO /M to enable Mode 07h!"
                                          : "Run S3S2DEMO /M from DOS to enable Mode 07h.",
                         g_menu_mono_warn ? 0x3Fu : 0x0Eu);
    } else {
        txt_draw_str_pad(18, 21, 56, g_tests[g_menu_sel].detail_str, 0x07u);
        txt_draw_str(20, 3, "LB1610 Rule     :", 0x0Bu);
        txt_draw_str_pad(20, 21, 56, g_lb1610_reasons[g_tests[g_menu_sel].lb1610_ok],
                         g_tests[g_menu_sel].lb1610_ok ? 0x0Au : 0x0Cu);
    }

    txt_fill_rect(24, 0, 24, 79, ' ', 0x70u);
    txt_draw_str(24, 2, "[UP/DN] Move   [1-9,A-X] Select   [ENTER] Start Test   [ESC] Exit", 0x70u);
}

static int run_menu(void) {
    outb(0x3C6u, 0xFFu);
    if (g_vbe_slide_ok) {
        int10_set_mode(0x03u);
        g_vbe_slide_ok = 0u;
    }
    s3_restore_initial();
    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    int10_set_cursor_shape(0x2000u);
    g_menu_sel = g_cur_test;
    g_menu_mono_warn = 0u;
    draw_menu();

    for (;;) {
        uint16_t k = getch_bios();
        uint8_t ascii = (uint8_t)(k & 0xFFu);
        uint8_t scan  = (uint8_t)(k >> 8);

        if (ascii == KEY_ESC) {
            return 1; /* Exit program */
        } else if (ascii == KEY_ENTER) {
            if (g_menu_sel == TEST_TEXT_07_MONO && !g_enable_mono) {
                g_menu_mono_warn = 1u;
                draw_menu();
                continue;
            }
            g_cur_test = g_menu_sel;
            g_cur_page = PAGE_INFO;
            g_paused = g_start_paused;
            g_paused_elapsed = 0u;
            enter_current_slide();
            return 0;
        } else if (scan == SCAN_UP) {
            g_menu_sel = (g_menu_sel + NUM_TESTS - 1) % NUM_TESTS;
            g_menu_mono_warn = 0u;
            draw_menu();
        } else if (scan == SCAN_DOWN) {
            g_menu_sel = (g_menu_sel + 1) % NUM_TESTS;
            g_menu_mono_warn = 0u;
            draw_menu();
        } else if (ascii >= '1' && ascii <= '9') {
            int idx = ascii - '1';
            if (idx < NUM_TESTS) {
                g_menu_sel = idx;
                g_menu_mono_warn = 0u;
                draw_menu();
            }
        } else if ((ascii >= 'A' && ascii <= 'Z') || (ascii >= 'a' && ascii <= 'z')) {
            int idx = 9 + ((ascii >= 'a') ? (ascii - 'a') : (ascii - 'A'));
            if (idx < NUM_TESTS) {
                g_menu_sel = idx;
                g_menu_mono_warn = 0u;
                draw_menu();
            }
        }
    }
}

/* --- Command Line Parsing (PSP 0x0080 copied to g_psp_cmd) --- */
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
            if (i >= len) break;
            char opt = (char)cmd[i];
            if (opt >= 'a' && opt <= 'z') opt = (char)(opt - 32);
            if (opt == '?' || opt == 'H' ||
                (opt == '-' && i + 1 < len && (cmd[i + 1] == 'h' || cmd[i + 1] == 'H'))) {
                dos_puts("S3S2DEMO.COM v" S3_VER_STR " - S3S2SCAL 33-Test Visual Regression Slide Deck\r\n"
                         "Usage: S3S2DEMO [/D:secs] [/M] [/?]\r\n"
                         "  /D:N  Auto-advance slide delay in seconds (default: 10, max: 99, 0=paused)\r\n"
                         "  /M    Enable Mode 07h (0xB0000 mono) test (avoid if UMBs use B000-B7FF)\r\n"
                         "  /?    Show this help\r\n$");
                return 1;
            }
            if (opt == 'M') {
                g_enable_mono = 1u;
                i++;
                continue;
            }
            if (opt == 'D') {
                i++;
                while (i < len && (cmd[i] == ':' || cmd[i] == '=' || cmd[i] == ' ' || cmd[i] == '\t'))
                    i++;
                uint32_t val = 0;
                int has_num = 0;
                while (i < len && cmd[i] >= '0' && cmd[i] <= '9') {
                    val = val * 10u + (uint32_t)(cmd[i] - '0');
                    if (val > 99u) val = 99u;
                    has_num = 1;
                    i++;
                }
                if (has_num) {
                    if (val == 0u) {
                        g_start_paused = 1u;
                    } else {
                        g_delay_secs = val;
                        g_ticks_per_slide = (val * 182u + 5u) / 10u;
                    }
                }
                continue;
            }
        }
        while (i < len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r')
            i++;
    }
    return 0;
}

/* --- Main Entry --- */
int com16_main(void) {
    if (parse_cmdline() != 0)
        return 0;

    /* Query 8x8 ROM font pointer before changing modes */
    uint16_t fseg = 0u, foff = 0u;
    int10_get_font_8x8(&fseg, &foff);
    if (fseg != 0u || foff != 0u) {
        g_font_seg = fseg;
        g_font_off = foff;
    }

    /* Detect S3S2SCAL.DLL JLM */
    g_s3_loaded = (uint8_t)s3_detect();
    if (g_s3_loaded) {
        uint32_t eax = s3_cmd(0u, &g_bar0);
        g_init_scaling = (eax & 1u) ? 1u : 0u;
        g_init_lb1610  = (eax & 2u) ? 1u : 0u;
    }

    g_cur_test = 0;
    g_cur_page = PAGE_INFO;
    g_paused = g_start_paused;
    enter_current_slide();

    for (;;) {
        if (kbhit()) {
            uint16_t k = getch_bios();
            uint8_t ascii = (uint8_t)(k & 0xFFu);
            uint8_t scan  = (uint8_t)(k >> 8);

            if (ascii == KEY_ESC) {
                if (run_menu() != 0)
                    break;
                continue;
            } else if (ascii == KEY_SPACE) {
                if (!g_paused) {
                    g_paused_elapsed = get_elapsed_ticks();
                    g_paused = 1u;
                } else {
                    uint32_t now = get_ticks();
                    g_slide_start_tick = (now >= g_paused_elapsed) ? (now - g_paused_elapsed) : now;
                    g_paused = 0u;
                }
                g_last_secs_shown = 0xFFu;
                if (g_cur_page == PAGE_INFO)
                    update_info_timer_bar();
                else
                    update_gfx_badge();
            } else if (scan == SCAN_RIGHT) {
                advance_slide(1);
                enter_current_slide();
            } else if (scan == SCAN_LEFT) {
                advance_slide(-1);
                enter_current_slide();
            }
        }

        if (!g_paused && get_elapsed_ticks() >= g_ticks_per_slide) {
            advance_slide(1);
            enter_current_slide();
        }

        if (g_cur_page == PAGE_INFO) {
            uint8_t secs = g_paused ? 0xFEu : get_secs_left();
            if (secs != g_last_secs_shown) {
                g_last_secs_shown = secs;
                update_info_timer_bar();
            }
            cpu_hlt();
        } else {
            prepare_scroll_start();
            wait_vblank((g_cur_test == TEST_TEXT_07_MONO || g_cur_test == TEST_EGA_0F)
                        ? 0x03BAu : 0x03DAu);
            step_active_test_frame();
        }
    }

    /* Clean restore on exit */
    outb(0x3C6u, 0xFFu);
    if (g_vbe_slide_ok) {
        int10_set_mode(0x03u);
        g_vbe_slide_ok = 0u;
    }
    s3_restore_initial();
    int10_set_scanlines(2u);
    int10_set_mode(0x03u);
    dos_puts("S3S2DEMO: S3S2SCAL visual regression suite complete.\r\n$");
    return 0;
}
