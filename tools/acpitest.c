/* Host checks for the pure ACPI MADT/SRAT parser (src/kernel/acpi_tables.c):
 * single and dual-socket 64/128-processor topologies, x2APIC IDs > 255,
 * type 0/type 9 duplicates, disabled processors, overrides, SRAT domains and
 * malformed/truncated tables. */
#include "types.h"
#include "acpi_tables.h"
#include <stdio.h>
#include <string.h>

static int checks, fails;
static void check(const char *what, long got, long want) {
    checks++;
    if (got != want) { printf("FAIL %s: got %ld, wanted %ld\n", what, got, want); fails++; }
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static uint8_t madt[8192], srat[4096];
static uint32_t mlen, slen;

static void madt_begin(uint32_t lapic, uint32_t flags) {
    memset(madt, 0, sizeof madt);
    memcpy(madt, "APIC", 4);
    mlen = 44;
    put32(madt + 36, lapic);
    put32(madt + 40, flags);
}
static uint8_t *madt_entry(uint8_t type, uint8_t len) {
    uint8_t *e = madt + mlen;
    memset(e, 0, len);
    e[0] = type; e[1] = len;
    mlen += len;
    return e;
}
static void madt_finish(void) { put32(madt + 4, mlen); }
static void madt_cpu(uint8_t uid, uint8_t apic, uint32_t flags) {
    uint8_t *e = madt_entry(0, 8); e[2] = uid; e[3] = apic; put32(e + 4, flags);
}
static void madt_x2cpu(uint32_t uid, uint32_t apic, uint32_t flags) {
    uint8_t *e = madt_entry(9, 16); put32(e + 4, apic); put32(e + 8, flags); put32(e + 12, uid);
}

static void srat_begin(void) {
    memset(srat, 0, sizeof srat);
    memcpy(srat, "SRAT", 4);
    slen = 48;
}
static uint8_t *srat_entry(uint8_t type, uint8_t len) {
    uint8_t *e = srat + slen;
    memset(e, 0, len);
    e[0] = type; e[1] = len;
    slen += len;
    return e;
}
static void srat_finish(void) { put32(srat + 4, slen); }
static void srat_cpu(uint8_t apic, uint32_t domain, uint32_t flags) {
    uint8_t *e = srat_entry(0, 16);
    e[2] = (uint8_t)domain; e[3] = apic;
    put32(e + 4, flags);
    e[9] = (uint8_t)(domain >> 8); e[10] = (uint8_t)(domain >> 16); e[11] = (uint8_t)(domain >> 24);
}
static void srat_x2cpu(uint32_t apic, uint32_t domain, uint32_t flags) {
    uint8_t *e = srat_entry(2, 24);
    put32(e + 4, domain); put32(e + 8, apic); put32(e + 12, flags);
}
static void srat_mem(uint32_t domain, uint32_t flags) {
    uint8_t *e = srat_entry(1, 40);
    put32(e + 2, domain); put64(e + 8, 0x100000); put64(e + 16, 0x10000000); put32(e + 28, flags);
}

int main(void) {
    acpi_topology_t t;

    /* 64-core dual-socket system with 8-bit APIC IDs, IOAPIC, ISO, override, NMI */
    madt_begin(0xFEE00000u, 1);
    for (int i = 0; i < 64; i++) madt_cpu((uint8_t)i, (uint8_t)i, 1);
    { uint8_t *e = madt_entry(1, 12); e[2] = 0; put32(e + 4, 0xFEC00000u); put32(e + 8, 0); }
    { uint8_t *e = madt_entry(2, 10); e[2] = 0; e[3] = 0; put32(e + 4, 2); put16(e + 8, 0); }
    { uint8_t *e = madt_entry(4, 6); e[2] = 0xFF; put16(e + 3, 0); e[5] = 1; }
    { uint8_t *e = madt_entry(5, 12); put64(e + 4, 0xFEE01000u); }
    { uint8_t *e = madt_entry(0x7F, 4); e[2] = 0xAA; e[3] = 0xBB; }   /* unknown type: skipped */
    madt_finish();
    check("64-core MADT parses", acpi_parse_madt(madt, mlen, &t), 1);
    check("64-core cpu_count", t.cpu_count, 64);
    check("64-core enabled_count", t.enabled_count, 64);
    check("64-core pcat", t.pcat_compliant, 1);
    check("64-core lapic address", t.lapic_addr == 0xFEE00000u, 1);
    check("64-core lapic override", t.have_lapic_override && t.lapic_addr_override == 0xFEE01000u, 1);
    check("64-core ioapic count", t.ioapic_count, 1);
    check("64-core ioapic addr", t.ioapics[0].addr == 0xFEC00000u, 1);
    check("64-core iso count", t.iso_count, 1);
    check("64-core iso gsi", t.isos[0].gsi, 2);
    check("64-core nmi count", t.nmi_count, 1);
    check("64-core nmi lint", t.nmis[0].lint, 1);
    check("64-core last APIC ID", t.cpus[63].apic_id, 63);
    check("64-core not x2apic", t.cpus[0].x2apic, 0);

    /* 128-core dual-socket x2APIC system: socket 0 IDs 0..63, socket 1 IDs 256..319 */
    madt_begin(0xFEE00000u, 0);
    for (int i = 0; i < 64; i++) madt_x2cpu((uint32_t)i, (uint32_t)i, 1);
    for (int i = 0; i < 64; i++) madt_x2cpu((uint32_t)(64 + i), (uint32_t)(256 + i), 1);
    madt_finish();
    check("128-core MADT parses", acpi_parse_madt(madt, mlen, &t), 1);
    check("128-core cpu_count", t.cpu_count, 128);
    check("128-core enabled_count", t.enabled_count, 128);
    check("128-core truncated", t.truncated, 0);
    check("128-core x2apic id 64", t.cpus[64].apic_id, 256);
    check("128-core x2apic id 127", t.cpus[127].apic_id, 319);
    check("128-core uid preserved", t.cpus[127].uid, 127);
    check("128-core x2apic flag", t.cpus[127].x2apic, 1);
    check("128-core second socket ID", t.cpus[64].apic_id == 256 && t.cpus[64].apic_id != t.cpus[0].apic_id, 1);

    /* type 0 followed by type 9 for the same UID: type 9 wins, no duplicate */
    madt_begin(0xFEE00000u, 0);
    madt_cpu(5, 5, 1);
    madt_x2cpu(5, 261, 1);
    madt_finish();
    check("type0+type9 parses", acpi_parse_madt(madt, mlen, &t), 1);
    check("type0+type9 dedupes", t.cpu_count, 1);
    check("type0+type9 prefers x2APIC", t.cpus[0].apic_id, 261);
    check("type0+type9 marks x2APIC", t.cpus[0].x2apic, 1);
    check("type0+type9 enabled", t.enabled_count, 1);

    /* reverse order: type 9 first, then type 0 */
    madt_begin(0xFEE00000u, 0);
    madt_x2cpu(9, 300, 1);
    madt_cpu(9, 44, 0);
    madt_finish();
    check("type9+type0 parses", acpi_parse_madt(madt, mlen, &t), 1);
    check("type9+type0 dedupes", t.cpu_count, 1);
    check("type9+type0 keeps x2APIC", t.cpus[0].apic_id, 300);
    check("type9+type0 keeps enabled", t.cpus[0].enabled, 1);

    /* disabled processors are listed but not enabled */
    madt_begin(0xFEE00000u, 0);
    madt_cpu(0, 0, 1);
    madt_cpu(1, 1, 0);
    madt_x2cpu(2, 290, 0);
    madt_finish();
    check("disabled MADT parses", acpi_parse_madt(madt, mlen, &t), 1);
    check("disabled cpu_count", t.cpu_count, 3);
    check("disabled enabled_count", t.enabled_count, 1);
    check("disabled flag", t.cpus[1].enabled == 0 && t.cpus[2].enabled == 0, 1);
    check("disabled x2 id", t.cpus[2].apic_id, 290);

    /* overflow past ACPI_CPU_MAX is flagged, not overrun */
    madt_begin(0xFEE00000u, 0);
    for (int i = 0; i < ACPI_CPU_MAX + 1; i++) madt_x2cpu((uint32_t)i, (uint32_t)i, 1);
    madt_finish();
    check("overflow MADT parses", acpi_parse_madt(madt, mlen, &t), 1);
    check("overflow capped", t.cpu_count, ACPI_CPU_MAX);
    check("overflow flagged", t.truncated, 1);
    check("overflow enabled", t.enabled_count, ACPI_CPU_MAX);

    /* malformed tables */
    madt_begin(0xFEE00000u, 0);
    madt_cpu(0, 0, 1);
    madt_finish();
    { uint8_t bad[64]; memcpy(bad, madt, mlen); bad[0] = 'X'; check("bad signature rejected", acpi_parse_madt(bad, mlen, &t), 0); }
    check("short header rejected", acpi_parse_madt(madt, 43, &t), 0);
    check("truncated table rejected", acpi_parse_madt(madt, mlen - 1, &t), 0);
    madt_begin(0xFEE00000u, 0);
    { uint8_t *e = madt_entry(0, 8); put32(madt + 4, mlen); (void)e; madt[mlen - 7] = 1; }
    check("subtable too short rejected", acpi_parse_madt(madt, mlen, &t), 0);
    madt_begin(0xFEE00000u, 0);
    madt_entry(0, 2);                                   /* length 2 is < type 0 size */
    madt_finish();
    check("bad type 0 length rejected", acpi_parse_madt(madt, mlen, &t), 0);
    madt_begin(0xFEE00000u, 0);
    madt_entry(9, 15);
    madt_finish();
    check("bad type 9 length rejected", acpi_parse_madt(madt, mlen, &t), 0);
    madt_begin(0xFEE00000u, 0);
    { uint8_t *e = madt_entry(0, 8); e[2] = 0; e[3] = 0; put32(e + 4, 1); e[1] = 99; }   /* len byte 99 */
    put32(madt + 4, mlen);
    check("subtable past end rejected", acpi_parse_madt(madt, mlen, &t), 0);
    madt_begin(0xFEE00000u, 0);
    madt_cpu(0, 0, 1);
    put32(madt + 4, mlen + 1);
    madt[mlen] = 0x7F;                                  /* trailing single byte */
    check("trailing byte rejected", acpi_parse_madt(madt, mlen + 1, &t), 0);

    /* SRAT: domains by x2APIC ID, plus memory affinity entries */
    madt_begin(0xFEE00000u, 0);
    madt_x2cpu(0, 0, 1);
    madt_x2cpu(1, 1, 1);
    madt_x2cpu(2, 256, 1);
    madt_x2cpu(3, 257, 1);
    madt_finish();
    check("SRAT fixture MADT", acpi_parse_madt(madt, mlen, &t), 1);
    srat_begin();
    srat_cpu(0, 0, 1);
    srat_cpu(1, 0, 1);
    srat_x2cpu(256, 1, 1);
    srat_x2cpu(257, 1, 1);
    srat_mem(0, 1);
    srat_mem(1, 1);
    srat_finish();
    check("SRAT parses", acpi_parse_srat(srat, slen, &t), 1);
    check("SRAT have_srat", t.have_srat, 1);
    check("SRAT domain count", t.domain_count, 2);
    check("SRAT memory domains", t.mem_domain_count, 2);
    check("SRAT cpu0 domain", t.cpus[0].domain == 0 && t.cpus[0].have_domain, 1);
    check("SRAT cpu2 domain", t.cpus[2].domain == 1 && t.cpus[2].have_domain, 1);
    check("SRAT cpu3 domain", t.cpus[3].domain == 1 && t.cpus[3].have_domain, 1);
    { uint8_t bad[512]; memcpy(bad, srat, slen); bad[0] = 'X'; check("bad SRAT signature rejected", acpi_parse_srat(bad, slen, &t), 0); }
    check("truncated SRAT rejected", acpi_parse_srat(srat, slen - 1, &t), 0);
    check("short SRAT rejected", acpi_parse_srat(srat, 47, &t), 0);
    srat_begin();
    srat_entry(2, 23);
    srat_finish();
    check("bad SRAT subtable rejected", acpi_parse_srat(srat, slen, &t), 0);

    printf("acpitest: %d checks, %d failure%s\n", checks, fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
