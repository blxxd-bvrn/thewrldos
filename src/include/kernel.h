#ifndef KERNEL_H
#define KERNEL_H
#include "types.h"
#include "lib.h"

#define OS_NAME     "THE WRLD OS"
#ifdef __x86_64__
#define OS_EDITION  "Home Edition x64"
#define OS_ARCH_DESC "64-bit operating system (x86-64 long mode, 4-level paging)"
#define OS_KERNEL_DESC "64-bit x86-64 kernel: long mode, IDT, PIC, PIT, 4-level paging, heap, scheduler"
#define OS_EXE_DESC "64-bit (x64)"
#define OS_MACHINE "x86_64"
#else
#define OS_EDITION  "Home Edition"
#define OS_ARCH_DESC "32-bit operating system (i686 protected mode, 4 MiB paging)"
#define OS_KERNEL_DESC "32-bit x86 kernel: GDT/IDT, PIC, PIT, paging, heap, scheduler"
#define OS_EXE_DESC "32-bit (x86)"
#define OS_MACHINE "i686"
#endif
#define OS_VERSION  "Pre-Alpha 2 V1"
#define OS_VERSION_NUM "0.2"   /* where a number is wanted: uname -r */
extern char computer_name[32];

/* ---- port I/O ---- */
static inline void outb(uint16_t p, uint8_t v) { __asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline uint8_t inb(uint16_t p) { uint8_t v; __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline void outw(uint16_t p, uint16_t v) { __asm__ volatile("outw %0,%1"::"a"(v),"Nd"(p)); }
static inline uint16_t inw(uint16_t p) { uint16_t v; __asm__ volatile("inw %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline void outl(uint16_t p, uint32_t v) { __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint32_t inl(uint16_t p) { uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline void io_wait(void) { outb(0x80, 0); }
static inline void cli(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void sti(void) { __asm__ volatile("sti" ::: "memory"); }
static inline uintptr_t irq_save(void) { uintptr_t f; __asm__ volatile("pushf; pop %0; cli":"=r"(f)::"memory"); return f; }
static inline void irq_restore(uintptr_t f) { __asm__ volatile("push %0; popf"::"r"(f):"memory","cc"); }
/* Set while the CPU is actually halted waiting for the next interrupt; the timer
 * counts those ticks as idle time instead of the current task's cpu_ms. */
extern volatile bool cpu_idle_flag;
/* Halt until the next interrupt with interrupts enabled, even when called with
 * IF clear (as the scheduler does), then restore the caller's IF. `sti; hlt` is
 * atomic with respect to interrupt delivery, so a pending wakeup cannot be lost
 * between setting cpu_idle_flag and entering hlt. */
static inline void cpu_idle_halt(void) {
    uintptr_t f = irq_save();
    cpu_idle_flag = true;
    __asm__ volatile("sti; hlt" ::: "memory");
    cli();
    cpu_idle_flag = false;
    irq_restore(f);
}
/* Wait for the next interrupt, counted as idle time (Task Manager, uptime): every
 * "nothing to do until something happens" wait uses this, not a bare hlt. A task
 * spinning in a yield loop never sets cpu_idle_flag, so its timer ticks go to
 * cpu_ms rather than idle_ticks. */
static inline void idle_hlt(void) { cpu_idle_halt(); }
/* Keep a raw hlt safe and accounted too: with IF set it behaves like idle_hlt;
 * with IF clear (panic/reboot/early boot) it keeps the old halted-CPU behaviour. */
static inline void hlt(void) {
    uintptr_t f = irq_save();
    cpu_idle_flag = true;
    if (f & 0x200) __asm__ volatile("sti; hlt" ::: "memory");
    else __asm__ volatile("hlt" ::: "memory");
    cli();
    cpu_idle_flag = false;
    irq_restore(f);
}


/* ---- interrupts ---- */
#ifdef __x86_64__
#define ARCH_NAME "x64"
#define ARCH_BITS 64
/* pushed by src/arch/x86_64/isr.asm; the e* names hold the full 64-bit registers */
typedef struct regs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t edi, esi, ebp, ebx, edx, ecx, eax;
    uint64_t int_no, err_code;
    uint64_t eip, cs, eflags, esp, ss;
} regs_t;
#else
#define ARCH_NAME "x86"
#define ARCH_BITS 32
typedef struct regs {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;
    uint32_t int_no, err_code;
    uint32_t eip, cs, eflags;
} regs_t;
#endif
typedef void (*irq_handler_t)(regs_t *r);
void gdt_init(void);
void gdt_set_fs_base(uintptr_t base);    /* x86: FS segment base; x64: GS base (the TEB) */
void idt_init(void);
void irq_install(int irq, irq_handler_t h);

/* ---- logging / serial ---- */
void serial_init(void);
void serial_write(const char *s);
void klog(const char *fmt, ...);
const char *klog_buffer(void);
void panic(const char *fmt, ...);
extern bool boot_verbose;

/* ---- timer / rtc ---- */
#define TIMER_HZ 250
#define TIMER_STEP_MS (1000 / TIMER_HZ)   /* ticks still count milliseconds */
extern void (*timer_tick_hook)(uint32_t ticks);
struct regs;
extern void (*watchdog_hook)(struct regs *r, uint32_t ticks);   /* timer interrupt, every 64 ms */
void timer_init(void);
void timer_check(void);               /* after sti(): falls back to the local APIC if IRQ0 is silent */
bool timer_pit_wait_us(uint32_t us);  /* PIT channel 2 polled delay, works with interrupts off */
void timer_eoi(void);                 /* acknowledge a local APIC timer interrupt */
bool timer_using_lapic(void);         /* true when IRQ0 no longer comes from the 8259 */
uint32_t timer_ticks(void);           /* milliseconds since boot */
extern volatile uint32_t idle_ticks;
extern bool boot_force_lapic;         /* "lapic" on the kernel command line */
extern bool boot_nosmp;               /* "nosmp": leave the other processors asleep */
void idt_set_gate(int n, uintptr_t handler);
typedef struct { int year, month, day, hour, minute, second, weekday; } rtc_time_t;
void rtc_read(rtc_time_t *t);
void rtc_now(rtc_time_t *t);          /* rtc + timezone offset applied */
extern int tz_offset_minutes;
void sleep_ms(uint32_t ms);
extern bool boot_io_active;               /* early device initialization: delays/polls schedule bootanim */
void boot_io_yield(void);                 /* no-op for shared drivers after that initialization window */
void speaker_beep(uint32_t freq, uint32_t ms);

/* ---- input ---- */
enum {
    KEY_ESC = 0x100, KEY_BACKSPACE, KEY_TAB, KEY_ENTER, KEY_LCTRL, KEY_LSHIFT, KEY_RSHIFT,
    KEY_LALT, KEY_CAPS, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8,
    KEY_F9, KEY_F10, KEY_F11, KEY_F12, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
    KEY_HOME, KEY_END, KEY_PGUP, KEY_PGDN, KEY_INSERT, KEY_DELETE, KEY_WIN, KEY_MENU, KEY_NUMLOCK
};
#define MOD_SHIFT 1
#define MOD_CTRL  2
#define MOD_ALT   4
#define MOD_KEYPAD 8    /* the key is on the numeric keypad (Mouse Keys) */
typedef struct { int key; char ch; bool pressed; int mods; } key_event_t;
void keyboard_init(void);
bool keyboard_poll(key_event_t *ev);
int keyboard_mods(void);                     /* MOD_* held now */
void keyboard_scancode(uint8_t code);        /* USB HID boot report -> PS/2 set-1 byte */
void keyboard_scancode_ext(uint8_t prefix, uint8_t code);   /* atomic E0-prefixed pair */
void mouse_init(int w, int h);
void mouse_set_bounds(int w, int h);
void mouse_keys_move(int dx, int dy, int buttons);   /* Mouse Keys: move by pixels, set the buttons */
int ps2_detected(void);                          /* 1 controller, 2 mouse, 4 wheel */
typedef struct { int x, y; int buttons; int wheel; } mouse_state_t;
bool mouse_poll(mouse_state_t *st);   /* returns true if changed */
extern int mouse_speed;               /* 1..10 */
extern bool mouse_swap_buttons;

/* ---- memory ---- */
void mm_init(void);
void *kmalloc(size_t n);
void *kzalloc(size_t n);
void *krealloc(void *p, size_t n);
void kfree(void *p);
void *kmalloc_aligned(size_t n, size_t align);
void *kmalloc_low(size_t n);                 /* below 4 GiB: process tables/images (32-bit refs) */
void *kzalloc_low(size_t n);
void *krealloc_low(void *p, size_t n);
void *kmalloc_aligned_low(size_t n, size_t align);
size_t kmalloc_usable(void *p);
void kfree_aligned(void *p);
uint64_t mm_total(void);
uint64_t mm_used(void);
uint64_t mm_phys_total(void);
uint64_t mm_identity_limit(void);                     /* highest physical address the identity map covers */
void mm_init_pat(void);                               /* set the final PAT before APs copy it */
uintptr_t paging_kernel_root(void);                   /* CR3 of the kernel address space */
#ifdef __x86_64__
uintptr_t vm_space_new(void);                          /* a private address space sharing the kernel's 0..4 GiB */
bool vm_map_2m(uintptr_t space, uint64_t va, uintptr_t pa);   /* map one 2 MiB page */
bool vm_map_4k(uintptr_t space, uint64_t va, uintptr_t pa);   /* map one 4 KiB page */
void vm_space_free(uintptr_t space);
#else
uint32_t *paging_kernel_dir(void);
uint32_t *paging_new_dir(void);
void paging_free_dir(uint32_t *dir);
#endif
void paging_set_uncached(uintptr_t addr);
void paging_set_wc(uintptr_t addr, uint32_t size);
uintptr_t paging_map_framebuffer(uint64_t physical, uint32_t size, bool *write_combining);
uintptr_t paging_map_mmio(uint64_t physical, uint32_t size); /* uncached; x64 supports high PCI BARs */
static inline uint64_t dma_addr(const void *p) { return (uint64_t)(uintptr_t)p; }   /* memory is identity-mapped */

/* ---- tasks (cooperative kernel scheduler) ---- */
enum { TASK_READY, TASK_SLEEPING, TASK_BLOCKED, TASK_DEAD };
typedef struct task {
    int pid;
    char name[48];
    int state;
    uintptr_t esp;
    uint8_t *stack;
    uint32_t stack_size;
    uintptr_t cr3;
    uint32_t wake_at;
    uint32_t cpu_ms;
    uint32_t started;
    uint32_t mem_bytes;
    void (*entry)(void *);
    void *arg;
    void *proc;                 /* PE process data if any */
    void *console;              /* attached console */
    uintptr_t teb;              /* FS (x86) / GS (x64) base */
    int exit_code;
    int kind;                   /* 0 kernel, 1 shell, 2 win32, 3 app, 4 linux */
    void *lx;                   /* Linux thread (src/linux) if any */
    struct task *next;
    void *wait_chan;            /* event wait channel (task_sleep_event), or NULL for timed sleep */
    /* ---- preemptive scheduler (appended; mirrored by rust/src/kernel/lx Task) ----
     * slice_start/time_slice are milliseconds; higher priority runs first (0..31).
     * preempt_count is raised around non-preemptible kernel API/syscall/VFS sections;
     * api_ret_stack is used by the Win32 import thunks (src/kernel/apithunk.c). */
    uint32_t slice_start;
    uint32_t time_slice;
    int priority;
    int base_priority;
    int preempt_count;
    volatile int need_resched;
    uint32_t switches;
    uint32_t preempts;
    uint32_t cpu_wait_ms;
    int flags;
    uintptr_t api_ret_stack[32];
} task_t;
void task_init(void);
task_t *task_create(const char *name, void (*entry)(void *), void *arg, uint32_t stack_size);
task_t *task_create_low(const char *name, void (*entry)(void *), void *arg, uint32_t stack_size);
void task_yield(void);
bool task_other_ready(void);        /* another task is READY (so don't idle-halt) */
/* Kernel preemption is turned on once boot is complete (kmain, after the shell task
 * exists). Explicit task_sleep/task_yield always work, before and after. */
void kernel_preempt_enable(void);
void kernel_preempt_disable(void);
bool kernel_preempt_active(void);
/* Per-task guard for short critical sections; a task with preempt_count > 0 is not
 * switched out by the timer (explicit sleeps/yields still work). */
void task_preempt_disable(void);
void task_preempt_enable(void);
int task_preempt_depth(void);
/* Service a pending time-slice (safe point); task_preempt_check is called from the
 * interrupt/syscall return paths with interrupts disabled. */
void task_preempt_point(void);
void task_preempt_check(void);
void task_scheduler_tick(void);
void task_set_time_slice(int pid, uint32_t ms);
void task_set_priority(int pid, int prio);   /* higher runs first, clamped to 0..31 */
int task_priority(int pid);
extern task_t *volatile task_current_fast;   /* current task, for the import thunks */
extern volatile uint32_t gui_heartbeat;
extern task_t *gui_task;
void task_set_gui_task(task_t *t);
extern bool setup_text_active;      /* Setup owns the screen; its long formats are not a GUI hang */
void task_sleep(uint32_t ms);
/* Sleep until the absolute millisecond timestamp wake_at (timer_ticks() units). */
void task_wait_until(uint32_t wake_at);
/* Wait for a Linux-layer event (or a short safety timeout): the caller loops and
 * rechecks its condition, and task_wake_events() makes it runnable immediately. */
void task_sleep_event(uint32_t ms);
void task_wake_events(void);
void task_exit(int code);
bool task_kill(int pid);
int task_exit_code(int pid);
task_t *task_current(void);
task_t *task_find(int pid);
task_t *task_list(void);
int task_count(void);
void task_set_cr3(task_t *t, uintptr_t cr3);
extern void (*task_kill_hook)(task_t *t);

/* ---- misc hardware ---- */
void cpu_get_info(char *vendor, char *brand);
typedef struct { uint8_t bus, dev, fn; uint16_t vendor, device; uint8_t cls, sub, prog; } pci_dev_t;
int pci_scan(pci_dev_t *out, int max);
int pci_list(pci_dev_t **out);            /* all devices (cached) */
void pci_rescan(void);                    /* drop the cache and scan again */
uintptr_t pci_bar(const pci_dev_t *p, int i, bool *is_io);
uint64_t pci_bar64(const pci_dev_t *p, int i, bool *is_io);
void pci_enable(const pci_dev_t *p, bool io, bool mem);   /* + bus mastering, INTx off */
uint32_t pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off);
void pci_cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v);
bool cpu_has_rdrand(void);
static inline uint64_t rdtsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
const char *pci_class_name(uint8_t cls, uint8_t sub);
const char *pci_vendor_name(uint16_t v);
void system_poweroff(void);   /* returns if power-off is not supported */
void acpi_init(void);
bool acpi_poweroff(void);
void acpi_reset(void);
const char *acpi_describe(void);
void system_reboot(void);

/* ---- boot info ---- */
typedef struct {
    uintptr_t addr; uint32_t pitch, width, height, bpp;
    uint64_t physical;
    uint8_t red_pos, red_bits, green_pos, green_bits, blue_pos, blue_bits;
    bool write_combining;
    /* WRLD Basic Display may render a smaller logical desktop and scale it to
     * the firmware scanout; out_width/out_height are 0 when scanout == desktop. */
    uint32_t out_width, out_height;
} fb_info_t;
extern fb_info_t fb_info;
bool video_boot_framebuffer(void);
/* display drivers (video.c) */
void video_init(void);
const char *video_driver_name(void);
bool video_can_set_mode(void);
bool video_mode_ok(int w, int h);
bool video_set_mode(int w, int h);
int video_mode_count(void);                /* standard desktop-size candidates */
bool video_mode_at(int index, int *w, int *h);
bool video_mode_scaled(int w, int h);      /* Basic Display would software-scale this mode */
void video_scanout_size(int *w, int *h);   /* physical scanout size of the active display */
void video_update(int x, int y, int w, int h);
extern uint8_t *initrd_data;
extern uintptr_t w32_dll_area; extern uint32_t w32_dll_area_size;   /* x86: address range for Win32 DLLs (mm.c), or 0 */
extern uint32_t initrd_size;
extern bool boot_safe_mode;
#endif
