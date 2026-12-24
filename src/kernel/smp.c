/* The other processors as compute workers.
 *
 * THE WRLD OS schedules its tasks on the boot processor only. The application
 * processors (APs) are started here and then do one thing: run jobs that smp_run hands
 * out (pieces of a 3D draw), pure computation on memory the job owns, with no kernel
 * calls, no allocation and no task switching. Interrupts stay off on them except while
 * they sleep in hlt, from which an inter-processor interrupt (vector SMP_WAKE) wakes
 * them; the device interrupts keep going to the boot processor.
 *
 * Start-up: ACPI MADT lists the enabled logical processors and their APIC/x2APIC IDs
 * (falling back to a broadcast INIT-SIPI-SIPI when no MADT is present).  Each AP is
 * started with the level-triggered INIT assert/deassert sequence and two SIPIs; the
 * trampoline (src/arch/<arch>/ap.asm, copied to TRAMP) brings it into the kernel's
 * mode on the kernel's page tables with its own stack.  Up to 128 logical processors
 * are supported (for example two 64-core sockets), using x2APIC MSRs when the CPU
 * supports them. "nosmp" on the command line keeps them asleep. */
#include "kernel.h"
#include "smp.h"
#include "apic.h"
#include "acpi_tables.h"

#define TRAMP 0x8000u
#define STACK 65536u
#define SMP_WAKE 0xF1

extern const uint8_t ap_tramp_start[], ap_tramp_end[], ap_tramp_params[];
typedef struct PACKED { uint32_t cr3, cr4, cr0, efer; uint64_t stacks; uint32_t stacksz, count; uint64_t entry; uint32_t max; } tparams_t;
typedef struct PACKED { uint16_t limit; uintptr_t base; } dptr_t;

static uint8_t *stacks;
static dptr_t gdtr, idtr;
static uint64_t pat, xcr0; static bool have_pat, have_xsave;
static volatile int online;                  /* APs that reached their loop */
static volatile uint8_t cpu_slot_valid[MAX_CPUS];
static smp_cpu_info_t cpu_infos[MAX_CPUS];
static bool smp_x2apic;
int smp_workers_n = 1;                       /* processors that take part in smp_run, the boot one included */

/* the current job */
static void (*volatile job_fn)(void *arg, int worker, int nworkers);
static void *volatile job_arg;
static volatile uint32_t job_seq, job_done;
static volatile int job_n;
static volatile int busy;

static uint64_t rdmsr_(uint32_t m) { uint32_t lo, hi; __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m)); return (uint64_t)hi << 32 | lo; }
static void wrmsr_(uint32_t m, uint64_t v) { __asm__ volatile("wrmsr" :: "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
static void cpuid_count_(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}

/* Fill one processor's topology entry from CPUID leaf 0x1F (or 0x0B, or leaf 1).
 * The shifts describe how the hardware APIC ID is composed: thread bits, core bits,
 * package bits.  The highest valid subleaf gives the logical count per package. */
static void fill_cpu_info(int slot, uint32_t apic_id) {
    smp_cpu_info_t *ci = &cpu_infos[slot];
    memset(ci, 0, sizeof *ci);
    ci->apic_id = apic_id;
    ci->is_bsp = slot == 0;
    ci->x2apic = apic_x2apic() ? 1 : 0;
    uint32_t maxleaf, b, c, d;
    cpuid_count_(0, 0, &maxleaf, &b, &c, &d);
    uint32_t leaf = maxleaf >= 0x1F ? 0x1F : (maxleaf >= 0x0B ? 0x0B : 0);
    uint32_t smt_shift = 0, core_shift = 0, pkg_shift = 0;
    uint32_t threads = 1, logical = 1;
    bool have = false;
    if (leaf) {
        for (uint32_t sub = 0; sub < 8; sub++) {
            uint32_t a, bb, cc, dd;
            cpuid_count_(leaf, sub, &a, &bb, &cc, &dd);
            uint32_t type = (cc >> 8) & 0xFF;
            if (!type) break;
            uint32_t shift = a & 0x1F;
            uint32_t count = bb & 0xFFFF;
            if (type == 1) { smt_shift = shift; if (count) threads = count; }
            else if (type == 2) core_shift = shift;
            if (count) logical = count;
            pkg_shift = shift;
            have = true;
        }
    }
    if (!have) {
        uint32_t a, bb, cc, dd;
        cpuid_count_(1, 0, &a, &bb, &cc, &dd);
        uint32_t lp = (dd & (1u << 28)) ? ((bb >> 16) & 0xFFu) : 1u;
        if (!lp) lp = 1;
        logical = lp;
        while (pkg_shift < 31 && (1u << pkg_shift) < logical) pkg_shift++;
        smt_shift = 0; threads = 1; core_shift = pkg_shift;
    }
    if (pkg_shift < core_shift) pkg_shift = core_shift;
    if (pkg_shift > 31) pkg_shift = 31;
    if (core_shift > 31) core_shift = 31;
    if (smt_shift > pkg_shift) smt_shift = pkg_shift;
    uint32_t core_bits = pkg_shift - smt_shift;
    uint32_t core_mask = core_bits >= 32 ? 0xFFFFFFFFu : ((1u << core_bits) - 1);
    ci->package_id = apic_id >> pkg_shift;
    ci->core_id = (apic_id >> smt_shift) & core_mask;
    ci->threads_per_core = threads ? threads : 1;
    ci->logical_per_package = logical ? logical : 1;
    ci->cores_per_package = ci->logical_per_package / ci->threads_per_core;
    if (!ci->cores_per_package) ci->cores_per_package = 1;
}

/* the wake-up interrupt: acknowledge it and return (to after the hlt).  Written in
 * assembly because the EOI differs between xAPIC MMIO and x2APIC MSR mode. */
#ifdef __x86_64__
__asm__(
".globl smp_wake_isr\n"
"smp_wake_isr:\n"
" push %rax\n push %rcx\n push %rdx\n"
" cmpl $0, apic_x2apic_flag(%rip)\n"
" je 1f\n"
" xor %eax, %eax\n xor %edx, %edx\n mov $0x80B, %ecx\n wrmsr\n jmp 2f\n"
"1:\n"
" mov apic_eoi_mmio(%rip), %rax\n"
" test %rax, %rax\n jz 2f\n"
" movl $0, (%rax)\n"
"2:\n"
" pop %rdx\n pop %rcx\n pop %rax\n iretq\n");
#else
__asm__(
".globl smp_wake_isr\n"
"smp_wake_isr:\n"
" push %eax\n push %ecx\n push %edx\n"
" cmpl $0, apic_x2apic_flag\n"
" je 1f\n"
" xor %eax, %eax\n xor %edx, %edx\n mov $0x80B, %ecx\n wrmsr\n jmp 2f\n"
"1:\n"
" mov apic_eoi_mmio, %eax\n"
" test %eax, %eax\n jz 2f\n"
" movl $0, (%eax)\n"
"2:\n"
" pop %edx\n pop %ecx\n pop %eax\n iret\n");
#endif
extern void smp_wake_isr(void);

static void ap_park(void) { for (;;) __asm__ volatile("cli; hlt"); }

static void ap_main(int idx) {
    int tramp_slot = idx + 1;
    if (tramp_slot >= MAX_CPUS) ap_park();
    __asm__ volatile("lgdt %0" :: "m"(gdtr));
    __asm__ volatile("lidt %0" :: "m"(idtr));
#ifdef __x86_64__
    __asm__ volatile("mov $0x10, %%ax; mov %%ax, %%ds; mov %%ax, %%es; mov %%ax, %%ss" ::: "ax");
#endif
    __asm__ volatile("fninit");
    uint32_t mxcsr = 0x1F80; __asm__ volatile("ldmxcsr %0" :: "m"(mxcsr));
    if (have_xsave) __asm__ volatile("xsetbv" :: "c"(0), "a"((uint32_t)xcr0), "d"((uint32_t)(xcr0 >> 32)));
    if (have_pat) wrmsr_(0x277, pat);
    apic_init_ap();
#ifdef __x86_64__
    /* Keep the AP's syscall MSRs consistent with the BSP even though the worker
     * contract never enters user mode; this avoids a latent #UD/zero-vector trap. */
    extern void syscall_entry(void);
    wrmsr_(0xC0000080, rdmsr_(0xC0000080) | 1ull);
    wrmsr_(0xC0000081, (0x18ull << 48) | (0x08ull << 32));
    wrmsr_(0xC0000082, (uintptr_t)syscall_entry);
    wrmsr_(0xC0000084, 0x47700);
#endif
    uint32_t id = apic_id();
    /* Assign a dense worker slot (1..online) atomically.  The trampoline's
     * arrival index is not dense if an AP never reaches this loop; smp_run
     * waits for max_workers-1 completions and would spin forever on a gap. */
    int me = __sync_add_and_fetch(&online, 1);
    if (me >= MAX_CPUS) { __sync_sub_and_fetch(&online, 1); ap_park(); }
    fill_cpu_info(me, id);
    __sync_synchronize();
    cpu_slot_valid[me] = 1;
    __sync_synchronize();
    uint32_t seen = 0;
    for (;;) {
        /* sleep until a job with a new number; sti;hlt cannot miss the interrupt */
        __asm__ volatile("cli");
        while (job_seq == seen) { __asm__ volatile("sti; hlt; cli" ::: "memory"); }
        seen = job_seq;
        __sync_synchronize();
        if (me < job_n) {
            job_fn(job_arg, me, job_n);
            __sync_fetch_and_add(&job_done, 1);
        }
    }
}

static bool ap_seen(uint32_t apic_id) {
    for (int s = 1; s < MAX_CPUS; s++)
        if (cpu_slot_valid[s] && cpu_infos[s].apic_id == apic_id) return true;
    return false;
}

void smp_init(void) {
    extern bool boot_nosmp;
    bool apic_ok = apic_init_bsp();
    smp_x2apic = apic_ok && apic_x2apic();
    uint32_t bsp_id = apic_ok ? apic_id() : apic_id_cpuid();
    fill_cpu_info(0, bsp_id);
    cpu_slot_valid[0] = 1;
    if (boot_nosmp) { klog("smp: other processors left asleep (nosmp)"); return; }
    if (!apic_ok) { klog("smp: no local APIC; running on one processor"); return; }
    uint32_t a, b, c, d;
    cpuid_count_(1, 0, &a, &b, &c, &d);
    if (!(d & (1u << 9))) return;                                  /* no local APIC */
    uint32_t logical = (d & (1u << 28)) ? (b >> 16) & 255 : 1;

    /* Build the list of processors to start from MADT, or use broadcast as a
     * fallback when the firmware did not publish a usable CPU list. */
    uint32_t targets[MAX_CPUS];
    int ntargets = 0;
    const acpi_topology_t *topo = acpi_topology();
    bool directed = false;
    if (topo && topo->enabled_count > 0) {
        directed = true;
        int skipped = 0;
        for (int i = 0; i < topo->cpu_count; i++) {
            const acpi_cpu_t *cu = &topo->cpus[i];
            if (!cu->enabled) continue;
            if (cu->apic_id == bsp_id) continue;
            if (cu->apic_id == 0xFFFFFFFFu) { skipped++; continue; }
            if (!smp_x2apic && cu->apic_id > 255) { skipped++; continue; }
            if (ntargets >= MAX_CPUS - 1) { skipped++; continue; }
            targets[ntargets++] = cu->apic_id;
        }
        if (skipped)
            klog("smp: %d MADT processor%s cannot be addressed in %s mode", skipped,
                 skipped == 1 ? "" : "s", smp_x2apic ? "x2APIC" : "xAPIC");
        if (ntargets == 0) {
            smp_workers_n = 1;
            klog("smp: 1 logical processor online (%s, MADT enabled %d)", smp_x2apic ? "x2APIC" : "xAPIC", topo->enabled_count);
            return;
        }
    } else {
        klog("smp: no usable MADT CPU list; starting processors by broadcast");
    }

    /* what each AP copies */
    __asm__ volatile("sgdt %0" : "=m"(gdtr));
    __asm__ volatile("sidt %0" : "=m"(idtr));
    have_pat = (d & (1u << 16)) != 0; if (have_pat) pat = rdmsr_(0x277);
    uintptr_t cr0, cr3 = 0, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    if (cr0 & (1u << 31)) cr3 = paging_kernel_root();
    have_xsave = (cr4 & (1u << 18)) != 0;
    if (have_xsave) { uint32_t lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); xcr0 = (uint64_t)hi << 32 | lo; }
    idt_set_gate(SMP_WAKE, (uintptr_t)smp_wake_isr);
    size_t n = ap_tramp_end - ap_tramp_start;
    uint8_t save[1024];
    if (n > sizeof save) { klog("smp: startup trampoline too large (%u bytes)", (unsigned)n); return; }
    stacks = kmalloc(STACK * MAX_CPUS);
    if (!stacks) { klog("smp: could not allocate processor stacks"); return; }
    /* the trampoline in low memory; what was there comes back afterwards */
    uint8_t *t = (uint8_t *)(uintptr_t)TRAMP;
    memcpy(save, t, n);
    memcpy(t, ap_tramp_start, n);
    tparams_t *p = (tparams_t *)(t + (ap_tramp_params - ap_tramp_start));
    p->cr3 = (uint32_t)cr3; p->cr4 = (uint32_t)cr4; p->cr0 = (uint32_t)cr0;
#ifdef __x86_64__
    uint64_t efer = rdmsr_(0xC0000080);
    p->efer = (uint32_t)(efer & ((1ull << 0) | (1ull << 8) | (1ull << 11)));   /* SCE, LME, NXE as here */
#else
    p->efer = 0;
#endif
    p->stacks = (uintptr_t)stacks; p->stacksz = STACK; p->count = 0;
    p->entry = (uintptr_t)ap_main; p->max = MAX_CPUS - 1;
    __sync_synchronize();

    if (directed) {
        for (int i = 0; i < ntargets; i++) apic_send_init(targets[i], true);
        timer_pit_wait_us(10000);
        for (int i = 0; i < ntargets; i++) apic_send_init(targets[i], false);
        timer_pit_wait_us(200);
        for (int i = 0; i < ntargets; i++) apic_send_sipi(targets[i], TRAMP >> 12);
        timer_pit_wait_us(200);
        for (int i = 0; i < ntargets; i++) apic_send_sipi(targets[i], TRAMP >> 12);
    } else {
        apic_send_init_all_excl_self(true);
        timer_pit_wait_us(10000);
        apic_send_init_all_excl_self(false);
        timer_pit_wait_us(200);
        apic_send_sipi_all_excl_self(TRAMP >> 12);
        timer_pit_wait_us(200);
        apic_send_sipi_all_excl_self(TRAMP >> 12);
    }

    uint32_t t0 = timer_ticks();
    int retries = 0;
    if (directed) {
        while (online < ntargets && timer_ticks() - t0 < 5000) {
            uint32_t elapsed = timer_ticks() - t0;
            if (retries < 3 && elapsed >= (uint32_t)(250 + retries * 750)) {
                int missing = 0;
                for (int i = 0; i < ntargets; i++)
                    if (!ap_seen(targets[i])) { apic_send_sipi(targets[i], TRAMP >> 12); missing++; }
                if (!missing) break;
                retries++;
            }
            boot_io_yield();
        }
    } else {
        /* Without a CPU list, let the trampoline's arrival counter settle. */
        while (timer_ticks() - t0 < 300) boot_io_yield();
        int started = (int)p->count;
        while (online < started && timer_ticks() - t0 < 5000) boot_io_yield();
    }

    int started = (int)p->count;
    int online_now = online;
    if (online_now > MAX_CPUS - 1) online_now = MAX_CPUS - 1;
    smp_workers_n = 1 + online_now;
    bool restore = started <= MAX_CPUS - 1 && online_now >= started;
    if (directed) restore = restore && online_now >= ntargets;
    if (restore) memcpy(t, save, n);
    else klog("smp: leaving the startup trampoline at %x resident (%d started, %d online)", TRAMP, started, online_now);
    klog("smp: %d logical processor%s online (%s; %s; %d worker%s)",
         smp_workers_n, smp_workers_n == 1 ? "" : "s", smp_x2apic ? "x2APIC" : "xAPIC",
         directed && topo ? "MADT CPU list" : "broadcast start", smp_workers_n, smp_workers_n == 1 ? "" : "s");
    if (directed && online_now < ntargets)
        klog("smp: %d of %d MADT processor%s did not start (CPUID leaf-1 logical count %u)", ntargets - online_now, ntargets, ntargets == 1 ? "" : "s", logical);
}

int smp_cpu_count(void) { return smp_workers_n; }
bool smp_is_x2apic(void) { return smp_x2apic; }
bool smp_cpu_info(int index, smp_cpu_info_t *out) {
    if (!out || index < 0 || index >= smp_workers_n || index >= MAX_CPUS) return false;
    if (index != 0 && !cpu_slot_valid[index]) return false;
    *out = cpu_infos[index];
    return true;
}

/* fn(arg, worker, nworkers) on every worker, the boot processor being worker 0; returns
 * when all are done. A nested or concurrent call runs fn on this processor alone. */
void smp_run_n(void (*fn)(void *, int, int), void *arg, int max_workers) {
    int n = smp_workers_n;
    if (max_workers > n) max_workers = n;
    if (n <= 1 || max_workers <= 1 || __sync_lock_test_and_set(&busy, 1)) { fn(arg, 0, 1); return; }
    job_fn = fn; job_arg = arg; job_n = max_workers; job_done = 0;
    __sync_synchronize();
    job_seq++;
    __sync_synchronize();
    apic_send_ipi_all_excl_self(SMP_WAKE);                         /* wake all others */
    fn(arg, 0, max_workers);
    while (job_done < (uint32_t)(max_workers - 1)) __asm__ volatile("pause");
    __sync_synchronize();
    __sync_lock_release(&busy);
}
void smp_run(void (*fn)(void *, int, int), void *arg) { smp_run_n(fn, arg, smp_workers_n); }
