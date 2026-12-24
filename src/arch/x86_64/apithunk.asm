; THE WRLD OS (x64): preemption wrappers for built-in Win32 API imports
; A 32-byte thunk in the heap does:
;   mov r10, target ; mov r11, api_enter_common ; jmp r11
; api_enter_common raises task->preempt_count, saves the original return
; address in task->api_ret_stack, and tail-jumps to the target with
; api_leave_common as its return address so the API body runs non-preemptible.
bits 64
section .text

extern task_current_fast

; task_t offsets (checked by _Static_assert in src/kernel/apithunk.c)
%define PREEMPT_OFF 192             ; offsetof(task_t, preempt_count)
%define RET_OFF 216                 ; offsetof(task_t, api_ret_stack)

global api_enter_common
global api_leave_common

api_enter_common:
    pop rax                         ; original return address; args stay at rsp+8
    push r10                        ; target back in the old return slot
    mov r11, [rel task_current_fast]
    inc dword [r11 + PREEMPT_OFF]
    mov r10d, [r11 + PREEMPT_OFF]
    dec r10d
    mov [r11 + r10*8 + RET_OFF], rax
    mov r10, [rsp]                  ; target function
    lea r11, [rel api_leave_common]
    mov [rsp], r11
    jmp r10

api_leave_common:
    mov r11, [rel task_current_fast]
    mov r10d, [r11 + PREEMPT_OFF]
    dec r10d
    mov r10, [r11 + r10*8 + RET_OFF]
    dec dword [r11 + PREEMPT_OFF]
    push r10
    ret
