/* Local APIC layer: xAPIC (MMIO) and x2APIC (MSRs), used by the timer, SMP
 * start-up and inter-processor interrupts.  x2APIC is selected whenever the
 * processor supports it, so 32-bit hardware APIC IDs on dual-socket servers are
 * addressed without truncation. */
#ifndef APIC_H
#define APIC_H
#include "types.h"

bool apic_init_bsp(void);              /* idempotent; returns true when a local APIC is usable */
void apic_init_ap(void);               /* same mode as the BSP, for one application processor */
void apic_mask_ioapics(void);          /* mask all IOAPIC redirection entries (kernel uses the 8259) */
bool apic_available(void);
bool apic_x2apic(void);
uint32_t apic_id(void);                /* this processor's hardware APIC ID */
uint32_t apic_id_cpuid(void);          /* CPUID-reported x2APIC ID (before APIC init) */

uint32_t apic_reg_read(uint32_t off);
void apic_reg_write(uint32_t off, uint32_t value);
void apic_eoi(void);

void apic_send_ipi(uint32_t dest, uint32_t low);
void apic_send_ipi_all_excl_self(uint32_t low);
void apic_send_init(uint32_t dest, bool assert_level);
void apic_send_init_all_excl_self(bool assert_level);
void apic_send_sipi(uint32_t dest, uint32_t vector_page);
void apic_send_sipi_all_excl_self(uint32_t vector_page);

/* Local APIC timer registers (offsets as in the xAPIC MMIO map). */
void apic_timer_divide(uint32_t encoding);
void apic_timer_lvt(uint32_t value);
void apic_timer_initial(uint32_t value);
uint32_t apic_timer_current(void);
void apic_timer_set_oneshot_masked(uint32_t vector);
void apic_timer_set_periodic(uint32_t vector, uint32_t counts);
#endif
