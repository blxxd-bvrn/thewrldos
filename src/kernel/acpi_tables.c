/* Pure ACPI MADT/SRAT parsing; see acpi_tables.h.  No kernel calls: this file
 * is also linked into the host test (tools/acpitest.c). */
#include "acpi_tables.h"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static bool sig4(const uint8_t *p, const char *s) {
    return p[0] == (uint8_t)s[0] && p[1] == (uint8_t)s[1] && p[2] == (uint8_t)s[2] && p[3] == (uint8_t)s[3];
}
static void zero_bytes(void *p, uint32_t n) {
    uint8_t *q = (uint8_t *)p;
    while (n--) *q++ = 0;
}

static void add_cpu(acpi_topology_t *o, uint32_t apic_id, uint32_t uid, bool enabled, bool x2apic) {
    /* ACPI firmware may publish a type 0 (8-bit APIC ID) and a type 9 (full
     * x2APIC ID) entry for the same logical processor.  The type 9 entry wins,
     * whichever order they appear in. */
    for (int i = 0; i < o->cpu_count; i++) {
        if (o->cpus[i].uid != uid) continue;
        if (x2apic) {
            o->cpus[i].apic_id = apic_id;
            o->cpus[i].enabled = enabled ? 1 : 0;
            o->cpus[i].x2apic = 1;
        }
        return;
    }
    for (int i = 0; i < o->cpu_count; i++)
        if (o->cpus[i].apic_id == apic_id) return;      /* duplicate hardware ID */
    if (o->cpu_count >= ACPI_CPU_MAX) { o->truncated = 1; return; }
    acpi_cpu_t *c = &o->cpus[o->cpu_count++];
    c->apic_id = apic_id;
    c->uid = uid;
    c->domain = 0;
    c->enabled = enabled ? 1 : 0;
    c->x2apic = x2apic ? 1 : 0;
    c->have_domain = 0;
    c->reserved = 0;
}

bool acpi_parse_madt(const void *table, uint32_t available, acpi_topology_t *out) {
    if (!table || !out || available < 44) return false;
    const uint8_t *t = (const uint8_t *)table;
    if (!sig4(t, "APIC")) return false;
    uint32_t len = rd32(t + 4);
    if (len < 44 || len > available) return false;
    zero_bytes(out, sizeof *out);
    out->lapic_addr = rd32(t + 36);
    out->flags = rd32(t + 40);
    out->pcat_compliant = (out->flags & 1) ? 1 : 0;
    uint32_t off = 44;
    while (off + 2 <= len) {
        uint8_t type = t[off], slen = t[off + 1];
        if (slen < 2 || off + slen > len) return false;
        const uint8_t *e = t + off;
        switch (type) {
        case 0:                                         /* Processor Local APIC */
            if (slen < 8) return false;
            add_cpu(out, e[3], e[2], (rd32(e + 4) & 1) != 0, false);
            break;
        case 9:                                         /* Processor Local x2APIC */
            if (slen < 16) return false;
            add_cpu(out, rd32(e + 4), rd32(e + 12), (rd32(e + 8) & 1) != 0, true);
            break;
        case 1:                                         /* I/O APIC */
            if (slen < 12) return false;
            if (out->ioapic_count < ACPI_IOAPIC_MAX) {
                acpi_ioapic_t *io = &out->ioapics[out->ioapic_count++];
                io->id = e[2]; io->addr = rd32(e + 4); io->gsi_base = rd32(e + 8);
            } else out->ioapic_truncated = 1;
            break;
        case 2:                                         /* Interrupt Source Override */
            if (slen < 10) return false;
            if (out->iso_count < ACPI_ISO_MAX) {
                acpi_iso_t *iso = &out->isos[out->iso_count++];
                iso->bus = e[2]; iso->source_irq = e[3]; iso->gsi = rd32(e + 4); iso->flags = rd16(e + 8);
            } else out->iso_truncated = 1;
            break;
        case 4:                                         /* Local APIC NMI */
            if (slen < 6) return false;
            if (out->nmi_count < ACPI_NMI_MAX) {
                acpi_nmi_t *n = &out->nmis[out->nmi_count++];
                n->uid = e[2]; n->flags = rd16(e + 3); n->lint = e[5]; n->x2apic = 0;
            } else out->nmi_truncated = 1;
            break;
        case 5:                                         /* Local APIC Address Override */
            if (slen < 12) return false;
            out->lapic_addr_override = rd64(e + 4);
            out->have_lapic_override = out->lapic_addr_override != 0;
            break;
        case 10:                                        /* Local x2APIC NMI */
            if (slen < 12) return false;
            if (out->nmi_count < ACPI_NMI_MAX) {
                acpi_nmi_t *n = &out->nmis[out->nmi_count++];
                n->flags = rd16(e + 2); n->uid = rd32(e + 4); n->lint = e[8]; n->x2apic = 1;
            } else out->nmi_truncated = 1;
            break;
        default:
            break;                                      /* reserved/vendor: skip by length */
        }
        off += slen;
    }
    if (off != len) return false;                       /* trailing partial entry */
    for (int i = 0; i < out->cpu_count; i++)
        if (out->cpus[i].enabled) out->enabled_count++;
    return true;
}

static void assign_domain(acpi_topology_t *o, uint32_t apic_id, bool x2apic, uint32_t domain) {
    int match = -1, low = -1, low_count = 0;
    for (int i = 0; i < o->cpu_count; i++) {
        if (o->cpus[i].apic_id == apic_id) { match = i; break; }
        if ((o->cpus[i].apic_id & 0xFFu) == apic_id) { low = i; low_count++; }
    }
    if (match < 0 && !x2apic && low_count == 1) match = low;
    if (match >= 0) {
        o->cpus[match].domain = domain;
        o->cpus[match].have_domain = 1;
    }
}

bool acpi_parse_srat(const void *table, uint32_t available, acpi_topology_t *out) {
    if (!table || !out || available < 48) return false;
    const uint8_t *t = (const uint8_t *)table;
    if (!sig4(t, "SRAT")) return false;
    uint32_t len = rd32(t + 4);
    if (len < 48 || len > available) return false;
    uint32_t off = 48;                                  /* header (36) + revision/reserved (12) */
    while (off + 2 <= len) {
        uint8_t type = t[off], slen = t[off + 1];
        if (slen < 2 || off + slen > len) return false;
        const uint8_t *e = t + off;
        if (type == 0) {                                /* Processor Local APIC Affinity */
            if (slen < 16) return false;
            uint32_t dom = (uint32_t)e[2] | ((uint32_t)e[9] << 8) | ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
            assign_domain(out, e[3], false, dom);
        } else if (type == 2) {                         /* Processor Local x2APIC Affinity */
            if (slen < 24) return false;
            assign_domain(out, rd32(e + 8), true, rd32(e + 4));
        } else if (type == 1) {                         /* Memory Affinity */
            if (slen < 40) return false;
            if (rd32(e + 28) & 1) out->mem_domain_count++;
        }
        off += slen;
    }
    if (off != len) return false;
    uint32_t seen[ACPI_CPU_MAX];
    int nseen = 0;
    for (int i = 0; i < out->cpu_count; i++) {
        if (!out->cpus[i].have_domain) continue;
        uint32_t d = out->cpus[i].domain;
        bool found = false;
        for (int k = 0; k < nseen; k++) if (seen[k] == d) { found = true; break; }
        if (!found && nseen < ACPI_CPU_MAX) seen[nseen++] = d;
    }
    out->domain_count = nseen;
    out->have_srat = 1;
    return true;
}
