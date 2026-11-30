/*
 * jlm_stubs.S - Ring-0 assembly glue for S3S2SCAL.DLL (JEMM386 / JLoad JLM)
 *
 * Bridges JEMM386's VxD-style register/INT 20h ABI to standard 32-bit C (__cdecl):
 *   1. Exports the 80-byte Device Description Block (_ddb) required by JLOAD.EXE
 *      so DOS utilities can discover our V86 API entry via INT 2Fh AX=1684h BX=0x6668.
 *   2. Wraps JEMM386 VMM services invoked via `INT 20h` + service ordinal + VxD ID 0x0001
 *      (JEMM386 dynamically patches the 6-byte INT 20h sequence into a direct near call
 *      on first execution).
 *   3. Provides V86 interrupt, page-fault (#PF), I/O port, and V86 API entry thunks
 *      following Jemm's hook-chaining header conventions.
 *
 * Built with i686-w64-mingw32-as (PE32 COFF format, leading '_' on C symbols).
 */
.code32

/* JEMM386 VMM dynamic-link service call (VxD ID 0x0001 = VMM, ordinal = \ord) */
.macro VMMCALL ord
    int     $0x20
    .word   \ord
    .word   0x0001
.endm

/* --- Device Description Block (DDB, exported as "ddb") --- */
.ifndef S3_VER_MAJOR
.set S3_VER_MAJOR, 0
.endif
.ifndef S3_VER_MINOR
.set S3_VER_MINOR, 1
.endif

.section .data
.globl _ddb
.align 4
_ddb:
    .long   0                   /* DDB_Next */
    .word   0                   /* DDB_Version */
    .word   0x6668              /* DDB_Req_Device_Number (S3S2SCAL ID) */
    .byte   S3_VER_MAJOR        /* DDB_Dev_Major_Version */
    .byte   S3_VER_MINOR        /* DDB_Dev_Minor_Version */
    .word   0                   /* DDB_Flags */
    .ascii  "S3S2SCAL"          /* DDB_Name (8 chars, space padded) */
    .long   0x80000000          /* DDB_Init_Order (UNDEFINED_INIT_ORDER) */
    .long   _jlm_control_proc   /* DDB_Control_Proc */
    .long   _jlm_v86_api_stub   /* DDB_V86_API_Proc */
    .long   0                   /* DDB_PM_API_Proc */
    .long   0                   /* DDB_V86_API_CSIP */
    .long   0                   /* DDB_PM_API_CSIP */
    .long   0                   /* DDB_Reference_Data */
    .long   0                   /* DDB_Service_Table_Ptr */
    .long   0                   /* DDB_Service_Table_Size */
    .long   0                   /* DDB_Win32_Service_Table */
    .long   0                   /* DDB_Prev */
    .long   80                  /* DDB_Size */
    .long   0                   /* DDB_Reserved1 (module handle) */
    .long   0                   /* DDB_Reserved2 */
    .long   0                   /* DDB_Reserved3 */

_old_int10_hook:
    .long   0
_old_int08_hook:
    .long   0
_old_int16_hook:
    .long   0
_old_int67_hook:
    .long   0
_old_int33_hook:
    .long   0
_old_pf_hook:
    .long   0

.section .text

/* --- VMM Service Wrappers callable from C (__cdecl) --- */

/* void *vmm_page_reserve(uint32_t page, uint32_t npages, uint32_t flags) */
.globl _vmm_page_reserve
_vmm_page_reserve:
    pushl   12(%esp)
    pushl   12(%esp)
    pushl   12(%esp)
    VMMCALL 0x0027              /* _PageReserve */
    addl    $12, %esp
    ret

/* int vmm_page_commit(uint32_t lin_pg, uint32_t npages, uint32_t hpd, uint32_t pagerdata, uint32_t flags) */
.globl _vmm_page_commit
_vmm_page_commit:
    pushl   20(%esp)
    pushl   20(%esp)
    pushl   20(%esp)
    pushl   20(%esp)
    pushl   20(%esp)
    VMMCALL 0x0028              /* _PageCommit */
    addl    $20, %esp
    ret

/* int vmm_page_commit_phys(uint32_t lin_pg, uint32_t npages, uint32_t phys_pg, uint32_t flags) */
.globl _vmm_page_commit_phys
_vmm_page_commit_phys:
    pushl   16(%esp)
    pushl   16(%esp)
    pushl   16(%esp)
    pushl   16(%esp)
    VMMCALL 0x002A              /* _PageCommitPhys */
    addl    $16, %esp
    ret

/* int vmm_page_free(void *lin, uint32_t flags) */
.globl _vmm_page_free
_vmm_page_free:
    pushl   8(%esp)
    pushl   8(%esp)
    VMMCALL 0x0012              /* _PageFree */
    addl    $8, %esp
    ret

/* int vmm_lin_map_into_v86(uint32_t lin_pg, uint32_t vm, uint32_t vm_lin_pg, uint32_t npages, uint32_t flags) */
.globl _vmm_lin_map_into_v86
_vmm_lin_map_into_v86:
    pushl   20(%esp)
    pushl   20(%esp)
    pushl   20(%esp)
    pushl   20(%esp)
    pushl   20(%esp)
    VMMCALL 0x0014              /* _LinMapIntoV86 */
    addl    $20, %esp
    ret

/* int vmm_install_io_handler(uint16_t port, void *handler) */
.globl _vmm_install_io_handler
_vmm_install_io_handler:
    pushl   %esi
    movzwl  8(%esp), %edx
    movl    12(%esp), %esi
    VMMCALL 0x001F              /* Install_IO_Handler */
    sbbl    %eax, %eax
    popl    %esi
    ret

/* int vmm_remove_io_handler(uint16_t port) */
.globl _vmm_remove_io_handler
_vmm_remove_io_handler:
    movzwl  4(%esp), %edx
    VMMCALL 0x0022              /* Remove_IO_Handler */
    sbbl    %eax, %eax
    ret

/* int vmm_hook_v86_int_chain(uint32_t intno, void *hook) */
.globl _vmm_hook_v86_int_chain
_vmm_hook_v86_int_chain:
    pushl   %esi
    movl    8(%esp), %eax
    movl    12(%esp), %esi
    VMMCALL 0x0004              /* Hook_V86_Int_Chain */
    sbbl    %eax, %eax
    popl    %esi
    ret

/* int vmm_unhook_v86_int_chain(uint32_t intno, void *hook) */
.globl _vmm_unhook_v86_int_chain
_vmm_unhook_v86_int_chain:
    pushl   %esi
    movl    8(%esp), %eax
    movl    12(%esp), %esi
    VMMCALL 0x0024              /* Unhook_V86_Int_Chain */
    sbbl    %eax, %eax
    popl    %esi
    ret

/* int vmm_hook_v86_fault(uint32_t faultno, void *hook) */
.globl _vmm_hook_v86_fault
_vmm_hook_v86_fault:
    pushl   %esi
    movl    8(%esp), %eax
    movl    12(%esp), %esi
    VMMCALL 0x0015              /* Hook_V86_Fault */
    sbbl    %eax, %eax
    popl    %esi
    ret

/* int vmm_unhook_v86_fault(uint32_t faultno, void *hook) */
.globl _vmm_unhook_v86_fault
_vmm_unhook_v86_fault:
    pushl   %esi
    movl    8(%esp), %eax
    movl    12(%esp), %esi
    VMMCALL 0x0025              /* Unhook_V86_Fault */
    sbbl    %eax, %eax
    popl    %esi
    ret

/* --- JLM Callbacks (Register ABI -> C __cdecl) --- */

/*
 * Hook_V86_Int_Chain prologue convention in JEMM386:
 * Jemm's Hook_V86_Int_Chain / Unhook_V86_Int_Chain expects a 6-byte indirect JMP
 * (`FF 25 <disp32>`) immediately preceding the hook entry point (`[entry - 4]`
 * points to the variable where Jemm stores the previous hook address).
 * Returning with CF=0 tells Jemm the interrupt was consumed; CF=1 chains onward.
 */
.align 4
    jmp     *_old_int10_hook
.globl _jlm_int10_hook_entry
_jlm_int10_hook_entry:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp                /* Client_Reg_Struc * */
    call    _jlm_int10_c        /* returns 0 -> chain (CF=1), non-zero -> handled (CF=0) */
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    testl   %eax, %eax
    jnz     1f
    stc
    ret
1:
    clc
    ret

/* Timer tick INT 08h hook (always chains CF=1) */
.align 4
    jmp     *_old_int08_hook
.globl _jlm_int08_hook_entry
_jlm_int08_hook_entry:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    call    _jlm_int08_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    stc
    ret

/* Keyboard BIOS INT 16h hook (flushes dirty text before idle wait, always chains CF=1) */
.align 4
    jmp     *_old_int16_hook
.globl _jlm_int16_hook_entry
_jlm_int16_hook_entry:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    call    _jlm_int16_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    stc
    ret

/* VCPI / EMS INT 67h hook (tracks DE01h/DE05h/DE0Ch client page tables, always chains CF=1) */
.align 4
    jmp     *_old_int67_hook
.globl _jlm_int67_hook_entry
_jlm_int67_hook_entry:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    call    _jlm_int67_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    stc
    ret

/* Mouse driver INT 33h hook (pumps 60 Hz scanout on polled mouse loops, always chains CF=1) */
.align 4
    jmp     *_old_int33_hook
.globl _jlm_int33_hook_entry
_jlm_int33_hook_entry:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    call    _jlm_int33_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    stc
    ret

/*
 * Hook_V86_Fault (#PF = Fault 14) prologue convention in JEMM386:
 * Unlike Hook_V86_Int_Chain, Hook_V86_Fault expects `[entry - 4]` to hold the
 * 32-bit address of our chain pointer variable (`_old_pf_hook`). If we do not
 * handle the fault (e.g., CR2 outside the unmapped VGA aperture), we jump to
 * `*_old_pf_hook` so Jemm's default V86 fault handler processes it normally.
 */
.align 4
    .long   _old_pf_hook
.globl _jlm_pf_hook_entry
_jlm_pf_hook_entry:
    cld
    pushal
    movl    %cr2, %eax
    pushl   %eax                /* arg2: cr2 */
    pushl   %ebp                /* arg1: Client_Reg_Struc * */
    call    _jlm_pf_c           /* returns non-zero if handled, 0 if chain */
    addl    $8, %esp
    testl   %eax, %eax
    jnz     1f
    popal
    jmp     *_old_pf_hook
1:
    popal
    ret

/*
 * Install_IO_Handler callback:
 * Jemm enters with EBP = Client_Reg_Struc *, EDX = port, ECX = io_type flags,
 * and EAX = data written (for OUT). If _jlm_io_handle_c returns non-zero, the
 * port access was virtualized (and EAX holds the virtualized IN result). If it
 * returns 0 (e.g., during nested hardware BIOS INT 10h execution), we invoke
 * VMM Simulate_IO so the access passes straight through to hardware.
 */
.globl _jlm_io_stub
_jlm_io_stub:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ecx                /* +8: io_type */
    pushl   %edx                /* +4: port */
    pushl   %eax                /* +0: val_inout */
    leal    0(%esp), %eax
    pushl   %eax                /* arg4: &val_inout */
    pushl   8(%esp)             /* arg3: port */
    pushl   16(%esp)            /* arg2: io_type */
    pushl   %ebp                /* arg1: pcl */
    call    _jlm_io_handle_c
    addl    $16, %esp
    testl   %eax, %eax
    jz      1f
    movl    0(%esp), %eax
    addl    $12, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret
1:
    movl    0(%esp), %eax
    movl    4(%esp), %edx
    movl    8(%esp), %ecx
    VMMCALL 0x001D              /* Simulate_IO -> returns EAX for IN */
    addl    $12, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/*
 * V86 API entry (invoked via real-mode `lcall` to the CS:IP returned by
 * INT 2Fh AX=1684h BX=0x6668). Jemm traps the V86 breakpoint at that CS:IP
 * with the caller's far return address still on the V86 stack, so we must pop
 * CS:IP via Simulate_Far_Ret before returning to V86 execution.
 */
.globl _jlm_v86_api_stub
_jlm_v86_api_stub:
    cld
    VMMCALL 0x000D              /* Simulate_Far_Ret */
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    call    _jlm_v86_api_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/*
 * VBE 1.2/2.0 WinFuncPtr V86 callback entry (far-called directly from real-mode
 * or via DPMI INT 31h AX=0301h by DOS/4GW games such as SimCity 2000).
 */
.globl _jlm_vbe_winfunc_cb
_jlm_vbe_winfunc_cb:
    cld
    VMMCALL 0x000D              /* Simulate_Far_Ret */
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    call    _jlm_vbe_winfunc_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/* uint32_t vmm_allocate_v86_call_back(void *callback, uint32_t ref_data) -> CS:IP or 0 */
.globl _vmm_allocate_v86_call_back
_vmm_allocate_v86_call_back:
    pushl   %esi
    movl    8(%esp), %esi
    movl    12(%esp), %edx
    VMMCALL 0x0002              /* Allocate_V86_Call_Back */
    jnc     1f
    xorl    %eax, %eax
1:
    popl    %esi
    ret

/* int vmm_free_v86_call_back(uint32_t csip) */
.globl _vmm_free_v86_call_back
_vmm_free_v86_call_back:
    movl    4(%esp), %eax
    VMMCALL 0x002B              /* Free_V86_Call_Back */
    sbbl    %eax, %eax
    ret

/* void vmm_build_int_stack_frame(struct Client_Reg_Struc *pcl, uint16_t seg, uint16_t off) */
.globl _vmm_build_int_stack_frame
_vmm_build_int_stack_frame:
    pushl   %ebp
    movl    8(%esp), %ebp
    movzwl  12(%esp), %ecx
    movzwl  16(%esp), %edx
    VMMCALL 0x000F              /* Build_Int_Stack_Frame */
    popl    %ebp
    ret

/* void vmm_resume_exec(struct Client_Reg_Struc *pcl) */
.globl _vmm_resume_exec
_vmm_resume_exec:
    pushl   %ebp
    movl    8(%esp), %ebp
    VMMCALL 0x0019              /* Resume_Exec */
    popl    %ebp
    ret

/*
 * Bottom-of-IVT[0x10] V86 callback entry (allocated via Allocate_V86_Call_Back):
 *   DOS TSRs loaded after S3S2SCAL.DLL (e.g. NANSI.SYS, CTMOUSE) hook IVT[0x10]
 *   above this callback and chain to it normally. When _jlm_int10_v86_cb_c returns
 *   non-zero (handled), Simulate_Iret pops the V86 INT frame; when it returns 0,
 *   the C handler has redirected Client_CS:EIP to the original ROM BIOS vector.
 */
.globl _jlm_int10_v86_cb
_jlm_int10_v86_cb:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp                /* Client_Reg_Struc * */
    call    _jlm_int10_v86_cb_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    testl   %eax, %eax
    jz      1f
    VMMCALL 0x000A              /* Simulate_Iret */
1:
    ret

/*
 * Bottom-of-IVT[0x08] V86 callback entry (allocated via Allocate_V86_Call_Back):
 *   Catches reflected real-mode IRQ 0 ticks dispatched directly to IVT[0x08] by
 *   Protected-Mode extenders (e.g., bare-VCPI DOS/4GW) that bypass JEMM386's
 *   Hook_V86_Int_Chain(0x08). Always chains to the original IVT[0x08] handler.
 */
.globl _jlm_int08_v86_cb
_jlm_int08_v86_cb:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp                /* Client_Reg_Struc * */
    call    _jlm_int08_v86_cb_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/*
 * Bottom-of-IVT[0x67] V86 callback entry (allocated via Allocate_V86_Call_Back):
 *   Catches INT 67h EMS/VCPI calls when JEMM386's internal V86 HLT breakpoint
 *   bypasses Hook_V86_Int_Chain(0x67). Only installed when the callback CS
 *   preserves the EMMXXXX0 device signature at CS:000Ah; always chains to the
 *   original IVT[0x67] vector without modifying client flags or stack.
 */
.globl _jlm_int67_v86_cb
_jlm_int67_v86_cb:
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp                /* Client_Reg_Struc * */
    call    _jlm_int67_v86_cb_c
    addl    $4, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
    ret

/*
 * JEMM386 DDB_Control_Proc entry:
 *   Dispatches DEVICE_REBOOT_NOTIFY (EAX = 0x0017, EBP = Client_Reg_Struc *)
 *   so S3S2SCAL tears down display virtualization, restores VGA Mode 03h,
 *   restores IVT[0x10], and restores IA32_PAT before JEMM drops to Real Mode.
 */
.globl _jlm_control_proc
_jlm_control_proc:
    cmpl    $0x0017, %eax       /* DEVICE_REBOOT_NOTIFY */
    jne     1f
    cld
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    pushl   %ebp                /* Client_Reg_Struc * */
    pushl   %eax                /* msg */
    call    _jlm_control_proc_c
    addl    $8, %esp
    popl    %edi
    popl    %esi
    popl    %ebx
1:
    clc
    ret

/* uint32_t vmm_get_cur_vm_handle(void) */
.globl _vmm_get_cur_vm_handle
_vmm_get_cur_vm_handle:
    pushl   %ebx
    VMMCALL 0x0001              /* Get_Cur_VM_Handle -> EBX */
    movl    %ebx, %eax
    popl    %ebx
    ret

/* void vmm_begin_nest_exec(struct Client_Reg_Struc *pcl) */
.globl _vmm_begin_nest_exec
_vmm_begin_nest_exec:
    pushl   %ebp
    movl    8(%esp), %ebp
    VMMCALL 0x0017              /* Begin_Nest_Exec */
    popl    %ebp
    ret

/* void vmm_exec_int(uint32_t intno, struct Client_Reg_Struc *pcl) */
.globl _vmm_exec_int
_vmm_exec_int:
    pushl   %ebp
    movl    8(%esp), %eax
    movl    12(%esp), %ebp
    VMMCALL 0x0018              /* Exec_Int */
    popl    %ebp
    ret

/* void vmm_end_nest_exec(struct Client_Reg_Struc *pcl) */
.globl _vmm_end_nest_exec
_vmm_end_nest_exec:
    pushl   %ebp
    movl    8(%esp), %ebp
    VMMCALL 0x001A              /* End_Nest_Exec */
    popl    %ebp
    ret

/* void vmm_save_client_state(struct Client_Reg_Struc *pcl, void *buf) */
.globl _vmm_save_client_state
_vmm_save_client_state:
    pushl   %ebp
    pushl   %edi
    movl    12(%esp), %ebp
    movl    16(%esp), %edi
    VMMCALL 0x001B              /* Save_Client_State */
    popl    %edi
    popl    %ebp
    ret

/* void vmm_restore_client_state(struct Client_Reg_Struc *pcl, const void *buf) */
.globl _vmm_restore_client_state
_vmm_restore_client_state:
    pushl   %ebp
    pushl   %esi
    movl    12(%esp), %ebp
    movl    16(%esp), %esi
    VMMCALL 0x001C              /* Restore_Client_State */
    popl    %esi
    popl    %ebp
    ret

/* void vmm_flush_tlb(void) */
.globl _vmm_flush_tlb
_vmm_flush_tlb:
    movl    %cr3, %eax
    movl    %eax, %cr3
    ret

/*
 * Resident VBE 2.0 Protected-Mode Interface table (INT 10h AX=4F0Ah BL=00h).
 * Copied verbatim as 32-bit position-independent code into a 256-byte low-1MB
 * DOS UMB/conventional block ("S3S2VPM") so 32-bit extenders (DOS/32A, DOS/4GW)
 * can execute near CALLs in either Ring 0 or Ring 3 without VMM callbacks.
 *
 * Constraints enforced by SciTech UVBELib 5.x (e.g., Warcraft II):
 *   - _vbe_pm_set_window must stay <= 80 bytes and contain NO 0xC3 opcode bytes
 *     before its trailing `ret`, because VBE_getBankFunc32 scans linearly for 0xC3.
 *   - Total table size must fit inside the 256-byte (16-paragraph) DOS block.
 */
.section .rdata,"dr"
.globl _vbe_pm_table_start
.globl _vbe_pm_table_end
_vbe_pm_table_start:
    .word   _vbe_pm_set_window - _vbe_pm_table_start
    .word   _vbe_pm_set_display_start - _vbe_pm_table_start
    .word   _vbe_pm_set_palette - _vbe_pm_table_start
    .word   0x0000                      /* IOPrivInfo = 0 (no MMIO selector) */

_vbe_pm_set_window:
    pushl   %es
    pushl   %ebx
    pushl   %ecx
    pushl   %edi
    pushl   %edx
    xorl    %eax, %eax
    pushl   %eax                        /* +0x30: RMCS SS (+ pad) */
    pushl   %eax                        /* +0x2C: RMCS CS, SP */
    pushl   %eax                        /* +0x28: RMCS GS, IP */
    pushl   %eax                        /* +0x24: RMCS DS, FS */
    pushl   %eax                        /* +0x20: RMCS Flags, ES */
    pushl   $0x00004F05                 /* +0x1C: RMCS EAX = 4F05h */
    pushl   %eax                        /* +0x18: RMCS ECX = 0 */
    pushl   %edx                        /* +0x14: RMCS EDX = bank */
    pushl   %ebx                        /* +0x10: RMCS EBX = BH/BL */
    pushl   %eax                        /* +0x0C: RMCS reserved */
    pushl   %eax                        /* +0x08: RMCS EBP */
    pushl   %eax                        /* +0x04: RMCS ESI */
    pushl   %eax                        /* +0x00: RMCS EDI */
    pushl   %ss
    popl    %es
    movl    %esp, %edi
    movl    $0x00000300, %eax
    movl    $0x00000010, %ebx
    xorl    %ecx, %ecx
    int     $0x31
    movzwl  0x1C(%esp), %eax            /* RMCS.AX */
    movw    0x14(%esp), %dx             /* RMCS.DX (for BH=01h Get Window) */
    addl    $0x34, %esp
    movw    %dx, (%esp)
    popl    %edx
    popl    %edi
    popl    %ecx
    popl    %ebx
    popl    %es
    ret

_vbe_pm_set_display_start:
    pushl   %es
    pushl   %ebx
    pushl   %ecx
    pushl   %edx
    pushl   %edi
    movb    $0x53, %bh                  /* Private 'S' tag: DX:CX is byte_offset >> 2 */
    xorl    %eax, %eax
    pushl   %eax                        /* +0x30: RMCS SS (+ pad) */
    pushl   %eax                        /* +0x2C: RMCS CS, SP */
    pushl   %eax                        /* +0x28: RMCS GS, IP */
    pushl   %eax                        /* +0x24: RMCS DS, FS */
    pushl   %eax                        /* +0x20: RMCS Flags, ES */
    pushl   $0x00004F07                 /* +0x1C: RMCS EAX = 4F07h */
    pushl   %ecx                        /* +0x18: RMCS ECX = low 16 bits */
    pushl   %edx                        /* +0x14: RMCS EDX = high 16 bits */
    pushl   %ebx                        /* +0x10: RMCS EBX = 5300h | BL */
    pushl   %eax                        /* +0x0C: RMCS reserved */
    pushl   %eax                        /* +0x08: RMCS EBP */
    pushl   %eax                        /* +0x04: RMCS ESI */
    pushl   %eax                        /* +0x00: RMCS EDI */
    pushl   %ss
    popl    %es
    movl    %esp, %edi
    movl    $0x00000300, %eax
    movl    $0x00000010, %ebx
    xorl    %ecx, %ecx
    int     $0x31
    movzwl  0x1C(%esp), %eax            /* RMCS.AX */
    addl    $0x34, %esp
    popl    %edi
    popl    %edx
    popl    %ecx
    popl    %ebx
    popl    %es
    ret

_vbe_pm_set_palette:
    pushl   %ebx
    pushl   %ecx
    pushl   %edx
    pushl   %esi
    pushl   %edi
    testb   $0x7F, %bl                  /* Only BL=00h and BL=80h supported */
    jnz     .Lpal_bad
    testb   $0x80, %bl
    jz      .Lpal_nowait
    pushl   %edx
    movw    $0x03DA, %dx
    movl    $0x00020000, %esi
.Lpal_wait_de:
    inb     %dx, %al
    testb   $0x08, %al
    jz      .Lpal_wait_re_init
    decl    %esi
    jnz     .Lpal_wait_de
.Lpal_wait_re_init:
    movl    $0x00020000, %esi
.Lpal_wait_re:
    inb     %dx, %al
    testb   $0x08, %al
    jnz     .Lpal_wait_done
    decl    %esi
    jnz     .Lpal_wait_re
.Lpal_wait_done:
    popl    %edx
.Lpal_nowait:
    movzwl  %cx, %ecx
    testl   %ecx, %ecx
    jz      .Lpal_ok
    movb    %dl, %al
    movw    $0x03C8, %dx
    outb    %al, %dx
    incl    %edx                        /* DX = 0x03C9 */
.Lpal_loop:
    movb    %es:2(%edi), %al            /* Red (BGRX +2) */
    andb    $0x3F, %al
    outb    %al, %dx
    movb    %es:1(%edi), %al            /* Green (BGRX +1) */
    andb    $0x3F, %al
    outb    %al, %dx
    movb    %es:(%edi), %al             /* Blue (BGRX +0) */
    andb    $0x3F, %al
    outb    %al, %dx
    addl    $4, %edi
    decl    %ecx
    jnz     .Lpal_loop
.Lpal_ok:
    movl    $0x0000004F, %eax
    jmp     .Lpal_out
.Lpal_bad:
    movl    $0x0000014F, %eax
.Lpal_out:
    popl    %edi
    popl    %esi
    popl    %edx
    popl    %ecx
    popl    %ebx
    ret
_vbe_pm_table_end:
