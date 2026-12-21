/* Partition tables and file system checks (declared in src/include/part.h).
 *
 * MBR editing: new partitions are aligned to 2048 sectors, use the first free primary
 * slot (the 4-entry MBR limit is reported clearly) and are written through mbr_write()
 * with a NULL boot code so the 440-byte boot code, disk signature and 0x55AA stay.
 * Extended partitions are treated as opaque containers: the EBR chain is validated and
 * listed read-only, never edited.  GPT disks are read-only: the header and entry array
 * CRCs are verified and the partitions can be listed and checked.
 *
 * Checking is strictly read-only: partition table bounds/overlaps/active flags, EBR
 * chains, GPT header/entries CRC32, FAT32 BPB/backup/FSInfo/FAT markers/copies and a
 * test mount, NTFS boot sector/$MFT/$MFTMirr/$Volume dirty flag.  No repair is done.
 *
 * Extending: FAT32 can be grown in place when the added clusters fit the existing FAT
 * tables (the data area does not move: only the partition size, BPB total sectors, the
 * backup boot sector, FSInfo and the new FAT entries are updated, then the volume is
 * test-mounted).  Raw partitions only get a larger MBR entry.  Empty formatted volumes
 * may be formatted again at the new size after their emptiness is proven.  Anything
 * else is refused with an explanation instead of risking data. */
#include "kernel.h"
#include "disk.h"
#include "part.h"

/* ---------------- little-endian helpers ---------------- */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* ---------------- check result helpers ---------------- */
static int chk_sev(int level) { return level == PART_BAD ? 3 : level == PART_WARN ? 2 : level == PART_INFO ? 1 : 0; }
static void chk_reset(part_check_t *r, const char *code) {
    memset(r, 0, sizeof *r);
    r->level = PART_OK;
    strlcpy(r->code, code, sizeof r->code);
}
static void chk_add(part_check_t *r, int level, const char *fmt, ...) {
    char line[420];
    va_list ap; va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (chk_sev(level) > chk_sev(r->level)) r->level = level;
    const char *pre = level == PART_WARN ? "Warning: " : level == PART_BAD ? "Problem: " : "";
    int n = (int)strlen(r->detail), need = (int)strlen(pre) + (int)strlen(line) + (n ? 1 : 0);
    if (n + need + 1 >= (int)sizeof r->detail) return;
    if (n) r->detail[n++] = '\n';
    r->detail[n] = 0;
    strlcat(r->detail, pre, sizeof r->detail);
    strlcat(r->detail, line, sizeof r->detail);
}
static void chk_finish(part_check_t *r) {
    if (r->level == PART_WARN) strlcpy(r->code, "Checked (warnings)", sizeof r->code);
    else if (r->level == PART_BAD) strlcpy(r->code, "Problems found", sizeof r->code);
    else if (r->level == PART_OK || (r->level == PART_INFO && !strcmp(r->code, "Healthy"))) {
        r->level = PART_OK;
        strlcpy(r->code, "Healthy", sizeof r->code);
    }
    /* other PART_INFO results keep the code chosen by the caller ("Unformatted", "Not checked", ...) */
}

/* ---------------- pure geometry helpers ---------------- */
uint32_t part_align_down(uint32_t sectors) { return sectors & ~(PART_ALIGN - 1u); }
uint32_t part_align_up(uint32_t lba) {
    uint64_t v = ((uint64_t)lba + PART_ALIGN - 1) & ~(uint64_t)(PART_ALIGN - 1);
    return v > 0xFFFFFFFFull ? 0xFFFFF800u : (uint32_t)v;
}
bool part_is_extended(uint8_t type) { return type == 0x05 || type == 0x0F; }
int part_free_slot(const part_t parts[4]) {
    for (int i = 0; i < 4; i++) if (!parts[i].type) return i;
    return -1;
}
void part_gaps(const part_t parts[4], uint32_t disk_sectors, part_gap_list_t *out) {
    memset(out, 0, sizeof *out);
    if (disk_sectors <= 1) return;
    int order[4], no = 0;
    for (int i = 0; i < 4; i++) if (parts[i].type && parts[i].sectors) order[no++] = i;
    for (int a = 1; a < no; a++)
        for (int b = a; b > 0 && parts[order[b]].lba < parts[order[b - 1]].lba; b--) { int t = order[b]; order[b] = order[b - 1]; order[b - 1] = t; }
    uint64_t at = disk_sectors > PART_ALIGN ? PART_ALIGN : 1;
    for (int i = 0; i < no; i++) {
        const part_t *p = &parts[order[i]];
        uint64_t pl = p->lba, pe = (uint64_t)p->lba + p->sectors;
        uint64_t gs = (at + PART_ALIGN - 1) & ~(uint64_t)(PART_ALIGN - 1);
        if (pl > gs && pl - gs >= PART_ALIGN && out->n < (int)ARRAY_LEN(out->gap)) {
            out->gap[out->n].lba = (uint32_t)gs;
            out->gap[out->n].sectors = (uint32_t)(pl - gs);
            out->n++;
        }
        if (pe > at) at = pe;
    }
    uint64_t gs = (at + PART_ALIGN - 1) & ~(uint64_t)(PART_ALIGN - 1);
    if (disk_sectors > gs && disk_sectors - gs >= PART_ALIGN && out->n < (int)ARRAY_LEN(out->gap)) {
        out->gap[out->n].lba = (uint32_t)gs;
        out->gap[out->n].sectors = (uint32_t)(disk_sectors - gs);
        out->n++;
    }
}
uint32_t part_gap_after(const part_t parts[4], uint32_t disk_sectors, uint32_t lba, uint32_t sectors) {
    uint64_t end = (uint64_t)lba + sectors;
    if (!sectors || end > disk_sectors) return 0;
    uint64_t next = disk_sectors;
    for (int i = 0; i < 4; i++) {
        const part_t *p = &parts[i];
        if (!p->type || !p->sectors) continue;
        if (p->lba == lba && p->sectors == sectors) continue;
        uint64_t pl = p->lba, pe = (uint64_t)p->lba + p->sectors;
        if (pl < end && pe > (uint64_t)lba) return 0;       /* another partition overlaps this one */
        if (pl >= end && pl < next) next = pl;
    }
    return next > end ? (uint32_t)(next - end) : 0;
}

/* true when [lba, lba+sectors) is aligned, leaves the first 1 MiB (MBR + alignment gap)
 * free and does not overlap any occupied MBR entry */
static bool gap_is_free(const part_t parts[4], uint32_t disk_sectors, uint32_t lba, uint32_t sectors) {
    if (!sectors || (lba & (PART_ALIGN - 1)) || lba < PART_ALIGN) return false;
    uint64_t end = (uint64_t)lba + sectors;
    if (end > disk_sectors) return false;
    for (int i = 0; i < 4; i++) {
        const part_t *p = &parts[i];
        if (!p->type || !p->sectors) continue;
        uint64_t pe = (uint64_t)p->lba + p->sectors;
        if ((uint64_t)lba < pe && (uint64_t)p->lba < end) return false;
    }
    return true;
}

/* mirrors rust/src/fat32.rs format(): is `sectors` a size this OS's FAT32 formatter
 * can lay out?  (fatsz <= 32768 is the driver's cache limit.) */
static bool fat32_geom_ok(uint32_t sectors, uint32_t *fatsz_out) {
    if (sectors < 65536u) return false;
    uint32_t spc = sectors < 532480u ? 1u : sectors < 16777216u ? 8u : sectors < 33554432u ? 16u : sectors < 67108864u ? 32u : 64u;
    uint32_t t2 = (256u * spc + 2u) / 2u;
    uint32_t fatsz = (sectors - 32u + t2 - 1u) / t2;
    uint32_t nclus = (sectors - 32u - 2u * fatsz) / spc;
    if (fatsz > 32768u || nclus < 1) return false;
    if (fatsz_out) *fatsz_out = fatsz;
    return true;
}
bool part_fat32_size_ok(uint32_t sectors, uint32_t *max_sectors) {
    if (max_sectors) *max_sectors = 0;
    bool ok = fat32_geom_ok(sectors, NULL);
    if (max_sectors) {
        uint32_t lo = 0, hi = 270000000u;                    /* > the ~128 GiB limit */
        while (lo < hi) { uint32_t mid = lo + (hi - lo + 1) / 2; if (fat32_geom_ok(mid, NULL)) lo = mid; else hi = mid - 1; }
        *max_sectors = part_align_down(lo);
    }
    return ok;
}

bool part_is_system_disk(blkdev_t *d) { return d && system_volume && d->index == system_disk_index; }
bool part_is_system_part(blkdev_t *d, int slot) {
    return d && system_volume && d->index == system_disk_index && slot == system_part_index;
}
bool part_has_mounted_removable(void) {
    for (char l = 'D'; l <= 'Z'; l++) if (vfs_drive_kind(l) == 4) return true;
    return false;
}

static bool part_fail(char *err, int errcap, const char *msg) {
    if (err && errcap > 0) strlcpy(err, msg, errcap);
    return false;
}

/* ---------------- MBR validation ---------------- */
static void check_mbr_into(const part_t parts[4], uint32_t disk_sectors, part_check_t *r) {
    if (disk_sectors == 0) { chk_add(r, PART_BAD, "The disk reports no sectors."); return; }
    int used[4], nu = 0, active = 0, ext = 0;
    for (int i = 0; i < 4; i++) {
        const part_t *p = &parts[i];
        if (!p->type && !p->sectors) continue;
        if (!p->type || !p->sectors) { chk_add(r, PART_BAD, "Partition %d has an incomplete entry (type 0x%02X, %u sectors).", i + 1, p->type, p->sectors); continue; }
        used[nu++] = i;
        if (p->boot != 0 && p->boot != 0x80) chk_add(r, PART_BAD, "Partition %d has an invalid boot flag (0x%02X).", i + 1, p->boot);
        if (p->boot == 0x80) {
            active++;
            if (part_is_extended(p->type)) chk_add(r, PART_BAD, "Extended partition %d is marked active; only a primary partition can be booted.", i + 1);
        }
        if (p->lba == 0) chk_add(r, PART_BAD, "Partition %d starts at sector 0, overlapping the partition table.", i + 1);
        else if (p->lba < PART_ALIGN) chk_add(r, PART_WARN, "Partition %d starts at sector %u, not aligned to 2048 sectors (1 MB).", i + 1, p->lba);
        uint64_t end = (uint64_t)p->lba + p->sectors;
        if (end > disk_sectors) chk_add(r, PART_BAD, "Partition %d ends at sector %llu, past the end of the disk (%u sectors).", i + 1, (unsigned long long)(end - 1), disk_sectors);
        if (p->sectors < PART_ALIGN) chk_add(r, PART_WARN, "Partition %d is smaller than 1 MB (%u sectors).", i + 1, p->sectors);
        if (!strcmp(part_type_name(p->type), "Unknown")) chk_add(r, PART_WARN, "Partition %d has an unknown partition type (0x%02X).", i + 1, p->type);
        if (p->type == 0xEE) chk_add(r, PART_WARN, "Partition %d uses the GPT protective type (0xEE) in an MBR table.", i + 1);
        if (part_is_extended(p->type)) ext++;
    }
    for (int a = 0; a < nu; a++) for (int b = a + 1; b < nu; b++) {
        const part_t *p = &parts[used[a]], *q = &parts[used[b]];
        uint64_t pe = (uint64_t)p->lba + p->sectors, qe = (uint64_t)q->lba + q->sectors;
        if ((uint64_t)p->lba < qe && (uint64_t)q->lba < pe)
            chk_add(r, PART_BAD, "Partitions %d and %d overlap (sectors %u..%llu and %u..%llu).", used[a] + 1, used[b] + 1,
                    p->lba, (unsigned long long)(pe - 1), q->lba, (unsigned long long)(qe - 1));
    }
    if (active > 1) chk_add(r, PART_WARN, "%d partitions are marked active; an MBR disk should have only one active partition.", active);
    if (nu == 0) chk_add(r, PART_INFO, "No partitions are defined on the disk.");
    else chk_add(r, PART_OK, "MBR partition table: %d primary entr%s defined (%d extended), %d marked active.", nu, nu == 1 ? "y" : "ies", ext, active);
}
int part_check_mbr(const part_t parts[4], uint32_t disk_sectors, part_check_t *res) {
    chk_reset(res, "Healthy");
    check_mbr_into(parts, disk_sectors, res);
    chk_finish(res);
    return res->level;
}

/* ---------------- GPT (read-only) ---------------- */
static uint32_t crc32_buf(const uint8_t *p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1));
    }
    return ~c;
}
static bool guid_zero(const uint8_t g[16]) {
    for (int i = 0; i < 16; i++) if (g[i]) return false;
    return true;
}
static bool guid_eq(const uint8_t a[16], const uint8_t b[16]) { return memcmp(a, b, 16) == 0; }
static const uint8_t g_esp[16]     = { 0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B };
static const uint8_t g_basic[16]   = { 0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7 };
static const uint8_t g_msres[16]   = { 0x16,0xE3,0xC9,0xE3,0x5C,0x0B,0xB8,0x4D,0x81,0x7D,0xF9,0x2D,0xF0,0x02,0x15,0xAE };
static const uint8_t g_linux[16]   = { 0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4 };
static const uint8_t g_lswap[16]   = { 0x6D,0xFD,0x57,0x06,0xAB,0xA4,0xC4,0x43,0x84,0xE5,0x09,0x33,0xC8,0x4B,0x4F,0x4F };
static const uint8_t g_lvm[16]     = { 0x79,0xD3,0xD6,0xE6,0x07,0xF5,0xC2,0x44,0xA2,0x3C,0x23,0x8F,0x2A,0x3D,0xF9,0x28 };
static const uint8_t g_winre[16]   = { 0xA4,0xBB,0x94,0xDE,0xD1,0x06,0x40,0x4D,0xA1,0x6A,0xBF,0xD5,0x01,0x79,0xD6,0xAC };
const char *part_gpt_type_name(const uint8_t t[16]) {
    if (guid_eq(t, g_esp)) return "EFI System";
    if (guid_eq(t, g_basic)) return "Microsoft Basic Data";
    if (guid_eq(t, g_msres)) return "Microsoft Reserved";
    if (guid_eq(t, g_linux)) return "Linux filesystem";
    if (guid_eq(t, g_lswap)) return "Linux swap";
    if (guid_eq(t, g_lvm)) return "Linux LVM";
    if (guid_eq(t, g_winre)) return "Windows Recovery";
    return "GPT partition";
}
static void gpt_utf16_name(const uint8_t *p, int chars, char *out, int cap) {
    int n = 0;
    for (int i = 0; i < chars && n < cap - 1; i++) {
        uint16_t w = rd16(p + i * 2);
        if (!w) break;
        out[n++] = (w >= 32 && w < 127) ? (char)w : '?';
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = 0;
}
typedef struct {
    uint32_t revision, hdr_size, hdr_crc, entries_crc;
    uint64_t cur_lba, backup_lba, first_usable, last_usable, entries_lba;
    uint32_t num_entries, entry_size;
    uint8_t disk_guid[16];
} gpt_hdr_t;
static bool gpt_read_header(blkdev_t *d, uint32_t sectors, uint64_t hdr_lba, gpt_hdr_t *h) {
    if (!d || hdr_lba < 1 || hdr_lba >= sectors) return false;
    uint8_t s[512], tmp[512];
    if (!blk_read(d, (uint32_t)hdr_lba, 1, s)) return false;
    if (memcmp(s, "EFI PART", 8)) return false;
    uint32_t hsize = rd32(s + 0x0C);
    if (hsize < 92 || hsize > 512) return false;
    uint32_t want = rd32(s + 0x10);
    memcpy(tmp, s, 512); wr32(tmp + 0x10, 0);
    if (crc32_buf(tmp, hsize) != want) return false;
    memset(h, 0, sizeof *h);
    h->revision = rd32(s + 8); h->hdr_size = hsize; h->hdr_crc = want; h->entries_crc = rd32(s + 0x58);
    h->cur_lba = rd64(s + 0x18); h->backup_lba = rd64(s + 0x20);
    h->first_usable = rd64(s + 0x28); h->last_usable = rd64(s + 0x30);
    h->entries_lba = rd64(s + 0x48); h->num_entries = rd32(s + 0x50); h->entry_size = rd32(s + 0x54);
    memcpy(h->disk_guid, s + 0x38, 16);
    if (h->cur_lba != hdr_lba) return false;
    if (h->backup_lba < 1 || h->backup_lba >= sectors) return false;
    if (h->first_usable < 2 || h->last_usable >= sectors || h->first_usable > h->last_usable) return false;
    if (h->num_entries == 0 || h->num_entries > 2048) return false;
    if (h->entry_size < 128 || h->entry_size > 512 || (h->entry_size & (h->entry_size - 1))) return false;
    uint64_t bytes = (uint64_t)h->num_entries * h->entry_size;
    if (bytes > 256u * 1024u) return false;
    uint64_t secs = (bytes + 511) / 512;
    if (h->entries_lba < 1 || h->entries_lba + secs > sectors) return false;
    return true;
}
static void gpt_copy_hdr(part_disk_info_t *out, const gpt_hdr_t *h, bool from_backup) {
    out->gpt_num_entries = h->num_entries; out->gpt_entry_size = h->entry_size;
    out->gpt_first_usable = h->first_usable; out->gpt_last_usable = h->last_usable;
    out->gpt_backup_lba = from_backup ? h->cur_lba : h->backup_lba;
    memcpy(out->gpt_disk_guid, h->disk_guid, 16);
}
static bool gpt_read_entries(blkdev_t *d, uint32_t sectors, const gpt_hdr_t *h, part_disk_info_t *out, bool fill) {
    uint64_t bytes = (uint64_t)h->num_entries * h->entry_size;
    if (!bytes || bytes > 256u * 1024u) return false;
    uint32_t alloc = (uint32_t)((bytes + 511) & ~(uint64_t)511);
    uint8_t *buf = kmalloc(alloc);
    if (!buf) return false;
    bool ok = true;
    uint64_t off = 0;
    while (off < bytes) {
        uint32_t chunk = (uint32_t)MIN((uint64_t)64 * 512, bytes - off);
        uint32_t nsec = (chunk + 511) / 512;
        uint64_t sec = h->entries_lba + off / 512;
        if (sec + nsec > sectors || !blk_read(d, (uint32_t)sec, nsec, buf + off)) { ok = false; break; }
        off += chunk;
    }
    if (ok && crc32_buf(buf, (uint32_t)bytes) != h->entries_crc) ok = false;
    if (ok && fill && out) {
        out->gpt_nparts = 0; out->gpt_truncated = false;
        for (uint32_t i = 0; i < h->num_entries; i++) {
            const uint8_t *e = buf + (size_t)i * h->entry_size;
            if (guid_zero(e)) continue;
            if (out->gpt_nparts >= PART_MAX_GPT) { out->gpt_truncated = true; continue; }
            part_gpt_part_t *gp = &out->gpt_parts[out->gpt_nparts++];
            memset(gp, 0, sizeof *gp);
            memcpy(gp->type_guid, e, 16);
            gp->first_lba = rd64(e + 0x20); gp->last_lba = rd64(e + 0x28); gp->attrs = rd64(e + 0x30);
            gpt_utf16_name(e + 0x38, 36, gp->name, sizeof gp->name);
            strlcpy(gp->type_name, part_gpt_type_name(gp->type_guid), sizeof gp->type_name);
        }
    }
    kfree(buf);
    return ok;
}
int part_probe_disk(blkdev_t *d, part_disk_info_t *info) {
    memset(info, 0, sizeof *info);
    if (!d || d->dead) return PART_STYLE_NONE;
    info->sectors = d->sectors;
    info->writable = !d->optical && d->sectors > 0;
    uint8_t s0[512], s1[512];
    bool r0 = blk_read(d, 0, 1, s0);
    bool sig0 = r0 && s0[510] == 0x55 && s0[511] == 0xAA;
    info->mbr_valid = sig0;
    if (sig0) for (int i = 0; i < 4; i++) if (s0[446 + i * 16 + 4] == 0xEE) info->protective = true;
    bool r1 = d->sectors > 1 && blk_read(d, 1, 1, s1);
    bool gpt_sig = r1 && !memcmp(s1, "EFI PART", 8);
    if (gpt_sig || info->protective) {
        info->style = PART_STYLE_GPT;
        gpt_hdr_t hp;
        if (gpt_read_header(d, d->sectors, 1, &hp)) {
            info->gpt_primary_ok = true;
            gpt_copy_hdr(info, &hp, false);
            info->gpt_entries_ok = gpt_read_entries(d, d->sectors, &hp, info, true);
            if (!info->gpt_entries_ok) info->gpt_nparts = 0;
            gpt_hdr_t hb;
            if (gpt_read_header(d, d->sectors, hp.backup_lba, &hb)) {
                info->gpt_backup_ok = true;
                info->gpt_backup_entries_ok = gpt_read_entries(d, d->sectors, &hb, NULL, false);
                if (!info->gpt_entries_ok && info->gpt_backup_entries_ok) {
                    gpt_copy_hdr(info, &hb, true);
                    info->gpt_entries_ok = gpt_read_entries(d, d->sectors, &hb, info, true);
                    if (info->gpt_entries_ok) info->gpt_using_backup = true; else info->gpt_nparts = 0;
                }
            }
        } else if (d->sectors > 1) {
            /* primary header damaged: try the backup copy in the last sector */
            gpt_hdr_t hb;
            if (gpt_read_header(d, d->sectors, d->sectors - 1, &hb)) {
                info->gpt_backup_ok = true;
                gpt_copy_hdr(info, &hb, true);
                info->gpt_backup_entries_ok = gpt_read_entries(d, d->sectors, &hb, NULL, false);
                info->gpt_entries_ok = gpt_read_entries(d, d->sectors, &hb, info, true);
                if (info->gpt_entries_ok) info->gpt_using_backup = true; else info->gpt_nparts = 0;
            }
        }
        info->blank = false;
        return info->style;
    }
    if (sig0) { info->style = PART_STYLE_MBR; info->blank = false; return info->style; }
    /* No signature: only treat the disk as safely blank when sector 0 is completely empty,
     * so a disk with leftover boot code or table bytes is never overwritten. */
    bool clean = true;
    for (int i = 0; i < 512; i++) if (s0[i]) { clean = false; break; }
    info->style = PART_STYLE_NONE;
    info->blank = r0 && clean && !gpt_sig;
    return info->style;
}

/* ---------------- FAT32 structures ---------------- */
typedef struct {
    uint32_t bps, spc, reserved, nfats, fatsz, root_clus, total, fsinfo, serial, hidden;
    uint32_t meta, nclus, nclus_calc, cap_nclus;
    uint8_t media;
    char label[12];
} fat32_bpb_t;

/* Parses a FAT32 boot sector the same way rust/src/fat32.rs mount() does; true when
 * the geometry is one the driver accepts (the volume may still have a bad BPB total). */
static bool fat_parse_bpb(const uint8_t *s, fat32_bpb_t *b) {
    memset(b, 0, sizeof *b);
    if (s[510] != 0x55 || s[511] != 0xAA) return false;
    b->bps = rd16(s + 11); b->spc = s[13]; b->reserved = rd16(s + 14); b->nfats = s[16];
    uint32_t fatsz16 = rd16(s + 22);
    b->fatsz = rd32(s + 36); b->root_clus = rd32(s + 44);
    b->total = rd32(s + 32); if (!b->total) b->total = rd16(s + 19);
    b->fsinfo = rd16(s + 48); b->media = s[21]; b->hidden = rd32(s + 28); b->serial = rd32(s + 67);
    memcpy(b->label, s + 71, 11); b->label[11] = 0;
    for (int i = 10; i >= 0 && (b->label[i] == ' ' || b->label[i] == 0); i--) b->label[i] = 0;
    if (b->bps != 512 || b->spc == 0 || (b->spc & (b->spc - 1)) || b->spc > 128 || b->reserved == 0 || b->nfats == 0 || b->nfats > 2) return false;
    if (fatsz16 != 0 || b->fatsz == 0 || b->fatsz > 32768 || b->root_clus < 2) return false;
    b->meta = b->reserved + b->nfats * b->fatsz;
    if (b->total <= b->meta) return false;
    b->cap_nclus = b->fatsz * 128 - 2;
    if (b->cap_nclus == 0) return false;
    b->nclus_calc = (b->total - b->meta) / b->spc;
    b->nclus = MIN(b->nclus_calc, b->cap_nclus);
    if (b->nclus == 0 || b->root_clus >= b->nclus + 2) return false;
    return true;
}

/* ---------------- NTFS helpers ---------------- */
static bool ntfs_rec_size(const uint8_t *bs, uint32_t cluster_size, uint32_t *out) {
    int8_t c = (int8_t)bs[0x40];
    uint32_t r;
    if (c < 0) {
        int sh = -(int)c;
        if (sh > 16) return false;
        r = 1u << sh;
    } else if (c > 0) {
        r = (uint32_t)c * cluster_size;
    } else return false;
    if (r < 512 || r > 65536 || (r & (r - 1)) || (r & 511)) return false;
    *out = r;
    return true;
}
static bool ntfs_read_record(blkdev_t *d, uint32_t lba, uint32_t part_sectors, uint64_t lcn, uint32_t spc, uint32_t rec_size, uint32_t rec_no, uint8_t *buf) {
    if (rec_size < 512 || rec_size > 4096 || (rec_size & 511)) return false;
    uint64_t spc64 = spc;
    if (lcn >= (uint64_t)part_sectors / spc64) return false;
    uint64_t sec = (uint64_t)lba + lcn * spc64 + (uint64_t)rec_no * rec_size / 512;
    uint64_t end = sec + rec_size / 512;
    if (sec < (uint64_t)lba || end > (uint64_t)lba + part_sectors) return false;
    return blk_read(d, (uint32_t)sec, rec_size / 512, buf);
}
/* Applies the NTFS update-sequence (fixup) array of a record in place; false if the
 * record's fixup array does not match its sectors. */
static bool ntfs_fixup(uint8_t *rec, uint32_t size) {
    if (size < 512 || (size & 511)) return false;
    uint32_t usa_off = rd16(rec + 4), usa_cnt = rd16(rec + 6);
    uint32_t nsect = size / 512;
    if (usa_cnt != nsect + 1 || usa_off + usa_cnt * 2 > size) return false;
    uint16_t usn = rd16(rec + usa_off);
    for (uint32_t i = 0; i < nsect; i++) {
        uint32_t pos = (i + 1) * 512 - 2;
        if (rd16(rec + pos) != usn) return false;
        rec[pos] = rec[usa_off + 2 + i * 2]; rec[pos + 1] = rec[usa_off + 2 + i * 2 + 1];
    }
    return true;
}
static uint32_t ntfs_find_attr(const uint8_t *rec, uint32_t rec_size, uint32_t type) {
    uint32_t off = rd16(rec + 0x14);
    while (off + 16 <= rec_size) {
        uint32_t t = rd32(rec + off), len = rd32(rec + off + 4);
        if (t == 0xFFFFFFFFu) break;
        if (len < 16 || off + len > rec_size) break;
        if (t == type && rec[off + 9] == 0) return off;
        off += len;
    }
    return 0;
}

/* ---------------- volume checkers (read-only) ---------------- */
static void check_fat32(blkdev_t *d, uint32_t lba, uint32_t part_sectors, const uint8_t boot[512], part_check_t *r) {
    chk_add(r, PART_OK, "File system: FAT32");
    if (memcmp(boot + 82, "FAT32   ", 8)) chk_add(r, PART_WARN, "The file system type string is not 'FAT32'.");
    if (boot[0] != 0xEB && boot[0] != 0xE9) chk_add(r, PART_WARN, "The boot sector's jump instruction is unusual (0x%02X).", boot[0]);
    else if (boot[0] == 0xEB && boot[2] != 0x90) chk_add(r, PART_WARN, "The boot sector's jump instruction is unusual (0xEB 0x%02X).", boot[1]);
    uint32_t bps = rd16(boot + 11), spc = boot[13], reserved = rd16(boot + 14), nfats = boot[16], f16 = rd16(boot + 22);
    uint32_t fatsz = rd32(boot + 36), rootclus = rd32(boot + 44);
    uint32_t total = rd32(boot + 32) ? rd32(boot + 32) : rd16(boot + 19);
    uint8_t media = boot[21];
    uint32_t fsinfo = rd16(boot + 48);
    if (bps != 512) chk_add(r, PART_BAD, "Bytes per sector is %u; 512 is required.", bps);
    if (spc == 0 || (spc & (spc - 1)) || spc > 128) { chk_add(r, PART_BAD, "Sectors per cluster (%u) is invalid.", spc); return; }
    if (reserved == 0) { chk_add(r, PART_BAD, "The reserved sector count is 0."); return; }
    if (nfats == 0) { chk_add(r, PART_BAD, "The number of FAT copies is 0."); return; }
    if (nfats > 2) chk_add(r, PART_WARN, "There are %u FAT copies; this OS's FAT32 driver supports at most 2.", nfats);
    if (f16 != 0) chk_add(r, PART_BAD, "The 16-bit FAT size is nonzero; this looks like a FAT12/16 boot sector, not FAT32.");
    if (fatsz == 0) { chk_add(r, PART_BAD, "The 32-bit FAT size is 0."); return; }
    if (fatsz > 32768) chk_add(r, PART_WARN, "The FAT is %u sectors; this OS's FAT32 driver supports up to 32768.", fatsz);
    if (total == 0) { chk_add(r, PART_BAD, "The total sector count in the boot sector is 0."); return; }
    if (total > part_sectors) chk_add(r, PART_BAD, "The boot sector says the volume is %u sectors, but the partition is only %u sectors.", total, part_sectors);
    else if (total < part_sectors) chk_add(r, PART_WARN, "The file system uses %u of the partition's %u sectors; %u sectors at the end are unused.", total, part_sectors, part_sectors - total);
    uint64_t meta = (uint64_t)reserved + (uint64_t)nfats * fatsz;
    if (meta >= total) { chk_add(r, PART_BAD, "The reserved area and FATs (%llu sectors) do not fit in the volume (%u sectors).", (unsigned long long)meta, total); return; }
    uint64_t ncalc = (total - meta) / spc;
    uint64_t cap = (uint64_t)fatsz * 128 - 2;
    uint64_t nclus = MIN(ncalc, cap);
    if (nclus == 0) { chk_add(r, PART_BAD, "The volume has no data clusters."); return; }
    if (ncalc > cap) chk_add(r, PART_WARN, "The FAT tables describe only %llu clusters, but the volume size needs %llu; the trailing part is not usable.", (unsigned long long)cap, (unsigned long long)ncalc);
    if (rootclus < 2 || rootclus >= nclus + 2) chk_add(r, PART_BAD, "The root directory cluster (%u) is outside the volume (2..%llu).", rootclus, (unsigned long long)(nclus + 1));
    if (media < 0xF0) chk_add(r, PART_WARN, "The media descriptor byte (0x%02X) is invalid.", media);
    if (boot[66] != 0x28 && boot[66] != 0x29) chk_add(r, PART_WARN, "The extended boot signature is 0x%02X (expected 0x28 or 0x29).", boot[66]);
    chk_add(r, PART_OK, "BPB: %u bytes/sector, %u sectors/cluster, %u reserved sectors, %u FAT(s) of %u sectors, %llu clusters.", bps, spc, reserved, nfats, fatsz, (unsigned long long)nclus);
    /* FSInfo */
    uint32_t fsi_rel = fsinfo ? fsinfo : 1;
    uint8_t fs0[512];
    bool fs0_ok = false;
    if (fsi_rel >= reserved) chk_add(r, PART_BAD, "The FSInfo sector (%u) lies outside the reserved area (%u sectors).", fsi_rel, reserved);
    else if (!blk_read(d, lba + fsi_rel, 1, fs0)) chk_add(r, PART_WARN, "The FSInfo sector (sector %u) could not be read.", fsi_rel);
    else if (rd32(fs0) != 0x41615252u || rd32(fs0 + 484) != 0x61417272u || rd32(fs0 + 508) != 0xAA550000u)
        chk_add(r, PART_WARN, "The FSInfo sector (sector %u) has an invalid signature.", fsi_rel);
    else {
        fs0_ok = true;
        uint32_t freec = rd32(fs0 + 488), hint = rd32(fs0 + 492);
        if (freec != 0xFFFFFFFFu && freec > nclus) chk_add(r, PART_WARN, "FSInfo free cluster count (%u) is larger than the volume (%llu clusters).", freec, (unsigned long long)nclus);
        if (hint != 0xFFFFFFFFu && (hint < 2 || hint >= nclus + 2)) chk_add(r, PART_WARN, "FSInfo next-free hint (%u) is outside the volume.", hint);
    }
    /* backup boot sector and backup FSInfo */
    if (reserved > 6) {
        uint8_t bk[512];
        if (!blk_read(d, lba + 6, 1, bk)) chk_add(r, PART_WARN, "The backup boot sector (sector 6) could not be read.");
        else if (memcmp(bk, boot, 512)) chk_add(r, PART_WARN, "The backup boot sector (sector 6) does not match the boot sector.");
    } else chk_add(r, PART_WARN, "The reserved area is too small for a backup boot sector at sector 6.");
    if (reserved > 7) {
        uint8_t fs7[512];
        if (!blk_read(d, lba + 7, 1, fs7)) chk_add(r, PART_WARN, "The backup FSInfo sector (sector 7) could not be read.");
        else if (rd32(fs7) != 0x41615252u || rd32(fs7 + 484) != 0x61417272u || rd32(fs7 + 508) != 0xAA550000u)
            chk_add(r, PART_WARN, "The backup FSInfo sector (sector 7) has an invalid signature.");
        else if (fs0_ok && (rd32(fs7 + 488) != rd32(fs0 + 488) || rd32(fs7 + 492) != rd32(fs0 + 492)))
            chk_add(r, PART_WARN, "The backup FSInfo sector (sector 7) does not match the primary FSInfo.");
    }
    /* FAT[0]/FAT[1], root directory entry and FAT copies */
    uint32_t fat0_lba = lba + reserved;
    uint8_t f0[512];
    if (!blk_read(d, fat0_lba, 1, f0)) chk_add(r, PART_BAD, "The first FAT sector could not be read.");
    else {
        uint32_t e0 = rd32(f0) & 0x0FFFFFFFu, e1 = rd32(f0 + 4) & 0x0FFFFFFFu;
        if (e0 < 0x0FFFFFF8u) chk_add(r, PART_BAD, "FAT[0] (0x%08X) is not an end-of-chain media marker.", rd32(f0));
        else if ((e0 & 0xFF) != media) chk_add(r, PART_WARN, "FAT[0]'s low byte (0x%02X) does not match the media descriptor (0x%02X).", e0 & 0xFF, media);
        if (e1 < 0x0FFFFFF8u) chk_add(r, PART_BAD, "FAT[1] (0x%08X) is not an end-of-chain marker.", rd32(f0 + 4));
    }
    if (rootclus >= 2 && rootclus < nclus + 2) {
        uint32_t off = rootclus * 4, sec = off / 512, insec = (off % 512) / 4;
        uint8_t rb[512];
        if (sec >= fatsz) chk_add(r, PART_BAD, "The root directory cluster's FAT entry lies outside the FAT.");
        else if (blk_read(d, fat0_lba + sec, 1, rb)) {
            uint32_t re = rd32(rb + insec * 4) & 0x0FFFFFFFu;
            if (re == 0) chk_add(r, PART_BAD, "The root directory cluster (%u) is marked free in the FAT.", rootclus);
        } else chk_add(r, PART_BAD, "The FAT sector with the root directory entry could not be read.");
    }
    if (nfats > 1) {
        uint32_t samples[6];
        samples[0] = 0; samples[1] = fatsz > 0 ? fatsz - 1 : 0; samples[2] = fatsz / 2; samples[3] = fatsz / 4;
        samples[4] = (uint32_t)(((uint64_t)fatsz * 3) / 4);
        samples[5] = (rootclus * 4 / 512) < fatsz ? rootclus * 4 / 512 : 0;
        bool diff = false;
        for (uint32_t f = 1; f < nfats && !diff; f++) {
            for (int s = 0; s < 6 && !diff; s++) {
                uint8_t a[512], b2[512];
                if (!blk_read(d, fat0_lba + samples[s], 1, a) || !blk_read(d, lba + reserved + f * fatsz + samples[s], 1, b2)) {
                    chk_add(r, PART_BAD, "FAT copy %u could not be read at sector %u.", f + 1, samples[s]); diff = true; break;
                }
                if (memcmp(a, b2, 512)) {
                    chk_add(r, PART_WARN, "FAT copies 1 and %u differ (for example at FAT sector %u); the file allocation tables are not identical.", f + 1, samples[s]);
                    diff = true;
                }
            }
        }
    }
    /* test mount (read-only) */
    vol_t *v = vol_mount(d, lba, part_sectors);
    if (!v) chk_add(r, PART_WARN, "The FAT32 volume could not be mounted by this OS's driver; the boot sector or FAT may be damaged.");
    else {
        if (vol_kind(v) != FS_FAT32 || strcmp(vol_fs_name(v), "FAT32")) chk_add(r, PART_WARN, "The volume mounted as %s, not FAT32.", vol_fs_name(v));
        else chk_add(r, PART_OK, "The volume mounts: label \"%s\", serial %08X, %llu bytes total, %llu bytes free.", vol_label(v), vol_serial(v),
                     (unsigned long long)vol_total_bytes(v), (unsigned long long)vol_free_bytes(v));
        vol_unmount(v);
    }
}

static void check_ntfs(blkdev_t *d, uint32_t lba, uint32_t part_sectors, const uint8_t bs[512], part_check_t *r) {
    chk_add(r, PART_OK, "File system: NTFS");
    if (memcmp(bs + 3, "NTFS    ", 8)) chk_add(r, PART_WARN, "The OEM identifier is not 'NTFS    '.");
    if (bs[0] != 0xEB && bs[0] != 0xE9) chk_add(r, PART_WARN, "The boot sector's jump instruction is unusual (0x%02X).", bs[0]);
    uint32_t bps = rd16(bs + 0x0B), spc = bs[0x0D];
    if (bps != 512) { chk_add(r, PART_BAD, "Bytes per sector is %u; 512 is required.", bps); return; }
    if (spc == 0 || (spc & (spc - 1)) || spc > 128) { chk_add(r, PART_BAD, "Sectors per cluster (%u) is invalid.", spc); return; }
    if (spc != 8) chk_add(r, PART_WARN, "The volume uses %u sectors per cluster; this OS's NTFS driver supports only 8 sectors (4 KB clusters).", spc);
    uint32_t csz = spc * 512;
    uint64_t total = rd64(bs + 0x28);
    if (total == 0) { chk_add(r, PART_BAD, "The total sector count in the boot sector is 0."); return; }
    if (total > part_sectors) chk_add(r, PART_BAD, "The boot sector says the volume is %llu sectors, but the partition is only %u sectors.", (unsigned long long)total, part_sectors);
    else if (total < (uint64_t)part_sectors - 1) chk_add(r, PART_WARN, "The NTFS volume uses %llu of the partition's %u sectors; the remaining space is unused.", (unsigned long long)total, part_sectors);
    uint64_t nclus = total / spc;
    if (nclus == 0) { chk_add(r, PART_BAD, "The volume has no clusters."); return; }
    uint64_t mft_lcn = rd64(bs + 0x30), mirr_lcn = rd64(bs + 0x38);
    chk_add(r, PART_OK, "BPB: %u bytes/sector, %u sectors/cluster (%u KB), %llu clusters; $MFT at cluster %llu, $MFTMirr at cluster %llu.", bps, spc, csz / 1024,
            (unsigned long long)nclus, (unsigned long long)mft_lcn, (unsigned long long)mirr_lcn);
    bool mft_ok = mft_lcn >= 1 && mft_lcn < nclus;
    if (!mft_ok) chk_add(r, PART_BAD, "The $MFT start cluster (%llu) is outside the volume (1..%llu).", (unsigned long long)mft_lcn, (unsigned long long)(nclus - 1));
    if (mirr_lcn >= nclus) chk_add(r, PART_BAD, "The $MFTMirr cluster (%llu) is outside the volume (0..%llu).", (unsigned long long)mirr_lcn, (unsigned long long)(nclus - 1));
    if (part_sectors > 0) {
        uint32_t bl = lba + part_sectors - 1;
        uint8_t bk[512];
        if (!blk_read(d, bl, 1, bk)) chk_add(r, PART_WARN, "The backup boot sector (sector %u) could not be read.", bl);
        else if (memcmp(bk, bs, 512)) chk_add(r, PART_WARN, "The backup boot sector in the last sector of the partition does not match the boot sector.");
    }
    uint32_t rec_size = 0;
    if (!ntfs_rec_size(bs, csz, &rec_size)) { chk_add(r, PART_BAD, "The MFT record size field in the boot sector is invalid."); return; }
    if (rec_size > 4096) { chk_add(r, PART_INFO, "MFT records are %u bytes; this checker inspects only records up to 4096 bytes, so $MFT and $Volume were not checked.", rec_size); return; }
    uint8_t rec[4096];
    if (!mft_ok) return;
    if (!ntfs_read_record(d, lba, part_sectors, mft_lcn, spc, rec_size, 0, rec)) chk_add(r, PART_BAD, "The $MFT record (record 0) could not be read.");
    else if (memcmp(rec, "FILE", 4)) chk_add(r, PART_BAD, "The $MFT record signature is invalid (expected 'FILE').");
    else {
        if (!ntfs_fixup(rec, rec_size)) chk_add(r, PART_WARN, "The update sequence (fixup) array of the $MFT record is invalid.");
        chk_add(r, PART_OK, "The $MFT record signature is 'FILE'.");
    }
    /* $MFTMirr: record 0 (and the first four records when they fit a small buffer) */
    if (mirr_lcn < nclus) {
        uint8_t mrec[4096];
        if (!ntfs_read_record(d, lba, part_sectors, mirr_lcn, spc, rec_size, 0, mrec)) chk_add(r, PART_WARN, "The $MFTMirr record could not be read.");
        else if (memcmp(mrec, "FILE", 4)) chk_add(r, PART_WARN, "The $MFTMirr record does not start with 'FILE'.");
        else if (mft_ok) {
            uint32_t cmp_n = 4 * rec_size <= 4096 ? 4 * rec_size : rec_size;
            uint8_t *a = kmalloc(cmp_n), *b2 = kmalloc(cmp_n);
            if (a && b2) {
                uint64_t seca = (uint64_t)lba + mft_lcn * spc, secb = (uint64_t)lba + mirr_lcn * spc;
                uint32_t ns = cmp_n / 512;
                if (seca + ns <= (uint64_t)lba + part_sectors && secb + ns <= (uint64_t)lba + part_sectors &&
                    blk_read(d, (uint32_t)seca, ns, a) && blk_read(d, (uint32_t)secb, ns, b2)) {
                    if (memcmp(a, b2, cmp_n)) chk_add(r, PART_WARN, "The $MFTMirr does not match the first records of the $MFT.");
                    else chk_add(r, PART_OK, "The $MFTMirr matches the first records of the $MFT.");
                }
            }
            kfree(a); kfree(b2);
        }
    }
    /* $Volume (record 3): VOLUME_INFORMATION flags, including the dirty bit */
    if (ntfs_read_record(d, lba, part_sectors, mft_lcn, spc, rec_size, 3, rec) && !memcmp(rec, "FILE", 4)) {
        if (!ntfs_fixup(rec, rec_size)) chk_add(r, PART_WARN, "The update sequence (fixup) array of the $Volume record is invalid.");
        uint32_t ao = ntfs_find_attr(rec, rec_size, 0x70);
        if (!ao) chk_add(r, PART_INFO, "The $Volume information attribute was not found; the dirty flag was not checked.");
        else if (rec[ao + 8] != 0) chk_add(r, PART_INFO, "The $Volume information attribute is not resident; the dirty flag was not checked.");
        else {
            uint32_t vlen = rd32(rec + ao + 0x10), voff = rd16(rec + ao + 0x14), alen = rd32(rec + ao + 4);
            if (vlen < 12 || voff + vlen > alen || ao + voff + vlen > rec_size) chk_add(r, PART_WARN, "The $Volume information attribute is malformed.");
            else {
                const uint8_t *vi = rec + ao + voff;
                uint16_t flags = rd16(vi + 10);
                chk_add(r, PART_OK, "NTFS version %u.%u; volume flags 0x%04X.", vi[8], vi[9], flags);
                if (flags & 0x0001) chk_add(r, PART_WARN, "The volume is marked dirty: it was not shut down cleanly or has errors. Run a repair (chkdsk) before relying on it.");
                if (flags & 0x8000) chk_add(r, PART_WARN, "The volume was modified by a repair tool (the chkdsk flag is set).");
            }
        }
    } else chk_add(r, PART_INFO, "The $Volume record (MFT record 3) could not be read; the dirty flag was not checked.");
}

static void check_volume_into(blkdev_t *d, uint32_t lba, uint32_t sectors, uint8_t type_hint, part_check_t *r);

/* Extended partition: walk the EBR chain read-only, validate each link and check each
 * logical drive's file system. */
static void check_ebr_chain(blkdev_t *d, uint32_t ext_lba, uint32_t ext_sectors, part_check_t *r) {
    uint64_t ext_end = (uint64_t)ext_lba + ext_sectors;
    if (ext_end > d->sectors) { chk_add(r, PART_BAD, "The extended partition (sectors %u..%llu) extends past the end of the disk.", ext_lba, (unsigned long long)(ext_end - 1)); return; }
    uint32_t seen[16], cur = ext_lba;
    int nseen = 0, logical = 0;
    for (;;) {
        for (int i = 0; i < nseen; i++) if (seen[i] == cur) { chk_add(r, PART_BAD, "The extended partition's EBR chain loops back to sector %u.", cur); return; }
        if (nseen >= 16) { chk_add(r, PART_WARN, "The extended partition has more than 16 logical drives; the rest were not followed."); break; }
        if (cur < ext_lba || (uint64_t)cur >= ext_end) { chk_add(r, PART_BAD, "An EBR at sector %u lies outside the extended partition.", cur); return; }
        seen[nseen++] = cur;
        uint8_t s[512];
        if (!blk_read(d, cur, 1, s)) { chk_add(r, PART_BAD, "The EBR at sector %u could not be read.", cur); return; }
        if (s[510] != 0x55 || s[511] != 0xAA) { chk_add(r, PART_BAD, "The EBR at sector %u has no 0x55AA signature.", cur); return; }
        const uint8_t *e0 = s + 446, *e1 = s + 446 + 16;
        uint8_t b0 = e0[0], t0 = e0[4]; uint32_t l0 = rd32(e0 + 8), n0 = rd32(e0 + 12);
        uint8_t t1 = e1[4]; uint32_t l1 = rd32(e1 + 8), n1 = rd32(e1 + 12);
        if (!t0 || !n0) chk_add(r, PART_WARN, "The EBR at sector %u has no logical partition entry.", cur);
        else {
            logical++;
            uint64_t ls = (uint64_t)cur + l0, le = ls + n0;
            if (b0 != 0 && b0 != 0x80) chk_add(r, PART_WARN, "Logical drive %d has an invalid boot flag (0x%02X).", logical, b0);
            if (ls < ext_lba || le > ext_end || le > d->sectors)
                chk_add(r, PART_BAD, "Logical drive %d (sectors %llu..%llu) lies outside the extended partition.", logical, (unsigned long long)ls, (unsigned long long)(le - 1));
            else {
                chk_add(r, PART_INFO, "Logical drive %d: type %s (0x%02X), sectors %llu..%llu (%llu MB).", logical, part_type_name(t0), t0,
                        (unsigned long long)ls, (unsigned long long)(le - 1), (unsigned long long)(n0 / 2048));
                char saved_code[32];
                strlcpy(saved_code, r->code, sizeof saved_code);
                check_volume_into(d, (uint32_t)ls, n0, 0, r);     /* detect the logical drive's FS from its boot sector */
                strlcpy(r->code, saved_code, sizeof r->code);     /* keep the container's own status code */
            }
        }
        if (!t1) break;
        if (t1 != 0x05 && t1 != 0x0F) { chk_add(r, PART_WARN, "The EBR at sector %u has an unexpected second entry type (0x%02X).", cur, t1); break; }
        if (!n1) { chk_add(r, PART_BAD, "The EBR at sector %u has a next-EBR entry with no sectors.", cur); return; }
        uint64_t next = (uint64_t)ext_lba + l1;
        if (next > 0xFFFFFFFFu) { chk_add(r, PART_BAD, "The EBR chain points past the 2 TiB sector limit."); return; }
        cur = (uint32_t)next;
    }
    if (logical == 0) chk_add(r, PART_INFO, "The extended partition has no logical drives.");
    else chk_add(r, PART_OK, "The extended partition's EBR chain is valid: %d logical drive(s) found (listed above).", logical);
}

static void check_volume_into(blkdev_t *d, uint32_t lba, uint32_t sectors, uint8_t type_hint, part_check_t *r) {
    if (!d || d->dead) { chk_add(r, PART_BAD, "The disk is not available."); return; }
    if (!sectors || (uint64_t)lba + sectors > d->sectors) {
        chk_add(r, PART_BAD, "The partition lies outside the disk (%u sectors).", d->sectors);
        return;
    }
    if (part_is_extended(type_hint)) { check_ebr_chain(d, lba, sectors, r); return; }
    uint8_t boot[512];
    if (!blk_read(d, lba, 1, boot)) { chk_add(r, PART_BAD, "The boot sector (sector %u) could not be read.", lba); return; }
    bool sig = boot[510] == 0x55 && boot[511] == 0xAA;
    bool ntfs = !memcmp(boot + 3, "NTFS    ", 8);
    bool fat32 = !memcmp(boot + 82, "FAT32   ", 8) || (rd16(boot + 22) == 0 && rd32(boot + 36) > 0 && rd32(boot + 44) >= 2 && rd16(boot + 11) == 512);
    if (ntfs) {
        if (!sig) chk_add(r, PART_BAD, "The boot sector signature 0x55AA is missing.");
        check_ntfs(d, lba, sectors, boot, r);
        return;
    }
    if (fat32 && (sig || !memcmp(boot + 82, "FAT32   ", 8))) {
        if (!sig) chk_add(r, PART_BAD, "The boot sector signature 0x55AA is missing.");
        check_fat32(d, lba, sectors, boot, r);
        return;
    }
    bool fat16 = !memcmp(boot + 54, "FAT16   ", 8) || !memcmp(boot + 54, "FAT12   ", 8) || !memcmp(boot + 82, "FAT16   ", 8) ||
                 !memcmp(boot + 82, "FAT12   ", 8) || (sig && rd16(boot + 22) != 0 && rd32(boot + 36) == 0);
    if (fat16) {
        chk_add(r, PART_INFO, "FAT12/FAT16 file system detected; this checker supports FAT32 and NTFS only.");
        strlcpy(r->code, "Not checked", sizeof r->code);
        return;
    }
    if (!sig) {
        bool all_zero = true;
        for (int i = 0; i < 512; i++) if (boot[i]) { all_zero = false; break; }
        if (all_zero) chk_add(r, PART_INFO, "The partition is empty/unformatted (the first sector is all zeros).");
        else chk_add(r, PART_INFO, "No FAT32 or NTFS file system was found; the partition appears to be raw/unformatted.");
        strlcpy(r->code, "Unformatted", sizeof r->code);
        return;
    }
    chk_add(r, PART_WARN, "A boot sector with a 0x55AA signature is present, but the file system is not FAT32 or NTFS (raw or an unsupported file system).");
    strlcpy(r->code, "Unrecognized", sizeof r->code);
}

void part_check_volume(blkdev_t *d, uint32_t lba, uint32_t sectors, uint8_t type_hint, part_check_t *res) {
    chk_reset(res, "Healthy");
    check_volume_into(d, lba, sectors, type_hint, res);
    chk_finish(res);
}

/* ---- table checks ---- */
int part_check_table(blkdev_t *d, part_check_t *res) {
    chk_reset(res, "Healthy");
    if (!d || d->dead) { chk_add(res, PART_BAD, "The disk is not available."); chk_finish(res); return res->level; }
    if (d->optical) { chk_add(res, PART_INFO, "CD/DVD drives do not have partition tables."); strlcpy(res->code, "Not checked", sizeof res->code); return res->level; }
    if (!d->sectors) { chk_add(res, PART_INFO, "There is no medium in the drive."); strlcpy(res->code, "Not checked", sizeof res->code); return res->level; }
    part_disk_info_t *info = kzalloc(sizeof *info);
    if (!info) { chk_add(res, PART_BAD, "Not enough memory to check the disk."); chk_finish(res); return res->level; }
    part_probe_disk(d, info);
    if (info->style == PART_STYLE_MBR) {
        part_t parts[4];
        if (!mbr_read(d, parts)) { chk_add(res, PART_BAD, "The MBR boot sector could not be read."); }
        else {
            chk_add(res, PART_OK, "MBR boot sector signature 0x55AA is present.");
            check_mbr_into(parts, d->sectors, res);
            for (int i = 0; i < 4; i++) if (parts[i].type && parts[i].sectors && part_is_extended(parts[i].type)) {
                chk_add(res, PART_INFO, "Extended partition %d: checking the EBR chain (read-only).", i + 1);
                check_ebr_chain(d, parts[i].lba, parts[i].sectors, res);
            }
        }
    } else if (info->style == PART_STYLE_GPT) {
        chk_add(res, PART_INFO, "GUID Partition Table (GPT): read-only.");
        if (info->protective) chk_add(res, PART_OK, "Protective MBR entry (type 0xEE) is present.");
        else chk_add(res, PART_WARN, "The protective MBR entry (type 0xEE) is missing; the GPT was recognized by its header.");
        if (info->gpt_primary_ok) {
            chk_add(res, PART_OK, "Primary GPT header (sector 1) is valid: CRC32 matches.");
            if (info->gpt_entries_ok && !info->gpt_using_backup) chk_add(res, PART_OK, "Primary GPT partition entry array CRC32 matches.");
            else if (!info->gpt_entries_ok && !info->gpt_using_backup) chk_add(res, PART_BAD, "The GPT partition entry array CRC32 does not match; the entries may be damaged.");
        } else {
            chk_add(res, PART_BAD, "The primary GPT header (sector 1) is missing or damaged (signature or CRC32 mismatch).");
        }
        if (info->gpt_backup_ok) {
            if (info->gpt_entries_ok && info->gpt_backup_entries_ok) chk_add(res, PART_OK, "Backup GPT header and entry array are valid (sector %llu).", (unsigned long long)info->gpt_backup_lba);
            else chk_add(res, PART_WARN, "Backup GPT header (sector %llu) is valid, but its partition entry array could not be verified.", (unsigned long long)info->gpt_backup_lba);
        } else chk_add(res, PART_WARN, "The backup GPT header is missing or damaged.");
        if (info->gpt_using_backup) chk_add(res, PART_WARN, "The primary GPT is damaged; the partitions below come from the backup GPT (sector %llu).", (unsigned long long)info->gpt_backup_lba);
        if (info->gpt_primary_ok || info->gpt_backup_ok) {
            if (info->gpt_backup_lba != (uint64_t)d->sectors - 1) chk_add(res, PART_WARN, "The backup GPT header is not in the disk's last sector (%u).", d->sectors - 1);
            if (info->gpt_entries_ok) {
                if (info->gpt_num_entries != 128 || info->gpt_entry_size != 128)
                    chk_add(res, PART_INFO, "GPT geometry: %u entries of %u bytes, usable sectors %llu..%llu.", info->gpt_num_entries, info->gpt_entry_size,
                            (unsigned long long)info->gpt_first_usable, (unsigned long long)info->gpt_last_usable);
                else chk_add(res, PART_INFO, "Usable sectors %llu..%llu; %d partition(s) defined%s.", (unsigned long long)info->gpt_first_usable,
                             (unsigned long long)info->gpt_last_usable, info->gpt_nparts, info->gpt_truncated ? " (at least)" : "");
                for (int i = 0; i < info->gpt_nparts; i++) {
                    part_gpt_part_t *g = &info->gpt_parts[i];
                    if (g->first_lba > g->last_lba) { chk_add(res, PART_BAD, "GPT partition %d ends before it starts (sectors %llu..%llu).", i + 1, (unsigned long long)g->first_lba, (unsigned long long)g->last_lba); continue; }
                    if (g->first_lba < info->gpt_first_usable || g->last_lba > info->gpt_last_usable || g->last_lba >= d->sectors)
                        chk_add(res, PART_BAD, "GPT partition %d \"%s\" (sectors %llu..%llu) lies outside the usable area (%llu..%llu).", i + 1, g->name[0] ? g->name : g->type_name,
                                (unsigned long long)g->first_lba, (unsigned long long)g->last_lba, (unsigned long long)info->gpt_first_usable, (unsigned long long)info->gpt_last_usable);
                    chk_add(res, PART_INFO, "GPT partition %d: \"%s\" (%s), sectors %llu..%llu (%llu MB).", i + 1, g->name[0] ? g->name : g->type_name, g->type_name,
                            (unsigned long long)g->first_lba, (unsigned long long)g->last_lba, (unsigned long long)((g->last_lba - g->first_lba + 1) / 2048));
                }
                for (int a = 0; a < info->gpt_nparts; a++) for (int b = a + 1; b < info->gpt_nparts; b++) {
                    part_gpt_part_t *p = &info->gpt_parts[a], *q = &info->gpt_parts[b];
                    if (p->first_lba <= p->last_lba && q->first_lba <= q->last_lba && p->first_lba <= q->last_lba && q->first_lba <= p->last_lba)
                        chk_add(res, PART_BAD, "GPT partitions %d and %d overlap (sectors %llu..%llu and %llu..%llu).", a + 1, b + 1,
                                (unsigned long long)p->first_lba, (unsigned long long)p->last_lba, (unsigned long long)q->first_lba, (unsigned long long)q->last_lba);
                }
                if (info->gpt_nparts == 0) chk_add(res, PART_INFO, "No GPT partitions are defined on the disk.");
            }
            if (res->level != PART_BAD && res->level != PART_WARN) chk_add(res, PART_OK, "The GPT is consistent: partition table and entries are valid.");
        }
    } else {
        if (info->blank) { chk_add(res, PART_INFO, "The disk has no partition table (uninitialized/blank)."); strlcpy(res->code, "Uninitialized", sizeof res->code); kfree(info); return res->level; }
        chk_add(res, PART_WARN, "Sector 0 has no valid MBR signature (0x55AA) and no GPT was found, but it is not blank; the disk was not modified.");
        strlcpy(res->code, "Unrecognized", sizeof res->code);
    }
    kfree(info);
    chk_finish(res);
    return res->level;
}

void part_check_mbr_part(blkdev_t *d, int slot, part_check_t *res) {
    chk_reset(res, "Healthy");
    if (!d || d->dead) { chk_add(res, PART_BAD, "The disk is not available."); chk_finish(res); return; }
    part_t parts[4];
    if (!mbr_read(d, parts)) { chk_add(res, PART_BAD, "The disk does not have a valid MBR partition table."); chk_finish(res); return; }
    if (slot < 0 || slot > 3 || !parts[slot].type || !parts[slot].sectors) { chk_add(res, PART_BAD, "Partition %d does not exist.", slot + 1); chk_finish(res); return; }
    part_t *p = &parts[slot];
    if (p->boot != 0 && p->boot != 0x80) chk_add(res, PART_BAD, "The partition's boot flag (0x%02X) is invalid.", p->boot);
    if (p->lba == 0) chk_add(res, PART_BAD, "The partition starts at sector 0, overlapping the partition table.");
    else if (p->lba < PART_ALIGN) chk_add(res, PART_WARN, "The partition starts at sector %u, not aligned to 2048 sectors (1 MB).", p->lba);
    uint64_t end = (uint64_t)p->lba + p->sectors;
    if (end > d->sectors) chk_add(res, PART_BAD, "The partition ends at sector %llu, past the end of the disk (%u sectors).", (unsigned long long)(end - 1), d->sectors);
    for (int i = 0; i < 4; i++) if (i != slot && parts[i].type && parts[i].sectors) {
        uint64_t oe = (uint64_t)parts[i].lba + parts[i].sectors;
        if ((uint64_t)p->lba < oe && (uint64_t)parts[i].lba < end)
            chk_add(res, PART_BAD, "The partition overlaps Partition %d (sectors %u..%llu).", i + 1, parts[i].lba, (unsigned long long)(oe - 1));
    }
    if (p->boot == 0x80) for (int i = 0; i < 4; i++) if (i != slot && parts[i].boot == 0x80) {
        chk_add(res, PART_WARN, "More than one partition is marked active (Partitions %d and %d); the boot disk may be ambiguous.", slot + 1, i + 1);
        break;
    }
    if (!strcmp(part_type_name(p->type), "Unknown")) chk_add(res, PART_WARN, "The partition has an unknown partition type (0x%02X).", p->type);
    if (part_is_system_part(d, slot)) chk_add(res, PART_INFO, "This is the running system partition (C:); the check is read-only.");
    if (part_is_extended(p->type)) check_ebr_chain(d, p->lba, p->sectors, res);
    else check_volume_into(d, p->lba, p->sectors, p->type, res);
    chk_finish(res);
}

void part_check_gpt_part(blkdev_t *d, int gpt_index, part_check_t *res) {
    chk_reset(res, "Healthy");
    if (!d || d->dead) { chk_add(res, PART_BAD, "The disk is not available."); chk_finish(res); return; }
    part_disk_info_t *info = kzalloc(sizeof *info);
    if (!info) { chk_add(res, PART_BAD, "Not enough memory to check the partition."); chk_finish(res); return; }
    part_probe_disk(d, info);
    if (info->style != PART_STYLE_GPT) { chk_add(res, PART_BAD, "The disk does not have a GPT partition table."); kfree(info); chk_finish(res); return; }
    if (gpt_index < 0 || gpt_index >= info->gpt_nparts) {
        chk_add(res, PART_BAD, "GPT partition %d was not found (the partition table may have changed).", gpt_index + 1);
        kfree(info); chk_finish(res); return;
    }
    part_gpt_part_t *g = &info->gpt_parts[gpt_index];
    if (!info->gpt_entries_ok) chk_add(res, PART_WARN, "The GPT partition entry array is damaged; the entries could not be verified.");
    if (g->first_lba > g->last_lba) chk_add(res, PART_BAD, "The GPT entry ends before it starts (sectors %llu..%llu).", (unsigned long long)g->first_lba, (unsigned long long)g->last_lba);
    if (!strcmp(g->type_name, "GPT partition")) chk_add(res, PART_INFO, "GPT partition type is not one of the common types recognized by this checker.");
    chk_add(res, PART_INFO, "GPT partition: \"%s\" (%s), sectors %llu..%llu. GPT disks are read-only in Disk Management.", g->name[0] ? g->name : g->type_name, g->type_name,
            (unsigned long long)g->first_lba, (unsigned long long)g->last_lba);
    if (g->first_lba < info->gpt_first_usable || g->last_lba > info->gpt_last_usable || g->last_lba >= d->sectors)
        chk_add(res, PART_BAD, "The GPT partition lies outside the usable area of the disk (%llu..%llu).", (unsigned long long)info->gpt_first_usable, (unsigned long long)info->gpt_last_usable);
    for (int i = 0; i < info->gpt_nparts; i++) if (i != gpt_index) {
        part_gpt_part_t *q = &info->gpt_parts[i];
        if (g->first_lba <= g->last_lba && q->first_lba <= q->last_lba && g->first_lba <= q->last_lba && q->first_lba <= g->last_lba)
            chk_add(res, PART_BAD, "The GPT partition overlaps GPT Partition %d (sectors %llu..%llu).", i + 1, (unsigned long long)q->first_lba, (unsigned long long)q->last_lba);
    }
    if (g->first_lba <= g->last_lba && g->last_lba < d->sectors) {
        uint64_t len = g->last_lba - g->first_lba + 1;
        if (len <= 0xFFFFFFFFu) check_volume_into(d, (uint32_t)g->first_lba, (uint32_t)len, 0, res);
        else chk_add(res, PART_BAD, "The GPT partition is too large to check.");
    }
    kfree(info);
    chk_finish(res);
}

/* ---------------- partition creation / deletion / formatting ---------------- */
static void part_clean_label(const char *label, char *out, int cap) {
    int n = 0;
    if (label) {
        while (*label == ' ') label++;
        for (; *label && n < cap - 1; label++) {
            unsigned char c = (unsigned char)*label;
            if (c < 0x20 || c == 0x7F) continue;
            out[n++] = (char)c;
        }
        while (n > 0 && out[n - 1] == ' ') n--;
    }
    out[n] = 0;
}

/* Reads and validates the current table for an editing operation.  Refuses GPT disks
 * and uninitialized disks whose sector 0 is not blank. */
static bool edit_begin(blkdev_t *d, part_t parts[4], bool *has_mbr, char *err, int errcap) {
    *has_mbr = false;
    if (!d || d->dead) return part_fail(err, errcap, "The disk is not available.");
    if (d->optical) return part_fail(err, errcap, "CD/DVD drives are read-only.");
    if (!d->sectors) return part_fail(err, errcap, "The disk reports no sectors.");
    if (d->removable && part_has_mounted_removable())
        return part_fail(err, errcap, "A volume on a removable disk is currently mounted (it has a drive letter). Eject it first. No changes were made.");
    part_disk_info_t *info = kzalloc(sizeof *info);
    if (!info) return part_fail(err, errcap, "Not enough memory.");
    part_probe_disk(d, info);
    int style = info->style; bool blank = info->blank;
    kfree(info);
    if (style == PART_STYLE_GPT) return part_fail(err, errcap, "The disk uses a GUID Partition Table (GPT). GPT disks are read-only in Disk Management.");
    if (style == PART_STYLE_MBR) {
        if (!mbr_read(d, parts)) return part_fail(err, errcap, "The MBR partition table could not be read.");
        *has_mbr = true;
        return true;
    }
    if (!blank) return part_fail(err, errcap, "The disk has no valid MBR, and sector 0 is not blank, so it will not be overwritten.");
    memset(parts, 0, sizeof(part_t) * 4);
    return true;
}

bool part_create(blkdev_t *d, part_gap_t gap, uint32_t mb, int fskind, const char *label, progress_fn cb, char *err, int errcap, part_t out_parts[4], int *slot_out) {
    if (err && errcap > 0) err[0] = 0;
    if (fskind != FS_FAT32 && fskind != FS_NTFS) return part_fail(err, errcap, "Choose FAT32 or NTFS for the new volume.");
    if (mb < PART_MIN_MB) { if (err && errcap) snprintf(err, errcap, "The new partition must be at least %u MB.", PART_MIN_MB); return false; }
    if ((gap.lba & (PART_ALIGN - 1)) || gap.lba < PART_ALIGN) return part_fail(err, errcap, "The new partition must start on a 2048-sector (1 MB) aligned boundary after the first megabyte.");
    if (gap.sectors < PART_MIN_SECTORS) { if (err && errcap) snprintf(err, errcap, "There is not enough unallocated space: a new partition needs at least %u MB.", PART_MIN_MB); return false; }
    uint64_t want = (uint64_t)mb * PART_ALIGN;
    uint64_t fit = (uint64_t)(gap.sectors / PART_ALIGN) * PART_ALIGN;
    uint32_t sectors = (uint32_t)MIN(want, fit);
    if (sectors < PART_MIN_SECTORS) { if (err && errcap) snprintf(err, errcap, "There is not enough unallocated space: a new partition needs at least %u MB.", PART_MIN_MB); return false; }
    if (fskind == FS_FAT32) {
        uint32_t maxsec = 0;
        if (!part_fat32_size_ok(sectors, &maxsec)) {
            if (err && errcap) snprintf(err, errcap, "FAT32 cannot format a %u MB volume. Choose NTFS or a size up to %u MB.", sectors / 2048, maxsec / 2048);
            return false;
        }
    } else if (sectors < PART_MIN_SECTORS) return part_fail(err, errcap, "NTFS needs at least 64 MB.");
    part_t cur[4]; bool has_mbr = false;
    if (!edit_begin(d, cur, &has_mbr, err, errcap)) return false;
    if (!gap_is_free(cur, d->sectors, gap.lba, sectors))
        return part_fail(err, errcap, "The selected space is no longer unallocated (the partition table may have changed). Refresh and try again.");
    int slot = part_free_slot(cur);
    if (slot < 0) return part_fail(err, errcap, "The disk already has four primary partitions, which is the MBR limit. Delete one first (extended/logical partitions are not supported by Disk Management).");
    part_t old[4];
    memcpy(old, cur, sizeof old);
    cur[slot].type = vol_part_type(fskind); cur[slot].boot = 0; cur[slot].lba = gap.lba; cur[slot].sectors = sectors;
    if (cb) cb(2, "Writing the partition table");
    if (!mbr_write(d, cur, NULL)) return part_fail(err, errcap, "The partition table could not be written to the disk.");
    part_t chk[4];
    if (!mbr_read(d, chk) || chk[slot].type != cur[slot].type || chk[slot].lba != gap.lba || chk[slot].sectors != sectors || chk[slot].boot) {
        mbr_write(d, old, NULL); blk_flush(d);
        return part_fail(err, errcap, "The new partition table entry could not be verified; the old table was restored.");
    }
    char lab[40], ferr[160] = {0};
    part_clean_label(label, lab, fskind == FS_FAT32 ? 12 : 33);
    if (cb) cb(5, "Formatting the new volume");
    if (!vol_format(fskind, d, gap.lba, sectors, lab, false, rand_next(), cb, ferr, sizeof ferr)) {
        mbr_write(d, old, NULL); blk_flush(d);
        if (err && errcap) snprintf(err, errcap, "The volume could not be formatted: %s The new partition table entry was removed.", ferr[0] ? ferr : "unknown error");
        return false;
    }
    blk_flush(d);
    if (cb) cb(100, "Complete");
    if (out_parts) memcpy(out_parts, cur, sizeof cur);
    if (slot_out) *slot_out = slot;
    klog("part: created partition %d on disk %d: %s, %u MB at sector %u", slot + 1, d->index, fskind == FS_NTFS ? "NTFS" : "FAT32", sectors / 2048, gap.lba);
    return true;
}

bool part_delete(blkdev_t *d, int slot, part_t out_parts[4], char *err, int errcap) {
    if (err && errcap > 0) err[0] = 0;
    part_t cur[4]; bool has_mbr = false;
    if (!edit_begin(d, cur, &has_mbr, err, errcap)) return false;
    if (!has_mbr) return part_fail(err, errcap, "The disk has no MBR partition table.");
    if (slot < 0 || slot > 3 || !cur[slot].type || !cur[slot].sectors) return part_fail(err, errcap, "The selected partition no longer exists. Refresh and try again.");
    if (part_is_extended(cur[slot].type)) return part_fail(err, errcap, "Extended partitions contain logical drives and cannot be deleted by Disk Management.");
    if (cur[slot].type == 0xEE) return part_fail(err, errcap, "GPT protective partitions cannot be deleted by Disk Management.");
    if (part_is_system_disk(d)) {
        if (err && errcap) snprintf(err, errcap, "Disk %d holds the running system (C:). Partitions on the system disk cannot be deleted from Disk Management.", d->index);
        return false;
    }
    if (part_is_system_part(d, slot)) return part_fail(err, errcap, "The running system partition (C:) cannot be deleted.");
    part_t old[4];
    memcpy(old, cur, sizeof old);
    memset(&cur[slot], 0, sizeof cur[slot]);
    if (!mbr_write(d, cur, NULL)) return part_fail(err, errcap, "The partition table could not be updated.");
    part_t chk[4];
    if (!mbr_read(d, chk) || chk[slot].type || chk[slot].sectors) {
        mbr_write(d, old, NULL); blk_flush(d);
        return part_fail(err, errcap, "The updated partition table could not be verified; the old table was restored.");
    }
    blk_flush(d);
    if (out_parts) memcpy(out_parts, cur, sizeof cur);
    klog("part: deleted partition %d on disk %d (was %s, sectors %u..%llu)", slot + 1, d->index, part_type_name(old[slot].type), old[slot].lba,
         (unsigned long long)((uint64_t)old[slot].lba + old[slot].sectors - 1));
    return true;
}

bool part_format(blkdev_t *d, int slot, int fskind, const char *label, bool full, progress_fn cb, char *err, int errcap, part_t out_parts[4]) {
    if (err && errcap > 0) err[0] = 0;
    if (fskind != FS_FAT32 && fskind != FS_NTFS) return part_fail(err, errcap, "Choose FAT32 or NTFS.");
    part_t cur[4]; bool has_mbr = false;
    if (!edit_begin(d, cur, &has_mbr, err, errcap)) return false;
    if (!has_mbr) return part_fail(err, errcap, "The disk has no MBR partition table.");
    if (slot < 0 || slot > 3 || !cur[slot].type || !cur[slot].sectors) return part_fail(err, errcap, "The selected partition no longer exists. Refresh and try again.");
    part_t p = cur[slot];
    if (part_is_extended(p.type)) return part_fail(err, errcap, "Extended partitions cannot be formatted directly; logical drives are not supported by Disk Management.");
    if (p.type == 0xEE) return part_fail(err, errcap, "GPT protective partitions cannot be formatted by Disk Management.");
    if (part_is_system_part(d, slot)) return part_fail(err, errcap, "The running system partition (C:) cannot be formatted while it is in use.");
    if (part_is_system_disk(d)) {
        if (err && errcap) snprintf(err, errcap, "Disk %d holds the running system (C:). Partitions on the system disk cannot be formatted while it is running.", d->index);
        return false;
    }
    if (fskind == FS_FAT32) {
        uint32_t maxsec = 0;
        if (!part_fat32_size_ok(p.sectors, &maxsec)) {
            if (err && errcap) snprintf(err, errcap, "FAT32 cannot format this %u MB partition (FAT32 supports 32 MB to about 128 GB, max %u MB here). Choose NTFS.", p.sectors / 2048, maxsec / 2048);
            return false;
        }
    } else if (p.sectors < PART_MIN_SECTORS) return part_fail(err, errcap, "NTFS needs at least 64 MB.");
    char lab[40];
    part_clean_label(label, lab, fskind == FS_FAT32 ? 12 : 33);
    if (cb) cb(1, "Formatting the volume");
    if (!vol_format(fskind, d, p.lba, p.sectors, lab, full, rand_next(), cb, err, errcap)) return false;
    uint8_t want = vol_part_type(fskind);
    if (cur[slot].type != want) {
        part_t old[4];
        memcpy(old, cur, sizeof old);
        cur[slot].type = want;
        if (!mbr_write(d, cur, NULL)) {
            if (err && errcap) strlcpy(err, "The volume was formatted, but the partition type byte could not be updated in the partition table. Run Check Disk.", errcap);
            blk_flush(d);
            return false;
        }
        part_t chk[4];
        if (!mbr_read(d, chk) || chk[slot].type != want) {
            if (err && errcap) strlcpy(err, "The volume was formatted, but the updated partition type could not be verified. Run Check Disk.", errcap);
            blk_flush(d);
            return false;
        }
    }
    blk_flush(d);
    if (cb) cb(100, "Complete");
    if (out_parts) memcpy(out_parts, cur, sizeof cur);
    klog("part: formatted partition %d on disk %d as %s (%u MB)", slot + 1, d->index, fskind == FS_NTFS ? "NTFS" : "FAT32", p.sectors / 2048);
    return true;
}

/* ---------------- emptiness tests (for the safe empty-volume reformat path) ---------------- */
static bool fat32_is_empty(blkdev_t *d, uint32_t lba, uint32_t part_sectors, const fat32_bpb_t *b) {
    (void)part_sectors;
    if (b->meta >= b->total) return false;
    uint32_t c = b->root_clus;
    uint64_t nclus = b->nclus, meta = b->meta;
    if (c < 2 || c >= nclus + 2) return false;
    uint8_t sec[512];
    for (uint32_t guard = 0; guard <= nclus; guard++) {
        if (c < 2 || c >= nclus + 2) return false;
        uint64_t clba = (uint64_t)lba + meta + (uint64_t)(c - 2) * b->spc;
        for (uint32_t s = 0; s < b->spc; s++) {
            if (!blk_read(d, (uint32_t)(clba + s), 1, sec)) return false;
            for (int e = 0; e < 16; e++) {
                const uint8_t *de = sec + e * 32;
                if (de[0] == 0x00) return true;                 /* end-of-directory marker */
                if (de[0] == 0xE5) continue;                    /* deleted entry */
                uint8_t attr = de[11];
                if ((attr & 0x3F) == 0x0F) continue;            /* long file name fragment */
                if (attr & 0x08) continue;                      /* volume label */
                if (de[0] == '.' && de[1] == ' ') continue;     /* "." (root has no "..") */
                return false;                                   /* a real file or folder entry */
            }
        }
        /* follow the root directory's cluster chain in FAT copy 0 */
        uint64_t off = (uint64_t)c * 4;
        uint32_t fsec = (uint32_t)(off / 512), insec = (uint32_t)((off % 512) / 4);
        if (fsec >= b->fatsz || !blk_read(d, lba + b->reserved + fsec, 1, sec)) return false;
        uint32_t next = rd32(sec + insec * 4) & 0x0FFFFFFFu;
        if (next >= 0x0FFFFFF8u) return true;                   /* end of directory */
        if (next < 2 || next >= nclus + 2) return false;        /* damaged chain: cannot prove empty */
        c = next;
    }
    return false;
}

/* Reads the $MFT $BITMAP attribute of record 0 and returns true only when no MFT
 * record at index 16 or above is in use (the formatter marks records 0..15 as the
 * system files; any user file or folder needs a record >= 16). */
static bool ntfs_is_empty(blkdev_t *d, uint32_t lba, uint32_t part_sectors, const uint8_t *bs) {
    uint32_t bps = rd16(bs + 0x0B), spc = bs[0x0D];
    if (bps != 512 || spc == 0 || (spc & (spc - 1)) || spc > 128) return false;
    uint32_t csz = spc * 512;
    uint64_t total = rd64(bs + 0x28);
    if (total > part_sectors) total = part_sectors;
    uint64_t nclus = total / spc, mft_lcn = rd64(bs + 0x30);
    if (nclus == 0 || mft_lcn == 0 || mft_lcn >= nclus) return false;
    uint32_t rec_size = 0;
    if (!ntfs_rec_size(bs, csz, &rec_size) || rec_size > 4096) return false;
    uint8_t *rec = kzalloc(4096);
    if (!rec) return false;
    bool result = false;
    if (ntfs_read_record(d, lba, part_sectors, mft_lcn, spc, rec_size, 0, rec) && !memcmp(rec, "FILE", 4)) {
        ntfs_fixup(rec, rec_size);
        uint32_t ao = ntfs_find_attr(rec, rec_size, 0xB0);
        if (ao && rec[ao + 8] != 0) {
            uint64_t dsize = rd64(rec + ao + 0x30);
            uint32_t alen = rd32(rec + ao + 4), roff = rd16(rec + ao + 0x20);
            if (dsize > 0 && dsize <= 4096 && roff < alen) {
                uint8_t *bm = kzalloc(4096);
                if (bm) {
                    uint32_t got = 0, pos = ao + roff, aend = ao + alen;
                    uint64_t cur_lcn = 0;
                    bool okr = true;
                    while (pos < aend && got < dsize && okr) {
                        uint8_t h = rec[pos++];
                        if (h == 0) break;
                        uint32_t ls = h & 0x0F, os = (h >> 4) & 0x0F;
                        if (!ls || !os || os > 8 || pos + ls + os > aend) { okr = false; break; }
                        uint64_t len = 0;
                        for (uint32_t i = 0; i < ls; i++) len |= (uint64_t)rec[pos + i] << (8 * i);
                        pos += ls;
                        int64_t delta = 0;
                        for (uint32_t i = 0; i < os; i++) delta |= (int64_t)rec[pos + i] << (8 * i);
                        if (os < 8 && (rec[pos + os - 1] & 0x80)) delta |= -(1LL << (8 * os));
                        pos += os;
                        if (!len || (delta < 0 && cur_lcn < (uint64_t)(-delta))) { okr = false; break; }
                        cur_lcn = (uint64_t)((int64_t)cur_lcn + delta);
                        uint64_t run_bytes = len * csz;
                        uint32_t want = (uint32_t)MIN((uint64_t)(dsize - got), run_bytes);
                        uint64_t sec0 = (uint64_t)lba + cur_lcn * spc;
                        uint32_t nsec = (want + 511) / 512;
                        if (cur_lcn >= nclus || sec0 + nsec > (uint64_t)lba + part_sectors || !blk_read(d, (uint32_t)sec0, nsec, bm + got)) { okr = false; break; }
                        got += want;
                    }
                    if (okr && got >= dsize) {
                        bool used = false;
                        for (uint32_t bit = 16; bit < dsize * 8; bit++) if (bm[bit >> 3] & (1u << (bit & 7))) { used = true; break; }
                        result = !used;
                    }
                    kfree(bm);
                }
            }
        }
    }
    kfree(rec);
    return result;
}

static void ntfs_get_label(blkdev_t *d, uint32_t lba, uint32_t part_sectors, const uint8_t *bs, char *out, int cap) {
    out[0] = 0;
    uint32_t spc = bs[0x0D];
    if (spc == 0 || (spc & (spc - 1)) || spc > 128) return;
    uint32_t csz = spc * 512, rec_size = 0;
    if (!ntfs_rec_size(bs, csz, &rec_size) || rec_size > 4096) return;
    uint64_t total = rd64(bs + 0x28);
    if (total > part_sectors) total = part_sectors;
    uint64_t nclus = total / spc, mft = rd64(bs + 0x30);
    if (!nclus || mft == 0 || mft >= nclus) return;
    uint8_t *rec = kzalloc(4096);
    if (!rec) return;
    if (ntfs_read_record(d, lba, part_sectors, mft, spc, rec_size, 3, rec) && !memcmp(rec, "FILE", 4)) {
        ntfs_fixup(rec, rec_size);
        uint32_t ao = ntfs_find_attr(rec, rec_size, 0x60);
        if (ao && rec[ao + 8] == 0) {
            uint32_t vlen = rd32(rec + ao + 0x10), voff = rd16(rec + ao + 0x14), alen = rd32(rec + ao + 4);
            if (voff + vlen <= alen && ao + voff + vlen <= rec_size) {
                int n = 0;
                for (uint32_t i = 0; i + 1 < vlen && n < cap - 1; i += 2) {
                    uint16_t w = rd16(rec + ao + voff + i);
                    if (!w) break;
                    out[n++] = (w >= 32 && w < 127) ? (char)w : '?';
                }
                out[n] = 0;
            }
        }
    }
    kfree(rec);
}

/* ---------------- extending ---------------- */
static void plan_fail(part_extend_plan_t *pl, const char *msg) {
    pl->mode = PART_EXT_NONE;
    strlcpy(pl->reason, msg, sizeof pl->reason);
}

void part_extend_plan(blkdev_t *d, int slot, part_extend_plan_t *pl) {
    memset(pl, 0, sizeof *pl);
    if (!d || d->dead || d->optical || !d->sectors) { plan_fail(pl, "The disk is not available."); return; }
    part_t parts[4];
    if (!mbr_read(d, parts)) { plan_fail(pl, "The disk does not have a valid MBR partition table."); return; }
    if (slot < 0 || slot > 3 || !parts[slot].type || !parts[slot].sectors) { plan_fail(pl, "The selected partition no longer exists. Refresh and try again."); return; }
    part_t p = parts[slot];
    if (part_is_extended(p.type)) { plan_fail(pl, "Extended partitions cannot be extended by Disk Management."); return; }
    if (p.type == 0xEE) { plan_fail(pl, "GPT disks are read-only in Disk Management."); return; }
    if (part_is_system_disk(d) || part_is_system_part(d, slot)) {
        plan_fail(pl, "This disk holds the running system (C:). The system disk and its partitions cannot be extended.");
        return;
    }
    if (d->removable && part_has_mounted_removable()) {
        plan_fail(pl, "A volume on a removable disk is currently mounted (it has a drive letter). Eject it first. No data was changed.");
        return;
    }
    if ((uint64_t)p.lba + p.sectors > d->sectors) { plan_fail(pl, "The partition extends past the end of the disk; the partition table is damaged."); return; }
    uint32_t avail = part_gap_after(parts, d->sectors, p.lba, p.sectors);
    if (!avail) {
        plan_fail(pl, "There is no unallocated space directly after this partition (or another partition overlaps it). Only a partition followed immediately by unallocated space can be extended.");
        return;
    }
    uint32_t max_gap_add = part_align_down(avail);
    if (max_gap_add < PART_ALIGN) { plan_fail(pl, "There is less than 1 MB of unallocated space after this partition; it is too small to extend into."); return; }
    pl->gap_lba = p.lba + p.sectors; pl->gap_sectors = avail;
    uint8_t boot[512];
    if (!blk_read(d, p.lba, 1, boot)) { plan_fail(pl, "The partition's boot sector could not be read."); return; }
    bool sig = boot[510] == 0x55 && boot[511] == 0xAA;
    if (!memcmp(boot + 3, "NTFS    ", 8)) {
        uint32_t bps = rd16(boot + 0x0B), spc = boot[0x0D];
        uint64_t total = rd64(boot + 0x28);
        pl->fs = FS_NTFS;
        if (!sig || bps != 512 || spc == 0 || (spc & (spc - 1)) || spc > 128 || total == 0 || total > p.sectors) {
            plan_fail(pl, "The NTFS boot sector is damaged or inconsistent with the partition. Run Check Volume first. No data was changed.");
            return;
        }
        if (ntfs_is_empty(d, p.lba, p.sectors, boot)) {
            pl->mode = PART_EXT_EMPTY_REFORMAT; pl->max_add_sectors = max_gap_add; pl->max_mb = max_gap_add / PART_ALIGN;
            strlcpy(pl->note, "The NTFS volume is empty. It will be formatted again as NTFS at the new size (the volume label is kept).", sizeof pl->note);
            return;
        }
        plan_fail(pl, "NTFS volumes cannot be extended in place by this version of Disk Management, and this volume is not empty. Move the data off the volume and format it at the larger size, or create a new partition in the unallocated space. No data was changed.");
        return;
    }
    bool fat32_marker = !memcmp(boot + 82, "FAT32   ", 8) || (sig && rd16(boot + 11) == 512 && rd16(boot + 22) == 0 && rd32(boot + 36) > 0 && rd32(boot + 44) >= 2);
    if (fat32_marker) {
        fat32_bpb_t b; pl->fs = FS_FAT32;
        if (!sig || !fat_parse_bpb(boot, &b)) {
            plan_fail(pl, "The FAT32 boot sector is damaged or uses geometry this OS cannot extend. Run Check Volume first. No data was changed.");
            return;
        }
        if (b.total > p.sectors) {
            plan_fail(pl, "The FAT32 boot sector claims more sectors than the partition. Run Check Volume first. No data was changed.");
            return;
        }
        uint64_t meta = (uint64_t)b.reserved + (uint64_t)b.nfats * b.fatsz;
        uint64_t cap = (uint64_t)b.fatsz * 128 - 2;
        uint64_t max_bpb_total = meta + cap * b.spc;
        uint32_t inplace_max = 0;
        if (max_bpb_total > p.sectors) {
            uint64_t room = (max_bpb_total - p.sectors) & ~(uint64_t)(PART_ALIGN - 1);
            inplace_max = (uint32_t)MIN(room, (uint64_t)max_gap_add);
        }
        if (inplace_max >= PART_ALIGN) {
            uint64_t oldn = MIN((uint64_t)(b.total - meta) / b.spc, cap);
            uint64_t newn = MIN((((uint64_t)p.sectors + inplace_max) - meta) / b.spc, cap);
            if (newn > oldn) {
                pl->mode = PART_EXT_FAT32_INPLACE; pl->max_add_sectors = inplace_max; pl->max_mb = inplace_max / PART_ALIGN;
                if (inplace_max < max_gap_add)
                    strlcpy(pl->note, "The FAT32 file system will be grown in place without moving files. The existing FAT tables limit how much can be added; format the volume to use the rest of the free space.", sizeof pl->note);
                else
                    strlcpy(pl->note, "The FAT32 file system will be grown in place. The boot sector, backup boot sector, FSInfo and FAT entries are updated; existing files are not moved.", sizeof pl->note);
                return;
            }
        }
        if (fat32_is_empty(d, p.lba, p.sectors, &b)) {
            pl->mode = PART_EXT_EMPTY_REFORMAT; pl->max_add_sectors = max_gap_add; pl->max_mb = max_gap_add / PART_ALIGN;
            strlcpy(pl->note, "The FAT32 volume is empty and its FAT tables cannot grow in place. It will be formatted again as FAT32 at the new size (the volume label and serial number are kept).", sizeof pl->note);
            return;
        }
        plan_fail(pl, "FAT32 cannot be grown in place because its FAT tables are full or leave no room, and the volume is not empty. No data was changed. Move the files off the volume and format it at a larger size, or create a new partition in the unallocated space.");
        return;
    }
    bool fat12_16 = !memcmp(boot + 54, "FAT16   ", 8) || !memcmp(boot + 54, "FAT12   ", 8) || !memcmp(boot + 82, "FAT16   ", 8) ||
                    !memcmp(boot + 82, "FAT12   ", 8) || (sig && rd16(boot + 22) != 0 && rd32(boot + 36) == 0);
    if (fat12_16) { plan_fail(pl, "FAT12/FAT16 volumes cannot be extended by Disk Management. No data was changed."); return; }
    if (!memcmp(boot + 3, "EXFAT   ", 8)) { plan_fail(pl, "exFAT volumes cannot be extended by Disk Management. No data was changed."); return; }
    if (sig) { plan_fail(pl, "The partition contains an unrecognized file system or boot sector. Extending it could damage it, so no data was changed."); return; }
    if (!(p.type == 0x07 || p.type == 0x0C || p.type == 0x0B || p.type == 0x0E || p.type == 0x06 || p.type == 0x04 || p.type == 0x01)) {
        pl->mode = PART_EXT_NONE;
        snprintf(pl->reason, sizeof pl->reason, "Partition type %s (0x%02X) is not supported for safe expansion. No data was changed.", part_type_name(p.type), p.type);
        return;
    }
    pl->mode = PART_EXT_RAW; pl->max_add_sectors = max_gap_add; pl->max_mb = max_gap_add / PART_ALIGN;
    strlcpy(pl->note, "No file system was recognized on this partition (raw/unformatted). Only the partition table entry will be enlarged; no formatting is done and existing raw contents are left untouched.", sizeof pl->note);
}

static bool fat32_zero_entries(blkdev_t *d, uint32_t fat_lba, uint32_t fatsz, uint32_t first_entry, uint32_t end_entry) {
    uint64_t b0 = (uint64_t)first_entry * 4, b1 = (uint64_t)end_entry * 4;
    if (b0 >= b1) return true;
    uint64_t s0 = b0 / 512, s1 = (b1 + 511) / 512;
    if (s1 > fatsz) return false;
    uint8_t sec[512];
    for (uint64_t s = s0; s < s1; s++) {
        uint64_t base = s * 512;
        if (!blk_read(d, fat_lba + (uint32_t)s, 1, sec)) return false;
        uint64_t lo = b0 > base ? b0 - base : 0;
        uint64_t hi = b1 < base + 512 ? b1 - base : 512;
        if (lo < hi) {
            memset(sec + lo, 0, (size_t)(hi - lo));
            if (!blk_write(d, fat_lba + (uint32_t)s, 1, sec)) return false;
        }
    }
    return true;
}
static bool fat32_count_free(blkdev_t *d, uint32_t fat_lba, uint32_t fatsz, uint32_t nclus, uint32_t *out) {
    uint64_t maxc = (uint64_t)nclus + 2;
    if (maxc > (uint64_t)fatsz * 128) maxc = (uint64_t)fatsz * 128;
    uint8_t *buf = kmalloc(65536);
    if (!buf) return false;
    uint32_t count = 0, sec = 0;
    while (sec < fatsz && (uint64_t)sec * 128 < maxc) {
        uint32_t chunk = MIN(128u, fatsz - sec);
        if (!blk_read(d, fat_lba + sec, chunk, buf)) { kfree(buf); return false; }
        uint32_t first = sec * 128, last = first + chunk * 128;
        if (last > maxc) last = (uint32_t)maxc;
        if (first < 2) first = 2;
        for (uint32_t c = first; c < last; c++) if ((rd32(buf + (c - sec * 128) * 4) & 0x0FFFFFFFu) == 0) count++;
        sec += chunk;
    }
    kfree(buf);
    *out = count;
    return true;
}
static bool fat32_write_fsinfo(blkdev_t *d, uint32_t vol_lba, uint32_t rel, uint32_t reserved, uint32_t free_count, uint32_t hint) {
    if (rel == 0 || rel >= reserved) return true;              /* the volume has no FSInfo sector */
    uint8_t fs[512];
    bool valid = blk_read(d, vol_lba + rel, 1, fs) && rd32(fs) == 0x41615252u && rd32(fs + 484) == 0x61417272u && rd32(fs + 508) == 0xAA550000u;
    if (!valid) {
        memset(fs, 0, sizeof fs);
        wr32(fs, 0x41615252u); wr32(fs + 484, 0x61417272u); wr32(fs + 508, 0xAA550000u);
    }
    wr32(fs + 488, free_count);
    wr32(fs + 492, hint);
    return blk_write(d, vol_lba + rel, 1, fs);
}

static bool fat32_extend_inplace(blkdev_t *d, part_t parts[4], int slot, uint32_t add, progress_fn cb, char *err, int errcap) {
    part_t orig = parts[slot];
    uint32_t old_secs = orig.sectors, new_secs = orig.sectors + add;
    uint8_t boot[512], old_bak[512], old_fs0[512], old_fs7[512];
    bool have_bak = false, have_fs0 = false, have_fs7 = false;
    if (!blk_read(d, orig.lba, 1, boot)) return part_fail(err, errcap, "The FAT32 boot sector could not be read.");
    fat32_bpb_t b;
    if (!fat_parse_bpb(boot, &b)) return part_fail(err, errcap, "The FAT32 boot sector is damaged; no data was changed.");
    if (b.total > old_secs) return part_fail(err, errcap, "The FAT32 boot sector claims more sectors than the partition; no data was changed.");
    uint64_t meta = (uint64_t)b.reserved + (uint64_t)b.nfats * b.fatsz;
    uint64_t cap = (uint64_t)b.fatsz * 128 - 2;
    if ((uint64_t)new_secs > meta + cap * b.spc) return part_fail(err, errcap, "The FAT tables cannot describe the requested size; no data was changed.");
    if ((uint64_t)new_secs <= meta) return part_fail(err, errcap, "The requested size is too small for the FAT32 file system.");
    uint64_t oldn = MIN((uint64_t)(b.total - meta) / b.spc, cap);
    uint64_t newn = MIN(((uint64_t)new_secs - meta) / b.spc, cap);
    if (newn <= oldn) return part_fail(err, errcap, "No additional clusters fit in the existing FAT tables at this size.");
    have_bak = b.reserved > 6 && blk_read(d, orig.lba + 6, 1, old_bak);
    uint32_t fsi = b.fsinfo ? b.fsinfo : 1;
    have_fs0 = fsi < b.reserved && blk_read(d, orig.lba + fsi, 1, old_fs0);
    have_fs7 = b.reserved > 7 && blk_read(d, orig.lba + 7, 1, old_fs7);
    /* 1. Grow the MBR entry first: if anything later fails, the old FS is still valid
     *    when mounted with the old (smaller, now-restored) partition size. */
    if (cb) cb(5, "Updating the partition table");
    parts[slot].sectors = new_secs;
    if (!mbr_write(d, parts, NULL)) { parts[slot] = orig; return part_fail(err, errcap, "The partition table could not be updated."); }
    part_t chk[4];
    bool ok = mbr_read(d, chk) && chk[slot].lba == orig.lba && chk[slot].sectors == new_secs && chk[slot].type == orig.type;
    bool fs_touched = false;
    if (ok) {
        /* 2. The data area does not move: make the new FAT entries free in every FAT copy. */
        if (cb) cb(15, "Extending the file allocation tables");
        for (uint32_t f = 0; f < b.nfats && ok; f++)
            ok = fat32_zero_entries(d, orig.lba + b.reserved + f * b.fatsz, b.fatsz, (uint32_t)(oldn + 2), (uint32_t)(newn + 2));
        fs_touched = true;
        uint32_t free_count = 0;
        if (ok) { if (cb) cb(35, "Counting free clusters"); ok = fat32_count_free(d, orig.lba + b.reserved, b.fatsz, (uint32_t)newn, &free_count); }
        uint32_t hint = oldn + 2 < newn + 2 ? (uint32_t)(oldn + 2) : 2;
        if (ok) { if (cb) cb(55, "Updating FSInfo"); ok = fat32_write_fsinfo(d, orig.lba, fsi, b.reserved, free_count, hint) && fat32_write_fsinfo(d, orig.lba, 7, b.reserved, free_count, hint); }
        uint8_t nb[512];
        memcpy(nb, boot, 512); wr32(nb + 32, new_secs);
        if (ok) { if (cb) cb(70, "Updating the backup boot sector"); ok = blk_write(d, orig.lba + 6, 1, nb); }
        if (ok) { if (cb) cb(85, "Updating the boot sector"); ok = blk_write(d, orig.lba, 1, nb); }
    }
    if (ok) {
        if (cb) cb(95, "Verifying the extended volume");
        uint8_t vb[512];
        ok = blk_read(d, orig.lba, 1, vb) && rd32(vb + 32) == new_secs;
        if (ok) {
            vol_t *v = vol_mount(d, orig.lba, new_secs);
            if (!v) ok = false;
            else {
                if (vol_kind(v) != FS_FAT32 || vol_total_bytes(v) < (uint64_t)newn * b.spc * 512ull) ok = false;
                vol_unmount(v);
            }
        }
    }
    if (!ok) {
        /* best-effort rollback: original boot sectors, FSInfo and partition size */
        if (fs_touched) {
            blk_write(d, orig.lba, 1, boot);
            if (have_bak) blk_write(d, orig.lba + 6, 1, old_bak);
            if (have_fs0) blk_write(d, orig.lba + fsi, 1, old_fs0);
            if (have_fs7) blk_write(d, orig.lba + 7, 1, old_fs7);
        }
        parts[slot] = orig;
        mbr_write(d, parts, NULL);
        blk_flush(d);
        return part_fail(err, errcap, "The FAT32 volume could not be extended safely; the original partition size was restored. Run Check Volume.");
    }
    blk_flush(d);
    if (cb) cb(100, "Complete");
    klog("part: extended FAT32 partition %d on disk %d by %u MB in place (%u new clusters)", slot + 1, d->index, add / 2048, (unsigned)(newn - oldn));
    return true;
}

static bool extend_reformat_empty(blkdev_t *d, part_t parts[4], int slot, uint32_t add, int fs, progress_fn cb, char *err, int errcap, part_t out_parts[4]) {
    part_t old[4];
    memcpy(old, parts, sizeof old);
    part_t p = parts[slot];
    uint32_t new_secs = p.sectors + add;
    uint8_t boot[512];
    if (!blk_read(d, p.lba, 1, boot)) return part_fail(err, errcap, "The boot sector could not be read; no data was changed.");
    char label[36];
    label[0] = 0;
    uint32_t serial = rand_next() | 1;
    if (fs == FS_FAT32) {
        fat32_bpb_t b;
        if (!fat_parse_bpb(boot, &b) || b.total > p.sectors || !fat32_is_empty(d, p.lba, p.sectors, &b))
            return part_fail(err, errcap, "The FAT32 volume changed or now contains data; it was not reformatted.");
        strlcpy(label, b.label, sizeof label);
        if (b.serial) serial = b.serial;
        uint32_t maxsec = 0;
        if (!part_fat32_size_ok(new_secs, &maxsec)) {
            if (err && errcap) snprintf(err, errcap, "The larger size (%u MB) is too large for FAT32 (max %u MB). No data was changed.", new_secs / 2048, maxsec / 2048);
            return false;
        }
    } else if (fs == FS_NTFS) {
        if (memcmp(boot + 3, "NTFS    ", 8) || boot[510] != 0x55 || boot[511] != 0xAA) return part_fail(err, errcap, "The NTFS boot sector changed; no data was changed.");
        uint64_t total = rd64(boot + 0x28);
        if (!total || total > p.sectors || !ntfs_is_empty(d, p.lba, p.sectors, boot))
            return part_fail(err, errcap, "The NTFS volume changed or now contains data; it was not reformatted.");
        ntfs_get_label(d, p.lba, p.sectors, boot, label, sizeof label);
        uint32_t sl = rd32(boot + 0x48);
        if (sl) serial = sl;
        if (new_secs < PART_MIN_SECTORS) return part_fail(err, errcap, "The new size is too small for NTFS.");
    } else return part_fail(err, errcap, "Unsupported file system for reformat.");
    /* grow the partition table entry first */
    parts[slot].sectors = new_secs;
    parts[slot].type = vol_part_type(fs);
    if (!mbr_write(d, parts, NULL)) return part_fail(err, errcap, "The partition table could not be updated.");
    part_t chk[4];
    if (!mbr_read(d, chk) || chk[slot].lba != p.lba || chk[slot].sectors != new_secs) {
        mbr_write(d, old, NULL); blk_flush(d);
        return part_fail(err, errcap, "The new partition size could not be verified; the old table was restored.");
    }
    char ferr[160] = {0};
    if (cb) cb(1, "Formatting the empty volume at its new size");
    if (!vol_format(fs, d, p.lba, new_secs, label, false, serial, cb, ferr, sizeof ferr)) {
        mbr_write(d, old, NULL); blk_flush(d);
        if (err && errcap) snprintf(err, errcap, "Formatting failed: %s The partition size was restored.", ferr[0] ? ferr : "unknown error");
        return false;
    }
    blk_flush(d);
    vol_t *v = vol_mount(d, p.lba, new_secs);
    if (!v) {
        if (err && errcap) strlcpy(err, "The volume was formatted at the new size, but a test mount failed. Run Check Volume.", errcap);
        return false;
    }
    bool kind_ok = vol_kind(v) == fs;
    vol_unmount(v);
    if (!kind_ok) {
        if (err && errcap) strlcpy(err, "The formatted volume has an unexpected file system type. Run Check Volume.", errcap);
        return false;
    }
    if (cb) cb(100, "Complete");
    if (out_parts) memcpy(out_parts, parts, sizeof(part_t) * 4);
    klog("part: extended partition %d on disk %d by %u MB (empty %s volume formatted again)", slot + 1, d->index, add / 2048, fs == FS_NTFS ? "NTFS" : "FAT32");
    return true;
}

bool part_extend(blkdev_t *d, int slot, uint32_t add_mb, progress_fn cb, char *err, int errcap, part_t out_parts[4]) {
    if (err && errcap > 0) err[0] = 0;
    if (!d || d->dead) return part_fail(err, errcap, "The disk is not available.");
    part_extend_plan_t pl;
    part_extend_plan(d, slot, &pl);
    if (pl.mode == PART_EXT_NONE) return part_fail(err, errcap, pl.reason[0] ? pl.reason : "This partition cannot be extended safely.");
    if (add_mb < 1) return part_fail(err, errcap, "Enter at least 1 MB to add.");
    if (add_mb > pl.max_mb) {
        if (err && errcap) snprintf(err, errcap, "You can add at most %u MB to this partition.", pl.max_mb);
        return false;
    }
    part_t parts[4], old[4];
    if (!mbr_read(d, parts)) return part_fail(err, errcap, "The MBR partition table could not be read.");
    memcpy(old, parts, sizeof old);
    part_t p = parts[slot];
    uint64_t add64 = (uint64_t)add_mb * PART_ALIGN;
    if (add64 > 0xFFFFFFFFu || (uint64_t)p.lba + p.sectors + add64 > d->sectors) return part_fail(err, errcap, "The new size is too large for this partition table.");
    uint32_t add = (uint32_t)add64;
    if (pl.mode == PART_EXT_RAW) {
        parts[slot].sectors = p.sectors + add;
        if (!mbr_write(d, parts, NULL)) return part_fail(err, errcap, "The partition table could not be updated.");
        part_t chk[4];
        if (!mbr_read(d, chk) || chk[slot].lba != p.lba || chk[slot].sectors != parts[slot].sectors) {
            mbr_write(d, old, NULL); blk_flush(d);
            return part_fail(err, errcap, "The new partition size could not be verified; the old table was restored.");
        }
        blk_flush(d);
        if (cb) cb(100, "Complete");
        if (out_parts) memcpy(out_parts, parts, sizeof parts);
        klog("part: extended raw partition %d on disk %d by %u MB (MBR entry only)", slot + 1, d->index, add_mb);
        return true;
    }
    if (pl.mode == PART_EXT_FAT32_INPLACE) {
        bool ok = fat32_extend_inplace(d, parts, slot, add, cb, err, errcap);
        if (ok && out_parts) memcpy(out_parts, parts, sizeof parts);
        return ok;
    }
    if (pl.mode == PART_EXT_EMPTY_REFORMAT) return extend_reformat_empty(d, parts, slot, add, pl.fs, cb, err, errcap, out_parts);
    return part_fail(err, errcap, "This partition cannot be extended safely.");
}
