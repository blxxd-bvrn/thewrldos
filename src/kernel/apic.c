/* Local APIC driver: xAPIC MMIO and x2APIC MSRs.  See apic.h. */
#include "kernel.h"
#include "apic.h"
#include "acpi_tables.h"

#define APIC_REG_ID          0x20
#define APIC_REG_TPR         0x80
#define APIC_REG_EOI         0xB0
#define APIC_REG_SVR         0xF0
#define APIC_REG_ESR         0x280
#define APIC_REG_ICR_LOW     0x300
#define APIC_REG_ICR_HIGH    0x310
#define APIC_REG_LVT_TIMER   0x320
#define APIC_REG_LVT_THERMAL 0x330
#define APIC_REG_LVT_PERF    0x340
#define APIC_REG_LVT_LINT0   0x350
#define APIC_REG_LVT_LINT1   0x360
#define APIC_REG_LVT_ERROR   0x370
#define APIC_REG_TIMER_INIT  0x380
#define APIC_REG_TIMER_CUR   0x390
#define APIC_REG_TIMER_DIV   0x3E0

/* Exported for the small EOI stub in smp.c's interrupt handler. */
volatile uint32_t apic_x2apic_flag;
volatile uint32_t *apic_eoi_mmio;

static volatile uint32_t *apic_mmio;
static bool apic_inited;
static bool apic_present;

#ifdef __x86_64__
__asm__(".globl apic_spurious_isr\napic_spurious_isr:\n iretq\n");
#else
__asm__(".globl apic_spurious_isr\napic_spurious_isr:\n iret\n");
#endif
extern void apic_spurious_isr(void);

static inline uint64_t rdmsr_(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr_(uint32_t msr, uint64_t v) {
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
static inline void cpuid1_(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}
static inline void cpu_pause(void) { __asm__ volatile("pause"); }

static bool x2apic_supported(void) {
    uint32_t a, b, c, d;
    cpuid1_(1, 0, &a, &b, &c, &d);
    return (c & (1u << 21)) != 0;
}

uint32_t apic_id_cpuid(void) {
    uint32_t a, b, c, d;
    cpuid1_(0, 0, &a, &b, &c, &d);
    uint32_t maxleaf = a;
    if (maxleaf >= 0x1F) {
        cpuid1_(0x1F, 0, &a, &b, &c, &d);
        if (d) return d;
    }
    if (maxleaf >= 0x0B) {
        cpuid1_(0x0B, 0, &a, &b, &c, &d);
        if (d) return d;
    }
    cpuid1_(1, 0, &a, &b, &c, &d);
    return (b >> 24) & 0xFFu;
}

bool apic_available(void) { return apic_present; }
bool apic_x2apic(void) { return apic_x2apic_flag != 0; }

uint32_t apic_reg_read(uint32_t off) {
    if (!apic_present) return 0;
    if (apic_x2apic_flag) {
        uint32_t lo, hi;
        uint32_t msr = 0x800u + (off >> 4);
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
        return lo;
    }
    return apic_mmio ? apic_mmio[off >> 2] : 0;
}

void apic_reg_write(uint32_t off, uint32_t v) {
    if (!apic_present) return;
    if (apic_x2apic_flag) {
        uint32_t msr = 0x800u + (off >> 4);
        wrmsr_(msr, v);
        return;
    }
    if (apic_mmio) apic_mmio[off >> 2] = v;
}

uint32_t apic_id(void) {
    if (!apic_present) return apic_id_cpuid();
    if (apic_x2apic_flag) return (uint32_t)rdmsr_(0x802);
    return apic_reg_read(APIC_REG_ID) >> 24;
}

bool apic_init_bsp(void) {
    if (apic_inited) return apic_present;
    apic_inited = true;
    uint32_t a, b, c, d;
    cpuid1_(1, 0, &a, &b, &c, &d);
    if (!(d & (1u << 9))) return false;                /* no local APIC */
    uint64_t base_msr = rdmsr_(0x1B);
    if (x2apic_supported()) {
        /* Enable x2APIC mode (bit 10) and the global APIC enable (bit 11).
         * The legacy base field is ignored in x2APIC mode and must not be
         * sampled for an MMIO pointer. */
        wrmsr_(0x1B, base_msr | (1ull << 10) | (1ull << 11));
        apic_x2apic_flag = 1;
        apic_mmio = NULL;
        apic_eoi_mmio = NULL;
    } else {
        uint64_t base = base_msr & 0xFFFFF000ull;
        if (!base || base > 0xFFFFFFFFull) base = 0xFEE00000ull;
        wrmsr_(0x1B, (base_msr & ~0xFFFFF000ull & ~(1ull << 10)) | base | (1ull << 11));
        paging_set_uncached((uintptr_t)base);
        apic_mmio = (volatile uint32_t *)(uintptr_t)base;
        apic_eoi_mmio = apic_mmio + (APIC_REG_EOI / 4);
        apic_x2apic_flag = 0;
    }
    apic_present = true;
    /* Firmware can leave the local APIC timer, thermal/perf monitors or error
     * interrupt running.  Mask and stop every LVT source before enabling the
     * APIC, otherwise a physical machine may keep taking interrupts on vectors
     * the kernel mistakes for IRQ0..15 (a tick storm that QEMU never shows). */
    apic_reg_write(APIC_REG_LVT_TIMER, 1u << 16);
    apic_reg_write(APIC_REG_TIMER_INIT, 0);
    apic_reg_write(APIC_REG_LVT_THERMAL, 1u << 16);
    apic_reg_write(APIC_REG_LVT_PERF, 1u << 16);
    apic_reg_write(APIC_REG_LVT_LINT1, 1u << 16);
    apic_reg_write(APIC_REG_LVT_ERROR, 1u << 16);
    apic_reg_write(APIC_REG_ESR, 0);
    apic_reg_write(APIC_REG_EOI, 0);
    apic_reg_write(APIC_REG_SVR, 0x1FF);               /* spurious vector 0xFF, software enable */
    apic_reg_write(APIC_REG_TPR, 0);                   /* accept all priorities */
    /* Route the legacy 8259 PIC through LINT0 (ExtINT) and leave it unmasked:
     * IRQ1 (keyboard), IRQ12 (mouse) and IRQ0 depend on it even when firmware
     * left the pin masked or configured for something else. */
    apic_reg_write(APIC_REG_LVT_LINT0, 0x00000700);
    idt_set_gate(0xFF, (uintptr_t)apic_spurious_isr);
    return true;
}

void apic_init_ap(void) {
    if (!apic_present) return;
    if (apic_x2apic_flag) {
        wrmsr_(0x1B, rdmsr_(0x1B) | (1ull << 10) | (1ull << 11));
    } else {
        uint64_t v = rdmsr_(0x1B);
        uint64_t base = v & 0xFFFFF000ull;
        if (!base || base > 0xFFFFFFFFull) base = 0xFEE00000ull;
        wrmsr_(0x1B, (v & ~0xFFFFF000ull & ~(1ull << 10)) | base | (1ull << 11));
    }
    /* Explicitly mask every LVT source and stop the timer on the AP too: an
     * AP must only wake for SMP_WAKE from the BSP. */
    apic_reg_write(APIC_REG_LVT_TIMER, 1u << 16);
    apic_reg_write(APIC_REG_TIMER_INIT, 0);
    apic_reg_write(APIC_REG_LVT_LINT0, 1u << 16);
    apic_reg_write(APIC_REG_LVT_LINT1, 1u << 16);
    apic_reg_write(APIC_REG_LVT_THERMAL, 1u << 16);
    apic_reg_write(APIC_REG_LVT_PERF, 1u << 16);
    apic_reg_write(APIC_REG_LVT_ERROR, 1u << 16);
    apic_reg_write(APIC_REG_ESR, 0);
    apic_reg_write(APIC_REG_EOI, 0);
    apic_reg_write(APIC_REG_SVR, 0x1FF);
    apic_reg_write(APIC_REG_TPR, 0);
}

void apic_eoi(void) {
    if (!apic_present) return;
    if (apic_x2apic_flag) wrmsr_(0x80B, 0);
    else if (apic_mmio) apic_mmio[APIC_REG_EOI / 4] = 0;
}

static bool icr_ready(void) {
    if (apic_x2apic_flag) return (rdmsr_(0x830) & (1u << 12)) == 0;
    return (apic_reg_read(APIC_REG_ICR_LOW) & (1u << 12)) == 0;
}

void apic_send_ipi(uint32_t dest, uint32_t low) {
    if (!apic_present) return;
    for (uint32_t i = 0; i < 1000000; i++) {
        if (icr_ready()) break;
        cpu_pause();
    }
    if (apic_x2apic_flag) {
        wrmsr_(0x830, ((uint64_t)dest << 32) | low);
    } else {
        if (dest > 255) return;                         /* cannot address in xAPIC mode */
        apic_reg_write(APIC_REG_ICR_HIGH, dest << 24);
        apic_reg_write(APIC_REG_ICR_LOW, low);
    }
}

void apic_send_ipi_all_excl_self(uint32_t low) {
    apic_send_ipi(0, low | 0x000C0000u);                /* shorthand 11: all excluding self */
}

void apic_send_init(uint32_t dest, bool assert_level) {
    /* Level-triggered INIT assert/deassert: 0xC500 / 0x8500. */
    apic_send_ipi(dest, (5u << 8) | (1u << 15) | (assert_level ? (1u << 14) : 0));
}
void apic_send_init_all_excl_self(bool assert_level) {
    apic_send_ipi_all_excl_self((5u << 8) | (1u << 15) | (assert_level ? (1u << 14) : 0));
}
void apic_send_sipi(uint32_t dest, uint32_t vector_page) {
    apic_send_ipi(dest, (6u << 8) | (vector_page & 0xFFu));
}
void apic_send_sipi_all_excl_self(uint32_t vector_page) {
    apic_send_ipi_all_excl_self((6u << 8) | (vector_page & 0xFFu));
}

void apic_timer_divide(uint32_t encoding) { apic_reg_write(APIC_REG_TIMER_DIV, encoding); }
void apic_timer_lvt(uint32_t value) { apic_reg_write(APIC_REG_LVT_TIMER, value); }
void apic_timer_initial(uint32_t value) { apic_reg_write(APIC_REG_TIMER_INIT, value); }
uint32_t apic_timer_current(void) { return apic_reg_read(APIC_REG_TIMER_CUR); }
void apic_timer_set_oneshot_masked(uint32_t vector) {
    apic_timer_lvt((1u << 16) | (vector & 0xFFu));
}
void apic_timer_set_periodic(uint32_t vector, uint32_t counts) {
    apic_timer_lvt((1u << 17) | (vector & 0xFFu));
    apic_timer_initial(counts);
}

/* Mask every IOAPIC redirection entry.  This kernel uses the 8259 PIC through
 * LINT0 (ExtINT) only; firmware may leave IOAPIC pins unmasked, and a physical
 * machine can then deliver extra fixed interrupts (for example an old timer
 * source on vector 0x20) that the kernel would treat as another IRQ0 tick. */
void apic_mask_ioapics(void) {
    const acpi_topology_t *topo = acpi_topology();
    if (!topo) return;
    for (int i = 0; i < topo->ioapic_count; i++) {
        uint32_t addr = topo->ioapics[i].addr;
        if (!addr || addr > 0xFFFFFFFFu - 0x20u) continue;
        paging_set_uncached((uintptr_t)addr);
        volatile uint32_t *io = (volatile uint32_t *)(uintptr_t)addr;
        io[0] = 0x01;                               /* IOREGSEL: IOAPICVER */
        uint32_t ver = io[4];                       /* IOWIN at +0x10 */
        uint32_t maxredir = (ver >> 16) & 0xFFu;
        if (maxredir > 239) maxredir = 239;         /* 24-bit GSI space guard */
        for (uint32_t pin = 0; pin <= maxredir; pin++) {
            io[0] = 0x10u + 2u * pin;               /* redirection table low dword */
            uint32_t lo = io[4];
            io[4] = lo | (1u << 16);                /* masked */
        }
    }
}
