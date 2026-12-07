/*
 * vga_virt.c - Ring-0 Virtual VGA/VBE Subsystem & Scanout Renderer
 *
 * Architecture overview:
 *   While virtualization is active, the physical Primary Display remains locked
 *   at the native flat-panel VBE LFB mode (or `<= MAXW x MAXH`: `16/15bpp` on
 *   `savage_ix_s2`/`cpu`, `8bpp` on `ct_hiqv`) and DOS programs never touch
 *   physical VGA registers or `0xA0000..0xBFFFF` VRAM directly:
 *     - Linear modes (Mode 13h Chain-4, Mode Q, CGA 04h..06h, Text 00h..03h/07h)
 *       map shadow RAM (`g_lin_a000` / `g_lin_b000`) directly into V86 memory for
 *       zero-trap CPU access.
 *     - Planar modes (EGA/VGA 0Dh..12h, unchained Mode X/Y, and text-mode Plane-2
 *       0xA0000 or sequential 0xB8000/0xB0000 font RAM uploads) map an uncommitted
 *       page range (`g_unmapped_vga`, P_PRES=0) so every V86 memory operand faults
 *       into `vv_pf_handler()`, which emulates the 4-plane VGA latches and GC/SR ALU.
 *     - Virtual VBE 1.2/2.0 (`8/15/16bpp < panel`) renders from a contiguous
 *       Write-Back XMS linear framebuffer (`vbe_lfb`) with VCPI `PT0` mirroring.
 *     - Dirty cells/scanlines are converted and scaled into double-buffered
 *       hardware overlay surfaces (`savage_ix_s2`, `ct_hiqv`) or Primary-LFB
 *       scanouts (`cpu`).
 */
#include "vga_virt.h"

/* --- Standard IBM VGA Fonts & Palettes --- */

static uint8_t g_font8x16[4096];
static uint8_t g_font8x14[3584];
static uint8_t  g_font8x8[2048];
static uint32_t g_rom_sft_farp = 0;
static uint8_t  g_fonts_captured = 0;

static const uint8_t g_ega16_to_dac[16] = {
    0u, 1u, 2u, 3u, 4u, 5u, 20u, 7u, 56u, 57u, 58u, 59u, 60u, 61u, 62u, 63u
};

static const uint8_t g_cga_pal_hi[2][4] = {
    { 0u, 10u, 12u, 14u }, /* palette 0 intense: bg, lt green, lt red, yellow */
    { 0u, 11u, 13u, 15u }  /* palette 1 intense: bg, lt cyan, lt magenta, white */
};

static const uint8_t g_cga_pal_lo[2][4] = {
    { 0u, 2u, 4u, 6u },    /* palette 0 normal: bg, green, red, brown */
    { 0u, 3u, 5u, 7u }     /* palette 1 normal: bg, cyan, magenta, lt gray */
};

static const uint8_t g_cga_pal5_hi[4] = { 0u, 11u, 12u, 15u }; /* Mode 05h intense: bg, lt cyan, lt red, white */
static const uint8_t g_cga_pal5_lo[4] = { 0u, 3u, 4u, 7u };    /* Mode 05h normal: bg, cyan, red, lt gray */

/* --- Linear Memory Regions --- */

static uint8_t  *g_phys_vga     = 0; /* 32 pages -> real 0xA0000..0xBFFFF */
static uint8_t  *g_unmapped_vga = 0; /* 16 pages -> P_PRES=0 for planar #PF */
static uint8_t  *g_lin_a000     = 0; /* 16 pages -> fast Chain-4+DW Mode 13h shadow */
static uint8_t  *g_lin_b000     = 0; /* 16 pages -> 0xB0000..0xBFFFF (text & CGA) */
static uint32_t *g_vram         = 0; /* 64 pages -> 65536 interleaved 4-plane dwords */
static uint8_t  *g_prev_vram    = 0; /* 120 pages (480KB) -> dirty compare buffer (up to 800x600x8) */
static uint16_t *g_cpu_src16    = 0; /* 240 pages (960KB) -> WB RAM 16bpp staging (800x600x2) */
static uint8_t  *g_vcpi_pd      = 0; /* 1 page -> dynamic inspection of DOS/4GW CR3 PD */
static uint8_t  *g_vcpi_pt0     = 0; /* 1 page -> dynamic inspection/sync of DOS/4GW PT0 */
static uint32_t  g_vcpi_pd_orig_pte  = 0;
static uint32_t  g_vcpi_pt0_orig_pte = 0;
static volatile uint32_t *g_v86_ptes = 0; /* JEMM386 ?PAGEMAP linear page table base */
static uint32_t  g_vm_handle    = 0;
static uint8_t   g_dac_built_555 = 0;

/* Expand a 4-bit plane mask (0..15) into 4 byte lanes (0x00 or 0xFF per plane) */
static const uint32_t g_expand4[16] = {
    0x00000000u, 0x000000FFu, 0x0000FF00u, 0x0000FFFFu,
    0x00FF0000u, 0x00FF00FFu, 0x00FFFF00u, 0x00FFFFFFu,
    0xFF000000u, 0xFF0000FFu, 0xFF00FF00u, 0xFF00FFFFu,
    0xFFFF0000u, 0xFFFF00FFu, 0xFFFFFF00u, 0xFFFFFFFFu
};

/* --- Structured Virtual VGA State --- */

struct VgaRegState {
    uint8_t  mode;
    uint8_t  misc_out;
    uint8_t  feat_ctrl;
    uint8_t  cga_color;
    uint8_t  vga_enable;
    uint8_t  seq_idx;
    uint8_t  seq[8];
    uint8_t  seq_ext08;    /* Isolated 2-bit SR08 shadow (IBM VGA wraps SR08 -> SR00 bits 1:0) */
    uint8_t  gc_idx;
    uint8_t  gc[16];
    uint8_t  crtc_idx;
    uint8_t  crtc[32];
    uint8_t  ac_idx;
    uint8_t  ac_flip;      /* 0 = index, 1 = data */
    uint8_t  ac[24];
    uint8_t  pel_mask;
    uint8_t  dac_widx;
    uint8_t  dac_wcomp;
    uint8_t  dac_ridx;
    uint8_t  dac_rcomp;
    uint8_t  dac_state;
    uint32_t latch32;
};

struct VgaSyncState {
    uint8_t  vram_dirty;
    uint8_t  pal_dirty;
    uint8_t  pel_dirty;
    uint8_t  force_redraw;
    uint8_t  prev_vsync;
    uint8_t  vblank_pending;
    uint8_t  uses_pel_pan;
    uint8_t  has_vsync_poll;
    uint16_t disp_start;   /* CRTC 0x0C/0x0D latched on 0x3DA VBlank start (0->1) */
    uint16_t last_vsync_bda;
    uint16_t last_scan_bda;
    uint64_t vblank_arm_tsc;
    uint64_t last_vsync_tsc;
    uint64_t last_scan_tsc;
    uint8_t  prev_blink;
    uint8_t  prev_preset;
    uint8_t  prev_pel;
    uint16_t prev_cur_shp;
    uint16_t prev_start_ad;
    uint32_t prev_cur_pos;
    uint32_t prev_split_y;
    uint32_t prev_stride;
};

struct VgaVirtState {
    uint8_t  virt_active;
    uint8_t  windows_mapped;
    uint8_t  b0_mapped;
    uint8_t  planar_trapped;
    uint8_t  b0_trapped;
    uint8_t  b8_trapped;
    uint8_t  chain4_prev;
    uint8_t  text_scan_sel; /* AH=12h BL=30h: 0=200, 1=350, 2=400 scanlines */
    uint8_t  was_gfx;
    uint8_t  front_buf;
    uint8_t  other_buf_stale;
    uint8_t  blanked_prev;
    uint8_t  dac_inited;
    uint8_t  vbe_active;
    uint8_t  vbe_bpp;      /* 8, 15, or 16 */
    uint8_t  vbe_is_555;
    uint8_t  vbe_bytes_pp; /* 1 or 2 */
    uint16_t vbe_mode;
    uint16_t vbe_pitch;    /* bytes per scanline */
    uint16_t vbe_bank;     /* active 64 KB window bank */
    uint16_t vbe_disp_x;
    uint16_t vbe_disp_y;
    uint32_t cur_src_w;
    uint32_t cur_src_h;
    struct VgaRegState  regs;
    struct VgaSyncState sync;
    uint8_t  dac[256][3];
    uint16_t dac565_raw[256];
    uint16_t dac565[256];
};

static struct VgaVirtState g_vv = {
    .chain4_prev     = 1u,
    .text_scan_sel   = 2u,
    .other_buf_stale = 1u,
    .regs = {
        .mode       = 0x03u,
        .misc_out   = 0x67u,
        .cga_color  = 0x30u,
        .vga_enable = 0x01u,
        .ac_idx     = 0x20u,
        .pel_mask   = 0xFFu,
        .dac_state  = 3u
    }
};

/* --- Diagnostics & Static Scratch Buffers (kept off the small Ring-0 Jemm stack) --- */

struct i10_log_entry {
    uint32_t eax_ebx;
    uint32_t ecx_edx;
};
static struct i10_log_entry g_i10_misc[8];
static uint32_t g_i10_misc_cnt = 0;
static struct i10_log_entry g_i10_tty[8];
static uint32_t g_i10_tty_cnt = 0;
static struct i10_log_entry g_snap_misc[8];
static struct i10_log_entry g_snap_tty[8];
static uint32_t g_snap_vtxt[8];
static uint32_t g_tick_count = 0;
static uint32_t g_i16_cnt = 0;
static uint32_t g_scan_tick_cnt = 0;
static uint32_t g_scan_tty_cnt = 0;
static uint32_t g_scan_i16_cnt = 0;
static uint32_t g_pf_unhandled_cnt = 0;
static uint32_t g_pf_last_csip = 0;
static uint32_t g_pf_last_op = 0;

static uint8_t  g_prev_row_dirty[600];
static uint8_t  g_cur_row_dirty[600];
static uint32_t g_prev_row_chunks_lo[600];
static uint32_t g_prev_row_chunks_hi[600];
static uint32_t g_prev_cell_dirty[256]; /* 8192-bit dirty mask for text cells */

/* Keep text-row scratch structs and 2 KB planar LUTs static in .bss (off JEMM386's ~4 KB
   Ring-0 stack); g_planar_spread + g_planar_pal_pair fit comfortably inside PIII's 16 KB L1D. */
struct text_row_cell {
    const uint32_t *g;
    uint32_t pair[4];
    uint32_t cur_pair;
    uint8_t  col;
    uint8_t  is_cur;
    uint8_t  is_ul;
    uint8_t  pad;
};
static struct text_row_cell g_text_row_cells[102];
static uint16_t g_text_line_px[816] __attribute__((aligned(4)));
static uint16_t g_vbe_row16[800] __attribute__((aligned(8)));
static uint32_t g_gfx_row_raw[200] __attribute__((aligned(8))); /* Up to 800 bytes/scanline for unified gfx diff/blit */
static uint32_t g_planar_spread[256] __attribute__((aligned(32)));
static uint32_t g_planar_pal_pair[256] __attribute__((aligned(32)));
static uint32_t g_dac32[512] __attribute__((aligned(32))); /* [0..255]=lo, [256..511]=hi (<<16) */
static uint8_t  g_dac_dirty[256];
static uint16_t g_dac_dirty_cnt = 0u;
static uint8_t  g_dac_full_dirty = 1u;
static uint8_t  v_deact_txt[8192];
static uint8_t  g_hw_dac_shadow[256][3];
static uint8_t  g_hw_dac_init_done = 0u;
static uint8_t  g_hw_dac_mirror_stale = 0u;
static uint8_t  g_hw_dac_pend = 0u;
static uint8_t  g_hw_dac_prev_w = 0u;
static uint8_t  g_hw_dac_read_state = 3u;
static uint8_t  g_hw_dac_state_valid = 0u;
static uint8_t  g_scan_in_irq = 0u;
static uint8_t  g_int08_chain_seen = 0u;
static uint8_t  g_pm_tick_lease = 0u;
static uint32_t g_hw_dac_sync_cnt = 0u;
static uint32_t g_ivt08_pm_cnt = 0u;

static uint32_t g_vcpi_cr3 = 0u;
static uint32_t g_vcpi_client_pt0_phys = 0u;
static uint8_t  g_vcpi_pt0_valid = 0u;
static uint8_t  g_vcpi_in_pm = 0u;
static uint8_t  g_vcpi_map_dirty = 0u;
static uint8_t  g_vcpi_lfb_wb_scans = 0u;
static uint8_t  g_vcpi_lfb_wb_rearmed = 0u;
static uint8_t  g_vcpi_pm_idle_ticks = 0u;
static uint32_t g_vcpi_pm_last_sw = 0u;
static uint32_t g_vcpi_lfb_wb_fixed = 0u;
static uint32_t g_vcpi_entry_cnt = 0u;
static uint32_t g_vcpi_pm_switch_cnt = 0u;
static uint32_t g_vcpi_post_eoi_cnt = 0u;
static uint32_t g_int67_any_cnt = 0u;
static uint32_t g_vbe_4f05_cnt = 0u;
static uint32_t g_vbe_4f07_cnt = 0u;
static uint32_t g_int33_cnt = 0u;
static uint32_t g_frame_cycles = 11000000u; /* calibrated to ~16.6 ms (1/3 PIT tick) */
static uint64_t g_calib_tsc = 0ULL;
static uint16_t g_calib_bda = 0u;
static uint8_t  g_calib_have = 0u;
static uint32_t g_pit_cycles = 0u;
static uint32_t g_calib_prev_dt = 0u;
static uint32_t g_vsync70_cycles = 0u;
static uint32_t g_v70_scan_cyc = 0u;
static uint8_t  g_tsc_calibrated = 0u;
static uint64_t g_v70_next_tsc = 0ULL;
static uint64_t g_v70_vb_end_tsc = 0ULL;
static uint64_t g_v70_scan_next_tsc = 0ULL;

#define VBE_MAX_ROWS 600u
static uint32_t g_vbe_row_h1[VBE_MAX_ROWS];
static uint32_t g_vbe_row_h2[VBE_MAX_ROWS];
static uint8_t  g_vbe_hash_valid = 0u;
static uint16_t g_vbe_prev_disp_x = 0u;
static uint16_t g_vbe_prev_disp_y = 0u;
static uint16_t g_vbe_prev_pitch  = 0u;
static struct SimdFpuCtx g_vbe_simd_ctx;

/* --- Small Helpers --- */

static inline uint8_t inb_hw(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb_hw(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline void invlpg_addr(uint32_t lin) {
    __asm__ volatile("invlpg (%0)" : : "r"(lin) : "memory");
}

/*
 * Probe JEMM386's linear page-table map (?PAGEMAP << 22 = 0xFF800000) once at
 * init by verifying page 0 (IVT/BDA) and the first two pages of g_phys_vga
 * (committed to physical 0xA0000/0xA1000). Falls back gracefully if absent.
 */
static void probe_v86_pte_map(void) {
    volatile uint32_t *pt = (volatile uint32_t *)0xFF800000u;
    uint32_t phys_pg = (uint32_t)g_phys_vga >> 12;
    if ((pt[0] & 0xFFFFF001u) == 0x00000001u &&
        (pt[phys_pg] & 0xFFFFF001u) == 0x000A0001u &&
        (pt[phys_pg + 1u] & 0xFFFFF001u) == 0x000A1001u) {
        g_v86_ptes = pt;
    } else {
        g_v86_ptes = 0;
    }
}

static int vcpi_map_phys_page(void *slot, uint32_t phys_addr) {
    if (!slot || !g_v86_ptes)
        return 0;
    uint32_t lin_pg = (uint32_t)slot >> 12;
    g_v86_ptes[lin_pg] = (phys_addr & 0xFFFFF000u) | 0x03u; /* P_PRES | P_WRITEABLE */
    invlpg_addr((uint32_t)slot);
    return 1;
}

static uint32_t vcpi_pte_phys_or(volatile uint32_t *pt, uint32_t pg, uint32_t fallback_phys) {
    uint32_t pte = pt[pg];
    return (pte & 0x01u) ? (pte & 0xFFFFF000u) : (fallback_phys & 0xFFFFF000u);
}

static void vcpi_sync_pt0_windows(void) {
    if (!g_vcpi_pt0_valid || !g_v86_ptes || !g_vcpi_pt0 || !g_vcpi_client_pt0_phys)
        return;
    if (!vcpi_map_phys_page(g_vcpi_pt0, g_vcpi_client_pt0_phys))
        return;
    volatile uint32_t *pt0 = (volatile uint32_t *)g_vcpi_pt0;
    if ((pt0[0] & 0xFFFFF001u) != 0x00000001u || (pt0[1] & 0xFFFFF001u) != 0x00001001u) {
        g_vcpi_pt0_valid = 0u;
        g_vcpi_in_pm = 0u;
        return;
    }

    uint32_t lfb_phys  = hw_get_vbe_lfb_phys();
    uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
    uint32_t bank_off  = (uint32_t)g_vv.vbe_bank << 16;
    if (lfb_bytes == 0u || bank_off >= lfb_bytes)
        bank_off = 0u;

    for (uint32_t i = 0u; i < 16u; i++) {
        uint32_t desired_phys;
        if (g_vv.virt_active && g_vv.vbe_active && lfb_phys != 0u) {
            uint32_t page_off = bank_off + (i << 12);
            if (page_off >= lfb_bytes)
                page_off = 0u;
            desired_phys = (lfb_phys + page_off) & 0xFFFFF000u;
        } else if (g_vv.virt_active && g_lin_a000) {
            /* Never write P_PRES=0 into DOS/4GW PT0; always map WB shadow RAM */
            desired_phys = vcpi_pte_phys_or(g_v86_ptes, ((uint32_t)g_lin_a000 >> 12) + i,
                                            0x000A0000u + (i << 12));
        } else {
            desired_phys = 0x000A0000u + (i << 12);
        }
        uint32_t cur = pt0[0xA0u + i];
        if ((cur & 0xFFFFF11Fu) != (desired_phys | 0x07u))
            pt0[0xA0u + i] = desired_phys | (cur & 0x0E00u) | 0x07u;
    }

    for (uint32_t i = 0u; i < 8u; i++) {
        uint32_t desired_phys;
        if (g_vv.virt_active && g_lin_b000) {
            desired_phys = vcpi_pte_phys_or(g_v86_ptes, (((uint32_t)g_lin_b000 + 0x8000u) >> 12) + i,
                                            0x000B8000u + (i << 12));
        } else {
            desired_phys = 0x000B8000u + (i << 12);
        }
        uint32_t cur = pt0[0xB8u + i];
        if ((cur & 0xFFFFF11Fu) != (desired_phys | 0x07u))
            pt0[0xB8u + i] = desired_phys | (cur & 0x0E00u) | 0x07u;
    }
    g_vcpi_map_dirty = 0u;
}

static uint32_t vcpi_enable_client_vbe_lfb_wb(void) {
    if (!g_vv.virt_active || !g_vv.vbe_active || !g_vcpi_pt0_valid ||
        g_vcpi_cr3 == 0u || !g_v86_ptes || !g_vcpi_pd || !g_vcpi_pt0)
        return 0u;

    uint32_t lfb_phys  = hw_get_vbe_lfb_phys();
    uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
    if (lfb_phys < 0x00100000u || lfb_bytes == 0u || lfb_phys + lfb_bytes <= lfb_phys)
        return 0u;
    uint32_t lfb_end = lfb_phys + lfb_bytes;

    if (!vcpi_map_phys_page(g_vcpi_pd, g_vcpi_cr3))
        return 0u;
    const volatile uint32_t *pd = (const volatile uint32_t *)g_vcpi_pd;
    if ((pd[0] & 0xFFFFF001u) != (g_vcpi_client_pt0_phys | 0x01u))
        return 0u;

    uint32_t fixed = 0u;
    for (uint32_t pde_i = 0u; pde_i < 1024u; pde_i++) {
        uint32_t pde = pd[pde_i];
        if ((pde & 0x81u) != 0x01u) /* P_PRES=1 && PS=0 */
            continue;
        uint32_t pt_phys = pde & 0xFFFFF000u;
        if (pt_phys < 0x00001000u || pt_phys >= 0xC0000000u || pt_phys == g_vcpi_cr3)
            continue;
        if (!vcpi_map_phys_page(g_vcpi_pt0, pt_phys))
            continue;
        volatile uint32_t *pt = (volatile uint32_t *)g_vcpi_pt0;
        uint32_t pte_start = (pde_i == 0u) ? 0x100u : 0u;
        for (uint32_t pte_i = pte_start; pte_i < 1024u; pte_i++) {
            uint32_t pte = pt[pte_i];
            if ((pte & 0x01u) == 0u)
                continue;
            uint32_t p = pte & 0xFFFFF000u;
            if (p >= lfb_phys && p < lfb_end && (pte & 0x18u) != 0u) {
                pt[pte_i] = pte & ~0x18u; /* clear P_PCD | P_PWT -> PAT WB */
                fixed++;
            }
        }
    }

    vcpi_map_phys_page(g_vcpi_pt0, g_vcpi_client_pt0_phys);
    g_vcpi_lfb_wb_fixed += fixed;
    return fixed;
}

/*
 * Check and clear hardware PTE P_DIRTY (0x40) bits across V86 pages
 * [start_pg, start_pg + npages) and any active VCPI client PT0, issuing `invlpg`
 * for JEMM386's own PTEs so subsequent writes re-mark P_DIRTY.
 * Returns a bitmask of dirty pages relative to start_pg (all bits set if unknown/PM).
 */
static uint32_t v86_consume_dirty_ptes(uint32_t start_pg, uint32_t npages) {
    uint32_t full_mask = (npages >= 32u) ? 0xFFFFFFFFu : ((1u << npages) - 1u);
    if (!g_v86_ptes)
        return full_mask;
    uint32_t dirty_mask = 0u;
    for (uint32_t i = 0u; i < npages; i++) {
        uint32_t pg  = start_pg + i;
        uint32_t pte = g_v86_ptes[pg];
        if ((pte & 0x41u) == 0x41u) { /* P_PRES | P_DIRTY */
            g_v86_ptes[pg] = pte & ~0x40u;
            invlpg_addr(pg << 12);
            if (i < 32u)
                dirty_mask |= (1u << i);
        }
    }
    if (g_vcpi_in_pm || g_pm_tick_lease != 0u) {
        if (g_vcpi_pt0_valid && g_vcpi_pt0 && g_vcpi_client_pt0_phys &&
            vcpi_map_phys_page(g_vcpi_pt0, g_vcpi_client_pt0_phys)) {
            volatile uint32_t *pt0 = (volatile uint32_t *)g_vcpi_pt0;
            if ((pt0[0] & 0xFFFFF001u) != 0x00000001u) {
                g_vcpi_pt0_valid = 0u;
                g_vcpi_in_pm = 0u;
            } else {
                for (uint32_t i = 0u; i < npages; i++) {
                    uint32_t pg  = start_pg + i;
                    uint32_t pte = pt0[pg];
                    if ((pte & 0x41u) == 0x41u)
                        pt0[pg] = pte & ~0x40u;
                }
            }
        }
        dirty_mask = full_mask;
    }
    return dirty_mask;
}

/*
 * IBM VGA Plane-2 character generator 8-block layout (8 KB per 256-glyph block,
 * 32-byte stride per glyph):
 *   For EGA backward compatibility, blocks 0..3 (selected by SR03 bits 1:0 / 3:2)
 *   sit at 16 KB intervals (0x0000, 0x4000, 0x8000, 0xC000), while VGA's extended
 *   blocks 4..7 (when SR03 bit 4 / bit 5 = 1) occupy the odd 8 KB slots in between
 *   (0x2000, 0x6000, 0xA000, 0xE000).
 */
static inline uint32_t plane2_block_off(uint8_t blk) {
    return ((((uint32_t)(blk & 3u) << 1) | (((uint32_t)blk >> 2) & 1u)) * 0x2000u);
}

static inline uint64_t read_tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void mem_zero(void *dst, uint32_t len) {
    uint32_t *d32 = (uint32_t *)dst;
    uint32_t n32 = len >> 2;
    for (uint32_t i = 0; i < n32; i++)
        d32[i] = 0u;
    uint8_t *d8 = (uint8_t *)(d32 + n32);
    for (uint32_t i = 0; i < (len & 3u); i++)
        d8[i] = 0u;
}

static void mem_copy(void *dst, const void *src, uint32_t len) {
    uint32_t *d32 = (uint32_t *)dst;
    const uint32_t *s32 = (const uint32_t *)src;
    uint32_t n32 = len >> 2;
    for (uint32_t i = 0; i < n32; i++)
        d32[i] = s32[i];
    uint8_t *d8 = (uint8_t *)(d32 + n32);
    const uint8_t *s8 = (const uint8_t *)(s32 + n32);
    for (uint32_t i = 0; i < (len & 3u); i++)
        d8[i] = s8[i];
}

/*
 * Compiler-barrier linear address helper and inline-asm BDA accessors.
 * Because the BIOS Data Area lives at linear 0x000004xx (page 0), dereferencing
 * low addresses via plain C pointers at -O2 risks GCC treating near-NULL pointers
 * as undefined; inline assembly memory operands access linear 0x4xx safely.
 */
static inline void *lin_ptr(uint32_t addr) {
    __asm__ volatile("" : "+r"(addr));
    return (void *)(uintptr_t)addr;
}

static inline uint16_t bda_read16(uint32_t addr) {
    uint16_t v;
    __asm__ volatile("movw (%1), %0" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static inline uint8_t bda_read8(uint32_t addr) {
    uint8_t v;
    __asm__ volatile("movb (%1), %0" : "=q"(v) : "r"(addr) : "memory");
    return v;
}

static inline void bda_write8(uint32_t addr, uint8_t v) {
    __asm__ volatile("movb %0, (%1)" : : "q"(v), "r"(addr) : "memory");
}

static inline void bda_write16(uint32_t addr, uint16_t v) {
    __asm__ volatile("movw %0, (%1)" : : "r"(v), "r"(addr) : "memory");
}

/*
 * Sanitize BDA video status fields before invoking the physical S3 Savage VBIOS:
 *   Native S3 VBIOS Mode 07h sets BDA 0x487 = 0x6E (bit 3 = VGA Inactive,
 *   bit 1 = Mono) and 0x488 = 0x0B. Leaving those bits set causes subsequent
 *   S3 BIOS color/VBE mode sets to assume the VGA subsystem is inactive and
 *   skip VGA/VBE teardown.
 */
static void sanitize_s3_bios_bda(void) {
    bda_write16(0x463u, 0x03D4u);
    bda_write8(0x487u, (uint8_t)(bda_read8(0x487u) & ~0x0Eu));
    bda_write8(0x488u, 0x09u);
}

static inline void clear_dac_dirty(void) {
    if (g_dac_dirty_cnt != 0u) {
        mem_zero(g_dac_dirty, sizeof(g_dac_dirty));
        g_dac_dirty_cnt = 0u;
    }
    g_dac_full_dirty = 0u;
}

void vv_reset_vsync70(void) {
    g_v70_next_tsc      = 0ULL;
    g_v70_vb_end_tsc    = 0ULL;
    g_v70_scan_next_tsc = 0ULL;
}

static void reset_sync_tracking(int keep_scan_timestamps) {
    uint64_t last_scan_tsc = g_vv.sync.last_scan_tsc;
    uint16_t last_scan_bda = g_vv.sync.last_scan_bda;
    mem_zero(&g_vv.sync, sizeof(g_vv.sync));
    mem_zero(g_prev_row_chunks_lo, sizeof(g_prev_row_chunks_lo));
    mem_zero(g_prev_row_chunks_hi, sizeof(g_prev_row_chunks_hi));
    clear_dac_dirty();
    g_dac_full_dirty        = 1u;
    vv_reset_vsync70();
    g_vv.sync.vram_dirty    = 1u;
    g_vv.sync.pal_dirty     = 1u;
    g_vv.sync.force_redraw  = 1u;
    g_vv.sync.last_scan_bda = keep_scan_timestamps ? last_scan_bda : 0xFFFFu;
    g_vv.sync.last_scan_tsc = keep_scan_timestamps ? last_scan_tsc : 0u;
    g_vv.sync.prev_cur_pos  = 0xFFFFFFFFu;
    g_vv.sync.prev_cur_shp  = 0xFFFFu;
    g_vv.sync.prev_start_ad = 0xFFFFu;
    g_vv.sync.prev_preset   = 0xFFu;
    g_vv.sync.prev_pel      = 0xFFu;
    g_vv.sync.prev_split_y  = 0xFFFFFFFFu;
    g_vbe_hash_valid        = 0u;
}

/* --- VGA 6-bit DAC & Attribute Controller Palettes --- */

/*
 * VGA 6-bit DAC -> RGB565 lookup tables:
 *   `g_vv.dac565_raw[i]` caches the unmasked RGB565 color for DAC entry `i`.
 *   `g_vv.dac565[i]` applies the 0x3C6 Pel Mask (`dac565_raw[i & pel_mask]`) so
 *   scanout loops never have to mask palette indices per pixel. `g_dac32[0..255]`
 *   and `g_dac32[256..511]` mirror `c` and `c << 16` for 32-bit `blit_8to16_row()`.
 *   When `pel_mask` is 0xFF (the common case), `dac_set_entry()` updates both
 *   tables directly and marks per-index dirty flags only when RGB565 changes;
 *   when `pel_mask != 0xFF`, `pel_dirty` defers rebuilding `dac565[]` until
 *   the start of the next rendered frame.
 */
static uint16_t rgb6_to_565(uint8_t r6, uint8_t g6, uint8_t b6) {
    uint16_t r = (uint16_t)((r6 & 0x3Fu) >> 1);
    uint16_t b = (uint16_t)((b6 & 0x3Fu) >> 1);
    if (g_pixel_555) {
        uint16_t g = (uint16_t)((g6 & 0x3Fu) >> 1);
        return (uint16_t)((r << 10) | (g << 5) | b);
    }
    uint16_t g = (uint16_t)(g6 & 0x3Fu);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static void rebuild_pel_dac(void) {
    uint8_t mask = g_vv.regs.pel_mask;
    for (uint32_t i = 0; i < 256u; i++) {
        uint16_t c = g_vv.dac565_raw[i & mask];
        g_vv.dac565[i]    = c;
        g_dac32[i]        = (uint32_t)c;
        g_dac32[256u + i] = (uint32_t)c << 16;
    }
}

static void ensure_dac_format(void) {
    if (g_dac_built_555 == g_pixel_555)
        return;
    g_dac_built_555 = g_pixel_555;
    for (uint32_t i = 0; i < 256u; i++)
        g_vv.dac565_raw[i] = rgb6_to_565(g_vv.dac[i][0], g_vv.dac[i][1], g_vv.dac[i][2]);
    rebuild_pel_dac();
    g_vv.sync.pal_dirty = 1u;
    g_dac_full_dirty = 1u;
    g_vv.sync.force_redraw = 1u;
}

static int dac_set_entry(uint8_t idx, uint8_t r6, uint8_t g6, uint8_t b6) {
    r6 &= 0x3Fu;
    g6 &= 0x3Fu;
    b6 &= 0x3Fu;
    g_vv.dac[idx][0] = r6;
    g_vv.dac[idx][1] = g6;
    g_vv.dac[idx][2] = b6;
    uint16_t c = rgb6_to_565(r6, g6, b6);
    uint16_t old_raw = g_vv.dac565_raw[idx];
    g_vv.dac565_raw[idx] = c;
    if (g_vv.regs.pel_mask == 0xFFu) {
        if (g_vv.dac565[idx] != c) {
            g_vv.dac565[idx]    = c;
            g_dac32[idx]        = (uint32_t)c;
            g_dac32[256u + idx] = (uint32_t)c << 16;
            if (!g_dac_dirty[idx]) {
                g_dac_dirty[idx] = 1u;
                g_dac_dirty_cnt++;
            }
            return 1;
        }
        return 0;
    }
    if (old_raw != c) {
        g_vv.sync.pel_dirty = 1u;
        g_dac_full_dirty = 1u;
        return 1;
    }
    return 0;
}

static void hw_mirror_dac_init(void) {
    if (!hw_is_overlay_backend()) {
        outb_hw(0x3C7u, 0u);
        for (uint32_t i = 0u; i < 256u; i++) {
            g_hw_dac_shadow[i][0] = inb_hw(0x3C9u) & 0x3Fu;
            g_hw_dac_shadow[i][1] = inb_hw(0x3C9u) & 0x3Fu;
            g_hw_dac_shadow[i][2] = inb_hw(0x3C9u) & 0x3Fu;
        }
        outb_hw(0x3C7u, 0u);
    } else {
        int keep_dac0_black = hw_primary_uses_dac();
        outb_hw(0x3C8u, 0u);
        for (uint32_t i = 0u; i < 256u; i++) {
            uint8_t r6 = (i == 0u && keep_dac0_black) ? 0u : (g_vv.dac[i][0] & 0x3Fu);
            uint8_t g6 = (i == 0u && keep_dac0_black) ? 0u : (g_vv.dac[i][1] & 0x3Fu);
            uint8_t b6 = (i == 0u && keep_dac0_black) ? 0u : (g_vv.dac[i][2] & 0x3Fu);
            g_hw_dac_shadow[i][0] = r6;
            g_hw_dac_shadow[i][1] = g6;
            g_hw_dac_shadow[i][2] = b6;
            outb_hw(0x3C9u, r6);
            outb_hw(0x3C9u, g6);
            outb_hw(0x3C9u, b6);
        }
        outb_hw(0x3C7u, 0u);
    }
    outb_hw(0x3C8u, 0u);
    uint8_t st_wr = inb_hw(0x3C7u) & 0x03u;
    outb_hw(0x3C7u, 0u);
    uint8_t st_rd = inb_hw(0x3C7u) & 0x03u;
    if (st_rd != st_wr) {
        g_hw_dac_read_state  = st_rd;
        g_hw_dac_state_valid = 1u;
    } else {
        g_hw_dac_read_state  = 3u;
        g_hw_dac_state_valid = 0u;
    }
    g_hw_dac_init_done    = 1u;
    g_hw_dac_mirror_stale = 0u;
    g_hw_dac_pend         = 0u;
    g_hw_dac_prev_w       = 0u;
}

static inline void maybe_mirror_dac_init(void) {
    if (!g_hw_dac_init_done || g_vcpi_in_pm || g_pm_tick_lease != 0u)
        hw_mirror_dac_init();
    else if (hw_is_overlay_backend())
        g_hw_dac_mirror_stale = 1u;
}

static void hw_mirror_dac_entry(uint8_t idx, uint8_t r6, uint8_t g6, uint8_t b6) {
    if (!g_vv.virt_active || !g_hw_dac_init_done || !hw_is_overlay_backend())
        return;
    if (!g_vcpi_in_pm && g_pm_tick_lease == 0u) {
        g_hw_dac_mirror_stale = 1u;
        return;
    }
    if (idx == 0u && hw_primary_uses_dac()) {
        r6 = 0u;
        g6 = 0u;
        b6 = 0u;
    } else {
        r6 &= 0x3Fu;
        g6 &= 0x3Fu;
        b6 &= 0x3Fu;
    }
    if (g_hw_dac_shadow[idx][0] == r6 &&
        g_hw_dac_shadow[idx][1] == g6 &&
        g_hw_dac_shadow[idx][2] == b6)
        return;
    g_hw_dac_shadow[idx][0] = r6;
    g_hw_dac_shadow[idx][1] = g6;
    g_hw_dac_shadow[idx][2] = b6;
    outb_hw(0x3C8u, idx);
    outb_hw(0x3C9u, r6);
    outb_hw(0x3C9u, g6);
    outb_hw(0x3C9u, b6);
    outb_hw(0x3C7u, 0u);
}

static void sync_hw_dac_from_pm(void) {
    if (!g_vv.virt_active || !g_hw_dac_init_done)
        return;
    if (!g_vcpi_in_pm && g_pm_tick_lease == 0u) {
        g_hw_dac_pend = 0u;
        return;
    }
    if (g_hw_dac_state_valid) {
        /* O(1) skip while physical DAC remains in probed Read Mode */
        if ((inb_hw(0x3C7u) & 0x03u) == g_hw_dac_read_state) {
            g_hw_dac_pend = 0u;
            return;
        }
    }
    /* Anti-tear: wait until non-zero 0x3C8 write index stabilizes across at most two IRQ samples */
    uint8_t cur_w = inb_hw(0x3C8u);
    if (g_scan_in_irq && cur_w != 0u &&
        (g_hw_dac_pend == 0u || (cur_w != g_hw_dac_prev_w && g_hw_dac_pend < 2u))) {
        g_hw_dac_prev_w = cur_w;
        g_hw_dac_pend++;
        return;
    }
    g_hw_dac_pend = 0u;
    outb_hw(0x3C7u, 0u);
    int changed = 0;
    for (uint32_t i = 0u; i < 256u; i++) {
        uint8_t r6 = inb_hw(0x3C9u) & 0x3Fu;
        uint8_t g6 = inb_hw(0x3C9u) & 0x3Fu;
        uint8_t b6 = inb_hw(0x3C9u) & 0x3Fu;
        if (r6 != g_hw_dac_shadow[i][0] ||
            g6 != g_hw_dac_shadow[i][1] ||
            b6 != g_hw_dac_shadow[i][2]) {
            g_hw_dac_shadow[i][0] = r6;
            g_hw_dac_shadow[i][1] = g6;
            g_hw_dac_shadow[i][2] = b6;
            if (dac_set_entry((uint8_t)i, r6, g6, b6))
                changed = 1;
        }
    }
    outb_hw(0x3C7u, 0u);
    if (changed) {
        g_hw_dac_sync_cnt++;
        g_vv.sync.pal_dirty = 1u;
        g_vv.sync.vram_dirty = 1u;
    }
}

static void dac_sum_grayscale(uint8_t start_idx, uint16_t count) {
    uint16_t cnt = (count > 256u) ? 256u : count;
    int changed = 0;
    for (uint16_t i = 0; i < cnt; i++) {
        uint8_t idx = (uint8_t)((start_idx + i) & 0xFFu);
        uint32_t r = g_vv.dac[idx][0];
        uint32_t g = g_vv.dac[idx][1];
        uint32_t b = g_vv.dac[idx][2];
        uint8_t gray = (uint8_t)((77u * r + 151u * g + 28u * b + 128u) >> 8);
        if (gray > 63u) gray = 63u;
        if (dac_set_entry(idx, gray, gray, gray))
            changed = 1;
    }
    if (changed)
        g_vv.sync.pal_dirty = 1u;
}

static void init_default_dac(int dac_mode) {
    g_vv.dac_inited = 1u;
    g_vv.sync.pal_dirty = 1u;
    g_dac_full_dirty = 1u;
    if (dac_mode == 2) {
        /* IBM VGA Mode 07h monochrome 64-entry DAC: bits 4:3 = (intensity, video) */
        for (uint32_t i = 0; i < 64u; i++) {
            uint8_t sel = (uint8_t)((i >> 3) & 3u);
            uint8_t v = (sel == 1u) ? 42u : ((sel == 3u) ? 63u : 0u);
            dac_set_entry((uint8_t)i, v, v, v);
        }
        for (uint32_t i = 64u; i < 256u; i++)
            dac_set_entry((uint8_t)i, 0u, 0u, 0u);
        return;
    }

    /* First 64 entries = standard EGA 6-bit RGB table */
    for (uint32_t i = 0; i < 64u; i++) {
        uint8_t r = (uint8_t)((((i >> 2) & 1u) * 42u) + (((i >> 5) & 1u) * 21u));
        uint8_t g = (uint8_t)((((i >> 1) & 1u) * 42u) + (((i >> 4) & 1u) * 21u));
        uint8_t b = (uint8_t)((((i >> 0) & 1u) * 42u) + (((i >> 3) & 1u) * 21u));
        if (i == 20u) { r = 42u; g = 21u; b = 0u; } /* EGA brown */
        dac_set_entry((uint8_t)i, r, g, b);
    }

    if (dac_mode == 0) {
        for (uint32_t i = 64u; i < 256u; i++)
            dac_set_entry((uint8_t)i, 0u, 0u, 0u);
        return;
    }

    /* Mode 13h standard VGA palette: 0..15 EGA, 16..31 gray ramp, 32..247 HSV cube */
    static const uint8_t ega16[16][3] = {
        { 0, 0, 0}, { 0, 0,42}, { 0,42, 0}, { 0,42,42},
        {42, 0, 0}, {42, 0,42}, {42,21, 0}, {42,42,42},
        {21,21,21}, {21,21,63}, {21,63,21}, {21,63,63},
        {63,21,21}, {63,21,63}, {63,63,21}, {63,63,63}
    };
    static const uint8_t gray16[16] = {
        0, 5, 8, 11, 14, 17, 20, 24, 28, 32, 36, 40, 45, 50, 56, 63
    };
    for (uint32_t i = 0; i < 16u; i++) {
        dac_set_entry((uint8_t)i, ega16[i][0], ega16[i][1], ega16[i][2]);
        dac_set_entry((uint8_t)(16u + i), gray16[i], gray16[i], gray16[i]);
    }

    /* 3 intensity bands x 3 saturations x 24 hues (indices 32..247) */
    static const uint8_t hi_val[3]  = { 63u, 36u, 20u };
    static const uint8_t lo_sat[3][3] = {
        { 0u, 31u, 45u },
        { 0u, 18u, 25u },
        { 0u, 10u, 14u }
    };
    uint32_t idx = 32u;
    for (uint32_t b = 0; b < 3u; b++) {
        uint32_t vmax = hi_val[b];
        for (uint32_t s = 0; s < 3u; s++) {
            uint32_t vmin = lo_sat[b][s];
            uint32_t span = vmax - vmin;
            for (uint32_t h = 0; h < 24u; h++) {
                uint32_t r = vmin, g = vmin, bl = vmin;
                uint32_t seg = h / 4u;
                uint32_t rem = h % 4u;
                uint32_t up = vmin + (span * rem) / 4u;
                uint32_t dn = vmax - (span * rem) / 4u;
                if      (seg == 0u) { r = up;   g = vmin; bl = vmax; }
                else if (seg == 1u) { r = vmax; g = vmin; bl = dn;   }
                else if (seg == 2u) { r = vmax; g = up;   bl = vmin; }
                else if (seg == 3u) { r = dn;   g = vmax; bl = vmin; }
                else if (seg == 4u) { r = vmin; g = vmax; bl = up;   }
                else                { r = vmin; g = dn;   bl = vmax; }
                dac_set_entry((uint8_t)idx++, (uint8_t)r, (uint8_t)g, (uint8_t)bl);
            }
        }
    }
    for (uint32_t i = 248u; i < 256u; i++)
        dac_set_entry((uint8_t)i, 0u, 0u, 0u);
}

static void load_rom_font_block(uint8_t height, uint8_t block) {
    if (!g_vram)
        return;
    uint8_t fh = (height <= 8u) ? 8u : ((height <= 14u) ? 14u : 16u);
    const uint8_t *src = (fh == 8u) ? g_font8x8 : ((fh == 14u) ? g_font8x14 : g_font8x16);
    uint32_t base = plane2_block_off(block);
    for (uint32_t i = 0; i < 0x2000u; i++)
        g_vram[base + i] &= ~0x00FF0000u;
    for (uint32_t ch = 0; ch < 256u; ch++) {
        uint32_t dst_off = base + (ch << 5);
        const uint8_t *g = &src[ch * fh];
        for (uint32_t r = 0; r < fh; r++)
            g_vram[dst_off + r] |= ((uint32_t)g[r] << 16);
    }
}

/*
 * Synthesize the active 16-entry Attribute Controller -> RGB565 palette (`pal16`):
 *   - `AC12` (Color Plane Enable, bits 3:0) masks the 4-bit pixel value before
 *     indexing `AC[0..15]` (e.g., `AC12 = 0x05` in Mode 0Fh masks planes 1 & 3 to 0;
 *     `AC12 = 0x00` blanks all pixels to `AC[0]`).
 *   - `AC10` bit 7 (`P54S`) controls how `AC14` (Color Select) supplies upper DAC
 *     index bits: normally `AC14` bits 3:2 supply DAC bits 7:6 and `AC[i]` supplies
 *     bits 5:0, whereas `P54S = 1` also replaces `AC[i]` bits 5:4 with `AC14` bits 1:0
 *     for rapid 16-color palette page flipping.
 */
static void build_ac_pal16(uint16_t pal16[16]) {
    uint8_t p54s     = (g_vv.regs.ac[0x10] & 0x80u) ? 1u : 0u;
    uint8_t csel_hi  = (uint8_t)((g_vv.regs.ac[0x14] & 0x0Cu) << 4);
    uint8_t csel_lo  = (uint8_t)((g_vv.regs.ac[0x14] & 0x03u) << 4);
    uint8_t plane_en = g_vv.regs.ac[0x12] & 0x0Fu;
    for (uint32_t i = 0; i < 16u; i++) {
        uint8_t raw = g_vv.regs.ac[i & plane_en];
        uint8_t idx = p54s ? ((raw & 0x0Fu) | csel_lo | csel_hi)
                           : ((raw & 0x3Fu) | csel_hi);
        pal16[i] = g_vv.dac565[idx];
    }
}

static void sync_cga_ac_palette(void) {
    uint8_t mode = g_vv.regs.mode;
    uint8_t cga  = g_vv.regs.cga_color;
    if (mode == 0x06u) {
        g_vv.regs.ac[0] = 0u;
        g_vv.regs.ac[1] = g_ega16_to_dac[cga & 0x0Fu];
    } else if (mode == 0x04u || mode == 0x05u) {
        const uint8_t *ptbl;
        if (mode == 0x05u) {
            ptbl = (cga & 0x10u) ? g_cga_pal5_hi : g_cga_pal5_lo;
        } else {
            uint32_t pal_sel = (cga >> 5) & 1u;
            ptbl = (cga & 0x10u) ? g_cga_pal_hi[pal_sel] : g_cga_pal_lo[pal_sel];
        }
        g_vv.regs.ac[0] = g_ega16_to_dac[cga & 0x0Fu];
        for (uint32_t i = 1; i < 4u; i++)
            g_vv.regs.ac[i] = g_ega16_to_dac[ptbl[i]];
    }
}

/* --- Mode Predicates & V86 Page Mapping Helpers --- */

static inline int is_text_mode(void) {
    return ((g_vv.regs.ac[0x10] & 0x01u) == 0u) && ((g_vv.regs.gc[0x06] & 0x01u) == 0u);
}

/*
 * Detect CGA interleaved graphics at 0xB8000 (Modes 04h, 05h, 06h):
 *   On IBM VGA, all three CGA graphics modes map 0xB8000 (`GC06` bits 3:2 = 11b)
 *   with `CRTC 0x17` bit 0 (`CMS0`) cleared so row-scan bit 0 drives `MA13`
 *   (`0x2000` odd/even scanline bank interleave). Mode 04h/05h additionally set
 *   `GC05` bit 5 (`0x20`, 2bpp shift interleave), whereas Mode 06h (`640x200`
 *   1bpp) leaves `GC05 = 0x00`.
 */
static inline int is_cga_gfx_mode(void) {
    return !is_text_mode()
        && ((g_vv.regs.gc[0x06] & 0x0Cu) == 0x0Cu)
        && ((g_vv.regs.crtc[0x17] & 0x01u) == 0u);
}

static inline int is_cga_mode6(void) {
    return (g_vv.regs.mode == 0x06u)
        || (((g_vv.regs.gc[0x05] & 0x20u) == 0u) && is_cga_gfx_mode());
}

static inline uint32_t text_buf_offset(void) {
    return (g_vv.regs.mode == 0x07u || (g_vv.regs.gc[0x06] & 0x0Cu) == 0x08u) ? 0u : 0x8000u;
}

/*
 * Remap the V86 task's 0xA0000..0xBFFFF page table entries:
 *   - 0xB8000..0xBFFFF normally points to `g_lin_b000 + 0x8000` (color text & CGA),
 *     or `g_unmapped_vga` (`b8_trapped = 1`) when a text-mode program disables
 *     Odd/Even chaining (`GC06=0x0C`, `SR04` bit 2) to access Plane-2 font RAM
 *     through `0xB8000` (e.g. Future Crew's `YO.EXE`).
 *   - 0xB0000..0xB7FFF (`b0_mapped`) is mapped ONLY when Mode 07h is active;
 *     otherwise it stays mapped to its original physical frames so systems or TSRs
 *     using B000-B7FF (e.g., JEMM386 UMBs) are never clobbered.
 *   - 0xA0000..0xAFFFF maps either `g_lin_a000` (direct zero-trap RAM for Chain-4
 *     Mode 13h / Mode Q) or `g_unmapped_vga` (uncommitted pages, P_PRES=0, forcing
 *     V86 reads/writes into `vv_pf_handler()` for planar EGA/VGA/Mode X/Plane-2).
 */
static void map_vga_windows(int planar_trap, int want_b0, int trap_b0, int trap_b8) {
    if (!g_vm_handle || !g_lin_b000)
        return;
    if (want_b0) {
        uint32_t b0_src = trap_b0 ? (uint32_t)g_unmapped_vga : (uint32_t)g_lin_b000;
        if (!g_vv.b0_mapped || (trap_b0 != (int)g_vv.b0_trapped)) {
            vmm_lin_map_into_v86(b0_src >> 12, g_vm_handle, 0xB0u, 8u, 0u);
            g_vv.b0_mapped = 1u;
            g_vv.b0_trapped = trap_b0 ? 1u : 0u;
        }
    } else if (g_vv.b0_mapped && g_phys_vga) {
        vmm_lin_map_into_v86(((uint32_t)g_phys_vga + 0x10000u) >> 12, g_vm_handle, 0xB0u, 8u, 0u);
        g_vv.b0_mapped = 0u;
        g_vv.b0_trapped = 0u;
    }
    if (trap_b8) {
        vmm_lin_map_into_v86((uint32_t)g_unmapped_vga >> 12, g_vm_handle, 0xB8u, 8u, 0u);
        g_vv.b8_trapped = 1u;
    } else {
        vmm_lin_map_into_v86(((uint32_t)g_lin_b000 + 0x8000u) >> 12, g_vm_handle, 0xB8u, 8u, 0u);
        g_vv.b8_trapped = 0u;
    }
    if (planar_trap) {
        vmm_lin_map_into_v86((uint32_t)g_unmapped_vga >> 12, g_vm_handle, 0xA0u, 16u, 0u);
        g_vv.planar_trapped = 1u;
    } else {
        vmm_lin_map_into_v86((uint32_t)g_lin_a000 >> 12, g_vm_handle, 0xA0u, 16u, 0u);
        g_vv.planar_trapped = 0u;
    }
    g_vcpi_map_dirty = 1u;
    if (g_vcpi_pt0_valid)
        vcpi_sync_pt0_windows();
}

static inline int is_fast_chain4(void) {
    return ((g_vv.regs.seq[0x04] & 0x08u) != 0u)
        && ((g_vv.regs.crtc[0x14] & 0x40u) != 0u);
}

/*
 * Convert VRAM layout when entering or leaving the fast zero-trap Chain-4+DW
 * window (`SR04[3]=1 && CR14[6]=1`, e.g. standard Mode 13h / Mode Q):
 *   On real IBM VGA hardware, Chain-4 routes CPU byte address `A` to plane `A & 3`
 *   at planar offset `(A & ~3) | (A >> 14)` (`A15:A14 -> P1:P0`), and CRTC Doubleword
 *   (`CR14[6]=1`) fetches `(MA << 2) | ((MA >> 12) & 3)` (`MA13:MA12 -> P1:P0`).
 *   Scattering/gathering `((uint32_t *)g_lin_a000)[i] <-> g_vram[(i << 2) | ((i >> 12) & 3)]`
 *   matches hardware 16 KB bank wrapping byte-for-byte with 16,384 dword transfers.
 */
static void sync_chain4_to_planar(int to_planar) {
    uint32_t *lin32 = (uint32_t *)g_lin_a000;
    if (to_planar) {
        for (uint32_t i = 0; i < 16384u; i++) {
            uint32_t off = ((i << 2) | ((i >> 12) & 3u)) & 0xFFFFu;
            g_vram[off] = lin32[i];
        }
    } else {
        for (uint32_t i = 0; i < 16384u; i++) {
            uint32_t off = ((i << 2) | ((i >> 12) & 3u)) & 0xFFFFu;
            lin32[i] = g_vram[off];
        }
    }
}

/* --- Mode State & Secondary Stream Geometry Sync --- */

/*
 * Derive the active source resolution (`out_w` x `out_h`) directly from live
 * virtual CRTC / Attribute / Graphics Controller registers rather than trusting
 * `regs.mode` alone. This allows tweaked modes programmed purely via I/O ports—
 * such as 160x100 text (`CR09=0x43`), 40x30 double-scanned text (`CR09=0x87`),
 * 80x43/80x50, 256x256 Mode Q, 320x240 / 360x240 / 320x400 Mode X, and dynamic
 * `CRTC 0x09` vertical stretch—to scale at their exact pixel dimensions.
 */
static void compute_mode_geom(uint32_t *out_w, uint32_t *out_h) {
    uint32_t vde = (uint32_t)g_vv.regs.crtc[0x12]
                 | (((uint32_t)g_vv.regs.crtc[0x07] & 0x02u) << 7)
                 | (((uint32_t)g_vv.regs.crtc[0x07] & 0x40u) << 3);
    uint32_t dbl = ((g_vv.regs.crtc[0x09] & 0x80u) != 0u) ? 2u : 1u;
    uint32_t scan_div = dbl * ((uint32_t)(g_vv.regs.crtc[0x09] & 0x1Fu) + 1u);

    if (is_text_mode()) {
        uint32_t cols = (uint32_t)g_vv.regs.crtc[0x01] + 1u;
        if (cols < 20u || cols > 100u) cols = 80u;
        uint32_t ch = (uint32_t)(g_vv.regs.crtc[0x09] & 0x1Fu) + 1u;
        if (ch < 2u) ch = 16u;
        uint32_t vscan = (vde + 1u) / dbl;
        uint32_t rows = vscan / ch;
        if (rows < 12u || rows > 100u) rows = 25u;
        uint32_t w = cols * 8u;
        uint32_t h = rows * ch;
        if (h > 600u) {
            rows = 600u / ch;
            if (rows < 12u) { ch = 16u; rows = 25u; }
            h = rows * ch;
        }
        *out_w = w;
        *out_h = h;
        return;
    }

    if (is_cga_gfx_mode()) {
        *out_w = is_cga_mode6() ? 640u : 320u;
        *out_h = 200u;
        return;
    }

    uint32_t hde = (uint32_t)g_vv.regs.crtc[0x01] + 1u;
    uint32_t w = (g_vv.regs.ac[0x10] & 0x40u) ? (hde * 4u) : (hde * 8u);
    uint32_t h = (vde + 1u) / scan_div;

    if (w < 160u || w > 800u) w = 320u;
    if (h < 32u || h > 600u) h = 200u;
    *out_w = w;
    *out_h = h;
}

static void configure_active_scaler(int force_redraw_on_change) {
    uint32_t pw      = hw_get_panel_w();
    uint32_t ph      = hw_get_panel_h();
    uint32_t pitch   = hw_get_lfb_pitch();
    uint32_t b0      = hw_get_s2_buf_off(0u);
    uint32_t b1      = hw_get_s2_buf_off(1u);
    uint32_t bcap    = hw_get_s2_buf_cap();
    uint32_t bavail  = hw_get_s2_avail_bytes();
    uint8_t  backend = hw_get_active_backend();
    uint8_t  sc_mask = hw_get_cfg_scalers();

    int chg = scaler_configure(g_vv.cur_src_w, g_vv.cur_src_h, g_lb1610_mode, backend,
                               hw_get_overlay_caps(), sc_mask, hw_get_eff_simd_level(),
                               g_pixel_555, pw, ph, pitch, b0, b1, bcap, bavail);
    if (hw_is_overlay_backend()) {
        uint32_t sw = g_vv.cur_src_w, sh = g_vv.cur_src_h;
        uint32_t dx = 0u, dy = 0u, dw = pw, dh = ph;
        scaler_get_pre_size(&sw, &sh);
        scaler_get_dst_rect(&dx, &dy, &dw, &dh);
        if (scaler_is_single_buffered())
            g_vv.front_buf = 0u;
        int interp_en = (sc_mask & SCALER_BIT_BILINEAR) ? 1 : 0;
        hw_set_sec_stream_rect(sw, sh, dx, dy, dw, dh, hw_get_s2_buf_off(g_vv.front_buf), interp_en);
    }
    if (chg && force_redraw_on_change) {
        g_vv.other_buf_stale = 1u;
        g_vv.sync.force_redraw = 1u;
    }
}

static void clear_hw_overlay_buffers(uint32_t w, uint32_t h) {
    if (hw_is_overlay_backend() && g_lfb) {
        uint32_t pitch_b = hw_align_overlay_pitch(w);
        uint32_t clear_bytes = pitch_b * h;
        uint32_t b0 = hw_get_s2_buf_off(0u);
        uint32_t b1 = hw_get_s2_buf_off(1u);
        if (clear_bytes <= hw_get_s2_avail_bytes())
            mem_zero((void *)(g_lfb + b0), clear_bytes);
        if (b1 != b0 && clear_bytes <= hw_get_s2_buf_cap())
            mem_zero((void *)(g_lfb + b1), clear_bytes);
    }
}

/*
 * Reconcile `regs.mode`, Chain-4 <-> planar storage, V86 page mappings, and the
 * active display scaler whenever mode or timing registers change.
 */
static void sync_geom_and_mapping(void) {
    if (!g_vv.virt_active || g_vv.vbe_active)
        return;

    int is_gfx = !is_text_mode();
    uint8_t prev_mode = g_vv.regs.mode;
    uint8_t mode = prev_mode;

    if (!is_gfx) {
        if ((g_vv.regs.gc[0x06] & 0x0Cu) == 0x08u) {
            mode = 0x07u;
        } else if (mode > 0x07u || (mode >= 0x04u && mode <= 0x06u) ||
                   (mode == 0x07u && (g_vv.regs.gc[0x06] & 0x0Cu) == 0x0Cu)) {
            uint8_t bm = bda_read8(0x449u) & 0x7Fu;
            mode = (bm <= 0x03u) ? bm : (((g_vv.regs.crtc[0x01] + 1u) <= 40u) ? 0x01u : 0x03u);
        }
    } else if (g_vv.regs.ac[0x10] & 0x40u) {
        mode = 0x13u;
    } else if (is_cga_gfx_mode()) {
        if ((g_vv.regs.gc[0x05] & 0x20u) == 0u || (g_vv.regs.crtc[0x01] + 1u) >= 80u)
            mode = 0x06u;
        else if (mode != 0x05u)
            mode = 0x04u;
    }
    g_vv.regs.mode = mode;

    uint32_t w = 640u, h = 400u;
    compute_mode_geom(&w, &h);

    int is_cga = is_cga_gfx_mode();
    if (is_gfx && !(g_vv.regs.ac[0x10] & 0x40u) && !is_cga &&
        (g_vv.regs.mode <= 0x07u || g_vv.regs.mode == 0x13u)) {
        if (h <= 200u)
            g_vv.regs.mode = (w <= 320u) ? 0x0Du : 0x0Eu;
        else if (h <= 350u)
            g_vv.regs.mode = ((g_vv.regs.ac[0x12] & 0x0Fu) == 0x05u ||
                              !(g_vv.regs.misc_out & 0x01u)) ? 0x0Fu : 0x10u;
        else
            g_vv.regs.mode = (g_vv.regs.seq[0x02] == 1u ||
                              (g_vv.regs.ac[0x12] & 0x0Fu) == 1u ||
                              g_vv.regs.ac[0x01] == 0x3Fu) ? 0x11u : 0x12u;
    }

    if (is_cga && prev_mode != g_vv.regs.mode) {
        sync_cga_ac_palette();
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
    }

    uint8_t fast_c4 = is_fast_chain4() ? 1u : 0u;
    if (is_gfx && !is_cga) {
        if (g_vv.chain4_prev && !fast_c4) {
            sync_chain4_to_planar(1);
            g_vv.sync.force_redraw = 1u;
        } else if (!g_vv.chain4_prev && fast_c4) {
            sync_chain4_to_planar(0);
            g_vv.sync.force_redraw = 1u;
        }
    }
    g_vv.chain4_prev = fast_c4;

    if (prev_mode != g_vv.regs.mode)
        g_vv.sync.force_redraw = 1u;

    int want_b0 = (g_vv.regs.mode == 0x07u || (g_vv.regs.gc[0x06] & 0x0Cu) == 0x08u) ? 1 : 0;
    int text_font_a0 = (!is_gfx && (g_vv.regs.gc[0x06] & 0x0Cu) <= 0x04u) ? 1 : 0;
    int text_seq_p2 = (!is_gfx && ((g_vv.regs.gc[0x06] & 0x02u) == 0u) &&
                       ((g_vv.regs.seq[0x04] & 0x04u) != 0u) &&
                       ((g_vv.regs.seq[0x02] & 0x0Fu) == 0x04u || (g_vv.regs.gc[0x04] & 0x03u) == 0x02u)) ? 1 : 0;
    int text_font_b8 = (text_seq_p2 && (g_vv.regs.gc[0x06] & 0x0Cu) == 0x0Cu) ? 1 : 0;
    int text_font_b0 = (text_seq_p2 && (g_vv.regs.gc[0x06] & 0x0Cu) == 0x08u) ? 1 : 0;
    int want_planar_trap = ((is_gfx && !is_cga && !fast_c4) || text_font_a0) ? 1 : 0;
    if (!g_vv.windows_mapped || want_planar_trap != (int)g_vv.planar_trapped ||
        want_b0 != (int)g_vv.b0_mapped || text_font_b0 != (int)g_vv.b0_trapped ||
        text_font_b8 != (int)g_vv.b8_trapped) {
        if (want_b0 != (int)g_vv.b0_mapped)
            g_vv.sync.force_redraw = 1u;
        map_vga_windows(want_planar_trap, want_b0, text_font_b0, text_font_b8);
        g_vv.windows_mapped = 1u;
    }

    uint8_t now_gfx = is_gfx ? 1u : 0u;
    int mode_kind_chg = (now_gfx != g_vv.was_gfx);
    if (mode_kind_chg) {
        g_vv.was_gfx = now_gfx;
        g_vv.sync.force_redraw = 1u;
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
        g_vv.other_buf_stale = 1u;
    }

    if (w != g_vv.cur_src_w || h != g_vv.cur_src_h) {
        int same_stride = (w == g_vv.cur_src_w && g_vv.cur_src_w != 0u && !mode_kind_chg);
        g_vv.cur_src_w = w;
        g_vv.cur_src_h = h;
        g_vv.other_buf_stale = 1u;
        g_vv.sync.force_redraw = 1u;
        if (!same_stride) {
            g_vv.front_buf = 0u;
            clear_hw_overlay_buffers(w, h);
        }
        configure_active_scaler(0);
    }
    g_vv.sync.vram_dirty = 1u;
}

/*
 * Clean-room IBM VGA 64-byte Video Parameter Table (VPT) entries derived from
 * the IBM VGA Technical Reference, covering modes 00h..07h (200/350/400-line
 * text variants) and 0Dh..13h (including non-blinking Mode 0Fh).
 * Stored statically in .rodata so host laptop panel-expansion ROM VPT patches
 * never corrupt virtual CRTC timings.
 */
struct VgaVptEntry {
    uint8_t  cols;          /* BDA 0x44A */
    uint8_t  rows_m1;       /* BDA 0x484 */
    uint8_t  char_h;        /* BDA 0x485 */
    uint16_t regen_len;     /* BDA 0x44C */
    uint8_t  seq[4];        /* SR01..SR04 */
    uint8_t  misc_out;      /* 0x3C2 */
    uint8_t  crtc[25];      /* CR00..CR18 (CR11 bit 7 set = CR00..07 write-protected) */
    uint8_t  ac[20];        /* AC00..AC13 */
    uint8_t  gc[9];         /* GC00..GC08 */
};

enum vpt_slot {
    VPT_00_400 = 0, VPT_02_400,
    VPT_00_350,     VPT_02_350,
    VPT_00_200,     VPT_02_200,
    VPT_04,         VPT_05,         VPT_06,
    VPT_07_400,     VPT_07_350,
    VPT_0D,         VPT_0E,         VPT_0F,
    VPT_10,         VPT_11,         VPT_12,         VPT_13
};

#define VPT_AC_EGA16 \
    0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x14u, 0x07u, \
    0x38u, 0x39u, 0x3Au, 0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, 0x3Fu

#define VPT_AC_MONO7 \
    0x00u, 0x08u, 0x08u, 0x08u, 0x08u, 0x08u, 0x08u, 0x08u, \
    0x10u, 0x18u, 0x18u, 0x18u, 0x18u, 0x18u, 0x18u, 0x18u

static const struct VgaVptEntry g_vga_vpt[18] = {
    /* VPT_00_400: 40x25 Text (400-line, 9x16) */
    { 40u, 24u, 16u, 0x0800u,
      { 0x08u, 0x03u, 0x00u, 0x02u }, 0x67u,
      { 0x2Du, 0x27u, 0x28u, 0x90u, 0x2Bu, 0xA0u, 0xBFu, 0x1Fu,
        0x00u, 0x4Fu, 0x0Du, 0x0Eu, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x14u, 0x1Fu, 0x96u, 0xB9u, 0xA3u, 0xFFu },
      { VPT_AC_EGA16, 0x0Cu, 0x00u, 0x0Fu, 0x08u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Eu, 0x0Fu, 0xFFu } },

    /* VPT_02_400: 80x25 Text (400-line, 9x16) */
    { 80u, 24u, 16u, 0x1000u,
      { 0x00u, 0x03u, 0x00u, 0x02u }, 0x67u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x55u, 0x81u, 0xBFu, 0x1Fu,
        0x00u, 0x4Fu, 0x0Du, 0x0Eu, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x28u, 0x1Fu, 0x96u, 0xB9u, 0xA3u, 0xFFu },
      { VPT_AC_EGA16, 0x0Cu, 0x00u, 0x0Fu, 0x08u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Eu, 0x0Fu, 0xFFu } },

    /* VPT_00_350: 40x25 Text (350-line, 9x14) */
    { 40u, 24u, 14u, 0x0800u,
      { 0x08u, 0x03u, 0x00u, 0x02u }, 0xA7u,
      { 0x2Du, 0x27u, 0x28u, 0x90u, 0x2Bu, 0xA0u, 0xBFu, 0x1Fu,
        0x00u, 0x4Du, 0x0Bu, 0x0Cu, 0x00u, 0x00u, 0x00u, 0x00u,
        0x83u, 0x85u, 0x5Du, 0x14u, 0x1Fu, 0x63u, 0xBAu, 0xA3u, 0xFFu },
      { VPT_AC_EGA16, 0x0Cu, 0x00u, 0x0Fu, 0x08u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Eu, 0x0Fu, 0xFFu } },

    /* VPT_02_350: 80x25 Text (350-line, 9x14) */
    { 80u, 24u, 14u, 0x1000u,
      { 0x00u, 0x03u, 0x00u, 0x02u }, 0xA7u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x55u, 0x81u, 0xBFu, 0x1Fu,
        0x00u, 0x4Du, 0x0Bu, 0x0Cu, 0x00u, 0x00u, 0x00u, 0x00u,
        0x83u, 0x85u, 0x5Du, 0x28u, 0x1Fu, 0x63u, 0xBAu, 0xA3u, 0xFFu },
      { VPT_AC_EGA16, 0x0Cu, 0x00u, 0x0Fu, 0x08u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Eu, 0x0Fu, 0xFFu } },

    /* VPT_00_200: 40x25 Text (200-line double-scanned, 8x8) */
    { 40u, 24u, 8u, 0x0800u,
      { 0x09u, 0x03u, 0x00u, 0x02u }, 0x63u,
      { 0x2Du, 0x27u, 0x28u, 0x90u, 0x2Bu, 0xA0u, 0xBFu, 0x1Fu,
        0x00u, 0xC7u, 0x06u, 0x07u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x14u, 0x1Fu, 0x96u, 0xB9u, 0xA3u, 0xFFu },
      { VPT_AC_EGA16, 0x08u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Eu, 0x0Fu, 0xFFu } },

    /* VPT_02_200: 80x25 Text (200-line double-scanned, 8x8) */
    { 80u, 24u, 8u, 0x1000u,
      { 0x01u, 0x03u, 0x00u, 0x02u }, 0x63u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x55u, 0x81u, 0xBFu, 0x1Fu,
        0x00u, 0xC7u, 0x06u, 0x07u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x28u, 0x1Fu, 0x96u, 0xB9u, 0xA3u, 0xFFu },
      { VPT_AC_EGA16, 0x08u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Eu, 0x0Fu, 0xFFu } },

    /* VPT_04: Mode 04h (320x200 4-color CGA) */
    { 40u, 24u, 8u, 0x4000u,
      { 0x09u, 0x03u, 0x00u, 0x02u }, 0x63u,
      { 0x2Du, 0x27u, 0x28u, 0x90u, 0x2Bu, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0xC1u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x14u, 0x00u, 0x96u, 0xB9u, 0xA2u, 0xFFu },
      { 0x00u, 0x3Bu, 0x3Du, 0x3Fu, 0x04u, 0x05u, 0x14u, 0x07u,
        0x38u, 0x39u, 0x3Au, 0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, 0x3Fu,
        0x01u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x30u, 0x0Fu, 0x0Fu, 0xFFu } },

    /* VPT_05: Mode 05h (320x200 4-color CGA alt palette) */
    { 40u, 24u, 8u, 0x4000u,
      { 0x09u, 0x03u, 0x00u, 0x02u }, 0x63u,
      { 0x2Du, 0x27u, 0x28u, 0x90u, 0x2Bu, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0xC1u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x14u, 0x00u, 0x96u, 0xB9u, 0xA2u, 0xFFu },
      { 0x00u, 0x3Bu, 0x3Cu, 0x3Fu, 0x04u, 0x05u, 0x14u, 0x07u,
        0x38u, 0x39u, 0x3Au, 0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, 0x3Fu,
        0x01u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x30u, 0x0Fu, 0x0Fu, 0xFFu } },

    /* VPT_06: Mode 06h (640x200 2-color CGA) */
    { 80u, 24u, 8u, 0x4000u,
      { 0x01u, 0x01u, 0x00u, 0x06u }, 0x63u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x54u, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0xC1u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x28u, 0x00u, 0x96u, 0xB9u, 0xC2u, 0xFFu },
      { 0x00u, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu,
        0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu,
        0x01u, 0x00u, 0x01u, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x0Du, 0x0Fu, 0xFFu } },

    /* VPT_07_400: Mode 07h Mono Text (400-line, 9x16) */
    { 80u, 24u, 16u, 0x1000u,
      { 0x00u, 0x03u, 0x00u, 0x02u }, 0x66u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x55u, 0x81u, 0xBFu, 0x1Fu,
        0x00u, 0x4Fu, 0x0Du, 0x0Eu, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x28u, 0x0Du, 0x96u, 0xB9u, 0xA3u, 0xFFu },
      { VPT_AC_MONO7, 0x0Eu, 0x00u, 0x0Fu, 0x08u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Au, 0x0Fu, 0xFFu } },

    /* VPT_07_350: Mode 07h Mono Text (350-line, 9x14) */
    { 80u, 24u, 14u, 0x1000u,
      { 0x00u, 0x03u, 0x00u, 0x02u }, 0xA6u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x55u, 0x81u, 0xBFu, 0x1Fu,
        0x00u, 0x4Du, 0x0Bu, 0x0Cu, 0x00u, 0x00u, 0x00u, 0x00u,
        0x83u, 0x85u, 0x5Du, 0x28u, 0x0Du, 0x63u, 0xBAu, 0xA3u, 0xFFu },
      { VPT_AC_MONO7, 0x0Eu, 0x00u, 0x0Fu, 0x08u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Au, 0x0Fu, 0xFFu } },

    /* VPT_0D: Mode 0Dh (320x200 16-color Planar) */
    { 40u, 24u, 8u, 0x2000u,
      { 0x09u, 0x0Fu, 0x00u, 0x06u }, 0x63u,
      { 0x2Du, 0x27u, 0x28u, 0x90u, 0x2Bu, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0xC0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x14u, 0x00u, 0x96u, 0xB9u, 0xE3u, 0xFFu },
      { VPT_AC_EGA16, 0x01u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x0Fu, 0xFFu } },

    /* VPT_0E: Mode 0Eh (640x200 16-color Planar) */
    { 80u, 24u, 8u, 0x4000u,
      { 0x01u, 0x0Fu, 0x00u, 0x06u }, 0x63u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x54u, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0xC0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x28u, 0x00u, 0x96u, 0xB9u, 0xE3u, 0xFFu },
      { VPT_AC_EGA16, 0x01u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x0Fu, 0xFFu } },

    /* VPT_0F: Mode 0Fh (640x350 EGA Mono Planar, planes 0+2, 0x3B4/0x3BA, non-blinking) */
    { 80u, 24u, 14u, 0x8000u,
      { 0x01u, 0x0Fu, 0x00u, 0x06u }, 0xA2u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x54u, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x83u, 0x85u, 0x5Du, 0x28u, 0x0Fu, 0x63u, 0xBAu, 0xE3u, 0xFFu },
      { 0x00u, 0x08u, 0x00u, 0x00u, 0x18u, 0x18u, 0x00u, 0x00u,
        0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x18u, 0x00u, 0x00u,
        0x03u, 0x00u, 0x05u, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x0Fu, 0xFFu } },

    /* VPT_10: Mode 10h (640x350 16-color Planar) */
    { 80u, 24u, 14u, 0x8000u,
      { 0x01u, 0x0Fu, 0x00u, 0x06u }, 0xA3u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x54u, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x83u, 0x85u, 0x5Du, 0x28u, 0x0Fu, 0x63u, 0xBAu, 0xE3u, 0xFFu },
      { VPT_AC_EGA16, 0x01u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x0Fu, 0xFFu } },

    /* VPT_11: Mode 11h (640x480 2-color Planar) */
    { 80u, 29u, 16u, 0x9600u,
      { 0x01u, 0x0Fu, 0x00u, 0x06u }, 0xE3u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x54u, 0x80u, 0x0Bu, 0x3Eu,
        0x00u, 0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0xEAu, 0x8Cu, 0xDFu, 0x28u, 0x00u, 0xE7u, 0x04u, 0xE3u, 0xFFu },
      { 0x00u, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu,
        0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu, 0x3Fu,
        0x01u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x0Fu, 0xFFu } },

    /* VPT_12: Mode 12h (640x480 16-color Planar) */
    { 80u, 29u, 16u, 0x9600u,
      { 0x01u, 0x0Fu, 0x00u, 0x06u }, 0xE3u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x54u, 0x80u, 0x0Bu, 0x3Eu,
        0x00u, 0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0xEAu, 0x8Cu, 0xDFu, 0x28u, 0x00u, 0xE7u, 0x04u, 0xE3u, 0xFFu },
      { VPT_AC_EGA16, 0x01u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x0Fu, 0xFFu } },

    /* VPT_13: Mode 13h (320x200 256-color Chain-4) */
    { 40u, 24u, 8u, 0xFA00u,
      { 0x01u, 0x0Fu, 0x00u, 0x0Eu }, 0x63u,
      { 0x5Fu, 0x4Fu, 0x50u, 0x82u, 0x54u, 0x80u, 0xBFu, 0x1Fu,
        0x00u, 0x41u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x9Cu, 0x8Eu, 0x8Fu, 0x28u, 0x40u, 0x96u, 0xB9u, 0xA3u, 0xFFu },
      { 0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u,
        0x08u, 0x09u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Du, 0x0Eu, 0x0Fu,
        0x41u, 0x00u, 0x0Fu, 0x00u },
      { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x40u, 0x05u, 0x0Fu, 0xFFu } }
};

static const struct VgaVptEntry *vpt_for_mode(uint8_t mode) {
    if (mode <= 0x01u)
        return &g_vga_vpt[(g_vv.text_scan_sel == 0u) ? VPT_00_200
                        : ((g_vv.text_scan_sel == 1u) ? VPT_00_350 : VPT_00_400)];
    if (mode <= 0x03u)
        return &g_vga_vpt[(g_vv.text_scan_sel == 0u) ? VPT_02_200
                        : ((g_vv.text_scan_sel == 1u) ? VPT_02_350 : VPT_02_400)];
    if (mode == 0x04u) return &g_vga_vpt[VPT_04];
    if (mode == 0x05u) return &g_vga_vpt[VPT_05];
    if (mode == 0x06u) return &g_vga_vpt[VPT_06];
    if (mode == 0x07u) return &g_vga_vpt[(g_vv.text_scan_sel == 1u) ? VPT_07_350 : VPT_07_400];
    if (mode == 0x0Du) return &g_vga_vpt[VPT_0D];
    if (mode == 0x0Eu) return &g_vga_vpt[VPT_0E];
    if (mode == 0x0Fu) return &g_vga_vpt[VPT_0F];
    if (mode == 0x10u) return &g_vga_vpt[VPT_10];
    if (mode == 0x11u) return &g_vga_vpt[VPT_11];
    if (mode == 0x12u) return &g_vga_vpt[VPT_12];
    if (mode == 0x13u) return &g_vga_vpt[VPT_13];
    return &g_vga_vpt[VPT_02_400];
}

static void set_virtual_mode(uint8_t raw_al) {
    int no_clear = (raw_al & 0x80u) != 0u;
    uint8_t mode = raw_al & 0x7Fu;
    if (mode > 0x13u || (mode >= 0x08u && mode <= 0x0Cu))
        mode = 0x03u;

    /* Honor INT 10h AH=12h BL=31h (BDA 0x489 bit 3 = skip AC/DAC reload on mode set) */
    uint8_t bda489 = bda_read8(0x489u);
    int no_pal_load = g_vv.dac_inited && ((bda489 & 0x08u) != 0u);
    uint8_t saved_ac[16], saved_ac11 = 0u;
    if (no_pal_load) {
        for (uint32_t i = 0; i < 16u; i++)
            saved_ac[i] = g_vv.regs.ac[i];
        saved_ac11 = g_vv.regs.ac[0x11];
    }

    const struct VgaVptEntry *vpt = vpt_for_mode(mode);
    int is_txt = (mode <= 0x03u || mode == 0x07u);

    mem_zero(&g_vv.regs, sizeof(g_vv.regs));
    if (g_vv.vbe_active) {
        g_vv.vbe_active   = 0u;
        g_vv.vbe_mode     = 0u;
        g_vv.vbe_bpp      = 0u;
        g_vv.vbe_is_555   = 0u;
        g_vv.vbe_bytes_pp = 0u;
        g_vv.vbe_pitch    = 0u;
        g_vv.vbe_bank     = 0u;
        g_vv.vbe_disp_x   = 0u;
        g_vv.vbe_disp_y   = 0u;
        g_vv.windows_mapped = 0u;
        g_vv.cur_src_w    = 0u;
        g_vv.cur_src_h    = 0u;
    }
    reset_sync_tracking(1);
    g_vcpi_lfb_wb_scans  = 0u;
    g_vv.regs.mode       = mode;
    g_vv.regs.misc_out   = vpt->misc_out;
    g_vv.regs.cga_color  = (mode == 0x06u) ? 0x0Fu : 0x30u;
    g_vv.regs.vga_enable = 0x01u;
    g_vv.regs.ac_idx     = 0x20u; /* PAS = 1 (display enabled) after BIOS mode set */
    g_vv.regs.pel_mask   = 0xFFu;
    g_vv.regs.dac_state  = 3u;
    g_vv.regs.seq[0x00]  = 0x03u;
    g_vv.regs.seq_ext08  = 0x03u;
    for (uint32_t i = 0; i < 4u; i++)
        g_vv.regs.seq[1u + i] = vpt->seq[i];
    for (uint32_t i = 0; i < 25u; i++)
        g_vv.regs.crtc[i] = vpt->crtc[i];
    for (uint32_t i = 0; i < 20u; i++)
        g_vv.regs.ac[i] = vpt->ac[i];
    for (uint32_t i = 0; i < 9u; i++)
        g_vv.regs.gc[i] = vpt->gc[i];

    g_vv.was_gfx      = is_txt ? 0u : 1u;
    g_vv.blanked_prev = 0u;

    if (no_pal_load) {
        for (uint32_t i = 0; i < 16u; i++)
            g_vv.regs.ac[i] = saved_ac[i];
        g_vv.regs.ac[0x11] = saved_ac11;
    } else {
        int dac_mode = (mode == 0x13u) ? 1 : ((mode == 0x07u || mode == 0x0Fu) ? 2 : 0);
        init_default_dac(dac_mode);
        if ((bda489 & 0x02u) != 0u)
            dac_sum_grayscale(0u, 256u);
    }

    if (is_txt) {
        load_rom_font_block(vpt->char_h, 0u);
        if (!no_clear && g_lin_b000) {
            uint16_t *txt = (uint16_t *)(g_lin_b000 + ((mode == 0x07u) ? 0u : 0x8000u));
            for (uint32_t i = 0; i < 16384u; i++)
                txt[i] = 0x0720u;
        }
        g_vv.chain4_prev = 0u;
    } else if (mode == 0x04u || mode == 0x05u || mode == 0x06u) {
        if (!no_clear && g_lin_b000)
            mem_zero(g_lin_b000 + 0x8000u, 0x4000u);
        g_vv.chain4_prev = 0u;
    } else if (mode == 0x13u) {
        if (!no_clear && g_lin_a000) {
            mem_zero(g_lin_a000, 65536u);
            mem_zero(g_vram, 262144u);
        }
        g_vv.chain4_prev = 1u;
    } else {
        if (!no_clear && g_vram)
            mem_zero(g_vram, 262144u);
        g_vv.chain4_prev = 0u;
    }

    /* Keep standard IBM BIOS Data Area consistent */
    uint16_t crtc_base = (vpt->misc_out & 0x01u) ? 0x03D4u : 0x03B4u;
    bda_write8(0x449u, mode);
    bda_write16(0x44Au, vpt->cols);
    bda_write16(0x44Cu, vpt->regen_len);
    bda_write16(0x44Eu, 0u);
    for (uint32_t p = 0; p < 8u; p++)
        bda_write16(0x450u + p * 2u, 0u);
    bda_write16(0x460u, is_txt
                        ? (uint16_t)(((uint16_t)vpt->crtc[0x0A] << 8) | vpt->crtc[0x0B])
                        : 0x0000u);
    bda_write8(0x462u, 0u);
    bda_write16(0x463u, crtc_base);
    bda_write8(0x465u, (mode == 0x07u) ? 0x2Du : ((mode <= 0x01u) ? 0x28u : 0x29u));
    bda_write8(0x466u, g_vv.regs.cga_color);
    bda_write8(0x484u, vpt->rows_m1);
    bda_write16(0x485u, vpt->char_h);
    if (mode == 0x07u || mode == 0x0Fu) {
        /* Set bit 1 (MONO=0x02) for DOS apps, but never bit 3 (VGA INACTIVE=0x08) */
        bda_write8(0x487u, (uint8_t)((bda_read8(0x487u) & ~0x0Eu) | 0x02u));
    } else {
        bda_write8(0x487u, (uint8_t)(bda_read8(0x487u) & ~0x0Eu));
        bda_write8(0x488u, 0x09u);
    }

    g_vv.other_buf_stale = 1u;
    sync_geom_and_mapping();
    maybe_mirror_dac_init();
}

static void set_virtual_vbe_mode(const struct VbeVirtModeInfo *vm, int no_clear) {
    uint8_t *vbe_lfb = hw_get_vbe_lfb_lin();
    uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
    if (!vm || !vbe_lfb || lfb_bytes == 0u)
        return;

    mem_zero(&g_vv.regs, sizeof(g_vv.regs));
    reset_sync_tracking(1);
    g_vv.regs.mode       = 0x13u;
    g_vv.regs.misc_out   = 0xE3u;
    g_vv.regs.vga_enable = 0x01u;
    g_vv.regs.ac_idx     = 0x20u;
    g_vv.regs.pel_mask   = 0xFFu;
    g_vv.regs.dac_state  = 3u;
    g_vv.regs.seq[0x00]  = 0x03u;
    g_vv.regs.seq_ext08  = 0x03u;
    g_vv.regs.seq[0x01]  = 0x01u;
    g_vv.regs.seq[0x02]  = 0x0Fu;
    g_vv.regs.seq[0x04]  = 0x0Eu;
    g_vv.regs.gc[0x05]   = 0x40u;
    g_vv.regs.gc[0x06]   = 0x05u;
    g_vv.regs.ac[0x10]   = 0x41u;

    g_vv.vbe_active   = 1u;
    g_vv.vbe_mode     = vm->mode & 0x1FFu;
    g_vv.vbe_bpp      = vm->bpp;
    g_vv.vbe_is_555   = vm->is_555;
    g_vv.vbe_bytes_pp = (vm->bpp == 8u) ? 1u : 2u;
    g_vv.vbe_pitch    = vm->pitch;
    g_vv.vbe_bank     = 0u;
    g_vv.vbe_disp_x   = 0u;
    g_vv.vbe_disp_y   = 0u;
    g_vv.was_gfx      = 1u;
    g_vv.blanked_prev = 0u;
    g_vv.chain4_prev  = 1u;

    if (vm->bpp == 8u)
        init_default_dac(1);

    if (!no_clear)
        mem_zero(vbe_lfb, lfb_bytes);

    /* Ensure 0xB0/0xB8 clean text state first, then map VBE bank 0 at 0xA0..0xAF */
    map_vga_windows(0, 0, 0, 0);
    if (g_vm_handle) {
        vmm_lin_map_into_v86((uint32_t)vbe_lfb >> 12, g_vm_handle, 0xA0u, 16u, 0u);
        vmm_flush_tlb();
    }
    g_vv.windows_mapped = 1u;
    g_vv.planar_trapped = 0u;
    g_vcpi_map_dirty = 1u;
    g_vcpi_lfb_wb_scans = 32u;
    g_vcpi_lfb_wb_rearmed = 0u;
    g_vbe_hash_valid = 0u;
    if (g_vcpi_pt0_valid) {
        vcpi_sync_pt0_windows();
        (void)vcpi_enable_client_vbe_lfb_wb();
    }

    /* Keep standard BDA geometry roughly consistent for mouse/BIOS callers */
    bda_write8(0x449u, 0x13u);
    bda_write16(0x44Au, (uint16_t)(vm->w / 8u));
    bda_write16(0x44Cu, (uint16_t)((vm->w * vm->h > 0xFFFFu) ? 0xFFFFu : (vm->w * vm->h)));
    bda_write16(0x44Eu, 0u);
    for (uint32_t p = 0u; p < 8u; p++)
        bda_write16(0x450u + p * 2u, 0u);
    bda_write16(0x460u, 0u);
    bda_write8(0x462u, 0u);
    bda_write16(0x463u, 0x03D4u);
    bda_write8(0x484u, (uint8_t)((vm->h / 16u) > 0u ? (vm->h / 16u - 1u) : 24u));
    bda_write16(0x485u, 16u);
    bda_write8(0x487u, (uint8_t)(bda_read8(0x487u) & ~0x0Eu));
    bda_write8(0x488u, 0x09u);

    g_vv.cur_src_w = vm->w;
    g_vv.cur_src_h = vm->h;
    g_vv.front_buf = 0u;
    g_vv.other_buf_stale = 1u;
    clear_hw_overlay_buffers(vm->w, vm->h);
    configure_active_scaler(0);
    maybe_mirror_dac_init();
}

/* --- Scanout Rendering to `g_lfb + 0x200000` / `0x300000` (RGB565 double-buffered) --- */

/*
 * Double-buffer dirty-tracking invariant (`g_prev_vram`, `g_prev_row_dirty`,
 * `g_prev_cell_dirty`, `g_vv.other_buf_stale`):
 *   Each rendered frame writes into the *back* buffer (`front_buf ^ 1`) and flips
 *   the Secondary Stream pointer (`MM81D0`/`MM81D4`). Comparing VRAM against
 *   `g_prev_vram` finds cells/rows that changed since frame `N - 1`, which were
 *   drawn into buffer `A` on frame `N - 1`—meaning buffer `B` (used on frame `N`)
 *   still lacks frame `N - 1`'s delta! Recording frame `N - 1`'s dirty mask in
 *   `g_prev_cell_dirty` / `g_prev_row_dirty` (or setting `other_buf_stale = 1`
 *   after a full-screen redraw) ensures both buffers stay converged while skipping
 *   unchanged cells/scanlines over PCI.
 */

static inline uint16_t get_disp_start(void) {
    return g_vv.sync.has_vsync_poll
         ? g_vv.sync.disp_start
         : (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]);
}

/*
 * Decode text-mode `AC13` horizontal pel panning shift in rendered pixels:
 *   - 9-dot text mode (`SR01` bit 0 == 0, IBM VGA default for 350/400-line text):
 *     `AC13 = 8` is 0-pixel shift and `0..7` shift left by `1..8` pixels.
 *   - 8-dot text mode (`SR01` bit 0 == 1): `AC13 = 0..7` shifts left by `0..7` px.
 */
static inline uint32_t get_text_pel(void) {
    uint8_t raw = g_vv.regs.ac[0x13] & 0x0Fu;
    if ((g_vv.regs.seq[0x01] & 0x01u) == 0u)
        return (raw >= 8u) ? 0u : (uint32_t)(raw + 1u);
    return (uint32_t)(raw & 0x07u);
}

static inline uint32_t get_text_split_y(void) {
    uint32_t lc = (uint32_t)g_vv.regs.crtc[0x18]
                | (((uint32_t)g_vv.regs.crtc[0x07] & 0x10u) << 4)
                | (((uint32_t)g_vv.regs.crtc[0x09] & 0x40u) << 3);
    uint32_t scan_div = ((g_vv.regs.crtc[0x09] & 0x80u) != 0u) ? 2u : 1u;
    return (lc + 1u) / scan_div;
}

static uint32_t get_split_y(void) {
    uint32_t lc = (uint32_t)g_vv.regs.crtc[0x18]
                | (((uint32_t)g_vv.regs.crtc[0x07] & 0x10u) << 4)
                | (((uint32_t)g_vv.regs.crtc[0x09] & 0x40u) << 3);
    uint32_t scan_div = (((g_vv.regs.crtc[0x09] & 0x80u) != 0u) ? 2u : 1u)
                      * ((uint32_t)(g_vv.regs.crtc[0x09] & 0x1Fu) + 1u);
    return (lc + 1u) / scan_div;
}

static inline void decode_text_cell(uint16_t cell, uint32_t addr, uint16_t cur_pos,
                                    uint8_t cur_on, uint8_t blink_phase, uint8_t blink_attr,
                                    const uint16_t *pal16, const uint32_t *font_a,
                                    const uint32_t *font_b, struct text_row_cell *out) {
    uint8_t glyph_idx = (uint8_t)(cell & 0xFFu);
    uint8_t attr      = (uint8_t)(cell >> 8);
    uint8_t fg_i, bg_i, cur_fg_i;
    uint8_t is_ul = 0u;

    if (g_vv.regs.ac[0x10] & 0x02u) {
        if ((attr & 0x77u) == 0x70u) {
            fg_i = 0u;
            bg_i = (!blink_attr && (attr & 0x80u)) ? 15u : 7u;
        } else if ((attr & 0x07u) == 0x00u) {
            fg_i = 0u;
            bg_i = 0u;
        } else {
            fg_i = attr & 0x0Fu;
            bg_i = 0u;
            is_ul = ((attr & 0x77u) == 0x01u) ? 1u : 0u;
        }
        cur_fg_i = fg_i;
        if (blink_attr && (attr & 0x80u) && blink_phase) {
            fg_i = bg_i;
            is_ul = 0u;
        }
    } else {
        fg_i = attr & 0x0Fu;
        bg_i = blink_attr ? ((attr >> 4) & 0x07u) : ((attr >> 4) & 0x0Fu);
        cur_fg_i = fg_i;
        if (blink_attr && (attr & 0x80u) && blink_phase)
            fg_i = bg_i;
    }

    uint32_t fg = pal16[fg_i];
    uint32_t bg = pal16[bg_i];
    uint32_t cf = pal16[cur_fg_i];
    out->g        = ((attr & 0x08u) ? font_a : font_b) + ((uint32_t)glyph_idx << 5);
    out->pair[0]  = bg | (bg << 16);
    out->pair[1]  = bg | (fg << 16);
    out->pair[2]  = fg | (bg << 16);
    out->pair[3]  = fg | (fg << 16);
    out->cur_pair = cf | (cf << 16);
    out->col      = 0u;
    out->is_cur   = (cur_on && blink_phase && (addr == cur_pos)) ? 1u : 0u;
    out->is_ul    = is_ul;
    out->pad      = 0u;
}

/* Branchless 2-bit-pair lookup: -march=i586 lacks CMOV, so 8 ternaries/cell caused ~256k
   predicted/mispredicted branches per Mode 03h frame; indexing pair[0..3] removes all branches. */
static inline void emit_text_cell_pairs(volatile uint32_t *d32, const struct text_row_cell *dc,
                                        uint32_t bits) {
    d32[0] = dc->pair[bits >> 6];
    d32[1] = dc->pair[(bits >> 4) & 3u];
    d32[2] = dc->pair[(bits >> 2) & 3u];
    d32[3] = dc->pair[bits & 3u];
}

static int render_text_mode(uint32_t src_w, uint32_t src_h, uint16_t *render_dst, int need_backfill) {
    uint32_t cols = src_w >> 3;
    uint32_t ch = (uint32_t)(g_vv.regs.crtc[0x09] & 0x1Fu) + 1u;
    if (ch < 2u) ch = 16u;
    uint32_t rows = src_h / ch;

    uint16_t start_word  = get_disp_start();
    uint16_t cur_pos     = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0E] << 8) | g_vv.regs.crtc[0x0F]);
    uint16_t cur_shape   = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0A] << 8) | g_vv.regs.crtc[0x0B]);
    uint8_t  preset      = g_vv.regs.crtc[0x08] & 0x1Fu;
    if (preset >= ch) preset = 0u;
    uint32_t row_stride  = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
    if (row_stride == 0u) row_stride = cols;
    uint32_t pel         = get_text_pel();
    uint32_t split_y     = get_text_split_y();
    uint8_t  pan_compat  = (g_vv.regs.ac[0x10] & 0x20u) ? 1u : 0u;
    uint8_t  cur_on      = ((g_vv.regs.crtc[0x0A] & 0x20u) == 0u)
                        && ((g_vv.regs.crtc[0x0A] & 0x1Fu) <= (g_vv.regs.crtc[0x0B] & 0x1Fu));
    uint8_t  blink_phase = (bda_read8(0x46Cu) & 0x08u) ? 1u : 0u;
    uint8_t  blink_attr  = (g_vv.regs.ac[0x10] & 0x08u) ? 1u : 0u;

    uint32_t txt_off = text_buf_offset();
    uint32_t pte_dirty_mask = v86_consume_dirty_ptes((txt_off == 0u) ? 0xB0u : 0xB8u, 8u);

    const volatile uint16_t *vtxt = (const volatile uint16_t *)(g_lin_b000 + txt_off);
    uint16_t *prev = (uint16_t *)g_prev_vram;
    volatile uint16_t *dst = (volatile uint16_t *)render_dst;
    int hw_direct = scaler_is_hw_direct() ? 1 : 0;
    uint32_t dst_stride16 = hw_direct ? (scaler_get_s2_pitch() >> 1) : src_w;
    if (dst_stride16 < src_w)
        dst_stride16 = src_w;

    int any_full    = g_vv.sync.force_redraw || g_vv.sync.pal_dirty
                   || (start_word != g_vv.sync.prev_start_ad)
                   || (preset != g_vv.sync.prev_preset)
                   || ((uint8_t)pel != g_vv.sync.prev_pel)
                   || (split_y != g_vv.sync.prev_split_y)
                   || (row_stride != g_vv.sync.prev_stride);
    int cur_changed = (cur_pos != g_vv.sync.prev_cur_pos)
                   || (cur_shape != g_vv.sync.prev_cur_shp)
                   || (blink_phase != g_vv.sync.prev_blink);
    int blink_cell_flip = (blink_phase != g_vv.sync.prev_blink) && blink_attr;

    /* O(1) idle skip when neither Ring-0 BIOS nor V86 PTEs touched text VRAM */
    if (!any_full && !cur_changed && !blink_cell_flip &&
        !g_vv.sync.vram_dirty && pte_dirty_mask == 0u) {
        return 0;
    }

    uint32_t c_start = (uint32_t)(g_vv.regs.crtc[0x0A] & 0x1Fu);
    uint32_t c_end   = (uint32_t)(g_vv.regs.crtc[0x0B] & 0x1Fu);
    uint32_t ul_row  = g_vv.regs.crtc[0x14] & 0x1Fu;

    uint16_t pal16[16];
    build_ac_pal16(pal16);
    uint8_t sr03 = g_vv.regs.seq[0x03];
    uint8_t blk_b = (uint8_t)((sr03 & 0x03u) | ((sr03 & 0x10u) >> 2));
    uint8_t blk_a = (uint8_t)(((sr03 >> 2) & 0x03u) | ((sr03 & 0x20u) >> 3));
    const uint32_t *font_b = g_vram + plane2_block_off(blk_b);
    const uint32_t *font_a = g_vram + plane2_block_off(blk_a);

    int fast_text = (pel == 0u && split_y >= src_h && row_stride == cols && cols <= 102u);

    if (fast_text) {
        uint32_t row_cnt = (preset > 0u) ? (rows + 1u) : rows;
        if (row_cnt * cols > 8192u) row_cnt = 8192u / cols;
        uint32_t total_cells = row_cnt * cols;

        int any_change = any_full;
        if (!any_change) {
            for (uint32_t cell_idx = 0; cell_idx < total_cells; cell_idx++) {
                uint32_t addr = (start_word + cell_idx) & 0x3FFFu;
                uint16_t cell = vtxt[addr];
                int is_old_or_new_cur = (addr == cur_pos) || (addr == g_vv.sync.prev_cur_pos);
                if (prev[cell_idx] != cell ||
                    (cur_changed && is_old_or_new_cur) ||
                    (blink_cell_flip && (cell & 0x8000u))) {
                    any_change = 1;
                    break;
                }
            }
        }
        if (!any_change) {
            g_vv.sync.prev_cur_pos = cur_pos;
            g_vv.sync.prev_cur_shp = cur_shape;
            g_vv.sync.prev_blink   = blink_phase;
            g_vv.sync.vram_dirty   = 0u;
            return 0;
        }

        int draw_all = any_full || (need_backfill && g_vv.other_buf_stale);
        /* Row-major rasterization: decode dirty cells once per text row, then sweep y sequentially
           across columns. Drawing cell-by-cell jumped +1,280 B every 16 B, overflowing PIII's 6 WC
           fill buffers on S2-Direct and thrashing L1D; sequential scanline sweeps cut Txt3 ~0.86 ms. */
        for (uint32_t r = 0; r < row_cnt; r++) {
            uint32_t y_lo = (r == 0u) ? (uint32_t)preset : 0u;
            uint32_t y_hi = (r == rows) ? (uint32_t)preset : ch;
            uint32_t dirty_cnt = 0u;
            uint8_t any_cur = 0u;
            uint8_t any_ul = 0u;

            for (uint32_t c = 0; c < cols; c++) {
                uint32_t cell_idx = r * cols + c;
                uint32_t addr = (start_word + cell_idx) & 0x3FFFu;
                uint16_t cell = vtxt[addr];
                int is_old_or_new_cur = (addr == cur_pos) || (addr == g_vv.sync.prev_cur_pos);
                int cell_chg = any_full
                            || (prev[cell_idx] != cell)
                            || (cur_changed && is_old_or_new_cur)
                            || (blink_cell_flip && (cell & 0x8000u));
                uint32_t word_i = cell_idx >> 5;
                uint32_t bit_m  = 1u << (cell_idx & 31u);
                int need_sync = need_backfill && ((g_prev_cell_dirty[word_i] & bit_m) != 0u);
                if (!draw_all && !cell_chg && !need_sync)
                    continue;

                prev[cell_idx] = cell;
                if (cell_chg)
                    g_prev_cell_dirty[word_i] |= bit_m;
                else
                    g_prev_cell_dirty[word_i] &= ~bit_m;

                struct text_row_cell *dc = &g_text_row_cells[dirty_cnt++];
                decode_text_cell(cell, addr, cur_pos, cur_on, blink_phase, blink_attr,
                                 pal16, font_a, font_b, dc);
                dc->col = (uint8_t)c;
                any_cur |= dc->is_cur;
                any_ul  |= dc->is_ul;
            }
            if (dirty_cnt == 0u)
                continue;

            for (uint32_t y = y_lo; y < y_hi; y++) {
                uint32_t sy = r * ch + y - (uint32_t)preset;
                if (sy >= src_h)
                    continue;
                if (!hw_direct)
                    g_cur_row_dirty[sy] = 1u;
                volatile uint32_t *row_d32 = (volatile uint32_t *)(dst + sy * dst_stride16);
                uint32_t g_byte = (y << 2) + 2u;
                int row_has_cur = (any_cur != 0u) && (y >= c_start && y <= c_end);
                int row_has_ul  = (any_ul != 0u) && (y == ul_row);

                if (!row_has_cur && !row_has_ul) {
                    if (dirty_cnt == cols) {
                        volatile uint32_t *d32 = row_d32;
                        for (uint32_t i = 0; i < cols; i++, d32 += 4u) {
                            const struct text_row_cell *dc = &g_text_row_cells[i];
                            uint32_t bits = ((const uint8_t *)dc->g)[g_byte];
                            emit_text_cell_pairs(d32, dc, bits);
                        }
                    } else {
                        for (uint32_t i = 0; i < dirty_cnt; i++) {
                            const struct text_row_cell *dc = &g_text_row_cells[i];
                            uint32_t bits = ((const uint8_t *)dc->g)[g_byte];
                            emit_text_cell_pairs(row_d32 + ((uint32_t)dc->col << 2), dc, bits);
                        }
                    }
                } else {
                    for (uint32_t i = 0; i < dirty_cnt; i++) {
                        const struct text_row_cell *dc = &g_text_row_cells[i];
                        volatile uint32_t *d32 = row_d32 + ((uint32_t)dc->col << 2);
                        if (row_has_cur && dc->is_cur) {
                            uint32_t cp = dc->cur_pair;
                            d32[0] = cp; d32[1] = cp; d32[2] = cp; d32[3] = cp;
                        } else {
                            uint32_t bits = (row_has_ul && dc->is_ul)
                                          ? 0xFFu : ((const uint8_t *)dc->g)[g_byte];
                            emit_text_cell_pairs(d32, dc, bits);
                        }
                    }
                }
            }
        }

        if (any_full && need_backfill) {
            g_vv.other_buf_stale = 1u;
            mem_zero(g_prev_cell_dirty, sizeof(g_prev_cell_dirty));
        } else {
            g_vv.other_buf_stale = 0u;
        }
    } else {
        /*
         * General scanline text rasterizer for `AC13` horizontal pel panning,
         * `CRTC 0x13` wide virtual canvases, and `Line Compare` split-screen.
         * Uses a 32 KB shadow slice at `g_prev_vram + 32768` so idle frames in
         * split/panned text modes skip PCI LFB redraws completely.
         */
        const uint32_t *vtxt32 = (const uint32_t *)(const void *)vtxt;
        uint32_t *snap32 = (uint32_t *)(g_prev_vram + 32768u);
        int snap_diff = any_full || cur_changed || blink_cell_flip;
        if (!snap_diff) {
            for (uint32_t i = 0; i < 8192u; i++) {
                if (vtxt32[i] != snap32[i]) { snap_diff = 1; break; }
            }
            if (!snap_diff) {
                g_vv.sync.vram_dirty = 0u;
                return 0;
            }
        }
        for (uint32_t i = 0; i < 8192u; i++)
            snap32[i] = vtxt32[i];

        uint32_t cached_row_base = 0xFFFFFFFFu;
        uint32_t decode_cols = (cols + 1u <= 102u) ? (cols + 1u) : 102u;

        for (uint32_t sy = 0; sy < src_h; sy++) {
            g_cur_row_dirty[sy] = 1u;
            uint32_t row_base, gy, rpel;
            if (sy < split_y) {
                uint32_t vy = sy + (uint32_t)preset;
                uint32_t row = vy / ch;
                gy = vy % ch;
                row_base = (start_word + row * row_stride) & 0x3FFFu;
                rpel = pel;
            } else {
                uint32_t vy = sy - split_y;
                uint32_t row = vy / ch;
                gy = vy % ch;
                row_base = (row * row_stride) & 0x3FFFu;
                rpel = pan_compat ? 0u : pel;
            }
            if (rpel >= 8u) {
                row_base = (row_base + (rpel >> 3)) & 0x3FFFu;
                rpel &= 7u;
            }

            if (row_base != cached_row_base) {
                for (uint32_t c = 0; c < decode_cols; c++) {
                    uint32_t addr = (row_base + c) & 0x3FFFu;
                    decode_text_cell(vtxt[addr], addr, cur_pos, cur_on, blink_phase, blink_attr,
                                     pal16, font_a, font_b, &g_text_row_cells[c]);
                }
                cached_row_base = row_base;
            }

            volatile uint32_t *d32 = (volatile uint32_t *)(dst + sy * dst_stride16);
            uint32_t g_byte = (gy << 2) + 2u;
            if (rpel == 0u) {
                for (uint32_t c = 0; c < cols; c++) {
                    const struct text_row_cell *dc = &g_text_row_cells[c];
                    if (dc->is_cur && gy >= c_start && gy <= c_end) {
                        uint32_t cp = dc->cur_pair;
                        d32[c * 4u + 0u] = cp; d32[c * 4u + 1u] = cp;
                        d32[c * 4u + 2u] = cp; d32[c * 4u + 3u] = cp;
                    } else {
                        uint32_t bits = (dc->is_ul && gy == ul_row)
                                      ? 0xFFu : ((const uint8_t *)dc->g)[g_byte];
                        emit_text_cell_pairs(&d32[c * 4u], dc, bits);
                    }
                }
            } else {
                for (uint32_t c = 0; c < decode_cols; c++) {
                    const struct text_row_cell *dc = &g_text_row_cells[c];
                    uint32_t *lp32 = (uint32_t *)&g_text_line_px[c * 8u];
                    if (dc->is_cur && gy >= c_start && gy <= c_end) {
                        uint32_t cp = dc->cur_pair;
                        lp32[0] = cp; lp32[1] = cp; lp32[2] = cp; lp32[3] = cp;
                    } else {
                        uint32_t bits = (dc->is_ul && gy == ul_row)
                                      ? 0xFFu : ((const uint8_t *)dc->g)[g_byte];
                        lp32[0] = dc->pair[bits >> 6];
                        lp32[1] = dc->pair[(bits >> 4) & 3u];
                        lp32[2] = dc->pair[(bits >> 2) & 3u];
                        lp32[3] = dc->pair[bits & 3u];
                    }
                }
                const uint16_t *sp = &g_text_line_px[rpel];
                uint32_t pairs = src_w >> 1;
                for (uint32_t x = 0; x < pairs; x++)
                    d32[x] = (uint32_t)sp[x * 2u] | ((uint32_t)sp[x * 2u + 1u] << 16);
            }
        }
        g_vv.other_buf_stale = need_backfill ? 1u : 0u;
        mem_zero(g_prev_cell_dirty, sizeof(g_prev_cell_dirty));
    }

    g_vv.sync.prev_start_ad = start_word;
    g_vv.sync.prev_preset   = preset;
    g_vv.sync.prev_pel      = (uint8_t)pel;
    g_vv.sync.prev_split_y  = split_y;
    g_vv.sync.prev_stride   = row_stride;
    g_vv.sync.prev_cur_pos  = cur_pos;
    g_vv.sync.prev_cur_shp  = cur_shape;
    g_vv.sync.prev_blink    = blink_phase;
    g_vv.sync.vram_dirty    = 0u;
    g_vv.sync.force_redraw  = 0u;
    g_vv.sync.pal_dirty     = 0u;
    clear_dac_dirty();
    return 1;
}

/* --- Unified Single-Pass Dirty-Row Graphics Engine (CGA, Chain-4, Mode X, Planar 16) --- */

enum gfx_kind {
    GFX_CGA_2BPP = 0,
    GFX_CGA_1BPP,
    GFX_CHAIN4_256,
    GFX_MODEX_256,
    GFX_PLANAR_16
};

/*
 * IBM VGA CRTC Memory Address (MA) shifter:
 *   - CR14 bit 6 (DW = 1): Doubleword mode (`(MA << 2) | ((MA >> 12) & 3)`, MA13:12 -> P1:0)
 *   - CR17 bit 6 = 0     : Word mode (`MA << 1` with bit 0 = MA15 if CR17[5] AW=1 else MA13)
 *   - CR17 bit 6 = 1     : Byte mode (`MA` unchanged)
 */
static inline uint32_t crtc_ma_to_vram(uint32_t ma) {
    ma &= 0xFFFFu;
    if (g_vv.regs.crtc[0x14] & 0x40u)
        return ((ma << 2) | ((ma >> 12) & 3u)) & 0xFFFFu;
    if ((g_vv.regs.crtc[0x17] & 0x40u) == 0u) {
        uint32_t wrap = (g_vv.regs.crtc[0x17] & 0x20u) ? ((ma >> 15) & 1u) : ((ma >> 13) & 1u);
        return ((ma << 1) | wrap) & 0xFFFFu;
    }
    return ma;
}

static const uint32_t *fetch_gfx_row_raw(enum gfx_kind kind, uint32_t y, uint32_t src_w,
                                         uint32_t start, uint32_t stride, uint32_t split_y,
                                         uint32_t pel, uint8_t pan_compat,
                                         uint32_t *scratch32, uint32_t *out_dwords) {
    if (kind == GFX_CGA_2BPP || kind == GFX_CGA_1BPP) {
        *out_dwords = 20u;
        return (const uint32_t *)(g_lin_b000 + 0x8000u + ((y & 1u) ? 0x2000u : 0u) + (y >> 1) * 80u);
    }

    uint32_t rpel = (y < split_y || !pan_compat) ? pel : 0u;

    if (kind == GFX_CHAIN4_256) {
        uint32_t base_off = (start << 2) & 0xFFFFu;
        uint32_t roff = (y < split_y)
                      ? ((base_off + y * stride) & 0xFFFFu)
                      : (((y - split_y) * stride) & 0xFFFFu);
        *out_dwords = src_w >> 2;
        if (rpel == 0u && (roff + src_w) <= 65536u)
            return (const uint32_t *)(g_lin_a000 + roff);
        uint8_t *dst8 = (uint8_t *)scratch32;
        for (uint32_t x = 0; x < src_w; x++)
            dst8[x] = g_lin_a000[(roff + x + rpel) & 0xFFFFu];
        return scratch32;
    }

    uint32_t roff = (y < split_y)
                  ? ((start + y * stride) & 0xFFFFu)
                  : (((y - split_y) * stride) & 0xFFFFu);
    int byte_mode = ((g_vv.regs.crtc[0x14] & 0x40u) == 0u)
                 && ((g_vv.regs.crtc[0x17] & 0x40u) != 0u);

    if (kind == GFX_MODEX_256) {
        uint32_t q_w = src_w >> 2;
        *out_dwords = q_w;
        if (rpel == 0u) {
            /* Identity byte-mode fetch without wrap skips scratch32 copies (~153.6 KB on 12h
               and cuts 20%-dirty ModX frames by ~43% since clean rows don't touch scratch32). */
            if (byte_mode && (roff + q_w) <= 65536u)
                return g_vram + roff;
            for (uint32_t q = 0; q < q_w; q++)
                scratch32[q] = g_vram[crtc_ma_to_vram(roff + q)];
        } else {
            uint32_t lsh = rpel << 3;
            uint32_t rsh = 32u - lsh;
            uint32_t cur = g_vram[crtc_ma_to_vram(roff)];
            for (uint32_t q = 0; q < q_w; q++) {
                uint32_t nxt = g_vram[crtc_ma_to_vram(roff + q + 1u)];
                scratch32[q] = (cur >> lsh) | (nxt << rsh);
                cur = nxt;
            }
        }
        return scratch32;
    }

    /* GFX_PLANAR_16: single-dword interleaved plane fetch + SWAR 4-plane pel shift */
    uint32_t cols8 = src_w >> 3;
    *out_dwords = cols8;
    if (rpel == 0u) {
        /* Same zero-copy byte-mode bypass as GFX_MODEX_256 above. */
        if (byte_mode && (roff + cols8) <= 65536u)
            return g_vram + roff;
        for (uint32_t bx = 0; bx < cols8; bx++)
            scratch32[bx] = g_vram[crtc_ma_to_vram(roff + bx)];
    } else {
        uint32_t rsh = 8u - rpel;
        uint32_t lmask32 = ((0xFFu << rpel) & 0xFFu) * 0x01010101u;
        uint32_t rmask32 = (0xFFu >> rsh) * 0x01010101u;
        uint32_t cur = g_vram[crtc_ma_to_vram(roff)];
        for (uint32_t bx = 0; bx < cols8; bx++) {
            uint32_t nxt = g_vram[crtc_ma_to_vram(roff + bx + 1u)];
            scratch32[bx] = ((cur << rpel) & lmask32) | ((nxt >> rsh) & rmask32);
            cur = nxt;
        }
    }
    return scratch32;
}

static void emit_gfx_span_565(enum gfx_kind kind, volatile uint32_t *row_dst32,
                              const uint32_t *raw32, uint32_t x0, uint32_t x1,
                              const uint16_t pal16[16]) {
    uint32_t span_w = x1 - x0;
    volatile uint32_t *out32 = row_dst32 + (x0 >> 1);

    if (kind == GFX_CHAIN4_256 || kind == GFX_MODEX_256) {
        const uint32_t *src32 = raw32 + (x0 >> 2);
        uint32_t quads = span_w >> 2;
        if (quads > 0u) {
            blit_8to16_row((uint32_t *)(uintptr_t)out32, src32, g_dac32, quads);
            out32 += (quads << 1);
        }
        if (span_w & 2u) {
            const uint8_t *line = (const uint8_t *)src32;
            uint32_t tail = quads << 2;
            out32[0] = g_dac32[line[tail]] | g_dac32[256u + line[tail + 1u]];
        }
        return;
    }

    if (kind == GFX_CGA_1BPP) {
        /* Branchless 2-bit pair LUT avoids 8 conditional branches/byte on -march=i586. */
        const uint8_t *line = (const uint8_t *)raw32;
        uint32_t bg = pal16[0], fg = pal16[1];
        uint32_t pair[4];
        pair[0] = bg | (bg << 16);
        pair[1] = bg | (fg << 16);
        pair[2] = fg | (bg << 16);
        pair[3] = fg | (fg << 16);
        uint32_t bx_lim = span_w >> 3;
        if (bx_lim > 80u) bx_lim = 80u;
        for (uint32_t bx = 0; bx < bx_lim; bx++, out32 += 4u) {
            uint32_t b = line[bx];
            out32[0] = pair[b >> 6];
            out32[1] = pair[(b >> 4) & 3u];
            out32[2] = pair[(b >> 2) & 3u];
            out32[3] = pair[b & 3u];
        }
        return;
    }

    if (kind == GFX_CGA_2BPP) {
        const uint8_t *line = (const uint8_t *)raw32;
        uint32_t bx_lim = span_w >> 2;
        if (bx_lim > 80u) bx_lim = 80u;
        for (uint32_t bx = 0; bx < bx_lim; bx++) {
            uint8_t b = line[bx];
            out32[bx * 2u + 0u] = (uint32_t)pal16[(b >> 6) & 3u] | ((uint32_t)pal16[(b >> 4) & 3u] << 16);
            out32[bx * 2u + 1u] = (uint32_t)pal16[(b >> 2) & 3u] | ((uint32_t)pal16[b & 3u] << 16);
        }
        return;
    }

    /* GFX_PLANAR_16: each dword in raw32 holds (p0 | p1<<8 | p2<<16 | p3<<24) for 8 pixels.
       Bit-by-bit transposition compiled to 192 i586 insns/8 px with P6 partial-register stalls
       and stack spills (~8-9 ms on 640x480 12h); these 2 KB L1 LUTs drop the loop to 36 insns
       with zero branches or FPU/MMX state overhead, pushing 12h to WC bus speed on all backends. */
    uint32_t bx0   = x0 >> 3;
    uint32_t cols8 = span_w >> 3;
    const uint32_t *src32 = raw32 + bx0;
    const uint32_t *spread = g_planar_spread;
    const uint32_t *pal_pair = g_planar_pal_pair;
    for (uint32_t bx = 0; bx < cols8; bx++, out32 += 4u) {
        uint32_t p4 = src32[bx];
        uint32_t pix8 =  spread[p4 & 0xFFu]
                      | (spread[(p4 >> 8) & 0xFFu] << 1)
                      | (spread[(p4 >> 16) & 0xFFu] << 2)
                      | (spread[p4 >> 24] << 3);
        out32[0] = pal_pair[pix8 & 0xFFu];
        out32[1] = pal_pair[(pix8 >> 8) & 0xFFu];
        out32[2] = pal_pair[(pix8 >> 16) & 0xFFu];
        out32[3] = pal_pair[pix8 >> 24];
    }
}

static void emit_gfx_chunk_runs(enum gfx_kind kind, volatile uint32_t *row_dst32,
                                const uint32_t *raw32, uint32_t src_w,
                                const uint16_t pal16[16],
                                uint32_t emit_lo, uint32_t emit_hi,
                                uint32_t full_lo, uint32_t full_hi,
                                uint32_t nchunks, uint32_t px_shift) {
    if (emit_lo == full_lo && emit_hi == full_hi) {
        emit_gfx_span_565(kind, row_dst32, raw32, 0u, src_w, pal16);
        return;
    }
    uint32_t c = 0u;
    while (c < nchunks) {
        uint32_t word = (c < 32u) ? (emit_lo >> c) : (emit_hi >> (c - 32u));
        if (word == 0u) {
            if (c < 32u) {
                c = 32u;
                continue;
            }
            break;
        }
        uint32_t tz;
        __asm__("bsfl %1, %0" : "=r"(tz) : "rm"(word));
        c += tz;
        if (c >= nchunks)
            break;
        uint32_t c0 = c;
        while (c < nchunks) {
            uint32_t cur_bit = (c < 32u) ? (emit_lo & (1u << c)) : (emit_hi & (1u << (c - 32u)));
            if (!cur_bit)
                break;
            c++;
        }
        uint32_t x0 = c0 << px_shift;
        uint32_t x1 = c << px_shift;
        if (x1 > src_w)
            x1 = src_w;
        emit_gfx_span_565(kind, row_dst32, raw32, x0, x1, pal16);
    }
}

static int render_gfx_mode(enum gfx_kind kind, uint32_t src_w, uint32_t src_h,
                           uint16_t *render_dst, int need_backfill, int *out_was_full) {
    uint32_t render_h = (kind <= GFX_CGA_1BPP && src_h > 200u) ? 200u : src_h;
    uint32_t start = 0u, split_y = src_h, pel = 0u, stride = 80u;
    uint8_t  pan_compat = (g_vv.regs.ac[0x10] & 0x20u) ? 1u : 0u;

    if (kind == GFX_CHAIN4_256) {
        start   = get_disp_start();
        split_y = get_split_y();
        pel     = (uint32_t)((g_vv.regs.ac[0x13] & 0x07u) >> 1);
        stride  = (uint32_t)g_vv.regs.crtc[0x13] * 8u;
        if (stride == 0u) stride = src_w;
    } else if (kind == GFX_MODEX_256) {
        start   = get_disp_start();
        split_y = get_split_y();
        pel     = (uint32_t)((g_vv.regs.ac[0x13] & 0x07u) >> 1);
        stride  = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
        if (stride == 0u) stride = src_w >> 2;
    } else if (kind == GFX_PLANAR_16) {
        start   = get_disp_start();
        split_y = get_split_y();
        pel     = g_vv.regs.ac[0x13] & 0x07u;
        stride  = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
        if (stride == 0u) stride = src_w >> 3;
    }

    uint32_t row_bytes_est = (kind == GFX_PLANAR_16) ? (src_w >> 1)
                           : ((kind <= GFX_CGA_1BPP) ? 80u : src_w);
    int subrow_ok = (kind >= GFX_CHAIN4_256 && src_w <= 800u && (src_w & 3u) == 0u &&
                     render_h <= 600u && (render_h * row_bytes_est) <= 163840u) ? 1 : 0;

    int pal_partial = (subrow_ok && g_vv.sync.pal_dirty && !g_vv.sync.force_redraw &&
                       !g_dac_full_dirty && g_dac_dirty_cnt > 0u && g_dac_dirty_cnt <= 48u &&
                       (kind == GFX_CHAIN4_256 || kind == GFX_MODEX_256)) ? 1 : 0;
    int any_full = (g_vv.sync.force_redraw || (g_vv.sync.pal_dirty && !pal_partial)) ? 1 : 0;
    if (out_was_full)
        *out_was_full = any_full;

    uint32_t pte_dirty_mask = 0u;
    if (kind == GFX_CHAIN4_256)
        pte_dirty_mask = v86_consume_dirty_ptes(0xA0u, 16u);
    else if (kind == GFX_CGA_2BPP || kind == GFX_CGA_1BPP)
        pte_dirty_mask = v86_consume_dirty_ptes(0xB8u, 8u);

    /* O(1) idle skip across all graphics modes (#PF vram_dirty for planar, PTE P_DIRTY for linear) */
    if (!any_full && !pal_partial && !g_vv.sync.vram_dirty && pte_dirty_mask == 0u &&
        (uint16_t)start == g_vv.sync.prev_start_ad &&
        (uint8_t)pel == g_vv.sync.prev_pel &&
        split_y == g_vv.sync.prev_split_y &&
        stride == g_vv.sync.prev_stride) {
        return 0;
    }

    uint16_t pal16[16];
    if (kind != GFX_CHAIN4_256 && kind != GFX_MODEX_256) {
        build_ac_pal16(pal16);
        if (kind == GFX_PLANAR_16) {
            for (uint32_t hi = 0; hi < 16u; hi++) {
                uint32_t hi16 = (uint32_t)pal16[hi] << 16;
                uint32_t base = hi << 4;
                for (uint32_t lo = 0; lo < 16u; lo++)
                    g_planar_pal_pair[base | lo] = (uint32_t)pal16[lo] | hi16;
            }
        }
    }

    int hw_direct = scaler_is_hw_direct() ? 1 : 0;
    volatile uint32_t *dst32 = (volatile uint32_t *)render_dst;
    uint32_t dst_stride32 = hw_direct ? (scaler_get_s2_pitch() >> 2) : (src_w >> 1);
    if (dst_stride32 < (src_w >> 1))
        dst_stride32 = src_w >> 1;
    int draw_all = any_full || (need_backfill && g_vv.other_buf_stale);
    int found_chg = any_full;
    int all_cached = 1;

    if (subrow_ok) {
        uint32_t row_dwords = (kind == GFX_PLANAR_16) ? (src_w >> 3) : (src_w >> 2);
        uint32_t row_bytes  = row_dwords << 2;
        uint32_t px_shift   = (kind == GFX_PLANAR_16) ? 5u : 4u;
        uint32_t nchunks    = (row_dwords + 3u) >> 2;
        uint32_t full_lo    = (nchunks >= 32u) ? 0xFFFFFFFFu : ((1u << nchunks) - 1u);
        uint32_t full_hi    = (nchunks > 32u) ? ((nchunks >= 64u) ? 0xFFFFFFFFu : ((1u << (nchunks - 32u)) - 1u)) : 0u;
        uint32_t base_off   = (kind == GFX_CHAIN4_256) ? ((start << 2) & 0xFFFFu) : 0u;
        int use_page_skip   = (kind == GFX_CHAIN4_256 && !any_full && !pal_partial &&
                               !g_vv.sync.vram_dirty && pte_dirty_mask != 0xFFFFu &&
                               pel == 0u &&
                               (uint16_t)start == g_vv.sync.prev_start_ad &&
                               (uint8_t)pel == g_vv.sync.prev_pel &&
                               split_y == g_vv.sync.prev_split_y &&
                               stride == g_vv.sync.prev_stride) ? 1 : 0;
        int subrow_chunks   = (pal_partial || (hw_direct && !hw_is_lfb_wc())) ? 1 : 0;

        for (uint32_t y = 0; y < render_h; y++) {
            uint32_t cache_off = y * row_bytes;
            uint32_t *prow = (uint32_t *)(g_prev_vram + cache_off);

            if (any_full) {
                uint32_t dummy_dw = 0u;
                const uint32_t *raw32 = fetch_gfx_row_raw(kind, y, src_w, start, stride,
                                                          split_y, pel, pan_compat,
                                                          g_gfx_row_raw, &dummy_dw);
                for (uint32_t i = 0; i < row_dwords; i++)
                    prow[i] = raw32[i];
                if (!hw_direct)
                    g_cur_row_dirty[y] = 1u;
                emit_gfx_span_565(kind, dst32 + y * dst_stride32, raw32, 0u, src_w, pal16);
                g_prev_row_chunks_lo[y] = 0u;
                g_prev_row_chunks_hi[y] = 0u;
                g_prev_row_dirty[y]     = 0u;
                continue;
            }

            if (use_page_skip) {
                uint32_t roff = (y < split_y)
                              ? ((base_off + y * stride) & 0xFFFFu)
                              : (((y - split_y) * stride) & 0xFFFFu);
                if ((roff + src_w) <= 65536u) {
                    uint32_t row_pg_mask = (1u << (roff >> 12)) | (1u << ((roff + src_w - 1u) >> 12));
                    if ((pte_dirty_mask & row_pg_mask) == 0u) {
                        if (found_chg) {
                            uint32_t pl = need_backfill ? g_prev_row_chunks_lo[y] : 0u;
                            uint32_t ph = need_backfill ? g_prev_row_chunks_hi[y] : 0u;
                            if (draw_all) {
                                emit_gfx_span_565(kind, dst32 + y * dst_stride32, prow,
                                                  0u, src_w, pal16);
                            } else if ((pl | ph) != 0u) {
                                emit_gfx_chunk_runs(kind, dst32 + y * dst_stride32, prow, src_w,
                                                    pal16, pl, ph, full_lo, full_hi, nchunks, px_shift);
                            }
                            g_prev_row_chunks_lo[y] = 0u;
                            g_prev_row_chunks_hi[y] = 0u;
                            g_prev_row_dirty[y]     = 0u;
                        }
                        continue;
                    }
                }
            }

            uint32_t dummy_dw = 0u;
            const uint32_t *raw32 = fetch_gfx_row_raw(kind, y, src_w, start, stride,
                                                      split_y, pel, pan_compat,
                                                      g_gfx_row_raw, &dummy_dw);
            uint32_t first_diff = 0u;
            if (!pal_partial) {
                while (first_diff < row_dwords && raw32[first_diff] == prow[first_diff])
                    first_diff++;
                if (first_diff == row_dwords) {
                    if (found_chg) {
                        uint32_t pl = need_backfill ? g_prev_row_chunks_lo[y] : 0u;
                        uint32_t ph = need_backfill ? g_prev_row_chunks_hi[y] : 0u;
                        if (draw_all) {
                            emit_gfx_span_565(kind, dst32 + y * dst_stride32, prow,
                                              0u, src_w, pal16);
                        } else if ((pl | ph) != 0u) {
                            emit_gfx_chunk_runs(kind, dst32 + y * dst_stride32, prow, src_w,
                                                pal16, pl, ph, full_lo, full_hi, nchunks, px_shift);
                        }
                        g_prev_row_chunks_lo[y] = 0u;
                        g_prev_row_chunks_hi[y] = 0u;
                        g_prev_row_dirty[y]     = 0u;
                    }
                    continue;
                }
            }

            uint32_t cur_lo = 0u, cur_hi = 0u;
            if (!pal_partial) {
                if (!subrow_chunks) {
                    for (uint32_t k = first_diff; k < row_dwords; k++)
                        prow[k] = raw32[k];
                    cur_lo = full_lo;
                    cur_hi = full_hi;
                } else {
                    uint32_t c   = first_diff >> 2;
                    uint32_t dw  = c << 2;
                    uint32_t bit = 1u << (c & 31u);
                    while (dw + 4u <= row_dwords) {
                        uint32_t r0 = raw32[dw];
                        uint32_t r1 = raw32[dw + 1u];
                        uint32_t r2 = raw32[dw + 2u];
                        uint32_t r3 = raw32[dw + 3u];
                        if (((r0 ^ prow[dw]) | (r1 ^ prow[dw + 1u]) |
                             (r2 ^ prow[dw + 2u]) | (r3 ^ prow[dw + 3u])) != 0u) {
                            prow[dw]      = r0;
                            prow[dw + 1u] = r1;
                            prow[dw + 2u] = r2;
                            prow[dw + 3u] = r3;
                            if (c < 32u) cur_lo |= bit;
                            else         cur_hi |= bit;
                        }
                        dw += 4u;
                        c++;
                        bit <<= 1;
                        if (bit == 0u)
                            bit = 1u;
                    }
                    if (dw < row_dwords) {
                        int chg = 0;
                        for (uint32_t k = dw; k < row_dwords; k++) {
                            if (raw32[k] != prow[k]) { chg = 1; break; }
                        }
                        if (chg) {
                            for (uint32_t k = dw; k < row_dwords; k++)
                                prow[k] = raw32[k];
                            if (c < 32u) cur_lo |= bit;
                            else         cur_hi |= bit;
                        }
                    }
                }
            } else {
                uint32_t c   = 0u;
                uint32_t dw  = 0u;
                uint32_t bit = 1u;
                while (dw + 4u <= row_dwords) {
                    uint32_t r0 = raw32[dw];
                    uint32_t r1 = raw32[dw + 1u];
                    uint32_t r2 = raw32[dw + 2u];
                    uint32_t r3 = raw32[dw + 3u];
                    int chg = 0;
                    if (((r0 ^ prow[dw]) | (r1 ^ prow[dw + 1u]) |
                         (r2 ^ prow[dw + 2u]) | (r3 ^ prow[dw + 3u])) != 0u) {
                        prow[dw]      = r0;
                        prow[dw + 1u] = r1;
                        prow[dw + 2u] = r2;
                        prow[dw + 3u] = r3;
                        chg = 1;
                    } else {
                        const uint8_t *p8 = (const uint8_t *)&raw32[dw];
                        uint8_t hit = g_dac_dirty[p8[0]]  | g_dac_dirty[p8[1]]
                                    | g_dac_dirty[p8[2]]  | g_dac_dirty[p8[3]]
                                    | g_dac_dirty[p8[4]]  | g_dac_dirty[p8[5]]
                                    | g_dac_dirty[p8[6]]  | g_dac_dirty[p8[7]]
                                    | g_dac_dirty[p8[8]]  | g_dac_dirty[p8[9]]
                                    | g_dac_dirty[p8[10]] | g_dac_dirty[p8[11]]
                                    | g_dac_dirty[p8[12]] | g_dac_dirty[p8[13]]
                                    | g_dac_dirty[p8[14]] | g_dac_dirty[p8[15]];
                        if (hit != 0u)
                            chg = 1;
                    }
                    if (chg) {
                        if (c < 32u) cur_lo |= bit;
                        else         cur_hi |= bit;
                    }
                    dw += 4u;
                    c++;
                    bit <<= 1;
                    if (bit == 0u)
                        bit = 1u;
                }
                if (dw < row_dwords) {
                    int chg = 0;
                    for (uint32_t k = dw; k < row_dwords; k++) {
                        if (raw32[k] != prow[k]) { chg = 1; break; }
                    }
                    if (chg) {
                        for (uint32_t k = dw; k < row_dwords; k++)
                            prow[k] = raw32[k];
                    } else {
                        const uint8_t *p8 = (const uint8_t *)&raw32[dw];
                        uint32_t nb = (row_dwords - dw) << 2;
                        uint8_t hit = 0u;
                        for (uint32_t bi = 0u; bi < nb; bi++)
                            hit |= g_dac_dirty[p8[bi]];
                        if (hit != 0u)
                            chg = 1;
                    }
                    if (chg) {
                        if (c < 32u) cur_lo |= bit;
                        else         cur_hi |= bit;
                    }
                }
            }

            int row_chg = ((cur_lo | cur_hi) != 0u) ? 1 : 0;
            if (!found_chg) {
                if (!row_chg)
                    continue;
                found_chg = 1;
                if (need_backfill) {
                    for (uint32_t b = 0u; b < y; b++) {
                        const uint32_t *braw = (const uint32_t *)(g_prev_vram + b * row_bytes);
                        uint32_t pl = g_prev_row_chunks_lo[b];
                        uint32_t ph = g_prev_row_chunks_hi[b];
                        if (draw_all) {
                            emit_gfx_span_565(kind, dst32 + b * dst_stride32, braw,
                                              0u, src_w, pal16);
                        } else if ((pl | ph) != 0u) {
                            emit_gfx_chunk_runs(kind, dst32 + b * dst_stride32, braw, src_w,
                                                pal16, pl, ph, full_lo, full_hi, nchunks, px_shift);
                        }
                        g_prev_row_chunks_lo[b] = 0u;
                        g_prev_row_chunks_hi[b] = 0u;
                        g_prev_row_dirty[b]     = 0u;
                    }
                }
            }

            if (row_chg && !hw_direct)
                g_cur_row_dirty[y] = 1u;

            if (draw_all) {
                emit_gfx_span_565(kind, dst32 + y * dst_stride32, raw32, 0u, src_w, pal16);
            } else {
                uint32_t emit_lo = cur_lo | (need_backfill ? g_prev_row_chunks_lo[y] : 0u);
                uint32_t emit_hi = cur_hi | (need_backfill ? g_prev_row_chunks_hi[y] : 0u);
                if ((emit_lo | emit_hi) != 0u) {
                    emit_gfx_chunk_runs(kind, dst32 + y * dst_stride32, raw32, src_w,
                                        pal16, emit_lo, emit_hi, full_lo, full_hi, nchunks, px_shift);
                }
            }
            g_prev_row_chunks_lo[y] = need_backfill ? cur_lo : 0u;
            g_prev_row_chunks_hi[y] = need_backfill ? cur_hi : 0u;
            g_prev_row_dirty[y]     = (need_backfill && row_chg) ? 1u : 0u;
        }
    } else {
        for (uint32_t y = 0; y < render_h; y++) {
            uint32_t row_dwords = 0u;
            const uint32_t *raw32 = fetch_gfx_row_raw(kind, y, src_w, start, stride,
                                                      split_y, pel, pan_compat,
                                                      g_gfx_row_raw, &row_dwords);
            uint32_t row_bytes = row_dwords << 2;
            uint32_t cache_off = y * row_bytes;
            int can_cache = ((cache_off + row_bytes) <= 163840u);
            uint32_t *prow = can_cache ? (uint32_t *)(g_prev_vram + cache_off) : 0;

            int row_chg = any_full || !can_cache;
            if (!row_chg) {
                for (uint32_t i = 0; i < row_dwords; i++) {
                    if (raw32[i] != prow[i]) { row_chg = 1; break; }
                }
            }

            if (!found_chg) {
                if (!row_chg)
                    continue;
                found_chg = 1;
                if (need_backfill) {
                    for (uint32_t b = 0; b < y; b++) {
                        if (draw_all || g_prev_row_dirty[b]) {
                            const uint32_t *braw = (const uint32_t *)(g_prev_vram + b * row_bytes);
                            emit_gfx_span_565(kind, dst32 + b * dst_stride32, braw, 0u, src_w, pal16);
                        }
                        g_prev_row_dirty[b] = 0u;
                    }
                }
            }

            if (prow && row_chg) {
                for (uint32_t i = 0; i < row_dwords; i++)
                    prow[i] = raw32[i];
            }
            if (row_chg && !hw_direct)
                g_cur_row_dirty[y] = 1u;
            if (draw_all || row_chg || (need_backfill && g_prev_row_dirty[y])) {
                emit_gfx_span_565(kind, dst32 + y * dst_stride32, raw32, 0u, src_w, pal16);
            }
            g_prev_row_dirty[y] = (need_backfill && row_chg) ? 1u : 0u;
            if (!can_cache)
                all_cached = 0;
        }
    }

    if (!found_chg) {
        g_vv.sync.prev_start_ad = (uint16_t)start;
        g_vv.sync.prev_pel      = (uint8_t)pel;
        g_vv.sync.prev_split_y  = split_y;
        g_vv.sync.prev_stride   = stride;
        g_vv.sync.vram_dirty    = 0u;
        if (pal_partial) {
            g_vv.sync.pal_dirty = 0u;
            clear_dac_dirty();
        }
        return 0;
    }

    g_vv.other_buf_stale    = (need_backfill && (any_full || !all_cached)) ? 1u : 0u;
    g_vv.sync.prev_start_ad = (uint16_t)start;
    g_vv.sync.prev_pel      = (uint8_t)pel;
    g_vv.sync.prev_split_y  = split_y;
    g_vv.sync.prev_stride   = stride;
    g_vv.sync.vram_dirty    = 0u;
    g_vv.sync.force_redraw  = 0u;
    g_vv.sync.pal_dirty     = 0u;
    clear_dac_dirty();
    return 1;
}

static inline uint32_t vbe_rotl32(uint32_t v, uint32_t s) {
    return (v << s) | (v >> (32u - s));
}

static void vbe_hash_row(const uint32_t *raw32, uint32_t n_dwords,
                         uint32_t *out_h1, uint32_t *out_h2) {
    uint32_t h1 = 0x9E3779B9u;
    uint32_t h2 = 0x85EBCA6Bu;
    uint32_t i = 0u;
    for (; i + 1u < n_dwords; i += 2u) {
        uint32_t v0 = raw32[i];
        uint32_t v1 = raw32[i + 1u];
        h1 = vbe_rotl32(h1, 7u) + v0;
        h2 = vbe_rotl32(h2, 13u) ^ (v1 + i);
        h1 = vbe_rotl32(h1, 11u) ^ (v1 ^ i);
        h2 = vbe_rotl32(h2, 5u) + v0;
    }
    if (i < n_dwords) {
        uint32_t v = raw32[i];
        h1 = vbe_rotl32(h1, 7u) + v;
        h2 = vbe_rotl32(h2, 13u) ^ (v + i);
    }
    h1 ^= h1 >> 16;
    h2 ^= h2 >> 15;
    *out_h1 = h1;
    *out_h2 = h2;
}

static const uint32_t *vbe_fetch_row8(const uint8_t *vbe_lfb, uint32_t lfb_bytes,
                                      uint32_t row_off, uint32_t w) {
    if (row_off >= lfb_bytes || (lfb_bytes - row_off) < w) {
        mem_zero(g_gfx_row_raw, w);
        return g_gfx_row_raw;
    }
    const uint8_t *src_b = vbe_lfb + row_off;
    if (((uintptr_t)src_b & 3u) == 0u)
        return (const uint32_t *)src_b;
    mem_copy(g_gfx_row_raw, src_b, w);
    return g_gfx_row_raw;
}

static const uint32_t *vbe_fetch_row16(const uint8_t *vbe_lfb, uint32_t lfb_bytes,
                                       uint32_t row_off, uint32_t w,
                                       int need_555_to_565, int need_565_to_555) {
    uint32_t row_dwords = w >> 1;
    uint32_t row_bytes  = w << 1;
    if (row_off >= lfb_bytes || (lfb_bytes - row_off) < row_bytes) {
        mem_zero(g_vbe_row16, row_bytes);
        return (const uint32_t *)g_vbe_row16;
    }
    const uint8_t *src_b = vbe_lfb + row_off;
    if (((uintptr_t)src_b & 3u) == 0u && !need_555_to_565 && !need_565_to_555)
        return (const uint32_t *)src_b;

    uint32_t *conv32 = (uint32_t *)g_vbe_row16;
    const uint32_t *s32;
    if (((uintptr_t)src_b & 3u) == 0u) {
        s32 = (const uint32_t *)src_b;
    } else {
        mem_copy(g_vbe_row16, src_b, row_bytes);
        s32 = conv32;
    }
    if (need_555_to_565) {
        for (uint32_t i = 0u; i < row_dwords; i++) {
            uint32_t p = s32[i];
            conv32[i] = ((p & 0x7FE07FE0u) << 1) | (p & 0x001F001Fu)
                      | ((p & 0x02000200u) >> 4);
        }
    } else if (need_565_to_555) {
        for (uint32_t i = 0u; i < row_dwords; i++) {
            uint32_t p = s32[i];
            conv32[i] = ((p & 0xFFC0FFC0u) >> 1) | (p & 0x001F001Fu);
        }
    }
    return conv32;
}

static void vbe_emit_row16_direct(volatile uint32_t *ydst, const uint32_t *cand32,
                                  uint32_t w, uint8_t simd_mode, int *fpu_saved) {
    if (simd_mode != 0u) {
        if (!*fpu_saved) {
            simd_fpu_begin(&g_vbe_simd_ctx);
            *fpu_saved = 1;
        }
        uint16_t *d16 = (uint16_t *)(uintptr_t)ydst;
        const uint16_t *s16 = (const uint16_t *)cand32;
        if (simd_mode == 2u)
            copy_line_nt_mmx2(d16, s16, w >> 2);
        else
            copy_line_mmx(d16, s16, w >> 2);
        return;
    }
    uint32_t row_dwords = w >> 1;
    for (uint32_t i = 0u; i < row_dwords; i++)
        ydst[i] = cand32[i];
}

static int render_vbe_mode(uint16_t *render_dst, int need_backfill) {
    uint32_t w = g_vv.cur_src_w;
    uint32_t h = g_vv.cur_src_h;
    uint8_t *vbe_lfb = hw_get_vbe_lfb_lin();
    uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
    if (!vbe_lfb || lfb_bytes == 0u || !g_prev_vram || !g_cpu_src16 || w == 0u || h == 0u)
        return 0;

    (void)v86_consume_dirty_ptes(0xA0u, 16u);

    int any_full = g_vv.sync.force_redraw || g_vv.sync.pal_dirty;
    int hw_direct = scaler_is_hw_direct() ? 1 : 0;
    uint32_t dst_stride32 = hw_direct ? (scaler_get_s2_pitch() >> 2) : (w >> 1);
    volatile uint32_t *dst32 = (volatile uint32_t *)render_dst;
    uint32_t pitch = g_vv.vbe_pitch;
    uint32_t base_off = (uint32_t)g_vv.vbe_disp_y * pitch + (uint32_t)g_vv.vbe_disp_x * g_vv.vbe_bytes_pp;
    int is_8bpp = (g_vv.vbe_bpp == 8u) ? 1 : 0;
    int need_555_to_565 = (!is_8bpp && g_vv.vbe_is_555 && !g_pixel_555) ? 1 : 0;
    int need_565_to_555 = (!is_8bpp && !g_vv.vbe_is_555 && g_pixel_555) ? 1 : 0;
    uint32_t row_dwords = is_8bpp ? (w >> 2) : (w >> 1);

    if (hw_direct && h <= VBE_MAX_ROWS) {
        int pan_chg = (g_vv.vbe_disp_x != g_vbe_prev_disp_x ||
                       g_vv.vbe_disp_y != g_vbe_prev_disp_y ||
                       g_vv.vbe_pitch  != g_vbe_prev_pitch) ? 1 : 0;
        uint8_t eff = hw_get_eff_simd_level();
        uint8_t simd_mode = 0u;
        if (!is_8bpp && (w & 3u) == 0u &&
            ((uintptr_t)dst32 & 7u) == 0u && ((dst_stride32 << 2) & 7u) == 0u) {
            if (eff >= SIMD_LEVEL_MMX2)
                simd_mode = 2u;
            else if (eff >= SIMD_LEVEL_MMX)
                simd_mode = 1u;
        }
        int use_mmx_hash = (eff >= SIMD_LEVEL_MMX) ? 1 : 0;
        int fpu_saved = 0;
        int used_nt   = 0;

        /* Sub-path A1: 4F07h pan/page-flip or pitch change skips shadow RAM and row hashes */
        if (pan_chg) {
            for (uint32_t y = 0u; y < h; y++) {
                uint32_t row_off = base_off + y * pitch;
                volatile uint32_t *ydst = dst32 + y * dst_stride32;
                if (is_8bpp) {
                    const uint32_t *raw32 = vbe_fetch_row8(vbe_lfb, lfb_bytes, row_off, w);
                    emit_gfx_span_565(GFX_CHAIN4_256, ydst, raw32, 0u, w, 0);
                } else {
                    const uint32_t *cand32 = vbe_fetch_row16(vbe_lfb, lfb_bytes, row_off, w,
                                                             need_555_to_565, need_565_to_555);
                    vbe_emit_row16_direct(ydst, cand32, w, simd_mode, &fpu_saved);
                    if (simd_mode == 2u) used_nt = 1;
                }
                g_cur_row_dirty[y]  = 1u;
                g_prev_row_dirty[y] = 0u;
            }
            if (fpu_saved)
                simd_fpu_end(&g_vbe_simd_ctx, used_nt);
            g_vbe_hash_valid       = 0u;
            g_vv.other_buf_stale   = need_backfill ? 1u : 0u;
            g_vbe_prev_disp_x      = g_vv.vbe_disp_x;
            g_vbe_prev_disp_y      = g_vv.vbe_disp_y;
            g_vbe_prev_pitch       = g_vv.vbe_pitch;
            g_vv.sync.vram_dirty   = 0u;
            g_vv.sync.force_redraw = 0u;
            g_vv.sync.pal_dirty    = 0u;
            clear_dac_dirty();
            return 1;
        }

        /* Sub-path A2: stationary origin uses 4.8 KB L1-resident row digests without shadow writes */
        int full_emit = (any_full || !g_vbe_hash_valid) ? 1 : 0;
        int draw_all  = (full_emit || (need_backfill && g_vv.other_buf_stale)) ? 1 : 0;
        int found_chg = full_emit;

        if (use_mmx_hash && !fpu_saved) {
            simd_fpu_begin(&g_vbe_simd_ctx);
            fpu_saved = 1;
        }

        for (uint32_t y = 0u; y < h; y++) {
            uint32_t row_off = base_off + y * pitch;
            const uint32_t *raw32 = is_8bpp
                ? vbe_fetch_row8(vbe_lfb, lfb_bytes, row_off, w)
                : vbe_fetch_row16(vbe_lfb, lfb_bytes, row_off, w,
                                  need_555_to_565, need_565_to_555);
            uint32_t h1 = 0u, h2 = 0u;
            if (use_mmx_hash)
                vbe_hash_row_mmx(raw32, row_dwords, &h1, &h2);
            else
                vbe_hash_row(raw32, row_dwords, &h1, &h2);
            int row_chg = (full_emit || h1 != g_vbe_row_h1[y] || h2 != g_vbe_row_h2[y]) ? 1 : 0;

            if (!found_chg) {
                if (!row_chg)
                    continue;
                found_chg = 1;
                if (need_backfill) {
                    int refetched = 0;
                    for (uint32_t b = 0u; b < y; b++) {
                        if (draw_all || g_prev_row_dirty[b]) {
                            uint32_t boff = base_off + b * pitch;
                            const uint32_t *braw = is_8bpp
                                ? vbe_fetch_row8(vbe_lfb, lfb_bytes, boff, w)
                                : vbe_fetch_row16(vbe_lfb, lfb_bytes, boff, w,
                                                  need_555_to_565, need_565_to_555);
                            volatile uint32_t *bdst = dst32 + b * dst_stride32;
                            if (is_8bpp) {
                                emit_gfx_span_565(GFX_CHAIN4_256, bdst, braw, 0u, w, 0);
                            } else {
                                vbe_emit_row16_direct(bdst, braw, w, simd_mode, &fpu_saved);
                                if (simd_mode == 2u) used_nt = 1;
                            }
                            refetched = 1;
                        }
                        g_prev_row_dirty[b] = 0u;
                    }
                    if (refetched &&
                        (raw32 == g_gfx_row_raw || raw32 == (const uint32_t *)g_vbe_row16)) {
                        raw32 = is_8bpp
                            ? vbe_fetch_row8(vbe_lfb, lfb_bytes, row_off, w)
                            : vbe_fetch_row16(vbe_lfb, lfb_bytes, row_off, w,
                                              need_555_to_565, need_565_to_555);
                    }
                }
            }

            if (row_chg) {
                g_vbe_row_h1[y]    = h1;
                g_vbe_row_h2[y]    = h2;
                g_cur_row_dirty[y] = 1u;
            }
            if (draw_all || row_chg || (need_backfill && g_prev_row_dirty[y])) {
                volatile uint32_t *ydst = dst32 + y * dst_stride32;
                if (is_8bpp) {
                    emit_gfx_span_565(GFX_CHAIN4_256, ydst, raw32, 0u, w, 0);
                } else {
                    vbe_emit_row16_direct(ydst, raw32, w, simd_mode, &fpu_saved);
                    if (simd_mode == 2u) used_nt = 1;
                }
            }
            g_prev_row_dirty[y] = (need_backfill && row_chg) ? 1u : 0u;
        }

        if (fpu_saved)
            simd_fpu_end(&g_vbe_simd_ctx, used_nt);

        if (!found_chg) {
            g_vv.sync.vram_dirty = 0u;
            return 0;
        }

        g_vbe_hash_valid       = 1u;
        g_vv.other_buf_stale   = (need_backfill && full_emit) ? 1u : 0u;
        g_vbe_prev_disp_x      = g_vv.vbe_disp_x;
        g_vbe_prev_disp_y      = g_vv.vbe_disp_y;
        g_vbe_prev_pitch       = g_vv.vbe_pitch;
        g_vv.sync.vram_dirty   = 0u;
        g_vv.sync.force_redraw = 0u;
        g_vv.sync.pal_dirty    = 0u;
        clear_dac_dirty();
        return 1;
    }

    /* Path B: CPU scaler / indirect staging consumes 16bpp g_cpu_src16 (or 8bpp shadow diff) */
    int draw_all  = any_full || (need_backfill && g_vv.other_buf_stale);
    int found_chg = any_full;

    if (is_8bpp) {
        for (uint32_t y = 0u; y < h; y++) {
            uint32_t row_off = base_off + y * pitch;
            const uint32_t *raw32 = vbe_fetch_row8(vbe_lfb, lfb_bytes, row_off, w);
            uint32_t *prow = (uint32_t *)(g_prev_vram + y * w);
            int row_chg = any_full;
            if (!row_chg) {
                for (uint32_t i = 0u; i < row_dwords; i++) {
                    if (raw32[i] != prow[i]) { row_chg = 1; break; }
                }
            }

            if (!found_chg) {
                if (!row_chg)
                    continue;
                found_chg = 1;
                if (need_backfill) {
                    for (uint32_t b = 0u; b < y; b++) {
                        if (draw_all || g_prev_row_dirty[b]) {
                            const uint32_t *braw = (const uint32_t *)(g_prev_vram + b * w);
                            emit_gfx_span_565(GFX_CHAIN4_256, dst32 + b * dst_stride32,
                                              braw, 0u, w, 0);
                        }
                        g_prev_row_dirty[b] = 0u;
                    }
                }
            }

            if (row_chg) {
                for (uint32_t i = 0u; i < row_dwords; i++)
                    prow[i] = raw32[i];
                g_cur_row_dirty[y] = 1u;
            }
            if (draw_all || row_chg || (need_backfill && g_prev_row_dirty[y])) {
                emit_gfx_span_565(GFX_CHAIN4_256, dst32 + y * dst_stride32,
                                  raw32, 0u, w, 0);
            }
            g_prev_row_dirty[y] = (need_backfill && row_chg) ? 1u : 0u;
        }
    } else {
        uint16_t *shadow16 = g_cpu_src16;

        for (uint32_t y = 0u; y < h; y++) {
            uint32_t row_off = base_off + y * pitch;
            const uint32_t *cand32 = vbe_fetch_row16(vbe_lfb, lfb_bytes, row_off, w,
                                                     need_555_to_565, need_565_to_555);
            uint32_t *sh32 = (uint32_t *)(shadow16 + y * w);
            int row_chg = any_full;
            if (!row_chg) {
                for (uint32_t i = 0u; i < row_dwords; i++) {
                    if (cand32[i] != sh32[i]) { row_chg = 1; break; }
                }
            }

            if (!found_chg) {
                if (!row_chg)
                    continue;
                found_chg = 1;
                if (need_backfill) {
                    for (uint32_t b = 0u; b < y; b++) {
                        if (draw_all || g_prev_row_dirty[b]) {
                            const uint32_t *bsh = (const uint32_t *)(shadow16 + b * w);
                            volatile uint32_t *bdst = dst32 + b * dst_stride32;
                            for (uint32_t i = 0u; i < row_dwords; i++)
                                bdst[i] = bsh[i];
                        }
                        g_prev_row_dirty[b] = 0u;
                    }
                }
            }

            if (row_chg) {
                for (uint32_t i = 0u; i < row_dwords; i++)
                    sh32[i] = cand32[i];
                g_cur_row_dirty[y] = 1u;
            }
            if (hw_direct && (draw_all || row_chg || (need_backfill && g_prev_row_dirty[y]))) {
                volatile uint32_t *ydst = dst32 + y * dst_stride32;
                for (uint32_t i = 0u; i < row_dwords; i++)
                    ydst[i] = sh32[i];
            }
            g_prev_row_dirty[y] = (need_backfill && row_chg) ? 1u : 0u;
        }
    }

    if (!found_chg) {
        g_vv.sync.vram_dirty = 0u;
        return 0;
    }

    g_vbe_hash_valid       = 0u;
    g_vbe_prev_disp_x      = g_vv.vbe_disp_x;
    g_vbe_prev_disp_y      = g_vv.vbe_disp_y;
    g_vbe_prev_pitch       = g_vv.vbe_pitch;
    g_vv.other_buf_stale   = 0u;
    g_vv.sync.vram_dirty   = 0u;
    g_vv.sync.force_redraw = 0u;
    g_vv.sync.pal_dirty    = 0u;
    clear_dac_dirty();
    return 1;
}

static void render_frame_now(void) {
    if (!g_vv.virt_active || !g_lfb || !g_vv.cur_src_w || !g_vv.cur_src_h)
        return;

    sync_hw_dac_from_pm();
    ensure_dac_format();

    /* Sequencer SR01 bit 5 (`Screen Off`) or AC 0x3C0 PAS=0 (with ac_flip==0) blanks display */
    if ((g_vv.regs.seq[0x01] & 0x20u) != 0u ||
        ((g_vv.regs.ac_idx & 0x20u) == 0u && g_vv.regs.ac_flip == 0u)) {
        if (!g_vv.blanked_prev) {
            uint8_t sb = scaler_is_single_buffered();
            uint8_t back_buf = sb ? 0u : (g_vv.front_buf ^ 1u);
            if (hw_is_overlay_backend()) {
                uint32_t back_off = hw_get_s2_buf_off(sb ? 0u : back_buf);
                uint32_t bw = g_vv.cur_src_w, bh = g_vv.cur_src_h;
                scaler_get_pre_size(&bw, &bh);
                uint32_t bytes = scaler_get_s2_pitch() * bh;
                if (bytes == 0u)
                    bytes = bw * bh * 2u;
                uint32_t limit = sb ? hw_get_s2_avail_bytes() : hw_get_s2_buf_cap();
                if (limit > 0u && bytes > limit)
                    bytes = limit;
                mem_zero((void *)(g_lfb + back_off), bytes);
                __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
                if (!sb)
                    hw_flip_sec_stream(back_off);
            } else {
                scaler_blank_frame();
            }
            g_vv.front_buf       = back_buf;
            g_vv.blanked_prev    = 1u;
            g_vv.other_buf_stale = 1u;
        }
        g_vv.sync.vram_dirty   = 0u;
        g_vv.sync.force_redraw = 0u;
        return;
    }
    if (g_vv.blanked_prev) {
        g_vv.blanked_prev      = 0u;
        g_vv.sync.force_redraw = 1u;
        g_vv.other_buf_stale   = 1u;
    }

    if (g_vv.sync.pel_dirty) {
        rebuild_pel_dac();
        g_vv.sync.pel_dirty = 0u;
    }

    if (!scaler_is_hw_direct())
        mem_zero(g_cur_row_dirty, g_vv.cur_src_h);
    int was_full = (g_vv.sync.force_redraw || g_vv.sync.pal_dirty) ? 1 : 0;
    int need_backfill = 0;
    uint16_t *render_dst = scaler_begin_frame(g_cpu_src16, g_vv.front_buf, &need_backfill);
    if (!render_dst)
        return;

    int rendered = 0;
    if (g_vv.vbe_active) {
        rendered = render_vbe_mode(render_dst, need_backfill);
    } else if (is_text_mode()) {
        rendered = render_text_mode(g_vv.cur_src_w, g_vv.cur_src_h, render_dst, need_backfill);
    } else if (is_cga_gfx_mode()) {
        rendered = render_gfx_mode(is_cga_mode6() ? GFX_CGA_1BPP : GFX_CGA_2BPP,
                                   g_vv.cur_src_w, g_vv.cur_src_h, render_dst, need_backfill, &was_full);
    } else if (g_vv.regs.ac[0x10] & 0x40u) {
        rendered = render_gfx_mode(is_fast_chain4() ? GFX_CHAIN4_256 : GFX_MODEX_256,
                                   g_vv.cur_src_w, g_vv.cur_src_h, render_dst, need_backfill, &was_full);
    } else {
        rendered = render_gfx_mode(GFX_PLANAR_16, g_vv.cur_src_w, g_vv.cur_src_h,
                                   render_dst, need_backfill, &was_full);
    }

    if (rendered) {
        uint8_t sb = scaler_is_single_buffered();
        uint8_t back_buf = sb ? 0u : (g_vv.front_buf ^ 1u);
        if (scaler_is_hw_direct()) {
            /* Drain CPU Write-Combining / store buffers before flipping hardware overlay */
            __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
            if (!sb)
                hw_flip_sec_stream(hw_get_s2_buf_off(back_buf));
        } else {
            scaler_present_frame(g_cpu_src16, g_vv.cur_src_w, g_vv.cur_src_h,
                                 g_cur_row_dirty, was_full, g_vv.front_buf);
            if (hw_is_overlay_backend() && !sb)
                hw_flip_sec_stream(hw_get_s2_buf_off(back_buf));
        }
        g_vv.front_buf = back_buf;
    }
}

static void calibrate_tsc_pit2(void) {
    uint8_t p61 = inb_hw(0x61u);
    outb_hw(0x61u, (uint8_t)(p61 & 0xFCu));
    outb_hw(0x43u, 0xB0u);
    outb_hw(0x42u, 0x9Cu); /* 11932 = 10.00015 ms @ 1.193182 MHz */
    outb_hw(0x42u, 0x2Eu);
    outb_hw(0x61u, (uint8_t)((p61 & 0xFCu) | 0x01u));
    for (uint32_t g = 0u; g < 10000u && (inb_hw(0x61u) & 0x20u) != 0u; g++)
        ;
    uint64_t t0 = read_tsc();
    uint32_t guard = 20000000u;
    while ((inb_hw(0x61u) & 0x20u) == 0u && --guard != 0u)
        ;
    uint64_t t1 = read_tsc();
    outb_hw(0x61u, p61);
    if (guard != 0u && t1 > t0) {
        uint64_t dt = t1 - t0;
        if (dt >= 200000ULL && dt <= 100000000ULL) {
            uint32_t pit = (uint32_t)((dt * 5624ULL) >> 10); /* 54.925 ms = 18.2065 Hz */
            uint32_t fc  = (uint32_t)((dt * 1707ULL) >> 10); /* 16.670 ms = 59.99 Hz */
            uint32_t v70 = (uint32_t)((dt * 1461ULL) >> 10); /* 14.268 ms = 70.088 Hz */
            uint32_t s60 = fc;
            if (fc < 1000000u) fc = 1000000u;
            if (fc > 80000000u) fc = 80000000u;
            if (v70 < 250000u) v70 = 250000u;
            if (s60 < 250000u) s60 = 250000u;
            g_pit_cycles     = pit;
            g_frame_cycles   = fc;
            g_vsync70_cycles = v70;
            g_v70_scan_cyc   = s60;
            g_tsc_calibrated = 1u;
        }
    }
}

static void tsc_calib_update(uint64_t now, uint16_t bda_tick) {
    if (g_tsc_calibrated != 0u || g_vcpi_in_pm || g_pm_tick_lease != 0u)
        return;
    if (!g_calib_have) {
        g_calib_bda     = bda_tick;
        g_calib_tsc     = now;
        g_calib_prev_dt = 0u;
        g_calib_have    = 1u;
        return;
    }
    if (bda_tick == g_calib_bda)
        return;
    uint16_t step = (uint16_t)(bda_tick - g_calib_bda);
    uint64_t dt   = (now >= g_calib_tsc) ? (now - g_calib_tsc) : 0ULL;
    g_calib_bda = bda_tick;
    g_calib_tsc = now;
    if (step != 1u || dt < 3500000ULL || dt > 250000000ULL) {
        g_calib_prev_dt = 0u;
        return;
    }
    uint32_t dt32 = (uint32_t)dt;
    uint32_t prev = g_calib_prev_dt;
    g_calib_prev_dt = dt32;
    if (prev == 0u)
        return;
    uint32_t diff = (dt32 >= prev) ? (dt32 - prev) : (prev - dt32);
    if (diff > (dt32 >> 4))
        return;
    uint32_t avg = (dt32 >> 1) + (prev >> 1);
    if (g_pit_cycles == 0u || avg < g_pit_cycles) {
        g_pit_cycles = avg;
        uint32_t fc = (uint32_t)(((uint64_t)avg * 9ULL) >> 5);
        if (fc < 1000000u) fc = 1000000u;
        if (fc > 80000000u) fc = 80000000u;
        g_frame_cycles = fc;
        uint32_t v70 = (uint32_t)(((uint64_t)avg * 133ULL) >> 9);
        if (v70 < 250000u) v70 = 250000u;
        g_vsync70_cycles = v70;
        uint32_t s60 = (uint32_t)(((uint64_t)avg * 311ULL) >> 10);
        if (s60 < 250000u) s60 = 250000u;
        g_v70_scan_cyc = s60;
    }
}

static inline int vsync70_mode_active(void) {
    return (g_cfg_vsync70 != 0u && !g_vv.vbe_active &&
            g_pit_cycles != 0u && g_vsync70_cycles != 0u &&
            (g_vv.cur_src_h == 200u || g_vv.cur_src_h == 400u ||
             g_vv.cur_src_h == 350u || g_vv.cur_src_h == 344u)) ? 1 : 0;
}

static int vsync70_should_scanout(uint64_t now) {
    uint64_t t60 = (g_v70_scan_cyc != 0u)
                 ? (uint64_t)g_v70_scan_cyc
                 : (((uint64_t)g_pit_cycles * 311ULL) >> 10); /* ~16.67 ms (59.99 Hz) */
    if (t60 < 250000ULL) t60 = 250000ULL;
    if (g_vv.sync.force_redraw) {
        g_v70_scan_next_tsc = now + t60;
        return 1;
    }
    if (g_v70_scan_next_tsc == 0ULL || now >= g_v70_scan_next_tsc) {
        if (g_v70_scan_next_tsc == 0ULL || (now - g_v70_scan_next_tsc) > (t60 << 1))
            g_v70_scan_next_tsc = now + t60;
        else
            g_v70_scan_next_tsc += t60;
        return 1;
    }
    return 0;
}

/*
 * Rate-limit scanout updates so rapid port/BIOS calls do not saturate the PCI LFB:
 *   - When driven by `0x3DA`/`0x3BA` VBlank polling (`from_vsync == 1`), a 300K-cycle
 *     (~0.3 ms) bounce guard prevents back-to-back re-triggers within the same vertical
 *     blank pulse while keeping mid-frame BIOS calls separate from VBlank pacing.
 *   - When driven asynchronously (`INT 08h` tick or BIOS TTY/scroll), we cap at
 *     ~15M cycles (~60 Hz on Pentium III) OR advance whenever `BDA 0x46C` increments
 *     (essential because DOS/BIOS `HLT` idle loops pause the Pentium III TSC).
 */
static int maybe_scanout_throttled(int from_vsync) {
    if (!g_vv.virt_active)
        return 0;
    uint64_t now = read_tsc();
    uint16_t bda_tick = bda_read16(0x46Cu);
    tsc_calib_update(now, bda_tick);
    if (from_vsync) {
        if (!g_vv.sync.force_redraw && (now - g_vv.sync.last_vsync_tsc) < 300000ULL)
            return 0;
        g_vv.sync.last_vsync_tsc = now;
    } else {
        int pm_active = (g_vcpi_in_pm != 0u || g_pm_tick_lease != 0u);
        if (!g_vv.sync.force_redraw &&
            (pm_active || bda_tick == g_vv.sync.last_scan_bda) &&
            (now - g_vv.sync.last_scan_tsc) < (uint64_t)g_frame_cycles)
            return 0;
    }
    g_vv.sync.last_scan_tsc = now;
    g_vv.sync.last_scan_bda = bda_tick;
    render_frame_now();
    g_vv.sync.last_scan_bda = bda_read16(0x46Cu);
    return 1;
}

void vv_vbe_bank_switch(struct Client_Reg_Struc *pcl) {
    if (!pcl)
        return;
    uint8_t *vbe_lfb = hw_get_vbe_lfb_lin();
    uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
    if (!g_vv.virt_active || !g_vv.vbe_active || !vbe_lfb || lfb_bytes == 0u) {
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
        return;
    }
    uint8_t bh = (uint8_t)((pcl->Client_EBX >> 8) & 0xFFu);
    uint8_t bl = (uint8_t)(pcl->Client_EBX & 0xFFu);
    if (bh == 0x01u) {
        if (bl != 0u) {
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
            return;
        }
        pcl->Client_EDX = (pcl->Client_EDX & ~0xFFFFu) | g_vv.vbe_bank;
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        return;
    }
    if (bh != 0x00u || bl != 0u) {
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
        return;
    }
    uint16_t bank = (uint16_t)(pcl->Client_EDX & 0xFFFFu);
    uint32_t bank_off = (uint32_t)bank << 16;
    if (bank_off >= lfb_bytes) {
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x024Fu;
        return;
    }
    uint16_t prev_bank = g_vv.vbe_bank;
    g_vv.vbe_bank = bank;
    if (bank != prev_bank) {
        if (g_vm_handle) {
            vmm_lin_map_into_v86(((uint32_t)vbe_lfb + bank_off) >> 12, g_vm_handle, 0xA0u, 16u, 0u);
            vmm_flush_tlb();
        }
        g_vcpi_map_dirty = 1u;
        if (g_vcpi_pt0_valid)
            vcpi_sync_pt0_windows();
    }
    g_vv.sync.vram_dirty = 1u;
    g_vbe_4f05_cnt++;
    if (bank == 0u && prev_bank != 0u)
        maybe_scanout_throttled(0);
    pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
}

/* --- Planar VGA Read/Write Emulation (32-Bit SWAR Pipeline + Odd/Even + Trapped Chain-4) --- */

static uint8_t vga_planar_read8(uint32_t offset) {
    uint32_t off;
    uint8_t  rplane;
    if (g_vv.regs.seq[0x04] & 0x08u) {
        /* Trapped Chain-4 (SR04[3]=1 while CR14[6]=0): A15:14 -> P1:0 */
        off    = (offset & 0xFFFCu) | ((offset >> 14) & 3u);
        rplane = (uint8_t)(offset & 3u);
    } else if (g_vv.regs.gc[0x05] & 0x10u) {
        /* Host Odd/Even Read Addressing (GC05[4]=1; GC06[1] masks A0 when chained) */
        off    = (g_vv.regs.gc[0x06] & 0x02u) ? (offset & 0xFFFEu) : (offset & 0xFFFFu);
        rplane = (uint8_t)((g_vv.regs.gc[0x04] & 0x02u) | (offset & 1u));
    } else {
        off    = offset & 0xFFFFu;
        rplane = g_vv.regs.gc[0x04] & 0x03u;
    }

    uint32_t latch = g_vram[off];
    g_vv.regs.latch32 = latch;

    if ((g_vv.regs.gc[0x05] & 0x08u) == 0u)
        return (uint8_t)(latch >> (rplane << 3));

    /* Read Mode 1: branch-free 32-bit SWAR color compare across all 4 planes */
    uint32_t diff = (latch ^ g_expand4[g_vv.regs.gc[0x02] & 0x0Fu])
                  & g_expand4[g_vv.regs.gc[0x07] & 0x0Fu];
    uint8_t mismatch = (uint8_t)(diff | (diff >> 8) | (diff >> 16) | (diff >> 24));
    return (uint8_t)~mismatch;
}

static inline uint8_t ror8(uint8_t v, uint8_t cnt) {
    cnt &= 7u;
    return cnt ? (uint8_t)((v >> cnt) | (v << (8u - cnt))) : v;
}

static inline uint32_t apply_alu32(uint32_t src, uint32_t latch, uint8_t fn) {
    if (fn == 1u) return src & latch;
    if (fn == 2u) return src | latch;
    if (fn == 3u) return src ^ latch;
    return src;
}

static void vga_planar_write8(uint32_t offset, uint8_t val) {
    uint8_t  wm = g_vv.regs.seq[0x02] & 0x0Fu;
    uint32_t off;
    if (g_vv.regs.seq[0x04] & 0x08u) {
        /* Trapped Chain-4 (SR04[3]=1 while CR14[6]=0): A15:14 -> P1:0 */
        off = (offset & 0xFFFCu) | ((offset >> 14) & 3u);
        wm &= (uint8_t)(1u << (offset & 3u));
    } else if ((g_vv.regs.seq[0x04] & 0x04u) == 0u) {
        /* Host Odd/Even Write Addressing (SR04[2]=0; GC06[1] masks A0 when chained) */
        off = (g_vv.regs.gc[0x06] & 0x02u) ? (offset & 0xFFFEu) : (offset & 0xFFFFu);
        wm &= (offset & 1u) ? 0x0Au : 0x05u;
    } else {
        off = offset & 0xFFFFu;
    }

    if ((wm & 4u) && is_text_mode())
        g_vv.sync.force_redraw = 1u;
    uint32_t pmask = g_expand4[wm];
    if (pmask == 0u)
        return;

    uint8_t mode  = g_vv.regs.gc[0x05] & 0x03u;
    uint8_t bmask = g_vv.regs.gc[0x08];
    if (mode == 0u && g_vv.regs.gc[0x03] == 0u && (g_vv.regs.gc[0x01] & 0x0Fu) == 0u && bmask == 0xFFu) {
        uint32_t rep = (uint32_t)val * 0x01010101u;
        g_vram[off] = (g_vram[off] & ~pmask) | (rep & pmask);
        g_vv.sync.vram_dirty = 1u;
        return;
    }

    uint32_t latch = g_vv.regs.latch32;
    if (mode == 1u) {
        g_vram[off] = (g_vram[off] & ~pmask) | (latch & pmask);
        g_vv.sync.vram_dirty = 1u;
        return;
    }

    uint8_t fn  = (g_vv.regs.gc[0x03] >> 3) & 0x03u;
    uint8_t rot = ror8(val, g_vv.regs.gc[0x03] & 0x07u);
    if (mode == 3u)
        bmask &= rot;

    uint32_t src;
    if (mode == 2u) {
        src = g_expand4[val & 0x0Fu];
    } else if (mode == 3u) {
        src = g_expand4[g_vv.regs.gc[0x00] & 0x0Fu];
    } else {
        uint32_t sr_en  = g_expand4[g_vv.regs.gc[0x01] & 0x0Fu];
        uint32_t sr_val = g_expand4[g_vv.regs.gc[0x00] & 0x0Fu];
        uint32_t rep    = (uint32_t)rot * 0x01010101u;
        src = (sr_val & sr_en) | (rep & ~sr_en);
    }

    uint32_t res     = apply_alu32(src, latch, fn);
    uint32_t bmask32 = (uint32_t)bmask * 0x01010101u;
    uint32_t out     = (res & bmask32) | (latch & ~bmask32);
    g_vram[off] = (g_vram[off] & ~pmask) | (out & pmask);
    g_vv.sync.vram_dirty = 1u;
}

/* --- #PF V86 Instruction Decoder & Safe Guest Memory Accessors --- */

enum seg_id { SEG_DEF = 0, SEG_ES, SEG_CS, SEG_SS, SEG_DS, SEG_FS, SEG_GS };

static uint32_t seg_base_val(struct Client_Reg_Struc *pcl, enum seg_id s) {
    switch (s) {
    case SEG_ES: return (uint32_t)pcl->Client_ES << 4;
    case SEG_CS: return (uint32_t)pcl->Client_CS << 4;
    case SEG_SS: return (uint32_t)pcl->Client_SS << 4;
    case SEG_FS: return (uint32_t)pcl->Client_FS << 4;
    case SEG_GS: return (uint32_t)pcl->Client_GS << 4;
    case SEG_DS:
    default:     return (uint32_t)pcl->Client_DS << 4;
    }
}

static uint32_t *reg32_ptr(struct Client_Reg_Struc *pcl, uint8_t idx) {
    switch (idx & 7u) {
    case 0: return &pcl->Client_EAX;
    case 1: return &pcl->Client_ECX;
    case 2: return &pcl->Client_EDX;
    case 3: return &pcl->Client_EBX;
    case 4: return &pcl->Client_ESP;
    case 5: return &pcl->Client_EBP;
    case 6: return &pcl->Client_ESI;
    case 7: return &pcl->Client_EDI;
    }
    return &pcl->Client_EAX;
}

static uint32_t get_reg(struct Client_Reg_Struc *pcl, uint8_t idx, uint8_t size) {
    if (size == 1u) {
        uint32_t v = *reg32_ptr(pcl, idx & 3u);
        return (idx & 4u) ? ((v >> 8) & 0xFFu) : (v & 0xFFu);
    }
    uint32_t v = *reg32_ptr(pcl, idx);
    return (size == 2u) ? (v & 0xFFFFu) : v;
}

static void set_reg(struct Client_Reg_Struc *pcl, uint8_t idx, uint8_t size, uint32_t val) {
    if (size == 1u) {
        uint32_t *p = reg32_ptr(pcl, idx & 3u);
        if (idx & 4u)
            *p = (*p & ~0xFF00u) | ((val & 0xFFu) << 8);
        else
            *p = (*p & ~0x00FFu) | (val & 0xFFu);
    } else if (size == 2u) {
        uint32_t *p = reg32_ptr(pcl, idx);
        *p = (*p & ~0xFFFFu) | (val & 0xFFFFu);
    } else {
        *reg32_ptr(pcl, idx) = val;
    }
}

static inline int is_trapped_vga_addr(uint32_t lin, uint32_t *out_off) {
    if (g_vv.planar_trapped && lin >= 0xA0000u && lin < 0xB0000u) {
        *out_off = lin - 0xA0000u;
        return 1;
    }
    if (g_vv.b8_trapped && lin >= 0xB8000u && lin < 0xC0000u) {
        *out_off = lin - 0xB8000u;
        return 1;
    }
    if (g_vv.b0_trapped && lin >= 0xB0000u && lin < 0xB8000u) {
        *out_off = lin - 0xB0000u;
        return 1;
    }
    return 0;
}

static uint32_t emu_read(uint32_t lin, uint8_t size) {
    uint32_t res = 0u;
    for (uint8_t i = 0; i < size; i++) {
        uint32_t a = lin + i;
        uint32_t poff;
        uint8_t b = is_trapped_vga_addr(a, &poff)
                  ? vga_planar_read8(poff)
                  : *(volatile uint8_t *)a;
        res |= ((uint32_t)b) << (i * 8u);
    }
    return res;
}

static void emu_write(uint32_t lin, uint8_t size, uint32_t val) {
    for (uint8_t i = 0; i < size; i++) {
        uint32_t a = lin + i;
        uint8_t b = (uint8_t)((val >> (i * 8u)) & 0xFFu);
        uint32_t poff;
        if (is_trapped_vga_addr(a, &poff))
            vga_planar_write8(poff, b);
        else
            *(volatile uint8_t *)a = b;
    }
}

/*
 * Safe V86 `seg:off` byte accessors for Ring-0 INT 10h handlers:
 *   Wraps 16-bit offsets modulo 64 KB (matching 8086/V86 segment wrap) and routes
 *   trapped `P_PRES=0` VGA apertures through `vga_planar_read8/write8` so passing
 *   a buffer inside or straddling `0xA0000` never raises a Ring-0 kernel `#PF`.
 */
static inline uint8_t lin_read8(uint32_t lin) {
    return (uint8_t)emu_read(lin, 1u);
}

static inline void lin_write8(uint32_t lin, uint8_t val) {
    emu_write(lin, 1u, val);
}

static inline void lin_write16(uint32_t lin, uint16_t val) {
    lin_write8(lin, (uint8_t)(val & 0xFFu));
    lin_write8(lin + 1u, (uint8_t)(val >> 8));
}

static inline void lin_write32(uint32_t lin, uint32_t val) {
    lin_write16(lin, (uint16_t)(val & 0xFFFFu));
    lin_write16(lin + 2u, (uint16_t)(val >> 16));
}

static void lin_write_str(uint32_t lin, const char *s, uint32_t max_bytes) {
    uint32_t i = 0u;
    while (i + 1u < max_bytes && s[i]) {
        lin_write8(lin + i, (uint8_t)s[i]);
        i++;
    }
    if (max_bytes > 0u)
        lin_write8(lin + i, 0u);
}

static inline uint32_t norm_far_ptr(uint16_t seg, uint16_t off, uint16_t add) {
    uint32_t lin = ((uint32_t)seg << 4) + (uint32_t)off + (uint32_t)add;
    return (((lin >> 4) & 0xFFFFu) << 16) | (lin & 0x0Fu);
}

static inline uint8_t guest_read8(uint16_t seg, uint16_t off) {
    return (uint8_t)emu_read(((uint32_t)seg << 4) + off, 1u);
}

static inline void guest_write8(uint16_t seg, uint16_t off, uint8_t val) {
    emu_write(((uint32_t)seg << 4) + off, 1u, val);
}

static inline uint8_t fetch_u8(uint32_t cs_base, uint32_t *ip_off) {
    uint8_t b = (uint8_t)emu_read(cs_base + ((*ip_off) & 0xFFFFu), 1u);
    *ip_off += 1u;
    return b;
}

static inline uint16_t fetch_u16(uint32_t cs_base, uint32_t *ip_off) {
    uint16_t lo = fetch_u8(cs_base, ip_off);
    uint16_t hi = fetch_u8(cs_base, ip_off);
    return (uint16_t)(lo | (hi << 8));
}

static inline uint32_t fetch_u32(uint32_t cs_base, uint32_t *ip_off) {
    uint32_t lo = fetch_u16(cs_base, ip_off);
    uint32_t hi = fetch_u16(cs_base, ip_off);
    return lo | (hi << 16);
}

static int decode_modrm_ea(struct Client_Reg_Struc *pcl, uint32_t cs_base, uint32_t *ip,
                           uint8_t addr32, enum seg_id seg_ovr, uint8_t modrm,
                           int *out_is_reg, uint8_t *out_rm, uint32_t *out_lin) {
    uint8_t mod = (modrm >> 6) & 3u;
    uint8_t rm  = modrm & 7u;
    *out_rm = rm;
    if (mod == 3u) {
        *out_is_reg = 1;
        return 1;
    }
    *out_is_reg = 0;
    enum seg_id def_seg = SEG_DS;
    uint32_t ea = 0u;

    if (!addr32) {
        uint16_t bx = (uint16_t)pcl->Client_EBX;
        uint16_t bp = (uint16_t)pcl->Client_EBP;
        uint16_t si = (uint16_t)pcl->Client_ESI;
        uint16_t di = (uint16_t)pcl->Client_EDI;
        if (mod == 0u && rm == 6u) {
            ea = fetch_u16(cs_base, ip);
        } else {
            uint16_t base = 0u;
            if      (rm == 0u) base = (uint16_t)(bx + si);
            else if (rm == 1u) base = (uint16_t)(bx + di);
            else if (rm == 2u) { base = (uint16_t)(bp + si); def_seg = SEG_SS; }
            else if (rm == 3u) { base = (uint16_t)(bp + di); def_seg = SEG_SS; }
            else if (rm == 4u) base = si;
            else if (rm == 5u) base = di;
            else if (rm == 6u) { base = bp; def_seg = SEG_SS; }
            else               base = bx;
            int16_t disp = 0;
            if (mod == 1u) disp = (int8_t)fetch_u8(cs_base, ip);
            else if (mod == 2u) disp = (int16_t)fetch_u16(cs_base, ip);
            ea = (uint16_t)(base + disp);
        }
    } else {
        if (rm == 4u) {
            uint8_t sib = fetch_u8(cs_base, ip);
            uint8_t ss  = (sib >> 6) & 3u;
            uint8_t idx = (sib >> 3) & 7u;
            uint8_t bas = sib & 7u;
            uint32_t base = 0u;
            if (bas == 5u && mod == 0u) {
                base = fetch_u32(cs_base, ip);
            } else {
                base = *reg32_ptr(pcl, bas);
                if (bas == 4u || bas == 5u) def_seg = SEG_SS;
            }
            uint32_t index = (idx == 4u) ? 0u : (*reg32_ptr(pcl, idx) << ss);
            int32_t disp = 0;
            if (mod == 1u) disp = (int8_t)fetch_u8(cs_base, ip);
            else if (mod == 2u) disp = (int32_t)fetch_u32(cs_base, ip);
            ea = base + index + (uint32_t)disp;
        } else if (mod == 0u && rm == 5u) {
            ea = fetch_u32(cs_base, ip);
        } else {
            uint32_t base = *reg32_ptr(pcl, rm);
            if (rm == 5u) def_seg = SEG_SS;
            int32_t disp = 0;
            if (mod == 1u) disp = (int8_t)fetch_u8(cs_base, ip);
            else if (mod == 2u) disp = (int32_t)fetch_u32(cs_base, ip);
            ea = base + (uint32_t)disp;
        }
    }

    enum seg_id seg = (seg_ovr != SEG_DEF) ? seg_ovr : def_seg;
    *out_lin = seg_base_val(pcl, seg) + ea;
    return 1;
}

/*
 * Native host-CPU ALU, shift/rotate, and double-precision shift helpers:
 *   Instead of manually synthesizing CF/PF/AF/ZF/SF/OF in C, execute the real x86
 *   instruction on general-purpose registers while touching ONLY the 6 unprivileged
 *   arithmetic status bits (`0x8D5`: OF|SF|ZF|AF|PF|CF), leaving Ring-0 IF/DF/IOPL
 *   untouched.
 */
#define X86_ALU_STEP(INSN) \
    __asm__ volatile( \
        "btl $0, %[fl]\n\t" \
        INSN "\n\t" \
        "pushfl\n\t" \
        "popl %[fl]" \
        : [d] "+a" (dst), [fl] "+d" (fl) \
        : [s] "c" (src) \
        : "cc")

static uint32_t alu_eval(uint8_t op, uint8_t size, uint32_t dst, uint32_t src,
                         uint32_t *eflags, int *write_back) {
    uint32_t fl = *eflags & 1u;
    *write_back = ((op & 7u) != 7u);

    switch (((op & 7u) << 2) | (size >> 1)) {
    case (0u << 2) | 0u: X86_ALU_STEP("addb %b[s], %b[d]"); break;
    case (0u << 2) | 1u: X86_ALU_STEP("addw %w[s], %w[d]"); break;
    case (0u << 2) | 2u: X86_ALU_STEP("addl %k[s], %k[d]"); break;
    case (1u << 2) | 0u: X86_ALU_STEP("orb  %b[s], %b[d]"); break;
    case (1u << 2) | 1u: X86_ALU_STEP("orw  %w[s], %w[d]"); break;
    case (1u << 2) | 2u: X86_ALU_STEP("orl  %k[s], %k[d]"); break;
    case (2u << 2) | 0u: X86_ALU_STEP("adcb %b[s], %b[d]"); break;
    case (2u << 2) | 1u: X86_ALU_STEP("adcw %w[s], %w[d]"); break;
    case (2u << 2) | 2u: X86_ALU_STEP("adcl %k[s], %k[d]"); break;
    case (3u << 2) | 0u: X86_ALU_STEP("sbbb %b[s], %b[d]"); break;
    case (3u << 2) | 1u: X86_ALU_STEP("sbbw %w[s], %w[d]"); break;
    case (3u << 2) | 2u: X86_ALU_STEP("sbbl %k[s], %k[d]"); break;
    case (4u << 2) | 0u: X86_ALU_STEP("andb %b[s], %b[d]"); break;
    case (4u << 2) | 1u: X86_ALU_STEP("andw %w[s], %w[d]"); break;
    case (4u << 2) | 2u: X86_ALU_STEP("andl %k[s], %k[d]"); break;
    case (5u << 2) | 0u: X86_ALU_STEP("subb %b[s], %b[d]"); break;
    case (5u << 2) | 1u: X86_ALU_STEP("subw %w[s], %w[d]"); break;
    case (5u << 2) | 2u: X86_ALU_STEP("subl %k[s], %k[d]"); break;
    case (6u << 2) | 0u: X86_ALU_STEP("xorb %b[s], %b[d]"); break;
    case (6u << 2) | 1u: X86_ALU_STEP("xorw %w[s], %w[d]"); break;
    case (6u << 2) | 2u: X86_ALU_STEP("xorl %k[s], %k[d]"); break;
    default:
    case (7u << 2) | 0u: X86_ALU_STEP("cmpb %b[s], %b[d]"); break;
    case (7u << 2) | 1u: X86_ALU_STEP("cmpw %w[s], %w[d]"); break;
    case (7u << 2) | 2u: X86_ALU_STEP("cmpl %k[s], %k[d]"); break;
    }

    *eflags = (*eflags & ~0x8D5u) | (fl & 0x8D5u);
    uint32_t mask = (size == 1u) ? 0xFFu : ((size == 2u) ? 0xFFFFu : 0xFFFFFFFFu);
    return dst & mask;
}

#define X86_SHIFT_STEP(INSN) \
    __asm__ volatile( \
        "pushfl\n\t" \
        "popl %%edx\n\t" \
        "andl $~0x8D5, %%edx\n\t" \
        "orl %[gfl], %%edx\n\t" \
        "pushl %%edx\n\t" \
        "popfl\n\t" \
        INSN "\n\t" \
        "pushfl\n\t" \
        "popl %[gfl]" \
        : [v] "+a" (val), [gfl] "+r" (guest_fl) \
        : [c] "c" (cnt) \
        : "edx", "cc")

static uint32_t shift_eval(uint8_t subop, uint8_t size, uint32_t val, uint8_t cnt, uint32_t *eflags) {
    uint32_t guest_fl = *eflags & 0x8D5u;
    if (subop == 6u) subop = 4u; /* SAL == SHL */

    switch (((subop & 7u) << 2) | (size >> 1)) {
    case (0u << 2) | 0u: X86_SHIFT_STEP("rolb %%cl, %b[v]"); break;
    case (0u << 2) | 1u: X86_SHIFT_STEP("rolw %%cl, %w[v]"); break;
    case (0u << 2) | 2u: X86_SHIFT_STEP("roll %%cl, %k[v]"); break;
    case (1u << 2) | 0u: X86_SHIFT_STEP("rorb %%cl, %b[v]"); break;
    case (1u << 2) | 1u: X86_SHIFT_STEP("rorw %%cl, %w[v]"); break;
    case (1u << 2) | 2u: X86_SHIFT_STEP("rorl %%cl, %k[v]"); break;
    case (2u << 2) | 0u: X86_SHIFT_STEP("rclb %%cl, %b[v]"); break;
    case (2u << 2) | 1u: X86_SHIFT_STEP("rclw %%cl, %w[v]"); break;
    case (2u << 2) | 2u: X86_SHIFT_STEP("rcll %%cl, %k[v]"); break;
    case (3u << 2) | 0u: X86_SHIFT_STEP("rcrb %%cl, %b[v]"); break;
    case (3u << 2) | 1u: X86_SHIFT_STEP("rcrw %%cl, %w[v]"); break;
    case (3u << 2) | 2u: X86_SHIFT_STEP("rcrl %%cl, %k[v]"); break;
    case (4u << 2) | 0u: X86_SHIFT_STEP("shlb %%cl, %b[v]"); break;
    case (4u << 2) | 1u: X86_SHIFT_STEP("shlw %%cl, %w[v]"); break;
    case (4u << 2) | 2u: X86_SHIFT_STEP("shll %%cl, %k[v]"); break;
    case (5u << 2) | 0u: X86_SHIFT_STEP("shrb %%cl, %b[v]"); break;
    case (5u << 2) | 1u: X86_SHIFT_STEP("shrw %%cl, %w[v]"); break;
    case (5u << 2) | 2u: X86_SHIFT_STEP("shrl %%cl, %k[v]"); break;
    default:
    case (7u << 2) | 0u: X86_SHIFT_STEP("sarb %%cl, %b[v]"); break;
    case (7u << 2) | 1u: X86_SHIFT_STEP("sarw %%cl, %w[v]"); break;
    case (7u << 2) | 2u: X86_SHIFT_STEP("sarl %%cl, %k[v]"); break;
    }

    *eflags = (*eflags & ~0x8D5u) | (guest_fl & 0x8D5u);
    uint32_t mask = (size == 1u) ? 0xFFu : ((size == 2u) ? 0xFFFFu : 0xFFFFFFFFu);
    return val & mask;
}

#define X86_SHLD_STEP(INSN) \
    __asm__ volatile( \
        "pushfl\n\t" \
        "popl %%edx\n\t" \
        "andl $~0x8D5, %%edx\n\t" \
        "orl %[gfl], %%edx\n\t" \
        "pushl %%edx\n\t" \
        "popfl\n\t" \
        INSN "\n\t" \
        "pushfl\n\t" \
        "popl %[gfl]" \
        : [d] "+a" (dst), [gfl] "+r" (guest_fl) \
        : [s] "b" (src), [c] "c" (cnt) \
        : "edx", "cc")

static uint32_t shld_eval(int is_right, uint8_t wsize, uint32_t dst, uint32_t src,
                          uint8_t cnt, uint32_t *eflags) {
    uint32_t guest_fl = *eflags & 0x8D5u;
    if (!is_right) {
        if (wsize == 2u) X86_SHLD_STEP("shldw %%cl, %w[s], %w[d]");
        else             X86_SHLD_STEP("shldl %%cl, %k[s], %k[d]");
    } else {
        if (wsize == 2u) X86_SHLD_STEP("shrdw %%cl, %w[s], %w[d]");
        else             X86_SHLD_STEP("shrdl %%cl, %k[s], %k[d]");
    }
    *eflags = (*eflags & ~0x8D5u) | (guest_fl & 0x8D5u);
    return (wsize == 2u) ? (dst & 0xFFFFu) : dst;
}

static int pf_unhandled(struct Client_Reg_Struc *pcl, uint8_t op, uint8_t op2) {
    g_pf_unhandled_cnt++;
    g_pf_last_csip = ((uint32_t)pcl->Client_CS << 16) | (pcl->Client_EIP & 0xFFFFu);
    g_pf_last_op   = ((uint32_t)op << 8) | op2;
    return 0;
}

int vv_pf_handler(struct Client_Reg_Struc *pcl, uint32_t cr2) {
    uint32_t dummy_off;
    if (!g_vv.virt_active || !is_trapped_vga_addr(cr2, &dummy_off))
        return 0;

    uint32_t cs_base = ((uint32_t)pcl->Client_CS) << 4;
    uint32_t ip  = pcl->Client_EIP & 0xFFFFu;

    uint8_t op32 = 0u, addr32 = 0u, rep = 0u;
    enum seg_id seg = SEG_DEF;

    for (int p = 0; p < 12; p++) {
        uint8_t b = fetch_u8(cs_base, &ip);
        if      (b == 0x66u) op32 = 1u;
        else if (b == 0x67u) addr32 = 1u;
        else if (b == 0x26u) seg = SEG_ES;
        else if (b == 0x2Eu) seg = SEG_CS;
        else if (b == 0x36u) seg = SEG_SS;
        else if (b == 0x3Eu) seg = SEG_DS;
        else if (b == 0x64u) seg = SEG_FS;
        else if (b == 0x65u) seg = SEG_GS;
        else if (b == 0xF2u) rep = 2u;
        else if (b == 0xF3u) rep = 1u;
        else if (b == 0xF0u) { }
        else { ip--; break; }
    }

    uint8_t op = fetch_u8(cs_base, &ip);
    uint8_t op2 = 0u;
    if (op == 0x0Fu)
        op2 = fetch_u8(cs_base, &ip);
    uint8_t wsize = op32 ? 4u : 2u;
    uint8_t size  = (op & 1u) ? wsize : 1u;

    /* 0F two-byte instructions touching VGA memory (MOVZX/MOVSX, BT*, SHLD/SHRD, BSF/BSR) */
    if (op == 0x0Fu) {
        uint8_t modrm = fetch_u8(cs_base, &ip);
        uint8_t reg   = (modrm >> 3) & 7u;
        int is_reg = 0;
        uint8_t rm = 0u;
        uint32_t lin = 0u;
        decode_modrm_ea(pcl, cs_base, &ip, addr32, seg, modrm, &is_reg, &rm, &lin);
        if (is_reg) return pf_unhandled(pcl, op, op2);

        if (op2 == 0xB6u || op2 == 0xB7u || op2 == 0xBEu || op2 == 0xBFu) {
            uint8_t msize = (op2 & 1u) ? 2u : 1u;
            uint32_t val = emu_read(lin, msize);
            if (op2 >= 0xBEu) {
                val = (msize == 1u) ? (uint32_t)(int32_t)(int8_t)(val & 0xFFu)
                                    : (uint32_t)(int32_t)(int16_t)(val & 0xFFFFu);
            }
            set_reg(pcl, reg, wsize, val);
            pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
            return 1;
        }
        if (op2 == 0xBCu || op2 == 0xBDu) { /* BSF / BSR */
            uint32_t mask = (wsize == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
            uint32_t val = emu_read(lin, wsize) & mask;
            if (val == 0u) {
                pcl->Client_EFlags |= 0x40u;
            } else {
                pcl->Client_EFlags &= ~0x40u;
                uint32_t bit = (op2 == 0xBCu)
                             ? (uint32_t)__builtin_ctz(val)
                             : (31u - (uint32_t)__builtin_clz(val));
                set_reg(pcl, reg, wsize, bit);
            }
            pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
            return 1;
        }
        if (op2 == 0xA3u || op2 == 0xABu || op2 == 0xB3u || op2 == 0xBBu || op2 == 0xBAu) {
            uint8_t bt_op;
            int32_t bit_idx;
            if (op2 == 0xBAu) {
                if (reg < 4u) return pf_unhandled(pcl, op, op2);
                bt_op = reg - 4u; /* 0=BT, 1=BTS, 2=BTR, 3=BTC */
                bit_idx = (int32_t)(fetch_u8(cs_base, &ip) & ((wsize * 8u) - 1u));
            } else {
                bt_op = (op2 == 0xA3u) ? 0u : ((op2 == 0xABu) ? 1u : ((op2 == 0xB3u) ? 2u : 3u));
                uint32_t rv = get_reg(pcl, reg, wsize);
                bit_idx = (wsize == 2u) ? (int32_t)(int16_t)(rv & 0xFFFFu) : (int32_t)rv;
            }
            int32_t byte_off = (bit_idx >= 0) ? (bit_idx >> 3) : -(((-bit_idx) + 7) >> 3);
            uint8_t bit_mask = (uint8_t)(1u << (bit_idx & 7));
            uint32_t baddr = (uint32_t)((int32_t)lin + byte_off);
            uint8_t bval = (uint8_t)emu_read(baddr, 1u);
            if (bval & bit_mask) pcl->Client_EFlags |= 1u;
            else                 pcl->Client_EFlags &= ~1u;
            if (bt_op == 1u)      emu_write(baddr, 1u, (uint32_t)(bval | bit_mask));
            else if (bt_op == 2u) emu_write(baddr, 1u, (uint32_t)(bval & (uint8_t)~bit_mask));
            else if (bt_op == 3u) emu_write(baddr, 1u, (uint32_t)(bval ^ bit_mask));
            pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
            return 1;
        }
        if (op2 >= 0x90u && op2 <= 0x9Fu) { /* SETcc r/m8 */
            uint32_t fl = pcl->Client_EFlags;
            uint32_t cf = (fl >> 0) & 1u;
            uint32_t pf = (fl >> 2) & 1u;
            uint32_t zf = (fl >> 6) & 1u;
            uint32_t sf = (fl >> 7) & 1u;
            uint32_t of = (fl >> 11) & 1u;
            uint32_t cond = 0u;
            switch ((op2 >> 1) & 7u) {
            case 0u: cond = of; break;
            case 1u: cond = cf; break;
            case 2u: cond = zf; break;
            case 3u: cond = cf | zf; break;
            case 4u: cond = sf; break;
            case 5u: cond = pf; break;
            case 6u: cond = sf ^ of; break;
            default: cond = zf | (sf ^ of); break;
            }
            if (op2 & 1u) cond ^= 1u;
            emu_write(lin, 1u, cond);
            pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
            return 1;
        }
        if (op2 == 0xA4u || op2 == 0xA5u || op2 == 0xACu || op2 == 0xADu) {
            uint8_t cnt = ((op2 & 1u) == 0u) ? fetch_u8(cs_base, &ip) : (uint8_t)(pcl->Client_ECX & 0xFFu);
            uint32_t dst = emu_read(lin, wsize);
            uint32_t src = get_reg(pcl, reg, wsize);
            dst = shld_eval(op2 >= 0xACu, wsize, dst, src, cnt, &pcl->Client_EFlags);
            emu_write(lin, wsize, dst);
            pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
            return 1;
        }
        return pf_unhandled(pcl, op, op2);
    }

    /* XLATB (D7): AL = [seg:(BX/EBX + AL)] */
    if (op == 0xD7u) {
        enum seg_id xseg = (seg != SEG_DEF) ? seg : SEG_DS;
        uint32_t amask = addr32 ? 0xFFFFFFFFu : 0xFFFFu;
        uint32_t ea = ((addr32 ? pcl->Client_EBX : (pcl->Client_EBX & 0xFFFFu))
                     + (pcl->Client_EAX & 0xFFu)) & amask;
        set_reg(pcl, 0u, 1u, emu_read(seg_base_val(pcl, xseg) + ea, 1u));
        pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
        return 1;
    }

    /* String instructions: MOVS (A4/A5), CMPS (A6/A7), STOS (AA/AB), LODS (AC/AD), SCAS (AE/AF) */
    if (op >= 0xA4u && op <= 0xAFu && op != 0xA8u && op != 0xA9u) {
        enum seg_id src_seg = (seg != SEG_DEF) ? seg : SEG_DS;
        uint32_t sbase = seg_base_val(pcl, src_seg);
        uint32_t ebase = seg_base_val(pcl, SEG_ES);
        int32_t step = (pcl->Client_EFlags & 0x400u) ? -(int32_t)size : (int32_t)size;
        uint32_t count = rep ? (addr32 ? pcl->Client_ECX : (pcl->Client_ECX & 0xFFFFu)) : 1u;
        uint32_t amask = addr32 ? 0xFFFFFFFFu : 0xFFFFu;
        uint32_t si = pcl->Client_ESI & amask;
        uint32_t di = pcl->Client_EDI & amask;
        int fast_done = 0;

        /* Fast path: non-overlapping forward REP MOVSB in sequential Write Mode 1 across 0xA0000..0xAFFFF
           (handles both DS=ES=0xA000 and paragraph-offset segments such as 0xA400 -> 0xA000) */
        if (op == 0xA4u && step > 0 && count > 0u && g_vv.planar_trapped &&
            (g_vv.regs.gc[0x05] & 0x13u) == 0x01u &&
            (g_vv.regs.seq[0x04] & 0x0Cu) == 0x04u &&
            (addr32 || (si + count <= 0x10000u && di + count <= 0x10000u))) {
            uint32_t slin = sbase + si;
            uint32_t dlin = ebase + di;
            if (slin >= 0xA0000u && dlin >= 0xA0000u &&
                count <= 0xB0000u - slin && count <= 0xB0000u - dlin &&
                (dlin + count <= slin || slin + count <= dlin)) {
                uint32_t soff = slin - 0xA0000u;
                uint32_t doff = dlin - 0xA0000u;
                uint8_t wm = g_vv.regs.seq[0x02] & 0x0Fu;
                if (wm == 0x0Fu) {
                    mem_copy(&g_vram[doff], &g_vram[soff], count << 2);
                } else if (wm != 0u) {
                    uint32_t pmask = g_expand4[wm];
                    for (uint32_t i = 0; i < count; i++)
                        g_vram[doff + i] = (g_vram[doff + i] & ~pmask) | (g_vram[soff + i] & pmask);
                }
                g_vv.regs.latch32 = g_vram[soff + count - 1u];
                si = (si + count) & amask;
                di = (di + count) & amask;
                g_vv.sync.vram_dirty = 1u;
                if ((wm & 4u) && is_text_mode())
                    g_vv.sync.force_redraw = 1u;
                fast_done = 1;
            }
        }

        if (!fast_done) for (uint32_t i = 0; i < count; i++) {
            if (op == 0xA4u || op == 0xA5u) {
                uint32_t v = emu_read(sbase + si, size);
                emu_write(ebase + di, size, v);
                si = (si + (uint32_t)step) & amask;
                di = (di + (uint32_t)step) & amask;
            } else if (op == 0xAAu || op == 0xABu) {
                emu_write(ebase + di, size, pcl->Client_EAX);
                di = (di + (uint32_t)step) & amask;
            } else if (op == 0xACu || op == 0xADu) {
                uint32_t v = emu_read(sbase + si, size);
                set_reg(pcl, 0u, size, v);
                si = (si + (uint32_t)step) & amask;
            } else if (op == 0xA6u || op == 0xA7u) {
                uint32_t v1 = emu_read(sbase + si, size);
                uint32_t v2 = emu_read(ebase + di, size);
                int wb = 0;
                alu_eval(7u, size, v1, v2, &pcl->Client_EFlags, &wb);
                si = (si + (uint32_t)step) & amask;
                di = (di + (uint32_t)step) & amask;
                if (rep == 1u && !(pcl->Client_EFlags & 0x40u)) { count = i + 1u; break; }
                if (rep == 2u &&  (pcl->Client_EFlags & 0x40u)) { count = i + 1u; break; }
            } else {
                uint32_t v2 = emu_read(ebase + di, size);
                int wb = 0;
                alu_eval(7u, size, pcl->Client_EAX, v2, &pcl->Client_EFlags, &wb);
                di = (di + (uint32_t)step) & amask;
                if (rep == 1u && !(pcl->Client_EFlags & 0x40u)) { count = i + 1u; break; }
                if (rep == 2u &&  (pcl->Client_EFlags & 0x40u)) { count = i + 1u; break; }
            }
        }
        if (op == 0xA4u || op == 0xA5u || op == 0xACu || op == 0xADu || op == 0xA6u || op == 0xA7u) {
            if (addr32) pcl->Client_ESI = si;
            else pcl->Client_ESI = (pcl->Client_ESI & ~0xFFFFu) | si;
        }
        if (op != 0xACu && op != 0xADu) {
            if (addr32) pcl->Client_EDI = di;
            else pcl->Client_EDI = (pcl->Client_EDI & ~0xFFFFu) | di;
        }
        if (rep) {
            uint32_t rem = (addr32 ? pcl->Client_ECX : (pcl->Client_ECX & 0xFFFFu)) - count;
            if (addr32) pcl->Client_ECX = rem;
            else pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | (rem & 0xFFFFu);
        }
        pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
        return 1;
    }

    /* MOV moffs <-> AL/AX/EAX (A0..A3) */
    if (op >= 0xA0u && op <= 0xA3u) {
        uint32_t ea = addr32 ? fetch_u32(cs_base, &ip) : fetch_u16(cs_base, &ip);
        uint32_t lin = seg_base_val(pcl, (seg != SEG_DEF) ? seg : SEG_DS) + ea;
        if (op <= 0xA1u)
            set_reg(pcl, 0u, size, emu_read(lin, size));
        else
            emu_write(lin, size, pcl->Client_EAX);
        pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
        return 1;
    }

    /* ModR/M instructions */
    uint8_t modrm = fetch_u8(cs_base, &ip);
    uint8_t reg   = (modrm >> 3) & 7u;
    int is_reg = 0;
    uint8_t rm = 0u;
    uint32_t lin = 0u;
    decode_modrm_ea(pcl, cs_base, &ip, addr32, seg, modrm, &is_reg, &rm, &lin);
    if (is_reg)
        return pf_unhandled(pcl, op, 0u);

    if (op == 0x88u || op == 0x89u) {
        emu_write(lin, size, get_reg(pcl, reg, size));
    } else if (op == 0x8Au || op == 0x8Bu) {
        set_reg(pcl, reg, size, emu_read(lin, size));
    } else if (op == 0xC6u || op == 0xC7u) {
        uint32_t imm = (size == 1u) ? fetch_u8(cs_base, &ip)
                     : ((size == 2u) ? fetch_u16(cs_base, &ip) : fetch_u32(cs_base, &ip));
        emu_write(lin, size, imm);
    } else if (op == 0x86u || op == 0x87u) {
        uint32_t oldm = emu_read(lin, size);
        uint32_t oldr = get_reg(pcl, reg, size);
        emu_write(lin, size, oldr);
        set_reg(pcl, reg, size, oldm);
    } else if ((op <= 0x3Bu) && ((op & 7u) <= 3u)) {
        uint8_t alu_op = (op >> 3) & 7u;
        uint32_t oldm = emu_read(lin, size);
        uint32_t rval = get_reg(pcl, reg, size);
        int wb = 0;
        if ((op & 2u) == 0u) {
            uint32_t res = alu_eval(alu_op, size, oldm, rval, &pcl->Client_EFlags, &wb);
            if (wb) emu_write(lin, size, res);
        } else {
            uint32_t res = alu_eval(alu_op, size, rval, oldm, &pcl->Client_EFlags, &wb);
            if (wb) set_reg(pcl, reg, size, res);
        }
    } else if (op >= 0x80u && op <= 0x83u) {
        uint32_t imm = (op == 0x83u) ? (uint32_t)(int32_t)(int8_t)fetch_u8(cs_base, &ip)
                     : ((size == 1u) ? fetch_u8(cs_base, &ip)
                     : ((size == 2u) ? fetch_u16(cs_base, &ip) : fetch_u32(cs_base, &ip)));
        if (op == 0x82u) size = 1u;
        uint32_t oldm = emu_read(lin, size);
        int wb = 0;
        uint32_t res = alu_eval(reg, size, oldm, imm, &pcl->Client_EFlags, &wb);
        if (wb) emu_write(lin, size, res);
    } else if (op == 0x84u || op == 0x85u) {
        uint32_t oldm = emu_read(lin, size);
        int wb = 0;
        alu_eval(4u, size, oldm, get_reg(pcl, reg, size), &pcl->Client_EFlags, &wb);
    } else if (op == 0xF6u || op == 0xF7u) {
        if (reg <= 1u) {
            uint32_t imm = (size == 1u) ? fetch_u8(cs_base, &ip)
                         : ((size == 2u) ? fetch_u16(cs_base, &ip) : fetch_u32(cs_base, &ip));
            int wb = 0;
            alu_eval(4u, size, emu_read(lin, size), imm, &pcl->Client_EFlags, &wb);
        } else if (reg == 2u) {
            emu_write(lin, size, ~emu_read(lin, size));
        } else if (reg == 3u) {
            int wb = 0;
            uint32_t res = alu_eval(5u, size, 0u, emu_read(lin, size), &pcl->Client_EFlags, &wb);
            emu_write(lin, size, res);
        } else {
            return pf_unhandled(pcl, op, reg);
        }
    } else if (op == 0xC0u || op == 0xC1u || (op >= 0xD0u && op <= 0xD3u)) {
        uint8_t cnt = (op <= 0xC1u) ? fetch_u8(cs_base, &ip)
                    : ((op & 2u) ? (uint8_t)(pcl->Client_ECX & 0xFFu) : 1u);
        uint32_t v = shift_eval(reg, size, emu_read(lin, size), cnt, &pcl->Client_EFlags);
        emu_write(lin, size, v);
    } else if (op == 0x8Fu && reg == 0u) {
        uint16_t sp = (uint16_t)(pcl->Client_ESP & 0xFFFFu);
        uint32_t val = emu_read(((uint32_t)pcl->Client_SS << 4) + sp, wsize);
        pcl->Client_ESP = (pcl->Client_ESP & ~0xFFFFu) | (uint16_t)(sp + wsize);
        emu_write(lin, wsize, val);
    } else if (op == 0xFEu || op == 0xFFu) {
        if (reg <= 1u) {
            uint32_t saved_cf = pcl->Client_EFlags & 1u;
            int wb = 0;
            uint32_t res = alu_eval((reg == 0u) ? 0u : 5u, size, emu_read(lin, size), 1u,
                                    &pcl->Client_EFlags, &wb);
            pcl->Client_EFlags = (pcl->Client_EFlags & ~1u) | saved_cf;
            emu_write(lin, size, res);
        } else if (op == 0xFFu && reg == 6u) {
            uint32_t val = emu_read(lin, wsize);
            uint16_t sp = (uint16_t)((pcl->Client_ESP & 0xFFFFu) - wsize);
            pcl->Client_ESP = (pcl->Client_ESP & ~0xFFFFu) | sp;
            emu_write(((uint32_t)pcl->Client_SS << 4) + sp, wsize, val);
        } else {
            return pf_unhandled(pcl, op, reg);
        }
    } else {
        return pf_unhandled(pcl, op, 0u);
    }

    pcl->Client_EIP = (pcl->Client_EIP & ~0xFFFFu) | (ip & 0xFFFFu);
    return 1;
}

/* --- Software VGA I/O Port Virtualizer (0x3B4..0x3DF) --- */

static void write_ac_reg(uint8_t idx, uint8_t val, int from_port) {
    if (idx >= 24u)
        return;
    uint8_t prev = g_vv.regs.ac[idx];
    g_vv.regs.ac[idx] = val;
    if (idx < 16u || idx == 0x12u || idx == 0x14u) {
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
    }
    if (idx == 0x10u && prev != val) {
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
        sync_geom_and_mapping();
    } else if (idx == 0x13u) {
        if (prev != val)
            g_vv.sync.vram_dirty = 1u;
        if (from_port) {
            if ((val & 0x0Fu) != 0u || g_vv.sync.has_vsync_poll)
                g_vv.sync.uses_pel_pan = 1u;
            /* Two-stage smooth scrollers write CRTC 0x0C/0x0D before VBlank and AC13
               during VBlank; single-stage scrollers write both during VBlank. In graphics
               modes, flush immediately here. In text mode, refresh disp_start but keep
               vblank_pending armed through the post-VBlank settle window so paired AC13 +
               CRTC 0x08 2D scroll updates flush atomically on the same frame. */
            if (g_vv.sync.vblank_pending) {
                g_vv.sync.disp_start = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]);
                if (!is_text_mode()) {
                    g_vv.sync.vblank_pending = 0u;
                    if (!vsync70_mode_active() || vsync70_should_scanout(read_tsc()))
                        maybe_scanout_throttled(1);
                }
            }
        }
    }
}

static void vga_io_write8(uint16_t port, uint8_t val) {
    switch (port) {
    case 0x3C0u:
        if (g_vv.regs.ac_flip == 0u) {
            uint8_t prev_pas = g_vv.regs.ac_idx & 0x20u;
            g_vv.regs.ac_idx = val;
            g_vv.regs.ac_flip = 1u;
            if (prev_pas != (val & 0x20u)) {
                g_vv.sync.force_redraw = 1u;
                g_vv.sync.vram_dirty = 1u;
            }
        } else {
            write_ac_reg(g_vv.regs.ac_idx & 0x1Fu, val, 1);
            g_vv.regs.ac_flip = 0u;
            if ((g_vv.regs.ac_idx & 0x20u) == 0u && !g_vv.blanked_prev) {
                g_vv.sync.force_redraw = 1u;
                g_vv.sync.vram_dirty = 1u;
            }
        }
        break;
    case 0x3C2u:
        g_vv.regs.misc_out = val;
        break;
    case 0x3C3u:
        g_vv.regs.vga_enable = val;
        break;
    case 0x3C4u:
        g_vv.regs.seq_idx = val;
        break;
    case 0x3C5u: {
        uint8_t idx = g_vv.regs.seq_idx;
        if (idx <= 0x04u) {
            uint8_t prev = g_vv.regs.seq[idx];
            g_vv.regs.seq[idx] = val;
            if ((idx == 0x01u && ((prev ^ val) & 0x21u)) ||
                (idx == 0x03u && prev != val)) {
                g_vv.sync.force_redraw = 1u;
                g_vv.sync.vram_dirty = 1u;
            }
            if ((idx == 0x04u && ((prev ^ val) & 0x0Cu)) ||
                (idx == 0x02u && prev != val && is_text_mode()))
                sync_geom_and_mapping();
        } else if (idx == 0x08u) {
            /* Real VGA decodes 3-bit SR index so SR08 aliases SR00 (bits 1:0 R/W, default 0x03);
               use an isolated 2-bit shadow so Fastgraph's NCR-77C22 R/O SR08 probe fails cleanly
               without mutating SR00 or satisfying 4/8-bit SVGA extended-register probes. */
            g_vv.regs.seq_ext08 = val & 0x03u;
        }
        break;
    }
    case 0x3C6u:
        if (g_vv.regs.pel_mask != val) {
            g_vv.regs.pel_mask = val;
            g_vv.sync.pel_dirty = 1u;
            g_vv.sync.pal_dirty = 1u;
            g_dac_full_dirty = 1u;
        }
        break;
    case 0x3C7u:
        g_vv.regs.dac_ridx = val;
        g_vv.regs.dac_rcomp = 0u;
        g_vv.regs.dac_state = 3u; /* 11b = DAC in Read Mode */
        break;
    case 0x3C8u:
        g_vv.regs.dac_widx = val;
        g_vv.regs.dac_wcomp = 0u;
        g_vv.regs.dac_state = 0u; /* 00b = DAC in Write Mode */
        break;
    case 0x3C9u: {
        uint8_t widx = g_vv.regs.dac_widx;
        uint8_t wcomp = g_vv.regs.dac_wcomp;
        g_vv.dac[widx][wcomp] = val & 0x3Fu;
        wcomp++;
        if (wcomp >= 3u) {
            uint8_t r6 = g_vv.dac[widx][0];
            uint8_t g6 = g_vv.dac[widx][1];
            uint8_t b6 = g_vv.dac[widx][2];
            if (dac_set_entry(widx, r6, g6, b6))
                g_vv.sync.pal_dirty = 1u;
            hw_mirror_dac_entry(widx, r6, g6, b6);
            wcomp = 0u;
            g_vv.regs.dac_widx++;
        }
        g_vv.regs.dac_wcomp = wcomp;
        break;
    }
    case 0x3CEu:
        g_vv.regs.gc_idx = val;
        break;
    case 0x3CFu: {
        uint8_t idx = g_vv.regs.gc_idx;
        if (idx <= 0x08u) {
            uint8_t prev = g_vv.regs.gc[idx];
            g_vv.regs.gc[idx] = val;
            if ((idx == 0x06u && prev != val) ||
                (idx == 0x05u && ((prev ^ val) & 0x20u)) ||
                (idx == 0x04u && prev != val && is_text_mode()))
                sync_geom_and_mapping();
        }
        break;
    }
    case 0x3B4u:
        if ((g_vv.regs.misc_out & 0x01u) == 0u)
            g_vv.regs.crtc_idx = val;
        break;
    case 0x3D4u:
        if (g_vv.regs.misc_out & 0x01u)
            g_vv.regs.crtc_idx = val;
        break;
    case 0x3B5u:
    case 0x3D5u: {
        if ((port == 0x3B5u && (g_vv.regs.misc_out & 0x01u) != 0u) ||
            (port == 0x3D5u && (g_vv.regs.misc_out & 0x01u) == 0u))
            break;
        uint8_t idx = g_vv.regs.crtc_idx;
        if (idx > 0x18u)
            break;
        /* Enforce IBM VGA CRTC 0x11 bit 7 write-protection on CRTC 0x00..0x07
           (except CRTC 0x07 bit 4 = Line Compare bit 8, which stays writable) */
        if ((g_vv.regs.crtc[0x11] & 0x80u) != 0u && idx <= 0x07u) {
            if (idx < 0x07u)
                break;
            val = (uint8_t)((g_vv.regs.crtc[0x07] & ~0x10u) | (val & 0x10u));
        }
        uint8_t prev = g_vv.regs.crtc[idx];
        g_vv.regs.crtc[idx] = val;
        if ((idx == 0x01u || idx == 0x07u || idx == 0x09u ||
             idx == 0x12u || idx == 0x13u ||
             (idx == 0x14u && ((prev ^ val) & 0x40u)) ||
             (idx == 0x17u && ((prev ^ val) & 0x01u))) && prev != val) {
            if (idx == 0x09u || idx == 0x13u || idx == 0x14u || idx == 0x17u ||
                (idx == 0x07u && ((prev ^ val) & 0x10u)))
                g_vv.sync.force_redraw = 1u;
            sync_geom_and_mapping();
        } else if ((idx == 0x08u || idx == 0x0Au || idx == 0x0Bu ||
                    idx == 0x0Cu || idx == 0x0Du ||
                    idx == 0x0Eu || idx == 0x0Fu ||
                    idx == 0x14u || idx == 0x18u ||
                    (idx == 0x17u && ((prev ^ val) & 0x60u))) && prev != val) {
            if (idx == 0x14u || idx == 0x17u || idx == 0x18u)
                g_vv.sync.force_redraw = 1u;
            g_vv.sync.vram_dirty = 1u;
        }
        if (idx == 0x08u && is_text_mode()) {
            if ((val & 0x1Fu) != 0u || g_vv.sync.has_vsync_poll)
                g_vv.sync.uses_pel_pan = 1u;
            if (g_vv.sync.vblank_pending)
                g_vv.sync.disp_start = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]);
        }
        break;
    }
    case 0x3D9u:
        g_vv.regs.cga_color = val;
        if (is_cga_gfx_mode())
            sync_cga_ac_palette();
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
        break;
    case 0x3BAu:
        if ((g_vv.regs.misc_out & 0x01u) == 0u)
            g_vv.regs.feat_ctrl = val;
        break;
    case 0x3DAu:
        if (g_vv.regs.misc_out & 0x01u)
            g_vv.regs.feat_ctrl = val;
        break;
    default:
        break;
    }
}

static uint8_t vga_io_read8(uint16_t port) {
    switch (port) {
    case 0x3C0u:
        return g_vv.regs.ac_idx;
    case 0x3C1u:
        return ((g_vv.regs.ac_idx & 0x1Fu) < 24u) ? g_vv.regs.ac[g_vv.regs.ac_idx & 0x1Fu] : 0u;
    case 0x3C2u:
        return 0x10u; /* switch sense */
    case 0x3C3u:
        return g_vv.regs.vga_enable;
    case 0x3C4u:
        return g_vv.regs.seq_idx;
    case 0x3C5u:
        if (g_vv.regs.seq_idx <= 0x04u)
            return g_vv.regs.seq[g_vv.regs.seq_idx];
        return (g_vv.regs.seq_idx == 0x08u) ? g_vv.regs.seq_ext08 : 0u;
    case 0x3C6u:
        return g_vv.regs.pel_mask;
    case 0x3C7u:
        return g_vv.regs.dac_state;
    case 0x3C8u:
        return g_vv.regs.dac_widx;
    case 0x3C9u: {
        uint8_t v = g_vv.dac[g_vv.regs.dac_ridx][g_vv.regs.dac_rcomp];
        g_vv.regs.dac_rcomp++;
        if (g_vv.regs.dac_rcomp >= 3u) {
            g_vv.regs.dac_rcomp = 0u;
            g_vv.regs.dac_ridx++;
        }
        return v;
    }
    case 0x3CAu:
        return g_vv.regs.feat_ctrl;
    case 0x3CCu:
        return g_vv.regs.misc_out;
    case 0x3CEu:
        return g_vv.regs.gc_idx;
    case 0x3CFu:
        return (g_vv.regs.gc_idx <= 0x08u) ? g_vv.regs.gc[g_vv.regs.gc_idx] : 0u;
    case 0x3B4u:
        return ((g_vv.regs.misc_out & 0x01u) == 0u) ? g_vv.regs.crtc_idx : 0xFFu;
    case 0x3D4u:
        return (g_vv.regs.misc_out & 0x01u) ? g_vv.regs.crtc_idx : 0xFFu;
    case 0x3B5u:
        return ((g_vv.regs.misc_out & 0x01u) == 0u)
             ? ((g_vv.regs.crtc_idx <= 0x18u) ? g_vv.regs.crtc[g_vv.regs.crtc_idx] : 0u) : 0xFFu;
    case 0x3D5u:
        return (g_vv.regs.misc_out & 0x01u)
             ? ((g_vv.regs.crtc_idx <= 0x18u) ? g_vv.regs.crtc[g_vv.regs.crtc_idx] : 0u) : 0xFFu;
    case 0x3D9u:
        return g_vv.regs.cga_color;
    case 0x3BAu:
    case 0x3DAu: {
        if ((port == 0x3BAu && (g_vv.regs.misc_out & 0x01u) != 0u) ||
            (port == 0x3DAu && (g_vv.regs.misc_out & 0x01u) == 0u))
            return 0xFFu;
        if (g_vv.regs.ac_flip != 0u) {
            g_vv.regs.ac_flip = 0u;
            if ((g_vv.regs.ac_idx & 0x20u) == 0u && !g_vv.blanked_prev) {
                g_vv.sync.force_redraw = 1u;
                g_vv.sync.vram_dirty = 1u;
            }
        }
        if (vsync70_mode_active()) {
            uint64_t now = read_tsc();
            uint16_t bda_tick = bda_read16(0x46Cu);
            if (!g_tsc_calibrated)
                tsc_calib_update(now, bda_tick);
            uint64_t p = (uint64_t)g_vsync70_cycles;
            uint64_t w = p >> 5;
            if (w < 40000ULL)
                w = 40000ULL;
            uint8_t vs = 0u;
            if (g_v70_next_tsc == 0ULL) {
                g_v70_next_tsc   = now + (p >> 2);
                g_v70_vb_end_tsc = now;
                vs = 0u;
            } else if (now < g_v70_vb_end_tsc) {
                vs = 1u;
            } else if (now >= g_v70_next_tsc) {
                if (g_vv.sync.prev_vsync != 0u) {
                    vs = 0u;
                } else {
                    if ((now - g_v70_next_tsc) > (p * 3ULL))
                        g_v70_next_tsc = now + p;
                    else
                        g_v70_next_tsc += p;
                    g_v70_vb_end_tsc = now + w;
                    vs = 1u;
                }
            }
            uint8_t hw = vs ? 0x09u : (uint8_t)((now >> 10) & 1u);
            if (vs && !g_vv.sync.prev_vsync) {
                if (g_vv.sync.vblank_pending) {
                    g_vv.sync.vblank_pending = 0u;
                    if (vsync70_should_scanout(now))
                        maybe_scanout_throttled(1);
                }
                g_vv.sync.disp_start = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]);
                g_vv.sync.last_vsync_bda = bda_tick;
                g_vv.sync.has_vsync_poll = 1u;
                if (g_vv.sync.uses_pel_pan) {
                    g_vv.sync.vblank_arm_tsc = now;
                    g_vv.sync.vblank_pending = 1u;
                } else if (vsync70_should_scanout(now)) {
                    maybe_scanout_throttled(1);
                }
            } else if (!vs && g_vv.sync.vblank_pending) {
                if ((now - g_vv.sync.vblank_arm_tsc) >= 1500000ULL) {
                    g_vv.sync.vblank_pending = 0u;
                    if (vsync70_should_scanout(now))
                        maybe_scanout_throttled(1);
                }
            }
            g_vv.sync.prev_vsync = vs;
            return hw;
        }

        /* Physical Savage/CT_HIQV primary is locked to fixed refresh, so poll hardware 0x3DA */
        uint8_t hw = inb_hw(0x3DAu) & 0x09u;
        uint8_t vs = (hw & 0x08u) ? 1u : 0u;
        if (!g_tsc_calibrated)
            tsc_calib_update(read_tsc(), bda_read16(0x46Cu));
        if (vs && !g_vv.sync.prev_vsync) {
            if (g_vv.sync.vblank_pending) {
                g_vv.sync.vblank_pending = 0u;
                maybe_scanout_throttled(1);
            }
            g_vv.sync.disp_start = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]);
            g_vv.sync.last_vsync_bda = bda_read16(0x46Cu);
            g_vv.sync.has_vsync_poll = 1u;
            if (g_vv.sync.uses_pel_pan) {
                g_vv.sync.vblank_arm_tsc = read_tsc();
                g_vv.sync.vblank_pending = 1u;
            } else {
                maybe_scanout_throttled(1);
            }
        } else if (!vs && g_vv.sync.vblank_pending) {
            if ((read_tsc() - g_vv.sync.vblank_arm_tsc) >= 1500000ULL) {
                g_vv.sync.vblank_pending = 0u;
                maybe_scanout_throttled(1);
            }
        }
        g_vv.sync.prev_vsync = vs;
        return hw;
    }
    default:
        return 0xFFu;
    }
}

int vv_io_handler(struct Client_Reg_Struc *pcl, uint32_t io_type, uint16_t port, uint32_t *val_inout) {
    if (!g_vv.virt_active)
        return 0;

    int is_out = (io_type & IO_OUTPUT) != 0u;
    uint8_t width = (io_type & IO_DWORD) ? 4u : ((io_type & IO_WORD) ? 2u : 1u);

    if (io_type & IO_STRING) {
        uint32_t seg = (io_type >> 16) & 0xFFFFu;
        uint32_t sbase = seg << 4;
        uint32_t cnt = (io_type & IO_REP)
                     ? ((io_type & IO_ADDR32) ? pcl->Client_ECX : (pcl->Client_ECX & 0xFFFFu))
                     : 1u;
        int32_t step = (pcl->Client_EFlags & 0x400u) ? -(int32_t)width : (int32_t)width;
        uint32_t amask = (io_type & IO_ADDR32) ? 0xFFFFFFFFu : 0xFFFFu;
        uint32_t ptr = (is_out ? pcl->Client_ESI : pcl->Client_EDI) & amask;

        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t lin = sbase + ptr;
            if (is_out) {
                for (uint8_t b = 0; b < width; b++)
                    vga_io_write8((uint16_t)(port + b), (uint8_t)emu_read(lin + b, 1u));
            } else {
                for (uint8_t b = 0; b < width; b++)
                    emu_write(lin + b, 1u, vga_io_read8((uint16_t)(port + b)));
            }
            ptr = (ptr + (uint32_t)step) & amask;
        }
        if (is_out) {
            if (io_type & IO_ADDR32) pcl->Client_ESI = ptr;
            else pcl->Client_ESI = (pcl->Client_ESI & ~0xFFFFu) | ptr;
        } else {
            if (io_type & IO_ADDR32) pcl->Client_EDI = ptr;
            else pcl->Client_EDI = (pcl->Client_EDI & ~0xFFFFu) | ptr;
        }
        if (io_type & IO_REP) {
            if (io_type & IO_ADDR32) pcl->Client_ECX = 0u;
            else pcl->Client_ECX &= ~0xFFFFu;
        }
        return 1;
    }

    if (is_out) {
        uint32_t v = *val_inout;
        for (uint8_t b = 0; b < width; b++)
            vga_io_write8((uint16_t)(port + b), (uint8_t)((v >> (b * 8u)) & 0xFFu));
    } else {
        uint32_t mask = (width == 1u) ? 0xFFu : ((width == 2u) ? 0xFFFFu : 0xFFFFFFFFu);
        uint32_t res = 0u;
        for (uint8_t b = 0; b < width; b++)
            res |= ((uint32_t)vga_io_read8((uint16_t)(port + b))) << (b * 8u);
        *val_inout = (*val_inout & ~mask) | res;
    }
    return 1;
}

/* --- INT 10h Virtualization --- */

static void text_clear_scroll(uint8_t lines, uint8_t attr, uint8_t top, uint8_t left,
                              uint8_t bot, uint8_t right, int down) {
    uint16_t cols = bda_read16(0x44Au);
    uint8_t  rows = (uint8_t)(bda_read8(0x484u) + 1u);
    if (cols == 0u) cols = 80u;
    if (bot >= rows) bot = (uint8_t)(rows - 1u);
    if (right >= cols) right = (uint8_t)(cols - 1u);
    if (top > bot || left > right) return;

    volatile uint16_t *txt = (volatile uint16_t *)(g_lin_b000 + text_buf_offset());
    uint16_t page_off = bda_read16(0x44Eu) >> 1;
    uint16_t blank = (uint16_t)(((uint16_t)attr << 8) | 0x20u);

    uint32_t h = (uint32_t)(bot - top + 1u);
    if (lines == 0u || lines >= h) {
        for (uint32_t r = top; r <= bot; r++)
            for (uint32_t c = left; c <= right; c++)
                txt[(page_off + r * cols + c) & 0x3FFFu] = blank;
        return;
    }

    if (!down) {
        for (uint32_t r = top; r <= (uint32_t)(bot - lines); r++)
            for (uint32_t c = left; c <= right; c++)
                txt[(page_off + r * cols + c) & 0x3FFFu] = txt[(page_off + (r + lines) * cols + c) & 0x3FFFu];
        for (uint32_t r = (uint32_t)(bot - lines + 1u); r <= bot; r++)
            for (uint32_t c = left; c <= right; c++)
                txt[(page_off + r * cols + c) & 0x3FFFu] = blank;
    } else {
        for (int32_t r = (int32_t)bot; r >= (int32_t)(top + lines); r--)
            for (uint32_t c = left; c <= right; c++)
                txt[(page_off + (uint32_t)r * cols + c) & 0x3FFFu] = txt[(page_off + ((uint32_t)r - lines) * cols + c) & 0x3FFFu];
        for (uint32_t r = top; r < (uint32_t)(top + lines); r++)
            for (uint32_t c = left; c <= right; c++)
                txt[(page_off + r * cols + c) & 0x3FFFu] = blank;
    }
}

static inline uint16_t vbe_dac_to_16bpp(uint8_t color) {
    uint8_t r6 = g_vv.dac[color][0] & 0x3Fu;
    uint8_t g6 = g_vv.dac[color][1] & 0x3Fu;
    uint8_t b6 = g_vv.dac[color][2] & 0x3Fu;
    return g_vv.vbe_is_555
         ? (uint16_t)(((r6 >> 1) << 10) | ((g6 >> 1) << 5) | (b6 >> 1))
         : (uint16_t)(((r6 >> 1) << 11) | (g6 << 5) | (b6 >> 1));
}

static void gfx_put_pixel(uint32_t x, uint32_t y, uint8_t color, uint8_t page) {
    uint32_t w = g_vv.cur_src_w ? g_vv.cur_src_w : 320u;
    uint32_t h = g_vv.cur_src_h ? g_vv.cur_src_h : 200u;
    if (x >= w || y >= h)
        return;

    int xor_mode = (color & 0x80u) != 0u;
    if (g_vv.vbe_active) {
        uint8_t *vbe_lfb = hw_get_vbe_lfb_lin();
        uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
        uint32_t off = (y + g_vv.vbe_disp_y) * g_vv.vbe_pitch + (x + g_vv.vbe_disp_x) * g_vv.vbe_bytes_pp;
        if (vbe_lfb && off + g_vv.vbe_bytes_pp <= lfb_bytes) {
            if (g_vv.vbe_bpp == 8u)
                vbe_lfb[off] = color;
            else
                *(uint16_t *)(vbe_lfb + off) = vbe_dac_to_16bpp(color);
            g_vv.sync.vram_dirty = 1u;
        }
        return;
    }

    if (is_cga_gfx_mode()) {
        uint8_t *vram = g_lin_b000 + 0x8000u;
        if (is_cga_mode6()) {
            uint32_t off = ((y & 1u) ? 0x2000u : 0u) + (y >> 1) * 80u + (x >> 3);
            uint8_t bit = (uint8_t)(0x80u >> (x & 7u));
            if (xor_mode) vram[off] ^= ((color & 1u) ? bit : 0u);
            else if (color & 1u) vram[off] |= bit;
            else vram[off] &= (uint8_t)~bit;
        } else {
            uint32_t off = ((y & 1u) ? 0x2000u : 0u) + (y >> 1) * 80u + (x >> 2);
            uint32_t sh = (3u - (x & 3u)) * 2u;
            uint8_t c2 = color & 3u;
            if (xor_mode) vram[off] ^= (uint8_t)(c2 << sh);
            else vram[off] = (uint8_t)((vram[off] & ~(0x03u << sh)) | (c2 << sh));
        }
        g_vv.sync.vram_dirty = 1u;
        return;
    }

    if (g_vv.regs.ac[0x10] & 0x40u) {
        if (is_fast_chain4()) {
            uint32_t pitch = (uint32_t)g_vv.regs.crtc[0x13] * 8u;
            if (pitch == 0u) pitch = w;
            g_lin_a000[(y * pitch + x) & 0xFFFFu] = color;
        } else {
            uint32_t p_stride = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
            if (p_stride == 0u) p_stride = w >> 2;
            uint32_t p_off = ((uint32_t)bda_read16(0x44Cu) * page) & 0xFFFFu;
            uint32_t off = crtc_ma_to_vram(p_off + y * p_stride + (x >> 2));
            uint32_t sh  = (x & 3u) << 3;
            g_vram[off] = (g_vram[off] & ~(0xFFu << sh)) | ((uint32_t)color << sh);
        }
        g_vv.sync.vram_dirty = 1u;
        return;
    }

    uint32_t bpr = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
    if (bpr == 0u) bpr = w >> 3;
    uint32_t page_off = ((uint32_t)bda_read16(0x44Cu) * page) & 0xFFFFu;
    uint32_t off = crtc_ma_to_vram(page_off + y * bpr + (x >> 3));
    uint32_t b32 = (uint32_t)(0x80u >> (x & 7u)) * 0x01010101u;
    uint32_t c32 = g_expand4[color & 0x0Fu] & b32;
    if (xor_mode) g_vram[off] ^= c32;
    else          g_vram[off] = (g_vram[off] & ~b32) | c32;
    g_vv.sync.vram_dirty = 1u;
}

static uint8_t gfx_get_pixel(uint32_t x, uint32_t y, uint8_t page) {
    uint32_t w = g_vv.cur_src_w ? g_vv.cur_src_w : 320u;
    uint32_t h = g_vv.cur_src_h ? g_vv.cur_src_h : 200u;
    if (x >= w || y >= h)
        return 0u;

    if (g_vv.vbe_active) {
        const uint8_t *vbe_lfb = hw_get_vbe_lfb_lin();
        uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
        uint32_t off = (y + g_vv.vbe_disp_y) * g_vv.vbe_pitch + (x + g_vv.vbe_disp_x) * g_vv.vbe_bytes_pp;
        if (vbe_lfb && off + g_vv.vbe_bytes_pp <= lfb_bytes)
            return vbe_lfb[off];
        return 0u;
    }

    if (is_cga_gfx_mode()) {
        const uint8_t *vram = g_lin_b000 + 0x8000u;
        uint32_t off = ((y & 1u) ? 0x2000u : 0u) + (y >> 1) * 80u;
        if (is_cga_mode6())
            return (vram[off + (x >> 3)] >> (7u - (x & 7u))) & 1u;
        return (vram[off + (x >> 2)] >> ((3u - (x & 3u)) * 2u)) & 3u;
    }

    if (g_vv.regs.ac[0x10] & 0x40u) {
        if (is_fast_chain4()) {
            uint32_t pitch = (uint32_t)g_vv.regs.crtc[0x13] * 8u;
            if (pitch == 0u) pitch = w;
            return g_lin_a000[(y * pitch + x) & 0xFFFFu];
        }
        uint32_t p_stride = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
        if (p_stride == 0u) p_stride = w >> 2;
        uint32_t p_off = ((uint32_t)bda_read16(0x44Cu) * page) & 0xFFFFu;
        uint32_t off = crtc_ma_to_vram(p_off + y * p_stride + (x >> 2));
        return (uint8_t)(g_vram[off] >> ((x & 3u) << 3));
    }

    uint32_t bpr = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
    if (bpr == 0u) bpr = w >> 3;
    uint32_t page_off = ((uint32_t)bda_read16(0x44Cu) * page) & 0xFFFFu;
    uint32_t off = crtc_ma_to_vram(page_off + y * bpr + (x >> 3));
    uint32_t v = g_vram[off] >> (7u - (x & 7u));
    return (uint8_t)((v & 1u) | ((v >> 7) & 2u) | ((v >> 14) & 4u) | ((v >> 21) & 8u));
}

static void gfx_plot_glyph(uint8_t ch, uint8_t attr, uint8_t row, uint8_t col, uint8_t page, int transparent_bg) {
    uint32_t w = g_vv.cur_src_w ? g_vv.cur_src_w : 320u;
    uint32_t h = g_vv.cur_src_h ? g_vv.cur_src_h : 200u;
    uint16_t char_h = bda_read16(0x485u);
    if (char_h != 8u && char_h != 14u && char_h != 16u)
        char_h = (h <= 200u) ? 8u : ((h == 350u) ? 14u : 16u);
    const uint8_t *font = (char_h == 8u) ? g_font8x8 : ((char_h == 14u) ? g_font8x14 : g_font8x16);
    const uint8_t *g = &font[(uint32_t)ch * char_h];
    uint32_t px = (uint32_t)col * 8u;
    uint32_t py = (uint32_t)row * char_h;
    int is_256 = (g_vv.regs.ac[0x10] & 0x40u) != 0u;
    uint8_t xor_flag = is_256 ? 0u : (attr & 0x80u);
    uint8_t fg = is_256 ? attr : (uint8_t)((attr & 0x0Fu) | xor_flag);
    int skip_bg = transparent_bg || (xor_flag != 0u);
    for (uint32_t y = 0; y < char_h && (py + y) < h; y++) {
        uint8_t bits = g[y];
        for (uint32_t x = 0; x < 8u && (px + x) < w; x++) {
            if (bits & (0x80u >> x))
                gfx_put_pixel(px + x, py + y, fg, page);
            else if (!skip_bg)
                gfx_put_pixel(px + x, py + y, 0u, page);
        }
    }
}

static void gfx_scroll_row_op(uint32_t dst_y, int32_t src_y, uint8_t left, uint8_t right,
                              uint8_t fill_col, uint8_t pg, uint32_t w) {
    uint32_t cols_cnt = (uint32_t)(right - left + 1u);
    if (g_vv.vbe_active) {
        uint8_t *vbe_lfb = hw_get_vbe_lfb_lin();
        uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
        uint32_t bpp_bytes = g_vv.vbe_bytes_pp;
        uint32_t bx0  = ((uint32_t)left * 8u + g_vv.vbe_disp_x) * bpp_bytes;
        uint32_t bcnt = cols_cnt * 8u * bpp_bytes;
        uint32_t doff = (dst_y + g_vv.vbe_disp_y) * g_vv.vbe_pitch + bx0;
        if (!vbe_lfb || doff + bcnt > lfb_bytes)
            return;
        if (src_y >= 0) {
            uint32_t soff = ((uint32_t)src_y + g_vv.vbe_disp_y) * g_vv.vbe_pitch + bx0;
            if (soff + bcnt <= lfb_bytes) {
                for (uint32_t b = 0u; b < bcnt; b++)
                    vbe_lfb[doff + b] = vbe_lfb[soff + b];
            }
        } else if (g_vv.vbe_bpp == 8u) {
            for (uint32_t b = 0u; b < bcnt; b++)
                vbe_lfb[doff + b] = fill_col;
        } else {
            uint16_t c16 = vbe_dac_to_16bpp(fill_col);
            for (uint32_t px = 0u; px < cols_cnt * 8u; px++)
                *(uint16_t *)(vbe_lfb + doff + px * 2u) = c16;
        }
        return;
    }

    if (is_cga_gfx_mode()) {
        int mode6 = is_cga_mode6();
        uint8_t *vram = g_lin_b000 + 0x8000u;
        uint32_t bx0  = mode6 ? (uint32_t)left : ((uint32_t)left * 2u);
        uint32_t bcnt = mode6 ? cols_cnt : (cols_cnt * 2u);
        uint32_t doff = ((dst_y & 1u) ? 0x2000u : 0u) + (dst_y >> 1) * 80u + bx0;
        if (src_y >= 0) {
            uint32_t soff = (((uint32_t)src_y & 1u) ? 0x2000u : 0u) + ((uint32_t)src_y >> 1) * 80u + bx0;
            for (uint32_t b = 0; b < bcnt; b++)
                vram[doff + b] = vram[soff + b];
        } else {
            uint8_t c = mode6 ? ((fill_col & 1u) ? 0xFFu : 0x00u) : (uint8_t)((fill_col & 3u) * 0x55u);
            for (uint32_t b = 0; b < bcnt; b++)
                vram[doff + b] = c;
        }
        return;
    }

    if (g_vv.regs.ac[0x10] & 0x40u) {
        if (is_fast_chain4()) {
            uint32_t pitch = (uint32_t)g_vv.regs.crtc[0x13] * 8u;
            if (pitch == 0u) pitch = w;
            uint32_t bx0  = (uint32_t)left * 8u;
            uint32_t bcnt = cols_cnt * 8u;
            uint32_t doff = dst_y * pitch + bx0;
            if (src_y >= 0) {
                uint32_t soff = (uint32_t)src_y * pitch + bx0;
                for (uint32_t b = 0; b < bcnt; b++)
                    g_lin_a000[(doff + b) & 0xFFFFu] = g_lin_a000[(soff + b) & 0xFFFFu];
            } else {
                for (uint32_t b = 0; b < bcnt; b++)
                    g_lin_a000[(doff + b) & 0xFFFFu] = fill_col;
            }
        } else {
            uint32_t p_stride = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
            if (p_stride == 0u) p_stride = w >> 2;
            uint32_t p_off = ((uint32_t)bda_read16(0x44Cu) * pg) & 0xFFFFu;
            uint32_t bx0   = (uint32_t)left * 2u;
            uint32_t bcnt  = cols_cnt * 2u;
            uint32_t doff  = p_off + dst_y * p_stride + bx0;
            if (src_y >= 0) {
                uint32_t soff = p_off + (uint32_t)src_y * p_stride + bx0;
                for (uint32_t b = 0; b < bcnt; b++)
                    g_vram[crtc_ma_to_vram(doff + b)] = g_vram[crtc_ma_to_vram(soff + b)];
            } else {
                uint32_t fill32 = (uint32_t)fill_col * 0x01010101u;
                for (uint32_t b = 0; b < bcnt; b++)
                    g_vram[crtc_ma_to_vram(doff + b)] = fill32;
            }
        }
        return;
    }

    uint32_t bpr = (uint32_t)g_vv.regs.crtc[0x13] * 2u;
    if (bpr == 0u) bpr = w >> 3;
    uint32_t page_off = ((uint32_t)bda_read16(0x44Cu) * pg) & 0xFFFFu;
    uint32_t doff = page_off + dst_y * bpr + left;
    if (src_y >= 0) {
        uint32_t soff = page_off + (uint32_t)src_y * bpr + left;
        for (uint32_t b = 0; b < cols_cnt; b++)
            g_vram[crtc_ma_to_vram(doff + b)] = g_vram[crtc_ma_to_vram(soff + b)];
    } else {
        uint32_t fill32 = g_expand4[fill_col & 0x0Fu];
        for (uint32_t b = 0; b < cols_cnt; b++)
            g_vram[crtc_ma_to_vram(doff + b)] = fill32;
    }
}

static void gfx_clear_scroll(uint8_t lines, uint8_t fill_col, uint8_t top, uint8_t left,
                             uint8_t bot, uint8_t right, int down) {
    uint32_t w = g_vv.cur_src_w ? g_vv.cur_src_w : 320u;
    uint32_t h = g_vv.cur_src_h ? g_vv.cur_src_h : 200u;
    uint16_t char_h = bda_read16(0x485u);
    if (char_h != 8u && char_h != 14u && char_h != 16u)
        char_h = (h <= 200u) ? 8u : ((h == 350u) ? 14u : 16u);
    uint32_t max_cols = w >> 3;
    uint32_t max_rows = h / char_h;
    if (max_cols == 0u || max_rows == 0u)
        return;
    if (bot >= max_rows) bot = (uint8_t)(max_rows - 1u);
    if (right >= max_cols) right = (uint8_t)(max_cols - 1u);
    if (top > bot || left > right)
        return;

    uint8_t pg = bda_read8(0x462u) & 7u;
    uint32_t y0 = (uint32_t)top * char_h;
    uint32_t y1 = (uint32_t)(bot + 1u) * char_h;
    if (y1 > h) y1 = h;
    uint32_t win_rows = (uint32_t)(bot - top + 1u);

    if (lines == 0u || lines >= win_rows) {
        for (uint32_t y = y0; y < y1; y++)
            gfx_scroll_row_op(y, -1, left, right, fill_col, pg, w);
        g_vv.sync.vram_dirty = 1u;
        return;
    }

    uint32_t dy = (uint32_t)lines * char_h;
    if (!down) {
        for (uint32_t y = y0; y < y1 - dy; y++)
            gfx_scroll_row_op(y, (int32_t)(y + dy), left, right, fill_col, pg, w);
        for (uint32_t y = y1 - dy; y < y1; y++)
            gfx_scroll_row_op(y, -1, left, right, fill_col, pg, w);
    } else {
        for (int32_t y = (int32_t)y1 - 1; y >= (int32_t)(y0 + dy); y--)
            gfx_scroll_row_op((uint32_t)y, y - (int32_t)dy, left, right, fill_col, pg, w);
        for (uint32_t y = y0; y < y0 + dy; y++)
            gfx_scroll_row_op(y, -1, left, right, fill_col, pg, w);
    }
    g_vv.sync.vram_dirty = 1u;
}

static void tty_put_char(uint8_t ch, uint8_t attr, uint8_t page, int write_attr) {
    uint16_t cols = bda_read16(0x44Au);
    uint8_t  rows = (uint8_t)(bda_read8(0x484u) + 1u);
    if (cols == 0u) cols = 80u;
    if (page > 7u) page = 0u;
    uint16_t pos = bda_read16(0x450u + (uint32_t)page * 2u);
    uint8_t row = (uint8_t)(pos >> 8);
    uint8_t col = (uint8_t)(pos & 0xFFu);

    if (is_text_mode()) {
        volatile uint16_t *txt = (volatile uint16_t *)(g_lin_b000 + text_buf_offset());
        uint16_t page_off = (uint16_t)((bda_read16(0x44Cu) * page) >> 1);
        if (ch == '\r') {
            col = 0u;
        } else if (ch == '\n') {
            row++;
        } else if (ch == '\b') {
            if (col > 0u) col--;
        } else if (ch == '\a') {
            /* bell ignored */
        } else {
            uint32_t idx = (page_off + (uint32_t)row * cols + col) & 0x3FFFu;
            uint16_t old = txt[idx];
            txt[idx] = write_attr ? (uint16_t)(((uint16_t)attr << 8) | ch)
                                  : (uint16_t)((old & 0xFF00u) | ch);
            col++;
            if (col >= cols) {
                col = 0u;
                row++;
            }
        }
        if (row >= rows) {
            text_clear_scroll(1u, 0x07u, 0u, 0u, (uint8_t)(rows - 1u), (uint8_t)(cols - 1u), 0);
            row = (uint8_t)(rows - 1u);
        }
        bda_write16(0x450u + (uint32_t)page * 2u, (uint16_t)(((uint16_t)row << 8) | col));
        if (page == bda_read8(0x462u)) {
            uint16_t cur = (uint16_t)((bda_read16(0x44Eu) >> 1) + (uint32_t)row * cols + col);
            g_vv.regs.crtc[0x0E] = (uint8_t)(cur >> 8);
            g_vv.regs.crtc[0x0F] = (uint8_t)(cur & 0xFFu);
        }
        g_vv.sync.vram_dirty = 1u;
        if (ch == '\n') {
            if (maybe_scanout_throttled(0))
                g_scan_tty_cnt++;
        }
    } else {
        uint8_t gcols = (uint8_t)((g_vv.cur_src_w ? g_vv.cur_src_w : 320u) / 8u);
        uint8_t grows = rows ? rows : 25u;
        if (ch == '\r') col = 0u;
        else if (ch == '\n') row++;
        else if (ch == '\b') { if (col > 0u) col--; }
        else if (ch >= 0x20u) {
            gfx_plot_glyph(ch, attr, row, col, page, 0);
            col++;
            if (col >= gcols) { col = 0u; row++; }
        }
        if (row >= grows) {
            gfx_clear_scroll(1u, 0u, 0u, 0u, (uint8_t)(grows - 1u), (uint8_t)(gcols - 1u), 0);
            row = (uint8_t)(grows - 1u);
        }
        bda_write16(0x450u + (uint32_t)page * 2u, (uint16_t)(((uint16_t)row << 8) | col));
        g_vv.sync.vram_dirty = 1u;
    }
}

static void handle_int10_palette(struct Client_Reg_Struc *pcl) {
    uint8_t  al = (uint8_t)(pcl->Client_EAX & 0xFFu);
    uint8_t  bl = (uint8_t)(pcl->Client_EBX & 0xFFu);
    uint8_t  bh = (uint8_t)((pcl->Client_EBX >> 8) & 0xFFu);
    uint16_t cx = (uint16_t)(pcl->Client_ECX & 0xFFFFu);
    uint16_t dx = (uint16_t)(pcl->Client_EDX & 0xFFFFu);
    uint16_t es = pcl->Client_ES;

    switch (al) {
    case 0x00u:
        if (bl < 24u)
            write_ac_reg(bl, bh, 0);
        break;
    case 0x01u:
        g_vv.regs.ac[0x11] = bh;
        break;
    case 0x02u:
        for (uint16_t i = 0; i < 16u; i++)
            g_vv.regs.ac[i] = guest_read8(es, (uint16_t)(dx + i));
        g_vv.regs.ac[0x11] = guest_read8(es, (uint16_t)(dx + 16u));
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
        break;
    case 0x03u:
        if (bl) g_vv.regs.ac[0x10] |= 0x08u;
        else    g_vv.regs.ac[0x10] &= ~0x08u;
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
        break;
    case 0x07u:
        pcl->Client_EBX = (pcl->Client_EBX & ~0xFF00u) | ((bl < 24u ? (uint32_t)g_vv.regs.ac[bl] : 0u) << 8);
        break;
    case 0x08u:
        pcl->Client_EBX = (pcl->Client_EBX & ~0xFF00u) | ((uint32_t)g_vv.regs.ac[0x11] << 8);
        break;
    case 0x09u:
        for (uint16_t i = 0; i < 16u; i++)
            guest_write8(es, (uint16_t)(dx + i), g_vv.regs.ac[i]);
        guest_write8(es, (uint16_t)(dx + 16u), g_vv.regs.ac[0x11]);
        break;
    case 0x10u: {
        uint8_t r6 = (uint8_t)(dx >> 8), g6 = (uint8_t)(cx >> 8), b6 = (uint8_t)(cx & 0xFFu);
        if (dac_set_entry(bl, r6, g6, b6))
            g_vv.sync.pal_dirty = 1u;
        hw_mirror_dac_entry(bl, r6, g6, b6);
        break;
    }
    case 0x12u: {
        uint16_t cnt = (cx > 256u) ? 256u : cx;
        int chg = 0;
        for (uint16_t i = 0; i < cnt; i++) {
            uint8_t idx = (uint8_t)((pcl->Client_EBX + i) & 0xFFu);
            uint16_t off = (uint16_t)(dx + i * 3u);
            uint8_t r6 = guest_read8(es, off);
            uint8_t g6 = guest_read8(es, (uint16_t)(off + 1u));
            uint8_t b6 = guest_read8(es, (uint16_t)(off + 2u));
            if (dac_set_entry(idx, r6, g6, b6))
                chg = 1;
            hw_mirror_dac_entry(idx, r6, g6, b6);
        }
        if (chg)
            g_vv.sync.pal_dirty = 1u;
        break;
    }
    case 0x15u: {
        uint8_t r = g_vv.dac[bl][0], g = g_vv.dac[bl][1], b = g_vv.dac[bl][2];
        pcl->Client_EDX = (pcl->Client_EDX & ~0xFF00u) | ((uint32_t)r << 8);
        pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | ((uint32_t)g << 8) | b;
        break;
    }
    case 0x17u: {
        uint16_t cnt = (cx > 256u) ? 256u : cx;
        for (uint16_t i = 0; i < cnt; i++) {
            uint8_t idx = (uint8_t)((pcl->Client_EBX + i) & 0xFFu);
            uint16_t off = (uint16_t)(dx + i * 3u);
            guest_write8(es, off, g_vv.dac[idx][0]);
            guest_write8(es, (uint16_t)(off + 1u), g_vv.dac[idx][1]);
            guest_write8(es, (uint16_t)(off + 2u), g_vv.dac[idx][2]);
        }
        break;
    }
    case 0x13u:
        if (bl == 0u) {
            if (bh) g_vv.regs.ac[0x10] |= 0x80u; else g_vv.regs.ac[0x10] &= ~0x80u;
        } else {
            g_vv.regs.ac[0x14] = bh & 0x0Fu;
        }
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
        break;
    case 0x1Au:
        pcl->Client_EBX = (pcl->Client_EBX & ~0xFFFFu)
                        | ((g_vv.regs.ac[0x10] & 0x80u) ? 1u : 0u)
                        | ((uint32_t)(g_vv.regs.ac[0x14] & 0x0Fu) << 8);
        break;
    case 0x1Bu:
        dac_sum_grayscale(bl, cx);
        if (g_vv.virt_active)
            maybe_mirror_dac_init();
        break;
    default:
        break;
    }
}

static void handle_int10_state_info(struct Client_Reg_Struc *pcl) {
    uint16_t es = pcl->Client_ES;
    uint16_t di = (uint16_t)(pcl->Client_EDI & 0xFFFFu);
    for (uint16_t i = 0; i < 64u; i++)
        guest_write8(es, (uint16_t)(di + i), 0u);

    /* 00h..03h: far pointer to ROM Static Functionality Table captured from VBIOS AH=1Bh */
    uint32_t sft_farp = g_rom_sft_farp;
    if (sft_farp == 0u)
        sft_farp = *(volatile uint32_t *)lin_ptr(0x4A8u);
    for (uint16_t b = 0; b < 4u; b++)
        guest_write8(es, (uint16_t)(di + b), (uint8_t)((sft_farp >> (b * 8u)) & 0xFFu));

    /* 04h..21h: exact copy of BDA 0x449..0x466 (30 bytes) */
    for (uint16_t i = 0; i < 30u; i++)
        guest_write8(es, (uint16_t)(di + 0x04u + i), bda_read8(0x449u + i));

    /* 22h: rows on screen, 23h..24h: char height */
    uint8_t rows = (uint8_t)(bda_read8(0x484u) + 1u);
    uint16_t ch  = bda_read16(0x485u);
    guest_write8(es, (uint16_t)(di + 0x22u), rows);
    guest_write8(es, (uint16_t)(di + 0x23u), (uint8_t)(ch & 0xFFu));
    guest_write8(es, (uint16_t)(di + 0x24u), (uint8_t)(ch >> 8));
    /* 25h: active DCC (08h = VGA color, 07h = VGA mono) */
    guest_write8(es, (uint16_t)(di + 0x25u),
                 (g_vv.regs.mode == 0x07u || g_vv.regs.mode == 0x0Fu) ? 0x07u : 0x08u);
    /* 27h..28h: number of colors (0 = mono text, 2/4/16/256), 29h: pages, 2Ah: scanline code */
    uint16_t ncols = (g_vv.regs.ac[0x10] & 0x40u) ? 256u
                   : (is_cga_gfx_mode() ? (is_cga_mode6() ? 2u : 4u)
                   : ((g_vv.regs.mode == 0x07u) ? 0u
                   : ((g_vv.regs.mode == 0x0Fu || g_vv.regs.mode == 0x11u) ? 2u : 16u)));
    uint8_t npages = is_text_mode() ? ((g_vv.regs.mode == 0x07u) ? 1u : 8u)
                   : ((g_vv.regs.mode == 0x0Du) ? 8u : ((g_vv.regs.mode == 0x0Eu) ? 4u
                   : ((g_vv.regs.mode == 0x0Fu || g_vv.regs.mode == 0x10u) ? 2u : 1u)));
    uint8_t sc_code = (g_vv.cur_src_h <= 200u) ? 0u : ((g_vv.cur_src_h <= 350u) ? 1u
                    : ((g_vv.cur_src_h <= 400u) ? 2u : 3u));
    guest_write8(es, (uint16_t)(di + 0x27u), (uint8_t)(ncols & 0xFFu));
    guest_write8(es, (uint16_t)(di + 0x28u), (uint8_t)(ncols >> 8));
    guest_write8(es, (uint16_t)(di + 0x29u), npages);
    guest_write8(es, (uint16_t)(di + 0x2Au), sc_code);
    guest_write8(es, (uint16_t)(di + 0x31u), 0x03u); /* 256 KB VGA memory */
    pcl->Client_EAX = (pcl->Client_EAX & ~0xFFu) | 0x1Bu;
}

static void apply_text_font_height(uint8_t fh) {
    if (fh < 2u || fh > 32u)
        return;
    uint16_t cols = bda_read16(0x44Au);
    if (cols == 0u) cols = 80u;
    uint32_t vde = (uint32_t)g_vv.regs.crtc[0x12]
                 | (((uint32_t)g_vv.regs.crtc[0x07] & 0x02u) << 7)
                 | (((uint32_t)g_vv.regs.crtc[0x07] & 0x40u) << 3);
    if (vde < 199u) vde = 399u;
    uint32_t dbl = ((g_vv.regs.crtc[0x09] & 0x80u) != 0u) ? 2u : 1u;
    uint32_t nom_scan;
    if ((vde + 1u) > 400u) {
        nom_scan = (vde + 1u) / dbl;
    } else if (g_vv.regs.mode == 0x07u) {
        nom_scan = (g_vv.text_scan_sel == 2u) ? 400u : 350u;
    } else {
        nom_scan = (g_vv.text_scan_sel == 0u) ? 200u
                 : ((g_vv.text_scan_sel == 1u) ? 350u : 400u);
    }
    uint32_t rows = nom_scan / fh;
    if (rows < 1u) rows = 1u;
    if (rows > 100u) rows = 100u;
    uint32_t new_vde = rows * (uint32_t)fh * dbl - 1u;
    uint16_t regen_len = (uint16_t)((((uint32_t)cols * rows * 2u) + 0xFFu) & ~0xFFu);

    g_vv.regs.crtc[0x12] = (uint8_t)(new_vde & 0xFFu);
    g_vv.regs.crtc[0x07] = (uint8_t)((g_vv.regs.crtc[0x07] & ~0x42u)
                         | ((new_vde & 0x100u) ? 0x02u : 0u)
                         | ((new_vde & 0x200u) ? 0x40u : 0u));
    g_vv.regs.crtc[0x09] = (uint8_t)((g_vv.regs.crtc[0x09] & ~0x1Fu) | (fh - 1u));
    g_vv.regs.crtc[0x0A] = (uint8_t)(fh - 2u);
    g_vv.regs.crtc[0x0B] = (uint8_t)(fh - 1u);
    if (g_vv.regs.ac[0x10] & 0x02u)
        g_vv.regs.crtc[0x14] = (fh >= 14u) ? 0x0Du : (uint8_t)(fh - 1u);
    bda_write16(0x44Cu, regen_len);
    bda_write16(0x460u, (uint16_t)(((uint16_t)(fh - 2u) << 8) | (fh - 1u)));
    bda_write8(0x484u, (uint8_t)(rows - 1u));
    bda_write16(0x485u, fh);
    g_vv.sync.force_redraw = 1u;
    sync_geom_and_mapping();
}

static uint16_t g_vbe_ret_modes[64];

static void passthrough_bios_vbe(struct Client_Reg_Struc *pcl) {
    uint16_t saved_crtc = bda_read16(0x463u);
    uint8_t  saved_487  = bda_read8(0x487u);
    uint8_t  saved_488  = bda_read8(0x488u);
    sanitize_s3_bios_bda();
    hw_passthrough_bios_int10(pcl);
    bda_write16(0x463u, saved_crtc);
    bda_write8(0x487u, saved_487);
    bda_write8(0x488u, saved_488);
}

static int handle_int10_vbe(struct Client_Reg_Struc *pcl) {
    uint16_t ax = (uint16_t)pcl->Client_EAX;

    if (ax == 0x4F00u) {
        if (!g_cfg_vbe_virt || (!g_vv.virt_active && !g_scaling_enabled) ||
            hw_ensure_vbe_ready(pcl) != 0) {
            if (g_vv.virt_active) {
                passthrough_bios_vbe(pcl);
                return 1;
            }
            return 0;
        }
        uint16_t es = pcl->Client_ES;
        uint16_t di = (uint16_t)(pcl->Client_EDI & 0xFFFFu);
        uint32_t base = ((uint32_t)es << 4) + di;
        int is_vbe2 = (lin_read8(base) == 'V' && lin_read8(base + 1u) == 'B' &&
                       lin_read8(base + 2u) == 'E' && lin_read8(base + 3u) == '2');
        uint32_t clear_len = is_vbe2 ? 512u : 256u;
        for (uint32_t i = 0u; i < clear_len; i++)
            lin_write8(base + i, 0u);

        lin_write8(base + 0u, 'V');
        lin_write8(base + 1u, 'E');
        lin_write8(base + 2u, 'S');
        lin_write8(base + 3u, 'A');
        lin_write16(base + 0x04u, 0x0200u);
        lin_write32(base + 0x0Au, 0u);
        lin_write16(base + 0x12u, (uint16_t)(hw_get_vbe_lfb_bytes() >> 16));

        uint32_t mcnt = hw_vbe_build_mode_list(g_vbe_ret_modes, 60u);
        if (is_vbe2) {
            lin_write32(base + 0x06u, norm_far_ptr(es, di, 0x100u));
            lin_write32(base + 0x0Eu, norm_far_ptr(es, di, 0x140u));
            lin_write16(base + 0x14u, 0x0100u);
            lin_write32(base + 0x16u, norm_far_ptr(es, di, 0x110u));
            lin_write32(base + 0x1Au, norm_far_ptr(es, di, 0x120u));
            lin_write32(base + 0x1Eu, norm_far_ptr(es, di, 0x130u));
            lin_write_str(base + 0x100u, "S3S2SCAL VBE", 16u);
            lin_write_str(base + 0x110u, "S3S2SCAL", 16u);
            lin_write_str(base + 0x120u, "Virtual VBE", 16u);
            lin_write_str(base + 0x130u, "2.0", 16u);
            for (uint32_t i = 0u; i < mcnt; i++)
                lin_write16(base + 0x140u + i * 2u, g_vbe_ret_modes[i]);
            lin_write16(base + 0x140u + mcnt * 2u, 0xFFFFu);
        } else {
            /* Strict 256-byte VBE 1.2 contract: never touch offsets >= +0x100 */
            lin_write32(base + 0x06u, norm_far_ptr(es, di, 0x22u));
            lin_write32(base + 0x0Eu, norm_far_ptr(es, di, 0x30u));
            lin_write_str(base + 0x22u, "S3S2SCAL VBE", 14u);
            for (uint32_t i = 0u; i < mcnt; i++)
                lin_write16(base + 0x30u + i * 2u, g_vbe_ret_modes[i]);
            lin_write16(base + 0x30u + mcnt * 2u, 0xFFFFu);
        }
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        return 1;
    }

    if (ax == 0x4F01u) {
        if (!g_cfg_vbe_virt || (!g_vv.virt_active && !g_scaling_enabled) ||
            hw_ensure_vbe_ready(pcl) != 0) {
            if (g_vv.virt_active) {
                passthrough_bios_vbe(pcl);
                return 1;
            }
            return 0;
        }
        struct VbeVirtModeInfo vm;
        if (!hw_vbe_lookup_virt_mode((uint16_t)(pcl->Client_ECX & 0xFFFFu), &vm)) {
            if (g_vv.virt_active) {
                passthrough_bios_vbe(pcl);
                return 1;
            }
            return 0;
        }
        uint16_t es = pcl->Client_ES;
        uint16_t di = (uint16_t)(pcl->Client_EDI & 0xFFFFu);
        uint32_t base = ((uint32_t)es << 4) + di;
        for (uint32_t i = 0u; i < 256u; i++)
            lin_write8(base + i, 0u);

        uint32_t wf = hw_get_vbe_winfunc_csip();
        uint32_t lfb_phys = hw_get_vbe_lfb_phys();
        uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
        uint16_t attr = (uint16_t)(0x001Fu | (wf ? 0u : 0x0040u) | (lfb_phys ? 0x0080u : 0u));
        uint32_t img_bytes = (uint32_t)vm.pitch * vm.h;
        uint32_t npages = img_bytes ? (lfb_bytes / img_bytes) : 1u;
        uint8_t  max_pg_idx = (npages > 1u)
                            ? (uint8_t)((npages - 1u > 255u) ? 255u : (npages - 1u))
                            : 0u;

        lin_write16(base + 0x00u, attr);
        lin_write8 (base + 0x02u, 0x07u);
        lin_write8 (base + 0x03u, 0x00u);
        lin_write16(base + 0x04u, 64u);
        lin_write16(base + 0x06u, 64u);
        lin_write16(base + 0x08u, 0xA000u);
        lin_write16(base + 0x0Au, 0x0000u);
        lin_write32(base + 0x0Cu, wf);
        lin_write16(base + 0x10u, vm.pitch);
        lin_write16(base + 0x12u, vm.w);
        lin_write16(base + 0x14u, vm.h);
        lin_write8 (base + 0x16u, 8u);
        lin_write8 (base + 0x17u, 16u);
        lin_write8 (base + 0x18u, 1u);
        lin_write8 (base + 0x19u, vm.bpp);
        lin_write8 (base + 0x1Au, 1u);
        lin_write8 (base + 0x1Bu, (vm.bpp == 8u) ? 4u : 6u);
        lin_write8 (base + 0x1Cu, 0u);
        lin_write8 (base + 0x1Du, max_pg_idx);
        lin_write8 (base + 0x1Eu, 1u);
        if (vm.bpp != 8u) {
            lin_write8(base + 0x1Fu, 5u);
            lin_write8(base + 0x20u, vm.is_555 ? 10u : 11u);
            lin_write8(base + 0x21u, vm.is_555 ? 5u : 6u);
            lin_write8(base + 0x22u, 5u);
            lin_write8(base + 0x23u, 5u);
            lin_write8(base + 0x24u, 0u);
            lin_write8(base + 0x25u, vm.is_555 ? 1u : 0u);
            lin_write8(base + 0x26u, vm.is_555 ? 15u : 0u);
        }
        lin_write32(base + 0x28u, lfb_phys);
        if (g_vv.vbe_active)
            g_vcpi_lfb_wb_scans = 8u;
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        return 1;
    }

    if (ax == 0x4F02u) {
        uint16_t bx = (uint16_t)(pcl->Client_EBX & 0xFFFFu);
        uint16_t mode_id = bx & 0x1FFu;
        int no_clear = (bx & 0x8000u) != 0u;
        if (mode_id < 0x100u) {
            uint8_t vmode = (uint8_t)((bx & 0x7Fu) | (no_clear ? 0x80u : 0u));
            if (!g_vv.virt_active && g_scaling_enabled && hw_backend_ready())
                vv_activate(pcl);
            if (g_vv.virt_active) {
                set_virtual_mode(vmode);
                render_frame_now();
                pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
                return 1;
            }
            return 0;
        }
        struct VbeVirtModeInfo vm;
        if (!g_cfg_vbe_virt || (!g_vv.virt_active && !g_scaling_enabled) ||
            hw_ensure_vbe_ready(pcl) != 0 || !hw_vbe_lookup_virt_mode(mode_id, &vm)) {
            if (g_vv.virt_active)
                vv_deactivate(pcl, 0);
            return 0;
        }
        if (!g_vv.virt_active && vv_activate(pcl) != 0)
            return 0;
        set_virtual_vbe_mode(&vm, no_clear);
        render_frame_now();
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        return 1;
    }

    if (ax == 0x4F0Au) {
        if (!g_cfg_vbe_virt || (!g_vv.virt_active && !g_scaling_enabled) ||
            hw_ensure_vbe_ready(pcl) != 0) {
            if (g_vv.virt_active) {
                pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
                return 1;
            }
            return 0;
        }
        uint8_t bl = (uint8_t)(pcl->Client_EBX & 0xFFu);
        uint16_t pm_seg = 0u, pm_off = 0u, pm_len = 0u;
        if (bl == 0x00u && hw_get_vbe_pm_table(pcl, &pm_seg, &pm_off, &pm_len) == 0) {
            pcl->Client_ES  = pm_seg;
            pcl->Client_EDI = (pcl->Client_EDI & ~0xFFFFu) | pm_off;
            pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | pm_len;
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        } else {
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
        }
        return 1;
    }

    if (!g_vv.virt_active)
        return 0;

    if (ax == 0x4F03u) {
        uint16_t cur = g_vv.vbe_active ? g_vv.vbe_mode : (uint16_t)g_vv.regs.mode;
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        pcl->Client_EBX = (pcl->Client_EBX & ~0xFFFFu) | cur;
        return 1;
    }

    if (ax == 0x4F04u) {
        uint8_t dl = (uint8_t)(pcl->Client_EDX & 0xFFu);
        if (dl == 0x00u) {
            pcl->Client_EBX = (pcl->Client_EBX & ~0xFFFFu) | 1u;
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        uint32_t base = ((uint32_t)pcl->Client_ES << 4) + (uint16_t)(pcl->Client_EBX & 0xFFFFu);
        if (dl == 0x01u) {
            for (uint32_t i = 0u; i < 64u; i++)
                lin_write8(base + i, 0u);
            lin_write32(base + 0x00u, 0x42563353u); /* 'S3VB' */
            lin_write16(base + 0x04u, g_vv.vbe_active ? g_vv.vbe_mode : (uint16_t)g_vv.regs.mode);
            lin_write16(base + 0x06u, g_vv.vbe_pitch);
            lin_write16(base + 0x08u, g_vv.vbe_bank);
            lin_write16(base + 0x0Au, g_vv.vbe_disp_x);
            lin_write16(base + 0x0Cu, g_vv.vbe_disp_y);
            lin_write8 (base + 0x0Eu, g_vv.vbe_active);
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        if (dl == 0x02u) {
            uint32_t sig = (uint32_t)lin_read8(base) | ((uint32_t)lin_read8(base + 1u) << 8)
                         | ((uint32_t)lin_read8(base + 2u) << 16) | ((uint32_t)lin_read8(base + 3u) << 24);
            if (sig == 0x42563353u && g_vv.vbe_active) {
                uint16_t bk = (uint16_t)(lin_read8(base + 8u) | ((uint16_t)lin_read8(base + 9u) << 8));
                uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
                if (((uint32_t)bk << 16) < lfb_bytes && hw_get_vbe_lfb_lin()) {
                    g_vv.vbe_bank = bk;
                    if (g_vm_handle) {
                        vmm_lin_map_into_v86(((uint32_t)hw_get_vbe_lfb_lin() + ((uint32_t)bk << 16)) >> 12,
                                             g_vm_handle, 0xA0u, 16u, 0u);
                        vmm_flush_tlb();
                    }
                    g_vcpi_map_dirty = 1u;
                    if (g_vcpi_pt0_valid)
                        vcpi_sync_pt0_windows();
                }
                g_vv.sync.force_redraw = 1u;
            }
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
        return 1;
    }

    if (ax == 0x4F05u) {
        vv_vbe_bank_switch(pcl);
        return 1;
    }

    if (ax == 0x4F06u) {
        if (!g_vv.vbe_active || g_vv.cur_src_h == 0u) {
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
            return 1;
        }
        uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
        uint32_t bpp_bytes = g_vv.vbe_bytes_pp ? g_vv.vbe_bytes_pp : 1u;
        uint32_t min_pitch = g_vv.cur_src_w * bpp_bytes;
        uint32_t max_pitch = lfb_bytes / g_vv.cur_src_h;
        max_pitch -= max_pitch % bpp_bytes;
        if (max_pitch > 0xFF00u) max_pitch = 0xFF00u;

        uint8_t bl = (uint8_t)(pcl->Client_EBX & 0xFFu);
        if (bl == 0x03u) {
            pcl->Client_EBX = (pcl->Client_EBX & ~0xFFFFu) | max_pitch;
            pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | (max_pitch / bpp_bytes);
            pcl->Client_EDX = (pcl->Client_EDX & ~0xFFFFu) | g_vv.cur_src_h;
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        if (bl == 0x00u || bl == 0x02u) {
            uint32_t cx = pcl->Client_ECX & 0xFFFFu;
            uint32_t req = (bl == 0x00u) ? (cx * bpp_bytes) : cx;
            if (req < min_pitch) req = min_pitch;
            req = (req + bpp_bytes - 1u);
            req -= req % bpp_bytes;
            if (req > max_pitch || (req * g_vv.cur_src_h) > lfb_bytes) {
                pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x024Fu;
                return 1;
            }
            g_vv.vbe_pitch = (uint16_t)req;
            g_vv.sync.force_redraw = 1u;
        } else if (bl != 0x01u) {
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
            return 1;
        }
        uint32_t max_lines = g_vv.vbe_pitch ? (lfb_bytes / g_vv.vbe_pitch) : g_vv.cur_src_h;
        if (max_lines > 0xFFFFu) max_lines = 0xFFFFu;
        pcl->Client_EBX = (pcl->Client_EBX & ~0xFFFFu) | g_vv.vbe_pitch;
        pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | (g_vv.vbe_pitch / bpp_bytes);
        pcl->Client_EDX = (pcl->Client_EDX & ~0xFFFFu) | max_lines;
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        return 1;
    }

    if (ax == 0x4F07u) {
        if (!g_vv.vbe_active || g_vv.cur_src_h == 0u || g_vv.vbe_pitch == 0u) {
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
            return 1;
        }
        uint8_t bh = (uint8_t)((pcl->Client_EBX >> 8) & 0xFFu);
        uint8_t bl = (uint8_t)(pcl->Client_EBX & 0xFFu);
        if (bl == 0x01u) {
            pcl->Client_EBX &= ~0xFF00u;
            pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | g_vv.vbe_disp_x;
            pcl->Client_EDX = (pcl->Client_EDX & ~0xFFFFu) | g_vv.vbe_disp_y;
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        if (bl == 0x00u || bl == 0x80u) {
            uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
            uint32_t bpp_bytes = g_vv.vbe_bytes_pp ? g_vv.vbe_bytes_pp : 1u;
            uint32_t nx, ny;
            if (bh == 0x53u) {
                /* Private tag from resident VBE 2.0 PM SetDisplayStart: DX:CX is byte_offset >> 2 */
                uint32_t dword_off = ((uint32_t)(pcl->Client_EDX & 0xFFFFu) << 16) |
                                     (pcl->Client_ECX & 0xFFFFu);
                if (dword_off >= (lfb_bytes >> 2)) {
                    pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x024Fu;
                    return 1;
                }
                uint32_t byte_off = dword_off << 2;
                ny = byte_off / g_vv.vbe_pitch;
                nx = (byte_off % g_vv.vbe_pitch) / bpp_bytes;
            } else {
                nx = pcl->Client_ECX & 0xFFFFu;
                ny = pcl->Client_EDX & 0xFFFFu;
            }
            if (nx > 4096u || ny > 4096u ||
                ((ny + g_vv.cur_src_h - 1u) * g_vv.vbe_pitch +
                 (nx + g_vv.cur_src_w) * bpp_bytes) > lfb_bytes) {
                pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x024Fu;
                return 1;
            }
            g_vv.vbe_disp_x = (uint16_t)nx;
            g_vv.vbe_disp_y = (uint16_t)ny;
            g_vv.sync.vram_dirty = 1u;
            g_vbe_4f07_cnt++;
            if (g_vcpi_lfb_wb_fixed == 0u && g_vcpi_lfb_wb_scans == 0u && !g_vcpi_lfb_wb_rearmed) {
                g_vcpi_lfb_wb_scans = 8u;
                g_vcpi_lfb_wb_rearmed = 1u;
            }
            maybe_scanout_throttled((bl == 0x80u) ? 1 : 0);
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
        return 1;
    }

    if (ax == 0x4F08u) {
        uint8_t bl = (uint8_t)(pcl->Client_EBX & 0xFFu);
        if (bl == 0x00u || bl == 0x01u) {
            pcl->Client_EBX = (pcl->Client_EBX & ~0xFF00u) | (6u << 8);
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
        } else {
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
        }
        return 1;
    }

    if (ax == 0x4F09u) {
        uint8_t  bl = (uint8_t)(pcl->Client_EBX & 0xFFu);
        uint16_t cnt = (uint16_t)(pcl->Client_ECX & 0xFFFFu);
        uint16_t start = (uint16_t)(pcl->Client_EDX & 0xFFFFu);
        uint32_t base = ((uint32_t)pcl->Client_ES << 4) + (uint16_t)(pcl->Client_EDI & 0xFFFFu);
        if (cnt > 256u) cnt = 256u;
        if (bl == 0x00u || bl == 0x80u) {
            int chg = 0;
            for (uint16_t i = 0u; i < cnt; i++) {
                uint8_t idx = (uint8_t)((start + i) & 0xFFu);
                uint32_t ent = base + (uint32_t)i * 4u;
                uint8_t b6 = lin_read8(ent + 0u) & 0x3Fu;
                uint8_t g6 = lin_read8(ent + 1u) & 0x3Fu;
                uint8_t r6 = lin_read8(ent + 2u) & 0x3Fu;
                if (dac_set_entry(idx, r6, g6, b6))
                    chg = 1;
                hw_mirror_dac_entry(idx, r6, g6, b6);
            }
            if (chg)
                g_vv.sync.pal_dirty = 1u;
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        if (bl == 0x01u) {
            for (uint16_t i = 0u; i < cnt; i++) {
                uint8_t idx = (uint8_t)((start + i) & 0xFFu);
                uint32_t ent = base + (uint32_t)i * 4u;
                lin_write8(ent + 0u, g_vv.dac[idx][2]);
                lin_write8(ent + 1u, g_vv.dac[idx][1]);
                lin_write8(ent + 2u, g_vv.dac[idx][0]);
                lin_write8(ent + 3u, 0u);
            }
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x004Fu;
            return 1;
        }
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | 0x014Fu;
        return 1;
    }

    if (ax == 0x4F15u) {
        passthrough_bios_vbe(pcl);
        return 1;
    }

    return 0;
}

int vv_int10_handler(struct Client_Reg_Struc *pcl) {
    uint16_t ax = (uint16_t)pcl->Client_EAX;
    uint8_t  ah = (uint8_t)(ax >> 8);
    uint8_t  al = (uint8_t)(ax & 0xFFu);
    uint8_t  bh = (uint8_t)((pcl->Client_EBX >> 8) & 0xFFu);
    uint8_t  bl = (uint8_t)(pcl->Client_EBX & 0xFFu);

    uint32_t eax_ebx = ((uint32_t)ax << 16) | (pcl->Client_EBX & 0xFFFFu);
    uint32_t ecx_edx = ((pcl->Client_ECX & 0xFFFFu) << 16) | (pcl->Client_EDX & 0xFFFFu);
    if (ah == 0x0Eu || ah == 0x06u || ah == 0x07u || ah == 0x09u || ah == 0x13u) {
        uint32_t tidx = g_i10_tty_cnt & 7u;
        g_i10_tty[tidx].eax_ebx = eax_ebx;
        g_i10_tty[tidx].ecx_edx = ecx_edx;
        g_i10_tty_cnt++;
    } else if (ah != 0x02u && ah != 0x03u) {
        uint32_t midx = g_i10_misc_cnt & 7u;
        g_i10_misc[midx].eax_ebx = eax_ebx;
        g_i10_misc[midx].ecx_edx = ecx_edx;
        g_i10_misc_cnt++;
    }

    if (ah == 0x4Fu)
        return handle_int10_vbe(pcl);

    /* Auto-activate virtualization on first BIOS AH=00 modeset when scaling is ON */
    if (ah == 0x00u) {
        if ((al & 0x7Fu) > 0x13u) {
            if (g_vv.virt_active)
                vv_deactivate(pcl, 0);
            return 0;
        }
        if (!g_vv.virt_active && g_scaling_enabled && hw_backend_ready()) {
            if (vv_activate(pcl) != 0)
                return 0;
        }
        if (g_vv.virt_active) {
            set_virtual_mode(al);
            render_frame_now();
            return 1;
        }
        return 0;
    }

    if (!g_vv.virt_active)
        return 0;

    switch (ah) {
    case 0x01u: {
        uint8_t ch = (uint8_t)((pcl->Client_ECX >> 8) & 0x3Fu);
        uint8_t cl = (uint8_t)(pcl->Client_ECX & 0x1Fu);
        uint8_t char_h = (uint8_t)((g_vv.regs.crtc[0x09] & 0x1Fu) + 1u);
        if ((ch & 0x20u) == 0u && char_h > 8u && (bda_read8(0x487u) & 0x01u) == 0u &&
            ch <= cl && cl <= 7u && (cl == 7u || ch >= 5u)) {
            ch = (ch == 0u) ? 0u : ((ch >= 6u) ? (uint8_t)(char_h - (8u - ch)) : (uint8_t)((ch * char_h) / 8u));
            cl = (cl >= 6u) ? (uint8_t)(char_h - (8u - cl)) : (uint8_t)((cl * char_h) / 8u);
        }
        g_vv.regs.crtc[0x0A] = ch;
        g_vv.regs.crtc[0x0B] = cl;
        bda_write16(0x460u, (uint16_t)(((uint16_t)ch << 8) | cl));
        g_vv.sync.vram_dirty = 1u;
        return 1;
    }

    case 0x02u: {
        uint8_t pg = bh & 7u;
        uint16_t cols = bda_read16(0x44Au);
        bda_write16(0x450u + (uint32_t)pg * 2u, (uint16_t)(pcl->Client_EDX & 0xFFFFu));
        if (pg == bda_read8(0x462u)) {
            uint8_t row = (uint8_t)((pcl->Client_EDX >> 8) & 0xFFu);
            uint8_t col = (uint8_t)(pcl->Client_EDX & 0xFFu);
            uint16_t cur = (uint16_t)((bda_read16(0x44Eu) >> 1) + (uint32_t)row * cols + col);
            g_vv.regs.crtc[0x0E] = (uint8_t)(cur >> 8);
            g_vv.regs.crtc[0x0F] = (uint8_t)(cur & 0xFFu);
            g_vv.sync.vram_dirty = 1u;
        }
        return 1;
    }

    case 0x03u: {
        uint8_t pg = bh & 7u;
        pcl->Client_EDX = (pcl->Client_EDX & ~0xFFFFu) | bda_read16(0x450u + (uint32_t)pg * 2u);
        pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | bda_read16(0x460u);
        return 1;
    }

    case 0x05u: {
        uint8_t pg = al & 7u;
        uint16_t page_off = (uint16_t)(bda_read16(0x44Cu) * pg);
        uint16_t crtc_start = (is_text_mode() || g_vv.regs.mode <= 0x07u)
                            ? (uint16_t)(page_off >> 1)
                            : ((g_vv.regs.ac[0x10] & 0x40u) ? (uint16_t)(page_off >> 2) : page_off);
        bda_write8(0x462u, pg);
        bda_write16(0x44Eu, page_off);
        g_vv.regs.crtc[0x0C] = (uint8_t)((crtc_start >> 8) & 0xFFu);
        g_vv.regs.crtc[0x0D] = (uint8_t)(crtc_start & 0xFFu);
        g_vv.sync.disp_start = crtc_start;
        if (is_text_mode()) {
            uint16_t cols = bda_read16(0x44Au);
            uint16_t pos  = bda_read16(0x450u + (uint32_t)pg * 2u);
            uint16_t cur  = (uint16_t)(crtc_start + (uint32_t)(pos >> 8) * cols + (pos & 0xFFu));
            g_vv.regs.crtc[0x0E] = (uint8_t)(cur >> 8);
            g_vv.regs.crtc[0x0F] = (uint8_t)(cur & 0xFFu);
        }
        g_vv.sync.vram_dirty = 1u;
        maybe_scanout_throttled(0);
        return 1;
    }

    case 0x06u:
    case 0x07u:
        if (is_text_mode()) {
            text_clear_scroll(al, bh,
                              (uint8_t)((pcl->Client_ECX >> 8) & 0xFFu),
                              (uint8_t)(pcl->Client_ECX & 0xFFu),
                              (uint8_t)((pcl->Client_EDX >> 8) & 0xFFu),
                              (uint8_t)(pcl->Client_EDX & 0xFFu),
                              (ah == 0x07u));
        } else {
            gfx_clear_scroll(al, bh,
                             (uint8_t)((pcl->Client_ECX >> 8) & 0xFFu),
                             (uint8_t)(pcl->Client_ECX & 0xFFu),
                             (uint8_t)((pcl->Client_EDX >> 8) & 0xFFu),
                             (uint8_t)(pcl->Client_EDX & 0xFFu),
                             (ah == 0x07u));
        }
        g_vv.sync.vram_dirty = 1u;
        if (maybe_scanout_throttled(0))
            g_scan_tty_cnt++;
        return 1;

    case 0x08u:
        if (is_text_mode()) {
            uint8_t pg = bh & 7u;
            uint16_t cols = bda_read16(0x44Au);
            uint16_t pos = bda_read16(0x450u + (uint32_t)pg * 2u);
            uint16_t off = (uint16_t)((bda_read16(0x44Cu) * pg) >> 1)
                         + (uint16_t)((pos >> 8) * cols + (pos & 0xFFu));
            const volatile uint16_t *txt = (const volatile uint16_t *)(g_lin_b000 + text_buf_offset());
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | txt[off & 0x3FFFu];
        } else {
            pcl->Client_EAX &= ~0xFFFFu;
        }
        return 1;

    case 0x09u:
    case 0x0Au:
        if (is_text_mode()) {
            uint8_t pg = bh & 7u;
            uint16_t cols = bda_read16(0x44Au);
            uint16_t pos = bda_read16(0x450u + (uint32_t)pg * 2u);
            uint16_t off = (uint16_t)((bda_read16(0x44Cu) * pg) >> 1)
                         + (uint16_t)((pos >> 8) * cols + (pos & 0xFFu));
            volatile uint16_t *txt = (volatile uint16_t *)(g_lin_b000 + text_buf_offset());
            uint16_t cnt = (uint16_t)(pcl->Client_ECX & 0xFFFFu);
            for (uint16_t i = 0; i < cnt; i++) {
                uint32_t idx = (off + i) & 0x3FFFu;
                uint16_t prev = txt[idx];
                txt[idx] = (ah == 0x09u) ? (uint16_t)(((uint16_t)bl << 8) | al) : ((prev & 0xFF00u) | al);
            }
            g_vv.sync.vram_dirty = 1u;
        } else {
            uint8_t pg = bh & 7u;
            uint16_t cols = bda_read16(0x44Au);
            if (cols == 0u) cols = (uint16_t)((g_vv.cur_src_w ? g_vv.cur_src_w : 320u) / 8u);
            uint16_t pos = bda_read16(0x450u + (uint32_t)pg * 2u);
            uint8_t row = (uint8_t)(pos >> 8);
            uint8_t col = (uint8_t)(pos & 0xFFu);
            uint16_t cnt = (uint16_t)(pcl->Client_ECX & 0xFFFFu);
            for (uint16_t i = 0; i < cnt; i++) {
                gfx_plot_glyph(al, bl, row, col, pg, 0);
                col++;
                if (col >= cols) { col = 0u; row++; }
            }
            g_vv.sync.vram_dirty = 1u;
        }
        return 1;

    case 0x0Bu:
        if (bh == 0x00u) {
            g_vv.regs.cga_color = (uint8_t)((g_vv.regs.cga_color & ~0x1Fu) | (bl & 0x1Fu));
            g_vv.regs.ac[0x11]  = bl & 0x3Fu;
        } else if (bh == 0x01u) {
            g_vv.regs.cga_color = (uint8_t)((g_vv.regs.cga_color & ~0x20u) | ((bl & 1u) << 5));
        }
        if (is_cga_gfx_mode())
            sync_cga_ac_palette();
        g_vv.sync.pal_dirty = 1u;
        g_dac_full_dirty = 1u;
        return 1;

    case 0x0Cu:
        gfx_put_pixel((uint32_t)(pcl->Client_ECX & 0xFFFFu),
                      (uint32_t)(pcl->Client_EDX & 0xFFFFu),
                      al, bh & 7u);
        return 1;

    case 0x0Du: {
        uint8_t c = gfx_get_pixel((uint32_t)(pcl->Client_ECX & 0xFFFFu),
                                  (uint32_t)(pcl->Client_EDX & 0xFFFFu),
                                  bh & 7u);
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFu) | c;
        return 1;
    }

    case 0x0Eu:
        tty_put_char(al, bl, bda_read8(0x462u) & 7u, 0);
        return 1;

    case 0x0Fu: {
        uint16_t cols = bda_read16(0x44Au);
        if (cols == 0u) cols = (uint16_t)g_vv.regs.crtc[0x01] + 1u;
        uint8_t cur_m = g_vv.regs.mode;
        if (is_text_mode() && (cur_m > 0x07u || (cur_m >= 0x04u && cur_m <= 0x06u))) {
            uint8_t bm = bda_read8(0x449u) & 0x7Fu;
            cur_m = ((g_vv.regs.gc[0x06] & 0x0Cu) == 0x08u) ? 0x07u
                  : ((bm <= 0x03u) ? bm : 0x03u);
        }
        pcl->Client_EAX = (pcl->Client_EAX & ~0xFFFFu) | ((uint32_t)cols << 8) | cur_m;
        pcl->Client_EBX = (pcl->Client_EBX & ~0xFF00u) | ((uint32_t)bda_read8(0x462u) << 8);
        return 1;
    }

    case 0x10u:
        handle_int10_palette(pcl);
        return 1;

    case 0x11u:
        if (al == 0x30u)
            return 0; /* query ROM font pointer: safe to chain BIOS */
        if (al == 0x03u) {
            g_vv.regs.seq[0x03] = bl & 0x3Fu;
            g_vv.sync.force_redraw = 1u;
            return 1;
        }
        if (al == 0x00u || al == 0x10u) {
            uint8_t  bpc   = bh;
            uint16_t cnt   = (uint16_t)(pcl->Client_ECX & 0xFFFFu);
            uint16_t start = (uint16_t)(pcl->Client_EDX & 0xFFFFu);
            uint16_t es    = pcl->Client_ES;
            uint16_t bp    = (uint16_t)(pcl->Client_EBP & 0xFFFFu);
            if (bpc >= 1u && bpc <= 32u && start < 256u && g_vram) {
                uint32_t base = plane2_block_off(bl);
                for (uint16_t i = 0; i < cnt && (start + i) < 256u; i++) {
                    uint32_t dst_off = base + ((uint32_t)(start + i) << 5);
                    uint16_t goff = (uint16_t)(bp + i * bpc);
                    for (uint32_t r = 0; r < 32u; r++) {
                        uint32_t b = (r < bpc) ? (uint32_t)guest_read8(es, (uint16_t)(goff + r)) : 0u;
                        g_vram[dst_off + r] = (g_vram[dst_off + r] & ~0x00FF0000u) | (b << 16);
                    }
                }
                g_vv.sync.force_redraw = 1u;
                if (al == 0x10u)
                    apply_text_font_height(bpc);
            }
            return 1;
        }
        if (al == 0x01u || al == 0x11u) {
            load_rom_font_block(14u, bl);
            g_vv.sync.force_redraw = 1u;
            if (al == 0x11u)
                apply_text_font_height(14u);
            return 1;
        }
        if (al == 0x02u || al == 0x12u) {
            load_rom_font_block(8u, bl);
            g_vv.sync.force_redraw = 1u;
            if (al == 0x12u)
                apply_text_font_height(8u);
            return 1;
        }
        if (al == 0x04u || al == 0x14u) {
            load_rom_font_block(16u, bl);
            g_vv.sync.force_redraw = 1u;
            if (al == 0x14u)
                apply_text_font_height(16u);
            return 1;
        }
        return 1;

    case 0x12u:
        if (bl == 0x10u) {
            uint16_t info = ((g_vv.regs.misc_out & 0x01u) == 0u) ? 0x0103u : 0x0003u;
            pcl->Client_EBX = (pcl->Client_EBX & ~0xFFFFu) | info;
            pcl->Client_ECX = (pcl->Client_ECX & ~0xFFFFu) | 0x0009u;
            return 1;
        }
        if (bl == 0x30u || bl == 0x31u || bl == 0x33u || bl == 0x34u) {
            if (bl == 0x30u && al <= 2u) {
                g_vv.text_scan_sel = al;
                uint8_t b489 = bda_read8(0x489u) & ~0x90u;
                if (al == 0u)      b489 |= 0x80u;
                else if (al == 2u) b489 |= 0x10u;
                bda_write8(0x489u, b489);
            } else if (bl == 0x31u && al <= 1u) {
                uint8_t b489 = bda_read8(0x489u);
                if (al == 0x00u) bda_write8(0x489u, (uint8_t)(b489 & ~0x08u));
                else             bda_write8(0x489u, (uint8_t)(b489 | 0x08u));
            } else if (bl == 0x33u && al <= 1u) {
                uint8_t b489 = bda_read8(0x489u);
                if (al == 0x00u) bda_write8(0x489u, (uint8_t)(b489 | 0x02u));
                else             bda_write8(0x489u, (uint8_t)(b489 & ~0x02u));
            } else if (bl == 0x34u) {
                uint8_t info = bda_read8(0x487u);
                if (al == 0x00u)      bda_write8(0x487u, (uint8_t)(info & ~0x01u));
                else if (al == 0x01u) bda_write8(0x487u, (uint8_t)(info | 0x01u));
            }
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFu) | 0x12u;
            return 1;
        }
        return 0;

    case 0x13u: {
        uint16_t cnt = (uint16_t)(pcl->Client_ECX & 0xFFFFu);
        uint16_t es  = pcl->Client_ES;
        uint16_t bp  = (uint16_t)(pcl->Client_EBP & 0xFFFFu);
        uint16_t old_pos = bda_read16(0x450u + (uint32_t)(bh & 7u) * 2u);
        bda_write16(0x450u + (uint32_t)(bh & 7u) * 2u, (uint16_t)(pcl->Client_EDX & 0xFFFFu));
        for (uint16_t i = 0; i < cnt; i++) {
            if (al & 0x02u) {
                uint8_t ch = guest_read8(es, (uint16_t)(bp + i * 2u));
                uint8_t at = guest_read8(es, (uint16_t)(bp + i * 2u + 1u));
                tty_put_char(ch, at, bh & 7u, 1);
            } else {
                tty_put_char(guest_read8(es, (uint16_t)(bp + i)), bl, bh & 7u, 1);
            }
        }
        if ((al & 0x01u) == 0u)
            bda_write16(0x450u + (uint32_t)(bh & 7u) * 2u, old_pos);
        if (maybe_scanout_throttled(0))
            g_scan_tty_cnt++;
        return 1;
    }

    case 0x1Au:
        if (al == 0x00u) {
            uint8_t dcc = (g_vv.regs.mode == 0x07u) ? 0x07u : 0x08u;
            pcl->Client_EAX = (pcl->Client_EAX & ~0xFFu) | 0x1Au;
            pcl->Client_EBX = (pcl->Client_EBX & ~0xFFFFu) | dcc;
            return 1;
        }
        return 0;

    case 0x1Bu:
        if ((pcl->Client_EBX & 0xFFFFu) == 0u)
            handle_int10_state_info(pcl);
        return 1;

    case 0x1Cu:
        /* Never chain AH=1Ch Save/Restore Video State into S3 VBIOS against trapped ports */
        return 1;

    case 0x5Fu:
        /* Block Chips & Technologies OEM BIOS probes (e.g. AX=5F00h -> AL=5Fh) while virtualized */
        pcl->Client_EAX &= ~0xFFu;
        return 1;

    case 0x6Fu:
        /* Block Video7 OEM BIOS probes (e.g. AX=6F00h -> BX='V7') while virtualized */
        if (al == 0x00u)
            pcl->Client_EBX &= ~0xFFFFu;
        return 1;

    case 0x70u:
        /* Block Everex OEM BIOS probes (e.g. AX=7000h -> AL=70h) while virtualized */
        pcl->Client_EAX &= ~0xFFu;
        return 1;

    default:
        return 0;
    }
}

/* --- Init, Activate, Deactivate, Cleanup --- */

static void capture_bios_fonts(struct Client_Reg_Struc *pcl) {
    if (g_fonts_captured)
        return;

    uint8_t saved[96];
    vmm_save_client_state(pcl, saved);

    pcl->Client_EAX = 0x1130u;
    pcl->Client_EBX = 0x0600u;
    hw_passthrough_bios_int10(pcl);
    mem_copy(g_font8x16, (const void *)(((uint32_t)pcl->Client_ES << 4) + (pcl->Client_EBP & 0xFFFFu)), 4096u);

    pcl->Client_EAX = 0x1130u;
    pcl->Client_EBX = 0x0200u;
    hw_passthrough_bios_int10(pcl);
    mem_copy(g_font8x14, (const void *)(((uint32_t)pcl->Client_ES << 4) + (pcl->Client_EBP & 0xFFFFu)), 3584u);

    pcl->Client_EAX = 0x1130u;
    pcl->Client_EBX = 0x0300u;
    hw_passthrough_bios_int10(pcl);
    mem_copy(g_font8x8, (const void *)(((uint32_t)pcl->Client_ES << 4) + (pcl->Client_EBP & 0xFFFFu)), 1024u);

    pcl->Client_EAX = 0x1130u;
    pcl->Client_EBX = 0x0400u;
    hw_passthrough_bios_int10(pcl);
    mem_copy(g_font8x8 + 1024u, (const void *)(((uint32_t)pcl->Client_ES << 4) + (pcl->Client_EBP & 0xFFFFu)), 1024u);

    /* Capture genuine ROM Static Functionality Table far pointer via real VBIOS AH=1Bh */
    uint8_t saved_1b[64];
    mem_copy(saved_1b, lin_ptr(0xBFFC0u), 64u);
    mem_zero(lin_ptr(0xBFFC0u), 64u);
    pcl->Client_EAX = 0x1B00u;
    pcl->Client_EBX = 0x0000u;
    pcl->Client_ES  = 0xB800u;
    pcl->Client_EDI = 0x7FC0u;
    hw_passthrough_bios_int10(pcl);
    if ((pcl->Client_EAX & 0xFFu) == 0x1Bu)
        g_rom_sft_farp = *(volatile uint32_t *)lin_ptr(0xBFFC0u);
    mem_copy(lin_ptr(0xBFFC0u), saved_1b, 64u);

    vmm_restore_client_state(pcl, saved);
    g_fonts_captured = 1u;
    load_rom_font_block(16u, 0u);
}

int vv_init(void) {
    g_vm_handle = vmm_get_cur_vm_handle();
    if (!g_vm_handle)
        return -1;

    g_phys_vga     = (uint8_t *)vmm_page_reserve(PR_SYSTEM, 32u, 0u);
    g_unmapped_vga = (uint8_t *)vmm_page_reserve(PR_SYSTEM, 16u, 0u);
    /* Place g_vram (256 KB) before g_lin_a000/b000 (128 KB) so g_prev_vram sits +128 KB mod 256 KB
       away from both g_vram and g_lin_a000, avoiding 256 KB direct-mapped L2 conflict thrashing. */
    g_vram         = (uint32_t *)vmm_page_reserve(PR_SYSTEM, 64u, 0u);
    g_lin_a000     = (uint8_t *)vmm_page_reserve(PR_SYSTEM, 16u, 0u);
    g_lin_b000     = (uint8_t *)vmm_page_reserve(PR_SYSTEM, 16u, 0u);
    g_prev_vram    = (uint8_t *)vmm_page_reserve(PR_SYSTEM, 120u, 0u);
    g_cpu_src16    = (uint16_t *)vmm_page_reserve(PR_SYSTEM, 240u, 0u);
    g_vcpi_pd      = (uint8_t *)vmm_page_reserve(PR_SYSTEM, 1u, 0u);
    g_vcpi_pt0     = (uint8_t *)vmm_page_reserve(PR_SYSTEM, 1u, 0u);

    if ((uint32_t)g_phys_vga == 0xFFFFFFFFu || (uint32_t)g_unmapped_vga == 0xFFFFFFFFu ||
        (uint32_t)g_lin_a000 == 0xFFFFFFFFu || (uint32_t)g_lin_b000 == 0xFFFFFFFFu ||
        (uint32_t)g_vram == 0xFFFFFFFFu || (uint32_t)g_prev_vram == 0xFFFFFFFFu ||
        (uint32_t)g_cpu_src16 == 0xFFFFFFFFu || (uint32_t)g_vcpi_pd == 0xFFFFFFFFu ||
        (uint32_t)g_vcpi_pt0 == 0xFFFFFFFFu) {
        vv_cleanup();
        return -2;
    }

    if (!vmm_page_commit_phys((uint32_t)g_phys_vga >> 12, 32u, 0xA0u,
                              PC_INCR | PC_WRITEABLE | PC_USER | PC_CACHEDIS)) {
        vv_cleanup();
        return -3;
    }

    if (!vmm_page_commit((uint32_t)g_vram      >> 12, 64u,  PD_FIXEDZERO, 0u, PC_FIXED | PC_WRITEABLE | PC_USER) ||
        !vmm_page_commit((uint32_t)g_lin_a000  >> 12, 16u,  PD_FIXEDZERO, 0u, PC_FIXED | PC_WRITEABLE | PC_USER) ||
        !vmm_page_commit((uint32_t)g_lin_b000  >> 12, 16u,  PD_FIXEDZERO, 0u, PC_FIXED | PC_WRITEABLE | PC_USER) ||
        !vmm_page_commit((uint32_t)g_prev_vram >> 12, 120u, PD_FIXEDZERO, 0u, PC_FIXED | PC_WRITEABLE | PC_USER) ||
        !vmm_page_commit((uint32_t)g_cpu_src16 >> 12, 240u, PD_FIXEDZERO, 0u, PC_FIXED | PC_WRITEABLE | PC_USER) ||
        !vmm_page_commit((uint32_t)g_vcpi_pd   >> 12, 1u,   PD_FIXEDZERO, 0u, PC_FIXED | PC_WRITEABLE) ||
        !vmm_page_commit((uint32_t)g_vcpi_pt0  >> 12, 1u,   PD_FIXEDZERO, 0u, PC_FIXED | PC_WRITEABLE)) {
        vv_cleanup();
        return -4;
    }

    for (uint32_t b = 0; b < 256u; b++) {
        uint32_t v = 0u;
        for (uint32_t bit = 0; bit < 8u; bit++) {
            if (b & (0x80u >> bit))
                v |= 1u << (bit << 2);
        }
        g_planar_spread[b] = v;
    }

    probe_v86_pte_map();
    if (g_v86_ptes) {
        g_vcpi_pd_orig_pte  = g_v86_ptes[(uint32_t)g_vcpi_pd >> 12];
        g_vcpi_pt0_orig_pte = g_v86_ptes[(uint32_t)g_vcpi_pt0 >> 12];
    }
    calibrate_tsc_pit2();
    return 0;
}

volatile uint32_t *vv_get_pte_map(void) {
    return g_v86_ptes;
}

uint8_t *vv_get_phys_vga(void) {
    return g_phys_vga;
}

void vv_cleanup(void) {
    if (g_v86_ptes) {
        if (g_vcpi_pd && (uint32_t)g_vcpi_pd != 0xFFFFFFFFu && g_vcpi_pd_orig_pte) {
            g_v86_ptes[(uint32_t)g_vcpi_pd >> 12] = g_vcpi_pd_orig_pte;
            invlpg_addr((uint32_t)g_vcpi_pd);
        }
        if (g_vcpi_pt0 && (uint32_t)g_vcpi_pt0 != 0xFFFFFFFFu && g_vcpi_pt0_orig_pte) {
            g_v86_ptes[(uint32_t)g_vcpi_pt0 >> 12] = g_vcpi_pt0_orig_pte;
            invlpg_addr((uint32_t)g_vcpi_pt0);
        }
    }
    g_vcpi_pd_orig_pte = 0u;
    g_vcpi_pt0_orig_pte = 0u;
    g_vcpi_pt0_valid = 0u;
    g_vcpi_in_pm = 0u;
    g_vcpi_lfb_wb_scans = 0u;
    g_vcpi_lfb_wb_rearmed = 0u;
    g_vcpi_pm_idle_ticks = 0u;
    g_vcpi_pm_last_sw = 0u;
    g_int08_chain_seen = 0u;
    g_pm_tick_lease = 0u;
    g_scan_in_irq = 0u;
    g_vcpi_cr3 = 0u;
    g_vcpi_client_pt0_phys = 0u;
    g_vbe_hash_valid = 0u;
    g_v86_ptes = 0;
    if (g_vv.virt_active && g_vm_handle && g_phys_vga) {
        vmm_lin_map_into_v86((uint32_t)g_phys_vga >> 12, g_vm_handle, 0xA0u, 16u, 0u);
        if (g_vv.b0_mapped) {
            vmm_lin_map_into_v86(((uint32_t)g_phys_vga + 0x10000u) >> 12, g_vm_handle, 0xB0u, 8u, 0u);
            g_vv.b0_mapped = 0u;
        }
        vmm_lin_map_into_v86(((uint32_t)g_phys_vga + 0x18000u) >> 12, g_vm_handle, 0xB8u, 8u, 0u);
        g_vv.virt_active    = 0u;
        g_vv.vbe_active     = 0u;
        g_vv.vbe_mode       = 0u;
        g_vv.windows_mapped = 0u;
        g_vv.planar_trapped = 0u;
        g_vv.b0_trapped     = 0u;
        g_vv.b8_trapped     = 0u;
    }
    if (g_vcpi_pt0 && (uint32_t)g_vcpi_pt0 != 0xFFFFFFFFu) {
        vmm_page_free(g_vcpi_pt0, 0u);
        g_vcpi_pt0 = 0;
    }
    if (g_vcpi_pd && (uint32_t)g_vcpi_pd != 0xFFFFFFFFu) {
        vmm_page_free(g_vcpi_pd, 0u);
        g_vcpi_pd = 0;
    }
    if (g_cpu_src16 && (uint32_t)g_cpu_src16 != 0xFFFFFFFFu) {
        vmm_page_free(g_cpu_src16, 0u);
        g_cpu_src16 = 0;
    }
    if (g_prev_vram && (uint32_t)g_prev_vram != 0xFFFFFFFFu) {
        vmm_page_free(g_prev_vram, 0u);
        g_prev_vram = 0;
    }
    if (g_vram && (uint32_t)g_vram != 0xFFFFFFFFu) {
        vmm_page_free(g_vram, 0u);
        g_vram = 0;
    }
    if (g_lin_b000 && (uint32_t)g_lin_b000 != 0xFFFFFFFFu) {
        vmm_page_free(g_lin_b000, 0u);
        g_lin_b000 = 0;
    }
    if (g_lin_a000 && (uint32_t)g_lin_a000 != 0xFFFFFFFFu) {
        vmm_page_free(g_lin_a000, 0u);
        g_lin_a000 = 0;
    }
    if (g_unmapped_vga && (uint32_t)g_unmapped_vga != 0xFFFFFFFFu) {
        vmm_page_free(g_unmapped_vga, 0u);
        g_unmapped_vga = 0;
    }
    if (g_phys_vga && (uint32_t)g_phys_vga != 0xFFFFFFFFu) {
        vmm_page_free(g_phys_vga, 0u);
        g_phys_vga = 0;
    }
}

int vv_is_active(void) {
    return g_vv.virt_active ? 1 : 0;
}

int vv_activate(struct Client_Reg_Struc *pcl) {
    if (g_vv.virt_active)
        return 0;
    if (!hw_backend_ready() || !pcl || !g_lin_b000 || !g_cpu_src16)
        return -1;

    capture_bios_fonts(pcl);

    /* Save existing video BDA fields and text screen before VBE mode entry changes them */
    uint8_t  orig_mode    = bda_read8(0x449u) & 0x7Fu;
    uint8_t  orig_page    = bda_read8(0x462u) & 7u;
    uint16_t orig_cur     = bda_read16(0x450u + (uint32_t)orig_page * 2u);
    uint16_t orig_cshape  = bda_read16(0x460u);
    uint16_t orig_start   = bda_read16(0x44Eu);
    uint8_t  orig_rows_m1 = bda_read8(0x484u);
    uint16_t orig_char_h  = bda_read16(0x485u);
    uint8_t  saved_49[30], saved_84[7];
    uint32_t saved_a8 = *(volatile uint32_t *)lin_ptr(0x4A8u);
    mem_copy(saved_49, lin_ptr(0x449u), 30u);
    mem_copy(saved_84, lin_ptr(0x484u), 7u);
    if (orig_mode == 0x07u)
        mem_copy(g_lin_b000, lin_ptr(0xB0000u), 32768u);
    else
        mem_copy(g_lin_b000 + 0x8000u, lin_ptr(0xB8000u), 32768u);

    if (orig_mode == 0x07u || orig_mode > 0x07u ||
        (inb_hw(0x3CCu) & 0x01u) == 0u || (bda_read8(0x487u) & 0x0Eu) != 0u) {
        sanitize_s3_bios_bda();
        hw_exec_bios_int10(pcl, 0x0003u, 0u, 0u, 0u);
    }

    int err = hw_enter_display_mode(pcl);
    if (err != 0)
        return err;

    err = hw_install_virt_hooks();
    if (err != 0) {
        hw_leave_display_mode();
        hw_exec_bios_int10(pcl, (orig_mode <= 0x07u) ? orig_mode : 0x03u, 0u, 0u, 0u);
        return err;
    }

    /* Restore DOS video BDA & preserve existing text screen, keeping BDA 0x487 bits 3:1
       cleared and 0x488=0x09 so S3 BIOS calls never treat VGA as inactive. */
    mem_copy(lin_ptr(0x449u), saved_49, 30u);
    mem_copy(lin_ptr(0x484u), saved_84, 3u);
    bda_write8(0x487u, (uint8_t)(saved_84[3] & ~0x0Eu));
    bda_write8(0x488u, 0x09u);
    bda_write8(0x489u, saved_84[5]);
    bda_write8(0x48Au, saved_84[6]);
    *(volatile uint32_t *)lin_ptr(0x4A8u) = saved_a8;

    g_vv.virt_active     = 1u;
    g_vv.windows_mapped  = 0u;
    g_vv.planar_trapped  = 0u;
    g_vv.b0_trapped      = 0u;
    g_vv.b8_trapped      = 0u;
    g_vv.cur_src_w       = 0u;
    g_vv.cur_src_h       = 0u;
    g_vv.front_buf       = 0u;
    g_vv.other_buf_stale = 1u;
    g_vv.blanked_prev    = 0u;
    scaler_reset();
    reset_sync_tracking(0);
    g_vv.text_scan_sel = (saved_84[5] & 0x80u) ? 0u : ((saved_84[5] & 0x10u) ? 2u : 1u);

    uint8_t init_mode = (orig_mode <= 0x07u) ? orig_mode : 0x03u;
    set_virtual_mode((uint8_t)(init_mode | 0x80u));
    if (orig_mode <= 0x03u || orig_mode == 0x07u) {
        if (orig_char_h >= 2u && orig_char_h <= 32u &&
            orig_rows_m1 >= 11u && orig_rows_m1 <= 99u) {
            uint32_t dbl = ((g_vv.regs.crtc[0x09] & 0x80u) != 0u) ? 2u : 1u;
            uint32_t vde = (uint32_t)(orig_rows_m1 + 1u) * orig_char_h * dbl - 1u;
            load_rom_font_block((uint8_t)orig_char_h, 0u);
            g_vv.regs.crtc[0x12] = (uint8_t)(vde & 0xFFu);
            g_vv.regs.crtc[0x07] = (uint8_t)((g_vv.regs.crtc[0x07] & ~0x42u)
                                 | ((vde & 0x100u) ? 0x02u : 0u)
                                 | ((vde & 0x200u) ? 0x40u : 0u));
            g_vv.regs.crtc[0x09] = (uint8_t)((g_vv.regs.crtc[0x09] & ~0x1Fu) | (orig_char_h - 1u));
            g_vv.regs.crtc[0x0A] = (uint8_t)((orig_cshape >> 8) & 0x3Fu);
            g_vv.regs.crtc[0x0B] = (uint8_t)(orig_cshape & 0x1Fu);
            if (orig_mode == 0x07u)
                g_vv.regs.crtc[0x14] = (orig_char_h >= 14u) ? 0x0Du : (uint8_t)(orig_char_h - 1u);
            bda_write8(0x484u, orig_rows_m1);
            bda_write16(0x485u, orig_char_h);
            bda_write16(0x460u, orig_cshape);
            sync_geom_and_mapping();
        }
        bda_write8(0x462u, orig_page);
        bda_write16(0x44Eu, orig_start);
        bda_write16(0x450u + (uint32_t)orig_page * 2u, orig_cur);
        uint16_t cols = bda_read16(0x44Au);
        if (cols == 0u) cols = 80u;
        g_vv.regs.crtc[0x0C] = (uint8_t)((orig_start >> 9) & 0xFFu);
        g_vv.regs.crtc[0x0D] = (uint8_t)((orig_start >> 1) & 0xFFu);
        g_vv.sync.disp_start = (uint16_t)((orig_start >> 1) & 0xFFFFu);
        uint16_t cur = (uint16_t)((orig_start >> 1) + ((orig_cur >> 8) * cols) + (orig_cur & 0xFFu));
        g_vv.regs.crtc[0x0E] = (uint8_t)(cur >> 8);
        g_vv.regs.crtc[0x0F] = (uint8_t)(cur & 0xFFu);
    }

    g_vv.sync.force_redraw = 1u;
    render_frame_now();
    return 0;
}

void vv_deactivate(struct Client_Reg_Struc *pcl, int restore_bios_mode) {
    if (!g_vv.virt_active)
        return;

    int text_now = (!g_vv.vbe_active && is_text_mode()) ? 1 : 0;
    uint32_t txt_off = text_buf_offset();
    uint8_t bm = bda_read8(0x449u) & 0x7Fu;
    uint8_t cur_mode = text_now ? ((txt_off == 0u) ? 0x07u : ((bm <= 0x03u) ? bm : 0x03u)) : g_vv.regs.mode;
    uint8_t cur_pg = bda_read8(0x462u) & 7u;
    uint16_t cur_pos = bda_read16(0x450u + (uint32_t)cur_pg * 2u);
    uint16_t cur_cols = bda_read16(0x44Au);
    if (cur_cols == 0u || cur_cols > 80u) cur_cols = 80u;
    uint8_t cur_rows_m1 = bda_read8(0x484u);
    uint16_t cur_char_h = bda_read16(0x485u);
    uint8_t saved_scan_sel = g_vv.text_scan_sel;
    uint32_t copy_len = (uint32_t)(cur_rows_m1 + 1u) * cur_cols * 2u;
    if (copy_len == 0u || copy_len > 8000u)
        copy_len = (cur_char_h <= 8u) ? 8000u : ((cur_char_h <= 14u) ? 4480u : 4000u);
    if (text_now && restore_bios_mode != 2) {
        uint32_t start_byte = ((((uint32_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]) << 1) & 0x7FFEu;
        const uint8_t *tbase = g_lin_b000 + txt_off;
        for (uint32_t i = 0; i < copy_len; i++)
            v_deact_txt[i] = tbase[(start_byte + i) & 0x7FFFu];
    }

    hw_leave_display_mode();
    if (g_vm_handle && g_phys_vga) {
        vmm_lin_map_into_v86((uint32_t)g_phys_vga >> 12, g_vm_handle, 0xA0u, 16u, 0u);
        if (g_vv.b0_mapped) {
            vmm_lin_map_into_v86(((uint32_t)g_phys_vga + 0x10000u) >> 12, g_vm_handle, 0xB0u, 8u, 0u);
            g_vv.b0_mapped = 0u;
        }
        vmm_lin_map_into_v86(((uint32_t)g_phys_vga + 0x18000u) >> 12, g_vm_handle, 0xB8u, 8u, 0u);
        vmm_flush_tlb();
    }
    g_vv.planar_trapped = 0u;
    g_vv.b0_trapped     = 0u;
    g_vv.b8_trapped     = 0u;
    g_vv.windows_mapped = 0u;
    g_vv.virt_active    = 0u;
    g_vv.vbe_active     = 0u;
    g_vv.vbe_mode       = 0u;
    g_vv.vbe_bpp        = 0u;
    g_vv.vbe_is_555     = 0u;
    g_vv.vbe_bytes_pp   = 0u;
    g_vv.vbe_pitch      = 0u;
    g_vv.vbe_bank       = 0u;
    g_vv.vbe_disp_x     = 0u;
    g_vv.vbe_disp_y     = 0u;
    g_vv.was_gfx        = 0u;
    g_vv.cur_src_w      = 0u;
    g_vv.cur_src_h      = 0u;
    g_hw_dac_init_done  = 0u;
    g_hw_dac_pend       = 0u;
    g_hw_dac_state_valid = 0u;
    g_int08_chain_seen  = 0u;
    g_pm_tick_lease     = 0u;
    g_scan_in_irq       = 0u;
    g_vcpi_lfb_wb_scans = 0u;
    g_vcpi_lfb_wb_rearmed = 0u;
    g_vcpi_pm_idle_ticks = 0u;
    g_vbe_hash_valid    = 0u;
    if (g_vcpi_pt0_valid)
        vcpi_sync_pt0_windows();
    scaler_reset();
    hw_remove_virt_hooks();

    sanitize_s3_bios_bda();
    (void)inb_hw(0x3DAu);
    outb_hw(0x3C0u, 0x20u);

    if (restore_bios_mode && pcl) {
        if (restore_bios_mode == 2) {
            hw_exec_bios_int10(pcl, 0x1202u, 0x0030u, 0u, 0u);
            hw_exec_bios_int10(pcl, 0x0003u, 0u, 0u, 0u);
        } else {
            uint8_t target_mode = text_now ? cur_mode : 0x03u;
            uint8_t scan_sel = (text_now && saved_scan_sel <= 2u) ? saved_scan_sel : 2u;
            hw_exec_bios_int10(pcl, (uint16_t)(0x1200u | scan_sel), 0x0030u, 0u, 0u);
            if (target_mode == 0x07u) {
                hw_exec_bios_int10(pcl, 0x0003u, 0u, 0u, 0u);
                hw_exec_bios_int10(pcl, 0x0007u, 0u, 0u, 0u);
            } else {
                hw_exec_bios_int10(pcl, target_mode, 0u, 0u, 0u);
            }
            if (text_now && (cur_mode <= 0x03u || cur_mode == 0x07u)) {
                if (cur_char_h == 8u && !(scan_sel == 0u && cur_mode <= 0x03u))
                    hw_exec_bios_int10(pcl, 0x1112u, 0u, 0u, 0u);
                else if (cur_char_h == 14u && scan_sel == 2u)
                    hw_exec_bios_int10(pcl, 0x1111u, 0u, 0u, 0u);
                mem_copy(lin_ptr((cur_mode == 0x07u) ? 0xB0000u : 0xB8000u), v_deact_txt, copy_len);
                hw_exec_bios_int10(pcl, 0x0200u, 0u, 0u, cur_pos);
            }
        }
    }
}

void vv_set_lb1610_mode(void) {
    if (g_vv.virt_active && g_vv.cur_src_w && g_vv.cur_src_h) {
        configure_active_scaler(1);
        g_vbe_hash_valid = 0u;
        g_vv.sync.force_redraw = 1u;
        render_frame_now();
    }
}

void vv_refresh_scaler(void) {
    vv_set_lb1610_mode();
}

int vv_reconfigure_display(struct Client_Reg_Struc *pcl) {
    if (!g_vv.virt_active || !pcl)
        return -1;

    /* Immediately gate async IRQ0 (vv_on_tick) / INT 16h scanouts during transition */
    g_vv.virt_active = 0u;
    __asm__ volatile("" ::: "memory");

    /* Hitless fast path: when physical VBE mode & LFB base are unchanged (e.g. switching
       `savage_ix_s2 <-> cpu` on 1024x768 0x0117), toggle streams in place at VBlank
       with zero VBIOS INT 10h calls and zero V86 page-table or hook churn. */
    if (hw_can_switch_in_place() && hw_switch_in_place() == 0) {
        if (g_vv.vbe_active) {
            struct VbeVirtModeInfo vm;
            if (hw_vbe_lookup_virt_mode(g_vv.vbe_mode, &vm)) {
                g_vv.cur_src_w       = vm.w;
                g_vv.cur_src_h       = vm.h;
                g_vv.front_buf       = 0u;
                g_vv.other_buf_stale = 1u;
                g_vv.blanked_prev    = 0u;
                scaler_reset();
                reset_sync_tracking(1);
                clear_hw_overlay_buffers(vm.w, vm.h);
                __asm__ volatile("" ::: "memory");
                g_vv.virt_active     = 1u;
                configure_active_scaler(1);
                maybe_mirror_dac_init();
                render_frame_now();
                return 0;
            }
            g_vv.vbe_active = 0u;
        }
        g_vv.cur_src_w       = 0u;
        g_vv.cur_src_h       = 0u;
        g_vv.front_buf       = 0u;
        g_vv.other_buf_stale = 1u;
        g_vv.blanked_prev    = 0u;
        scaler_reset();
        reset_sync_tracking(1);
        g_vv.sync.disp_start = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]);
        __asm__ volatile("" ::: "memory");
        g_vv.virt_active     = 1u;
        sync_geom_and_mapping();
        maybe_mirror_dac_init();
        render_frame_now();
        return 0;
    }

    /* Full VBE mode change (e.g. MAXW/MAXH changed): remove virt hooks and reset the
       physical VBIOS cleanly through Mode 03h (identical to OFF + ON) while keeping
       all virtual VGA VRAM (`g_vram`, `g_lin_a000`, `g_lin_b000`, `g_vv.regs`) intact. */
    int text_now = (!g_vv.vbe_active && is_text_mode()) ? 1 : 0;
    uint32_t txt_off = text_buf_offset();
    uint8_t cur_pg = bda_read8(0x462u) & 7u;
    uint16_t cur_pos = bda_read16(0x450u + (uint32_t)cur_pg * 2u);
    uint16_t cur_cols = bda_read16(0x44Au);
    if (cur_cols == 0u || cur_cols > 80u) cur_cols = 80u;
    uint8_t cur_rows_m1 = bda_read8(0x484u);
    uint32_t copy_len = (uint32_t)(cur_rows_m1 + 1u) * cur_cols * 2u;
    if (copy_len == 0u || copy_len > 8000u) copy_len = 4000u;
    if (text_now) {
        uint32_t start_byte = ((((uint32_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]) << 1) & 0x7FFEu;
        const uint8_t *tbase = g_lin_b000 + txt_off;
        for (uint32_t i = 0; i < copy_len; i++)
            v_deact_txt[i] = tbase[(start_byte + i) & 0x7FFFu];
    }

    uint8_t saved_49[30], saved_84[7];
    uint32_t saved_a8 = *(volatile uint32_t *)lin_ptr(0x4A8u);
    mem_copy(saved_49, lin_ptr(0x449u), 30u);
    mem_copy(saved_84, lin_ptr(0x484u), 7u);

    hw_leave_display_mode();
    if (g_vm_handle && g_phys_vga) {
        vmm_lin_map_into_v86((uint32_t)g_phys_vga >> 12, g_vm_handle, 0xA0u, 16u, 0u);
        if (g_vv.b0_mapped) {
            vmm_lin_map_into_v86(((uint32_t)g_phys_vga + 0x10000u) >> 12, g_vm_handle, 0xB0u, 8u, 0u);
            g_vv.b0_mapped = 0u;
        }
        vmm_lin_map_into_v86(((uint32_t)g_phys_vga + 0x18000u) >> 12, g_vm_handle, 0xB8u, 8u, 0u);
        vmm_flush_tlb();
    }
    g_vv.planar_trapped = 0u;
    g_vv.b0_trapped     = 0u;
    g_vv.b8_trapped     = 0u;
    g_vv.windows_mapped = 0u;
    scaler_reset();
    hw_remove_virt_hooks();

    sanitize_s3_bios_bda();
    (void)inb_hw(0x3DAu);
    outb_hw(0x3C0u, 0x20u);
    hw_exec_bios_int10(pcl, 0x0003u, 0u, 0u, 0u);

    int err = hw_enter_display_mode(pcl);
    if (err == 0) {
        err = hw_install_virt_hooks();
        if (err != 0)
            hw_leave_display_mode();
    }
    if (err != 0) {
        g_vv.vbe_active = 0u;
        g_scaling_enabled = 0u;
        sanitize_s3_bios_bda();
        hw_exec_bios_int10(pcl, 0x0003u, 0u, 0u, 0u);
        if (text_now) {
            mem_copy(lin_ptr(0xB8000u), v_deact_txt, copy_len);
            hw_exec_bios_int10(pcl, 0x0200u, 0u, 0u, cur_pos);
        }
        return err;
    }

    mem_copy(lin_ptr(0x449u), saved_49, 30u);
    mem_copy(lin_ptr(0x484u), saved_84, 3u);
    bda_write8(0x487u, (uint8_t)(saved_84[3] & ~0x0Eu));
    bda_write8(0x488u, 0x09u);
    bda_write8(0x489u, saved_84[5]);
    bda_write8(0x48Au, saved_84[6]);
    *(volatile uint32_t *)lin_ptr(0x4A8u) = saved_a8;

    if (g_vv.vbe_active) {
        struct VbeVirtModeInfo vm;
        uint8_t *vbe_lfb = hw_get_vbe_lfb_lin();
        uint32_t lfb_bytes = hw_get_vbe_lfb_bytes();
        if (vbe_lfb && lfb_bytes != 0u && hw_vbe_lookup_virt_mode(g_vv.vbe_mode, &vm)) {
            uint32_t bank_off = (uint32_t)g_vv.vbe_bank << 16;
            if (bank_off >= lfb_bytes) {
                bank_off = 0u;
                g_vv.vbe_bank = 0u;
            }
            if (g_vm_handle) {
                vmm_lin_map_into_v86(((uint32_t)vbe_lfb + bank_off) >> 12, g_vm_handle, 0xA0u, 16u, 0u);
                vmm_flush_tlb();
            }
            g_vv.windows_mapped  = 1u;
            g_vv.planar_trapped  = 0u;
            g_vcpi_map_dirty     = 1u;
            if (g_vcpi_pt0_valid)
                vcpi_sync_pt0_windows();
            g_vv.cur_src_w       = vm.w;
            g_vv.cur_src_h       = vm.h;
            g_vv.front_buf       = 0u;
            g_vv.other_buf_stale = 1u;
            g_vv.blanked_prev    = 0u;
            reset_sync_tracking(1);
            clear_hw_overlay_buffers(vm.w, vm.h);
            __asm__ volatile("" ::: "memory");
            g_vv.virt_active     = 1u;
            configure_active_scaler(1);
            hw_mirror_dac_init();
            render_frame_now();
            return 0;
        }
        g_vv.vbe_active = 0u;
    }

    g_vv.cur_src_w       = 0u;
    g_vv.cur_src_h       = 0u;
    g_vv.front_buf       = 0u;
    g_vv.other_buf_stale = 1u;
    g_vv.blanked_prev    = 0u;
    reset_sync_tracking(1);
    g_vv.sync.disp_start = (uint16_t)(((uint16_t)g_vv.regs.crtc[0x0C] << 8) | g_vv.regs.crtc[0x0D]);
    __asm__ volatile("" ::: "memory");
    g_vv.virt_active     = 1u;
    sync_geom_and_mapping();
    hw_mirror_dac_init();
    render_frame_now();
    return 0;
}

static void tick_scanout_step(void) {
    if (!g_vv.virt_active)
        return;
    g_tick_count++;
    uint64_t now = read_tsc();
    uint16_t bda_tick = bda_read16(0x46Cu);
    tsc_calib_update(now, bda_tick);
    if (g_vv.sync.has_vsync_poll) {
        if ((uint16_t)(bda_tick - g_vv.sync.last_vsync_bda) < 2u) {
            int vb_done = vsync70_mode_active()
                        ? (now >= g_v70_vb_end_tsc)
                        : ((inb_hw(0x3DAu) & 0x08u) == 0u);
            if (g_vv.sync.vblank_pending && vb_done &&
                (now - g_vv.sync.vblank_arm_tsc) >= 1500000ULL) {
                g_vv.sync.vblank_pending = 0u;
                if (!vsync70_mode_active() || vsync70_should_scanout(now)) {
                    g_scan_in_irq = 1u;
                    if (maybe_scanout_throttled(1))
                        g_scan_tick_cnt++;
                    g_scan_in_irq = 0u;
                }
            }
            return;
        }
        g_vv.sync.has_vsync_poll = 0u;
        g_vv.sync.vblank_pending = 0u;
    }
    g_scan_in_irq = 1u;
    if (maybe_scanout_throttled(0))
        g_scan_tick_cnt++;
    g_scan_in_irq = 0u;
}

void vv_on_tick(void) {
    g_int08_chain_seen = 1u;
    if (g_pm_tick_lease > 0u)
        g_pm_tick_lease--;
    if (g_vcpi_in_pm) {
        if (g_vcpi_pm_switch_cnt != g_vcpi_pm_last_sw) {
            g_vcpi_pm_last_sw = g_vcpi_pm_switch_cnt;
            g_vcpi_pm_idle_ticks = 0u;
        } else {
            g_vcpi_pm_idle_ticks++;
            if (g_vcpi_pm_idle_ticks >= 4u) {
                g_vcpi_in_pm = 0u;
                g_vcpi_pm_idle_ticks = 0u;
            }
        }
    }
    if (!g_vv.virt_active) {
        g_tick_count++;
        return;
    }
    tick_scanout_step();
}

void vv_on_tick_ivt08(void) {
    if (g_int08_chain_seen) {
        g_int08_chain_seen = 0u;
        return;
    }
    g_ivt08_pm_cnt++;
    g_pm_tick_lease = 36u;
    tick_scanout_step();
}

void vv_on_int16(struct Client_Reg_Struc *pcl) {
    g_i16_cnt++;
    if (!g_vv.virt_active)
        return;
    uint8_t ah = (uint8_t)((pcl->Client_EAX >> 8) & 0xFFu);
    if (ah == 0x00u || ah == 0x10u || ((ah == 0x01u || ah == 0x11u) && g_vv.sync.vram_dirty)) {
        if ((ah == 0x01u || ah == 0x11u) && g_vv.sync.has_vsync_poll) {
            uint16_t bda_tick = bda_read16(0x46Cu);
            if ((uint16_t)(bda_tick - g_vv.sync.last_vsync_bda) < 2u)
                return;
        }
        render_frame_now();
        g_vv.sync.last_scan_tsc = read_tsc();
        g_vv.sync.last_scan_bda = bda_read16(0x46Cu);
        g_scan_i16_cnt++;
    }
}

void vv_on_vcpi(struct Client_Reg_Struc *pcl) {
    if (!pcl)
        return;
    g_int67_any_cnt++;
    uint16_t ax = (uint16_t)(pcl->Client_EAX & 0xFFFFu);
    if (ax == 0xDE01u) {
        g_vcpi_entry_cnt++;
        g_vcpi_in_pm = 1u;
        g_vcpi_pm_idle_ticks = 0u;
        g_vcpi_map_dirty = 1u;
        g_int08_chain_seen = 0u;
        if (g_vv.virt_active && g_hw_dac_mirror_stale)
            hw_mirror_dac_init();
        return;
    }
    if (ax == 0xDE05u) {
        uint32_t freed = pcl->Client_EDX & 0xFFFFF000u;
        if (freed == 0u || freed == g_vcpi_cr3 || freed == g_vcpi_client_pt0_phys) {
            g_vcpi_pt0_valid = 0u;
            g_vcpi_cr3 = 0u;
            g_vcpi_client_pt0_phys = 0u;
            g_vcpi_in_pm = 0u;
            g_vcpi_pm_idle_ticks = 0u;
            g_vcpi_pm_last_sw = g_vcpi_pm_switch_cnt;
        }
        return;
    }
    if (ax != 0xDE0Cu)
        return;

    g_vcpi_pm_switch_cnt++;
    g_vcpi_in_pm = 1u;
    g_vcpi_pm_idle_ticks = 0u;
    g_int08_chain_seen = 0u;
    if (g_vv.virt_active && g_hw_dac_mirror_stale)
        hw_mirror_dac_init();

    uint32_t esi = pcl->Client_ESI;
    if (esi >= 0x00000500u && esi <= 0x000FFFF0u && g_v86_ptes && g_vcpi_pd && g_vcpi_pt0 &&
        (g_v86_ptes[esi >> 12] & 0x01u) != 0u &&
        (g_v86_ptes[(esi + 3u) >> 12] & 0x01u) != 0u) {
        uint32_t cr3_raw = *(const volatile uint32_t *)lin_ptr(esi);
        uint32_t cr3 = cr3_raw & 0xFFFFF000u;
        if (cr3 >= 0x00001000u && cr3 < 0xF0000000u) {
            if (!g_vcpi_pt0_valid || cr3 != g_vcpi_cr3) {
                if (vcpi_map_phys_page(g_vcpi_pd, cr3)) {
                    uint32_t pde0 = ((const volatile uint32_t *)g_vcpi_pd)[0];
                    uint32_t pt0_phys = pde0 & 0xFFFFF000u;
                    if ((pde0 & 0x81u) == 0x01u && pt0_phys >= 0x00001000u &&
                        pt0_phys < 0xF0000000u && pt0_phys != cr3) {
                        if (vcpi_map_phys_page(g_vcpi_pt0, pt0_phys)) {
                            const volatile uint32_t *pt0 = (const volatile uint32_t *)g_vcpi_pt0;
                            if ((pt0[0] & 0xFFFFF001u) == 0x00000001u &&
                                (pt0[1] & 0xFFFFF001u) == 0x00001001u) {
                                g_vcpi_cr3 = cr3;
                                g_vcpi_client_pt0_phys = pt0_phys;
                                g_vcpi_pt0_valid = 1u;
                                g_vcpi_map_dirty = 1u;
                            }
                        }
                    }
                }
            }
            if (g_vcpi_pt0_valid) {
                vcpi_sync_pt0_windows();
                if (g_vv.virt_active && g_vv.vbe_active && g_vcpi_lfb_wb_scans > 0u) {
                    if (vcpi_enable_client_vbe_lfb_wb() > 0u)
                        g_vcpi_lfb_wb_scans = 0u;
                    else
                        g_vcpi_lfb_wb_scans--;
                }
            }
        }
    }

    if (g_vv.virt_active &&
        (read_tsc() - g_vv.sync.last_scan_tsc) >= (uint64_t)g_frame_cycles) {
        outb_hw(0x20u, 0x0Bu);
        uint8_t pic_m = inb_hw(0x20u);
        outb_hw(0x20u, 0x0Au);
        outb_hw(0xA0u, 0x0Bu);
        uint8_t pic_s = inb_hw(0xA0u);
        outb_hw(0xA0u, 0x0Au);
        int irq_safe = ((pic_m == 0u && pic_s == 0u) ||
                        (pic_m == 0x02u && pic_s == 0u) ||
                        (pic_m == 0x04u && pic_s == 0x10u));
        if (irq_safe) {
            g_scan_in_irq = ((pic_m | pic_s) != 0u) ? 1u : 0u;
            if (maybe_scanout_throttled(0))
                g_vcpi_post_eoi_cnt++;
            g_scan_in_irq = 0u;
        }
    }
}

void vv_on_int33(struct Client_Reg_Struc *pcl) {
    g_int33_cnt++;
    if (!g_vv.virt_active || !pcl)
        return;
    uint16_t ax = (uint16_t)(pcl->Client_EAX & 0xFFFFu);
    if (ax == 0x0003u || ax == 0x0005u || ax == 0x0006u || ax == 0x000Bu) {
        if (g_vv.sync.has_vsync_poll) {
            uint16_t bda_tick = bda_read16(0x46Cu);
            if ((uint16_t)(bda_tick - g_vv.sync.last_vsync_bda) < 2u)
                return;
        }
        maybe_scanout_throttled(0);
    }
}

void vv_get_dbg(uint32_t idx, uint32_t *out_a, uint32_t *out_b) {
    if (idx == 0u) {
        for (uint32_t i = 0; i < 8u; i++) {
            g_snap_misc[i] = g_i10_misc[(g_i10_misc_cnt - 8u + i) & 7u];
            g_snap_tty[i]  = g_i10_tty[(g_i10_tty_cnt - 8u + i) & 7u];
        }
        if (g_lin_b000) {
            uint16_t pos = bda_read16(0x450u);
            uint32_t row = (uint32_t)(pos >> 8);
            row = (row >= 2u) ? (row - 2u) : 0u;
            uint32_t cols = bda_read16(0x44Au);
            if (cols == 0u) cols = 80u;
            uint32_t off = (row * cols * 2u) & 0x7FFCu;
            if (off > 0x7FE0u) off = 0u;
            const volatile uint32_t *p = (const volatile uint32_t *)(g_lin_b000 + text_buf_offset() + off);
            for (uint32_t i = 0; i < 8u; i++)
                g_snap_vtxt[i] = p[i];
        }
        *out_a = ((uint32_t)g_vv.regs.mode << 24) | ((uint32_t)g_vv.windows_mapped << 16)
               | ((uint32_t)g_vv.planar_trapped << 8) | (uint32_t)g_vv.virt_active;
        *out_b = ((uint32_t)g_vv.cur_src_w << 16) | (g_vv.cur_src_h & 0xFFFFu);
    } else if (idx == 1u) {
        *out_a = ((uint32_t)g_vv.regs.crtc[0x0C] << 24) | ((uint32_t)g_vv.regs.crtc[0x0D] << 16)
               | ((uint32_t)g_vv.regs.crtc[0x0E] << 8)  | (uint32_t)g_vv.regs.crtc[0x0F];
        *out_b = ((uint32_t)bda_read16(0x450u) << 16) | ((uint32_t)bda_read8(0x449u) << 8)
               | (uint32_t)bda_read8(0x462u);
    } else if (idx == 2u) {
        *out_a = g_tick_count;
        *out_b = ((uint32_t)bda_read16(0x46Cu) << 16) | ((uint32_t)inb_hw(0x21u) << 8)
               | (uint32_t)bda_read8(0x484u);
    } else if (idx == 3u) {
        *out_a = ((uint32_t)g_vv.regs.crtc[0x01] << 24) | ((uint32_t)g_vv.regs.crtc[0x07] << 16)
               | ((uint32_t)g_vv.regs.crtc[0x09] << 8)  | (uint32_t)g_vv.regs.crtc[0x13];
        *out_b = ((uint32_t)g_vv.regs.ac[0x10] << 24) | ((uint32_t)g_vv.regs.ac[0x13] << 16)
               | ((uint32_t)g_vv.regs.seq[0x02] << 8) | (uint32_t)g_vv.regs.seq[0x04];
    } else if (idx >= 4u && idx < 12u) {
        *out_a = g_snap_misc[idx - 4u].eax_ebx;
        *out_b = g_snap_misc[idx - 4u].ecx_edx;
    } else if (idx >= 12u && idx < 20u) {
        *out_a = g_snap_tty[idx - 12u].eax_ebx;
        *out_b = g_snap_tty[idx - 12u].ecx_edx;
    } else if (idx >= 20u && idx < 24u) {
        *out_a = g_snap_vtxt[(idx - 20u) * 2u];
        *out_b = g_snap_vtxt[(idx - 20u) * 2u + 1u];
    } else if (idx == 24u) {
        *out_a = (g_i10_tty_cnt << 16) | (g_i10_misc_cnt & 0xFFFFu);
        *out_b = bda_read16(0x44Au);
    } else if (idx == 25u) {
        *out_a = (g_scan_tick_cnt << 16) | (g_scan_tty_cnt & 0xFFFFu);
        *out_b = (g_scan_i16_cnt << 16) | (g_i16_cnt & 0xFFFFu);
    } else if (idx == 26u) {
        *out_a = g_pf_unhandled_cnt;
        *out_b = g_pf_last_csip;
    } else {
        *out_a = g_pf_last_op;
        *out_b = ((g_v86_ptes != 0) ? 0x01000000u : 0u)
               | ((uint32_t)scaler_is_single_buffered() << 17)
               | ((uint32_t)g_vv.front_buf << 16)
               | ((uint32_t)g_vv.regs.crtc[0x11] << 8)
               | g_vv.regs.seq[0x01];
    }
}

void vv_get_vbe_status(uint32_t *out_eax, uint32_t *out_ebx, uint32_t *out_ecx,
                       uint32_t *out_edx, uint32_t *out_esi, uint32_t *out_edi) {
    if (out_eax) {
        *out_eax = (g_cfg_vbe_virt ? 1u : 0u)
                 | (g_vv.vbe_active ? 2u : 0u)
                 | (hw_get_vbe_lfb_lin() ? 4u : 0u)
                 | (g_vcpi_pt0_valid ? 8u : 0u)
                 | (g_vcpi_in_pm ? 16u : 0u)
                 | (g_vv.vbe_is_555 ? 32u : 0u)
                 | ((uint32_t)g_vv.vbe_bpp << 8)
                 | ((uint32_t)g_vv.vbe_mode << 16);
    }
    if (out_ebx) *out_ebx = hw_get_vbe_lfb_phys();
    if (out_ecx) *out_ecx = hw_get_vbe_lfb_bytes();
    if (out_edx) *out_edx = ((uint32_t)g_vv.vbe_pitch << 16) | (uint32_t)g_vv.vbe_bank;
    if (out_esi) *out_esi = (g_vcpi_entry_cnt << 16) | (g_vcpi_pm_switch_cnt & 0xFFFFu);
    if (out_edi) *out_edi = (g_vbe_4f05_cnt << 16) | (g_vbe_4f07_cnt & 0xFFFFu);
}

void vv_get_vbe_dbg(uint32_t idx, uint32_t *out_a, uint32_t *out_b) {
    if (idx == 0u) {
        if (g_vcpi_cr3 != 0u) {
            *out_a = g_vcpi_cr3;
            *out_b = g_vcpi_client_pt0_phys;
        } else {
            *out_a = hw_get_int67_orig();
            *out_b = hw_get_int67_cb();
        }
    } else if (idx == 1u) {
        *out_a = (g_vcpi_entry_cnt << 16) | (g_ivt08_pm_cnt & 0xFFFFu);
        *out_b = g_vcpi_pm_switch_cnt;
    } else if (idx == 2u) {
        *out_a = (g_vcpi_post_eoi_cnt << 16) | (g_hw_dac_sync_cnt & 0xFFFFu);
        *out_b = g_frame_cycles;
    } else {
        *out_a = ((g_vbe_4f05_cnt & 0xFFFu) << 20)
               | ((g_vbe_4f07_cnt & 0xFFu) << 12)
               | (g_vcpi_lfb_wb_fixed & 0xFFFu);
        *out_b = ((uint32_t)(hw_get_int67_mode() & 3u) << 30)
               | ((uint32_t)(g_hw_dac_read_state & 3u) << 28)
               | ((g_int67_any_cnt & 0x0FFFu) << 16)
               | (g_int33_cnt & 0xFFFFu);
    }
}
