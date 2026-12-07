/*
 * jlm_main.c - Display Backends, VBE Discovery, & JEMM386 JLM Control Plane
 *
 * Responsibilities:
 *   1. Probes PCI Configuration Space through registered `DisplayBackendOps` backends
 *      (`savage_ix_s2`, `ct_hiqv`, plus software `cpu` fallback bounded by `MAXW`/`MAXH`).
 *   2. Detects host SIMD/PAT capabilities (`MMX`, `MMX2`, `PAT`), configures `IA32_PAT`
 *      `PA5 = WC`, and maps LFB pages with hardware Write-Combining when supported.
 *   3. Enumerates VBE `4F00h`/`4F01h` LFB modes using each backend's mode scorer and
 *      executes nested BIOS calls.
 *   4. Dispatches primary LFB setup and hardware overlay operations (`set_overlay_rect`,
 *      `flip`, `disable_overlay`) cleanly through the active backend vtable.
 *   5. Installs/removes V86 I/O, interrupt (INT 08h/10h/16h/33h/67h), and #PF hooks, and
 *      dispatches the INT 2Fh AX=1684h BX=0x6668 V86 control API.
 */
#include "vga_virt.h"
#include "version.h"

static const char g_s3_ver_ident[] __attribute__((used)) = "$VER: S3S2SCAL.DLL " S3_VER_STR;

/* Standard IBM MDA/CGA/EGA/VGA I/O ports (0x3B4..0x3DF) trapped while active */
static const uint16_t g_vga_ports[35] = {
    0x3B4u, 0x3B5u, 0x3BAu,
    0x3C0u, 0x3C1u, 0x3C2u, 0x3C3u, 0x3C4u, 0x3C5u, 0x3C6u, 0x3C7u,
    0x3C8u, 0x3C9u, 0x3CAu, 0x3CBu, 0x3CCu, 0x3CDu, 0x3CEu, 0x3CFu,
    0x3D0u, 0x3D1u, 0x3D2u, 0x3D3u, 0x3D4u, 0x3D5u, 0x3D6u, 0x3D7u,
    0x3D8u, 0x3D9u, 0x3DAu, 0x3DBu, 0x3DCu, 0x3DDu, 0x3DEu, 0x3DFu
};

volatile uint8_t *g_lfb = 0;
uint8_t  g_scaling_enabled = 0;
uint8_t  g_lb1610_mode = 0;
uint8_t  g_pixel_555 = 0;
uint8_t  g_cfg_vbe_virt = 1u;
uint8_t  g_cfg_vsync70 = 0u;

static uint8_t  g_cfg_backend = BACKEND_SAVAGE_IX_S2;
static uint8_t  g_active_backend = BACKEND_SAVAGE_IX_S2;
static uint8_t  g_cfg_scalers = SCALER_DEFAULT_MASK;
static uint8_t  g_cfg_simd = SIMD_DEFAULT_CFG;
static uint8_t  g_hw_simd_caps = 0;
static uint16_t g_cfg_maxw = 0;
static uint16_t g_cfg_maxh = 0;

static uint8_t  g_pat_wc_active = 0;
static uint8_t  g_lfb_wc_mapped = 0;
static uint32_t g_saved_pat_lo = 0;
static uint32_t g_saved_pat_hi = 0;

static uint8_t  g_in_internal_int10 = 0;
static uint8_t *g_vbe_scratch = 0;
static uint32_t g_lfb_phys = 0;
static uint32_t g_lfb_npages = 0;
static uint32_t g_bar0_phys = 0;
static uint32_t g_panel_w = 1024u;
static uint32_t g_panel_h = 768u;
static uint32_t g_lfb_pitch = 2048u;
static uint16_t g_active_vbe_mode = 0;
static uint8_t  g_active_vbe_bpp = 16u;
static uint32_t g_s2_buf_off[2] = { 0x200000u, 0x300000u };
static uint32_t g_s2_buf_cap = 0x100000u;
static uint32_t g_s2_avail_bytes = 0x200000u;

static uint32_t g_apply_count = 0;
static uint32_t g_trap_count = 0;
static uint64_t g_io_installed_mask = 0;
static uint8_t  g_int10_mode = 0;   /* 0=none, 1=Hook_V86_Int_Chain fallback, 2=IVT[0x10] V86 callback */
static uint32_t g_v86_cb_csip = 0;
static uint32_t g_orig_ivt10 = 0;
static uint32_t g_ivt08_cb_csip = 0;
static uint32_t g_orig_ivt08 = 0;
static uint8_t  g_int08_hooked = 0;
static uint8_t  g_int16_hooked = 0;
/* g_int67_mode: 0=none, 1=Hook_V86_Int_Chain fallback, 2=direct IVT[67h] cb (same seg),
   3=32-byte DOS UMB/low IVT[67h] trampoline stub preserving [seg:000Ah] -> cb */
static uint8_t  g_int67_mode = 0;
static uint32_t g_orig_ivt67 = 0;
static uint32_t g_ivt67_cb_csip = 0;
static uint16_t g_ivt67_stub_seg = 0;
static uint32_t g_ivt67_vec = 0;
static uint8_t  g_int67_upgrade_tried = 0;
static uint32_t g_diag_orig67 = 0;
static uint32_t g_diag_cb67 = 0;
static uint8_t  g_int33_hooked = 0;
static uint8_t  g_pf_hooked = 0;
static uint32_t g_vbe_winfunc_csip = 0;
static uint16_t g_vbe_pm_seg = 0;
static uint16_t g_vbe_pm_len = 0;

extern const uint8_t vbe_pm_table_start[];
extern const uint8_t vbe_pm_table_end[];

static uint8_t  g_vbe_lfb_tried = 0;
static uint8_t *g_vbe_lfb_lin = 0;
static uint32_t g_vbe_lfb_phys = 0;
static uint32_t g_vbe_lfb_bytes = 0;
static uint16_t g_vbe_xms_handle = 0;
static uint16_t g_xms_seg = 0;
static uint16_t g_xms_off = 0;

static uint8_t  g_vbe_session_active = 0;
static uint8_t  g_sec_stream_on = 0;
static uint8_t  g_reboot_notified = 0;

#define MAX_VBE_CACHED_MODES 96u
static uint8_t  g_vbe_probed = 0;
static uint32_t g_vbe_vram_bytes = 0x400000u;
static uint32_t g_usable_vram_bytes = 0x400000u;
static uint32_t g_vbe_cached_cnt = 0;
static uint32_t g_vbe_raw_cnt = 0;
static struct VbeCachedMode g_vbe_cache[MAX_VBE_CACHED_MODES];
static uint16_t g_vbe_modes[128];

/* --- Port, Interrupt & PCI Helpers --- */

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline uint32_t inl(uint16_t port) {
    uint32_t v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(uint16_t port, uint8_t v) {
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline void outl(uint16_t port, uint32_t v) {
    __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint32_t irq_save_cli(void) {
    uint32_t fl;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(fl) :: "memory");
    return fl;
}

static inline void irq_restore(uint32_t fl) {
    __asm__ volatile("pushl %0; popfl" : : "r"(fl) : "memory", "cc");
}

static inline uint32_t ivt_read32(uint32_t addr) {
    uint32_t v;
    __asm__ volatile("movl (%1), %0" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static inline void ivt_write32(uint32_t addr, uint32_t v) {
    __asm__ volatile("movl %0, (%1)" : : "r"(v), "r"(addr) : "memory");
}

static inline uint16_t read_u16_le(const volatile uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t read_u32_le(const volatile uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void *jlm_lin_ptr(uint32_t addr) {
    __asm__ volatile("" : "+r"(addr));
    return (void *)(uintptr_t)addr;
}

static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t off) {
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | (off & 0xFCu);
    uint32_t fl = irq_save_cli();
    uint32_t saved_cf8 = inl(0x0CF8u);
    outl(0x0CF8u, addr);
    uint32_t val = inl(0x0CFCu);
    outl(0x0CF8u, saved_cf8);
    irq_restore(fl);
    return val;
}

static void pci_write32(uint8_t bus, uint8_t dev, uint8_t off, uint32_t val) {
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | (off & 0xFCu);
    uint32_t fl = irq_save_cli();
    uint32_t saved_cf8 = inl(0x0CF8u);
    outl(0x0CF8u, addr);
    outl(0x0CFCu, val);
    outl(0x0CF8u, saved_cf8);
    irq_restore(fl);
}

void hw_pci_enable_io_mem(uint8_t bus, uint8_t dev) {
    uint32_t cmd = pci_read32(bus, dev, 0x04u);
    if ((cmd & 0x03u) != 0x03u)
        pci_write32(bus, dev, 0x04u, cmd | 0x03u);
}

/* --- Software (`cpu`) Fallback Backend & Registered Display Backend Table --- */

static int cpu_is_found(void) {
    return 1;
}

static int cpu_score_vbe_mode(const struct VbeCachedMode *cm, uint32_t usable_vram) {
    (void)usable_vram;
    return (cm->bpp >= 15u) ? 0 : -1;
}

static int cpu_vbe_mode_compatible(uint32_t w, uint32_t h, uint8_t bpp, uint8_t is_555,
                                   uint32_t s2_avail, uint32_t s2_cap, uint8_t pri_555) {
    (void)w; (void)h; (void)s2_avail; (void)s2_cap;
    if (bpp == 8u)
        return 1;
    if (pri_555 && !is_555)
        return 0;
    return 1;
}

static const struct DisplayBackendOps g_cpu_ops = {
    .id                  = BACKEND_CPU,
    .status_found_bit    = 0u,
    .default_vbe_bpp     = 16u,
    .pci_vendor          = 0u,
    .caps = {
        .is_overlay            = 0u,
        .direct_scaler_kind    = ACT_SCALER_NN,
        .supports_nn_toggle    = 0u,
        .hw_can_downscale      = 0u,
        .allow_single_buf      = 0u,
        .always_zero_on_reconf = 0u,
        .overlay_always_565    = 0u,
        .max_pre_w             = 0u,
        .pitch_align_bytes     = 2u,
        .default_s2_avail      = 0u,
        .default_s2_cap        = 0u,
    },
    .is_found            = cpu_is_found,
    .score_vbe_mode      = cpu_score_vbe_mode,
    .vbe_mode_compatible = cpu_vbe_mode_compatible,
};

static const struct DisplayBackendOps *cpu_backend(void) {
    return &g_cpu_ops;
}

typedef const struct DisplayBackendOps *(*backend_getter_t)(void);
static const backend_getter_t g_backend_regs[] = {
    hw_savage_s2_backend,
    hw_ct_hiqv_backend,
    cpu_backend
};

#define NUM_BACKENDS ((uint32_t)(sizeof(g_backend_regs) / sizeof(g_backend_regs[0])))
static const struct DisplayBackendOps *g_backends[NUM_BACKENDS];

static void init_backends(void) {
    for (uint32_t i = 0u; i < NUM_BACKENDS; i++)
        g_backends[i] = g_backend_regs[i]();
}

static const struct DisplayBackendOps *find_backend(uint8_t id) {
    if (!g_backends[0])
        init_backends();
    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        if (g_backends[i]->id == id)
            return g_backends[i];
    }
    return 0;
}

static const struct DisplayBackendOps *active_backend_ops(void) {
    const struct DisplayBackendOps *ops = find_backend(g_active_backend);
    return ops ? ops : &g_cpu_ops;
}

static const struct DisplayBackendOps *primary_hw_backend(void) {
    if (!g_backends[0])
        init_backends();
    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        const struct DisplayBackendOps *ops = g_backends[i];
        if (ops->id != BACKEND_CPU && (!ops->is_found || ops->is_found()))
            return ops;
    }
    return 0;
}

static uint32_t backend_usable_vram(const struct DisplayBackendOps *ops, uint32_t raw_vram) {
    return (ops && ops->get_usable_vram) ? ops->get_usable_vram(raw_vram) : raw_vram;
}

static void probe_display_hw(void) {
    init_backends();
    for (uint8_t bus = 0; bus < 4u; bus++) {
        for (uint8_t dev = 0; dev < 32u; dev++) {
            uint32_t id = pci_read32(bus, dev, 0x00u);
            uint16_t venid = (uint16_t)(id & 0xFFFFu);
            if (venid == 0xFFFFu || venid == 0x0000u)
                continue;
            uint16_t devid = (uint16_t)(id >> 16);
            for (uint32_t b = 0u; b < NUM_BACKENDS; b++) {
                const struct DisplayBackendOps *ops = g_backends[b];
                if (ops->pci_vendor == venid && ops->probe_pci) {
                    uint32_t bar0 = pci_read32(bus, dev, 0x10u);
                    (void)ops->probe_pci(bus, dev, devid, bar0);
                }
            }
        }
    }
    for (uint32_t b = 0u; b < NUM_BACKENDS; b++) {
        if (g_backends[b]->post_pci_probe)
            g_backends[b]->post_pci_probe();
    }
    const struct DisplayBackendOps *prim = primary_hw_backend();
    g_bar0_phys = (prim && prim->get_bar0) ? prim->get_bar0() : 0u;
}

static int hw_map_lfb(uint32_t phys_base, uint32_t map_bytes) {
    if (!phys_base || (phys_base & 0xFFFu) != 0u || map_bytes == 0u)
        return -4;
    uint32_t npages = (map_bytes + 4095u) >> 12;
    if (g_lfb && g_lfb_phys == phys_base && g_lfb_npages >= npages)
        return 0;

    if (g_lfb) {
        vmm_page_free((void *)g_lfb, 0u);
        g_lfb = 0;
        g_lfb_phys = 0u;
        g_lfb_npages = 0u;
        g_lfb_wc_mapped = 0u;
    }

    void *lin = vmm_page_reserve(PR_SYSTEM, npages, 0u);
    if ((uint32_t)lin == 0xFFFFFFFFu)
        return -5;
    if (!vmm_page_commit_phys((uint32_t)lin >> 12, npages, phys_base >> 12,
                              PC_INCR | PC_WRITEABLE | PC_USER | PC_CACHEWT)) {
        vmm_page_free(lin, 0u);
        return -6;
    }

    g_lfb = (volatile uint8_t *)lin;
    g_lfb_phys = phys_base;
    g_lfb_npages = npages;
    g_lfb_wc_mapped = 0u;

    /* Upgrade PC_CACHEWT (PWT=1,PCD=0) to PA5 WC (PAT=1,PCD=0,PWT=1) when PAT MSR is active */
    if (g_pat_wc_active) {
        volatile uint32_t *ptes = vv_get_pte_map();
        uint32_t base_pg = (uint32_t)g_lfb >> 12;
        if (ptes && (ptes[base_pg] & 0xFFFFF001u) == (phys_base | 1u)) {
            for (uint32_t i = 0u; i < npages; i++)
                ptes[base_pg + i] |= 0x80u;
            g_lfb_wc_mapped = 1u;
        }
    }
    vmm_flush_tlb();
    return 0;
}

/* --- Nested Real-Mode / V86 INT 10h Passthrough --- */

static void exec_raw_bios_int10(struct Client_Reg_Struc *pcl) {
    if (g_int10_mode == 2u && g_orig_ivt10 != 0u) {
        uint32_t fl = irq_save_cli();
        uint32_t saved_ivt10 = ivt_read32(0x40u);
        ivt_write32(0x40u, g_orig_ivt10);
        irq_restore(fl);

        vmm_build_int_stack_frame(pcl,
                                  (uint16_t)(g_orig_ivt10 >> 16),
                                  (uint16_t)(g_orig_ivt10 & 0xFFFFu));
        vmm_resume_exec(pcl);

        fl = irq_save_cli();
        ivt_write32(0x40u, saved_ivt10);
        irq_restore(fl);
    } else {
        vmm_exec_int(0x10u, pcl);
    }
}

uint16_t hw_exec_bios_int10(struct Client_Reg_Struc *pcl, uint16_t ax, uint16_t bx,
                            uint16_t cx, uint16_t dx) {
    if (!pcl)
        return 0u;
    uint8_t saved[96];
    g_in_internal_int10 = 1u;
    vmm_save_client_state(pcl, saved);
    vmm_begin_nest_exec(pcl);
    pcl->Client_EAX = (uint32_t)ax;
    pcl->Client_EBX = (uint32_t)bx;
    pcl->Client_ECX = (uint32_t)cx;
    pcl->Client_EDX = (uint32_t)dx;
    exec_raw_bios_int10(pcl);
    uint16_t ret = (uint16_t)(pcl->Client_EAX & 0xFFFFu);
    vmm_end_nest_exec(pcl);
    vmm_restore_client_state(pcl, saved);
    g_in_internal_int10 = 0u;
    return ret;
}

void hw_passthrough_bios_int10(struct Client_Reg_Struc *pcl) {
    if (!pcl)
        return;
    g_in_internal_int10 = 1u;
    vmm_begin_nest_exec(pcl);
    exec_raw_bios_int10(pcl);
    vmm_end_nest_exec(pcl);
    g_in_internal_int10 = 0u;
}

/* --- VBE 2.0 Mode Enumeration & Display Backend Enter/Leave --- */

static uint8_t default_hw_backend(void) {
    const struct DisplayBackendOps *prim = primary_hw_backend();
    return prim ? prim->id : BACKEND_CPU;
}

static uint8_t resolve_target_backend(void) {
    const struct DisplayBackendOps *ops = find_backend(g_cfg_backend);
    if (ops && (!ops->is_found || ops->is_found()))
        return ops->id;
    return BACKEND_CPU;
}

static uint32_t hw_panel_w_any(void) {
    if (!g_backends[0])
        init_backends();
    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        if (g_backends[i]->get_panel_w) {
            uint32_t w = g_backends[i]->get_panel_w();
            if (w != 0u)
                return w;
        }
    }
    return 0u;
}

static uint32_t hw_panel_h_any(void) {
    if (!g_backends[0])
        init_backends();
    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        if (g_backends[i]->get_panel_h) {
            uint32_t h = g_backends[i]->get_panel_h();
            if (h != 0u)
                return h;
        }
    }
    return 0u;
}

static uint32_t eff_bound_w(void) {
    if (g_cfg_maxw)
        return (uint32_t)g_cfg_maxw;
    uint32_t pw = hw_panel_w_any();
    return pw ? pw : 1024u;
}

static uint32_t eff_bound_h(void) {
    if (g_cfg_maxh)
        return (uint32_t)g_cfg_maxh;
    uint32_t ph = hw_panel_h_any();
    return ph ? ph : 768u;
}

int hw_backend_ready(void) {
    const struct DisplayBackendOps *ops = find_backend(g_cfg_backend);
    if (!ops)
        return 1;
    return (!ops->is_found || ops->is_found()) ? 1 : 0;
}

static void probe_vbe_modes_once(struct Client_Reg_Struc *pcl) {
    if (g_vbe_probed || !pcl || !g_vbe_scratch)
        return;

    uint32_t vm = vmm_get_cur_vm_handle();
    if (!vm)
        return;

    uint8_t saved[96];
    vmm_save_client_state(pcl, saved);

    volatile uint32_t *ptes = vv_get_pte_map();
    uint32_t saved_pte_a0 = ptes ? ptes[0xA0u] : 0u;

    /* Temporarily map g_vbe_scratch at V86 0xA000:0000 for read-only VBE 4F00h/4F01h */
    vmm_lin_map_into_v86((uint32_t)g_vbe_scratch >> 12, vm, 0xA0u, 1u, 0u);
    vmm_flush_tlb();

    for (uint32_t i = 0u; i < 512u; i++)
        g_vbe_scratch[i] = 0u;
    g_vbe_scratch[0] = 'V';
    g_vbe_scratch[1] = 'B';
    g_vbe_scratch[2] = 'E';
    g_vbe_scratch[3] = '2';

    pcl->Client_EAX = 0x4F00u;
    pcl->Client_EBX = 0u;
    pcl->Client_ECX = 0u;
    pcl->Client_EDX = 0u;
    pcl->Client_ES  = 0xA000u;
    pcl->Client_EDI = 0x0000u;
    hw_passthrough_bios_int10(pcl);

    uint16_t vbe_ver = 0x0200u;
    uint32_t vram_bytes = 0x400000u;
    uint32_t mode_cnt = 0u;

    if ((pcl->Client_EAX & 0xFFFFu) == 0x004Fu &&
        g_vbe_scratch[0] == 'V' && g_vbe_scratch[1] == 'E' &&
        g_vbe_scratch[2] == 'S' && g_vbe_scratch[3] == 'A') {
        vbe_ver = read_u16_le(g_vbe_scratch + 0x04u);
        uint16_t total_64k = read_u16_le(g_vbe_scratch + 0x12u);
        if (total_64k != 0u)
            vram_bytes = (uint32_t)total_64k * 65536u;

        uint32_t vm_fp = read_u32_le(g_vbe_scratch + 0x0Eu);
        uint32_t vm_lin = ((vm_fp >> 16) << 4) + (vm_fp & 0xFFFFu);
        if (vm_lin != 0u) {
            for (uint32_t i = 0u; i < 128u; i++) {
                uint32_t addr = vm_lin + i * 2u;
                uint16_t m;
                if (addr >= 0xA0000u && addr + 1u < 0xA1000u)
                    m = read_u16_le(g_vbe_scratch + (addr - 0xA0000u));
                else
                    m = read_u16_le((const volatile uint8_t *)jlm_lin_ptr(addr));
                if (m == 0xFFFFu)
                    break;
                g_vbe_modes[mode_cnt++] = m;
            }
        }
    }

    if (mode_cnt == 0u) {
        static const uint16_t fallback_modes[9] = {
            0x0117u, 0x0116u, 0x0114u, 0x0113u, 0x0111u, 0x0110u,
            0x0105u, 0x0103u, 0x0101u
        };
        for (uint32_t i = 0u; i < 9u; i++)
            g_vbe_modes[i] = fallback_modes[i];
        mode_cnt = 9u;
    }

    g_vbe_raw_cnt = mode_cnt;
    g_vbe_vram_bytes = vram_bytes;
    g_usable_vram_bytes = backend_usable_vram(primary_hw_backend(), vram_bytes);
    g_vbe_cached_cnt = 0u;

    for (uint32_t i = 0u; i < mode_cnt && g_vbe_cached_cnt < MAX_VBE_CACHED_MODES; i++) {
        uint16_t m = g_vbe_modes[i];
        for (uint32_t j = 0u; j < 256u; j++)
            g_vbe_scratch[0x200u + j] = 0u;

        pcl->Client_EAX = 0x4F01u;
        pcl->Client_EBX = 0u;
        pcl->Client_ECX = m;
        pcl->Client_EDX = 0u;
        pcl->Client_ES  = 0xA000u;
        pcl->Client_EDI = 0x0200u;
        hw_passthrough_bios_int10(pcl);
        if ((pcl->Client_EAX & 0xFFFFu) != 0x004Fu)
            continue;

        const uint8_t *mi = g_vbe_scratch + 0x200u;
        uint16_t attr = read_u16_le(mi + 0x00u);
        if ((attr & 0x0019u) != 0x0019u) /* supported, color, gfx (LFB or banked) */
            continue;

        uint32_t xres = read_u16_le(mi + 0x12u);
        uint32_t yres = read_u16_le(mi + 0x14u);
        if (xres < S3_MIN_MAXW || xres > S3_MAX_MAXW ||
            yres < S3_MIN_MAXH || yres > S3_MAX_MAXH)
            continue;

        uint8_t mem_model = mi[0x1Bu];
        uint8_t bpp       = mi[0x19u];
        int     is_565    = 0;
        int     is_555    = 0;

        if (mem_model == 4u && bpp == 8u) {
            /* 8bpp Packed Pixel */
        } else if (mem_model == 6u) {
            uint8_t r_sz  = mi[0x1Fu];
            uint8_t r_pos = mi[0x20u];
            uint8_t g_sz  = mi[0x21u];
            uint8_t g_pos = mi[0x22u];
            uint8_t b_sz  = mi[0x23u];
            uint8_t b_pos = mi[0x24u];
            if (vbe_ver >= 0x0300u && mi[0x34u] != 0u) {
                r_sz  = mi[0x34u]; r_pos = mi[0x35u];
                g_sz  = mi[0x36u]; g_pos = mi[0x37u];
                b_sz  = mi[0x38u]; b_pos = mi[0x39u];
            }
            is_565 = (bpp == 16u && r_sz == 5u && r_pos == 11u &&
                      g_sz == 6u && g_pos == 5u && b_sz == 5u && b_pos == 0u);
            is_555 = ((bpp == 15u || bpp == 16u) && r_sz == 5u && r_pos == 10u &&
                      g_sz == 5u && g_pos == 5u && b_sz == 5u && b_pos == 0u);
            if (!is_565 && !is_555)
                continue;
            bpp = is_565 ? 16u : 15u;
        } else {
            continue;
        }

        uint32_t pitch = read_u16_le(mi + 0x10u);
        if (vbe_ver >= 0x0300u) {
            uint16_t lpitch = read_u16_le(mi + 0x32u);
            if (lpitch != 0u)
                pitch = lpitch;
        }
        if (pitch == 0u)
            pitch = xres * ((bpp == 8u) ? 1u : 2u);
        if (pitch > 0xFFFFu)
            continue;

        uint32_t phys = read_u32_le(mi + 0x28u);
        uint8_t has_lfb = ((attr & 0x0080u) != 0u && phys != 0u && (phys & 0xFFFu) == 0u) ? 1u : 0u;

        struct VbeCachedMode *cm = &g_vbe_cache[g_vbe_cached_cnt++];
        cm->mode    = m;
        cm->w       = (uint16_t)xres;
        cm->h       = (uint16_t)yres;
        cm->pitch   = (uint16_t)pitch;
        cm->phys    = phys;
        cm->bpp     = bpp;
        cm->is_555  = (bpp == 8u) ? 0u : (is_565 ? 0u : 1u);
        cm->has_lfb = has_lfb;
    }

    /* Restore caller V86 0xA0000 mapping and state */
    if (ptes) {
        ptes[0xA0u] = saved_pte_a0;
        __asm__ volatile("invlpg (%0)" : : "r"(0xA0000u) : "memory");
    } else {
        uint8_t *pvga = vv_get_phys_vga();
        if (pvga) {
            vmm_lin_map_into_v86((uint32_t)pvga >> 12, vm, 0xA0u, 1u, 0u);
            vmm_flush_tlb();
        }
    }
    vmm_restore_client_state(pcl, saved);
    g_vbe_probed = 1u;
}

static int select_best_vbe_mode(uint8_t target_backend, uint32_t bw, uint32_t bh,
                                uint16_t *out_mode, uint32_t *out_w, uint32_t *out_h,
                                uint32_t *out_pitch, uint32_t *out_phys,
                                uint8_t *out_bpp, uint8_t *out_is555) {
    const struct DisplayBackendOps *target_ops = find_backend(target_backend);
    if (!target_ops || !target_ops->score_vbe_mode)
        return -20;

    uint32_t usable_vram = backend_usable_vram(target_ops, g_vbe_vram_bytes);
    uint16_t best_mode  = 0u;
    uint32_t best_w     = 0u;
    uint32_t best_h     = 0u;
    uint32_t best_pitch = 0u;
    uint32_t best_phys  = 0u;
    uint8_t  best_bpp   = 16u;
    uint8_t  best_is555 = 0u;
    uint32_t best_area  = 0u;
    int      best_tier  = 0;

    uint32_t min_w = (bw >= 640u) ? 640u : 320u;
    uint32_t min_h = (bh >= 480u) ? 480u : 200u;

    for (uint32_t i = 0u; i < g_vbe_cached_cnt; i++) {
        const struct VbeCachedMode *cm = &g_vbe_cache[i];
        if (!cm->has_lfb)
            continue;
        uint32_t xres  = cm->w;
        uint32_t yres  = cm->h;
        uint32_t pitch = cm->pitch;
        if (xres < min_w || xres > bw || yres < min_h || yres > bh)
            continue;

        int tier = target_ops->score_vbe_mode(cm, usable_vram);
        if (tier < 0)
            continue;

        uint32_t area = xres * yres;
        int better = 0;
        if (best_mode == 0u || tier > best_tier) {
            better = 1;
        } else if (tier == best_tier) {
            if (area > best_area)
                better = 1;
            else if (area == best_area && best_is555 && !cm->is_555)
                better = 1;
        }
        if (better) {
            best_mode  = cm->mode;
            best_w     = xres;
            best_h     = yres;
            best_pitch = pitch;
            best_phys  = cm->phys;
            best_bpp   = cm->bpp;
            best_is555 = cm->is_555;
            best_area  = area;
            best_tier  = tier;
        }
    }

    if (best_mode == 0u) {
        if (!target_ops->fallback_vbe_mode ||
            !target_ops->fallback_vbe_mode(bw, bh, usable_vram,
                                           &best_mode, &best_w, &best_h, &best_pitch,
                                           &best_phys, &best_bpp, &best_is555)) {
            return -20;
        }
    }

    *out_mode  = best_mode;
    *out_w     = best_w;
    *out_h     = best_h;
    *out_pitch = best_pitch;
    *out_phys  = best_phys;
    *out_bpp   = best_bpp;
    *out_is555 = best_is555;
    return 0;
}

static void compute_lfb_layout(uint8_t target_backend, uint32_t best_pitch, uint32_t best_h,
                               uint32_t best_phys, uint32_t *out_map_bytes,
                               uint32_t *out_s2_b0, uint32_t *out_s2_b1,
                               uint32_t *out_s2_cap, uint32_t *out_s2_avail) {
    uint32_t pri_bytes = (best_pitch * best_h + 4095u) & ~4095u;
    uint32_t map_bytes = pri_bytes;
    uint32_t s2_b0 = 0u, s2_b1 = 0u, s2_cap = 0u, s2_avail = 0u;

    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        const struct DisplayBackendOps *b = g_backends[i];
        if (b->is_found && b->is_found() && b->get_bar0 && b->compute_lfb_layout &&
            best_phys != 0u && b->get_bar0() == best_phys) {
            uint32_t usable_vram = backend_usable_vram(b, g_vbe_vram_bytes);
            b->compute_lfb_layout(b->id == target_backend, best_pitch, best_h, usable_vram,
                                  &map_bytes, &s2_b0, &s2_b1, &s2_cap, &s2_avail);
            break;
        }
    }

    *out_map_bytes = map_bytes;
    *out_s2_b0     = s2_b0;
    *out_s2_b1     = s2_b1;
    *out_s2_cap    = s2_cap;
    *out_s2_avail  = s2_avail;
}

static void clear_primary_lfb(uint32_t pitch, uint32_t h) {
    if (!g_lfb)
        return;
    uint32_t bytes = pitch * h;
    volatile uint32_t *pri32 = (volatile uint32_t *)g_lfb;
    uint32_t n32 = bytes >> 2;
    for (uint32_t i = 0u; i < n32; i++)
        pri32[i] = 0u;
    for (uint32_t i = n32 << 2; i < bytes; i++)
        g_lfb[i] = 0u;
    __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
}

static void hw_alloc_xms_vbe_lfb(struct Client_Reg_Struc *pcl);

int hw_enter_display_mode(struct Client_Reg_Struc *pcl) {
    if (!pcl || !g_vbe_scratch)
        return -1;

    uint8_t target_backend = resolve_target_backend();
    const struct DisplayBackendOps *target_ops = find_backend(target_backend);
    if (!target_ops)
        return -1;

    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        const struct DisplayBackendOps *ops = g_backends[i];
        if (ops->is_found && ops->is_found() && ops->prepare) {
            int merr = ops->prepare();
            if (merr != 0 && ops == target_ops)
                return merr;
        }
    }

    probe_vbe_modes_once(pcl);
    if (g_cfg_vbe_virt && !g_vbe_lfb_tried)
        hw_alloc_xms_vbe_lfb(pcl);

    uint16_t best_mode = 0u;
    uint32_t best_w = 0u, best_h = 0u, best_pitch = 0u, best_phys = 0u;
    uint8_t  best_bpp = 16u, best_is555 = 0u;
    int serr = select_best_vbe_mode(target_backend, eff_bound_w(), eff_bound_h(),
                                    &best_mode, &best_w, &best_h, &best_pitch, &best_phys,
                                    &best_bpp, &best_is555);
    if (serr != 0)
        return serr;

    uint32_t map_bytes = 0u, s2_b0 = 0u, s2_b1 = 0u, s2_cap = 0u, s2_avail = 0u;
    compute_lfb_layout(target_backend, best_pitch, best_h, best_phys,
                       &map_bytes, &s2_b0, &s2_b1, &s2_cap, &s2_avail);

    int lerr = hw_map_lfb(best_phys, map_bytes);
    if (lerr != 0)
        return lerr;

    uint16_t ret = hw_exec_bios_int10(pcl, 0x4F02u, (uint16_t)(best_mode | 0x4000u), 0u, 0u);
    if (ret != 0x004Fu)
        return (int)(0xDEAD1000u | ret);

    g_active_backend     = target_backend;
    g_panel_w            = best_w;
    g_panel_h            = best_h;
    g_lfb_pitch          = best_pitch;
    g_active_vbe_mode    = best_mode;
    g_active_vbe_bpp     = best_bpp;
    g_pixel_555          = target_ops->caps.overlay_always_565 ? 0u : best_is555;
    g_s2_buf_off[0]      = s2_b0;
    g_s2_buf_off[1]      = s2_b1;
    g_s2_buf_cap         = s2_cap;
    g_s2_avail_bytes     = s2_avail;
    g_sec_stream_on      = 0u;
    g_vbe_session_active = 1u;

    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        const struct DisplayBackendOps *ops = g_backends[i];
        if (ops->is_found && ops->is_found() && ops->on_vbe_mode_set)
            ops->on_vbe_mode_set();
    }

    clear_primary_lfb(best_pitch, best_h);
    if (target_ops->enter_mode)
        target_ops->enter_mode(best_w, best_h, best_bpp);
    return 0;
}

/* --- XMS Contiguous Virtual VBE Framebuffer & Mode Compatibility --- */

static inline struct Client_Reg_Struc *vm_client_regs(uint32_t vm) {
    return vm ? *(struct Client_Reg_Struc **)(vm + 8u) : 0;
}

static int exec_xms_call(struct Client_Reg_Struc *pcl, uint16_t ax, uint16_t dx,
                         uint16_t *out_ax, uint16_t *out_bx, uint16_t *out_dx) {
    if (!pcl || !g_vbe_scratch || (g_xms_seg | g_xms_off) == 0u)
        return -1;
    uint32_t vm = vmm_get_cur_vm_handle();
    if (!vm)
        return -2;

    uint8_t saved[96];
    g_in_internal_int10 = 1u;
    vmm_save_client_state(pcl, saved);

    volatile uint32_t *ptes = vv_get_pte_map();
    uint32_t saved_pte_a0 = ptes ? ptes[0xA0u] : 0u;
    vmm_lin_map_into_v86((uint32_t)g_vbe_scratch >> 12, vm, 0xA0u, 1u, 0u);
    vmm_flush_tlb();

    /* 6-byte real-mode trampoline at 0xA000:0x0F00: call far g_xms_seg:g_xms_off; iret */
    g_vbe_scratch[0x0F00u] = 0x9Au;
    g_vbe_scratch[0x0F01u] = (uint8_t)(g_xms_off & 0xFFu);
    g_vbe_scratch[0x0F02u] = (uint8_t)(g_xms_off >> 8);
    g_vbe_scratch[0x0F03u] = (uint8_t)(g_xms_seg & 0xFFu);
    g_vbe_scratch[0x0F04u] = (uint8_t)(g_xms_seg >> 8);
    g_vbe_scratch[0x0F05u] = 0xCFu;

    vmm_begin_nest_exec(pcl);
    pcl->Client_EAX = (uint32_t)ax;
    pcl->Client_EBX = 0u;
    pcl->Client_EDX = (uint32_t)dx;
    vmm_build_int_stack_frame(pcl, 0xA000u, 0x0F00u);
    vmm_resume_exec(pcl);
    if (out_ax) *out_ax = (uint16_t)(pcl->Client_EAX & 0xFFFFu);
    if (out_bx) *out_bx = (uint16_t)(pcl->Client_EBX & 0xFFFFu);
    if (out_dx) *out_dx = (uint16_t)(pcl->Client_EDX & 0xFFFFu);
    vmm_end_nest_exec(pcl);

    if (ptes) {
        ptes[0xA0u] = saved_pte_a0;
        __asm__ volatile("invlpg (%0)" : : "r"(0xA0000u) : "memory");
    } else {
        uint8_t *pvga = vv_get_phys_vga();
        if (pvga) {
            vmm_lin_map_into_v86((uint32_t)pvga >> 12, vm, 0xA0u, 1u, 0u);
            vmm_flush_tlb();
        }
    }
    vmm_restore_client_state(pcl, saved);
    g_in_internal_int10 = 0u;
    return 0;
}

static void hw_alloc_xms_vbe_lfb(struct Client_Reg_Struc *pcl) {
    if (g_vbe_lfb_tried || !pcl || !g_vbe_scratch)
        return;
    g_vbe_lfb_tried = 1u;

    uint8_t saved[96];
    g_in_internal_int10 = 1u;
    vmm_save_client_state(pcl, saved);
    vmm_begin_nest_exec(pcl);
    pcl->Client_EAX = 0x4300u;
    vmm_exec_int(0x2Fu, pcl);
    uint8_t xms_ok = (uint8_t)(pcl->Client_EAX & 0xFFu);
    uint16_t xseg = 0u, xoff = 0u;
    if (xms_ok == 0x80u) {
        pcl->Client_EAX = 0x4310u;
        pcl->Client_ES  = 0u;
        pcl->Client_EBX = 0u;
        vmm_exec_int(0x2Fu, pcl);
        xseg = pcl->Client_ES;
        xoff = (uint16_t)(pcl->Client_EBX & 0xFFFFu);
    }
    vmm_end_nest_exec(pcl);
    vmm_restore_client_state(pcl, saved);
    g_in_internal_int10 = 0u;

    if ((xseg | xoff) == 0u)
        return;
    g_xms_seg = xseg;
    g_xms_off = xoff;

    uint16_t ax = 0u, bx = 0u, dx = 0u;
    if (exec_xms_call(pcl, 0x0800u, 0u, &ax, &bx, &dx) != 0)
        return;
    uint16_t max_free_kb = ax;
    uint16_t want_kb = 0u;
    if (max_free_kb >= 6144u)      want_kb = 2048u;
    else if (max_free_kb >= 3072u) want_kb = 1024u;
    else if (max_free_kb >= 1536u) want_kb = 512u;
    else return;

    uint16_t alloc_kb = (uint16_t)(want_kb + 64u);
    if (exec_xms_call(pcl, 0x0900u, alloc_kb, &ax, &bx, &dx) != 0 || ax != 1u || dx == 0u)
        return;
    uint16_t handle = dx;

    if (exec_xms_call(pcl, 0x0C00u, handle, &ax, &bx, &dx) != 0 || ax != 1u) {
        exec_xms_call(pcl, 0x0A00u, handle, 0, 0, 0);
        return;
    }

    uint32_t phys_raw     = ((uint32_t)dx << 16) | bx;
    uint32_t phys_aligned = (phys_raw + 0xFFFFu) & ~0xFFFFu;
    uint32_t want_bytes   = (uint32_t)want_kb * 1024u;
    uint32_t alloc_bytes  = (uint32_t)alloc_kb * 1024u;
    if (phys_aligned < 0x00100000u ||
        (phys_aligned - phys_raw) > 0x10000u ||
        (phys_aligned - phys_raw) + want_bytes > alloc_bytes ||
        (phys_aligned + want_bytes) <= phys_aligned ||
        (g_bar0_phys != 0u &&
         !(phys_aligned + want_bytes <= g_bar0_phys || phys_aligned >= g_bar0_phys + 0x02000000u))) {
        exec_xms_call(pcl, 0x0D00u, handle, 0, 0, 0);
        exec_xms_call(pcl, 0x0A00u, handle, 0, 0, 0);
        return;
    }

    uint32_t npages = want_bytes >> 12;
    void *lin = vmm_page_reserve(PR_SYSTEM, npages, 0u);
    if ((uint32_t)lin == 0xFFFFFFFFu) {
        exec_xms_call(pcl, 0x0D00u, handle, 0, 0, 0);
        exec_xms_call(pcl, 0x0A00u, handle, 0, 0, 0);
        return;
    }
    if (!vmm_page_commit_phys((uint32_t)lin >> 12, npages, phys_aligned >> 12,
                              PC_INCR | PC_WRITEABLE | PC_USER)) {
        vmm_page_free(lin, 0u);
        exec_xms_call(pcl, 0x0D00u, handle, 0, 0, 0);
        exec_xms_call(pcl, 0x0A00u, handle, 0, 0, 0);
        return;
    }

    vmm_flush_tlb();
    uint32_t *p32 = (uint32_t *)lin;
    for (uint32_t i = 0u; i < (want_bytes >> 2); i++)
        p32[i] = 0u;

    g_vbe_lfb_lin    = (uint8_t *)lin;
    g_vbe_lfb_phys   = phys_aligned;
    g_vbe_lfb_bytes  = want_bytes;
    g_vbe_xms_handle = handle;
}

static void hw_free_xms_vbe_lfb(int release_xms) {
    if (g_vbe_lfb_lin) {
        vmm_page_free(g_vbe_lfb_lin, 0u);
        g_vbe_lfb_lin   = 0;
        g_vbe_lfb_phys  = 0u;
        g_vbe_lfb_bytes = 0u;
    }
    if (release_xms && g_vbe_xms_handle != 0u) {
        struct Client_Reg_Struc *pcl = vm_client_regs(vmm_get_cur_vm_handle());
        if (pcl && g_vbe_scratch) {
            exec_xms_call(pcl, 0x0D00u, g_vbe_xms_handle, 0, 0, 0);
            exec_xms_call(pcl, 0x0A00u, g_vbe_xms_handle, 0, 0, 0);
        }
        g_vbe_xms_handle = 0u;
    }
}

int hw_ensure_vbe_ready(struct Client_Reg_Struc *pcl) {
    if (!g_cfg_vbe_virt)
        return -1;
    if (pcl && !g_vbe_probed)
        probe_vbe_modes_once(pcl);
    if (pcl && !g_vbe_lfb_tried)
        hw_alloc_xms_vbe_lfb(pcl);
    return (g_vbe_lfb_lin != 0 && g_vbe_lfb_bytes != 0u) ? 0 : -1;
}

uint8_t *hw_get_vbe_lfb_lin(void) {
    return g_vbe_lfb_lin;
}

uint32_t hw_get_vbe_lfb_phys(void) {
    return g_vbe_lfb_phys;
}

uint32_t hw_get_vbe_lfb_bytes(void) {
    return g_vbe_lfb_bytes;
}

uint32_t hw_get_vbe_winfunc_csip(void) {
    return g_vbe_winfunc_csip;
}

static uint16_t alloc_vbe_pm_dos_buf(struct Client_Reg_Struc *pcl);

int hw_get_vbe_pm_table(struct Client_Reg_Struc *pcl, uint16_t *out_seg,
                        uint16_t *out_off, uint16_t *out_len) {
    if (g_vbe_pm_seg == 0u && pcl != 0)
        (void)alloc_vbe_pm_dos_buf(pcl);
    if (g_vbe_pm_seg == 0u || g_vbe_pm_len == 0u)
        return -1;
    if (out_seg) *out_seg = g_vbe_pm_seg;
    if (out_off) *out_off = 0u;
    if (out_len) *out_len = g_vbe_pm_len;
    return 0;
}

uint8_t hw_get_int67_mode(void) {
    return g_int67_mode;
}

uint32_t hw_get_int67_orig(void) {
    return (g_orig_ivt67 != 0u) ? g_orig_ivt67 : g_diag_orig67;
}

uint32_t hw_get_int67_cb(void) {
    return (g_ivt67_cb_csip != 0u) ? g_ivt67_cb_csip : g_diag_cb67;
}

static void hw_get_effective_vbe_limits(uint8_t *out_backend, uint32_t *out_pw,
                                        uint32_t *out_ph, uint32_t *out_s2_avail,
                                        uint32_t *out_s2_cap, uint8_t *out_is555) {
    if (vv_is_active()) {
        *out_backend  = g_active_backend;
        *out_pw       = g_panel_w;
        *out_ph       = g_panel_h;
        *out_s2_avail = g_s2_avail_bytes;
        *out_s2_cap   = g_s2_buf_cap;
        *out_is555    = g_pixel_555;
        return;
    }
    uint8_t target = resolve_target_backend();
    const struct DisplayBackendOps *tops = find_backend(target);
    uint16_t bm = 0u;
    uint32_t bw = eff_bound_w(), bh = eff_bound_h(), bpitch = 0u, bphys = 0u;
    uint8_t bbpp = 16u, b555 = 0u;
    uint32_t mb = 0u, b0 = 0u, b1 = 0u, scap = 0u, savail = 0u;
    if (g_vbe_probed &&
        select_best_vbe_mode(target, bw, bh, &bm, &bw, &bh, &bpitch, &bphys, &bbpp, &b555) == 0) {
        compute_lfb_layout(target, bpitch, bh, bphys, &mb, &b0, &b1, &scap, &savail);
        *out_backend  = target;
        *out_pw       = bw;
        *out_ph       = bh;
        *out_s2_avail = savail;
        *out_s2_cap   = scap;
        *out_is555    = (tops && tops->caps.overlay_always_565) ? 0u : b555;
    } else {
        *out_backend  = target;
        *out_pw       = bw;
        *out_ph       = bh;
        *out_s2_avail = tops ? tops->caps.default_s2_avail : 0u;
        *out_s2_cap   = tops ? tops->caps.default_s2_cap   : 0u;
        *out_is555    = 0u;
    }
}

static int hw_vbe_mode_compatible(uint32_t w, uint32_t h, uint8_t bpp, uint8_t is_555) {
    if (!g_cfg_vbe_virt || !g_vbe_lfb_lin || g_vbe_lfb_bytes == 0u)
        return 0;
    if (w < 320u || w > 800u || h < 200u || h > 600u || (w & 3u) != 0u)
        return 0;
    if (bpp != 8u && bpp != 15u && bpp != 16u)
        return 0;

    uint8_t be = 0u, pri_555 = 0u;
    uint32_t pw = 0u, ph = 0u, s2_avail = 0u, s2_cap = 0u;
    hw_get_effective_vbe_limits(&be, &pw, &ph, &s2_avail, &s2_cap, &pri_555);
    if (w > pw || h > ph || (w == pw && h == ph))
        return 0;

    uint32_t src_bytes = w * h * ((bpp == 8u) ? 1u : 2u);
    if (src_bytes > g_vbe_lfb_bytes)
        return 0;

    const struct DisplayBackendOps *ops = find_backend(be);
    if (!ops || !ops->vbe_mode_compatible)
        return 0;
    return ops->vbe_mode_compatible(w, h, bpp, is_555, s2_avail, s2_cap, pri_555);
}

static const struct VbeVirtModeInfo g_std_vbe_modes[9] = {
    { 0x0100u, 640u, 400u,  640u,  8u, 0u, 0u, 0u },
    { 0x0101u, 640u, 480u,  640u,  8u, 0u, 0u, 0u },
    { 0x0103u, 800u, 600u,  800u,  8u, 0u, 0u, 0u },
    { 0x010Du, 320u, 200u,  640u, 15u, 1u, 0u, 0u },
    { 0x010Eu, 320u, 200u,  640u, 16u, 0u, 0u, 0u },
    { 0x0110u, 640u, 480u, 1280u, 15u, 1u, 0u, 0u },
    { 0x0111u, 640u, 480u, 1280u, 16u, 0u, 0u, 0u },
    { 0x0113u, 800u, 600u, 1600u, 15u, 1u, 0u, 0u },
    { 0x0114u, 800u, 600u, 1600u, 16u, 0u, 0u, 0u }
};

int hw_vbe_lookup_virt_mode(uint16_t mode_id, struct VbeVirtModeInfo *out) {
    if (!g_cfg_vbe_virt || !g_vbe_lfb_lin || g_vbe_lfb_bytes == 0u)
        return 0;
    mode_id &= 0x1FFu;
    if (mode_id < 0x100u)
        return 0;

    for (uint32_t i = 0u; i < g_vbe_cached_cnt; i++) {
        const struct VbeCachedMode *cm = &g_vbe_cache[i];
        if ((cm->mode & 0x1FFu) == mode_id) {
            if (!hw_vbe_mode_compatible(cm->w, cm->h, cm->bpp, cm->is_555))
                return 0;
            if (out) {
                out->mode      = mode_id;
                out->w         = cm->w;
                out->h         = cm->h;
                out->pitch     = (uint16_t)(cm->w * ((cm->bpp == 8u) ? 1u : 2u));
                out->bpp       = cm->bpp;
                out->is_555    = cm->is_555;
                out->from_bios = 1u;
                out->pad       = 0u;
            }
            return 1;
        }
    }

    for (uint32_t i = 0u; i < 9u; i++) {
        const struct VbeVirtModeInfo *sm = &g_std_vbe_modes[i];
        if (sm->mode == mode_id) {
            if (!hw_vbe_mode_compatible(sm->w, sm->h, sm->bpp, sm->is_555))
                return 0;
            if (out)
                *out = *sm;
            return 1;
        }
    }
    return 0;
}

static uint32_t append_unique_mode(uint16_t *arr, uint32_t cnt, uint32_t max_modes, uint16_t mode_id) {
    mode_id &= 0x1FFu;
    for (uint32_t i = 0u; i < cnt; i++) {
        if (arr[i] == mode_id)
            return cnt;
    }
    if (cnt < max_modes)
        arr[cnt++] = mode_id;
    return cnt;
}

uint32_t hw_vbe_build_mode_list(uint16_t *out_modes, uint32_t max_modes) {
    uint32_t cnt = 0u;
    if (!out_modes || max_modes == 0u)
        return 0u;

    for (uint32_t i = 0u; i < 9u; i++) {
        const struct VbeVirtModeInfo *sm = &g_std_vbe_modes[i];
        if (hw_vbe_mode_compatible(sm->w, sm->h, sm->bpp, sm->is_555))
            cnt = append_unique_mode(out_modes, cnt, max_modes, sm->mode);
    }
    for (uint32_t i = 0u; i < g_vbe_cached_cnt; i++) {
        const struct VbeCachedMode *cm = &g_vbe_cache[i];
        if (hw_vbe_mode_compatible(cm->w, cm->h, cm->bpp, cm->is_555))
            cnt = append_unique_mode(out_modes, cnt, max_modes, cm->mode);
    }
    for (uint32_t i = 0u; i < g_vbe_raw_cnt; i++) {
        cnt = append_unique_mode(out_modes, cnt, max_modes, g_vbe_modes[i]);
    }
    return cnt;
}

int hw_can_switch_in_place(void) {
    if (!g_vbe_probed || !g_vbe_session_active || !g_lfb || g_active_vbe_mode == 0u)
        return 0;
    uint8_t target_backend = resolve_target_backend();
    uint16_t best_mode = 0u;
    uint32_t best_w = 0u, best_h = 0u, best_pitch = 0u, best_phys = 0u;
    uint8_t  best_bpp = 16u, best_is555 = 0u;
    if (select_best_vbe_mode(target_backend, eff_bound_w(), eff_bound_h(),
                             &best_mode, &best_w, &best_h, &best_pitch, &best_phys,
                             &best_bpp, &best_is555) != 0)
        return 0;
    return (best_mode == g_active_vbe_mode && best_phys == g_lfb_phys) ? 1 : 0;
}

int hw_switch_in_place(void) {
    if (!hw_can_switch_in_place())
        return -1;
    uint8_t target_backend = resolve_target_backend();
    const struct DisplayBackendOps *target_ops = find_backend(target_backend);
    if (!target_ops)
        return -1;
    if (target_ops->prepare) {
        int merr = target_ops->prepare();
        if (merr != 0)
            return merr;
    }

    uint16_t best_mode = 0u;
    uint32_t best_w = 0u, best_h = 0u, best_pitch = 0u, best_phys = 0u;
    uint8_t  best_bpp = 16u, best_is555 = 0u;
    int serr = select_best_vbe_mode(target_backend, eff_bound_w(), eff_bound_h(),
                                    &best_mode, &best_w, &best_h, &best_pitch, &best_phys,
                                    &best_bpp, &best_is555);
    if (serr != 0)
        return serr;

    uint32_t map_bytes = 0u, s2_b0 = 0u, s2_b1 = 0u, s2_cap = 0u, s2_avail = 0u;
    compute_lfb_layout(target_backend, best_pitch, best_h, best_phys,
                       &map_bytes, &s2_b0, &s2_b1, &s2_cap, &s2_avail);

    int lerr = hw_map_lfb(best_phys, map_bytes);
    if (lerr != 0)
        return lerr;

    const struct DisplayBackendOps *prev_ops = active_backend_ops();
    uint8_t prev_backend = prev_ops->id;
    if (g_sec_stream_on && target_backend != prev_backend)
        hw_disable_sec_stream();
    if (target_backend != prev_backend && prev_ops->leave_mode)
        prev_ops->leave_mode();

    clear_primary_lfb(best_pitch, best_h);

    g_active_backend = target_backend;
    g_panel_w        = best_w;
    g_panel_h        = best_h;
    g_lfb_pitch      = best_pitch;
    g_active_vbe_bpp = best_bpp;
    g_pixel_555      = target_ops->caps.overlay_always_565 ? 0u : best_is555;
    g_s2_buf_off[0]  = s2_b0;
    g_s2_buf_off[1]  = s2_b1;
    g_s2_buf_cap     = s2_cap;
    g_s2_avail_bytes = s2_avail;

    if (target_backend != prev_backend && target_ops->enter_mode)
        target_ops->enter_mode(best_w, best_h, best_bpp);
    return 0;
}

void hw_leave_display_mode(void) {
    if (g_sec_stream_on)
        hw_disable_sec_stream();
    const struct DisplayBackendOps *act_ops = active_backend_ops();
    if (act_ops->leave_mode)
        act_ops->leave_mode();
    g_vbe_session_active = 0u;
    g_active_vbe_mode = 0u;
}

/*
 * Program the active hardware overlay into destination `(dst_x, dst_y, dst_w, dst_h)`.
 */
void hw_set_sec_stream_rect(uint32_t src_w, uint32_t src_h, uint32_t dst_x, uint32_t dst_y,
                            uint32_t dst_w, uint32_t dst_h, uint32_t fb_off, int interp_en) {
    if (!src_w || !src_h || !dst_w || !dst_h)
        return;

    const struct DisplayBackendOps *act_ops = active_backend_ops();
    if (!act_ops->caps.is_overlay || !act_ops->set_overlay_rect)
        return;
    if (act_ops->is_found && !act_ops->is_found())
        return;

    uint8_t sb = scaler_is_single_buffered();
    uint32_t b0 = g_s2_buf_off[0];
    uint32_t b1 = sb ? b0 : g_s2_buf_off[1];
    uint8_t cur_buf = (!sb && fb_off == b1 && b1 != b0) ? 1u : 0u;
    act_ops->set_overlay_rect(src_w, src_h, dst_x, dst_y, dst_w, dst_h,
                              b0, b1, cur_buf, interp_en);
    g_sec_stream_on = 1u;
    g_apply_count++;
}

void hw_flip_sec_stream(uint32_t fb_off) {
    const struct DisplayBackendOps *act_ops = active_backend_ops();
    if (act_ops->flip)
        act_ops->flip(fb_off);
}

void hw_disable_sec_stream(void) {
    if (!g_sec_stream_on)
        return;
    const struct DisplayBackendOps *act_ops = active_backend_ops();
    if (act_ops->disable_overlay)
        act_ops->disable_overlay();
    g_sec_stream_on = 0u;
}

const struct HwOverlayCaps *hw_get_overlay_caps(void) {
    return &active_backend_ops()->caps;
}

int hw_is_overlay_backend(void) {
    return active_backend_ops()->caps.is_overlay ? 1 : 0;
}

int hw_is_lfb_wc(void) {
    return (g_lfb_wc_mapped != 0u) ? 1 : 0;
}

int hw_primary_uses_dac(void) {
    return (g_active_vbe_bpp == 8u) ? 1 : 0;
}

uint32_t hw_align_overlay_pitch(uint32_t width_px) {
    uint32_t align = active_backend_ops()->caps.pitch_align_bytes;
    uint32_t mask = (align > 2u) ? (align - 1u) : 1u;
    return ((width_px * 2u) + mask) & ~mask;
}

uint8_t hw_get_active_backend(void) {
    return g_active_backend;
}

uint8_t hw_get_cfg_scalers(void) {
    return (uint8_t)(g_cfg_scalers | SCALER_BIT_NN);
}

uint8_t hw_get_eff_simd_level(void) {
    uint8_t eff = (g_cfg_simd & SIMD_CAP_MMX) ? (uint8_t)(g_cfg_simd & g_hw_simd_caps) : 0u;
    if (eff & SIMD_CAP_MMX2)
        return SIMD_LEVEL_MMX2;
    if (eff & SIMD_CAP_MMX)
        return SIMD_LEVEL_MMX;
    return SIMD_LEVEL_SCALAR;
}

uint32_t hw_get_panel_w(void) {
    return g_panel_w;
}

uint32_t hw_get_panel_h(void) {
    return g_panel_h;
}

uint32_t hw_get_lfb_pitch(void) {
    return g_lfb_pitch;
}

uint32_t hw_get_s2_buf_off(uint8_t buf_idx) {
    return g_s2_buf_off[buf_idx & 1u];
}

uint32_t hw_get_s2_buf_cap(void) {
    return g_s2_buf_cap;
}

uint32_t hw_get_s2_avail_bytes(void) {
    return g_s2_avail_bytes;
}

/* --- Dynamic Virtualization Hook Management --- */

int hw_install_virt_hooks(void) {
    for (int i = 0; i < 35; i++) {
        if ((g_io_installed_mask & (1ULL << i)) == 0ULL) {
            if (vmm_install_io_handler(g_vga_ports[i], (void *)jlm_io_stub) < 0) {
                hw_remove_virt_hooks();
                return -10;
            }
            g_io_installed_mask |= (1ULL << i);
        }
    }
    if (!g_int08_hooked) {
        if (vmm_hook_v86_int_chain(0x08u, (void *)jlm_int08_hook_entry) < 0) {
            hw_remove_virt_hooks();
            return -11;
        }
        g_int08_hooked = 1u;
    }
    if (!g_int16_hooked) {
        if (vmm_hook_v86_int_chain(0x16u, (void *)jlm_int16_hook_entry) < 0) {
            hw_remove_virt_hooks();
            return -12;
        }
        g_int16_hooked = 1u;
    }
    if (!g_pf_hooked) {
        if (vmm_hook_v86_fault(14u, (void *)jlm_pf_hook_entry) < 0) {
            hw_remove_virt_hooks();
            return -13;
        }
        g_pf_hooked = 1u;
    }
    if (!g_int33_hooked) {
        if (vmm_hook_v86_int_chain(0x33u, (void *)jlm_int33_hook_entry) == 0)
            g_int33_hooked = 1u;
    }
    return 0;
}

void hw_remove_virt_hooks(void) {
    if (g_int33_hooked) {
        vmm_unhook_v86_int_chain(0x33u, (void *)jlm_int33_hook_entry);
        g_int33_hooked = 0u;
    }
    if (g_pf_hooked) {
        vmm_unhook_v86_fault(14u, (void *)jlm_pf_hook_entry);
        g_pf_hooked = 0u;
    }
    if (g_int16_hooked) {
        vmm_unhook_v86_int_chain(0x16u, (void *)jlm_int16_hook_entry);
        g_int16_hooked = 0u;
    }
    if (g_int08_hooked) {
        vmm_unhook_v86_int_chain(0x08u, (void *)jlm_int08_hook_entry);
        g_int08_hooked = 0u;
    }
    for (int i = 0; i < 35; i++) {
        if (g_io_installed_mask & (1ULL << i))
            vmm_remove_io_handler(g_vga_ports[i]);
    }
    g_io_installed_mask = 0ULL;
}

/* --- JLM Hooks & Handlers --- */

int jlm_int10_c(struct Client_Reg_Struc *pcl) {
    if (g_in_internal_int10)
        return 0;
    g_trap_count++;
    return vv_int10_handler(pcl);
}

int jlm_int10_v86_cb_c(struct Client_Reg_Struc *pcl) {
    if (!g_in_internal_int10) {
        g_trap_count++;
        if (vv_int10_handler(pcl))
            return 1;
    }
    pcl->Client_CS  = (uint16_t)(g_orig_ivt10 >> 16);
    pcl->Client_EIP = (uint32_t)(g_orig_ivt10 & 0xFFFFu);
    return 0;
}

void jlm_int08_c(struct Client_Reg_Struc *pcl) {
    (void)pcl;
    if (g_in_internal_int10)
        return;
    vv_on_tick();
}

void jlm_int08_v86_cb_c(struct Client_Reg_Struc *pcl) {
    if (!g_in_internal_int10)
        vv_on_tick_ivt08();
    pcl->Client_CS  = (uint16_t)(g_orig_ivt08 >> 16);
    pcl->Client_EIP = (uint32_t)(g_orig_ivt08 & 0xFFFFu);
}

void jlm_int16_c(struct Client_Reg_Struc *pcl) {
    if (g_in_internal_int10)
        return;
    vv_on_int16(pcl);
}

void jlm_int67_c(struct Client_Reg_Struc *pcl) {
    if (g_in_internal_int10)
        return;
    vv_on_vcpi(pcl);
}

void jlm_int67_v86_cb_c(struct Client_Reg_Struc *pcl) {
    if (!g_in_internal_int10)
        vv_on_vcpi(pcl);
    pcl->Client_CS  = (uint16_t)(g_orig_ivt67 >> 16);
    pcl->Client_EIP = (uint32_t)(g_orig_ivt67 & 0xFFFFu);
}

void jlm_int33_c(struct Client_Reg_Struc *pcl) {
    if (g_in_internal_int10)
        return;
    vv_on_int33(pcl);
}

void jlm_vbe_winfunc_c(struct Client_Reg_Struc *pcl) {
    vv_vbe_bank_switch(pcl);
}

int jlm_pf_c(struct Client_Reg_Struc *pcl, uint32_t cr2) {
    return vv_pf_handler(pcl, cr2);
}

int jlm_io_handle_c(struct Client_Reg_Struc *pcl, uint32_t io_type, uint16_t port, uint32_t *val_inout) {
    if (g_in_internal_int10)
        return 0;
    g_trap_count++;
    return vv_io_handler(pcl, io_type, port, val_inout);
}

/*
 * Real-mode / V86 control API handler (INT 2Fh AX=1684h BX=0x6668 far-call entry).
 * Commands in AL:
 *   0x00 = STATUS         : compatibility status bitmask + BAR0 + S3 regs
 *   0x01 = ON             : activate virtualized scaling immediately
 *   0x02 = OFF            : deactivate scaling and restore native BIOS video mode
 *   0x03 = LB1610         : enable 16:10 letterboxing for 200/400-line modes
 *   0x04 = NOLB1610       : use 4:3 framing
 *   0x05 = APPLY          : re-apply scaler/stream geometry (or activate if enabled)
 *   0x06 = GET_EXT_STATUS : extended backend, scaler, SIMD, panel, VBE, & viewport info
 *   0x07 = SET_CONFIG     : update backend, scaler mask, SIMD mask, & MAXW/MAXH bounds
 *   0x09 = DBG            : read diagnostic snapshot pair `EBX=idx` -> `EBX=a, ECX=b`
 *   0x0A = GET_VERSION    : return API magic/version, packed semver, and version string
 */
static void install_int67_hook(struct Client_Reg_Struc *pcl, int allow_dos_alloc);

void jlm_v86_api_c(struct Client_Reg_Struc *pcl) {
    uint8_t cmd = (uint8_t)(pcl->Client_EAX & 0xFFu);
    if ((g_int67_mode == 0u || g_int67_mode == 1u) && !g_int67_upgrade_tried) {
        g_int67_upgrade_tried = 1u;
        if (g_int67_mode == 1u) {
            vmm_unhook_v86_int_chain(0x67u, (void *)jlm_int67_hook_entry);
            g_int67_mode = 0u;
        }
        install_int67_hook(pcl, 1);
    }
    if (cmd != 0x09u && g_cfg_vbe_virt && g_vbe_pm_seg == 0u)
        (void)alloc_vbe_pm_dos_buf(pcl);
    switch (cmd) {
    case 0x00u: {
        uint32_t st_eax = (g_scaling_enabled ? 1u : 0u)
                        | (g_lb1610_mode ? 2u : 0u)
                        | (vv_is_active() ? 8u : 0u);
        for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
            const struct DisplayBackendOps *b = g_backends[i];
            if (b->status_found_bit && (!b->is_found || b->is_found()))
                st_eax |= b->status_found_bit;
        }
        pcl->Client_EAX = st_eax;
        pcl->Client_EBX = g_bar0_phys;
        pcl->Client_ECX = g_apply_count;
        pcl->Client_EDX = g_trap_count;

        const struct DisplayBackendOps *act_ops = active_backend_ops();
        const struct DisplayBackendOps *st_ops = act_ops->get_status_regs ? act_ops : primary_hw_backend();
        if (st_ops && st_ops->get_status_regs && (!st_ops->is_found || st_ops->is_found())) {
            uint32_t esi = 0u, edi = 0u, ebp = 0u;
            st_ops->get_status_regs(&esi, &edi, &ebp);
            pcl->Client_ESI = esi;
            pcl->Client_EDI = edi;
            pcl->Client_EBP = ebp;
        } else {
            pcl->Client_ESI = 0u;
            pcl->Client_EDI = 0u;
            pcl->Client_EBP = 0u;
        }
        break;
    }
    case 0x01u: {
        int err = vv_activate(pcl);
        if (err == 0) {
            g_scaling_enabled = 1u;
            pcl->Client_EAX = 0u;
        } else {
            pcl->Client_EAX = (uint32_t)err;
        }
        break;
    }
    case 0x02u:
        g_scaling_enabled = 0u;
        vv_deactivate(pcl, 1);
        pcl->Client_EAX = 0u;
        break;
    case 0x03u:
        g_lb1610_mode = 1u;
        vv_set_lb1610_mode();
        pcl->Client_EAX = 0u;
        break;
    case 0x04u:
        g_lb1610_mode = 0u;
        vv_set_lb1610_mode();
        pcl->Client_EAX = 0u;
        break;
    case 0x05u:
        if (vv_is_active()) {
            vv_set_lb1610_mode();
            pcl->Client_EAX = 0u;
        } else if (g_scaling_enabled) {
            pcl->Client_EAX = (uint32_t)vv_activate(pcl);
        } else {
            pcl->Client_EAX = 0u;
        }
        break;
    case 0x06u: {
        uint32_t dst_w = 0u, dst_h = 0u;
        scaler_get_dst_rect(0, 0, &dst_w, &dst_h);
        uint8_t shown_backend = vv_is_active() ? g_active_backend : g_cfg_backend;
        uint8_t wc_ok = (g_pat_wc_active && vv_get_pte_map() != 0 &&
                         (!vv_is_active() || g_lfb_wc_mapped)) ? 1u : 0u;
        uint32_t vram_128k = g_vbe_probed ? (g_usable_vram_bytes >> 17) : 0u;
        if (vram_128k > 127u) vram_128k = 127u;
        const struct DisplayBackendOps *sav_ops   = find_backend(BACKEND_SAVAGE_IX_S2);
        const struct DisplayBackendOps *hiqv_ops  = find_backend(BACKEND_CT_HIQV);
        const struct DisplayBackendOps *shown_ops = find_backend(shown_backend);
        uint8_t s3_fp_on   = (sav_ops && sav_ops->get_panel_w && sav_ops->get_panel_w() != 0u) ? 1u : 0u;
        uint8_t hiqv_fp_on = (hiqv_ops && hiqv_ops->get_panel_w && hiqv_ops->get_panel_w() != 0u) ? 1u : 0u;
        uint8_t hw_fp      = (hw_panel_w_any() != 0u) ? 1u : 0u;
        uint8_t max_ovrd   = (g_cfg_maxw != 0u || g_cfg_maxh != 0u) ? 1u : 0u;
        pcl->Client_EAX = ((g_cfg_backend == BACKEND_CPU) ? 1u : 0u)
                        | ((shown_backend == BACKEND_CPU) ? 2u : 0u)
                        | (((uint32_t)(g_cfg_scalers & 0x1Fu)) << 2)
                        | ((g_cfg_simd & SIMD_CAP_MMX) ? (1u << 7) : 0u)
                        | ((g_cfg_simd & SIMD_CAP_MMX2) ? (1u << 8) : 0u)
                        | ((g_hw_simd_caps & SIMD_CAP_MMX) ? (1u << 9) : 0u)
                        | ((g_hw_simd_caps & SIMD_CAP_MMX2) ? (1u << 10) : 0u)
                        | (wc_ok ? (1u << 11) : 0u)
                        | (((uint32_t)(scaler_get_active_kind() & 7u)) << 12)
                        | (((uint32_t)(hw_get_eff_simd_level() & 3u)) << 16)
                        | (s3_fp_on ? (1u << 18) : 0u)
                        | (g_pixel_555 ? (1u << 19) : 0u)
                        | (((uint32_t)(g_cfg_backend & 3u)) << 20)
                        | (((uint32_t)(shown_backend & 3u)) << 22)
                        | (hiqv_fp_on ? (1u << 24) : 0u)
                        | (vram_128k << 25);
        pcl->Client_EBX = (g_panel_w << 16) | (g_panel_h & 0xFFFFu);
        pcl->Client_ECX = (eff_bound_w() << 16) | (eff_bound_h() & 0xFFFFu);
        pcl->Client_EDX = ((uint32_t)g_active_vbe_mode << 16) | (uint32_t)g_active_vbe_bpp;
        pcl->Client_ESI = g_lfb_phys ? g_lfb_phys : g_bar0_phys;
        pcl->Client_EDI = (dst_w << 16) | (dst_h & 0xFFFFu);
        pcl->Client_EBP = S3_EXT_EBP_MAGIC
                        | ((uint32_t)(g_cfg_backend & 0x0Fu))
                        | (((uint32_t)(shown_backend & 0x0Fu)) << 4)
                        | ((shown_ops && shown_ops->caps.is_overlay) ? S3_EXT_EBP_HW_OVERLAY : 0u)
                        | (hw_fp ? S3_EXT_EBP_HW_FP : 0u)
                        | (max_ovrd ? S3_EXT_EBP_MAX_OVRD : 0u)
                        | (scaler_is_single_buffered() ? S3_EXT_EBP_SINGLE_BUF : 0u)
                        | (g_cfg_vsync70 ? S3_EXT_EBP_VSYNC70 : 0u);
        break;
    }
    case 0x07u: {
        uint32_t fl = pcl->Client_EBX;
        uint8_t new_backend = (fl & S3_CFG_FLAG_AUTO_BACKEND)
                            ? default_hw_backend()
                            : s3_unpack_cfg_backend(fl);
        const struct DisplayBackendOps *req_ops = find_backend(new_backend);
        if (!req_ops || (req_ops->is_found && !req_ops->is_found())) {
            pcl->Client_EAX = 0xDEAD0002u;
            break;
        }
        uint8_t new_scalers = (uint8_t)(((fl >> 1) & 0x1Fu) | SCALER_BIT_NN);
        uint8_t new_simd    = (uint8_t)(((fl & (1u << 6)) ? SIMD_CAP_MMX : 0u) |
                                        ((fl & (1u << 7)) ? SIMD_CAP_MMX2 : 0u));
        int need_reenter = (new_backend != g_cfg_backend)
                        || (vv_is_active() && new_backend != g_active_backend);
        if (fl & (1u << 8)) {
            uint16_t nw = (uint16_t)(pcl->Client_ECX >> 16);
            uint16_t nh = (uint16_t)(pcl->Client_ECX & 0xFFFFu);
            if (nw >= S3_MIN_MAXW && nw <= S3_MAX_MAXW &&
                nh >= S3_MIN_MAXH && nh <= S3_MAX_MAXH) {
                if (nw != g_cfg_maxw || nh != g_cfg_maxh)
                    need_reenter = 1;
                g_cfg_maxw = nw;
                g_cfg_maxh = nh;
            }
        }
        g_cfg_backend = new_backend;
        g_cfg_scalers = new_scalers;
        g_cfg_simd    = new_simd;
        if (fl & (1u << 12)) {
            g_cfg_vbe_virt = (fl & (1u << 13)) ? 1u : 0u;
            if (g_cfg_vbe_virt)
                hw_ensure_vbe_ready(pcl);
        }
        if (fl & S3_CFG_FLAG_SET_VSYNC70) {
            uint8_t nv = (fl & S3_CFG_FLAG_VSYNC70_ON) ? 1u : 0u;
            if (nv != g_cfg_vsync70) {
                g_cfg_vsync70 = nv;
                vv_reset_vsync70();
            }
        }

        if (vv_is_active()) {
            if (need_reenter) {
                pcl->Client_EAX = (uint32_t)vv_reconfigure_display(pcl);
            } else {
                vv_refresh_scaler();
                pcl->Client_EAX = 0u;
            }
        } else {
            pcl->Client_EAX = 0u;
        }
        break;
    }
    case 0x08u:
        vv_get_vbe_status(&pcl->Client_EAX, &pcl->Client_EBX, &pcl->Client_ECX,
                          &pcl->Client_EDX, &pcl->Client_ESI, &pcl->Client_EDI);
        break;
    case 0x09u: {
        uint32_t a = 0u, b = 0u;
        if (pcl->Client_EBX >= 28u && pcl->Client_EBX <= 31u) {
            const struct DisplayBackendOps *act = active_backend_ops();
            const struct DisplayBackendOps *dbg_ops = act->get_dbg ? act : 0;
            if (!dbg_ops) {
                for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
                    if ((!g_backends[i]->is_found || g_backends[i]->is_found()) &&
                        g_backends[i]->get_dbg) {
                        dbg_ops = g_backends[i];
                        break;
                    }
                }
            }
            if (dbg_ops)
                dbg_ops->get_dbg(pcl->Client_EBX - 28u, &a, &b);
        } else if (pcl->Client_EBX >= 32u && pcl->Client_EBX <= 35u) {
            vv_get_vbe_dbg(pcl->Client_EBX - 32u, &a, &b);
        } else {
            vv_get_dbg(pcl->Client_EBX, &a, &b);
        }
        pcl->Client_EBX = a;
        pcl->Client_ECX = b;
        break;
    }
    case 0x0Au: {
        pcl->Client_EAX = S3_VER_API_MAGIC | (S3_API_VERSION & 0xFFFFu);
        pcl->Client_EBX = s3_pack_ver_u32(S3_VER_MAJOR, S3_VER_MINOR, S3_VER_PATCH);
        s3_ver_pack_str(S3_VER_STR, &pcl->Client_ECX, &pcl->Client_EDX,
                        &pcl->Client_ESI, &pcl->Client_EDI);
        break;
    }
    default:
        break;
    }
}

/* --- JLM Lifecycle (DllMain) --- */

static void apply_jload_cmdline(const char *cmd) {
    struct S3CmdActions act;
    s3p_parse_cmdline(cmd, 256u, 1, &act);
    if (act.act_enable >= 0)
        g_scaling_enabled = (uint8_t)act.act_enable;
    if (act.act_lb1610 >= 0)
        g_lb1610_mode = (uint8_t)act.act_lb1610;
    if (act.act_vbe >= 0)
        g_cfg_vbe_virt = (uint8_t)act.act_vbe;
    if (act.act_vsync70 >= 0)
        g_cfg_vsync70 = (uint8_t)act.act_vsync70;
    if (act.set_backend == BACKEND_AUTO)
        g_cfg_backend = default_hw_backend();
    else if (act.set_backend >= 0)
        g_cfg_backend = (uint8_t)act.set_backend;
    g_cfg_scalers = (uint8_t)(((g_cfg_scalers & ~act.scaler_clr_mask) | act.scaler_set_mask) | SCALER_BIT_NN);
    g_cfg_simd    = (uint8_t)((g_cfg_simd & ~act.simd_clr_mask) | act.simd_set_mask);
    if (act.set_maxw)
        g_cfg_maxw = act.maxw;
    if (act.set_maxh)
        g_cfg_maxh = act.maxh;
}

static int can_install_ivt67_cb(uint32_t orig67, uint32_t cb67) {
    if (cb67 == 0u || orig67 == 0u || cb67 == orig67)
        return 0;
    uint32_t oseg = orig67 >> 16;
    uint32_t cseg = cb67 >> 16;
    if (oseg < 0x0050u || cseg < 0x0050u)
        return 0;
    if (oseg == cseg)
        return 1;
    uint32_t olin = (oseg << 4) + 0x0Au;
    uint32_t clin = (cseg << 4) + 0x0Au;
    volatile uint32_t *pt = vv_get_pte_map();
    if (pt) {
        if ((pt[olin >> 12] & 0x01u) == 0u || (pt[(olin + 7u) >> 12] & 0x01u) == 0u ||
            (pt[clin >> 12] & 0x01u) == 0u || (pt[(clin + 7u) >> 12] & 0x01u) == 0u)
            return 0;
    }
    const volatile uint8_t *osig = (const volatile uint8_t *)jlm_lin_ptr(olin);
    const volatile uint8_t *csig = (const volatile uint8_t *)jlm_lin_ptr(clin);
    if (osig[0] != 'E' || osig[1] != 'M' || osig[2] != 'M')
        return 0;
    for (uint32_t i = 0u; i < 8u; i++) {
        if (osig[i] != csig[i])
            return 0;
    }
    return 1;
}

static int exec_dos_int21(struct Client_Reg_Struc *pcl, uint16_t ax, uint16_t bx, uint16_t es,
                          uint16_t *out_ax, uint16_t *out_bx, uint16_t *out_es) {
    if (!pcl)
        return -1;
    uint8_t saved[96];
    g_in_internal_int10 = 1u;
    vmm_save_client_state(pcl, saved);
    vmm_begin_nest_exec(pcl);
    pcl->Client_EAX = (uint32_t)ax;
    pcl->Client_EBX = (uint32_t)bx;
    pcl->Client_ES  = es;
    vmm_exec_int(0x21u, pcl);
    uint32_t flags = pcl->Client_EFlags;
    if (out_ax) *out_ax = (uint16_t)(pcl->Client_EAX & 0xFFFFu);
    if (out_bx) *out_bx = (uint16_t)(pcl->Client_EBX & 0xFFFFu);
    if (out_es) *out_es = pcl->Client_ES;
    vmm_end_nest_exec(pcl);
    vmm_restore_client_state(pcl, saved);
    g_in_internal_int10 = 0u;
    return (flags & 1u) ? -1 : 0;
}

static int dos_indos_is_zero(struct Client_Reg_Struc *pcl) {
    uint16_t ibx = 0u, ies = 0u;
    if (exec_dos_int21(pcl, 0x3400u, 0u, 0u, 0, &ibx, &ies) != 0)
        return 0;
    uint32_t indos_lin = ((uint32_t)ies << 4) + (uint32_t)ibx;
    if (indos_lin < 0x00000500u || indos_lin > 0x000FFFFFu)
        return 0;
    volatile uint32_t *ptes = vv_get_pte_map();
    if (ptes && (ptes[indos_lin >> 12] & 0x01u) == 0u)
        return 0;
    if (*(const volatile uint8_t *)jlm_lin_ptr(indos_lin) != 0u)
        return 0;
    uint16_t psp = 0u;
    if (exec_dos_int21(pcl, 0x6200u, 0u, 0u, 0, &psp, 0) != 0 || psp < 0x0050u)
        return 0;
    return 1;
}

/*
 * Allocate a small resident DOS UMB (or low-RAM fallback) block tagged with
 * system MCB owner 0x0008 so V86 stubs and VBE PM tables persist until JLOAD -u.
 */
static uint16_t alloc_dos_umb_block(struct Client_Reg_Struc *pcl, uint16_t paragraphs, const char *name8) {
    if (!pcl || paragraphs == 0u || !dos_indos_is_zero(pcl))
        return 0u;

    uint16_t old_strat = 0u, old_umb = 0u;
    if (exec_dos_int21(pcl, 0x5800u, 0u, 0u, &old_strat, 0, 0) != 0)
        return 0u;
    int umb_ok = (exec_dos_int21(pcl, 0x5802u, 0u, 0u, &old_umb, 0, 0) == 0) ? 1 : 0;
    old_umb &= 0x00FFu;

    if (umb_ok)
        (void)exec_dos_int21(pcl, 0x5803u, 1u, 0u, 0, 0, 0);
    (void)exec_dos_int21(pcl, 0x5801u, 0x0081u, 0u, 0, 0, 0);

    uint16_t seg = 0u;
    int alloc_rc = exec_dos_int21(pcl, 0x4800u, paragraphs, 0u, &seg, 0, 0);

    if (umb_ok)
        (void)exec_dos_int21(pcl, 0x5803u, old_umb, 0u, 0, 0, 0);
    (void)exec_dos_int21(pcl, 0x5801u, old_strat, 0u, 0, 0, 0);

    uint32_t byte_len = (uint32_t)paragraphs << 4;
    if (alloc_rc != 0 || seg < 0x0050u || seg > (uint16_t)(0xFFFFu - paragraphs))
        return 0u;

    uint32_t mcb_lin = ((uint32_t)(seg - 1u)) << 4;
    uint32_t buf_lin = (uint32_t)seg << 4;
    volatile uint32_t *ptes = vv_get_pte_map();
    if (ptes && ((ptes[mcb_lin >> 12] & 0x01u) == 0u || (ptes[(mcb_lin + 15u) >> 12] & 0x01u) == 0u ||
                 (ptes[buf_lin >> 12] & 0x01u) == 0u ||
                 (ptes[(buf_lin + byte_len - 1u) >> 12] & 0x01u) == 0u)) {
        (void)exec_dos_int21(pcl, 0x4900u, 0u, seg, 0, 0, 0);
        return 0u;
    }

    volatile uint8_t *mcb = (volatile uint8_t *)jlm_lin_ptr(mcb_lin);
    if ((mcb[0] != 'M' && mcb[0] != 'Z') || read_u16_le(mcb + 3u) < paragraphs) {
        (void)exec_dos_int21(pcl, 0x4900u, 0u, seg, 0, 0, 0);
        return 0u;
    }

    mcb[1] = 0x08u;
    mcb[2] = 0x00u;
    for (uint32_t i = 0u; i < 8u; i++)
        mcb[8u + i] = (uint8_t)name8[i];
    return seg;
}

static void free_dos_umb_block(struct Client_Reg_Struc *pcl, uint16_t *pseg, const char *name8) {
    uint16_t seg = *pseg;
    *pseg = 0u;
    if (seg == 0u || !pcl || !dos_indos_is_zero(pcl))
        return;
    uint32_t mcb_lin = ((uint32_t)(seg - 1u)) << 4;
    volatile uint32_t *ptes = vv_get_pte_map();
    if (!ptes || ((ptes[mcb_lin >> 12] & 0x01u) != 0u && (ptes[(mcb_lin + 15u) >> 12] & 0x01u) != 0u)) {
        const volatile uint8_t *mcb = (const volatile uint8_t *)jlm_lin_ptr(mcb_lin);
        int name_ok = 1;
        for (uint32_t i = 0u; i < 8u; i++) {
            if (mcb[8u + i] != (uint8_t)name8[i]) {
                name_ok = 0;
                break;
            }
        }
        if ((mcb[0] == 'M' || mcb[0] == 'Z') && read_u16_le(mcb + 1u) == 0x0008u && name_ok)
            (void)exec_dos_int21(pcl, 0x4900u, 0u, seg, 0, 0, 0);
    }
}

static uint16_t alloc_ivt67_dos_stub(struct Client_Reg_Struc *pcl, uint32_t orig67, uint32_t cb67) {
    if (!pcl || orig67 == 0u || cb67 == 0u)
        return 0u;
    uint32_t oseg = orig67 >> 16;
    if (oseg < 0x0050u)
        return 0u;
    uint32_t olin = (oseg << 4) + 0x0Au;
    volatile uint32_t *ptes = vv_get_pte_map();
    if (ptes && ((ptes[olin >> 12] & 0x01u) == 0u || (ptes[(olin + 7u) >> 12] & 0x01u) == 0u))
        return 0u;

    static const char k_mcb_name[8] = { 'S', '3', 'S', '2', 'I', '6', '7', 0 };
    uint16_t stub_seg = alloc_dos_umb_block(pcl, 2u, k_mcb_name);
    if (stub_seg == 0u)
        return 0u;

    volatile uint8_t *stub = (volatile uint8_t *)jlm_lin_ptr((uint32_t)stub_seg << 4);
    const volatile uint8_t *osig = (const volatile uint8_t *)jlm_lin_ptr(olin);
    for (uint32_t i = 0u; i < 4u; i++)
        stub[i] = 0xFFu;
    stub[0x04u] = 0x00u;
    stub[0x05u] = 0x80u;
    for (uint32_t i = 0x06u; i < 0x0Au; i++)
        stub[i] = 0x00u;
    for (uint32_t i = 0u; i < 8u; i++)
        stub[0x0Au + i] = osig[i];
    stub[0x12u] = 0xEAu;
    stub[0x13u] = (uint8_t)(cb67 & 0xFFu);
    stub[0x14u] = (uint8_t)((cb67 >> 8) & 0xFFu);
    stub[0x15u] = (uint8_t)((cb67 >> 16) & 0xFFu);
    stub[0x16u] = (uint8_t)((cb67 >> 24) & 0xFFu);
    stub[0x17u] = 0xCFu;
    for (uint32_t i = 0x18u; i < 0x20u; i++)
        stub[i] = 0x00u;
    return stub_seg;
}

static void free_ivt67_dos_stub(struct Client_Reg_Struc *pcl) {
    static const char k_mcb_name[8] = { 'S', '3', 'S', '2', 'I', '6', '7', 0 };
    free_dos_umb_block(pcl, &g_ivt67_stub_seg, k_mcb_name);
}

static uint16_t alloc_vbe_pm_dos_buf(struct Client_Reg_Struc *pcl) {
    if (g_vbe_pm_seg != 0u)
        return g_vbe_pm_seg;
    uint32_t tbl_len = (uint32_t)(vbe_pm_table_end - vbe_pm_table_start);
    if (tbl_len < 8u || tbl_len > 256u)
        return 0u;

    static const char k_vpm_name[8] = { 'S', '3', 'S', '2', 'V', 'P', 'M', 0 };
    uint16_t seg = alloc_dos_umb_block(pcl, 16u, k_vpm_name);
    if (seg == 0u)
        return 0u;

    volatile uint8_t *dst = (volatile uint8_t *)jlm_lin_ptr((uint32_t)seg << 4);
    for (uint32_t i = 0u; i < tbl_len; i++)
        dst[i] = vbe_pm_table_start[i];
    for (uint32_t i = tbl_len; i < 256u; i++)
        dst[i] = 0u;
    g_vbe_pm_seg = seg;
    g_vbe_pm_len = (uint16_t)tbl_len;
    return seg;
}

static void free_vbe_pm_dos_buf(struct Client_Reg_Struc *pcl) {
    static const char k_vpm_name[8] = { 'S', '3', 'S', '2', 'V', 'P', 'M', 0 };
    g_vbe_pm_len = 0u;
    free_dos_umb_block(pcl, &g_vbe_pm_seg, k_vpm_name);
}

static void install_int67_hook(struct Client_Reg_Struc *pcl, int allow_dos_alloc) {
    uint32_t orig67 = ivt_read32(0x19Cu);
    g_diag_orig67 = orig67;
    uint32_t cb67 = vmm_allocate_v86_call_back((void *)jlm_int67_v86_cb, 0u);
    g_diag_cb67 = cb67;

    if (can_install_ivt67_cb(orig67, cb67)) {
        uint32_t fl = irq_save_cli();
        g_orig_ivt67     = orig67;
        g_ivt67_cb_csip  = cb67;
        g_ivt67_stub_seg = 0u;
        g_ivt67_vec      = cb67;
        ivt_write32(0x19Cu, cb67);
        irq_restore(fl);
        g_int67_mode = 2u;
        return;
    }

    if (allow_dos_alloc && cb67 != 0u && orig67 != 0u && pcl != 0) {
        uint16_t stub_seg = alloc_ivt67_dos_stub(pcl, orig67, cb67);
        if (stub_seg != 0u) {
            uint32_t vec = ((uint32_t)stub_seg << 16) | 0x0012u;
            uint32_t fl = irq_save_cli();
            g_orig_ivt67     = orig67;
            g_ivt67_cb_csip  = cb67;
            g_ivt67_stub_seg = stub_seg;
            g_ivt67_vec      = vec;
            ivt_write32(0x19Cu, vec);
            irq_restore(fl);
            g_int67_mode = 3u;
            return;
        }
    }

    if (cb67 != 0u)
        vmm_free_v86_call_back(cb67);
    if (vmm_hook_v86_int_chain(0x67u, (void *)jlm_int67_hook_entry) == 0)
        g_int67_mode = 1u;
}

static void cleanup_all(int force_ivt_restore) {
    hw_remove_virt_hooks();
    if (g_int67_mode == 2u || g_int67_mode == 3u) {
        uint32_t fl = irq_save_cli();
        if (g_orig_ivt67 != 0u &&
            (force_ivt_restore || ivt_read32(0x19Cu) == g_ivt67_vec))
            ivt_write32(0x19Cu, g_orig_ivt67);
        irq_restore(fl);
        if (g_ivt67_cb_csip != 0u)
            vmm_free_v86_call_back(g_ivt67_cb_csip);
        if (g_int67_mode == 3u && !force_ivt_restore)
            free_ivt67_dos_stub(vm_client_regs(vmm_get_cur_vm_handle()));
        g_ivt67_cb_csip       = 0u;
        g_orig_ivt67          = 0u;
        g_ivt67_vec           = 0u;
        g_ivt67_stub_seg      = 0u;
        g_int67_mode          = 0u;
    } else if (g_int67_mode == 1u) {
        vmm_unhook_v86_int_chain(0x67u, (void *)jlm_int67_hook_entry);
        g_int67_mode = 0u;
    }
    g_int67_upgrade_tried = 0u;
    g_diag_orig67         = 0u;
    g_diag_cb67           = 0u;
    if (g_vbe_winfunc_csip) {
        vmm_free_v86_call_back(g_vbe_winfunc_csip);
        g_vbe_winfunc_csip = 0u;
    }
    if (!force_ivt_restore) {
        free_vbe_pm_dos_buf(vm_client_regs(vmm_get_cur_vm_handle()));
    } else {
        g_vbe_pm_seg = 0u;
        g_vbe_pm_len = 0u;
    }
    if (g_int10_mode == 2u) {
        uint32_t fl = irq_save_cli();
        if (g_orig_ivt10 != 0u &&
            (force_ivt_restore || ivt_read32(0x40u) == g_v86_cb_csip))
            ivt_write32(0x40u, g_orig_ivt10);
        irq_restore(fl);
        vmm_free_v86_call_back(g_v86_cb_csip);
        g_v86_cb_csip = 0u;
        g_orig_ivt10 = 0u;
        g_int10_mode = 0u;
    } else if (g_int10_mode == 1u) {
        vmm_unhook_v86_int_chain(0x10u, (void *)jlm_int10_hook_entry);
        g_int10_mode = 0u;
    }
    if (g_ivt08_cb_csip != 0u) {
        uint32_t fl = irq_save_cli();
        if (g_orig_ivt08 != 0u &&
            (force_ivt_restore || ivt_read32(0x20u) == g_ivt08_cb_csip))
            ivt_write32(0x20u, g_orig_ivt08);
        irq_restore(fl);
        vmm_free_v86_call_back(g_ivt08_cb_csip);
        g_ivt08_cb_csip = 0u;
        g_orig_ivt08 = 0u;
    }
    hw_free_xms_vbe_lfb(!force_ivt_restore);
    vv_cleanup();
    if (g_lfb) {
        vmm_page_free((void *)g_lfb, 0u);
        g_lfb = 0;
        g_lfb_phys = 0u;
        g_lfb_npages = 0u;
        g_lfb_wc_mapped = 0u;
    }
    if (g_pat_wc_active) {
        pat_restore(g_saved_pat_lo, g_saved_pat_hi);
        g_pat_wc_active = 0u;
    }
    if (g_vbe_scratch) {
        vmm_page_free(g_vbe_scratch, 0u);
        g_vbe_scratch = 0;
    }
    for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
        if (g_backends[i] && g_backends[i]->cleanup)
            g_backends[i]->cleanup();
    }
}

void jlm_control_proc_c(uint32_t msg, struct Client_Reg_Struc *pcl) {
    if (msg != 0x0017u || g_reboot_notified)
        return;
    g_reboot_notified = 1u;
    g_scaling_enabled = 0u;
    if (!pcl)
        pcl = vm_client_regs(vmm_get_cur_vm_handle());
    if (vv_is_active())
        vv_deactivate(pcl, pcl ? 2 : 0);
    cleanup_all(1);
}

int __stdcall DllMain(uint32_t hModule, uint32_t dwReason, struct JLCOMM *pcomm) {
    (void)hModule;

    if (dwReason == DLL_PROCESS_ATTACH) {
        g_hw_simd_caps = (uint8_t)simd_detect_caps();
        probe_display_hw();

        g_cfg_backend = default_hw_backend();
        g_active_backend = g_cfg_backend;
        g_cfg_scalers = SCALER_DEFAULT_MASK;
        g_cfg_simd    = SIMD_DEFAULT_CFG;
        g_cfg_maxw    = 0u;
        g_cfg_maxh    = 0u;

        if (pcomm && pcomm->lpCmdLine)
            apply_jload_cmdline((const char *)pcomm->lpCmdLine);

        /* Fail cleanly if user explicitly forced a backend not present or unsupported */
        const struct DisplayBackendOps *cfg_ops = find_backend(g_cfg_backend);
        if (!cfg_ops || (cfg_ops->is_found && !cfg_ops->is_found()))
            return 0;

        g_panel_w = eff_bound_w();
        g_panel_h = eff_bound_h();
        g_active_vbe_bpp = cfg_ops->default_vbe_bpp;

        void *vbe_pg = vmm_page_reserve(PR_SYSTEM, 1u, 0u);
        if ((uint32_t)vbe_pg == 0xFFFFFFFFu)
            return 0;
        if (!vmm_page_commit((uint32_t)vbe_pg >> 12, 1u, PD_FIXEDZERO, 0u,
                             PC_FIXED | PC_WRITEABLE | PC_USER)) {
            vmm_page_free(vbe_pg, 0u);
            return 0;
        }
        g_vbe_scratch = (uint8_t *)vbe_pg;

        for (uint32_t i = 0u; i < NUM_BACKENDS; i++) {
            const struct DisplayBackendOps *ops = g_backends[i];
            if ((!ops->is_found || ops->is_found()) && ops->prepare) {
                if (ops->prepare() != 0) {
                    cleanup_all(0);
                    return 0;
                }
            }
        }

        if (vv_init() != 0) {
            cleanup_all(0);
            return 0;
        }

        if ((g_hw_simd_caps & SIMD_CAP_PAT) != 0u && vv_get_pte_map() != 0) {
            pat_init_wc_pa5(&g_saved_pat_lo, &g_saved_pat_hi);
            g_pat_wc_active = 1u;
        }

        g_vbe_winfunc_csip = vmm_allocate_v86_call_back((void *)jlm_vbe_winfunc_cb, 0u);
        struct Client_Reg_Struc *init_pcl = vm_client_regs(vmm_get_cur_vm_handle());
        int allow_dos = (pcomm == 0 || (pcomm->wFlags & 1u) == 0u) ? 1 : 0;
        install_int67_hook(init_pcl, allow_dos);
        if (allow_dos && g_cfg_vbe_virt && init_pcl)
            (void)alloc_vbe_pm_dos_buf(init_pcl);

        if (g_cfg_vbe_virt && init_pcl)
            hw_alloc_xms_vbe_lfb(init_pcl);

        uint32_t cb_csip = vmm_allocate_v86_call_back((void *)jlm_int10_v86_cb, 0u);
        if (cb_csip != 0u) {
            uint32_t fl = irq_save_cli();
            g_orig_ivt10 = ivt_read32(0x40u);
            g_v86_cb_csip = cb_csip;
            ivt_write32(0x40u, cb_csip);
            irq_restore(fl);
            g_int10_mode = 2u;
        } else {
            if (vmm_hook_v86_int_chain(0x10u, (void *)jlm_int10_hook_entry) < 0) {
                cleanup_all(0);
                return 0;
            }
            g_int10_mode = 1u;
        }

        uint32_t cb08 = vmm_allocate_v86_call_back((void *)jlm_int08_v86_cb, 0u);
        if (cb08 != 0u) {
            uint32_t fl = irq_save_cli();
            g_orig_ivt08 = ivt_read32(0x20u);
            g_ivt08_cb_csip = cb08;
            ivt_write32(0x20u, cb08);
            irq_restore(fl);
        }

        if (g_scaling_enabled) {
            struct Client_Reg_Struc *pcl = vm_client_regs(vmm_get_cur_vm_handle());
            if (!pcl || vv_activate(pcl) != 0)
                g_scaling_enabled = 0u;
        }

        return 1;
    }

    if (dwReason == DLL_PROCESS_DETACH) {
        if (g_reboot_notified)
            return 1;
        if (g_int10_mode == 2u && ivt_read32(0x40u) != g_v86_cb_csip)
            return 0;
        if (g_ivt08_cb_csip != 0u && ivt_read32(0x20u) != g_ivt08_cb_csip)
            return 0;
        if ((g_int67_mode == 2u || g_int67_mode == 3u) && ivt_read32(0x19Cu) != g_ivt67_vec)
            return 0;
        if (vv_is_active()) {
            struct Client_Reg_Struc *pcl = vm_client_regs(vmm_get_cur_vm_handle());
            vv_deactivate(pcl, pcl != 0);
        }
        cleanup_all(0);
        return 1;
    }

    return 1;
}
