/*
 * hw_backend.h - Display Backend Vtable & Capability Descriptor Interface
 *
 * Isolates hardware-specific overlay, VBE scoring, and LFB aperture layout
 * details from `jlm_main.c`, `scaler_cpu.c`, and `vga_virt.c`.
 */
#ifndef S3S2SCAL_HW_BACKEND_H
#define S3S2SCAL_HW_BACKEND_H

#include <stdint.h>

struct VbeCachedMode {
    uint16_t mode;
    uint16_t w;
    uint16_t h;
    uint16_t pitch;
    uint32_t phys;
    uint8_t  bpp;
    uint8_t  is_555;
    uint8_t  has_lfb;
};

struct HwOverlayCaps {
    uint8_t  is_overlay;            /* 1 = hardware overlay backend, 0 = CPU */
    uint8_t  direct_scaler_kind;    /* ACT_SCALER_*_DIRECT value when hw_direct == 1 */
    uint8_t  supports_nn_toggle;    /* 1 = !BILINEAR selects ACT_SCALER_NN on direct path */
    uint8_t  hw_can_downscale;      /* 1 = overlay hardware downscales (Savage), 0 = upscale-only */
    uint8_t  allow_single_buf;      /* 1 = may drop to single-buffered (HiQV), 0 (Savage) */
    uint8_t  always_zero_on_reconf; /* 1 = zero overlay buffers on direct mode changes too */
    uint8_t  overlay_always_565;    /* 1 = overlay format is always RGB565 regardless of primary bpp */
    uint8_t  pad;
    uint16_t max_pre_w;             /* Max prefiltered overlay width */
    uint16_t pitch_align_bytes;     /* Power-of-2 overlay stride byte alignment (>= 2) */
    uint32_t default_s2_avail;      /* Pre-probe fallback s2_avail (bytes) */
    uint32_t default_s2_cap;        /* Pre-probe fallback s2_cap (bytes) */
};

struct DisplayBackendOps {
    uint8_t  id;
    uint8_t  status_found_bit;      /* Legacy STATUS (AL=0x00) EAX hardware bit (0 if none) */
    uint8_t  default_vbe_bpp;       /* Default primary VBE depth before first probe */
    uint8_t  pad0;
    uint16_t pci_vendor;            /* PCI vendor ID to match, or 0 if not PCI-bound */
    uint16_t pad1;
    struct HwOverlayCaps caps;

    int      (*probe_pci)(uint8_t bus, uint8_t dev, uint16_t devid, uint32_t bar0_raw);
    void     (*post_pci_probe)(void);
    int      (*is_found)(void);
    int      (*prepare)(void);
    uint32_t (*get_bar0)(void);
    uint32_t (*get_panel_w)(void);
    uint32_t (*get_panel_h)(void);
    uint32_t (*get_usable_vram)(uint32_t vbe_vram_bytes);

    int      (*score_vbe_mode)(const struct VbeCachedMode *cm, uint32_t usable_vram);
    int      (*fallback_vbe_mode)(uint32_t bw, uint32_t bh, uint32_t usable_vram,
                                  uint16_t *out_mode, uint32_t *out_w, uint32_t *out_h,
                                  uint32_t *out_pitch, uint32_t *out_phys,
                                  uint8_t *out_bpp, uint8_t *out_is555);
    void     (*compute_lfb_layout)(int for_overlay, uint32_t pitch, uint32_t h,
                                   uint32_t usable_vram, uint32_t *out_map_bytes,
                                   uint32_t *out_s2_b0, uint32_t *out_s2_b1,
                                   uint32_t *out_s2_cap, uint32_t *out_s2_avail);
    void     (*on_vbe_mode_set)(void);
    void     (*enter_mode)(uint32_t mode_w, uint32_t mode_h, uint8_t mode_bpp);
    void     (*leave_mode)(void);
    void     (*set_overlay_rect)(uint32_t src_w, uint32_t src_h,
                                 uint32_t dst_x, uint32_t dst_y,
                                 uint32_t dst_w, uint32_t dst_h,
                                 uint32_t buf0_off, uint32_t buf1_off,
                                 uint8_t cur_buf, int interp_en);
    void     (*flip)(uint32_t fb_off);
    void     (*disable_overlay)(void);
    int      (*vbe_mode_compatible)(uint32_t w, uint32_t h, uint8_t bpp, uint8_t is_555,
                                    uint32_t s2_avail, uint32_t s2_cap, uint8_t pri_555);
    void     (*get_status_regs)(uint32_t *out_esi, uint32_t *out_edi, uint32_t *out_ebp);
    void     (*get_dbg)(uint32_t idx, uint32_t *out_a, uint32_t *out_b);
    void     (*cleanup)(void);
};

/* Shared PCI command helper provided by jlm_main.c for PCI hardware backends */
void hw_pci_enable_io_mem(uint8_t bus, uint8_t dev);

const struct DisplayBackendOps *hw_savage_s2_backend(void);
const struct DisplayBackendOps *hw_ct_hiqv_backend(void);

#endif /* S3S2SCAL_HW_BACKEND_H */
