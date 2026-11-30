/*
 * S3FPEXP.COM - S3 Savage4 / Savage/MX / Savage/IX Flat Panel Expansion Utility
 *
 * Configures and inspects the Flat Panel Registers described in Section 4 of
 * S3 Savage4 Registers (RE046-B): SR3D, SR54..SR6F (plus SR30/SR31 status).
 * Operates directly via VGA I/O ports (0x3C4/0x3C5) and works in real mode or
 * V86 mode even when S3S2SCAL.DLL is not installed.
 */
#include "com16_rt.h"
#include "version.h"

static const char g_ver_ident[] __attribute__((used, section(".rodata.ver_ident"))) =
    "$VER: S3FPEXP.COM " S3_VER_STR;

/*
 * Minimal freestanding buffered output & token-parsing helpers:
 *   Output is buffered and flushed via DOS `INT 21h AH=40h` (handle 1 = stdout)
 *   rather than `AH=09h` (`$`-terminated strings) so literal `$` characters never
 *   truncate output and standard DOS redirection (`S3FPEXP DUMP > REGS.TXT`) works.
 */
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

static void out_nl(void) {
    out_str("\r\n");
}

static void out_hex2(uint8_t v) {
    static const char hex[] = "0123456789ABCDEF";
    out_ch(hex[(v >> 4) & 0x0Fu]);
    out_ch(hex[v & 0x0Fu]);
}

static void out_hex4(uint16_t v) {
    out_hex2((uint8_t)(v >> 8));
    out_hex2((uint8_t)(v & 0xFFu));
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

static char to_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static int tok_eq(const char *tok, uint16_t len, const char *lit) {
    uint16_t i = 0;
    while (i < len && lit[i]) {
        if (to_upper(tok[i]) != to_upper(lit[i]))
            return 0;
        i++;
    }
    return i == len && lit[i] == '\0';
}

static int tok_prefix(const char *tok, uint16_t len, const char *pfx, uint16_t *out_off) {
    uint16_t i = 0;
    while (pfx[i]) {
        if (i >= len || to_upper(tok[i]) != to_upper(pfx[i]))
            return 0;
        i++;
    }
    if (i >= len || (tok[i] != ':' && tok[i] != '='))
        return 0;
    *out_off = (uint16_t)(i + 1u);
    return 1;
}

static int parse_dec(const char *s, uint16_t len, uint32_t *out) {
    if (len == 0u)
        return 0;
    uint32_t v = 0u;
    for (uint16_t i = 0u; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return 0;
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    *out = v;
    return 1;
}

static int parse_hex(const char *s, uint16_t len, uint32_t *out) {
    if (len == 0u)
        return 0;
    if (len > 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        len -= 2u;
    }
    if (len == 0u || len > 4u)
        return 0;
    uint32_t v = 0u;
    for (uint16_t i = 0u; i < len; i++) {
        char c = to_upper(s[i]);
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    *out = v;
    return 1;
}

/* --- PCI Probing --- */

struct PciInfo {
    uint8_t  found_s3;
    uint8_t  is_savage4_fam;
    uint8_t  bus;
    uint8_t  dev;
    uint8_t  func;
    uint16_t vendor;
    uint16_t device;
};

static int pci_mech1_available(void) {
    uint32_t saved = inl(0x0CF8u);
    outl(0x0CF8u, 0x80000000u);
    int ok = (inl(0x0CF8u) == 0x80000000u);
    outl(0x0CF8u, saved);
    return ok;
}

static uint32_t pci_mech1_read32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off) {
    uint32_t addr = 0x80000000u
                  | ((uint32_t)bus << 16)
                  | ((uint32_t)dev << 11)
                  | ((uint32_t)func << 8)
                  | (off & 0xFCu);
    outl(0x0CF8u, addr);
    return inl(0x0CFCu);
}

static int is_savage4_device(uint16_t devid) {
    return (devid >= 0x8A20u && devid <= 0x8A2Fu)   /* Savage4 / Pro / GT */
        || (devid >= 0x8C10u && devid <= 0x8C13u)   /* Savage/MX, Savage/IX */
        || (devid >= 0x8C22u && devid <= 0x8C2Fu)   /* SuperSavage/MX, SuperSavage/IX */
        || (devid >= 0x8D00u && devid <= 0x8D0Fu);  /* ProSavage */
}

/*
 * Locate an S3 Savage4 / Savage/MX / Savage/IX / ProSavage display controller:
 *   Prefers Real-Mode PCI BIOS (`INT 1Ah AX=B101h/B10Ah`) so PCI config reads are
 *   serialized cleanly under V86 managers, falling back to direct Mechanism #1
 *   (`0xCF8`/`0xCFC`) when running on bare real-mode systems without PCI BIOS.
 */
static void probe_s3_pci(struct PciInfo *info) {
    info->found_s3 = 0u;
    info->is_savage4_fam = 0u;
    info->bus = 0u;
    info->dev = 0u;
    info->func = 0u;
    info->vendor = 0u;
    info->device = 0u;

    int use_bios = pci_bios_present();
    int use_mech1 = !use_bios && pci_mech1_available();
    if (!use_bios && !use_mech1)
        return;

    for (uint8_t bus = 0u; bus < 4u; bus++) {
        for (uint8_t dev = 0u; dev < 32u; dev++) {
            uint32_t id = 0xFFFFFFFFu;
            uint16_t bdf = (uint16_t)(((uint16_t)bus << 8) | ((uint16_t)dev << 3));
            if (use_bios) {
                if (!pci_bios_read32(bdf, 0x00u, &id))
                    continue;
            } else {
                id = pci_mech1_read32(bus, dev, 0u, 0x00u);
            }
            if ((id & 0xFFFFu) == 0x5333u) {
                uint16_t devid = (uint16_t)(id >> 16);
                info->found_s3 = 1u;
                info->bus = bus;
                info->dev = dev;
                info->func = 0u;
                info->vendor = 0x5333u;
                info->device = devid;
                info->is_savage4_fam = is_savage4_device(devid) ? 1u : 0u;
                if (info->is_savage4_fam)
                    return;
            }
        }
    }
}

/* --- VGA Sequencer Hardware Access --- */

static uint16_t vga_status_port(void) {
    return (inb(0x03CCu) & 0x01u) ? 0x03DAu : 0x03BAu;
}

static uint8_t seq_in8(uint8_t idx) {
    outb(0x03C4u, idx);
    return inb(0x03C5u);
}

static void seq_out8(uint8_t idx, uint8_t val) {
    outb(0x03C4u, idx);
    outb(0x03C5u, val);
}

static void seq_unlock(uint8_t *old_idx, uint8_t *old_sr08) {
    outb(0x03C3u, (uint8_t)(inb(0x03C3u) | 0x01u));
    *old_idx = inb(0x03C4u);
    *old_sr08 = seq_in8(0x08u);
    seq_out8(0x08u, 0x06u);
}

static void seq_restore(uint8_t old_idx, uint8_t old_sr08) {
    seq_out8(0x08u, old_sr08);
    outb(0x03C4u, old_idx);
}

struct FpRegs {
    uint8_t sr30;
    uint8_t sr31;
    uint8_t sr3d;
    uint8_t sr5x[28]; /* 0x54..0x6F */
};

static void read_fp_regs(struct FpRegs *r) {
    uint8_t old_idx, old_sr08;
    seq_unlock(&old_idx, &old_sr08);
    r->sr30 = seq_in8(0x30u);
    r->sr31 = seq_in8(0x31u);
    r->sr3d = seq_in8(0x3Du);
    for (uint8_t i = 0u; i < 28u; i++)
        r->sr5x[i] = seq_in8((uint8_t)(0x54u + i));
    seq_restore(old_idx, old_sr08);
}

/* --- Section 4 Register Bit Tables & Decoders --- */

static const char * const g_h_exp_names[4] = {
    "OFF", "1.25x", "RSV", "FULL"
};

static const char * const g_v_exp_names[4] = {
    "OFF", "480ln", "RSV", "FULL"
};

static const char * const g_h_factor_names[8] = {
    "panel<img",
    "1x..1.125x",
    "illegal",
    "1.125x..1.25x",
    "1.25x..1.5x",
    "illegal",
    "1.5x..2x",
    ">=2x"
};

static const char * const g_v_factor_names[16] = {
    "None (img>=panel)",
    "None (centered)",
    "16ln->19ln text",
    "Dbl every 5th",
    "Dbl every 4th",
    "Dbl every 3rd",
    "14ln->19ln text",
    "Dbl every 2nd",
    "Dbl every line",
    "2x,3x repeat",
    "2,2,3,2,3 repeat",
    "2x,3x,3x repeat",
    "2,2,2,3 repeat",
    "8ln->19ln (CR9_7)",
    "Triple every",
    "Quadruple every"
};

static uint16_t decode_panel_w(const struct FpRegs *r) {
    uint16_t sr61 = r->sr5x[0x61u - 0x54u];
    uint16_t sr66 = r->sr5x[0x66u - 0x54u];
    uint16_t ch = sr61 | ((sr66 & 0x02u) << 7);
    return (uint16_t)((ch + 1u) * 8u);
}

static uint16_t decode_panel_h(const struct FpRegs *r) {
    uint16_t sr69 = r->sr5x[0x69u - 0x54u];
    uint16_t sr6e = r->sr5x[0x6Eu - 0x54u];
    uint16_t ln = sr69 | ((sr6e & 0x70u) << 4);
    return (uint16_t)(ln + 1u);
}

static void print_bit_flag(const char *name, uint8_t val, uint8_t bit) {
    out_str(name);
    out_ch('=');
    out_ch((val & (1u << bit)) ? '1' : '0');
}

static void print_status(const struct FpRegs *r, const struct PciInfo *pci,
                         int s3_loaded, uint32_t s3_flags, int full_dump) {
    uint8_t sr54 = r->sr5x[0x00];
    uint8_t sr55 = r->sr5x[0x01];
    uint8_t sr56 = r->sr5x[0x02];
    uint8_t sr57 = r->sr5x[0x03];
    uint8_t sr58 = r->sr5x[0x04];
    uint8_t sr59 = r->sr5x[0x05];
    uint8_t sr5a = r->sr5x[0x06];
    uint8_t sr5b = r->sr5x[0x07];
    uint8_t sr5c = r->sr5x[0x08];
    uint8_t sr5d = r->sr5x[0x09];
    uint8_t sr5e = r->sr5x[0x0A];
    uint8_t sr5f = r->sr5x[0x0B];

    out_str("S3FPEXP v" S3_VER_STR " - S3 Savage Flat Panel Expansion (RE046-B Sec.4)");
    out_nl();

    out_str("PCI: ");
    if (pci->found_s3) {
        out_hex4(pci->vendor);
        out_ch(':');
        out_hex4(pci->device);
        out_str(" at ");
        out_hex2(pci->bus);
        out_ch(':');
        out_hex2(pci->dev);
        out_ch('.');
        out_u32(pci->func);
    } else {
        out_str("none (forced)");
    }
    out_str(" | EFP(SR31_4)=");
    out_str((r->sr31 & 0x10u) ? "ON" : "OFF");
    out_str(" | PL=");
    out_str((r->sr30 & 0x10u) ? "12b" : "24b");
    out_str(" PD=");
    out_ch((r->sr30 & 0x04u) ? '1' : '0');
    out_nl();

    out_str("Panel Size (SR61/69): ");
    out_u32(decode_panel_w(r));
    out_ch('x');
    out_u32(decode_panel_h(r));
    out_str(" | S3S2SCAL: ");
    if (!s3_loaded)
        out_str("not loaded");
    else
        out_str((s3_flags & 1u) ? "ON (suspended)" : "OFF");
    out_nl();

    out_str("SR54=0x"); out_hex2(sr54);
    out_str(" H: Text="); out_str(g_h_exp_names[sr54 & 3u]);
    out_str(" Graph="); out_str(g_h_exp_names[(sr54 >> 2) & 3u]);
    out_str(" HCE="); out_str((sr54 & 0x10u) ? "ON" : "OFF");
    out_nl();

    out_str("SR55=0x"); out_hex2(sr55); out_str(" H-Modes: ");
    print_bit_flag("40C", sr55, 0u); out_ch(' ');
    print_bit_flag("80C", sr55, 1u); out_ch(' ');
    print_bit_flag("640C", sr55, 2u); out_ch(' ');
    print_bit_flag("800C", sr55, 3u); out_ch(' ');
    print_bit_flag("1024C", sr55, 4u); out_ch(' ');
    print_bit_flag("ATHE", sr55, 7u);
    out_nl();

    out_str("SR56=0x"); out_hex2(sr56);
    out_str(" V: Text="); out_str(g_v_exp_names[sr56 & 3u]);
    out_str(" Graph="); out_str(g_v_exp_names[(sr56 >> 2) & 3u]);
    out_str(" VCE="); out_str((sr56 & 0x10u) ? "ON" : "OFF");
    out_nl();

    out_str("SR57=0x"); out_hex2(sr57); out_str(" V-Modes: ");
    print_bit_flag("350T", sr57, 0u); out_ch(' ');
    print_bit_flag("200T", sr57, 1u); out_ch(' ');
    print_bit_flag("350G", sr57, 2u); out_ch(' ');
    print_bit_flag("200G", sr57, 3u); out_ch(' ');
    print_bit_flag("480G", sr57, 4u); out_ch(' ');
    print_bit_flag("600G", sr57, 5u); out_ch(' ');
    print_bit_flag("768G", sr57, 6u); out_ch(' ');
    print_bit_flag("ATVE", sr57, 7u);
    out_nl();

    uint16_t hb = (uint16_t)sr58 | (((uint16_t)sr59 & 0x01u) << 8);
    uint8_t  hf = (uint8_t)((sr59 >> 4) & 0x07u);
    out_str("SR58/59: HBorder="); out_u32(hb);
    out_str(" HFactor="); out_u32(hf);
    out_str(" ("); out_str(g_h_factor_names[hf]); out_ch(')');
    out_nl();

    uint16_t vb = (uint16_t)sr5a | (((uint16_t)sr5b & 0x01u) << 8);
    uint8_t  vf = (uint8_t)((sr5b >> 4) & 0x0Fu);
    out_str("SR5A/5B: VBorder="); out_u32(vb);
    out_str(" VED="); out_ch((sr5b & 0x02u) ? '1' : '0');
    out_str(" VCD="); out_ch((sr5b & 0x04u) ? '1' : '0');
    out_str(" LRI="); out_ch((sr5b & 0x08u) ? '1' : '0');
    out_str(" VFactor="); out_u32(vf);
    out_str(" ("); out_str(g_v_factor_names[vf]); out_ch(')');
    out_nl();

    out_str("SR3D=0x"); out_hex2(r->sr3d);
    out_str(" ClkDly="); out_u32((r->sr3d >> 2) & 3u);
    out_str(" HWC="); out_ch((r->sr3d & 0x10u) ? '1' : '0');
    out_str(" PDD="); out_ch((r->sr3d & 0x40u) ? '1' : '0');
    out_str(" PCD="); out_ch((r->sr3d & 0x80u) ? '1' : '0');
    out_nl();

    out_str("SR5C=0x"); out_hex2(sr5c);
    out_str(" FPDEC="); out_u32(sr5c & 0x0Fu);
    out_str(" | SR5D=0x"); out_hex2(sr5d);
    out_str(" FP/CRTSC="); out_u32(sr5d & 0x0Fu);
    out_str(" | SR5E="); out_hex2(sr5e);
    out_str(" SR5F="); out_hex2(sr5f);
    out_nl();

    if (!full_dump)
        return;

    out_str("Raw Section 4 Registers (plus SR30/SR31):");
    out_nl();
    out_str("  SR30="); out_hex2(r->sr30);
    out_str(" SR31="); out_hex2(r->sr31);
    out_str(" SR3D="); out_hex2(r->sr3d);
    out_nl();
    for (uint8_t base = 0u; base < 28u; base += 8u) {
        out_str("  ");
        uint8_t end = (uint8_t)(base + 8u);
        if (end > 28u) end = 28u;
        for (uint8_t i = base; i < end; i++) {
            out_str("SR");
            out_hex2((uint8_t)(0x54u + i));
            out_ch('=');
            out_hex2(r->sr5x[i]);
            if ((uint8_t)(i + 1u) < end)
                out_ch(' ');
        }
        out_nl();
    }

    uint16_t sr60 = r->sr5x[0x60u - 0x54u];
    uint16_t sr62 = r->sr5x[0x62u - 0x54u];
    uint16_t sr63 = r->sr5x[0x63u - 0x54u];
    uint16_t sr64 = r->sr5x[0x64u - 0x54u];
    uint16_t sr65 = r->sr5x[0x65u - 0x54u];
    uint16_t sr66 = r->sr5x[0x66u - 0x54u];
    uint16_t sr68 = r->sr5x[0x68u - 0x54u];
    uint16_t sr6a = r->sr5x[0x6Au - 0x54u];
    uint16_t sr6b = r->sr5x[0x6Bu - 0x54u];
    uint16_t sr6c = r->sr5x[0x6Cu - 0x54u];
    uint16_t sr6d = r->sr5x[0x6Du - 0x54u];
    uint16_t sr6e = r->sr5x[0x6Eu - 0x54u];
    uint16_t sr6f = r->sr5x[0x6Fu - 0x54u];

    uint16_t htot_ch = (sr60 | ((sr66 & 0x01u) << 8)) + 5u;
    uint16_t hbs_ch  =  sr62 | ((sr66 & 0x04u) << 6);
    uint16_t hbe_lo  = (sr63 & 0x1Fu) | ((sr65 & 0x80u) >> 2);
    uint16_t hss_ch  =  sr64 | ((sr66 & 0x10u) << 4);
    uint16_t hse_lo  =  sr65 & 0x1Fu;

    uint16_t vtot    = (sr68 | ((sr6e & 0x07u) << 8)) + 2u;
    uint16_t vbs     =  sr6a | ((sr6f & 0x07u) << 8);
    uint16_t vss     = (sr6c | ((sr6f & 0x70u) << 4)) + 1u;

    out_str("Decoded Panel Timings (SR60..SR6F):");
    out_nl();
    out_str("  H(ch*8): Size="); out_u32(decode_panel_w(r));
    out_str("px Tot="); out_u32(htot_ch * 8u);
    out_str("px BStart="); out_u32(hbs_ch);
    out_str("ch BEndLo="); out_u32(hbe_lo);
    out_str(" (>64="); out_ch((sr66 & 0x08u) ? '1' : '0');
    out_str(") SStart="); out_u32(hss_ch);
    out_str("ch SEndLo="); out_u32(hse_lo);
    out_str(" (>32="); out_ch((sr66 & 0x20u) ? '1' : '0');
    out_ch(')');
    out_nl();

    out_str("  V(scan): Size="); out_u32(decode_panel_h(r));
    out_str("ln Tot="); out_u32(vtot);
    out_str("ln BStart="); out_u32(vbs);
    out_str(" BEndLo="); out_u32(sr6b);
    out_str(" SStart="); out_u32(vss);
    out_str(" SEndLo="); out_u32(sr6d & 0x0Fu);
    out_nl();
}

static void print_usage(void) {
    out_str(
        "S3FPEXP v" S3_VER_STR " - S3 Savage Flat Panel Expansion Utility (RE046-B Sec.4)\r\n"
        "Usage: S3FPEXP [cmd ...] [/F] [/?]\r\n"
        "Query:   STATUS (default) | DUMP (all Sec.4 hex regs + panel timings)\r\n"
        "Presets: ON | OFF (centered, BIOS default) | CENTER | NOCENTER | ALT | NOALT\r\n"
        "Horiz:   HT:OFF|125|FULL   HG:OFF|125|FULL   HEXP:OFF|125|FULL   HCE|NOHCE\r\n"
        "         40C|NO40C  80C|NO80C  640C|NO640C  800C|NO800C  1024C|NO1024C  ATHE|NOATHE\r\n"
        "Vert:    VT:OFF|480|FULL   VG:OFF|480|FULL   VEXP:OFF|480|FULL   VCE|NOVCE\r\n"
        "         350T|NO350T 200T|NO200T 350G|NO350G 200G|NO200G 480G..768G     ATVE|NOATVE\r\n"
        "Output:  HWC|NOHWC  CLKDLY:0..3  PDD:0|1  PCD:0|1  FPDEC:0..15  FPCRTSC:0..15\r\n"
        "Raw:     SR<hh>=<vv> (e.g. SR54=1F; Sec.4 writable: 3D, 54..57, 5B..6F)\r\n"
        "Test:    TEST[:03|50|12|13] (apply + draw test pattern, default 12h 640x480)\r\n"
        "Flags:   /F (force without S3 PCI / allow any SR write)   /? (this help)\r\n"
        "Examples:\r\n"
        "  S3FPEXP                  Show current flat panel expansion status\r\n"
        "  S3FPEXP ON               Enable full H/V expansion + centering (all modes)\r\n"
        "  S3FPEXP ON ALT TEST:12   Enable expansion + ATHE/ATVE and preview 640x480\r\n"
        "  S3FPEXP OFF              Disable expansion (centered, BIOS default)\r\n"
    );
}

/* --- Staged Register Editing --- */

struct EditPlan {
    uint8_t  reg_val[256];
    uint8_t  reg_dirty[256];
    uint8_t  any_write;
    uint8_t  want_dump;
    uint8_t  want_test;
    uint8_t  test_mode;
    uint8_t  force;
};

static void plan_set_reg(struct EditPlan *p, uint8_t idx, uint8_t val) {
    p->reg_val[idx] = val;
    p->reg_dirty[idx] = 1u;
    p->any_write = 1u;
}

static void plan_mask_reg(struct EditPlan *p, uint8_t idx, uint8_t clr_mask, uint8_t set_bits) {
    uint8_t v = (uint8_t)((p->reg_val[idx] & (uint8_t)~clr_mask) | set_bits);
    plan_set_reg(p, idx, v);
}

static int parse_h_level(const char *s, uint16_t len, uint8_t *out_bits) {
    if (tok_eq(s, len, "OFF")) { *out_bits = 0u; return 1; }
    if (tok_eq(s, len, "125")) { *out_bits = 1u; return 1; }
    if (tok_eq(s, len, "FULL")) { *out_bits = 3u; return 1; }
    return 0;
}

static int parse_v_level(const char *s, uint16_t len, uint8_t *out_bits) {
    if (tok_eq(s, len, "OFF")) { *out_bits = 0u; return 1; }
    if (tok_eq(s, len, "480")) { *out_bits = 1u; return 1; }
    if (tok_eq(s, len, "FULL")) { *out_bits = 3u; return 1; }
    return 0;
}

struct BitCmd {
    const char *on_name;
    const char *off_name;
    uint8_t reg;
    uint8_t bit;
};

static const struct BitCmd g_bit_cmds[] = {
    { "HCE",     "NOHCE",     0x54u, 4u },
    { "40C",     "NO40C",     0x55u, 0u },
    { "80C",     "NO80C",     0x55u, 1u },
    { "640C",    "NO640C",    0x55u, 2u },
    { "800C",    "NO800C",    0x55u, 3u },
    { "1024C",   "NO1024C",   0x55u, 4u },
    { "ATHE",    "NOATHE",    0x55u, 7u },
    { "VCE",     "NOVCE",     0x56u, 4u },
    { "350T",    "NO350T",    0x57u, 0u },
    { "200T",    "NO200T",    0x57u, 1u },
    { "350G",    "NO350G",    0x57u, 2u },
    { "200G",    "NO200G",    0x57u, 3u },
    { "480G",    "NO480G",    0x57u, 4u },
    { "600G",    "NO600G",    0x57u, 5u },
    { "768G",    "NO768G",    0x57u, 6u },
    { "ATVE",    "NOATVE",    0x57u, 7u },
    { "HWC",     "NOHWC",     0x3Du, 4u }
};

static int is_sec4_writable(uint8_t idx) {
    if (idx == 0x3Du)
        return 1;
    if (idx >= 0x54u && idx <= 0x57u)
        return 1;
    if (idx >= 0x5Bu && idx <= 0x6Fu)
        return 1;
    return 0;
}

/*
 * Commit staged Section 4 Sequencer edits (`SR3D`, `SR54..SR6F`) during vertical
 * blanking (`wait_vblank`) after unlocking extended sequencer registers (`SR08=0x06`),
 * preventing mid-frame LCD timing glitches on live panels, then re-lock `SR08`.
 */
static void apply_plan(const struct EditPlan *p) {
    wait_vblank(vga_status_port());
    uint8_t old_idx, old_sr08;
    seq_unlock(&old_idx, &old_sr08);
    for (uint16_t i = 0u; i < 256u; i++) {
        if (p->reg_dirty[i])
            seq_out8((uint8_t)i, p->reg_val[i]);
    }
    if (!p->reg_dirty[0x08u])
        seq_out8(0x08u, old_sr08);
    outb(0x03C4u, old_idx);
}

/* --- Visual Pattern Preview (TEST[:03|50|12|13]) --- */

static void draw_str_tty(uint8_t row, uint8_t col, const char *s, uint8_t color) {
    int10_set_cursor_pos(row, col);
    while (*s)
        int10_teletype((uint8_t)*s++, color);
}

static void draw_hex2_tty(uint8_t v, uint8_t color) {
    static const char hex[] = "0123456789ABCDEF";
    int10_teletype((uint8_t)hex[(v >> 4) & 0x0Fu], color);
    int10_teletype((uint8_t)hex[v & 0x0Fu], color);
}

static void draw_u32_tty(uint32_t v, uint8_t color) {
    char tmp[12];
    int n = 0;
    if (v == 0u) {
        int10_teletype('0', color);
        return;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0)
        int10_teletype((uint8_t)tmp[--n], color);
}

static void draw_test_overlay_text(uint8_t mode, const struct FpRegs *r, uint8_t color) {
    uint8_t sr54 = r->sr5x[0];
    uint8_t sr55 = r->sr5x[1];
    uint8_t sr56 = r->sr5x[2];
    uint8_t sr57 = r->sr5x[3];
    uint8_t sr59 = r->sr5x[5];
    uint8_t sr5b = r->sr5x[7];
    uint16_t hb = (uint16_t)r->sr5x[4] | (((uint16_t)sr59 & 0x01u) << 8);
    uint16_t vb = (uint16_t)r->sr5x[6] | (((uint16_t)sr5b & 0x01u) << 8);

    draw_str_tty(2u, 3u, "S3FPEXP TEST MODE ", color);
    draw_hex2_tty(mode, color);
    int10_teletype('h', color);

    draw_str_tty(3u, 3u, "Panel: ", color);
    draw_u32_tty(decode_panel_w(r), color);
    int10_teletype('x', color);
    draw_u32_tty(decode_panel_h(r), color);
    draw_str_tty(4u, 3u, "SR54=", color); draw_hex2_tty(sr54, color);
    int10_teletype(' ', color);
    int10_teletype('5', color); int10_teletype('5', color); int10_teletype('=', color);
    draw_hex2_tty(sr55, color);
    int10_teletype(' ', color);
    int10_teletype('5', color); int10_teletype('6', color); int10_teletype('=', color);
    draw_hex2_tty(sr56, color);
    int10_teletype(' ', color);
    int10_teletype('5', color); int10_teletype('7', color); int10_teletype('=', color);
    draw_hex2_tty(sr57, color);

    draw_str_tty(5u, 3u, "HB=", color); draw_u32_tty(hb, color);
    int10_teletype(' ', color);
    int10_teletype('H', color); int10_teletype('F', color); int10_teletype('=', color);
    draw_u32_tty((sr59 >> 4) & 7u, color);
    int10_teletype(' ', color);
    int10_teletype('V', color); int10_teletype('B', color); int10_teletype('=', color);
    draw_u32_tty(vb, color);
    int10_teletype(' ', color);
    int10_teletype('V', color); int10_teletype('F', color); int10_teletype('=', color);
    draw_u32_tty((sr5b >> 4) & 15u, color);

    draw_str_tty(7u, 3u, "Press any key to exit...", color);
}

static void mode12_set_gc_sr(uint8_t sr02, uint8_t gc00, uint8_t gc01, uint8_t gc08) {
    outb(0x03C4u, 0x02u); outb(0x03C5u, sr02);
    outb(0x03CEu, 0x00u); outb(0x03CFu, gc00);
    outb(0x03CEu, 0x01u); outb(0x03CFu, gc01);
    outb(0x03CEu, 0x08u); outb(0x03CFu, gc08);
}

static void draw_test_mode12(const struct FpRegs *r) {
    /* Clear background to dark blue (1) */
    mode12_set_gc_sr(0x0Fu, 0x01u, 0x0Fu, 0xFFu);
    far_memset(0xA000u, 0u, 0xFFu, 80u * 480u);

    /* Top/bottom 2px white borders */
    mode12_set_gc_sr(0x0Fu, 0x0Fu, 0x0Fu, 0xFFu);
    far_memset(0xA000u, 0u, 0xFFu, 80u * 2u);
    far_memset(0xA000u, (uint16_t)(478u * 80u), 0xFFu, 80u * 2u);

    /* Left & right 1px white borders */
    mode12_set_gc_sr(0x0Fu, 0x0Fu, 0x0Fu, 0x80u);
    for (uint16_t y = 0u; y < 480u; y++) {
        uint16_t off = (uint16_t)(y * 80u);
        (void)far_peek8(0xA000u, off);
        far_poke8(0xA000u, off, 0xFFu);
    }
    mode12_set_gc_sr(0x0Fu, 0x0Fu, 0x0Fu, 0x01u);
    for (uint16_t y = 0u; y < 480u; y++) {
        uint16_t off = (uint16_t)(y * 80u + 79u);
        (void)far_peek8(0xA000u, off);
        far_poke8(0xA000u, off, 0xFFu);
    }

    /* 16-color vertical bars across bottom band (y = 320..440) */
    for (uint8_t c = 0u; c < 16u; c++) {
        mode12_set_gc_sr(0x0Fu, c, 0x0Fu, 0xFFu);
        uint16_t x_byte = (uint16_t)(8u + (uint16_t)c * 4u);
        for (uint16_t y = 320u; y < 440u; y++)
            far_memset(0xA000u, (uint16_t)(y * 80u + x_byte), 0xFFu, 4u);
    }

    /* Diagonal yellow crosshairs */
    mode12_set_gc_sr(0x0Fu, 0x0Eu, 0x0Fu, 0x00u);
    for (uint16_t y = 180u; y < 300u; y++) {
        uint16_t x1 = (uint16_t)(160u + ((y - 180u) * 320u) / 120u);
        uint16_t x2 = (uint16_t)(479u - ((y - 180u) * 320u) / 120u);
        outb(0x03CEu, 0x08u);
        outb(0x03CFu, (uint8_t)(0x80u >> (x1 & 7u)));
        (void)far_peek8(0xA000u, (uint16_t)(y * 80u + (x1 >> 3)));
        far_poke8(0xA000u, (uint16_t)(y * 80u + (x1 >> 3)), 0xFFu);
        outb(0x03CFu, (uint8_t)(0x80u >> (x2 & 7u)));
        (void)far_peek8(0xA000u, (uint16_t)(y * 80u + (x2 >> 3)));
        far_poke8(0xA000u, (uint16_t)(y * 80u + (x2 >> 3)), 0xFFu);
    }

    /* Restore default GC state before BIOS teletype text */
    mode12_set_gc_sr(0x0Fu, 0x00u, 0x00u, 0xFFu);
    draw_test_overlay_text(0x12u, r, 0x0Fu);
}

static void draw_test_mode13(const struct FpRegs *r) {
    /* Clear background to dark blue (1) */
    far_memset(0xA000u, 0u, 1u, 320u * 200u);

    /* Outer 1px white border (15) & inner 1px cyan border (11) */
    far_memset(0xA000u, 0u, 15u, 320u);
    far_memset(0xA000u, 199u * 320u, 15u, 320u);
    far_memset(0xA000u, 1u * 320u + 1u, 11u, 318u);
    far_memset(0xA000u, 198u * 320u + 1u, 11u, 318u);
    for (uint16_t y = 0u; y < 200u; y++) {
        far_poke8(0xA000u, (uint16_t)(y * 320u), 15u);
        far_poke8(0xA000u, (uint16_t)(y * 320u + 319u), 15u);
        if (y >= 1u && y <= 198u) {
            far_poke8(0xA000u, (uint16_t)(y * 320u + 1u), 11u);
            far_poke8(0xA000u, (uint16_t)(y * 320u + 318u), 11u);
        }
    }

    /* 16-color + grayscale bars (y = 136..184) */
    for (uint16_t y = 136u; y < 160u; y++) {
        for (uint16_t x = 16u; x < 304u; x++) {
            uint8_t c = (uint8_t)((x - 16u) / 18u);
            far_poke8(0xA000u, (uint16_t)(y * 320u + x), c);
        }
    }
    for (uint16_t y = 160u; y < 184u; y++) {
        for (uint16_t x = 16u; x < 304u; x++) {
            uint8_t c = (uint8_t)(16u + ((x - 16u) / 18u));
            far_poke8(0xA000u, (uint16_t)(y * 320u + x), c);
        }
    }

    draw_test_overlay_text(0x13u, r, 0x0Fu);
}

static void draw_test_text(uint8_t mode_tag, uint8_t rows, const struct FpRegs *r) {
    uint16_t cells = (uint16_t)rows * 80u;
    far_memset16(0xB800u, 0u, 0x1F20u, cells);

    /* Box border */
    far_poke16(0xB800u, 0u, 0x1EC9u);
    far_poke16(0xB800u, 79u * 2u, 0x1EBBu);
    far_poke16(0xB800u, (uint16_t)(((rows - 1u) * 80u) * 2u), 0x1EC8u);
    far_poke16(0xB800u, (uint16_t)(((rows - 1u) * 80u + 79u) * 2u), 0x1EBCu);
    for (uint16_t c = 1u; c < 79u; c++) {
        far_poke16(0xB800u, (uint16_t)(c * 2u), 0x1ECDu);
        far_poke16(0xB800u, (uint16_t)(((rows - 1u) * 80u + c) * 2u), 0x1ECDu);
    }
    for (uint16_t row = 1u; row < (uint16_t)(rows - 1u); row++) {
        far_poke16(0xB800u, (uint16_t)(row * 80u * 2u), 0x1EBAu);
        far_poke16(0xB800u, (uint16_t)((row * 80u + 79u) * 2u), 0x1EBAu);
    }

    /* 80-column ruler on row 10 */
    for (uint16_t c = 1u; c < 79u; c++) {
        uint8_t ch = (uint8_t)('0' + (c % 10u));
        far_poke16(0xB800u, (uint16_t)((10u * 80u + c) * 2u), (uint16_t)(0x1B00u | ch));
    }

    /* 16-color attribute swatches on row 12 */
    for (uint16_t c = 0u; c < 16u; c++) {
        uint16_t attr = (uint16_t)((c << 12) | 0x0F00u);
        for (uint16_t k = 0u; k < 4u; k++)
            far_poke16(0xB800u, (uint16_t)((12u * 80u + 4u + c * 4u + k) * 2u), (uint16_t)(attr | ' '));
    }

    draw_test_overlay_text(mode_tag, r, 0x0Fu);
}

static void run_test_preview(const struct EditPlan *p) {
    if (p->test_mode == 0x50u) {
        int10_set_mode(0x03u);
        int10_set_8x8_font();
    } else {
        int10_set_mode(p->test_mode);
    }

    if (p->any_write)
        apply_plan(p);

    struct FpRegs cur;
    read_fp_regs(&cur);

    if (p->test_mode == 0x12u)
        draw_test_mode12(&cur);
    else if (p->test_mode == 0x13u)
        draw_test_mode13(&cur);
    else if (p->test_mode == 0x50u)
        draw_test_text(0x50u, 50u, &cur);
    else
        draw_test_text(0x03u, 25u, &cur);

    (void)getch_bios();
    int10_set_mode(0x03u);
    if (p->any_write)
        apply_plan(p);
}

/* --- Command Line Parsing & Entry --- */

static int parse_cmdline(struct EditPlan *p) {
    uint8_t cmd_len = g_psp_cmd[0];
    if (cmd_len > 127u)
        cmd_len = 127u;
    const char *cmd = (const char *)&g_psp_cmd[1];

    uint16_t i = 0u;
    while (i < cmd_len) {
        while (i < cmd_len && (cmd[i] == ' ' || cmd[i] == '\t' || cmd[i] == '\r' || cmd[i] == '\n'))
            i++;
        if (i >= cmd_len)
            break;

        uint16_t start = i;
        while (i < cmd_len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r' && cmd[i] != '\n')
            i++;
        uint16_t len = (uint16_t)(i - start);
        const char *tok = &cmd[start];
        uint16_t voff = 0u;

        if (tok_eq(tok, len, "/F") || tok_eq(tok, len, "-F")) {
            p->force = 1u;
            continue;
        }
        if (tok_eq(tok, len, "STATUS"))
            continue;
        if (tok_eq(tok, len, "DUMP")) {
            p->want_dump = 1u;
            continue;
        }

        if (tok_eq(tok, len, "ON")) {
            plan_mask_reg(p, 0x54u, 0x1Fu, 0x1Fu);
            plan_mask_reg(p, 0x55u, 0x9Fu, 0x1Fu);
            plan_mask_reg(p, 0x56u, 0x1Fu, 0x1Fu);
            plan_set_reg(p, 0x57u, 0x7Fu);
            continue;
        }
        if (tok_eq(tok, len, "OFF")) {
            plan_mask_reg(p, 0x54u, 0x1Fu, 0x10u);
            plan_mask_reg(p, 0x55u, 0x9Fu, 0x1Fu);
            plan_mask_reg(p, 0x56u, 0x1Fu, 0x10u);
            plan_set_reg(p, 0x57u, 0x7Fu);
            continue;
        }
        if (tok_eq(tok, len, "CENTER")) {
            plan_mask_reg(p, 0x54u, 0x1Fu, 0x10u);
            plan_mask_reg(p, 0x56u, 0x1Fu, 0x10u);
            continue;
        }
        if (tok_eq(tok, len, "NOCENTER")) {
            plan_mask_reg(p, 0x54u, 0x10u, 0x00u);
            plan_mask_reg(p, 0x56u, 0x10u, 0x00u);
            continue;
        }
        if (tok_eq(tok, len, "ALT")) {
            plan_mask_reg(p, 0x55u, 0x80u, 0x80u);
            plan_mask_reg(p, 0x57u, 0x80u, 0x80u);
            continue;
        }
        if (tok_eq(tok, len, "NOALT")) {
            plan_mask_reg(p, 0x55u, 0x80u, 0x00u);
            plan_mask_reg(p, 0x57u, 0x80u, 0x00u);
            continue;
        }

        if (tok_prefix(tok, len, "HT", &voff)) {
            uint8_t lv = 0u;
            if (!parse_h_level(tok + voff, (uint16_t)(len - voff), &lv)) goto bad_tok;
            plan_mask_reg(p, 0x54u, 0x03u, lv);
            continue;
        }
        if (tok_prefix(tok, len, "HG", &voff)) {
            uint8_t lv = 0u;
            if (!parse_h_level(tok + voff, (uint16_t)(len - voff), &lv)) goto bad_tok;
            plan_mask_reg(p, 0x54u, 0x0Cu, (uint8_t)(lv << 2));
            continue;
        }
        if (tok_prefix(tok, len, "HEXP", &voff)) {
            uint8_t lv = 0u;
            if (!parse_h_level(tok + voff, (uint16_t)(len - voff), &lv)) goto bad_tok;
            plan_mask_reg(p, 0x54u, 0x0Fu, (uint8_t)(lv | (lv << 2)));
            continue;
        }
        if (tok_prefix(tok, len, "VT", &voff)) {
            uint8_t lv = 0u;
            if (!parse_v_level(tok + voff, (uint16_t)(len - voff), &lv)) goto bad_tok;
            plan_mask_reg(p, 0x56u, 0x03u, lv);
            continue;
        }
        if (tok_prefix(tok, len, "VG", &voff)) {
            uint8_t lv = 0u;
            if (!parse_v_level(tok + voff, (uint16_t)(len - voff), &lv)) goto bad_tok;
            plan_mask_reg(p, 0x56u, 0x0Cu, (uint8_t)(lv << 2));
            continue;
        }
        if (tok_prefix(tok, len, "VEXP", &voff)) {
            uint8_t lv = 0u;
            if (!parse_v_level(tok + voff, (uint16_t)(len - voff), &lv)) goto bad_tok;
            plan_mask_reg(p, 0x56u, 0x0Fu, (uint8_t)(lv | (lv << 2)));
            continue;
        }
        if (tok_prefix(tok, len, "CLKDLY", &voff)) {
            uint32_t d = 0u;
            if (!parse_dec(tok + voff, (uint16_t)(len - voff), &d) || d > 3u) goto bad_tok;
            plan_mask_reg(p, 0x3Du, 0x0Cu, (uint8_t)(d << 2));
            continue;
        }
        if (tok_prefix(tok, len, "PDD", &voff)) {
            uint32_t d = 0u;
            if (!parse_dec(tok + voff, (uint16_t)(len - voff), &d) || d > 1u) goto bad_tok;
            plan_mask_reg(p, 0x3Du, 0x40u, (uint8_t)(d << 6));
            continue;
        }
        if (tok_prefix(tok, len, "PCD", &voff)) {
            uint32_t d = 0u;
            if (!parse_dec(tok + voff, (uint16_t)(len - voff), &d) || d > 1u) goto bad_tok;
            plan_mask_reg(p, 0x3Du, 0x80u, (uint8_t)(d << 7));
            continue;
        }
        if (tok_prefix(tok, len, "FPDEC", &voff)) {
            uint32_t d = 0u;
            if (!parse_dec(tok + voff, (uint16_t)(len - voff), &d) || d > 15u) goto bad_tok;
            plan_mask_reg(p, 0x5Cu, 0x0Fu, (uint8_t)d);
            continue;
        }
        if (tok_prefix(tok, len, "FPCRTSC", &voff)) {
            uint32_t d = 0u;
            if (!parse_dec(tok + voff, (uint16_t)(len - voff), &d) || d > 15u) goto bad_tok;
            plan_mask_reg(p, 0x5Du, 0x0Fu, (uint8_t)d);
            continue;
        }

        if (tok_eq(tok, len, "TEST")) {
            p->want_test = 1u;
            p->test_mode = 0x12u;
            continue;
        }
        if (tok_prefix(tok, len, "TEST", &voff)) {
            const char *m = tok + voff;
            uint16_t ml = (uint16_t)(len - voff);
            if (tok_eq(m, ml, "03")) p->test_mode = 0x03u;
            else if (tok_eq(m, ml, "50")) p->test_mode = 0x50u;
            else if (tok_eq(m, ml, "12")) p->test_mode = 0x12u;
            else if (tok_eq(m, ml, "13")) p->test_mode = 0x13u;
            else goto bad_tok;
            p->want_test = 1u;
            continue;
        }

        /* Single-bit toggles */
        {
            int matched = 0;
            uint16_t nbits = (uint16_t)(sizeof(g_bit_cmds) / sizeof(g_bit_cmds[0]));
            for (uint16_t b = 0u; b < nbits; b++) {
                uint8_t mask = (uint8_t)(1u << g_bit_cmds[b].bit);
                if (tok_eq(tok, len, g_bit_cmds[b].on_name)) {
                    plan_mask_reg(p, g_bit_cmds[b].reg, mask, mask);
                    matched = 1;
                    break;
                }
                if (tok_eq(tok, len, g_bit_cmds[b].off_name)) {
                    plan_mask_reg(p, g_bit_cmds[b].reg, mask, 0u);
                    matched = 1;
                    break;
                }
            }
            if (matched)
                continue;
        }

        /* Raw SR<hh>=<vv> */
        if (len >= 5u && to_upper(tok[0]) == 'S' && to_upper(tok[1]) == 'R') {
            uint16_t sep = 2u;
            while (sep < len && tok[sep] != '=' && tok[sep] != ':')
                sep++;
            if (sep > 2u && sep + 1u < len) {
                uint32_t reg_idx = 0u, reg_val = 0u;
                if (parse_hex(tok + 2, (uint16_t)(sep - 2u), &reg_idx) &&
                    parse_hex(tok + sep + 1u, (uint16_t)(len - sep - 1u), &reg_val) &&
                    reg_idx <= 0xFFu && reg_val <= 0xFFu) {
                    if (!p->force && !is_sec4_writable((uint8_t)reg_idx)) {
                        out_str("S3FPEXP: SR");
                        out_hex2((uint8_t)reg_idx);
                        out_str(" is read-only or outside Section 4 (use /F to force).");
                        out_nl();
                        return -1;
                    }
                    plan_set_reg(p, (uint8_t)reg_idx, (uint8_t)reg_val);
                    continue;
                }
            }
        }

    bad_tok:
        out_str("S3FPEXP: unknown or invalid argument '");
        for (uint16_t k = 0u; k < len; k++)
            out_ch(tok[k]);
        out_str("' (use /? for help).");
        out_nl();
        return -1;
    }

    return 0;
}

static int cmdline_has_help(void) {
    uint8_t cmd_len = g_psp_cmd[0];
    if (cmd_len > 127u) cmd_len = 127u;
    const char *cmd = (const char *)&g_psp_cmd[1];
    uint16_t i = 0u;
    while (i < cmd_len) {
        while (i < cmd_len && (cmd[i] == ' ' || cmd[i] == '\t' || cmd[i] == '\r' || cmd[i] == '\n'))
            i++;
        if (i >= cmd_len) break;
        uint16_t start = i;
        while (i < cmd_len && cmd[i] != ' ' && cmd[i] != '\t' && cmd[i] != '\r' && cmd[i] != '\n')
            i++;
        uint16_t len = (uint16_t)(i - start);
        const char *tok = &cmd[start];
        if (tok_eq(tok, len, "/?") || tok_eq(tok, len, "-?") ||
            tok_eq(tok, len, "/H") || tok_eq(tok, len, "-H") ||
            tok_eq(tok, len, "--HELP") || tok_eq(tok, len, "HELP"))
            return 1;
    }
    return 0;
}

int com16_main(void) {
    if (cmdline_has_help()) {
        print_usage();
        out_flush();
        return 0;
    }

    struct EditPlan plan;
    for (uint16_t i = 0u; i < 256u; i++) {
        plan.reg_val[i] = 0u;
        plan.reg_dirty[i] = 0u;
    }
    plan.any_write = 0u;
    plan.want_dump = 0u;
    plan.want_test = 0u;
    plan.test_mode = 0x12u;
    plan.force = 0u;

    /* Pre-scan /F so PCI/SR validation honors /F regardless of argument order */
    {
        uint8_t cmd_len = g_psp_cmd[0];
        if (cmd_len > 127u) cmd_len = 127u;
        const char *cmd = (const char *)&g_psp_cmd[1];
        for (uint16_t i = 0u; i + 1u < cmd_len; i++) {
            if ((i == 0u || cmd[i - 1u] == ' ' || cmd[i - 1u] == '\t') &&
                (cmd[i] == '/' || cmd[i] == '-') && to_upper(cmd[i + 1u]) == 'F' &&
                (i + 2u == cmd_len || cmd[i + 2u] == ' ' || cmd[i + 2u] == '\t' ||
                 cmd[i + 2u] == '\r' || cmd[i + 2u] == '\n')) {
                plan.force = 1u;
            }
        }
    }

    int s3_loaded = s3_detect();
    uint32_t s3_flags = s3_loaded ? s3_cmd(0u, 0) : 0u;
    if (s3_loaded && (s3_flags & 8u)) {
        /* S3S2SCAL virtualization traps ports 0x3C4/0x3C5 and masks SR index to 0..7 */
        out_str("S3FPEXP: S3S2SCAL virtualization is active (Scaling=ON).");
        out_nl();
        out_str("Run 'S3S2SCAL OFF' first so hardware flat panel registers are reachable.");
        out_nl();
        out_flush();
        return 1;
    }

    struct PciInfo pci;
    probe_s3_pci(&pci);

    if (!pci.found_s3 && !plan.force) {
        out_str("S3FPEXP: No S3 Savage PCI device found (use /F to force).");
        out_nl();
        out_flush();
        return 1;
    }

    if (pci.found_s3 && !pci.is_savage4_fam && !plan.force) {
        out_str("S3FPEXP: Found S3 PCI ");
        out_hex4(pci.vendor); out_ch(':'); out_hex4(pci.device);
        out_str(" (not Savage4/MX/IX; use /F to force).");
        out_nl();
        out_flush();
        return 1;
    }

    /* Seed Section 4 register snapshot for read-modify-write commands */
    {
        struct FpRegs init_r;
        read_fp_regs(&init_r);
        plan.reg_val[0x3Du] = init_r.sr3d;
        for (uint8_t i = 0u; i < 28u; i++)
            plan.reg_val[0x54u + i] = init_r.sr5x[i];
    }

    if (parse_cmdline(&plan) != 0) {
        out_flush();
        return 1;
    }

    if (s3_loaded && (s3_flags & 1u) && plan.want_test) {
        /* INT 10h AH=00h inside TEST would auto-reactivate S3S2SCAL virtualization */
        out_str("S3FPEXP: S3S2SCAL Scaling=ON would re-activate on TEST mode switch.");
        out_nl();
        out_str("Run 'S3S2SCAL OFF' first before using S3FPEXP TEST.");
        out_nl();
        out_flush();
        return 1;
    }

    if (plan.want_test) {
        run_test_preview(&plan);
    } else if (plan.any_write) {
        apply_plan(&plan);
    }

    if (plan.any_write) {
        out_str("Applied:");
        for (uint16_t i = 0u; i < 256u; i++) {
            if (plan.reg_dirty[i]) {
                out_str(" SR");
                out_hex2((uint8_t)i);
                out_str("=0x");
                out_hex2(plan.reg_val[i]);
            }
        }
        out_nl();
    }

    struct FpRegs regs;
    read_fp_regs(&regs);
    print_status(&regs, &pci, s3_loaded, s3_flags, plan.want_dump);
    out_flush();
    return 0;
}
