/* Pure ACPI MADT/SRAT parsing (src/kernel/acpi_tables.c).
 *
 * The parser touches only the table bytes it is given, so the same code runs in
 * the kernel (on the identity map) and in host tests (tools/acpitest.c).  MADT
 * gives the set of logical processors and their hardware APIC/x2APIC IDs; SRAT
 * adds proximity domains (sockets/NUMA nodes) used for reporting. */
#ifndef ACPI_TABLES_H
#define ACPI_TABLES_H
#include "types.h"

#define ACPI_CPU_MAX 128
#define ACPI_IOAPIC_MAX 8
#define ACPI_ISO_MAX 16
#define ACPI_NMI_MAX 16

typedef struct {
    uint32_t apic_id;                 /* 8-bit xAPIC ID or full x2APIC ID */
    uint32_t uid;                     /* ACPI processor UID */
    uint32_t domain;                  /* SRAT proximity domain, if any */
    uint8_t enabled;                  /* MADT flags bit 0 */
    uint8_t x2apic;                   /* from a type 9 entry */
    uint8_t have_domain;
    uint8_t reserved;
} acpi_cpu_t;

typedef struct {
    uint8_t id;
    uint32_t addr;
    uint32_t gsi_base;
} acpi_ioapic_t;

typedef struct {
    uint8_t bus;
    uint8_t source_irq;
    uint32_t gsi;
    uint16_t flags;
} acpi_iso_t;

typedef struct {
    uint32_t uid;                     /* 0xFFFFFFFF: applies to all processors */
    uint16_t flags;
    uint8_t lint;                     /* 0 or 1 */
    uint8_t x2apic;
} acpi_nmi_t;

typedef struct {
    uint32_t lapic_addr;              /* MADT 32-bit local APIC address */
    uint64_t lapic_addr_override;     /* MADT type 5 override */
    uint8_t have_lapic_override;
    uint8_t pcat_compliant;           /* MADT flags bit 0 */
    uint8_t have_srat;
    uint8_t reserved0;
    uint32_t flags;
    int cpu_count;                    /* unique processors stored */
    int enabled_count;                /* processors with MADT enabled bit */
    int truncated;                    /* more than ACPI_CPU_MAX entries */
    acpi_cpu_t cpus[ACPI_CPU_MAX];
    int ioapic_count;
    int ioapic_truncated;
    acpi_ioapic_t ioapics[ACPI_IOAPIC_MAX];
    int iso_count;
    int iso_truncated;
    acpi_iso_t isos[ACPI_ISO_MAX];
    int nmi_count;
    int nmi_truncated;
    acpi_nmi_t nmis[ACPI_NMI_MAX];
    int domain_count;                 /* unique SRAT CPU domains */
    int mem_domain_count;             /* enabled SRAT memory affinity entries */
} acpi_topology_t;

bool acpi_parse_madt(const void *table, uint32_t available, acpi_topology_t *out);
bool acpi_parse_srat(const void *table, uint32_t available, acpi_topology_t *out);

/* Filled by acpi_init() when the MADT was found and parsed. */
const acpi_topology_t *acpi_topology(void);
#endif
