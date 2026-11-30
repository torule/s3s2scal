/*
 * com16_rt.h - Shared freestanding 16-bit DOS .COM runtime interface
 *
 * Used by gcc `-m16` utilities (`S3S2SCAL.COM`, `S3S2DEMO.COM`, `S3S2TEST.COM`,
 * `S3S2MARK.COM`, and `S3FPEXP.COM`) linked with `com16_rt.S` and `com16.ld`. Under `-m16`
 * (`.code16gcc`), GCC emits 32-bit call/return frames (`calll`/`retl`, 4-byte
 * stack slots) inside a 64 KB tiny-model segment (`CS = DS = ES = SS`), while
 * each helper in `com16_rt.S` lives in its own `.text.*` section so `ld --gc-sections`
 * strips unused routines per binary.
 */
#ifndef COM16_RT_H
#define COM16_RT_H

#include <stdint.h>

#define COM16_CDECL   __attribute__((cdecl, regparm(0)))
#define COM16_FAST    __attribute__((regparm(3)))

/* Copy of the 128-byte DOS PSP command tail (0x0080: length byte + args) */
extern uint8_t  g_psp_cmd[128];

/* --- x86 Port I/O --- */
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

extern COM16_CDECL void     outl(uint16_t port, uint32_t val);
extern COM16_CDECL uint32_t inl(uint16_t port);
extern COM16_CDECL void     outsb_rep(uint16_t port, const void *src, uint16_t count);

/* --- Far Segment Memory Access (VRAM 0xA000/0xB000/0xB800 & BDA 0x0040) --- */
extern COM16_FAST  void     far_poke8(uint16_t seg, uint16_t off, uint8_t val);
extern COM16_FAST  void     far_poke16(uint16_t seg, uint16_t off, uint16_t val);
extern COM16_FAST  uint8_t  far_peek8(uint16_t seg, uint16_t off);
extern COM16_FAST  uint16_t far_peek16(uint16_t seg, uint16_t off);
extern COM16_FAST  uint32_t far_peek32(uint16_t seg, uint16_t off);
extern COM16_CDECL void     far_memset(uint16_t seg, uint16_t off, uint8_t val, uint16_t count);
extern COM16_CDECL void     far_memset16(uint16_t seg, uint16_t off, uint16_t val, uint16_t count_words);
extern COM16_CDECL void     far_memcpy_to(uint16_t dst_seg, uint16_t dst_off, const void *src, uint16_t count);
extern COM16_CDECL void     far_vram_copy(uint16_t seg, uint16_t dst_off, uint16_t src_off, uint16_t count);
extern COM16_CDECL void     far_vram_copy_seg(uint16_t dst_seg, uint16_t dst_off,
                                              uint16_t src_seg, uint16_t src_off, uint16_t count);

/* --- S3S2SCAL.DLL JLM V86 Control API (INT 2Fh AX=1684h BX=0x6668) --- */
struct S3ApiRegs {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    uint32_t esi;
    uint32_t edi;
    uint32_t ebp;
};

extern COM16_CDECL int      cpu_is_v86(void);
extern COM16_CDECL int      s3_detect(void);
extern COM16_CDECL uint32_t s3_cmd(uint32_t cmd, uint32_t *out_ebx);
extern COM16_CDECL void     s3_call(struct S3ApiRegs *regs);

/* --- Real-Mode PCI BIOS (INT 1Ah AX=B101h / B10Ah) --- */
extern COM16_CDECL int      pci_bios_present(void);
extern COM16_CDECL int      pci_bios_read32(uint16_t bdf, uint8_t reg, uint32_t *out_val);

/* --- Video BIOS (INT 10h) & Planar #PF Self-Test --- */
extern COM16_CDECL void     int10_set_mode(uint8_t mode);
extern COM16_CDECL void     int10_set_page(uint8_t page);
extern COM16_CDECL void     int10_set_cursor_pos(uint8_t row, uint8_t col);
extern COM16_CDECL void     int10_set_cursor_shape(uint16_t shape);
extern COM16_CDECL void     int10_set_8x8_font(void);
extern COM16_CDECL void     int10_set_blink(uint8_t enable);
extern COM16_CDECL void     int10_get_font_8x8(uint16_t *out_seg, uint16_t *out_off);
extern COM16_CDECL void     int10_teletype(uint8_t ch, uint8_t color);
extern COM16_CDECL void     int10_set_scanlines(uint8_t sel);
extern COM16_CDECL void     int10_scroll(uint8_t ah, uint8_t lines, uint8_t attr,
                                         uint8_t top, uint8_t left, uint8_t bot, uint8_t right);
extern COM16_CDECL uint16_t int10_vbe_query(uint16_t ax, uint16_t cx, void *buf);
extern COM16_CDECL uint16_t vbe_call_winfunc(uint32_t winfunc_csip, uint16_t bx, uint16_t dx);
extern COM16_CDECL uint16_t int10_call(struct S3ApiRegs *regs, uint16_t es_seg);
extern COM16_CDECL int      pf_opcodes_selftest(uint16_t vram_off);
extern COM16_CDECL void     ivt10_probe_install(void);
extern COM16_CDECL uint32_t ivt10_probe_hits(void);
extern COM16_CDECL void     ivt10_probe_remove(void);

/* --- Keyboard BIOS (INT 16h), DOS Output (INT 21h) & VBlank Sync --- */
extern COM16_CDECL int      kbhit(void);
extern COM16_CDECL uint16_t getch_bios(void);
extern COM16_CDECL void     dos_puts(const char *msg);
extern COM16_CDECL void     dos_write(const void *buf, uint16_t len);
extern COM16_CDECL int      dos_write_file(const char *path, const void *buf, uint16_t len);
extern COM16_CDECL void     cpu_hlt(void);
extern COM16_CDECL void     wait_vblank(uint16_t status_port);

/* --- CPUID & Cycle-Accurate VBlank Scanout Timing (used by S3S2MARK.COM) --- */
extern COM16_CDECL int      cpu_cpuid(uint32_t leaf, uint32_t *out_eax, uint32_t *out_ebx,
                                      uint32_t *out_ecx, uint32_t *out_edx);
extern COM16_CDECL void     rdtsc_read(uint32_t *out_lo, uint32_t *out_hi);
extern COM16_CDECL uint32_t measure_vblank_inb_tsc(uint16_t status_port, uint32_t *out_base_tsc);

#endif /* COM16_RT_H */
