/*
 * hw_savage_s2.c - S3 Savage/MX & Savage/IX (`savage_ix_s2`) Secondary Stream Backend
 *
 * Extracted from jlm_main.c behind DisplayBackendOps so S3 hardware probing,
 * flat-panel detection, MMIO mapping, VBE scoring, and Secondary Stream (S2)
 * programming stay cleanly isolated from core JLM dispatch.
 */
#include "vga_virt.h"

struct SavageLocks {
    uint8_t misc;
    uint8_t seq_idx;
    uint8_t crtc_idx;
    uint8_t sr08;
    uint8_t cr38;
    uint8_t cr39;
};

static uint8_t  g_savage_found    = 0u;
static uint8_t  g_s3_fp_found     = 0u;
static uint32_t g_s3_panel_w      = 0u;
static uint32_t g_s3_panel_h      = 0u;
static uint32_t g_savage_bar0     = 0u;
static uint32_t g_mmio_phys       = 0u;
static volatile uint8_t *g_mmio512 = 0;

static uint8_t  g_hw_orig_cr67    = 0u;
static uint8_t  g_hw_orig_cr6b    = 0u;
static uint8_t  g_hw_orig_cr92    = 0u;
static uint8_t  g_hw_orig_cr93    = 0u;
static uint8_t  g_hw_orig_sr26    = 0u;
static uint8_t  g_savage_stream_on = 0u;

static inline uint8_t s2_inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void s2_outb(uint16_t port, uint8_t v) {
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint8_t io_crtc_in8(uint8_t reg) {
    s2_outb(0x3D4u, reg);
    return s2_inb(0x3D5u);
}

static inline void io_crtc_out8(uint8_t reg, uint8_t val) {
    s2_outb(0x3D4u, reg);
    s2_outb(0x3D5u, val);
}

static inline uint8_t io_seq_in8(uint8_t reg) {
    s2_outb(0x3C4u, reg);
    return s2_inb(0x3C5u);
}

static inline void io_seq_out8(uint8_t reg, uint8_t val) {
    s2_outb(0x3C4u, reg);
    s2_outb(0x3C5u, val);
}

static inline uint32_t mm512_read32(uint32_t off) {
    return *(volatile uint32_t *)(g_mmio512 + off);
}

static inline void mm512_write32(uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(g_mmio512 + off) = val;
}

static int is_s3_fp_device(uint16_t devid) {
    return (devid >= 0x8A20u && devid <= 0x8A2Fu)   /* Savage4 */
        || (devid >= 0x8C10u && devid <= 0x8C13u)   /* Savage/MX & Savage/IX */
        || (devid >= 0x8C22u && devid <= 0x8C2Fu)   /* SuperSavage */
        || (devid >= 0x8D00u && devid <= 0x8D0Fu);  /* ProSavage */
}

static void probe_s3_panel_size(void) {
    if (!g_s3_fp_found)
        return;
    s2_outb(0x3C3u, (uint8_t)(s2_inb(0x3C3u) | 0x01u));
    uint8_t old_idx = s2_inb(0x3C4u);
    uint8_t old_sr08 = io_seq_in8(0x08u);
    io_seq_out8(0x08u, 0x06u);

    uint8_t sr31 = io_seq_in8(0x31u);
    if (sr31 & 0x10u) {
        uint8_t sr61 = io_seq_in8(0x61u);
        uint8_t sr66 = io_seq_in8(0x66u);
        uint8_t sr69 = io_seq_in8(0x69u);
        uint8_t sr6e = io_seq_in8(0x6Eu);
        uint32_t w = ((((uint32_t)sr61 | (((uint32_t)sr66 & 0x02u) << 7)) + 1u) * 8u);
        uint32_t h = (((uint32_t)sr69 | (((uint32_t)sr6e & 0x70u) << 4)) + 1u);
        if (w >= 640u && w <= S3_MAX_MAXW && h >= 480u && h <= S3_MAX_MAXH) {
            g_s3_panel_w = w;
            g_s3_panel_h = h;
        }
    }

    io_seq_out8(0x08u, old_sr08);
    s2_outb(0x3C4u, old_idx);
}

static void savage_unlock(struct SavageLocks *lk, int enable_mmio) {
    s2_outb(0x3C3u, s2_inb(0x3C3u) | 0x01u);
    lk->misc = s2_inb(0x3CCu);
    s2_outb(0x3C2u, (uint8_t)(lk->misc | 0x01u));
    lk->seq_idx  = s2_inb(0x3C4u);
    lk->crtc_idx = s2_inb(0x3D4u);

    lk->sr08 = io_seq_in8(0x08u);
    lk->cr38 = io_crtc_in8(0x38u);
    lk->cr39 = io_crtc_in8(0x39u);
    io_seq_out8(0x08u, 0x06u);
    io_crtc_out8(0x38u, 0x48u);
    io_crtc_out8(0x39u, 0xA5u);

    if (enable_mmio) {
        uint8_t cr53 = io_crtc_in8(0x53u);
        if ((cr53 & 0x08u) == 0u)
            io_crtc_out8(0x53u, (uint8_t)(cr53 | 0x08u));
    }
}

static void savage_restore_locks(const struct SavageLocks *lk) {
    io_crtc_out8(0x39u, lk->cr39);
    io_crtc_out8(0x38u, lk->cr38);
    io_seq_out8(0x08u, lk->sr08);
    s2_outb(0x3D4u, lk->crtc_idx);
    s2_outb(0x3C4u, lk->seq_idx);
    s2_outb(0x3C2u, lk->misc);
}

static void wait_vblank_bounded(void) {
    for (uint32_t i = 0u; i < 32768u; i++) {
        if ((s2_inb(0x3DAu) & 0x08u) == 0u)
            break;
    }
    for (uint32_t i = 0u; i < 65536u; i++) {
        if ((s2_inb(0x3DAu) & 0x08u) != 0u)
            break;
    }
}

static int savage_probe_pci(uint8_t bus, uint8_t dev, uint16_t devid, uint32_t bar0_raw) {
    if (is_s3_fp_device(devid))
        g_s3_fp_found = 1u;
    if (g_savage_found || devid < 0x8C10u || devid > 0x8C13u)
        return 0;

    hw_pci_enable_io_mem(bus, dev);
    g_savage_bar0  = bar0_raw & 0xFFFFFFF0u;
    g_mmio_phys    = g_savage_bar0 ? (g_savage_bar0 + 0x01000000u) : 0u;
    g_savage_found = (g_mmio_phys != 0u) ? 1u : 0u;
    return g_savage_found ? 1 : 0;
}

static void savage_post_pci_probe(void) {
    probe_s3_panel_size();
}

static int savage_is_found(void) {
    return g_savage_found ? 1 : 0;
}

static int savage_prepare(void) {
    if (!g_savage_found || !g_mmio_phys)
        return -1;
    if (!g_mmio512) {
        void *lin = vmm_page_reserve(PR_SYSTEM, 128u, 0u);
        if ((uint32_t)lin == 0xFFFFFFFFu)
            return -2;
        if (!vmm_page_commit_phys((uint32_t)lin >> 12, 128u, g_mmio_phys >> 12,
                                  PC_INCR | PC_WRITEABLE | PC_USER | PC_CACHEDIS)) {
            vmm_page_free(lin, 0u);
            return -3;
        }
        g_mmio512 = (volatile uint8_t *)lin;
        vmm_flush_tlb();
    }
    return 0;
}

static uint32_t savage_get_bar0(void) {
    return g_savage_bar0;
}

static uint32_t savage_get_panel_w(void) {
    return g_s3_panel_w;
}

static uint32_t savage_get_panel_h(void) {
    return g_s3_panel_h;
}

static int savage_score_vbe_mode(const struct VbeCachedMode *cm, uint32_t usable_vram) {
    if (cm->bpp < 15u || cm->is_555)
        return -1;
    uint32_t pri_end = ((uint32_t)cm->pitch * cm->h + 0xFFFFu) & ~0xFFFFu;
    if (pri_end + 0x200000u > usable_vram)
        return -1;
    return 0;
}

static int savage_fallback_vbe_mode(uint32_t bw, uint32_t bh, uint32_t usable_vram,
                                    uint16_t *out_mode, uint32_t *out_w, uint32_t *out_h,
                                    uint32_t *out_pitch, uint32_t *out_phys,
                                    uint8_t *out_bpp, uint8_t *out_is555) {
    (void)usable_vram;
    if (bw < 1024u || bh < 768u || g_savage_bar0 == 0u)
        return 0;
    *out_mode  = 0x0117u;
    *out_w     = 1024u;
    *out_h     = 768u;
    *out_pitch = 2048u;
    *out_phys  = g_savage_bar0;
    *out_bpp   = 16u;
    *out_is555 = 0u;
    return 1;
}

static void savage_compute_lfb_layout(int for_overlay, uint32_t pitch, uint32_t h,
                                      uint32_t usable_vram, uint32_t *out_map_bytes,
                                      uint32_t *out_s2_b0, uint32_t *out_s2_b1,
                                      uint32_t *out_s2_cap, uint32_t *out_s2_avail) {
    uint32_t pri_bytes = (pitch * h + 4095u) & ~4095u;
    uint32_t map_bytes = pri_bytes;
    uint32_t s2_b0 = 0u, s2_b1 = 0u, s2_cap = 0u, s2_avail = 0u;
    uint32_t pri_end = (pitch * h + 0xFFFFu) & ~0xFFFFu;

    /* Map the full overlay aperture even when starting in CPU mode so in-place switches
       never need to free/reallocate `g_lfb`. */
    if (usable_vram >= 0x600000u && pri_end <= 0x200000u) {
        s2_b0     = 0x200000u;
        s2_b1     = 0x380000u;
        s2_cap    = 0x180000u;
        s2_avail  = 0x300000u;
        map_bytes = 0x500000u;
    } else if (usable_vram > pri_end) {
        uint32_t rem = usable_vram - pri_end;
        s2_cap   = (rem >> 1) & ~0xFFFFu;
        s2_avail = s2_cap * 2u;
        s2_b0    = pri_end;
        s2_b1    = pri_end + s2_cap;
        if (pri_end + s2_avail > map_bytes)
            map_bytes = pri_end + s2_avail;
    }

    if (!for_overlay) {
        s2_b0    = 0u;
        s2_b1    = 0u;
        s2_cap   = 0u;
        s2_avail = 0u;
    }

    *out_map_bytes = map_bytes;
    *out_s2_b0     = s2_b0;
    *out_s2_b1     = s2_b1;
    *out_s2_cap    = s2_cap;
    *out_s2_avail  = s2_avail;
}

static void savage_on_vbe_mode_set(void) {
    if (!g_savage_found)
        return;
    /* Snapshot pristine Primary-Stream registers right after VBE 4F02h on all Savage chips
       so later hitless `cpu -> savage_ix_s2 -> cpu` transitions always have clean values. */
    struct SavageLocks lk;
    savage_unlock(&lk, 1);
    g_hw_orig_cr67 = io_crtc_in8(0x67u);
    g_hw_orig_cr6b = io_crtc_in8(0x6Bu);
    g_hw_orig_cr92 = io_crtc_in8(0x92u);
    g_hw_orig_cr93 = io_crtc_in8(0x93u);
    g_hw_orig_sr26 = io_seq_in8(0x26u);
    savage_restore_locks(&lk);
}

static void savage_set_overlay_rect(uint32_t src_w, uint32_t src_h,
                                    uint32_t dst_x, uint32_t dst_y,
                                    uint32_t dst_w, uint32_t dst_h,
                                    uint32_t buf0_off, uint32_t buf1_off,
                                    uint8_t cur_buf, int interp_en) {
    (void)interp_en;
    if (!g_savage_found || !g_mmio512)
        return;

    uint32_t fb_off = ((cur_buf & 1u) && buf1_off != buf0_off) ? buf1_off : buf0_off;

    /* Savage/IX8 MM81F8 destination origin is 1-based */
    uint32_t hw_dx  = dst_x + 1u;
    uint32_t hw_dy  = dst_y + 1u;
    uint32_t hfrac  = (src_w < dst_w) ? ((src_w << 16) / dst_w) : 0xFFFFu;
    uint32_t vfrac  = (src_h < dst_h) ? ((src_h << 16) / dst_h) : 0xFFFFu;
    uint32_t hscale = (src_w << 20) | (hfrac & 0xFFFFu);
    uint32_t vscale = (src_h << 20) | (vfrac & 0xFFFFu);
    uint32_t qwords = ((src_w * 2u) + 7u) >> 3;
    uint8_t  cr92   = (uint8_t)(0x80u | ((qwords >> 8) & 0x7Fu));
    uint8_t  cr93   = (uint8_t)(qwords & 0xFFu);

    struct SavageLocks lk;
    savage_unlock(&lk, 1);

    io_crtc_out8(0x6Bu, (uint8_t)(g_hw_orig_cr6b | 0x40u));
    mm512_write32(0x81C8u, 2048u);
    mm512_write32(0x81D0u, fb_off);
    mm512_write32(0x81D4u, fb_off);
    mm512_write32(0x81D8u, src_w * 2u);
    mm512_write32(0x81F8u, (hw_dx << 16) | hw_dy);
    mm512_write32(0x81FCu, (dst_w << 16) | dst_h);
    mm512_write32(0x81A0u, hscale);
    mm512_write32(0x81E8u, vscale);

    io_seq_out8(0x26u, (uint8_t)(g_hw_orig_sr26 & 0xF0u));
    io_crtc_out8(0x92u, cr92);
    io_crtc_out8(0x93u, cr93);
    io_seq_out8(0x26u, (uint8_t)(g_hw_orig_sr26 | 0x0Fu));
    io_crtc_out8(0x92u, cr92);
    io_crtc_out8(0x93u, cr93);
    io_seq_out8(0x26u, (uint8_t)(g_hw_orig_sr26 & 0xF0u));

    mm512_write32(0x81CCu, 0x00000001u);
    mm512_write32(0x8184u, 0x00000000u);
    if (!g_savage_stream_on)
        wait_vblank_bounded();
    io_crtc_out8(0x67u, (uint8_t)(g_hw_orig_cr67 | 0x04u));
    mm512_write32(0x8190u, 0x00000A08u);
    g_savage_stream_on = 1u;

    savage_restore_locks(&lk);
}

static void savage_flip(uint32_t fb_off) {
    if (!g_savage_found || !g_mmio512)
        return;
    mm512_write32(0x81D0u, fb_off);
    mm512_write32(0x81D4u, fb_off);
}

static void savage_disable_overlay(void) {
    if (!g_savage_found || !g_mmio512 || !g_savage_stream_on)
        return;

    struct SavageLocks lk;
    savage_unlock(&lk, 1);

    wait_vblank_bounded();
    mm512_write32(0x8190u, 0x00000000u);
    mm512_write32(0x81F8u, 0x00000000u);
    mm512_write32(0x81FCu, 0x00000000u);
    io_seq_out8(0x26u, (uint8_t)(g_hw_orig_sr26 | 0x0Fu));
    io_crtc_out8(0x92u, g_hw_orig_cr92);
    io_crtc_out8(0x93u, g_hw_orig_cr93);
    io_seq_out8(0x26u, (uint8_t)(g_hw_orig_sr26 & 0xF0u));
    io_crtc_out8(0x92u, g_hw_orig_cr92);
    io_crtc_out8(0x93u, g_hw_orig_cr93);
    io_seq_out8(0x26u, g_hw_orig_sr26);
    io_crtc_out8(0x67u, g_hw_orig_cr67);
    io_crtc_out8(0x6Bu, g_hw_orig_cr6b);
    g_savage_stream_on = 0u;

    savage_restore_locks(&lk);
}

static int savage_vbe_mode_compatible(uint32_t w, uint32_t h, uint8_t bpp, uint8_t is_555,
                                      uint32_t s2_avail, uint32_t s2_cap, uint8_t pri_555) {
    (void)bpp; (void)is_555; (void)s2_avail; (void)pri_555;
    if (w > 816u || (w * h * 2u) > s2_cap)
        return 0;
    return 1;
}

static void savage_get_status_regs(uint32_t *out_esi, uint32_t *out_edi, uint32_t *out_ebp) {
    if (!g_savage_found || !g_mmio512) {
        *out_esi = 0u;
        *out_edi = 0u;
        *out_ebp = 0u;
        return;
    }
    struct SavageLocks lk;
    savage_unlock(&lk, 0);
    uint8_t cr53 = io_crtc_in8(0x53u);
    uint8_t cr67 = io_crtc_in8(0x67u);
    uint8_t cr92 = io_crtc_in8(0x92u);
    uint8_t cr93 = io_crtc_in8(0x93u);
    uint32_t mm8190 = (cr53 & 0x08u) ? mm512_read32(0x8190u) : 0xFFFFFFFFu;
    uint32_t mm81a0 = (cr53 & 0x08u) ? mm512_read32(0x81A0u) : 0xFFFFFFFFu;
    savage_restore_locks(&lk);
    *out_esi = ((uint32_t)cr53 << 24) | ((uint32_t)cr67 << 16)
             | ((uint32_t)cr92 << 8)  | (uint32_t)cr93;
    *out_edi = mm8190;
    *out_ebp = mm81a0;
}

static void savage_cleanup(void) {
    if (g_mmio512) {
        vmm_page_free((void *)g_mmio512, 0u);
        g_mmio512 = 0;
    }
}

static const struct DisplayBackendOps g_savage_s2_ops = {
    .id               = BACKEND_SAVAGE_IX_S2,
    .status_found_bit = 4u,
    .default_vbe_bpp  = 16u,
    .pci_vendor       = 0x5333u,
    .caps = {
        .is_overlay            = 1u,
        .direct_scaler_kind    = ACT_SCALER_S2_DIRECT,
        .supports_nn_toggle    = 0u,
        .hw_can_downscale      = 1u,
        .allow_single_buf      = 0u,
        .always_zero_on_reconf = 0u,
        .overlay_always_565    = 0u,
        .max_pre_w             = 816u,
        .pitch_align_bytes     = 2u,
        .default_s2_avail      = 0x200000u,
        .default_s2_cap        = 0x100000u,
    },
    .probe_pci           = savage_probe_pci,
    .post_pci_probe      = savage_post_pci_probe,
    .is_found            = savage_is_found,
    .prepare             = savage_prepare,
    .get_bar0            = savage_get_bar0,
    .get_panel_w         = savage_get_panel_w,
    .get_panel_h         = savage_get_panel_h,
    .get_usable_vram     = 0,
    .score_vbe_mode      = savage_score_vbe_mode,
    .fallback_vbe_mode   = savage_fallback_vbe_mode,
    .compute_lfb_layout  = savage_compute_lfb_layout,
    .on_vbe_mode_set     = savage_on_vbe_mode_set,
    .enter_mode          = 0,
    .leave_mode          = 0,
    .set_overlay_rect    = savage_set_overlay_rect,
    .flip                = savage_flip,
    .disable_overlay     = savage_disable_overlay,
    .vbe_mode_compatible = savage_vbe_mode_compatible,
    .get_status_regs     = savage_get_status_regs,
    .get_dbg             = 0,
    .cleanup             = savage_cleanup
};

const struct DisplayBackendOps *hw_savage_s2_backend(void) {
    return &g_savage_s2_ops;
}
