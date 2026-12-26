/* Cooperative multitasking kernel scheduler */
#include "kernel.h"

extern void switch_context(uintptr_t *old_esp, uintptr_t new_esp, uintptr_t cr3);
static task_t task0;
task_t *volatile task_current_fast = &task0;
static task_t *current = &task0;
static task_t *tasks = &task0;
static volatile int preempt_enabled;
static int next_pid = 1;
static task_t *zombies;
void (*task_kill_hook)(task_t *t);
static struct { int pid, code; } exit_ring[32];
static int exit_ring_pos;
/* Linux-layer waiters sleep on this channel; an event wakes all of them. The
 * short timeout in task_sleep_event is a safety net so a missed wakeup can
 * delay a waiter, never hang it. */
static int lx_event_chan;
static void record_exit(task_t *t) { exit_ring[exit_ring_pos].pid = t->pid; exit_ring[exit_ring_pos].code = t->exit_code; exit_ring_pos = (exit_ring_pos + 1) % 32; }
int task_exit_code(int pid) { for (int i = 0; i < 32; i++) if (exit_ring[i].pid == pid) return exit_ring[i].code; return -1; }

void task_init(void) {
    task0.pid = 0;
    strcpy(task0.name, "System");
    task0.state = TASK_READY;
    task0.cr3 = paging_kernel_root();
    task0.kind = 0;
    task0.slice_start = 0;
    task0.time_slice = 10;
    task0.priority = 0;
    task0.base_priority = 0;
    task0.preempt_count = 0;
    task0.need_resched = 0;
    task_current_fast = &task0;
}
task_t *task_current(void) { return current; }
task_t *task_list(void) { return tasks; }
task_t *task_find(int pid) { for (task_t *t = tasks; t; t = t->next) if (t->pid == pid) return t; return NULL; }
int task_count(void) { int n = 0; for (task_t *t = tasks; t; t = t->next) n++; return n; }

static void task_trampoline(void) {
    cpu_idle_flag = false;
    sti();
    current->entry(current->arg);
    task_exit(0);
}

static task_t *task_create_impl(const char *name, void (*entry)(void *), void *arg, uint32_t stack_size, bool low_stack) {
    if (!stack_size) stack_size = 64 * 1024;
    /* NULL when memory runs out (callers must check) */
    task_t *t = kzalloc(sizeof(task_t));
    if (t) t->stack = low_stack ? kmalloc_low(stack_size) : kmalloc(stack_size);
    if (!t || !t->stack) { klog("task: not enough memory to start '%s'", name); kfree(t); return NULL; }
    t->stack_size = stack_size;
    t->pid = next_pid++;
    strlcpy(t->name, name, sizeof t->name);
    t->entry = entry; t->arg = arg;
    t->cr3 = paging_kernel_root();
    t->started = timer_ticks();
    t->kind = 3;
    t->slice_start = timer_ticks();
    t->time_slice = 10;
    t->priority = 0;
    t->base_priority = 0;
    /* initial frame popped by switch_context (see src/arch/<arch>/isr.asm) */
    uintptr_t *sp = (uintptr_t *)(((uintptr_t)t->stack + stack_size) & ~(uintptr_t)15);
#ifdef __x86_64__
    *--sp = 0;                          /* alignment: rsp % 16 == 8 at the trampoline's entry */
    *--sp = (uintptr_t)task_trampoline; /* ret */
    for (int i = 0; i < 6; i++) *--sp = 0;   /* rbp rbx r12 r13 r14 r15 */
#else
    *--sp = 0;                          /* fake return for trampoline */
    *--sp = (uintptr_t)task_trampoline; /* ret */
    *--sp = 0; *--sp = 0; *--sp = 0; *--sp = 0; /* ebp ebx esi edi */
#endif
    *--sp = 0x002;                      /* eflags (IF set in trampoline) */
    t->esp = (uintptr_t)sp;
    t->state = TASK_READY;
    /* append under a short IRQ guard: preemption can reach task_exit/task_kill */
    uintptr_t f = irq_save();
    task_t *p = tasks; while (p->next) p = p->next; p->next = t;
    irq_restore(f);
    klog("task: created pid %d '%s'", t->pid, t->name);
    return t;
}
task_t *task_create(const char *name, void (*entry)(void *), void *arg, uint32_t stack_size) {
    return task_create_impl(name, entry, arg, stack_size, false);
}
/* A task whose stack is used by a 32-bit program (WoW64): the kernel stack
 * pointer becomes ESP in compatibility mode, so it must be below 4 GiB. */
task_t *task_create_low(const char *name, void (*entry)(void *), void *arg, uint32_t stack_size) {
    return task_create_impl(name, entry, arg, stack_size, true);
}
void task_set_cr3(task_t *t, uintptr_t cr3) { t->cr3 = cr3; }

#ifdef __x86_64__
extern void arch_set_kernel_stack(uintptr_t top);
extern void arch_set_user_fs(uint64_t base);
extern void lx_task_switched(task_t *t);
extern void lx_task_reaped(task_t *t);
extern void wow_task_switched(task_t *t);
static void arch_switch_to(task_t *t) {
    if (t->stack) arch_set_kernel_stack(((uintptr_t)t->stack + t->stack_size) & ~(uintptr_t)15);
    if (t->lx) lx_task_switched(t);
    if (t->kind == 2) wow_task_switched(t);            /* a 32-bit Windows program's thread: its TEB for FS */
}
#else
static void arch_switch_to(task_t *t) { (void)t; }
#endif
static void reap(void) {
    while (zombies) {
        task_t *z = zombies; zombies = z->next;
#ifdef __x86_64__
        if (z->lx) lx_task_reaped(z);
#endif
        kfree(z->stack);
        kfree(z);
    }
}
static void unlink_task(task_t *t) {
    for (task_t **pp = &tasks; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; break; }
}

volatile uint32_t gui_heartbeat;             /* last time the main (GUI) task had the CPU */
task_t *gui_task;                            /* shellmanager.exe task, once it starts */
void task_set_gui_task(task_t *t) { gui_task = t; }

static int sched_prio(task_t *t) { return t == &task0 ? -1 : t->priority; }
/* Highest-priority READY task in list order; task0 is always the lowest. */
static task_t *pick_ready_highest(void) {
    task_t *best = NULL;
    int best_prio = -2;
    for (task_t *w = tasks; w; w = w->next) {
        if (w->state != TASK_READY) continue;
        int p = sched_prio(w);
        if (!best || p > best_prio) { best = w; best_prio = p; }
    }
    return best;
}
static void schedule(int from_preempt) {
    task_t *start = current, *t = start;
    uint32_t now = timer_ticks();
    bool start_ready = start->state == TASK_READY;
    bool idled = false;
    /* When the main/GUI task yields with nothing else runnable, halt until the
     * next interrupt instead of spinning. Driver/USB/Linux callers use
     * task_yield() to poll hardware or wait for a peer; halting there for a full
     * timer tick would wreck I/O throughput, and boot_io_active polling must
     * keep running until the boot animator is ready. */
    bool idle_on_yield = !from_preempt && !boot_io_active && (start == &task0 || (gui_task && start == gui_task));
    for (;;) {
        /* wake every sleeper whose deadline has passed */
        for (task_t *w = tasks; w; w = w->next)
            if (w->state == TASK_SLEEPING && (int32_t)(now - w->wake_at) >= 0) {
                w->state = TASK_READY;
                w->wait_chan = NULL;
            }
        /* pick the highest-priority READY task, scanning after current so equal
         * priorities rotate; task0 is the idle task (lowest priority). */
        task_t *best = NULL;
        int best_prio = -2;
        t = start;
        do {
            t = t->next ? t->next : tasks;
            if (t->state == TASK_READY) {
                int p = sched_prio(t);
                if (!best || p > best_prio) { best = t; best_prio = p; }
            }
        } while (t != start);
        if (best && best != start) { t = best; break; }
        if (best == start) {
            /* Only the current task is runnable. If it yielded and has no real
             * work, halt once; a task that just woke from sleep runs immediately. */
            if (!start_ready || idled || !idle_on_yield) { t = start; break; }
            idle_hlt();
            idled = true;
            now = timer_ticks();
            continue;
        }
        /* Nothing runnable (including task0 while it sleeps): halt with
         * interrupts enabled until a timer tick or device IRQ wakes a task. */
        idle_hlt();
        idled = true;
        now = timer_ticks();
    }
    if (t == current) {
        current->need_resched = 0;
        current->slice_start = timer_ticks();
        return;
    }
    task_t *prev = current;
    current = t;
    task_current_fast = t;
    prev->need_resched = 0;
    t->need_resched = 0;
    t->slice_start = timer_ticks();
    t->switches++;
    if (from_preempt && prev->state == TASK_READY) prev->preempts++;
    gdt_set_fs_base(t->teb);
    arch_switch_to(t);
    /* A timer interrupt during idle_hlt() can reschedule away from the halted
     * task; the CPU now runs another task, so clear the halt flag here instead
     * of leaving it set (which would hide CPU time and suppress preemption). */
    cpu_idle_flag = false;
    switch_context(&prev->esp, t->esp, t->cr3);
    reap();
}
void kernel_preempt_enable(void) { preempt_enabled = 1; }
void kernel_preempt_disable(void) { preempt_enabled = 0; }
bool kernel_preempt_active(void) { return preempt_enabled != 0; }
void task_preempt_disable(void) {
    uintptr_t f = irq_save();
    task_t *t = current;
    if (t) t->preempt_count++;
    irq_restore(f);
}
void task_preempt_enable(void) {
    uintptr_t f = irq_save();
    task_t *t = current;
    if (t && t->preempt_count > 0) t->preempt_count--;
    irq_restore(f);
}
int task_preempt_depth(void) { task_t *t = task_current_fast; return t ? t->preempt_count : 0; }
void task_preempt_check(void) {
    task_t *t = current;
    if (!preempt_enabled) return;
    if (!t || t == &task0 || t->state != TASK_READY || t->preempt_count != 0 || !t->need_resched) return;
    schedule(1);
}
void task_preempt_point(void) {
    task_t *t = current;
    uintptr_t f;
    if (!preempt_enabled || !t || t == &task0 || t->state != TASK_READY || t->preempt_count != 0 || !t->need_resched) return;
    f = irq_save();
    t = current;
    if (preempt_enabled && t && t != &task0 && t->state == TASK_READY && t->preempt_count == 0 && t->need_resched)
        schedule(1);
    irq_restore(f);
}
void task_scheduler_tick(void) {
    task_t *t = current;
    if (!preempt_enabled || !t || t == &task0) return;
    if (t->state != TASK_READY || t->preempt_count != 0 || t->time_slice == 0) return;
    if ((int32_t)(timer_ticks() - t->slice_start) >= (int32_t)t->time_slice) t->need_resched = 1;
}
void task_set_time_slice(int pid, uint32_t ms) {
    uintptr_t f = irq_save();
    task_t *t;
    if (ms < 1) ms = 1;
    if (ms > 1000) ms = 1000;
    t = task_find(pid);
    if (t) t->time_slice = ms;
    irq_restore(f);
}
void task_set_priority(int pid, int prio) {
    uintptr_t f = irq_save();
    task_t *t;
    if (prio < 0) prio = 0;
    if (prio > 31) prio = 31;
    t = task_find(pid);
    if (t) { t->priority = prio; t->base_priority = prio; }
    irq_restore(f);
}
int task_priority(int pid) {
    uintptr_t f = irq_save();
    task_t *t = task_find(pid);
    int p = t ? t->priority : -1;
    irq_restore(f);
    return p;
}
void task_yield(void) {
    /* task0 only owns the GUI heartbeat before shellmanager.exe exists;
     * otherwise its idle loop would hide a genuinely stalled shell. */
    if (gui_task ? current == gui_task : current == &task0) gui_heartbeat = timer_ticks();
    uint32_t f = irq_save();
    schedule(0);
    irq_restore(f);
}
bool task_other_ready(void) {
    /* task0 is the always-READY idle task; it must not keep the GUI from
     * halting, nor count as work waiting to run. */
    for (task_t *t = tasks; t; t = t->next)
        if (t != current && t != &task0 && t->state == TASK_READY) return true;
    return false;
}
void task_sleep(uint32_t ms) {
    if (!ms) { task_yield(); return; }
    uint32_t f = irq_save();
    current->wake_at = timer_ticks() + ms;
    current->wait_chan = NULL;
    current->state = TASK_SLEEPING;
    schedule(0);
    irq_restore(f);
}
void task_wait_until(uint32_t wake_at) {
    if ((int32_t)(wake_at - timer_ticks()) <= 0) return;
    uint32_t f = irq_save();
    current->wake_at = wake_at;
    current->wait_chan = NULL;
    current->state = TASK_SLEEPING;
    schedule(0);
    irq_restore(f);
}
void task_sleep_event(uint32_t ms) {
    if (current == &task0) { task_sleep(ms); return; }
    uint32_t cap = ms ? ms : 100;
    if (cap > 100) cap = 100;
    uint32_t f = irq_save();
    current->wait_chan = &lx_event_chan;
    current->wake_at = timer_ticks() + cap;
    current->state = TASK_SLEEPING;
    schedule(0);
    current->wait_chan = NULL;
    irq_restore(f);
}
void task_wake_events(void) {
    uint32_t f = irq_save();
    for (task_t *t = tasks; t; t = t->next)
        if (t->state == TASK_SLEEPING && t->wait_chan == &lx_event_chan) {
            t->state = TASK_READY;
            t->wait_chan = NULL;
        }
    irq_restore(f);
}
void task_exit(int code) {
    cli();
    task_t *t = current;
    if (t == &task0) panic("System task exited");
    t->exit_code = code;
    klog("task: pid %d '%s' exited (%d)", t->pid, t->name, code);
    if (task_kill_hook) task_kill_hook(t);
    record_exit(t);
    t->state = TASK_DEAD;
    unlink_task(t);
    t->next = NULL;
    /* we can't free our own stack while on it: queue for reaping */
    t->next = zombies; zombies = t;
    task_t *nxt = pick_ready_highest();
    if (!nxt) {
        nxt = &task0;
        if (nxt->state == TASK_SLEEPING) { nxt->state = TASK_READY; nxt->wait_chan = NULL; }
    }
    current = nxt;
    task_current_fast = nxt;
    current->need_resched = 0;
    current->slice_start = timer_ticks();
    current->switches++;
    gdt_set_fs_base(current->teb);
    arch_switch_to(current);
    uintptr_t dummy;
    current->state = current->state == TASK_SLEEPING ? TASK_READY : current->state;
    cpu_idle_flag = false;
    switch_context(&dummy, current->esp, current->cr3);
    for (;;) hlt();
}
bool task_kill(int pid) {
    task_t *t = task_find(pid);
    if (!t || t == &task0) return false;
    if (t == current) task_exit(-1);
    uint32_t f = irq_save();
    klog("task: killed pid %d '%s'", t->pid, t->name);
    if (task_kill_hook) task_kill_hook(t);
    t->exit_code = -1; record_exit(t);
    t->state = TASK_DEAD;
    unlink_task(t);
    t->next = zombies; zombies = t;
    irq_restore(f);
    return true;
}

/* For debugging hung programs (Ctrl+Alt+Shift+F12): log each task's state and the values on
 * its stack that look like code addresses, read through the task's own address space. Match
 * them against the kernel's symbols and the "loaded ... at" lines of program modules. */
void task_dump_stacks(void) {
    extern char kernel_end[];
    static uintptr_t buf[1024];
    klog("task dump at %u ms:", timer_ticks());
    for (task_t *t = tasks; t; t = t->next) {
        if (t == current) { klog("  pid %d '%s' (running: the dumper)", t->pid, t->name); continue; }
        uintptr_t sp = t->esp, end = t->stack && sp >= (uintptr_t)t->stack && sp < (uintptr_t)t->stack + t->stack_size ? (uintptr_t)t->stack + t->stack_size : (sp | 0xFFF) + 1;
        int n = (int)MIN((end - sp) / sizeof(uintptr_t), ARRAY_LEN(buf));
        uintptr_t f = irq_save(), old;
        __asm__ volatile("mov %%cr3, %0" : "=r"(old));
        if (t->cr3 && t->cr3 != old) __asm__ volatile("mov %0, %%cr3" :: "r"(t->cr3) : "memory");
        memcpy(buf, (void *)sp, n * sizeof(uintptr_t));
        if (t->cr3 && t->cr3 != old) __asm__ volatile("mov %0, %%cr3" :: "r"(old) : "memory");
        irq_restore(f);
        klog("  pid %d '%s' state %d sp %llx:", t->pid, t->name, t->state, (unsigned long long)sp);
        char line[200]; int k = 0, shown = 0;
        for (int i = 0; i < n && shown < 96; i++) {
            uintptr_t v = buf[i];
            if (!(v >= 0x100000 && v < 0x80000000u && (v < 0x1000000 || v < (uintptr_t)kernel_end))) continue;
            k += snprintf(line + k, sizeof line - k, " %llx", (unsigned long long)v); shown++;
            if (shown % 12 == 0) { klog("   %s", line); k = 0; line[0] = 0; }
        }
        if (k) klog("   %s", line);
    }
}
