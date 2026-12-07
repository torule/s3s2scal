/*
 * cmd_parse.h - Shared freestanding configuration flag parser for S3S2SCAL.DLL (JLOAD)
 * and S3S2SCAL.COM (DOS CLI).
 *
 * Accepts identical case-insensitive, space-separated tokens on both sides, with an
 * optional leading '/' and either ':' or '=' on key-value parameters (MAXW/MAXH).
 */
#ifndef S3S2SCAL_CMD_PARSE_H
#define S3S2SCAL_CMD_PARSE_H

#include <stdint.h>

#define BACKEND_SAVAGE_IX_S2 0u
#define BACKEND_CPU          1u
#define BACKEND_CT_HIQV      2u
#define BACKEND_AUTO         (-2)

/* Enabled scaler bitmask (NN is always enabled as the fallback floor) */
#define SCALER_BIT_NN        0x01u
#define SCALER_BIT_BILINEAR  0x02u
#define SCALER_BIT_SCALE2X   0x04u
#define SCALER_BIT_SCALE3X   0x08u
#define SCALER_BIT_SCALE4X   0x10u
#define SCALER_BITS_SCALENX  (SCALER_BIT_SCALE2X | SCALER_BIT_SCALE3X | SCALER_BIT_SCALE4X)
#define SCALER_DEFAULT_MASK  (SCALER_BIT_NN | SCALER_BIT_BILINEAR)

enum s3_active_scaler {
    ACT_SCALER_HW_DIRECT      = 0u,
    ACT_SCALER_S2_DIRECT      = 0u,
    ACT_SCALER_NN             = 1u,
    ACT_SCALER_BILINEAR       = 2u,
    ACT_SCALER_SCALE2X        = 3u,
    ACT_SCALER_SCALE3X        = 4u,
    ACT_SCALER_SCALE4X        = 5u,
    ACT_SCALER_CT_HIQV_DIRECT = 6u
};

/* SET_CONFIG (AL=0x07) EBX extension flags */
#define S3_CFG_FLAG_AUTO_BACKEND (1u << 14)
#define S3_CFG_FLAG_EXT_BACKEND  (1u << 15)
#define S3_CFG_FLAG_SET_VSYNC70  (1u << 20)
#define S3_CFG_FLAG_VSYNC70_ON   (1u << 21)

/* GET_EXT_STATUS (AL=0x06) EBP extension word */
#define S3_EXT_EBP_MAGIC         0x53320000u
#define S3_EXT_EBP_HW_OVERLAY    (1u << 8)
#define S3_EXT_EBP_HW_FP         (1u << 9)
#define S3_EXT_EBP_MAX_OVRD      (1u << 10)
#define S3_EXT_EBP_SINGLE_BUF    (1u << 11)
#define S3_EXT_EBP_VSYNC70       (1u << 12)

static inline uint8_t s3_backend_is_hw_overlay(uint8_t backend) {
    return (backend != BACKEND_CPU) ? 1u : 0u;
}

static inline uint8_t s3_scaler_is_hw_direct(uint8_t kind) {
    return (kind == ACT_SCALER_S2_DIRECT || kind == ACT_SCALER_CT_HIQV_DIRECT) ? 1u : 0u;
}

static inline const char *s3_backend_name(uint8_t backend) {
    if (backend == BACKEND_SAVAGE_IX_S2) return "savage_ix_s2";
    if (backend == BACKEND_CT_HIQV)      return "ct_hiqv";
    if (backend == BACKEND_CPU)          return "cpu";
    return "unknown";
}

/* Helpers for GET_EXT_STATUS (AL=0x06) and SET_CONFIG (AL=0x07) backend & scaler fields */
static inline uint8_t s3_ext_cfg_backend(uint32_t eax) {
    uint8_t b2 = (uint8_t)((eax >> 20) & 3u);
    if (b2 != 0u)
        return b2;
    return (eax & 1u) ? BACKEND_CPU : BACKEND_SAVAGE_IX_S2;
}

static inline uint8_t s3_ext_act_backend(uint32_t eax) {
    uint8_t b2 = (uint8_t)((eax >> 22) & 3u);
    if (b2 != 0u)
        return b2;
    return (eax & 2u) ? BACKEND_CPU : BACKEND_SAVAGE_IX_S2;
}

static inline uint8_t s3_ext_cfg_backend_ex(uint32_t eax, uint32_t ebp) {
    if ((ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC)
        return (uint8_t)(ebp & 0x0Fu);
    return s3_ext_cfg_backend(eax);
}

static inline uint8_t s3_ext_act_backend_ex(uint32_t eax, uint32_t ebp) {
    if ((ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC)
        return (uint8_t)((ebp >> 4) & 0x0Fu);
    return s3_ext_act_backend(eax);
}

static inline uint8_t s3_ext_is_hw_overlay(uint32_t eax, uint32_t ebp) {
    if ((ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC)
        return (ebp & S3_EXT_EBP_HW_OVERLAY) ? 1u : 0u;
    return s3_backend_is_hw_overlay(s3_ext_act_backend(eax));
}

static inline uint8_t s3_ext_has_max_override(uint32_t ebp) {
    return ((ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC && (ebp & S3_EXT_EBP_MAX_OVRD)) ? 1u : 0u;
}

static inline uint8_t s3_ext_is_single_buf(uint32_t ebp) {
    return ((ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC && (ebp & S3_EXT_EBP_SINGLE_BUF)) ? 1u : 0u;
}

static inline uint8_t s3_ext_is_vsync70(uint32_t ebp) {
    return ((ebp & 0xFFFF0000u) == S3_EXT_EBP_MAGIC && (ebp & S3_EXT_EBP_VSYNC70)) ? 1u : 0u;
}

static inline uint32_t s3_pack_cfg_ebx(uint8_t backend, uint8_t scalers,
                                       uint8_t mmx, uint8_t mmx2, uint8_t set_max) {
    return ((backend == BACKEND_CPU) ? 1u : 0u)
         | (((uint32_t)((scalers | SCALER_BIT_NN) & 0x1Fu)) << 1)
         | (mmx ? (1u << 6) : 0u)
         | (mmx2 ? (1u << 7) : 0u)
         | (set_max ? (1u << 8) : 0u)
         | (1u << 9)
         | (((uint32_t)(backend & 3u)) << 10)
         | S3_CFG_FLAG_EXT_BACKEND
         | (((uint32_t)(backend & 0x0Fu)) << 16);
}

static inline uint32_t s3_pack_cfg_vbe(uint32_t ebx, int8_t act_vbe) {
    if (act_vbe >= 0)
        ebx |= (1u << 12) | ((act_vbe != 0) ? (1u << 13) : 0u);
    return ebx;
}

static inline uint32_t s3_pack_cfg_vsync70(uint32_t ebx, int8_t act_vsync70) {
    if (act_vsync70 >= 0)
        ebx |= S3_CFG_FLAG_SET_VSYNC70 | ((act_vsync70 != 0) ? S3_CFG_FLAG_VSYNC70_ON : 0u);
    return ebx;
}

static inline uint8_t s3_unpack_cfg_backend(uint32_t ebx) {
    if (ebx & S3_CFG_FLAG_EXT_BACKEND)
        return (uint8_t)((ebx >> 16) & 0x0Fu);
    if (ebx & (1u << 9))
        return (uint8_t)((ebx >> 10) & 3u);
    return (ebx & 1u) ? BACKEND_CPU : BACKEND_SAVAGE_IX_S2;
}

/* SIMD configuration & hardware capability bits */
#define SIMD_CAP_MMX         0x01u
#define SIMD_CAP_MMX2        0x02u
#define SIMD_CAP_PAT         0x04u
#define SIMD_DEFAULT_CFG     (SIMD_CAP_MMX | SIMD_CAP_MMX2)

#define SIMD_LEVEL_SCALAR    0u
#define SIMD_LEVEL_MMX       1u
#define SIMD_LEVEL_MMX2      2u

static inline const char *s3_simd_level_name(uint8_t lvl) {
    if (lvl == SIMD_LEVEL_MMX2) return "MMX2";
    if (lvl == SIMD_LEVEL_MMX)  return "MMX";
    return "Scalar";
}

#define S3_MIN_MAXW          320u
#define S3_MAX_MAXW          2048u
#define S3_MIN_MAXH          200u
#define S3_MAX_MAXH          2048u

struct S3CmdActions {
    int8_t   act_enable;     /* -1 = unchanged, 0 = OFF, 1 = ON */
    int8_t   act_lb1610;     /* -1 = unchanged, 0 = NOLB1610, 1 = LB1610 */
    int8_t   set_backend;    /* -1 = unchanged, -2 = AUTO, 0 = S2, 1 = CPU, 2 = CT_HIQV */
    int8_t   act_vbe;        /* -1 = unchanged, 0 = NOVBE, 1 = VBE */
    int8_t   act_vsync70;    /* -1 = unchanged, 0 = NOVSYNC70, 1 = VSYNC70 */
    uint8_t  scaler_set_mask;
    uint8_t  scaler_clr_mask;
    uint8_t  simd_set_mask;
    uint8_t  simd_clr_mask;
    uint8_t  set_maxw;
    uint8_t  set_maxh;
    uint16_t maxw;
    uint16_t maxh;
    uint8_t  has_cli_status;
    uint8_t  has_cli_apply;
    uint8_t  has_cli_dbg;
    uint8_t  has_cli_help;
    uint8_t  has_any_cfg;
    uint8_t  has_any_token;
    uint8_t  error;
};

static inline char s3p_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static inline int s3p_tok_eq(const char *tok, uint16_t len, const char *lit) {
    uint16_t i = 0u;
    while (i < len && lit[i]) {
        if (s3p_upper(tok[i]) != lit[i])
            return 0;
        i++;
    }
    return i == len && lit[i] == '\0';
}

static inline int s3p_parse_kv_u16(const char *tok, uint16_t len, const char *key,
                                   uint16_t min_v, uint16_t max_v, uint16_t *out_v) {
    uint16_t i = 0u;
    while (key[i]) {
        if (i >= len || s3p_upper(tok[i]) != key[i])
            return 0;
        i++;
    }
    if (i >= len || (tok[i] != ':' && tok[i] != '='))
        return -1;
    i++;
    if (i >= len)
        return -1;
    uint32_t val = 0u;
    for (; i < len; i++) {
        char c = tok[i];
        if (c < '0' || c > '9')
            return -1;
        val = val * 10u + (uint32_t)(c - '0');
        if (val > 65535u)
            return -1;
    }
    if (val < min_v || val > max_v)
        return -1;
    *out_v = (uint16_t)val;
    return 1;
}

static inline void s3p_init_actions(struct S3CmdActions *act) {
    act->act_enable      = -1;
    act->act_lb1610      = -1;
    act->set_backend     = -1;
    act->act_vbe         = -1;
    act->act_vsync70     = -1;
    act->scaler_set_mask = 0u;
    act->scaler_clr_mask = 0u;
    act->simd_set_mask   = 0u;
    act->simd_clr_mask   = 0u;
    act->set_maxw        = 0u;
    act->set_maxh        = 0u;
    act->maxw            = 0u;
    act->maxh            = 0u;
    act->has_cli_status  = 0u;
    act->has_cli_apply   = 0u;
    act->has_cli_dbg     = 0u;
    act->has_cli_help    = 0u;
    act->has_any_cfg     = 0u;
    act->has_any_token   = 0u;
    act->error           = 0u;
}

static inline int s3p_parse_backend_val(const char *tok, uint16_t len, int8_t *out_backend) {
    if (s3p_tok_eq(tok, len, "AUTO")) {
        *out_backend = BACKEND_AUTO;
        return 1;
    }
    if (s3p_tok_eq(tok, len, "SAVAGE_IX_S2") || s3p_tok_eq(tok, len, "S2")) {
        *out_backend = (int8_t)BACKEND_SAVAGE_IX_S2;
        return 1;
    }
    if (s3p_tok_eq(tok, len, "CT_HIQV")) {
        *out_backend = (int8_t)BACKEND_CT_HIQV;
        return 1;
    }
    if (s3p_tok_eq(tok, len, "CPU")) {
        *out_backend = (int8_t)BACKEND_CPU;
        return 1;
    }
    return 0;
}

static inline void s3p_parse_cmdline(const char *cmd, uint16_t max_len, int is_jload,
                                     struct S3CmdActions *act) {
    s3p_init_actions(act);
    if (!cmd)
        return;

    uint16_t i = 0u;
    while (i < max_len && cmd[i] != '\0') {
        if (is_jload && (cmd[i] == '\r' || cmd[i] == '\n'))
            break;
        while (i < max_len && cmd[i] != '\0' && (uint8_t)cmd[i] <= ' ') {
            if (is_jload && (cmd[i] == '\r' || cmd[i] == '\n'))
                break;
            i++;
        }
        if (i >= max_len || cmd[i] == '\0' || (is_jload && (cmd[i] == '\r' || cmd[i] == '\n')))
            break;

        uint16_t start = i;
        while (i < max_len && cmd[i] != '\0' && (uint8_t)cmd[i] > ' ')
            i++;
        uint16_t len = (uint16_t)(i - start);
        const char *tok = &cmd[start];

        /* Strip one optional leading '/' (so /ON == ON, /MAXW:1400 == MAXW:1400, /? == ?) */
        if (len > 1u && tok[0] == '/') {
            tok++;
            len--;
        }
        act->has_any_token = 1u;

        if (s3p_tok_eq(tok, len, "ON")) {
            act->act_enable = 1;
        } else if (s3p_tok_eq(tok, len, "OFF")) {
            act->act_enable = 0;
        } else if (s3p_tok_eq(tok, len, "LB1610")) {
            act->act_lb1610 = 1;
        } else if (s3p_tok_eq(tok, len, "NOLB1610")) {
            act->act_lb1610 = 0;
        } else if (s3p_tok_eq(tok, len, "VBE")) {
            act->act_vbe = 1;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOVBE")) {
            act->act_vbe = 0;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "VSYNC70")) {
            act->act_vsync70 = 1;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOVSYNC70")) {
            act->act_vsync70 = 0;
            act->has_any_cfg = 1u;
        } else if (s3p_parse_backend_val(tok, len, &act->set_backend)) {
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "SCALE4X")) {
            act->scaler_set_mask |= SCALER_BIT_SCALE4X;
            act->scaler_clr_mask &= (uint8_t)~SCALER_BIT_SCALE4X;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOSCALE4X")) {
            act->scaler_set_mask &= (uint8_t)~SCALER_BIT_SCALE4X;
            act->scaler_clr_mask |= SCALER_BIT_SCALE4X;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "SCALE3X")) {
            act->scaler_set_mask |= SCALER_BIT_SCALE3X;
            act->scaler_clr_mask &= (uint8_t)~SCALER_BIT_SCALE3X;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOSCALE3X")) {
            act->scaler_set_mask &= (uint8_t)~SCALER_BIT_SCALE3X;
            act->scaler_clr_mask |= SCALER_BIT_SCALE3X;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "SCALE2X")) {
            act->scaler_set_mask |= SCALER_BIT_SCALE2X;
            act->scaler_clr_mask &= (uint8_t)~SCALER_BIT_SCALE2X;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOSCALE2X")) {
            act->scaler_set_mask &= (uint8_t)~SCALER_BIT_SCALE2X;
            act->scaler_clr_mask |= SCALER_BIT_SCALE2X;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "SCALENX")) {
            act->scaler_set_mask |= SCALER_BITS_SCALENX;
            act->scaler_clr_mask &= (uint8_t)~SCALER_BITS_SCALENX;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOSCALENX")) {
            act->scaler_set_mask &= (uint8_t)~SCALER_BITS_SCALENX;
            act->scaler_clr_mask |= SCALER_BITS_SCALENX;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "BILINEAR")) {
            act->scaler_set_mask |= SCALER_BIT_BILINEAR;
            act->scaler_clr_mask &= (uint8_t)~SCALER_BIT_BILINEAR;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOBILINEAR")) {
            act->scaler_set_mask &= (uint8_t)~SCALER_BIT_BILINEAR;
            act->scaler_clr_mask |= SCALER_BIT_BILINEAR;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "MMX")) {
            act->simd_set_mask |= SIMD_CAP_MMX;
            act->simd_clr_mask &= (uint8_t)~SIMD_CAP_MMX;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOMMX")) {
            act->simd_set_mask &= (uint8_t)~SIMD_CAP_MMX;
            act->simd_clr_mask |= SIMD_CAP_MMX;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "MMX2")) {
            act->simd_set_mask |= SIMD_CAP_MMX2;
            act->simd_clr_mask &= (uint8_t)~SIMD_CAP_MMX2;
            act->has_any_cfg = 1u;
        } else if (s3p_tok_eq(tok, len, "NOMMX2")) {
            act->simd_set_mask &= (uint8_t)~SIMD_CAP_MMX2;
            act->simd_clr_mask |= SIMD_CAP_MMX2;
            act->has_any_cfg = 1u;
        } else {
            uint16_t kv = 0u;
            int r = s3p_parse_kv_u16(tok, len, "MAXW", S3_MIN_MAXW, S3_MAX_MAXW, &kv);
            if (r == 1) {
                act->set_maxw = 1u;
                act->maxw = kv;
                act->has_any_cfg = 1u;
                continue;
            } else if (r < 0) {
                if (!is_jload) {
                    act->error = 1u;
                    return;
                }
                continue;
            }
            r = s3p_parse_kv_u16(tok, len, "MAXH", S3_MIN_MAXH, S3_MAX_MAXH, &kv);
            if (r == 1) {
                act->set_maxh = 1u;
                act->maxh = kv;
                act->has_any_cfg = 1u;
                continue;
            } else if (r < 0) {
                if (!is_jload) {
                    act->error = 1u;
                    return;
                }
                continue;
            }

            if (!is_jload) {
                if (s3p_tok_eq(tok, len, "STATUS")) {
                    act->has_cli_status = 1u;
                } else if (s3p_tok_eq(tok, len, "APPLY")) {
                    act->has_cli_apply = 1u;
                } else if (s3p_tok_eq(tok, len, "DBG")) {
                    act->has_cli_dbg = 1u;
                } else if (s3p_tok_eq(tok, len, "?") || s3p_tok_eq(tok, len, "-?") ||
                           s3p_tok_eq(tok, len, "H") || s3p_tok_eq(tok, len, "-H") ||
                           s3p_tok_eq(tok, len, "--HELP") || s3p_tok_eq(tok, len, "HELP")) {
                    act->has_cli_help = 1u;
                    return;
                } else {
                    act->error = 1u;
                    return;
                }
            }
        }
    }
}

#endif /* S3S2SCAL_CMD_PARSE_H */
