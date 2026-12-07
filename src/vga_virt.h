/*
 * vga_virt.h - Shared Ring-0 interfaces between JLM host glue (jlm_main.c /
 * jlm_stubs.S) and the Virtual VGA + Secondary Stream renderer (vga_virt.c).
 */
#ifndef VGA_VIRT_H
#define VGA_VIRT_H

#include <stdint.h>
#include "cmd_parse.h"
#include "hw_backend.h"

/* JLoad DllMain lifecycle reasons */
#define DLL_PROCESS_ATTACH 1
#define DLL_PROCESS_DETACH 0

/* JEMM386 VMM page manager flags (_PageReserve / _PageCommit / _PageCommitPhys) */
#define PR_SYSTEM      0x80080000u /* Allocate linear address space in system arena */
#define PD_FIXEDZERO   0x00000003u /* Commit zero-initialized, non-pageable RAM */
#define PC_FIXED       0x00000008u /* Keep pages locked in physical RAM */
#define PC_WRITEABLE   0x00020000u /* Read/write page table entry */
#define PC_USER        0x00040000u /* Accessible from V86 / Ring-3 when mapped into VM */
#define PC_CACHEWT     0x00080000u /* PWT=1 (Write-Through): fast LFB bursts without UC stalls */
#define PC_CACHEDIS    0x00100000u /* PCD=1 (Uncacheable): required for MMIO registers */
#define PC_INCR        0x40000000u /* Advance physical page frame across contiguous range */

/* JEMM386 Install_IO_Handler callback io_type bitmask (ECX) */
#define IO_OUTPUT      0x04u
#define IO_WORD        0x08u
#define IO_DWORD       0x10u
#define IO_STRING      0x20u       /* INS/OUTS string I/O; high word of ECX holds segment */
#define IO_REP         0x40u       /* REP prefix active on string I/O */
#define IO_ADDR32      0x80u       /* 32-bit ESI/EDI/ECX addressing on string I/O */

/*
 * JEMM386 V86 client register frame passed in EBP to VMM interrupt, fault,
 * I/O, and V86 API callbacks. Matches Jemm's Client_Reg_Struc layout byte-for-byte;
 * modifying fields here updates the interrupted V86 task's registers on resume.
 */
struct Client_Reg_Struc {
    uint32_t Client_EDI;
    uint32_t Client_ESI;
    uint32_t Client_EBP;
    uint32_t Client_res0;
    uint32_t Client_EBX;
    uint32_t Client_EDX;
    uint32_t Client_ECX;
    uint32_t Client_EAX;
    uint32_t Client_IntNo;
    uint32_t Client_Error;
    uint32_t Client_EIP;
    uint16_t Client_CS;
    uint16_t Client_res1;
    uint32_t Client_EFlags;
    uint32_t Client_ESP;
    uint16_t Client_SS;
    uint16_t Client_res2;
    uint16_t Client_ES;
    uint16_t Client_res3;
    uint16_t Client_DS;
    uint16_t Client_res4;
    uint16_t Client_FS;
    uint16_t Client_res5;
    uint16_t Client_GS;
    uint16_t Client_res6;
};

/* Packet passed to DllMain by JLOAD.EXE during module load/unload */
struct JLCOMM {
    uint16_t wLdrCS;
    uint16_t wFlags;
    uint32_t lpCmdLine;
    uint32_t lpRequestOrDrivers;
};

/* --- JEMM386 VMM Ring-0 service wrappers (implemented in jlm_stubs.S) --- */
extern void *vmm_page_reserve(uint32_t page, uint32_t npages, uint32_t flags);
extern int vmm_page_commit(uint32_t lin_pg, uint32_t npages, uint32_t hpd,
                           uint32_t pagerdata, uint32_t flags);
extern int vmm_page_commit_phys(uint32_t lin_pg, uint32_t npages, uint32_t phys_pg, uint32_t flags);
extern int vmm_page_free(void *lin, uint32_t flags);
extern int vmm_lin_map_into_v86(uint32_t lin_pg, uint32_t vm, uint32_t vm_lin_pg,
                                uint32_t npages, uint32_t flags);
extern uint32_t vmm_get_cur_vm_handle(void);
extern uint32_t vmm_allocate_v86_call_back(void *callback, uint32_t ref_data);
extern int  vmm_free_v86_call_back(uint32_t csip);
extern void vmm_begin_nest_exec(struct Client_Reg_Struc *pcl);
extern void vmm_exec_int(uint32_t intno, struct Client_Reg_Struc *pcl);
extern void vmm_build_int_stack_frame(struct Client_Reg_Struc *pcl, uint16_t seg, uint16_t off);
extern void vmm_resume_exec(struct Client_Reg_Struc *pcl);
extern void vmm_end_nest_exec(struct Client_Reg_Struc *pcl);
extern void vmm_save_client_state(struct Client_Reg_Struc *pcl, void *buf);
extern void vmm_restore_client_state(struct Client_Reg_Struc *pcl, const void *buf);
extern void vmm_flush_tlb(void);
extern int vmm_install_io_handler(uint16_t port, void *handler);
extern int vmm_remove_io_handler(uint16_t port);
extern int vmm_hook_v86_int_chain(uint32_t intno, void *hook);
extern int vmm_unhook_v86_int_chain(uint32_t intno, void *hook);
extern int vmm_hook_v86_fault(uint32_t faultno, void *hook);
extern int vmm_unhook_v86_fault(uint32_t faultno, void *hook);

/* --- Assembly hook entry points (jlm_stubs.S) --- */
extern void jlm_int10_hook_entry(void);
extern void jlm_int10_v86_cb(void);
extern void jlm_int08_v86_cb(void);
extern void jlm_int08_hook_entry(void);
extern void jlm_int16_hook_entry(void);
extern void jlm_int67_hook_entry(void);
extern void jlm_int67_v86_cb(void);
extern void jlm_int33_hook_entry(void);
extern void jlm_vbe_winfunc_cb(void);
extern void jlm_pf_hook_entry(void);
extern void jlm_io_stub(void);

/* --- Ring-0 SIMD & PAT Assembly Helpers (scaler_simd.S) --- */
struct SimdFpuCtx {
    uint32_t saved_cr0;
    uint8_t  fsave_buf[108];
};

extern uint32_t simd_detect_caps(void);
extern void pat_init_wc_pa5(uint32_t *saved_lo, uint32_t *saved_hi);
extern void pat_restore(uint32_t saved_lo, uint32_t saved_hi);
extern void simd_fpu_begin(struct SimdFpuCtx *ctx);
extern void simd_fpu_end(const struct SimdFpuCtx *ctx, int used_nt);

extern void scale2x_line_mmx(uint16_t *dst0, uint16_t *dst1, const uint16_t *row_b,
                             const uint16_t *row_e, const uint16_t *row_h, uint32_t count4);
extern void scale3x_line_mmx(uint16_t *dst0, uint16_t *dst1, uint16_t *dst2, const uint16_t *row_b,
                             const uint16_t *row_e, const uint16_t *row_h, uint32_t count4);
extern void scale3x_line_mmx2(uint16_t *dst0, uint16_t *dst1, uint16_t *dst2, const uint16_t *row_b,
                              const uint16_t *row_e, const uint16_t *row_h, uint32_t count4);
extern void copy_line_mmx(uint16_t *dst, const uint16_t *src, uint32_t count4);
extern void copy_line_nt_mmx2(uint16_t *dst, const uint16_t *src, uint32_t count4);
extern void bilin_horiz_565_mmx(uint16_t *dst_r, uint32_t plane_stride,
                                const uint16_t *srow, const uint16_t *x0_bytes,
                                const uint16_t *wx16, uint32_t count4);
extern void bilin_horiz_555_mmx(uint16_t *dst_r, uint32_t plane_stride,
                                const uint16_t *srow, const uint16_t *x0_bytes,
                                const uint16_t *wx16, uint32_t count4);
extern void bilin_horiz_5to8_565_mmx(uint16_t *dst_r, uint32_t plane_stride,
                                     const uint16_t *srow, uint32_t groups);
extern void bilin_horiz_5to8_565_mmx2(uint16_t *dst_r, uint32_t plane_stride,
                                      const uint16_t *srow, uint32_t groups);
extern void bilin_horiz_5to8_555_mmx(uint16_t *dst_r, uint32_t plane_stride,
                                     const uint16_t *srow, uint32_t groups);
extern void bilin_horiz_5to8_555_mmx2(uint16_t *dst_r, uint32_t plane_stride,
                                      const uint16_t *srow, uint32_t groups);
extern void bilin_vert_565_mmx(uint16_t *dst, const uint16_t *s0_r, const uint16_t *s1_r,
                               uint32_t plane_stride, uint32_t wy, uint32_t count4);
extern void bilin_vert_565_mmx2_nt(uint16_t *dst, const uint16_t *s0_r, const uint16_t *s1_r,
                                   uint32_t plane_stride, uint32_t wy, uint32_t count4);
extern void bilin_vert_555_mmx(uint16_t *dst, const uint16_t *s0_r, const uint16_t *s1_r,
                               uint32_t plane_stride, uint32_t wy, uint32_t count4);
extern void bilin_vert_555_mmx2_nt(uint16_t *dst, const uint16_t *s0_r, const uint16_t *s1_r,
                                   uint32_t plane_stride, uint32_t wy, uint32_t count4);
extern void nn_horiz_5to8_mmx2(uint16_t *dst, const uint16_t *src, uint32_t groups);
extern void nn_horiz_5to16_mmx2(uint16_t *dst, const uint16_t *src, uint32_t groups);
extern void blit_8to16_row(uint32_t *dst32, const uint32_t *src32,
                           const uint32_t *dac32, uint32_t quads);
extern void vbe_hash_row_mmx(const uint32_t *raw32, uint32_t n_dwords,
                             uint32_t *out_h1, uint32_t *out_h2);

/* --- Shared hardware state & display backends (jlm_main.c) --- */
extern volatile uint8_t *g_lfb;
extern uint8_t  g_scaling_enabled;
extern uint8_t  g_lb1610_mode;
extern uint8_t  g_pixel_555;
extern uint8_t  g_cfg_vbe_virt;
extern uint8_t  g_cfg_vsync70;

struct VbeVirtModeInfo {
    uint16_t mode;
    uint16_t w;
    uint16_t h;
    uint16_t pitch;
    uint8_t  bpp;
    uint8_t  is_555;
    uint8_t  from_bios;
    uint8_t  pad;
};

uint16_t hw_exec_bios_int10(struct Client_Reg_Struc *pcl, uint16_t ax, uint16_t bx,
                            uint16_t cx, uint16_t dx);
void hw_passthrough_bios_int10(struct Client_Reg_Struc *pcl);
int  hw_backend_ready(void);
int  hw_enter_display_mode(struct Client_Reg_Struc *pcl);
int  hw_can_switch_in_place(void);
int  hw_switch_in_place(void);
void hw_leave_display_mode(void);
void hw_set_sec_stream_rect(uint32_t src_w, uint32_t src_h, uint32_t dst_x, uint32_t dst_y,
                            uint32_t dst_w, uint32_t dst_h, uint32_t fb_off, int interp_en);
void hw_flip_sec_stream(uint32_t fb_off);
void hw_disable_sec_stream(void);
int  hw_install_virt_hooks(void);
void hw_remove_virt_hooks(void);

const struct HwOverlayCaps *hw_get_overlay_caps(void);
int      hw_is_overlay_backend(void);
int      hw_is_lfb_wc(void);
int      hw_primary_uses_dac(void);
uint32_t hw_align_overlay_pitch(uint32_t width_px);
uint8_t  hw_get_active_backend(void);
uint8_t  hw_get_cfg_scalers(void);
uint8_t  hw_get_eff_simd_level(void);
uint32_t hw_get_panel_w(void);
uint32_t hw_get_panel_h(void);
uint32_t hw_get_lfb_pitch(void);
uint32_t hw_get_s2_buf_off(uint8_t buf_idx);
uint32_t hw_get_s2_buf_cap(void);
uint32_t hw_get_s2_avail_bytes(void);

int      hw_ensure_vbe_ready(struct Client_Reg_Struc *pcl);
uint8_t *hw_get_vbe_lfb_lin(void);
uint32_t hw_get_vbe_lfb_phys(void);
uint32_t hw_get_vbe_lfb_bytes(void);
uint32_t hw_get_vbe_winfunc_csip(void);
int      hw_get_vbe_pm_table(struct Client_Reg_Struc *pcl, uint16_t *out_seg,
                             uint16_t *out_off, uint16_t *out_len);
uint8_t  hw_get_int67_mode(void);
uint32_t hw_get_int67_orig(void);
uint32_t hw_get_int67_cb(void);
int      hw_vbe_lookup_virt_mode(uint16_t mode_id, struct VbeVirtModeInfo *out);
uint32_t hw_vbe_build_mode_list(uint16_t *out_modes, uint32_t max_modes);

/* --- CPU & Prefilter Scaling Orchestrator (scaler_cpu.c) --- */
void     scaler_reset(void);
int      scaler_configure(uint32_t src_w, uint32_t src_h, uint8_t lb1610, uint8_t active_backend,
                          const struct HwOverlayCaps *caps,
                          uint8_t scaler_mask, uint8_t simd_level, uint8_t is_555,
                          uint32_t panel_w, uint32_t panel_h, uint32_t lfb_pitch,
                          uint32_t s2_buf0, uint32_t s2_buf1, uint32_t s2_buf_cap,
                          uint32_t s2_avail_bytes);
uint16_t *scaler_begin_frame(uint16_t *cpu_staging, uint8_t front_buf, int *out_need_backfill);
void     scaler_present_frame(const uint16_t *cpu_staging, uint32_t src_w, uint32_t src_h,
                              const uint8_t *row_dirty, int full_redraw, uint8_t front_buf);
void     scaler_blank_frame(void);
uint8_t  scaler_get_active_kind(void);
uint8_t  scaler_is_hw_direct(void);
uint8_t  scaler_is_single_buffered(void);
uint32_t scaler_get_s2_pitch(void);
void     scaler_get_pre_size(uint32_t *out_w, uint32_t *out_h);
void     scaler_get_dst_rect(uint32_t *out_x, uint32_t *out_y, uint32_t *out_w, uint32_t *out_h);

/* --- Virtual VGA lifecycle, renderers & trap handlers (vga_virt.c) --- */
int  vv_init(void);
void vv_cleanup(void);
int  vv_is_active(void);
int  vv_activate(struct Client_Reg_Struc *pcl);
/* restore_bios_mode: 0=none, 1=restore prior mode/text, 2=reboot reset to Mode 03h */
void vv_deactivate(struct Client_Reg_Struc *pcl, int restore_bios_mode);
void vv_set_lb1610_mode(void);
void vv_refresh_scaler(void);
void vv_reset_vsync70(void);
int  vv_reconfigure_display(struct Client_Reg_Struc *pcl);
volatile uint32_t *vv_get_pte_map(void);
uint8_t *vv_get_phys_vga(void);
void vv_on_tick(void);
void vv_on_tick_ivt08(void);
void vv_on_int16(struct Client_Reg_Struc *pcl);
void vv_on_vcpi(struct Client_Reg_Struc *pcl);
void vv_on_int33(struct Client_Reg_Struc *pcl);
void vv_vbe_bank_switch(struct Client_Reg_Struc *pcl);
int  vv_int10_handler(struct Client_Reg_Struc *pcl);
int  vv_io_handler(struct Client_Reg_Struc *pcl, uint32_t io_type, uint16_t port, uint32_t *val_inout);
int  vv_pf_handler(struct Client_Reg_Struc *pcl, uint32_t cr2);
void vv_get_dbg(uint32_t idx, uint32_t *out_a, uint32_t *out_b);
void vv_get_vbe_status(uint32_t *out_eax, uint32_t *out_ebx, uint32_t *out_ecx,
                       uint32_t *out_edx, uint32_t *out_esi, uint32_t *out_edi);
void vv_get_vbe_dbg(uint32_t idx, uint32_t *out_a, uint32_t *out_b);

#endif /* VGA_VIRT_H */
