/* Per-task preemption guard thunks for built-in Win32 API imports.
 * Every built-in API function is bound through a tiny executable stub that
 * raises task->preempt_count, saves the caller's return address in
 * task->api_ret_stack, and tail-calls the implementation. The matching
 * api_leave_common restores the return address and lowers preempt_count. */
#include "kernel.h"

extern void api_enter_common(void);

/* Must match PREEMPT_OFF/RET_OFF in src/arch/<arch>/apithunk.asm. */
#ifdef __x86_64__
_Static_assert(offsetof(task_t, preempt_count) == 192, "x64 task_t preempt_count offset");
_Static_assert(offsetof(task_t, api_ret_stack) == 216, "x64 task_t api_ret_stack offset");
_Static_assert(offsetof(task_t, api_ret_stack) == offsetof(task_t, preempt_count) + 24, "x64 RET_OFF");
#define APITHUNK_SIZE 32
#else
_Static_assert(offsetof(task_t, preempt_count) == 144, "i686 task_t preempt_count offset");
_Static_assert(offsetof(task_t, api_ret_stack) == 168, "i686 task_t api_ret_stack offset");
_Static_assert(offsetof(task_t, api_ret_stack) == offsetof(task_t, preempt_count) + 24, "i686 RET_OFF");
#define APITHUNK_SIZE 16
#endif

#define APITHUNK_MAX 4096
typedef struct { void *fn, *thunk; } apithunk_ent_t;
static apithunk_ent_t *apithunk_tab;
static int apithunk_count;

void *apithunk_wrap(void *fn) {
    uintptr_t f;
    uint8_t *p;
    int i;
    if (!fn) return NULL;
    f = irq_save();
    if (!apithunk_tab) apithunk_tab = kzalloc(APITHUNK_MAX * sizeof *apithunk_tab);
    if (!apithunk_tab) { irq_restore(f); return fn; }
    for (i = 0; i < apithunk_count; i++)
        if (apithunk_tab[i].fn == fn) {
            void *w = apithunk_tab[i].thunk;
            irq_restore(f);
            return w;
        }
    if (apithunk_count >= APITHUNK_MAX) { irq_restore(f); return fn; }
    p = kzalloc(APITHUNK_SIZE);
    if (!p) { irq_restore(f); return fn; }
#ifdef __x86_64__
    {
        uint64_t target = (uint64_t)(uintptr_t)fn;
        uint64_t enter = (uint64_t)(uintptr_t)api_enter_common;
        p[0] = 0x49; p[1] = 0xBA; memcpy(p + 2, &target, 8);       /* mov r10, target */
        p[10] = 0x49; p[11] = 0xBB; memcpy(p + 12, &enter, 8);     /* mov r11, api_enter_common */
        p[20] = 0x41; p[21] = 0xFF; p[22] = 0xE3;                  /* jmp r11 */
    }
#else
    {
        uint32_t target = (uint32_t)(uintptr_t)fn;
        uint32_t enter = (uint32_t)(uintptr_t)api_enter_common;
        p[0] = 0x68; memcpy(p + 1, &target, 4);                    /* push target */
        p[5] = 0x68; memcpy(p + 6, &enter, 4);                     /* push api_enter_common */
        p[10] = 0xC3;                                              /* ret */
    }
#endif
    __builtin___clear_cache((char *)p, (char *)p + APITHUNK_SIZE);
    apithunk_tab[apithunk_count].fn = fn;
    apithunk_tab[apithunk_count].thunk = p;
    apithunk_count++;
    irq_restore(f);
    return p;
}
