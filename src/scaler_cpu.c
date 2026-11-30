/*
 * scaler_cpu.c - Scaler Cascade Selector, Dirty-Row Halo, & CPU/Prefilter Engine
 *
 * Implements:
 *   1. Deterministic cascade selection: Scale4x > Scale3x > Scale2x > Bilinear > NN.
 *   2. Pillarbox / letterbox framing for Bilinear & NN (4:3, or 16:10 in LB1610).
 *   3. Dirty-row halo dilation (+-1 for Scale2x/3x, +-2 for Scale4x) + S2 prefilter
 *      ping-pong buffer convergence.
 *   4. Strip-mined L1-cached Scale4x, separable 2-pass Q2 Bilinear, row-cached NN,
 *      scalar fallbacks, and runtime MMX / MMX2 kernel dispatch.
 */
#include "vga_virt.h"

#define MAX_SRC_W 800u
#define MAX_SRC_H 600u
#define MAX_DST_W 2048u
#define MAX_DST_H 2048u

/* --- Static Ring-0 Buffers (kept off JEMM386's small ~4 KB kernel stack) --- */
static struct SimdFpuCtx g_simd_ctx;

static uint16_t g_pad_rows[3][MAX_SRC_W + 16u];
static int32_t  g_pad_row_sy[3];
static uint16_t g_scale4x_ring[4][(MAX_SRC_W * 2u) + 16u];
static int32_t  g_s4x_ring_iy[4];

/* Flattened 32-byte-aligned bilinear horizontal staging buffer + dynamic stride helper:
   Pentium III's 16 KB 4-way L1D cache has 4,096 bytes per way. A fixed ~4,112 B plane stride
   aliases all 6 active 2 KB planes (2 rows x R/G/B) onto sets 0..63 (6-way thrashing while
   sets 64..127 sit idle). Dynamic `plane_stride = ((dst_w * 2) + 64) & ~31` (2,112 B at 1024 px)
   staggers the 6 planes across both halves of L1D (<= 3 ways/set), cutting vertical-pass evictions. */
#define BILIN_MAX_PLANE_U16 (MAX_DST_W + 32u)
static uint16_t g_bilin_hbuf[2u * 3u * BILIN_MAX_PLANE_U16] __attribute__((aligned(32)));
static int32_t  g_bilin_slot_sy[2];
static uint16_t g_x0[MAX_DST_W];
static uint16_t g_y0[MAX_DST_H];
static uint16_t g_wx[MAX_DST_W];
static uint8_t  g_wy[MAX_DST_H];
static uint16_t g_nn_row[MAX_DST_W + 8u];

static uint8_t  g_dilated_dirty[MAX_SRC_H + 8u];
static uint8_t  g_emit_dirty[MAX_SRC_H + 8u];
static uint8_t  g_s2_prev_dirty[MAX_SRC_H + 8u];

/* --- Active Scaler Configuration & Viewport State --- */
struct ScalerState {
    uint8_t  backend;
    uint8_t  active_kind;
    uint8_t  simd_level;
    uint8_t  is_555;
    uint8_t  lb1610;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t pre_w;
    uint32_t pre_h;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t panel_w;
    uint32_t panel_h;
    uint32_t lfb_pitch;
    uint32_t s2_buf0;
    uint32_t s2_buf1;
    uint32_t s2_pitch;
    uint32_t s2_avail;
    uint8_t  hw_direct;
    uint8_t  single_buf;
    uint8_t  is_overlay;
};

static struct ScalerState g_sc;

static void zero_mem32(volatile uint8_t *dst, uint32_t bytes) {
    volatile uint32_t *d32 = (volatile uint32_t *)dst;
    uint32_t n32 = bytes >> 2;
    for (uint32_t i = 0u; i < n32; i++)
        d32[i] = 0u;
    volatile uint8_t *d8 = dst + (n32 << 2);
    for (uint32_t i = 0u; i < (bytes & 3u); i++)
        d8[i] = 0u;
}

static void zero_lfb_full(void) {
    if (!g_lfb || g_sc.panel_h == 0u || g_sc.lfb_pitch == 0u)
        return;
    uint32_t total = g_sc.lfb_pitch * g_sc.panel_h;
    zero_mem32(g_lfb, total);
}

static void compute_aspect_rect(uint32_t bound_w, uint32_t bound_h, uint32_t src_h, uint8_t lb1610,
                                uint32_t *out_x, uint32_t *out_y, uint32_t *out_w, uint32_t *out_h) {
    uint32_t aw = 4u, ah = 3u;
    if (lb1610 && (src_h == 200u || src_h == 400u)) {
        aw = 16u;
        ah = 10u;
    }

    uint32_t dw, dh;
    if (bound_w * ah <= bound_h * aw) {
        dw = bound_w & ~3u;
        dh = ((dw * ah) / aw) & ~1u;
        if (dh > bound_h) dh = bound_h & ~1u;
    } else {
        dh = bound_h & ~1u;
        dw = ((dh * aw) / ah) & ~3u;
        if (dw > bound_w) dw = bound_w & ~3u;
    }
    if (dw < 4u) dw = bound_w & ~3u;
    if (dh < 2u) dh = bound_h;

    *out_w = dw;
    *out_h = dh;
    *out_x = ((bound_w - dw) >> 1) & ~3u;
    *out_y = (bound_h - dh) >> 1;
}

static void build_bilin_axis(uint32_t src_len, uint32_t dst_len, uint16_t *out_idx, uint8_t *out_w) {
    if (dst_len == 0u || src_len == 0u)
        return;
    if (src_len == 1u || dst_len == 1u) {
        for (uint32_t i = 0u; i < dst_len; i++) {
            out_idx[i] = 0u;
            out_w[i] = 0u;
        }
        return;
    }
    for (uint32_t i = 0u; i < dst_len; i++) {
        int32_t pos_q6 = (int32_t)(((2u * i + 1u) * src_len * 32u) / dst_len) - 32;
        if (pos_q6 <= 0) {
            out_idx[i] = 0u;
            out_w[i] = 0u;
        } else {
            uint32_t idx = (uint32_t)pos_q6 >> 6;
            if (idx >= src_len - 1u) {
                out_idx[i] = (uint16_t)(src_len - 1u);
                out_w[i] = 0u;
            } else {
                out_idx[i] = (uint16_t)idx;
                out_w[i] = (uint8_t)(pos_q6 & 63);
            }
        }
    }
}

static void build_bilin_axis_h(uint32_t src_len, uint32_t dst_len, uint16_t *out_idx_bytes, uint16_t *out_w) {
    if (dst_len == 0u || src_len == 0u)
        return;
    if (src_len == 1u || dst_len == 1u) {
        for (uint32_t i = 0u; i < dst_len; i++) {
            out_idx_bytes[i] = 0u;
            out_w[i] = 0u;
        }
        return;
    }
    for (uint32_t i = 0u; i < dst_len; i++) {
        int32_t pos_q6 = (int32_t)(((2u * i + 1u) * src_len * 32u) / dst_len) - 32;
        if (pos_q6 <= 0) {
            out_idx_bytes[i] = 0u;
            out_w[i] = 0u;
        } else {
            uint32_t idx = (uint32_t)pos_q6 >> 6;
            if (idx >= src_len - 1u) {
                out_idx_bytes[i] = (uint16_t)((src_len - 2u) << 1);
                out_w[i] = 64u;
            } else {
                out_idx_bytes[i] = (uint16_t)(idx << 1);
                out_w[i] = (uint16_t)(pos_q6 & 63);
            }
        }
    }
}

static void build_nn_axis(uint32_t src_len, uint32_t dst_len, uint16_t *out_idx) {
    if (dst_len == 0u || src_len == 0u)
        return;
    for (uint32_t i = 0u; i < dst_len; i++)
        out_idx[i] = (uint16_t)((i * src_len) / dst_len);
}

void scaler_reset(void) {
    g_sc.src_w = 0u;
    g_sc.src_h = 0u;
    g_sc.pre_w = 0u;
    g_sc.pre_h = 0u;
    g_sc.dst_x = 0u;
    g_sc.dst_y = 0u;
    g_sc.dst_w = 0u;
    g_sc.dst_h = 0u;
    g_sc.panel_w = 0u;
    g_sc.panel_h = 0u;
    g_sc.lfb_pitch = 0u;
    g_sc.s2_pitch = 0u;
    g_sc.s2_avail = 0u;
    g_sc.hw_direct = 0u;
    g_sc.single_buf = 0u;
    g_sc.is_overlay = 0u;
    g_sc.active_kind = ACT_SCALER_HW_DIRECT;
}

static uint32_t align_pitch_px(uint32_t w, uint32_t align_bytes) {
    uint32_t b = w * 2u;
    uint32_t mask = (align_bytes > 2u) ? (align_bytes - 1u) : 1u;
    return (b + mask) & ~mask;
}

static void zero_overlay_surfaces(uint32_t b0, uint32_t b1, uint8_t single_buf,
                                  uint32_t bytes, uint32_t s2_buf_cap, uint32_t s2_avail) {
    if (!g_lfb || bytes == 0u)
        return;
    uint32_t limit = single_buf ? s2_avail : s2_buf_cap;
    if (limit > 0u && bytes > limit)
        bytes = limit;
    zero_mem32(g_lfb + b0, bytes);
    if (!single_buf && b1 != b0)
        zero_mem32(g_lfb + b1, bytes);
}

int scaler_configure(uint32_t src_w, uint32_t src_h, uint8_t lb1610, uint8_t active_backend,
                     const struct HwOverlayCaps *caps,
                     uint8_t scaler_mask, uint8_t simd_level, uint8_t is_555,
                     uint32_t panel_w, uint32_t panel_h, uint32_t lfb_pitch,
                     uint32_t s2_buf0, uint32_t s2_buf1, uint32_t s2_buf_cap,
                     uint32_t s2_avail_bytes) {
    if (src_w == 0u || src_h == 0u || panel_w == 0u || panel_h == 0u)
        return 0;
    if (src_w > MAX_SRC_W) src_w = MAX_SRC_W;
    if (src_h > MAX_SRC_H) src_h = MAX_SRC_H;
    if (panel_w > MAX_DST_W) panel_w = MAX_DST_W;
    if (panel_h > MAX_DST_H) panel_h = MAX_DST_H;

    uint8_t prev_backend = g_sc.backend;
    uint8_t prev_kind    = g_sc.active_kind;
    uint32_t prev_pw     = g_sc.panel_w;
    uint32_t prev_ph     = g_sc.panel_h;
    uint32_t prev_dx     = g_sc.dst_x;
    uint32_t prev_dy     = g_sc.dst_y;
    uint32_t prev_dw     = g_sc.dst_w;
    uint32_t prev_dh     = g_sc.dst_h;
    uint32_t prev_pre_w  = g_sc.pre_w;
    uint32_t prev_pre_h  = g_sc.pre_h;

    g_sc.backend    = active_backend;
    g_sc.simd_level = simd_level;
    g_sc.is_555     = is_555;
    g_sc.lb1610     = lb1610;
    g_sc.src_w      = src_w;
    g_sc.src_h      = src_h;
    g_sc.panel_w    = panel_w;
    g_sc.panel_h    = panel_h;
    g_sc.lfb_pitch  = lfb_pitch;
    g_sc.s2_buf0    = s2_buf0;
    g_sc.s2_buf1    = s2_buf1;
    g_sc.s2_avail   = s2_avail_bytes;
    g_sc.hw_direct  = 0u;
    g_sc.single_buf = 0u;
    g_sc.is_overlay = (caps && caps->is_overlay) ? 1u : 0u;

    static const uint8_t k_vals[3] = { 4u, 3u, 2u };
    static const uint8_t k_bits[3] = { SCALER_BIT_SCALE4X, SCALER_BIT_SCALE3X, SCALER_BIT_SCALE2X };
    static const uint8_t k_kind[3] = { ACT_SCALER_SCALE4X, ACT_SCALER_SCALE3X, ACT_SCALER_SCALE2X };

    if (caps && caps->is_overlay) {
        uint32_t align_b = caps->pitch_align_bytes ? (uint32_t)caps->pitch_align_bytes : 2u;
        compute_aspect_rect(panel_w, panel_h, src_h, lb1610,
                            &g_sc.dst_x, &g_sc.dst_y, &g_sc.dst_w, &g_sc.dst_h);

        if (!caps->hw_can_downscale && (src_w > g_sc.dst_w || src_h > g_sc.dst_h)) {
            g_sc.pre_w       = g_sc.dst_w;
            g_sc.pre_h       = g_sc.dst_h;
            g_sc.s2_pitch    = align_pitch_px(g_sc.pre_w, align_b);
            g_sc.hw_direct   = 0u;
            g_sc.active_kind = (scaler_mask & SCALER_BIT_BILINEAR)
                             ? ACT_SCALER_BILINEAR : ACT_SCALER_NN;
        } else {
            g_sc.pre_w       = src_w;
            g_sc.pre_h       = src_h;
            g_sc.s2_pitch    = align_pitch_px(src_w, align_b);
            g_sc.hw_direct   = (g_sc.s2_pitch == src_w * 2u) ? 1u : 0u;
            g_sc.active_kind = (caps->supports_nn_toggle && !(scaler_mask & SCALER_BIT_BILINEAR))
                             ? ACT_SCALER_NN : caps->direct_scaler_kind;

            for (uint32_t i = 0u; i < 3u; i++) {
                if ((scaler_mask & k_bits[i]) == 0u)
                    continue;
                uint32_t pw = src_w * k_vals[i];
                uint32_t ph = src_h * k_vals[i];
                uint32_t sp = align_pitch_px(pw, align_b);
                if (pw <= caps->max_pre_w && pw <= g_sc.dst_w && ph <= g_sc.dst_h &&
                    (sp * ph) <= s2_buf_cap) {
                    g_sc.active_kind = k_kind[i];
                    g_sc.pre_w       = pw;
                    g_sc.pre_h       = ph;
                    g_sc.s2_pitch    = sp;
                    g_sc.hw_direct   = 0u;
                    break;
                }
            }
        }

        /* Fit overlay surface strictly inside mapped VRAM aperture on 1 MB configs */
        if (caps->allow_single_buf && s2_avail_bytes > 0u &&
            (g_sc.s2_pitch * g_sc.pre_h) > s2_avail_bytes) {
            uint32_t ow = g_sc.pre_w;
            uint32_t oh = g_sc.pre_h;
            int fit = 0;
            for (uint32_t num = 63u; num >= 8u; num--) {
                uint32_t tw = ((ow * num) >> 6) & ~3u;
                uint32_t th = (oh * num) >> 6;
                if (tw < 64u) tw = 64u;
                if (th < 64u) th = 64u;
                uint32_t sp = align_pitch_px(tw, align_b);
                if ((sp * th) <= s2_avail_bytes) {
                    g_sc.pre_w    = tw;
                    g_sc.pre_h    = th;
                    g_sc.s2_pitch = sp;
                    fit = 1;
                    break;
                }
            }
            if (!fit) {
                g_sc.pre_w    = 64u;
                g_sc.pre_h    = 64u;
                g_sc.s2_pitch = align_pitch_px(64u, align_b);
            }
            g_sc.hw_direct   = 0u;
            g_sc.active_kind = (scaler_mask & SCALER_BIT_BILINEAR)
                             ? ACT_SCALER_BILINEAR : ACT_SCALER_NN;
        }

        if (caps->allow_single_buf && (g_sc.s2_pitch * g_sc.pre_h) > s2_buf_cap) {
            g_sc.single_buf = 1u;
            g_sc.s2_buf1 = s2_buf0;
        }

        if (!g_sc.hw_direct) {
            if (g_sc.active_kind == caps->direct_scaler_kind)
                g_sc.active_kind = ACT_SCALER_NN;
            if (g_sc.active_kind == ACT_SCALER_BILINEAR) {
                build_bilin_axis_h(src_w, g_sc.pre_w, g_x0, g_wx);
                build_bilin_axis(src_h, g_sc.pre_h, g_y0, g_wy);
            } else if (g_sc.active_kind == ACT_SCALER_NN) {
                build_nn_axis(src_w, g_sc.pre_w, g_x0);
                build_nn_axis(src_h, g_sc.pre_h, g_y0);
            }
        }

        int geom_chg = (prev_backend != active_backend || prev_kind != g_sc.active_kind ||
                        prev_pre_w != g_sc.pre_w || prev_pre_h != g_sc.pre_h);
        if (geom_chg && (!g_sc.hw_direct || caps->always_zero_on_reconf)) {
            for (uint32_t y = 0u; y < src_h; y++)
                g_s2_prev_dirty[y] = 1u;
            zero_overlay_surfaces(g_sc.s2_buf0, g_sc.s2_buf1, g_sc.single_buf,
                                  g_sc.s2_pitch * g_sc.pre_h, s2_buf_cap, s2_avail_bytes);
            return 1;
        }
        return (geom_chg || prev_dx != g_sc.dst_x || prev_dy != g_sc.dst_y ||
                prev_dw != g_sc.dst_w || prev_dh != g_sc.dst_h) ? 1 : 0;
    }

    /* Software fallback path (non-overlay backend): Scale4x > Scale3x > Scale2x > Bilinear > NN */
    g_sc.pre_w = src_w;
    g_sc.pre_h = src_h;
    uint8_t chosen = 0u;

    for (uint32_t i = 0u; i < 3u; i++) {
        if ((scaler_mask & k_bits[i]) == 0u)
            continue;
        uint32_t dw = src_w * k_vals[i];
        uint32_t dh = src_h * k_vals[i];
        if (dw <= panel_w && dh <= panel_h) {
            chosen = k_kind[i];
            g_sc.dst_w = dw;
            g_sc.dst_h = dh;
            g_sc.dst_x = ((panel_w - dw) >> 1) & ~3u;
            g_sc.dst_y = (panel_h - dh) >> 1;
            break;
        }
    }

    if (chosen == 0u) {
        chosen = (scaler_mask & SCALER_BIT_BILINEAR) ? ACT_SCALER_BILINEAR : ACT_SCALER_NN;
        compute_aspect_rect(panel_w, panel_h, src_h, lb1610,
                            &g_sc.dst_x, &g_sc.dst_y, &g_sc.dst_w, &g_sc.dst_h);
        if (chosen == ACT_SCALER_BILINEAR) {
            build_bilin_axis_h(src_w, g_sc.dst_w, g_x0, g_wx);
            build_bilin_axis(src_h, g_sc.dst_h, g_y0, g_wy);
        } else {
            build_nn_axis(src_w, g_sc.dst_w, g_x0);
            build_nn_axis(src_h, g_sc.dst_h, g_y0);
        }
    }

    g_sc.active_kind = chosen;

    if (prev_backend != active_backend || prev_pw != panel_w || prev_ph != panel_h ||
        prev_dx != g_sc.dst_x || prev_dy != g_sc.dst_y ||
        prev_dw != g_sc.dst_w || prev_dh != g_sc.dst_h) {
        zero_lfb_full();
        return 1;
    }
    return (prev_kind != chosen || prev_pre_w != g_sc.pre_w || prev_pre_h != g_sc.pre_h) ? 1 : 0;
}

uint16_t *scaler_begin_frame(uint16_t *cpu_staging, uint8_t front_buf, int *out_need_backfill) {
    if (g_sc.hw_direct) {
        uint8_t back_buf = g_sc.single_buf ? 0u : (front_buf ^ 1u);
        uint32_t back_off = back_buf ? g_sc.s2_buf1 : g_sc.s2_buf0;
        *out_need_backfill = g_sc.single_buf ? 0 : 1;
        return (uint16_t *)(uintptr_t)(g_lfb + back_off);
    }
    *out_need_backfill = 0;
    return cpu_staging;
}

/* --- Padded Row Loading & Scalar Fallbacks --- */

static void load_padded_row(uint16_t *dst_buf, const uint16_t *src, uint32_t src_w, uint32_t sy) {
    const uint16_t *srow = src + sy * src_w;
    uint16_t *p = &dst_buf[4];
    uint32_t *p32 = (uint32_t *)p;
    const uint32_t *s32 = (const uint32_t *)srow;
    uint32_t n32 = src_w >> 1;
    for (uint32_t i = 0u; i < n32; i++)
        p32[i] = s32[i];
    if (src_w & 1u)
        p[src_w - 1u] = srow[src_w - 1u];
    uint16_t first = p[0];
    uint16_t last  = p[src_w - 1u];
    dst_buf[0] = first;
    dst_buf[1] = first;
    dst_buf[2] = first;
    dst_buf[3] = first;
    for (uint32_t x = src_w; x < ((src_w + 3u) & ~3u) + 4u; x++)
        p[x] = last;
}

static const uint16_t *get_padded_row(uint32_t sy, const uint16_t *src, uint32_t src_w) {
    uint32_t slot = sy % 3u;
    if (g_pad_row_sy[slot] != (int32_t)sy) {
        load_padded_row(g_pad_rows[slot], src, src_w, sy);
        g_pad_row_sy[slot] = (int32_t)sy;
    }
    return &g_pad_rows[slot][4];
}

static void pad_scale2x_row(uint16_t *buf, uint32_t width) {
    uint16_t *p = &buf[4];
    uint16_t first = p[0];
    uint16_t last  = p[width - 1u];
    buf[0] = first;
    buf[1] = first;
    buf[2] = first;
    buf[3] = first;
    for (uint32_t x = width; x < ((width + 3u) & ~3u) + 4u; x++)
        p[x] = last;
}

static void scale2x_line_scalar(uint16_t *dst0, uint16_t *dst1, const uint16_t *row_b,
                                const uint16_t *row_e, const uint16_t *row_h, uint32_t width) {
    for (uint32_t x = 0u; x < width; x++) {
        uint16_t E = row_e[x];
        uint16_t B = row_b[x];
        uint16_t H = row_h[x];
        uint16_t D = row_e[(int32_t)x - 1];
        uint16_t F = row_e[x + 1u];
        if (B != H && D != F) {
            dst0[x * 2u + 0u] = (D == B) ? D : E;
            dst0[x * 2u + 1u] = (B == F) ? F : E;
            dst1[x * 2u + 0u] = (D == H) ? D : E;
            dst1[x * 2u + 1u] = (H == F) ? F : E;
        } else {
            dst0[x * 2u + 0u] = E;
            dst0[x * 2u + 1u] = E;
            dst1[x * 2u + 0u] = E;
            dst1[x * 2u + 1u] = E;
        }
    }
}

static void scale3x_line_scalar(uint16_t *dst0, uint16_t *dst1, uint16_t *dst2, const uint16_t *row_b,
                                const uint16_t *row_e, const uint16_t *row_h, uint32_t width) {
    for (uint32_t x = 0u; x < width; x++) {
        uint16_t E = row_e[x];
        uint16_t B = row_b[x];
        uint16_t H = row_h[x];
        uint16_t D = row_e[(int32_t)x - 1];
        uint16_t F = row_e[x + 1u];
        if (B != H && D != F) {
            uint16_t A = row_b[(int32_t)x - 1];
            uint16_t C = row_b[x + 1u];
            uint16_t G = row_h[(int32_t)x - 1];
            uint16_t I = row_h[x + 1u];
            int db = (D == B);
            int bf = (B == F);
            int dh = (D == H);
            int hf = (H == F);

            dst0[x * 3u + 0u] = db ? D : E;
            dst0[x * 3u + 1u] = ((db && E != C) || (bf && E != A)) ? B : E;
            dst0[x * 3u + 2u] = bf ? F : E;

            dst1[x * 3u + 0u] = ((db && E != G) || (dh && E != A)) ? D : E;
            dst1[x * 3u + 1u] = E;
            dst1[x * 3u + 2u] = ((bf && E != I) || (hf && E != C)) ? F : E;

            dst2[x * 3u + 0u] = dh ? D : E;
            dst2[x * 3u + 1u] = ((dh && E != I) || (hf && E != G)) ? H : E;
            dst2[x * 3u + 2u] = hf ? F : E;
        } else {
            dst0[x * 3u + 0u] = E; dst0[x * 3u + 1u] = E; dst0[x * 3u + 2u] = E;
            dst1[x * 3u + 0u] = E; dst1[x * 3u + 1u] = E; dst1[x * 3u + 2u] = E;
            dst2[x * 3u + 0u] = E; dst2[x * 3u + 1u] = E; dst2[x * 3u + 2u] = E;
        }
    }
}

static void copy_line_scalar(uint16_t *dst, const uint16_t *src, uint32_t width) {
    volatile uint32_t *d32 = (volatile uint32_t *)dst;
    const uint32_t *s32 = (const uint32_t *)src;
    uint32_t n32 = width >> 1;
    for (uint32_t i = 0u; i < n32; i++)
        d32[i] = s32[i];
    if (width & 1u)
        dst[width - 1u] = src[width - 1u];
}

static void copy_line_dispatch(uint16_t *dst, const uint16_t *src, uint32_t width, uint8_t simd) {
    if (simd != SIMD_LEVEL_SCALAR && (width & 3u) == 0u) {
        if (simd == SIMD_LEVEL_MMX2)
            copy_line_nt_mmx2(dst, src, width >> 2);
        else
            copy_line_mmx(dst, src, width >> 2);
    } else {
        copy_line_scalar(dst, src, width);
    }
}

static void emit_scale2x_dispatch(uint16_t *dst0, uint16_t *dst1, const uint16_t *rb,
                                  const uint16_t *re, const uint16_t *rh, uint32_t width,
                                  uint8_t simd) {
    if (simd != SIMD_LEVEL_SCALAR && (width & 3u) == 0u)
        scale2x_line_mmx(dst0, dst1, rb, re, rh, width >> 2);
    else
        scale2x_line_scalar(dst0, dst1, rb, re, rh, width);
}

static void emit_scale3x_dispatch(uint16_t *dst0, uint16_t *dst1, uint16_t *dst2,
                                  const uint16_t *rb, const uint16_t *re, const uint16_t *rh,
                                  uint32_t width, uint8_t simd) {
    if (simd != SIMD_LEVEL_SCALAR && (width & 3u) == 0u) {
        if (simd == SIMD_LEVEL_MMX2)
            scale3x_line_mmx2(dst0, dst1, dst2, rb, re, rh, width >> 2);
        else
            scale3x_line_mmx(dst0, dst1, dst2, rb, re, rh, width >> 2);
    } else {
        scale3x_line_scalar(dst0, dst1, dst2, rb, re, rh, width);
    }
}

static void scale4x_ensure_pass1_row(uint32_t k, const uint16_t *src, uint32_t src_w,
                                     uint32_t src_h, uint8_t simd) {
    int32_t iy0 = (int32_t)(k << 1);
    uint32_t s0 = (k << 1) & 3u;
    uint32_t s1 = (k << 1 | 1u) & 3u;
    if (g_s4x_ring_iy[s0] == iy0 && g_s4x_ring_iy[s1] == iy0 + 1)
        return;

    uint32_t km = (k > 0u) ? (k - 1u) : 0u;
    uint32_t kp = (k + 1u < src_h) ? (k + 1u) : k;
    const uint16_t *rb = get_padded_row(km, src, src_w);
    const uint16_t *re = get_padded_row(k,  src, src_w);
    const uint16_t *rh = get_padded_row(kp, src, src_w);

    uint16_t *d0 = &g_scale4x_ring[s0][4];
    uint16_t *d1 = &g_scale4x_ring[s1][4];
    emit_scale2x_dispatch(d0, d1, rb, re, rh, src_w, simd);
    pad_scale2x_row(g_scale4x_ring[s0], src_w << 1);
    pad_scale2x_row(g_scale4x_ring[s1], src_w << 1);
    g_s4x_ring_iy[s0] = iy0;
    g_s4x_ring_iy[s1] = iy0 + 1;
}

static uint32_t bilin_plane_stride_bytes(uint32_t dst_w) {
    /* Add one extra 32 B L1 set shift (+64 B padded down to 32 B) to avoid 4 KB set aliasing. */
    return ((dst_w * 2u) + 64u) & ~31u;
}

static void bilin_horiz_gen_dispatch(uint16_t *dst_r, uint32_t plane_stride, const uint16_t *srow,
                                     const uint16_t *x0_b, const uint16_t *wx16, uint32_t count4,
                                     uint8_t is_555) {
    if (is_555)
        bilin_horiz_555_mmx(dst_r, plane_stride, srow, x0_b, wx16, count4);
    else
        bilin_horiz_565_mmx(dst_r, plane_stride, srow, x0_b, wx16, count4);
}

static void bilin_horiz_row_q2(uint32_t slot, const uint16_t *src, uint32_t src_w, uint32_t dst_w,
                               uint32_t sy, uint32_t plane_stride, uint8_t is_555, uint8_t simd) {
    const uint16_t *srow = src + sy * src_w;
    uint32_t plane_u16 = plane_stride >> 1;
    uint16_t *ro = g_bilin_hbuf + slot * (3u * plane_u16);

    if (simd != SIMD_LEVEL_SCALAR && src_w >= 2u && (dst_w & 3u) == 0u) {
        if (src_w * 8u == dst_w * 5u && (src_w % 5u) == 0u && src_w >= 15u) {
            /* Peel the first and last 8 px through the generic kernel: build_bilin_axis_h() clamps
               i=0 -> s[0] and i=dst_w-1 -> s[src_w-1], so interior groups 1..groups-2 always keep
               s[-1]..s[5] in bounds with zero branches inside bilin_horiz_5to8_*. */
            uint32_t groups = src_w / 5u;
            uint32_t tail = dst_w - 8u;
            bilin_horiz_gen_dispatch(ro, plane_stride, srow, g_x0, g_wx, 2u, is_555);
            if (is_555) {
                if (simd == SIMD_LEVEL_MMX2)
                    bilin_horiz_5to8_555_mmx2(ro + 8u, plane_stride, srow + 5u, groups - 2u);
                else
                    bilin_horiz_5to8_555_mmx(ro + 8u, plane_stride, srow + 5u, groups - 2u);
            } else {
                if (simd == SIMD_LEVEL_MMX2)
                    bilin_horiz_5to8_565_mmx2(ro + 8u, plane_stride, srow + 5u, groups - 2u);
                else
                    bilin_horiz_5to8_565_mmx(ro + 8u, plane_stride, srow + 5u, groups - 2u);
            }
            bilin_horiz_gen_dispatch(ro + tail, plane_stride, srow, g_x0 + tail, g_wx + tail, 2u, is_555);
        } else {
            bilin_horiz_gen_dispatch(ro, plane_stride, srow, g_x0, g_wx, dst_w >> 2, is_555);
        }
        g_bilin_slot_sy[slot] = (int32_t)sy;
        return;
    }

    uint16_t *go = ro + plane_u16;
    uint16_t *bo = ro + (plane_u16 << 1);

    if (is_555) {
        for (uint32_t x = 0u; x < dst_w; x++) {
            uint32_t idx = (uint32_t)g_x0[x] >> 1;
            uint32_t w1  = g_wx[x];
            uint16_t p0  = srow[idx];
            uint16_t p1  = (src_w >= 2u) ? srow[idx + 1u] : p0;
            if (w1 == 0u || p0 == p1) {
                ro[x] = (uint16_t)(((p0 >> 10) & 0x1Fu) << 2);
                go[x] = (uint16_t)(((p0 >> 5) & 0x1Fu) << 2);
                bo[x] = (uint16_t)((p0 & 0x1Fu) << 2);
            } else if (w1 == 64u) {
                ro[x] = (uint16_t)(((p1 >> 10) & 0x1Fu) << 2);
                go[x] = (uint16_t)(((p1 >> 5) & 0x1Fu) << 2);
                bo[x] = (uint16_t)((p1 & 0x1Fu) << 2);
            } else {
                int32_t r0 = (int32_t)((p0 >> 10) & 0x1Fu), r1 = (int32_t)((p1 >> 10) & 0x1Fu);
                int32_t g0 = (int32_t)((p0 >> 5) & 0x1Fu),  g1 = (int32_t)((p1 >> 5) & 0x1Fu);
                int32_t b0 = (int32_t)(p0 & 0x1Fu),         b1 = (int32_t)(p1 & 0x1Fu);
                ro[x] = (uint16_t)(((r0 << 6) + (r1 - r0) * (int32_t)w1 + 8) >> 4);
                go[x] = (uint16_t)(((g0 << 6) + (g1 - g0) * (int32_t)w1 + 8) >> 4);
                bo[x] = (uint16_t)(((b0 << 6) + (b1 - b0) * (int32_t)w1 + 8) >> 4);
            }
        }
    } else {
        for (uint32_t x = 0u; x < dst_w; x++) {
            uint32_t idx = (uint32_t)g_x0[x] >> 1;
            uint32_t w1  = g_wx[x];
            uint16_t p0  = srow[idx];
            uint16_t p1  = (src_w >= 2u) ? srow[idx + 1u] : p0;
            if (w1 == 0u || p0 == p1) {
                ro[x] = (uint16_t)(((p0 >> 11) & 0x1Fu) << 2);
                go[x] = (uint16_t)(((p0 >> 5) & 0x3Fu) << 2);
                bo[x] = (uint16_t)((p0 & 0x1Fu) << 2);
            } else if (w1 == 64u) {
                ro[x] = (uint16_t)(((p1 >> 11) & 0x1Fu) << 2);
                go[x] = (uint16_t)(((p1 >> 5) & 0x3Fu) << 2);
                bo[x] = (uint16_t)((p1 & 0x1Fu) << 2);
            } else {
                int32_t r0 = (int32_t)((p0 >> 11) & 0x1Fu), r1 = (int32_t)((p1 >> 11) & 0x1Fu);
                int32_t g0 = (int32_t)((p0 >> 5) & 0x3Fu),  g1 = (int32_t)((p1 >> 5) & 0x3Fu);
                int32_t b0 = (int32_t)(p0 & 0x1Fu),         b1 = (int32_t)(p1 & 0x1Fu);
                ro[x] = (uint16_t)(((r0 << 6) + (r1 - r0) * (int32_t)w1 + 8) >> 4);
                go[x] = (uint16_t)(((g0 << 6) + (g1 - g0) * (int32_t)w1 + 8) >> 4);
                bo[x] = (uint16_t)(((b0 << 6) + (b1 - b0) * (int32_t)w1 + 8) >> 4);
            }
        }
    }
    g_bilin_slot_sy[slot] = (int32_t)sy;
}

static void bilin_vert_scalar(uint16_t *dst, const uint16_t *r0, const uint16_t *g0, const uint16_t *b0,
                              const uint16_t *r1, const uint16_t *g1, const uint16_t *b1,
                              uint32_t wy, uint32_t dst_w, uint8_t is_555) {
    int32_t wy_s = (int32_t)wy;
    uint32_t r_shift = is_555 ? 10u : 11u;
    volatile uint32_t *dst32 = (volatile uint32_t *)dst;
    uint32_t pairs = dst_w >> 1;

    for (uint32_t p = 0u; p < pairs; p++) {
        uint32_t i0 = p * 2u;
        uint32_t i1 = i0 + 1u;

        uint32_t rv0 = (uint32_t)((int32_t)r0[i0] + ((((int32_t)r1[i0] - (int32_t)r0[i0]) * wy_s + 32) >> 6)) >> 2;
        uint32_t gv0 = (uint32_t)((int32_t)g0[i0] + ((((int32_t)g1[i0] - (int32_t)g0[i0]) * wy_s + 32) >> 6)) >> 2;
        uint32_t bv0 = (uint32_t)((int32_t)b0[i0] + ((((int32_t)b1[i0] - (int32_t)b0[i0]) * wy_s + 32) >> 6)) >> 2;
        uint16_t px0 = (uint16_t)((rv0 << r_shift) | (gv0 << 5) | bv0);

        uint32_t rv1 = (uint32_t)((int32_t)r0[i1] + ((((int32_t)r1[i1] - (int32_t)r0[i1]) * wy_s + 32) >> 6)) >> 2;
        uint32_t gv1 = (uint32_t)((int32_t)g0[i1] + ((((int32_t)g1[i1] - (int32_t)g0[i1]) * wy_s + 32) >> 6)) >> 2;
        uint32_t bv1 = (uint32_t)((int32_t)b0[i1] + ((((int32_t)b1[i1] - (int32_t)b0[i1]) * wy_s + 32) >> 6)) >> 2;
        uint16_t px1 = (uint16_t)((rv1 << r_shift) | (gv1 << 5) | bv1);

        dst32[p] = (uint32_t)px0 | ((uint32_t)px1 << 16);
    }
}

static void nn_build_horiz_row(const uint16_t *srow, uint32_t src_w, uint32_t out_w, uint8_t simd) {
    if (src_w * 8u == out_w * 5u && (src_w % 5u) == 0u) {
        uint32_t groups = src_w / 5u;
        if (simd == SIMD_LEVEL_MMX2) {
            nn_horiz_5to8_mmx2(g_nn_row, srow, groups);
            return;
        }
        uint32_t *d32 = (uint32_t *)g_nn_row;
        const uint16_t *s = srow;
        for (uint32_t g = 0u; g < groups; g++, s += 5u, d32 += 4u) {
            uint32_t p0 = s[0], p1 = s[1], p2 = s[2], p3 = s[3], p4 = s[4];
            d32[0] = p0 | (p0 << 16);
            d32[1] = p1 | (p1 << 16);
            d32[2] = p2 | (p3 << 16);
            d32[3] = p3 | (p4 << 16);
        }
        return;
    }
    if (src_w * 16u == out_w * 5u && (src_w % 5u) == 0u) {
        uint32_t groups = src_w / 5u;
        if (simd == SIMD_LEVEL_MMX2) {
            nn_horiz_5to16_mmx2(g_nn_row, srow, groups);
            return;
        }
        uint32_t *d32 = (uint32_t *)g_nn_row;
        const uint16_t *s = srow;
        for (uint32_t g = 0u; g < groups; g++, s += 5u, d32 += 8u) {
            uint32_t p0 = s[0], p1 = s[1], p2 = s[2], p3 = s[3], p4 = s[4];
            d32[0] = p0 | (p0 << 16);
            d32[1] = p0 | (p0 << 16);
            d32[2] = p1 | (p1 << 16);
            d32[3] = p1 | (p2 << 16);
            d32[4] = p2 | (p2 << 16);
            d32[5] = p3 | (p3 << 16);
            d32[6] = p3 | (p4 << 16);
            d32[7] = p4 | (p4 << 16);
        }
        return;
    }

    uint32_t *d32 = (uint32_t *)g_nn_row;
    uint32_t pairs = out_w >> 1;
    for (uint32_t p = 0u; p < pairs; p++) {
        uint32_t x = p << 1;
        d32[p] = (uint32_t)srow[g_x0[x]] | ((uint32_t)srow[g_x0[x + 1u]] << 16);
    }
    if (out_w & 1u)
        g_nn_row[out_w - 1u] = srow[g_x0[out_w - 1u]];
}

/* --- Frame Presentation --- */

void scaler_present_frame(const uint16_t *cpu_staging, uint32_t src_w, uint32_t src_h,
                          const uint8_t *row_dirty, int full_redraw, uint8_t front_buf) {
    if (!g_lfb || !cpu_staging || src_w == 0u || src_h == 0u)
        return;

    uint8_t kind = g_sc.active_kind;
    if (g_sc.hw_direct)
        return;

    uint8_t *dst_base;
    uint32_t dst_pitch;
    int dbl_overlay = g_sc.is_overlay && !g_sc.single_buf;
    if (g_sc.is_overlay) {
        uint8_t back_buf = g_sc.single_buf ? 0u : (front_buf ^ 1u);
        uint32_t back_off = back_buf ? g_sc.s2_buf1 : g_sc.s2_buf0;
        dst_base = (uint8_t *)(uintptr_t)(g_lfb + back_off);
        dst_pitch = g_sc.s2_pitch;
    } else {
        dst_base = (uint8_t *)(uintptr_t)(g_lfb + g_sc.dst_y * g_sc.lfb_pitch + (g_sc.dst_x * 2u));
        dst_pitch = g_sc.lfb_pitch;
    }

    uint8_t simd = g_sc.simd_level;

    if (kind == ACT_SCALER_SCALE2X || kind == ACT_SCALER_SCALE3X || kind == ACT_SCALER_SCALE4X) {
        uint32_t halo = (kind == ACT_SCALER_SCALE4X) ? 2u : 1u;
        for (uint32_t y = 0u; y < src_h; y++) {
            uint8_t d = full_redraw ? 1u : 0u;
            if (!d && row_dirty) {
                uint32_t y0 = (y >= halo) ? (y - halo) : 0u;
                uint32_t y1 = (y + halo < src_h) ? (y + halo) : (src_h - 1u);
                for (uint32_t j = y0; j <= y1; j++) {
                    if (row_dirty[j]) { d = 1u; break; }
                }
            }
            g_dilated_dirty[y] = d;
            if (dbl_overlay) {
                g_emit_dirty[y] = d | g_s2_prev_dirty[y];
                g_s2_prev_dirty[y] = d;
            } else {
                g_emit_dirty[y] = d;
            }
        }

        int any_dirty = 0;
        for (uint32_t y = 0u; y < src_h; y++) {
            if (g_emit_dirty[y]) { any_dirty = 1; break; }
        }
        if (!any_dirty)
            return;

        if (simd != SIMD_LEVEL_SCALAR)
            simd_fpu_begin(&g_simd_ctx);

        g_pad_row_sy[0] = -1;
        g_pad_row_sy[1] = -1;
        g_pad_row_sy[2] = -1;
        uint16_t *out0 = g_bilin_hbuf;
        uint16_t *out1 = g_bilin_hbuf + BILIN_MAX_PLANE_U16;
        uint16_t *out2 = g_bilin_hbuf + (2u * BILIN_MAX_PLANE_U16);

        if (kind == ACT_SCALER_SCALE2X) {
            uint32_t w2 = src_w << 1;
            /* MMX/MMX2 ALU is light enough that staging 2 output rows in L1 WB RAM and streaming
               sequentially beats direct interleaved WC writes; Scalar skips staging to avoid an extra
               WB pass when direct uint16 stores to 2 lines fit cleanly inside PIII's 6 WC buffers. */
            int stage_wb = (simd != SIMD_LEVEL_SCALAR && (src_w & 3u) == 0u);
            for (uint32_t sy = 0u; sy < src_h; sy++) {
                if (!g_emit_dirty[sy])
                    continue;
                uint32_t ym = (sy > 0u) ? (sy - 1u) : 0u;
                uint32_t yp = (sy + 1u < src_h) ? (sy + 1u) : sy;
                const uint16_t *rb = get_padded_row(ym, cpu_staging, src_w);
                const uint16_t *re = get_padded_row(sy, cpu_staging, src_w);
                const uint16_t *rh = get_padded_row(yp, cpu_staging, src_w);
                uint16_t *d0 = (uint16_t *)(dst_base + (sy * 2u + 0u) * dst_pitch);
                uint16_t *d1 = (uint16_t *)(dst_base + (sy * 2u + 1u) * dst_pitch);
                if (stage_wb) {
                    emit_scale2x_dispatch(out0, out1, rb, re, rh, src_w, simd);
                    copy_line_dispatch(d0, out0, w2, simd);
                    copy_line_dispatch(d1, out1, w2, simd);
                } else {
                    emit_scale2x_dispatch(d0, d1, rb, re, rh, src_w, simd);
                }
            }
        } else if (kind == ACT_SCALER_SCALE3X) {
            uint32_t w3 = src_w * 3u;
            /* MMX/MMX2 emit 24-byte STORE_3X_ROW bursts across 3 WC streams (fitting PIII's 6 WC buffers)
               so Scale3x's heavy ALU overlaps WC bus drains (WB staging serializes them: +0.6..+1.4 ms);
               Scalar's narrow stores thrash WC fill buffers, so staging in WB RAM saves ~0.7..1.7 ms. */
            int direct_wc = (simd != SIMD_LEVEL_SCALAR && (src_w & 3u) == 0u);
            for (uint32_t sy = 0u; sy < src_h; sy++) {
                if (!g_emit_dirty[sy])
                    continue;
                uint32_t ym = (sy > 0u) ? (sy - 1u) : 0u;
                uint32_t yp = (sy + 1u < src_h) ? (sy + 1u) : sy;
                const uint16_t *rb = get_padded_row(ym, cpu_staging, src_w);
                const uint16_t *re = get_padded_row(sy, cpu_staging, src_w);
                const uint16_t *rh = get_padded_row(yp, cpu_staging, src_w);
                uint16_t *d0 = (uint16_t *)(dst_base + (sy * 3u + 0u) * dst_pitch);
                uint16_t *d1 = (uint16_t *)(dst_base + (sy * 3u + 1u) * dst_pitch);
                uint16_t *d2 = (uint16_t *)(dst_base + (sy * 3u + 2u) * dst_pitch);
                if (direct_wc) {
                    emit_scale3x_dispatch(d0, d1, d2, rb, re, rh, src_w, simd);
                } else {
                    emit_scale3x_dispatch(out0, out1, out2, rb, re, rh, src_w, simd);
                    copy_line_dispatch(d0, out0, w3, simd);
                    copy_line_dispatch(d1, out1, w3, simd);
                    copy_line_dispatch(d2, out2, w3, simd);
                }
            }
        } else {
            g_s4x_ring_iy[0] = -1;
            g_s4x_ring_iy[1] = -1;
            g_s4x_ring_iy[2] = -1;
            g_s4x_ring_iy[3] = -1;
            uint32_t w2 = src_w << 1;
            uint32_t w4 = src_w << 2;
            /* Same asymmetric WC rule as Scale2x above, keyed on pass-2 width `w2`. */
            int stage_wb = (simd != SIMD_LEVEL_SCALAR && (w2 & 3u) == 0u);

            for (uint32_t sy = 0u; sy < src_h; sy++) {
                if (!g_emit_dirty[sy])
                    continue;
                if (sy > 0u)
                    scale4x_ensure_pass1_row(sy - 1u, cpu_staging, src_w, src_h, simd);
                scale4x_ensure_pass1_row(sy, cpu_staging, src_w, src_h, simd);

                uint32_t iy_top = sy << 1;
                uint32_t iy_bot = iy_top + 1u;
                const uint16_t *b0 = &g_scale4x_ring[(sy > 0u ? (iy_top - 1u) : 0u) & 3u][4];
                const uint16_t *e0 = &g_scale4x_ring[iy_top & 3u][4];
                const uint16_t *h0 = &g_scale4x_ring[iy_bot & 3u][4];
                uint16_t *d0 = (uint16_t *)(dst_base + (sy * 4u + 0u) * dst_pitch);
                uint16_t *d1 = (uint16_t *)(dst_base + (sy * 4u + 1u) * dst_pitch);
                if (stage_wb) {
                    emit_scale2x_dispatch(out0, out1, b0, e0, h0, w2, simd);
                    copy_line_dispatch(d0, out0, w4, simd);
                    copy_line_dispatch(d1, out1, w4, simd);
                } else {
                    emit_scale2x_dispatch(d0, d1, b0, e0, h0, w2, simd);
                }

                if (sy + 1u < src_h)
                    scale4x_ensure_pass1_row(sy + 1u, cpu_staging, src_w, src_h, simd);

                const uint16_t *b1 = &g_scale4x_ring[iy_top & 3u][4];
                const uint16_t *e1 = &g_scale4x_ring[iy_bot & 3u][4];
                const uint16_t *h1 = &g_scale4x_ring[(sy + 1u < src_h ? (iy_bot + 1u) : iy_bot) & 3u][4];
                uint16_t *d2 = (uint16_t *)(dst_base + (sy * 4u + 2u) * dst_pitch);
                uint16_t *d3 = (uint16_t *)(dst_base + (sy * 4u + 3u) * dst_pitch);
                if (stage_wb) {
                    emit_scale2x_dispatch(out0, out1, b1, e1, h1, w2, simd);
                    copy_line_dispatch(d2, out0, w4, simd);
                    copy_line_dispatch(d3, out1, w4, simd);
                } else {
                    emit_scale2x_dispatch(d2, d3, b1, e1, h1, w2, simd);
                }
            }
        }

        if (simd != SIMD_LEVEL_SCALAR)
            simd_fpu_end(&g_simd_ctx, simd == SIMD_LEVEL_MMX2);
        else
            __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
        return;
    }

    if (kind == ACT_SCALER_BILINEAR || kind == ACT_SCALER_NN) {
        for (uint32_t y = 0u; y < src_h; y++) {
            uint8_t d = full_redraw ? 1u : ((row_dirty && row_dirty[y]) ? 1u : 0u);
            if (dbl_overlay) {
                g_emit_dirty[y] = d | g_s2_prev_dirty[y];
                g_s2_prev_dirty[y] = d;
            } else {
                g_emit_dirty[y] = d;
            }
        }
    }

    uint32_t out_w = g_sc.is_overlay ? g_sc.pre_w : g_sc.dst_w;
    uint32_t out_h = g_sc.is_overlay ? g_sc.pre_h : g_sc.dst_h;

    if (kind == ACT_SCALER_BILINEAR) {
        g_bilin_slot_sy[0] = -1;
        g_bilin_slot_sy[1] = -1;
        int fpu_active = 0;
        uint32_t plane_stride = bilin_plane_stride_bytes(out_w);
        uint32_t plane_u16 = plane_stride >> 1;

        for (uint32_t dy = 0u; dy < out_h; dy++) {
            uint32_t sy0 = g_y0[dy];
            uint32_t wy  = g_wy[dy];
            uint32_t sy1 = (wy != 0u && sy0 + 1u < src_h) ? (sy0 + 1u) : sy0;
            if (!g_emit_dirty[sy0] && !g_emit_dirty[sy1])
                continue;

            if (!fpu_active && simd != SIMD_LEVEL_SCALAR) {
                simd_fpu_begin(&g_simd_ctx);
                fpu_active = 1;
            }

            uint32_t s0_slot = sy0 & 1u;
            uint32_t s1_slot = sy1 & 1u;
            if (g_bilin_slot_sy[s0_slot] != (int32_t)sy0)
                bilin_horiz_row_q2(s0_slot, cpu_staging, src_w, out_w, sy0, plane_stride, g_sc.is_555, simd);
            if (g_bilin_slot_sy[s1_slot] != (int32_t)sy1)
                bilin_horiz_row_q2(s1_slot, cpu_staging, src_w, out_w, sy1, plane_stride, g_sc.is_555, simd);

            uint16_t *s0_r = g_bilin_hbuf + s0_slot * (3u * plane_u16);
            uint16_t *s1_r = g_bilin_hbuf + s1_slot * (3u * plane_u16);
            uint16_t *dline = (uint16_t *)(dst_base + dy * dst_pitch);
            if (simd != SIMD_LEVEL_SCALAR && (out_w & 3u) == 0u) {
                uint32_t c4 = out_w >> 2;
                if (g_sc.is_555) {
                    if (simd == SIMD_LEVEL_MMX2)
                        bilin_vert_555_mmx2_nt(dline, s0_r, s1_r, plane_stride, wy, c4);
                    else
                        bilin_vert_555_mmx(dline, s0_r, s1_r, plane_stride, wy, c4);
                } else {
                    if (simd == SIMD_LEVEL_MMX2)
                        bilin_vert_565_mmx2_nt(dline, s0_r, s1_r, plane_stride, wy, c4);
                    else
                        bilin_vert_565_mmx(dline, s0_r, s1_r, plane_stride, wy, c4);
                }
            } else {
                bilin_vert_scalar(dline,
                                  s0_r, s0_r + plane_u16, s0_r + (plane_u16 << 1),
                                  s1_r, s1_r + plane_u16, s1_r + (plane_u16 << 1),
                                  wy, out_w, g_sc.is_555);
            }
        }
        if (fpu_active)
            simd_fpu_end(&g_simd_ctx, simd == SIMD_LEVEL_MMX2);
        else
            __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
        return;
    }

    /* ACT_SCALER_NN: row-cached nearest-neighbor */
    int32_t cached_sy = -1;
    int fpu_active = 0;
    for (uint32_t dy = 0u; dy < out_h; dy++) {
        uint32_t sy = g_y0[dy];
        if (!g_emit_dirty[sy])
            continue;
        if (!fpu_active && simd != SIMD_LEVEL_SCALAR) {
            simd_fpu_begin(&g_simd_ctx);
            fpu_active = 1;
        }
        const uint16_t *src_line;
        if (src_w == out_w) {
            src_line = cpu_staging + sy * src_w;
        } else {
            if (cached_sy != (int32_t)sy) {
                nn_build_horiz_row(cpu_staging + sy * src_w, src_w, out_w, simd);
                cached_sy = (int32_t)sy;
            }
            src_line = g_nn_row;
        }
        uint16_t *dline = (uint16_t *)(dst_base + dy * dst_pitch);
        copy_line_dispatch(dline, src_line, out_w, simd);
    }
    if (fpu_active)
        simd_fpu_end(&g_simd_ctx, simd == SIMD_LEVEL_MMX2);
    else
        __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
}

void scaler_blank_frame(void) {
    if (!g_lfb || g_sc.is_overlay)
        return;
    uint32_t row_bytes = g_sc.dst_w * 2u;
    for (uint32_t dy = 0u; dy < g_sc.dst_h; dy++)
        zero_mem32(g_lfb + (g_sc.dst_y + dy) * g_sc.lfb_pitch + g_sc.dst_x * 2u, row_bytes);
    __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
}

uint8_t scaler_get_active_kind(void) {
    return g_sc.active_kind;
}

uint8_t scaler_is_hw_direct(void) {
    return g_sc.hw_direct;
}

uint8_t scaler_is_single_buffered(void) {
    return g_sc.single_buf;
}

uint32_t scaler_get_s2_pitch(void) {
    return g_sc.s2_pitch;
}

void scaler_get_pre_size(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = g_sc.pre_w;
    if (out_h) *out_h = g_sc.pre_h;
}

void scaler_get_dst_rect(uint32_t *out_x, uint32_t *out_y, uint32_t *out_w, uint32_t *out_h) {
    if (out_x) *out_x = g_sc.dst_x;
    if (out_y) *out_y = g_sc.dst_y;
    if (out_w) *out_w = g_sc.dst_w;
    if (out_h) *out_h = g_sc.dst_h;
}
