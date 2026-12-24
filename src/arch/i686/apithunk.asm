; THE WRLD OS (i686): preemption wrappers for built-in Win32 API imports
; A 16-byte thunk in the heap does:
;   push target ; push api_enter_common ; ret
; api_enter_common raises task->preempt_count, saves the original return
; address in task->api_ret_stack, and jumps to the target with
; api_leave_common as its return address so the API body runs non-preemptible.
section .text

extern task_current_fast

; task_t offsets (checked by _Static_assert in src/kernel/apithunk.c)
%define PREEMPT_OFF 144             ; offsetof(task_t, preempt_count)
%define RET_OFF 168                 ; offsetof(task_t, api_ret_stack)

global api_enter_common
global api_leave_common

api_enter_common:
    pop ecx                         ; target function
    pop eax                         ; original return address
    push ecx                        ; target back in the old return slot; args at esp+4
    mov edx, [task_current_fast]
    inc dword [edx + PREEMPT_OFF]
    mov ecx, [edx + PREEMPT_OFF]
    dec ecx
    mov [edx + ecx*4 + RET_OFF], eax
    mov ecx, [esp]                  ; target function
    mov dword [esp], api_leave_common
    jmp ecx

api_leave_common:
    ; preserve eax and edx: __int64 returns use edx:eax
    push esi
    mov esi, [task_current_fast]
    mov ecx, [esi + PREEMPT_OFF]
    dec ecx
    mov ecx, [esi + ecx*4 + RET_OFF]
    dec dword [esi + PREEMPT_OFF]
    pop esi
    push ecx
    ret
