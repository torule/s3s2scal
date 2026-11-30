/*
 * hw_ct_hiqv.c - Chips & Technologies HiQV (`ct_hiqv`) Multimedia Overlay Driver
 *
 * Supports PCI Vendor 0x102C HiQV family controllers with integrated Multimedia
 * Playback Engines (MR00..MR3C):
 *   - 0x00E0: CT65550 (HiQV32)
 *   - 0x00E4: CT65554 (HiQV64)
 *   - 0x00E5: CT65555 (HiQVPro)
 *   - 0x00F4: CT68554 (HiQVision)
 *   - 0x00C0: CT69000 (HiQVideo)
 *   - 0x0C30: CT69030 (HiQVideo Dual-Channel, Pipe A)
 *
 * All register programming uses Ring-0 CLI-serialized PIO (`0x3D0..0x3D7`) with
 * port-index save/restore so every HiQV model (including CT65550, which lacks
 * MMIO-mapped VGA ports) operates uniformly.
 */
#include "hw_backend.h"
#include "cmd_parse.h"

#define CT_DEVID_65550 0x00E0u
#define CT_DEVID_65554 0x00E4u
#define CT_DEVID_65555 0x00E5u
#define CT_DEVID_68554 0x00F4u
#define CT_DEVID_69000 0x00C0u
#define CT_DEVID_69030 0x0C30u

/* Conservative vertical-interpolation line-buffer ceiling (704 bytes = 352 px @ 16bpp) */
#define CT_MAX_VINTERP_W_DEFAULT 352u

static uint8_t  g_ct_found         = 0u;
static uint16_t g_ct_devid         = 0u;
static uint8_t  g_ct_rev           = 0u;
static uint32_t g_ct_bar0          = 0u;
static uint32_t g_ct_panel_w       = 0u;
static uint32_t g_ct_panel_h       = 0u;
static uint32_t g_ct_stn_reserve   = 0u;
static uint32_t g_ct_zscale        = 0x100u;
static uint32_t g_ct_max_vinterp_w = CT_MAX_VINTERP_W_DEFAULT;
static uint8_t  g_ct_mr32_mask     = 0xFCu;
static uint8_t  g_ct_mr33_mask     = 0xFCu;

static uint8_t  g_ct_mode_active   = 0u;
static uint8_t  g_ct_overlay_on    = 0u;
static uint32_t g_ct_skew_x        = 0u;
static uint32_t g_ct_skew_y        = 0u;
static uint32_t g_ct_buf0          = 0u;
static uint32_t g_ct_buf1          = 0u;

static uint8_t  g_ct_saved_xrd0    = 0u;
static uint8_t  g_ct_saved_xr4e    = 0u;
static uint8_t  g_ct_saved_sar04   = 0u;

static uint8_t  g_ct_dbg_fr01      = 0u;
static uint16_t g_ct_dbg_x1        = 0u;
static uint16_t g_ct_dbg_x2        = 0u;
static uint16_t g_ct_dbg_y1        = 0u;
static uint16_t g_ct_dbg_y2        = 0u;

static inline uint8_t ct_inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void ct_outb(uint16_t port, uint8_t v) {
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint32_t ct_irq_save_cli(void) {
    uint32_t fl;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(fl) :: "memory");
    return fl;
}

static inline void ct_irq_restore(uint32_t fl) {
    __asm__ volatile("pushl %0; popfl" : : "r"(fl) : "memory", "cc");
}

static uint8_t ct_idx_read(uint16_t idx_port, uint8_t reg) {
    uint32_t fl = ct_irq_save_cli();
    uint8_t saved_ioss = 0u;
    if (g_ct_devid == CT_DEVID_69030 && idx_port != 0x03D4u) {
        saved_ioss = ct_inb(0x03CDu);
        if (saved_ioss & 0x01u)
            ct_outb(0x03CDu, (uint8_t)(saved_ioss & ~0x01u));
    }
    uint8_t old_idx = ct_inb(idx_port);
    ct_outb(idx_port, reg);
    uint8_t val = ct_inb((uint16_t)(idx_port + 1u));
    ct_outb(idx_port, old_idx);
    if (g_ct_devid == CT_DEVID_69030 && idx_port != 0x03D4u && (saved_ioss & 0x01u))
        ct_outb(0x03CDu, saved_ioss);
    ct_irq_restore(fl);
    return val;
}

static void ct_idx_write(uint16_t idx_port, uint8_t reg, uint8_t val) {
    uint32_t fl = ct_irq_save_cli();
    uint8_t saved_ioss = 0u;
    if (g_ct_devid == CT_DEVID_69030 && idx_port != 0x03D4u) {
        saved_ioss = ct_inb(0x03CDu);
        if (saved_ioss & 0x01u)
            ct_outb(0x03CDu, (uint8_t)(saved_ioss & ~0x01u));
    }
    uint8_t old_idx = ct_inb(idx_port);
    ct_outb(idx_port, reg);
    ct_outb((uint16_t)(idx_port + 1u), val);
    ct_outb(idx_port, old_idx);
    if (g_ct_devid == CT_DEVID_69030 && idx_port != 0x03D4u && (saved_ioss & 0x01u))
        ct_outb(0x03CDu, saved_ioss);
    ct_irq_restore(fl);
}

static inline uint8_t fr_read(uint8_t reg) { return ct_idx_read(0x03D0u, reg); }
static inline uint8_t mr_read(uint8_t reg) { return ct_idx_read(0x03D2u, reg); }
static inline uint8_t xr_read(uint8_t reg) { return ct_idx_read(0x03D6u, reg); }
static inline uint8_t cr_read(uint8_t reg) { return ct_idx_read(0x03D4u, reg); }

static inline void mr_write(uint8_t reg, uint8_t val) { ct_idx_write(0x03D2u, reg, val); }
static inline void xr_write(uint8_t reg, uint8_t val) { ct_idx_write(0x03D6u, reg, val); }

static void ct_wait_vblank_bounded(void) {
    for (uint32_t i = 0u; i < 32768u; i++) {
        if ((ct_inb(0x03DAu) & 0x08u) == 0u)
            break;
    }
    for (uint32_t i = 0u; i < 65536u; i++) {
        if ((ct_inb(0x03DAu) & 0x08u) != 0u)
            break;
    }
}

static int is_supported_hiqv_devid(uint16_t devid) {
    return devid == CT_DEVID_65550
        || devid == CT_DEVID_65554
        || devid == CT_DEVID_65555
        || devid == CT_DEVID_68554
        || devid == CT_DEVID_69000
        || devid == CT_DEVID_69030;
}

static int ct_hiqv_probe_pci(uint8_t bus, uint8_t dev, uint16_t devid, uint32_t bar0_raw) {
    if (g_ct_found || !is_supported_hiqv_devid(devid))
        return 0;

    hw_pci_enable_io_mem(bus, dev);
    uint32_t bar0 = bar0_raw & 0xFFFFFFF0u;
    if (bar0 == 0u || (bar0 & 0xFFFFFu) != 0u)
        return 0;

    /* Temporarily assign g_ct_devid so 69030 Pipe-A routing works while probing */
    g_ct_devid = devid;

    uint8_t xr00 = xr_read(0x00u);
    uint8_t xr01 = xr_read(0x01u);
    uint8_t mr00 = mr_read(0x00u);
    if (xr00 != 0x2Cu || xr01 != 0x10u || (mr00 & 0x01u) == 0u) {
        g_ct_devid = 0u;
        return 0;
    }

    uint8_t xr04 = xr_read(0x04u);
    uint8_t is_32bit_65554 = (devid == CT_DEVID_65554 && (xr_read(0x43u) & 0x30u) == 0x00u) ? 1u : 0u;
    g_ct_found   = 1u;
    g_ct_devid   = devid;
    g_ct_rev     = xr04;
    g_ct_bar0    = bar0;
    g_ct_zscale  = (devid == CT_DEVID_65550 && xr04 < 0x02u) ? 0x40u : 0x100u;
    /* Disable MR1F[7] V-Interpolate on:
       - CT65555 (0x00E5): exhibits horizontal glitch artifacts on vertically-interpolated
         scanlines (matches vendor driver behavior).
       - CT65550 (0x00E0) and 32-bit-bus CT65554 (0x00E4, XR43[5:4]==00b): 32-bit DRAM
         bus cannot finish full-line V-Interpolate FIFO pre-fill during short high-res
         HBlank (App Note AN89.4 Note H & Fig. 1), causing left-edge wraparound and
         combing. MR1F[5] H-Interpolate remains active on all models. */
    g_ct_max_vinterp_w = (devid == CT_DEVID_65555 || devid == CT_DEVID_65550 || is_32bit_65554)
                       ? 0u : CT_MAX_VINTERP_W_DEFAULT;

    uint8_t fr01 = fr_read(0x01u);
    if (fr01 & 0x02u) {
        uint32_t fp_w = ((((uint32_t)(fr_read(0x25u) & 0x0Fu) << 8) | fr_read(0x20u)) + 1u) * 8u;
        uint32_t fp_h = ((((uint32_t)(fr_read(0x35u) & 0x0Fu) << 8) | fr_read(0x30u)) + 1u);
        if (fp_w >= 640u && fp_w <= S3_MAX_MAXW && fp_h >= 480u && fp_h <= S3_MAX_MAXH) {
            g_ct_panel_w = fp_w;
            g_ct_panel_h = fp_h;
        }
        /* STN / DSTN top-of-VRAM half-frame accelerator reservation (FR10[1:0]==3 && FR1A[7,0]==01b) */
        if (g_ct_panel_w && g_ct_panel_h && (fr_read(0x10u) & 0x03u) == 3u) {
            uint8_t fr1a = fr_read(0x1Au);
            if ((fr1a & 0x81u) == 0x01u) {
                uint32_t bytes_per_5px = (fr1a & 0x02u) ? 1u : 2u;
                uint32_t res = ((g_ct_panel_w * g_ct_panel_h) / 5u) * bytes_per_5px;
                g_ct_stn_reserve = (res + 4095u) & ~4095u;
            }
        }
    }
    return 1;
}

static int ct_hiqv_is_found(void) {
    return g_ct_found ? 1 : 0;
}

static uint32_t ct_hiqv_get_bar0(void) {
    return g_ct_bar0;
}

static uint32_t ct_hiqv_get_panel_w(void) {
    return g_ct_panel_w;
}

static uint32_t ct_hiqv_get_panel_h(void) {
    return g_ct_panel_h;
}

static uint32_t ct_hiqv_get_usable_vram(uint32_t vbe_vram_bytes) {
    if (!g_ct_found)
        return vbe_vram_bytes & ~4095u;
    if (g_ct_stn_reserve != 0u && vbe_vram_bytes > g_ct_stn_reserve &&
        (vbe_vram_bytes & (vbe_vram_bytes - 1u)) == 0u) {
        return (vbe_vram_bytes - g_ct_stn_reserve) & ~4095u;
    }
    return vbe_vram_bytes & ~4095u;
}

static void program_black_dac0(void) {
    uint32_t fl = ct_irq_save_cli();
    ct_outb(0x03C6u, 0xFFu);
    ct_outb(0x03C8u, 0x00u);
    ct_outb(0x03C9u, 0x00u);
    ct_outb(0x03C9u, 0x00u);
    ct_outb(0x03C9u, 0x00u);
    ct_irq_restore(fl);
}

static void ct_hiqv_enter_mode(uint32_t mode_w, uint32_t mode_h, uint8_t mode_bpp) {
    if (!g_ct_found)
        return;

    /* Power on Multimedia Video Playback clock while leaving Video Port / Capture off */
    g_ct_saved_xrd0 = xr_read(0xD0u);
    xr_write(0xD0u, (uint8_t)((g_ct_saved_xrd0 & ~0x60u) | 0x10u));

    /* CT65550 requires SAR04 = 0x2A for overlay widths > 352 px */
    if (g_ct_devid == CT_DEVID_65550) {
        g_ct_saved_xr4e = xr_read(0x4Eu);
        xr_write(0x4Eu, 0x04u);
        g_ct_saved_sar04 = xr_read(0x4Fu);
        xr_write(0x4Fu, 0x2Au);
    }

    mr_write(0x3Cu, 0x00u);
    mr_write(0x02u, 0x00u);
    mr_write(0x03u, 0x00u);

    /* Probe writable zoom register bitmasks while overlay is disabled */
    mr_write(0x32u, 0xFFu);
    uint8_t m32 = mr_read(0x32u);
    mr_write(0x32u, 0x00u);
    g_ct_mr32_mask = ((m32 & 0xFCu) != 0u) ? m32 : 0xFCu;

    mr_write(0x33u, 0xFFu);
    uint8_t m33 = mr_read(0x33u);
    mr_write(0x33u, 0x00u);
    g_ct_mr33_mask = ((m33 & 0xFCu) != 0u) ? m33 : 0xFCu;

    if (mode_bpp == 8u)
        program_black_dac0();

    uint8_t fr01 = fr_read(0x01u);
    g_ct_dbg_fr01 = fr01;

    if ((fr01 & 0x03u) != 0x01u && (fr01 & 0x02u) != 0u) {
        /* Active LCD / simultaneous path: compute skew from FR timing registers */
        uint32_t htot = ((uint32_t)(fr_read(0x26u) & 0x0Fu) << 8) | fr_read(0x23u);
        uint32_t hde  = ((uint32_t)(fr_read(0x25u) & 0x0Fu) << 8) | fr_read(0x20u);
        uint32_t sx   = ((((htot - hde + 3u) & 0xFFu)) << 3) - 1u;

        uint32_t vtot = ((uint32_t)(fr_read(0x36u) & 0x0Fu) << 8) | fr_read(0x33u);
        uint8_t  fr31 = fr_read(0x31u);
        uint8_t  fr32 = fr_read(0x32u);
        uint8_t  fr35 = fr_read(0x35u);
        uint32_t vse  = ((uint32_t)(fr35 & 0xF0u) << 4) | (fr31 & 0xF0u) | (fr32 & 0x0Fu);
        uint32_t sy   = (vtot > vse) ? (vtot - vse) : 0u;

        if (g_ct_panel_w > mode_w && (fr_read(0x40u) & 0x23u) == 0x03u)
            sx += (g_ct_panel_w - mode_w) >> 1;
        if (g_ct_panel_h > mode_h && (fr_read(0x48u) & 0x07u) == 0x03u)
            sy += (g_ct_panel_h - mode_h) >> 1;

        g_ct_skew_x = sx;
        g_ct_skew_y = sy;
    } else {
        /* CRT-only path: compute skew from VGA + extended CRTC registers */
        uint8_t cr00 = cr_read(0x00u);
        uint8_t cr02 = cr_read(0x02u);
        g_ct_skew_x = (((uint32_t)(uint8_t)(cr00 - cr02 + 3u)) << 3) - 1u;

        uint8_t cr07 = cr_read(0x07u);
        uint32_t vtot = (uint32_t)cr_read(0x06u)
                      | (((uint32_t)cr07 & 0x01u) << 8)
                      | (((uint32_t)cr07 & 0x20u) << 4);
        uint32_t vse  = ((uint32_t)cr_read(0x10u) & 0xF0u)
                      | ((uint32_t)cr_read(0x11u) & 0x0Fu)
                      | (((uint32_t)cr07 & 0x04u) << 6)
                      | (((uint32_t)cr07 & 0x80u) << 2);
        if (xr_read(0x09u) & 0x01u) {
            vtot |= ((uint32_t)(cr_read(0x30u) & 0x07u) << 8);
            vse  |= ((uint32_t)(cr_read(0x32u) & 0x07u) << 8);
        }
        g_ct_skew_y = (vtot > vse) ? (vtot - vse) : 0u;
    }

    g_ct_overlay_on  = 0u;
    g_ct_mode_active = 1u;
}

static void mr_write_coord11(uint8_t lo_reg, uint16_t val) {
    mr_write(lo_reg, (uint8_t)(val & 0xFFu));
    uint8_t hi = (uint8_t)((mr_read((uint8_t)(lo_reg + 1u)) & 0xF8u) | ((val >> 8) & 0x07u));
    mr_write((uint8_t)(lo_reg + 1u), hi);
}

static void ct_hiqv_set_overlay_rect(uint32_t src_w, uint32_t src_h,
                                     uint32_t dst_x, uint32_t dst_y,
                                     uint32_t dst_w, uint32_t dst_h,
                                     uint32_t buf0_off, uint32_t buf1_off,
                                     uint8_t cur_buf, int interp_en) {
    if (!g_ct_found || !g_ct_mode_active || !src_w || !src_h || !dst_w || !dst_h)
        return;

    uint32_t pitch_bytes = ((src_w * 2u) + 7u) & ~7u;
    uint32_t qwords_m1   = (pitch_bytes >> 3) - 1u;
    if (qwords_m1 > 0xFFu)
        qwords_m1 = 0xFFu;

    uint32_t h_step = ((g_ct_mr32_mask & 0x03u) == 0u) ? 4u : 1u;
    uint32_t v_step = ((g_ct_mr33_mask & 0x03u) == 0u) ? 4u : 1u;

    uint8_t  m1e  = (uint8_t)(mr_read(0x1Eu) & 0xE0u);
    uint8_t  mr32 = 0u;
    uint8_t  mr33 = 0u;
    uint32_t adj_w = dst_w, adj_h = dst_h;
    uint32_t adj_x = dst_x, adj_y = dst_y;

    if (dst_w > src_w) {
        uint32_t hz = (g_ct_zscale * src_w + dst_w - 1u) / dst_w;
        hz = (hz + h_step - 1u) & ~(h_step - 1u);
        if (hz < h_step) hz = h_step;
        if (hz < g_ct_zscale) {
            m1e |= 0x04u;
            mr32 = (uint8_t)hz;
            adj_w = (src_w * g_ct_zscale) / hz;
            if (adj_w > dst_w) adj_w = dst_w;
        } else {
            adj_w = src_w;
        }
        adj_x = dst_x + ((dst_w - adj_w) >> 1);
    }

    if (dst_h > src_h) {
        uint32_t vz = (g_ct_zscale * src_h + dst_h - 1u) / dst_h;
        vz = (vz + v_step - 1u) & ~(v_step - 1u);
        if (vz < v_step) vz = v_step;
        if (vz < g_ct_zscale) {
            m1e |= 0x08u;
            mr33 = (uint8_t)vz;
            adj_h = (src_h * g_ct_zscale) / vz;
            if (adj_h > dst_h) adj_h = dst_h;
        } else {
            adj_h = src_h;
        }
        adj_y = dst_y + ((dst_h - adj_h) >> 1);
    }

    /* RGB565 (bit 3 = 1, bit 0 = 0); preserve reserved bits [4,2] */
    uint8_t m1f = (uint8_t)((mr_read(0x1Fu) & 0x14u) | 0x08u);
    if (interp_en && (m1e & 0x04u))
        m1f |= 0x20u; /* H-Interpolate */
    if (interp_en && (m1e & 0x08u) && pitch_bytes <= (g_ct_max_vinterp_w * 2u))
        m1f |= 0x80u; /* V-Interpolate (De-block mode, bit 6 = 0) */

    uint16_t x1 = (uint16_t)(g_ct_skew_x + adj_x);
    uint16_t x2 = (uint16_t)(x1 + adj_w - 1u);
    uint16_t y1 = (uint16_t)(g_ct_skew_y + adj_y);
    uint16_t y2 = (uint16_t)(y1 + adj_h - 1u);
    g_ct_dbg_x1 = x1; g_ct_dbg_x2 = x2;
    g_ct_dbg_y1 = y1; g_ct_dbg_y2 = y2;

    g_ct_buf0 = buf0_off & ~7u;
    g_ct_buf1 = buf1_off & ~7u;

    mr_write(0x22u, (uint8_t)(g_ct_buf0 & 0xF8u));
    mr_write(0x23u, (uint8_t)((g_ct_buf0 >> 8) & 0xFFu));
    mr_write(0x24u, (uint8_t)((g_ct_buf0 >> 16) & 0xFFu));
    mr_write(0x25u, (uint8_t)(g_ct_buf1 & 0xF8u));
    mr_write(0x26u, (uint8_t)((g_ct_buf1 >> 8) & 0xFFu));
    mr_write(0x27u, (uint8_t)((g_ct_buf1 >> 16) & 0xFFu));

    /* MR20[6] is always written 0 below, so hardware uses MR28 for both fetch and display
       width on all HiQV models (matching vendor drivers and avoiding absent MR34 on Gen-1). */
    mr_write(0x28u, (uint8_t)qwords_m1);

    mr_write_coord11(0x2Au, x1);
    mr_write_coord11(0x2Cu, x2);
    mr_write_coord11(0x2Eu, y1);
    mr_write_coord11(0x30u, y2);

    uint8_t mr20 = ((cur_buf & 1u) && g_ct_buf1 != g_ct_buf0) ? 0x10u : 0x00u;
    mr_write(0x20u, mr20);
    mr_write(0x32u, mr32);
    mr_write(0x33u, mr33);
    mr_write(0x1Fu, m1f);
    mr_write(0x1Eu, m1e);

    if (!g_ct_overlay_on)
        ct_wait_vblank_bounded();
    mr_write(0x3Cu, 0x05u); /* XY Rectangle Enable | Video Playback Enable */
    g_ct_overlay_on = 1u;
}

static void ct_hiqv_flip(uint32_t fb_off) {
    if (!g_ct_found || !g_ct_overlay_on)
        return;
    uint32_t off = fb_off & ~7u;
    if (off == g_ct_buf1 && g_ct_buf1 != g_ct_buf0) {
        mr_write(0x20u, 0x10u);
    } else if (off == g_ct_buf0) {
        mr_write(0x20u, 0x00u);
    } else {
        g_ct_buf0 = off;
        mr_write(0x22u, (uint8_t)(off & 0xF8u));
        mr_write(0x23u, (uint8_t)((off >> 8) & 0xFFu));
        mr_write(0x24u, (uint8_t)((off >> 16) & 0xFFu));
        mr_write(0x20u, 0x00u);
    }
}

static void ct_hiqv_disable_overlay(void) {
    if (!g_ct_found || !g_ct_overlay_on)
        return;
    ct_wait_vblank_bounded();
    mr_write(0x3Cu, 0x00u);
    g_ct_overlay_on = 0u;
}

static void ct_hiqv_leave_mode(void) {
    ct_hiqv_disable_overlay();
    if (!g_ct_found || !g_ct_mode_active)
        return;
    if (g_ct_devid == CT_DEVID_65550) {
        xr_write(0x4Eu, 0x04u);
        xr_write(0x4Fu, g_ct_saved_sar04);
        xr_write(0x4Eu, g_ct_saved_xr4e);
    }
    xr_write(0xD0u, g_ct_saved_xrd0);
    g_ct_mode_active = 0u;
}

static void ct_hiqv_get_status_regs(uint32_t *out_esi, uint32_t *out_edi, uint32_t *out_ebp) {
    if (!g_ct_found) {
        *out_esi = 0u;
        *out_edi = 0u;
        *out_ebp = 0u;
        return;
    }
    *out_esi = ((uint32_t)g_ct_devid << 16) | ((uint32_t)g_ct_rev << 8) | fr_read(0x01u);
    *out_edi = ((uint32_t)mr_read(0x1Eu) << 24) | ((uint32_t)mr_read(0x1Fu) << 16)
             | ((uint32_t)mr_read(0x20u) << 8)  | mr_read(0x3Cu);
    *out_ebp = ((uint32_t)mr_read(0x32u) << 24) | ((uint32_t)mr_read(0x33u) << 16)
             | ((uint32_t)mr_read(0x28u) << 8)  | mr_read(0x34u);
}

static void ct_hiqv_get_dbg(uint32_t idx, uint32_t *out_a, uint32_t *out_b) {
    if (!g_ct_found) {
        *out_a = 0u;
        *out_b = 0u;
        return;
    }
    if (idx == 0u) {
        *out_a = ((uint32_t)g_ct_devid << 16) | ((uint32_t)g_ct_rev << 8) | g_ct_dbg_fr01;
        *out_b = ((uint32_t)g_ct_mr32_mask << 24) | ((uint32_t)g_ct_mr33_mask << 16)
               | ((uint32_t)(g_ct_overlay_on & 1u) << 8) | (g_ct_mode_active & 1u);
    } else if (idx == 1u) {
        *out_a = (g_ct_skew_x << 16) | (g_ct_skew_y & 0xFFFFu);
        *out_b = ((uint32_t)fr_read(0x31u) << 24) | ((uint32_t)fr_read(0x32u) << 16)
               | ((uint32_t)fr_read(0x35u) << 8)  | fr_read(0x33u);
    } else if (idx == 2u) {
        *out_a = ((uint32_t)mr_read(0x1Eu) << 24) | ((uint32_t)mr_read(0x1Fu) << 16)
               | ((uint32_t)mr_read(0x32u) << 8)  | mr_read(0x33u);
        *out_b = ((uint32_t)mr_read(0x20u) << 24) | ((uint32_t)mr_read(0x28u) << 16)
               | ((uint32_t)mr_read(0x34u) << 8)  | mr_read(0x3Cu);
    } else {
        *out_a = ((uint32_t)g_ct_dbg_x1 << 16) | g_ct_dbg_x2;
        *out_b = ((uint32_t)g_ct_dbg_y1 << 16) | g_ct_dbg_y2;
    }
}

static int hiqv_score_vbe_mode(const struct VbeCachedMode *cm, uint32_t usable_vram) {
    uint32_t pri_end = ((uint32_t)cm->pitch * cm->h + 4095u) & ~4095u;
    if (pri_end + 0x40000u > usable_vram)
        return -1;
    uint32_t avail = usable_vram - pri_end;
    if (cm->bpp > 8u) {
        if (avail < 0x12C000u)
            return -1;
        return 0;
    }
    return (avail >= 0x80000u) ? 2 : 1;
}

static int hiqv_fallback_vbe_mode(uint32_t bw, uint32_t bh, uint32_t usable_vram,
                                  uint16_t *out_mode, uint32_t *out_w, uint32_t *out_h,
                                  uint32_t *out_pitch, uint32_t *out_phys,
                                  uint8_t *out_bpp, uint8_t *out_is555) {
    if (bw < 1024u || bh < 768u || usable_vram < 0x180000u || g_ct_bar0 == 0u)
        return 0;
    *out_mode  = 0x0105u;
    *out_w     = 1024u;
    *out_h     = 768u;
    *out_pitch = 1024u;
    *out_phys  = g_ct_bar0;
    *out_bpp   = 8u;
    *out_is555 = 0u;
    return 1;
}

static void hiqv_compute_lfb_layout(int for_overlay, uint32_t pitch, uint32_t h,
                                    uint32_t usable_vram, uint32_t *out_map_bytes,
                                    uint32_t *out_s2_b0, uint32_t *out_s2_b1,
                                    uint32_t *out_s2_cap, uint32_t *out_s2_avail) {
    uint32_t pri_bytes = (pitch * h + 4095u) & ~4095u;
    uint32_t total = usable_vram;
    if (total > 0x800000u)
        total = 0x800000u;
    if (total < pri_bytes)
        total = pri_bytes;
    uint32_t s2_b0 = 0u, s2_b1 = 0u, s2_cap = 0u, s2_avail = 0u;
    if (for_overlay && total > pri_bytes) {
        s2_avail = (total - pri_bytes) & ~4095u;
        s2_cap   = (s2_avail >> 1) & ~7u;
        s2_b0    = pri_bytes;
        s2_b1    = pri_bytes + s2_cap;
    }
    *out_map_bytes = total;
    *out_s2_b0     = s2_b0;
    *out_s2_b1     = s2_b1;
    *out_s2_cap    = s2_cap;
    *out_s2_avail  = s2_avail;
}

static int hiqv_vbe_mode_compatible(uint32_t w, uint32_t h, uint8_t bpp, uint8_t is_555,
                                    uint32_t s2_avail, uint32_t s2_cap, uint8_t pri_555) {
    (void)bpp; (void)is_555; (void)s2_cap; (void)pri_555;
    uint32_t pitch16 = ((w * 2u) + 7u) & ~7u;
    return ((pitch16 * h) <= s2_avail) ? 1 : 0;
}

static const struct DisplayBackendOps g_ct_hiqv_ops = {
    .id               = BACKEND_CT_HIQV,
    .status_found_bit = 16u,
    .default_vbe_bpp  = 8u,
    .pci_vendor       = 0x102Cu,
    .caps = {
        .is_overlay            = 1u,
        .direct_scaler_kind    = ACT_SCALER_CT_HIQV_DIRECT,
        .supports_nn_toggle    = 1u,
        .hw_can_downscale      = 0u,
        .allow_single_buf      = 1u,
        .always_zero_on_reconf = 1u,
        .overlay_always_565    = 1u,
        .max_pre_w             = 1024u,
        .pitch_align_bytes     = 8u,
        .default_s2_avail      = 0u,
        .default_s2_cap        = 0u,
    },
    .probe_pci           = ct_hiqv_probe_pci,
    .post_pci_probe      = 0,
    .is_found            = ct_hiqv_is_found,
    .prepare             = 0,
    .get_bar0            = ct_hiqv_get_bar0,
    .get_panel_w         = ct_hiqv_get_panel_w,
    .get_panel_h         = ct_hiqv_get_panel_h,
    .get_usable_vram     = ct_hiqv_get_usable_vram,
    .score_vbe_mode      = hiqv_score_vbe_mode,
    .fallback_vbe_mode   = hiqv_fallback_vbe_mode,
    .compute_lfb_layout  = hiqv_compute_lfb_layout,
    .on_vbe_mode_set     = 0,
    .enter_mode          = ct_hiqv_enter_mode,
    .leave_mode          = ct_hiqv_leave_mode,
    .set_overlay_rect    = ct_hiqv_set_overlay_rect,
    .flip                = ct_hiqv_flip,
    .disable_overlay     = ct_hiqv_disable_overlay,
    .vbe_mode_compatible = hiqv_vbe_mode_compatible,
    .get_status_regs     = ct_hiqv_get_status_regs,
    .get_dbg             = ct_hiqv_get_dbg,
    .cleanup             = 0
};

const struct DisplayBackendOps *hw_ct_hiqv_backend(void) {
    return &g_ct_hiqv_ops;
}
