; THE WRLD OS (x64): WoW64, the switches between 64-bit mode and 32-bit compatibility mode
; that let 32-bit (x86) Windows programs run (src/win32/wow64.c).
;
; 32-bit code runs in ring 0 like 64-bit programs, on the same stack, with CS = 0x40 (a
; 32-bit code segment) and FS = 0x48 (a data segment whose base is the thread's 32-bit TEB).
; A 32-bit program calls the API through a stub per imported function (wow64.c):
;     push <wow_fn_t *>  ;  jmp 0x08:wow_entry64
; and the API calls back into the program through wow_call32.
bits 64
section .text

SEL_CODE64 equ 0x08
SEL_CODE32 equ 0x40
SEL_TEB32  equ 0x48

SEL_DATA   equ 0x10

extern wow_dispatch

; Before entering 32-bit code: flat data segments (in 64-bit mode SS may be null after an
; interrupt from a Linux program in ring 3, which 32-bit code cannot run with), and FS for
; the thread's TEB (reloaded each time: a task switch may have changed its base).
%macro LOAD32SEGS 0
    mov r11d, SEL_DATA
    mov ds, r11w
    mov es, r11w
    mov ss, r11w
    mov r11d, SEL_TEB32
    mov fs, r11w
%endmacro

; Entered from a stub in 32-bit mode by a far jump. On the (32-bit) stack:
;   [esp] the stub's wow_fn_t *, [esp+4] the caller's return address, [esp+8] its arguments.
; wow_dispatch(fn, args, out) does the call; out (32 bytes) says how to return:
;   +0 kind (0 eax[/edx], 2 double in st0, 3 float in st0), +4 bytes to pop, +8 edx, +16 the value for st0.
global wow_entry64
wow_entry64:
    mov esp, esp                        ; the upper half of RSP is not defined after the mode switch
    mov eax, esp
    and rsp, -16
    sub rsp, 96
    mov [rsp + 64], rbx                 ; the 32-bit caller's callee-saved registers (rsi, rdi are
    mov [rsp + 72], rsi                 ; not callee-saved in the kernel's C convention)
    mov [rsp + 80], rdi
    mov [rsp + 88], rbp
    mov ebp, eax                        ; rbp: the entry stack pointer
    cld
    mov edi, [rbp]                      ; wow_fn_t *
    lea rsi, [rbp + 8]                  ; uint32_t *args
    lea rdx, [rsp + 32]                 ; the return description
    mov qword [rsp + 32], 0
    mov qword [rsp + 40], 0
    call wow_dispatch
    mov rbx, [rsp + 64]
    mov rsi, [rsp + 72]
    mov rdi, [rsp + 80]
    mov ecx, [rsp + 36]                 ; bytes the callee pops (stdcall)
    mov edx, [rsp + 40]                 ; high half of a 64-bit result
    mov r8d, [rsp + 32]
    cmp r8d, 2
    jne .not_double
    fld qword [rsp + 48]
    jmp .ret
.not_double:
    cmp r8d, 3
    jne .ret
    fld dword [rsp + 48]
.ret:
    mov r9d, [rbp + 4]                  ; return address
    lea r10, [rbp + 8]
    add r10, rcx                        ; the caller's stack after the return
    mov rbp, [rsp + 88]
    LOAD32SEGS
    mov rsp, r10
    push qword SEL_CODE32
    push r9
    o64 retf

; uint64_t wow_call64(void *fn, const uint64_t *args, int n, uint32_t fpmask, double *xmm0_out)
; Calls a 64-bit (Microsoft x64 convention) function with n 8-byte arguments: the first four
; in rcx, rdx, r8, r9 (and xmm0..3, for floating-point ones), the rest on the stack.
global wow_call64
wow_call64:
    push rbp
    mov rbp, rsp
    push rbx
    push r12
    push r13
    push r14
    mov r10, rdi
    mov r11, rsi
    mov r12d, edx
    mov r14, r8
    mov eax, r12d
    sub eax, 4
    jge .some
    xor eax, eax
.some:
    shl eax, 3
    add eax, 32 + 15
    and eax, -16
    sub rsp, rax
    mov ecx, 4
.copy:
    cmp ecx, r12d
    jge .copied
    mov rax, [r11 + rcx * 8]
    mov [rsp + rcx * 8], rax            ; stack argument i at [rsp + 32 + 8 * (i - 4)]
    inc ecx
    jmp .copy
.copied:
    mov rcx, [r11]
    mov rdx, [r11 + 8]
    mov r8, [r11 + 16]
    mov r9, [r11 + 24]
    movq xmm0, rcx
    movq xmm1, rdx
    movq xmm2, r8
    movq xmm3, r9
    call r10
    movsd [r14], xmm0
    lea rsp, [rbp - 32]
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

; uint64_t wow_call32(uint32_t fn, const uint32_t *args, int n)
; Calls 32-bit code with n 4-byte arguments; works for stdcall and cdecl callees alike (the
; stack is put back from rbp, which a 32-bit callee preserves). Returns edx:eax.
global wow_call32
wow_call32:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov r12, rsp
    mov ecx, edx
    lea rax, [rcx * 4 + 20]
    sub rsp, rax
    and rsp, -16
    add rsp, 12                         ; [rsp] = the return address slot, args after it, 16-aligned, below r12
    xor r8d, r8d
.copy32:
    cmp r8d, ecx
    jge .copied32
    mov r9d, [rsi + r8 * 4]
    mov [rsp + 4 + r8 * 4], r9d
    inc r8d
    jmp .copy32
.copied32:
    mov dword [rsp], wow_ret32
    mov ebp, r12d                       ; the frame, below 4 GiB like every kernel stack
    LOAD32SEGS
    mov eax, edi
    push qword SEL_CODE32
    push rax
    o64 retf

bits 32
wow_ret32:
    jmp SEL_CODE64:wow_back64

bits 64
wow_back64:
    mov ebp, ebp
    mov rsp, rbp
    mov eax, eax
    shl rdx, 32
    or rax, rdx
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

; ---------------------------------------------------------------- 32-bit runtime helpers
; These are bound directly into 32-bit programs (no mode switch): they work on the
; program's own stack and registers.
bits 32

; int _setjmp(jmp_buf) / setjmp / _setjmp3(jmp_buf, n): ebp ebx edi esi esp eip
global wow_setjmp32
wow_setjmp32:
    mov edx, [esp + 4]
    mov [edx], ebp
    mov [edx + 4], ebx
    mov [edx + 8], edi
    mov [edx + 12], esi
    lea ecx, [esp + 4]
    mov [edx + 16], ecx
    mov ecx, [esp]
    mov [edx + 20], ecx
    xor eax, eax
    ret

; void longjmp(jmp_buf, int value)
global wow_longjmp32
wow_longjmp32:
    mov edx, [esp + 4]
    mov eax, [esp + 8]
    test eax, eax
    jnz .nz
    inc eax
.nz:
    mov ebp, [edx]
    mov ebx, [edx + 4]
    mov edi, [edx + 8]
    mov esi, [edx + 12]
    mov esp, [edx + 16]
    jmp dword [edx + 20]

; long long _ftol(void): ST0 truncated to an integer in edx:eax (MSVC's float-to-int helper)
global wow_ftol32
wow_ftol32:
    sub esp, 12
    fnstcw [esp]
    mov ax, [esp]
    or ax, 0x0C00
    mov [esp + 2], ax
    fldcw [esp + 2]
    fistp qword [esp + 4]
    fldcw [esp]
    mov eax, [esp + 4]
    mov edx, [esp + 8]
    add esp, 12
    ret

; _ftol2_sse: the same, for the SSE variant's callers (the value is still in ST0)
global wow_ftol2_32
wow_ftol2_32:
    jmp wow_ftol32

; long long _allshl(long long edx:eax, int cl): MSVC's 64-bit left-shift helper
global wow_allshl32
wow_allshl32:
    cmp cl, 64
    jae .zero
    test cl, cl
    jz .done
    cmp cl, 32
    jae .big
    shld edx, eax, cl
    shl eax, cl
    ret
.big:
    sub cl, 32
    mov edx, eax
    shl edx, cl
    xor eax, eax
    ret
.zero:
    xor eax, eax
    xor edx, edx
.done:
    ret

; unsigned long long _aullshr(unsigned long long edx:eax, int cl): 64-bit right shift
global wow_aullshr32
wow_aullshr32:
    cmp cl, 64
    jae .zero
    test cl, cl
    jz .done
    cmp cl, 32
    jae .big
    shrd eax, edx, cl
    shr edx, cl
    ret
.big:
    sub cl, 32
    mov eax, edx
    shr eax, cl
    xor edx, edx
    ret
.zero:
    xor eax, eax
    xor edx, edx
.done:
    ret
