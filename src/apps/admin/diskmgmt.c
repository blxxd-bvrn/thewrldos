/* Disk Management (diskmgmt.msc): the volumes (drive letters) and, below, every disk with
 * its partitions and the unallocated gaps between them.  On MBR disks it can create
 * partitions in unallocated space, delete partitions, format volumes as FAT32 or NTFS
 * and extend a partition into the unallocated space directly after it (FAT32 is grown
 * in place when the existing FAT tables have room).  "Check" validates one partition
 * and "Check All" validates every partition table and file system, read-only.  GPT
 * disks are shown, checked and listed read-only; extended partitions and their logical
 * drives are shown and checked read-only.  The running system disk/partition is
 * protected from destructive operations.  All table writes go through mbr_write(),
 * which preserves the boot code and signature. */
#include "admin.h"
#include "part.h"

int adm_volumes(adm_volume_t *out, int max) {
    int n = 0;
    for (char l = 'A'; l <= 'Z' && n < max; l++) {
        int kind = vfs_drive_kind(l);
        if (!kind) continue;
        vnode_t *root = vfs_root(l);
        if (!root) continue;
        adm_volume_t *v = &out[n++];
        memset(v, 0, sizeof *v);
        v->letter = l;
        strlcpy(v->label, vfs_drive_label(l), sizeof v->label);
        strlcpy(v->layout, "Simple", sizeof v->layout);
        strlcpy(v->type, "Basic", sizeof v->type);
        uint64_t used = adm_tree_bytes(root);
        if (l == 'C' && system_volume) {
            strlcpy(v->fs, vol_fs_name(system_volume), sizeof v->fs);
            if (vol_label(system_volume)[0]) strlcpy(v->label, vol_label(system_volume), sizeof v->label);
            v->total = vol_total_bytes(system_volume); v->free = vol_free_bytes(system_volume);
            strlcpy(v->status, "Healthy (System, Boot, Primary Partition)", sizeof v->status);
            v->system = true;
        } else if (l == 'C') {
            strlcpy(v->fs, "RAM", sizeof v->fs);
            uint64_t freeheap = mm_total() > mm_used() ? mm_total() - mm_used() : 0;
            v->total = used + freeheap; v->free = freeheap;
            strlcpy(v->status, "Healthy (Live session, in memory)", sizeof v->status);
            v->system = true;
        } else if (kind == 2) {
            strlcpy(v->fs, "FAT", sizeof v->fs); v->total = used; v->free = 0;
            strlcpy(v->status, "Healthy (Read-only disk image)", sizeof v->status);
            strlcpy(v->type, "Disk image", sizeof v->type);
        } else if (kind == 3) {
            strlcpy(v->fs, "CDFS", sizeof v->fs); v->total = used; v->free = 0;
            strlcpy(v->status, "Healthy (CD-ROM)", sizeof v->status);
            strlcpy(v->type, "Removable", sizeof v->type); v->removable = true;
        } else if (kind == 4) {
            strlcpy(v->fs, "FAT", sizeof v->fs); v->total = used; v->free = 0;
            strlcpy(v->status, "Healthy (Removable disk)", sizeof v->status);
            strlcpy(v->type, "Removable", sizeof v->type); v->removable = true;
        } else {
            strlcpy(v->fs, "FAT", sizeof v->fs); v->total = used; v->free = 0;
            strlcpy(v->status, "Healthy", sizeof v->status);
        }
    }
    return n;
}

#define DM_MAXSEG (PART_MAX_GPT * 2 + 4)
#define DM_CHK_CACHE 64

/* seg.part: >= 0 MBR slot; -1 unallocated; <= -2 GPT partition (-2 - index into gpt_parts) */
typedef struct { uint32_t lba, sectors; int part; } seg_t;
typedef struct {
    blkdev_t *d;
    bool mbr, gpt, gpt_ok;
    part_t parts[4];
    part_disk_info_t info;
} dk_t;

typedef struct {
    bool valid;
    blkdev_t *d;
    uint32_t lba, sectors;
    int level;
    char code[32];
    char when[24];
} dm_chk_t;

typedef struct {
    blkdev_t *dev;
    int slot;
    uint32_t lba, sectors;
    part_gap_t gap;
    uint32_t mb, max_mb, add_mb;
    int fs, mode;
    char label[40];
    char note[300];
} dm_pending_t;

typedef struct {
    adm_volume_t vols[26]; int nv, vsel, vscroll;
    dk_t disks[BLK_MAX]; int nd;
    int sdisk, sseg, gscroll;
    dm_chk_t cache[DM_CHK_CACHE]; int cache_next;
    dm_pending_t pend;
    char status[240];
} dm_t;

enum { DM_OPEN = 1, DM_PROPS, DM_EJECT, DM_REFRESH, DM_DEFRAG, DM_CLEAN, DM_NEW, DM_DELETE, DM_FORMAT, DM_EXTEND, DM_CHECK, DM_CHECKALL, DM_CHECKDISK };

static window_t *dm_win;
static dm_t *dm_prog_m;

static bool is_system_part(int disk_index, int part) {
    return system_volume && disk_index == system_disk_index && part == system_part_index;
}
static void dm_set_status(dm_t *m, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(m->status, sizeof m->status, fmt, ap);
    va_end(ap);
}
static bool dm_win_ok(window_t *w) { return w && w == dm_win && wm_alive(w) && w->data; }
static bool dm_dev_alive(blkdev_t *d) {
    if (!d || d->dead) return false;
    for (int i = 0; i < blk_count(); i++) if (blk_get(i) == d) return true;
    return false;
}
static bool dm_part_matches(blkdev_t *d, int slot, uint32_t lba, uint32_t sectors) {
    part_t p[4];
    if (!d || slot < 0 || slot > 3 || !mbr_read(d, p)) return false;
    return p[slot].type && p[slot].lba == lba && p[slot].sectors == sectors;
}
static dm_chk_t *dm_chk_find(dm_t *m, blkdev_t *d, uint32_t lba, uint32_t sectors) {
    for (int i = 0; i < DM_CHK_CACHE; i++) {
        dm_chk_t *c = &m->cache[i];
        if (c->valid && c->d == d && c->lba == lba && c->sectors == sectors) return c;
    }
    return NULL;
}
static void dm_chk_put(dm_t *m, blkdev_t *d, uint32_t lba, uint32_t sectors, const part_check_t *res) {
    dm_chk_t *c = dm_chk_find(m, d, lba, sectors);
    if (!c) { c = &m->cache[m->cache_next]; m->cache_next = (m->cache_next + 1) % DM_CHK_CACHE; }
    memset(c, 0, sizeof *c);
    c->valid = true; c->d = d; c->lba = lba; c->sectors = sectors; c->level = res->level;
    strlcpy(c->code, res->code, sizeof c->code);
    adm_now(c->when, sizeof c->when);
}
static void dm_chk_clear_disk(dm_t *m, blkdev_t *d) {
    for (int i = 0; i < DM_CHK_CACHE; i++) if (m->cache[i].valid && m->cache[i].d == d) m->cache[i].valid = false;
}
static int seg_gpt_idx(int part) { return part <= -2 ? -2 - part : -1; }
static int dm_segments(dk_t *k, seg_t *out);

static void dm_refresh(dm_t *m) {
    m->nv = adm_volumes(m->vols, 26);
    if (m->vsel >= m->nv) m->vsel = m->nv - 1;
    m->nd = 0;
    for (int i = 0; i < blk_count() && m->nd < BLK_MAX; i++) {
        blkdev_t *d = blk_get(i);
        if (!d || d->dead) continue;
        dk_t *k = &m->disks[m->nd++];
        memset(k, 0, sizeof *k);
        k->d = d;
        if (d->optical || !d->sectors) continue;
        part_probe_disk(d, &k->info);
        k->gpt = k->info.style == PART_STYLE_GPT;
        k->gpt_ok = k->gpt && k->info.gpt_entries_ok;
        if (!k->gpt) k->mbr = mbr_read(d, k->parts) == 1;
    }
    if (m->sdisk >= m->nd) { m->sdisk = m->nd - 1; m->sseg = -1; }
    if (m->sdisk >= 0 && m->sseg >= 0) {
        dk_t *k = &m->disks[m->sdisk];
        if (k->d->optical || !k->d->sectors || (k->gpt && !k->gpt_ok)) m->sseg = -1;
        else { seg_t segs[DM_MAXSEG]; int ns = dm_segments(k, segs); if (m->sseg >= ns) m->sseg = -1; }
    }
}

/* the disk's partitions and the gaps between them, in order */
static int dm_segments(dk_t *k, seg_t *out) {
    int n = 0;
    uint32_t total = k->d->sectors;
    if (k->gpt) {
        if (!k->gpt_ok || !total) { out[0].lba = 0; out[0].sectors = total; out[0].part = -1; return 1; }
        int order[PART_MAX_GPT], np = k->info.gpt_nparts;
        for (int i = 0; i < np; i++) order[i] = i;
        for (int a = 1; a < np; a++)
            for (int b = a; b > 0 && k->info.gpt_parts[order[b]].first_lba < k->info.gpt_parts[order[b - 1]].first_lba; b--) { int t = order[b]; order[b] = order[b - 1]; order[b - 1] = t; }
        uint64_t lo = k->info.gpt_first_usable, hi = k->info.gpt_last_usable + 1;
        if (lo < 1) lo = 1;
        if (hi > total) hi = total;
        if (hi <= lo) { lo = 0; hi = total; }
        uint64_t at = lo;
        for (int i = 0; i < np; i++) {
            int idx = order[i];
            part_gpt_part_t *g = &k->info.gpt_parts[idx];
            if (g->first_lba > g->last_lba || g->first_lba >= total) continue;
            uint64_t s = g->first_lba, en = g->last_lba + 1;
            if (en > total) en = total;
            if (s > at && s - at >= PART_ALIGN && n < DM_MAXSEG - 2) { out[n].lba = (uint32_t)at; out[n].sectors = (uint32_t)(s - at); out[n++].part = -1; }
            if (en > at && n < DM_MAXSEG - 1) { uint64_t a = s > at ? s : at; out[n].lba = (uint32_t)a; out[n].sectors = (uint32_t)(en - a); out[n++].part = -2 - idx; }
            if (en > at) at = en;
        }
        if (hi > at && hi - at >= PART_ALIGN && n < DM_MAXSEG) { out[n].lba = (uint32_t)at; out[n].sectors = (uint32_t)(hi - at); out[n++].part = -1; }
        if (!n) { out[0].lba = 0; out[0].sectors = total; out[0].part = -1; n = 1; }
        return n;
    }
    if (!k->mbr) { out[0].lba = 0; out[0].sectors = total; out[0].part = -1; return 1; }
    int order[4], no = 0;
    for (int p = 0; p < 4; p++) if (k->parts[p].type && k->parts[p].sectors) order[no++] = p;
    for (int a = 1; a < no; a++) for (int b = a; b > 0 && k->parts[order[b]].lba < k->parts[order[b - 1]].lba; b--) { int t = order[b]; order[b] = order[b - 1]; order[b - 1] = t; }
    uint32_t at = 2048 < total ? 2048 : 1;
    for (int i = 0; i < no; i++) {
        part_t *p = &k->parts[order[i]];
        if (p->lba > at && p->lba - at >= 2048 && n < DM_MAXSEG - 2) { out[n].lba = at; out[n].sectors = p->lba - at; out[n++].part = -1; }
        if (n < DM_MAXSEG - 1) { out[n].lba = p->lba; out[n].sectors = p->sectors; out[n++].part = order[i]; }
        if (p->lba + p->sectors > at) at = p->lba + p->sectors;
    }
    if (total > at && total - at >= 2048 && n < DM_MAXSEG) { out[n].lba = at; out[n].sectors = total - at; out[n++].part = -1; }
    if (!n) { out[0].lba = 0; out[0].sectors = total; out[0].part = -1; n = 1; }
    return n;
}

static bool dm_selected_seg(dm_t *m, dk_t **out_k, seg_t *out_seg) {
    if (m->sdisk < 0 || m->sdisk >= m->nd || m->sseg < 0) return false;
    dk_t *k = &m->disks[m->sdisk];
    if (k->d->optical || !k->d->sectors || (k->gpt && !k->gpt_ok)) return false;
    seg_t segs[DM_MAXSEG];
    int ns = dm_segments(k, segs);
    if (m->sseg >= ns) return false;
    if (out_k) *out_k = k;
    if (out_seg) *out_seg = segs[m->sseg];
    return true;
}

/* where "New Volume" would put a partition: the selected unallocated segment when it is
 * usable, otherwise the first gap of at least 64 MB on the selected disk */
static bool dm_new_target(dm_t *m, int disk_i, int sseg_i, part_gap_t *out_gap) {
    if (disk_i < 0 || disk_i >= m->nd) return false;
    dk_t *k = &m->disks[disk_i];
    if (k->d->optical || !k->d->sectors) return false;
    if (k->d->removable && part_has_mounted_removable()) return false;
    if (k->gpt || k->info.style == PART_STYLE_GPT) return false;
    if (k->info.style == PART_STYLE_NONE && !k->info.blank) return false;
    if (k->info.style != PART_STYLE_MBR && k->info.style != PART_STYLE_NONE) return false;
    if (!(k->mbr || (k->info.style == PART_STYLE_NONE && k->info.blank))) return false;
    part_t parts[4];
    memset(parts, 0, sizeof parts);
    if (k->mbr) memcpy(parts, k->parts, sizeof parts);
    if (part_free_slot(parts) < 0) return false;
    if (sseg_i >= 0) {
        seg_t segs[DM_MAXSEG];
        int ns = dm_segments(k, segs);
        if (sseg_i < ns) {
            seg_t *s = &segs[sseg_i];
            if (s->part == -1) {
                if (s->lba >= PART_ALIGN && !(s->lba & (PART_ALIGN - 1)) && s->sectors >= PART_MIN_SECTORS) {
                    out_gap->lba = s->lba; out_gap->sectors = s->sectors;
                    return true;
                }
                if (s->lba != 0) return false;      /* selected unallocated gap is too small */
            }
        }
    }
    part_gap_list_t gl;
    part_gaps(parts, k->d->sectors, &gl);
    for (int i = 0; i < gl.n; i++) if (gl.gap[i].sectors >= PART_MIN_SECTORS) { *out_gap = gl.gap[i]; return true; }
    return false;
}
static const char *dm_new_reason(dm_t *m) {
    if (m->sdisk < 0 || m->sdisk >= m->nd) return "Select a disk (and, if you want, an unallocated space) first.";
    dk_t *k = &m->disks[m->sdisk];
    if (!k->d->sectors || k->d->optical) return "This drive has no writable disk.";
    if (k->d->removable && part_has_mounted_removable()) return "A volume on a removable disk is currently mounted (it has a drive letter). Eject it first.";
    if (k->gpt || k->info.style == PART_STYLE_GPT) return "This disk uses a GUID Partition Table (GPT). GPT disks are read-only in Disk Management.";
    if (k->info.style == PART_STYLE_NONE && !k->info.blank) return "The disk has no valid MBR, and sector 0 is not blank, so Disk Management will not overwrite it.";
    if (k->mbr && part_free_slot(k->parts) < 0) return "The disk already has four primary partitions, which is the MBR limit. Delete one first (extended/logical partitions are not supported by Disk Management).";
    return "There is no unallocated space of at least 64 MB on this disk. Select an unallocated space or a disk with free space.";
}
static bool dm_can_delete_sel(dk_t *k, seg_t seg) {
    if (!k || !k->mbr || k->gpt || seg.part < 0 || seg.part > 3) return false;
    part_t p = k->parts[seg.part];
    if (!p.type || !p.sectors || part_is_extended(p.type) || p.type == 0xEE) return false;
    if (k->d->removable && part_has_mounted_removable()) return false;
    if (part_is_system_disk(k->d) || part_is_system_part(k->d, seg.part)) return false;
    return true;
}
static bool dm_can_format_sel(dk_t *k, seg_t seg) {
    if (!k || !k->mbr || k->gpt || seg.part < 0 || seg.part > 3) return false;
    part_t p = k->parts[seg.part];
    if (!p.type || !p.sectors || part_is_extended(p.type) || p.type == 0xEE) return false;
    if (k->d->removable && part_has_mounted_removable()) return false;
    if (part_is_system_disk(k->d) || part_is_system_part(k->d, seg.part)) return false;
    return true;
}
static bool dm_can_extend_sel(dk_t *k, seg_t seg) {
    if (!k || !k->mbr || k->gpt || seg.part < 0 || seg.part > 3) return false;
    part_t p = k->parts[seg.part];
    if (!p.type || !p.sectors || part_is_extended(p.type) || p.type == 0xEE) return false;
    if (k->d->removable && part_has_mounted_removable()) return false;
    if (part_is_system_disk(k->d) || part_is_system_part(k->d, seg.part)) return false;
    if ((uint64_t)p.lba + p.sectors > k->d->sectors) return false;
    return part_gap_after(k->parts, k->d->sectors, p.lba, p.sectors) >= PART_ALIGN;
}
static bool dm_can_check_sel(dk_t *k, seg_t seg) {
    if (!k || seg.part == -1) return false;
    if (seg.part <= -2) return k->gpt && k->gpt_ok;
    return k->mbr && seg.part >= 0 && seg.part < 4;
}

/* ---------------- progress text (format/extend run synchronously) ---------------- */
static void dm_progress(int pct, const char *what) {
    if (!dm_prog_m) return;
    char b[160];
    snprintf(b, sizeof b, "%s... %d%%", what && what[0] ? what : "Working", pct);
    dm_set_status(dm_prog_m, "%s", b);
}
static void dm_begin_progress(window_t *w, const char *what) {
    dm_t *m = w->data;
    dm_prog_m = m;
    dm_set_status(m, "%s", what);
}
static void dm_end_progress(void) { dm_prog_m = NULL; }

/* ---------------- volumes table ---------------- */
static void vol_cell(void *ctx, int row, int col, char *buf, int cap) {
    dm_t *m = ctx; adm_volume_t *v = &m->vols[row];
    switch (col) {
    case 0: snprintf(buf, cap, "%s (%c:)", v->label[0] ? v->label : "Local Disk", v->letter); break;
    case 1: strlcpy(buf, v->layout, cap); break;
    case 2: strlcpy(buf, v->type, cap); break;
    case 3: strlcpy(buf, v->fs, cap); break;
    case 4: strlcpy(buf, v->status, cap); break;
    case 5: adm_size(v->total, buf, cap); break;
    case 6: adm_size(v->free, buf, cap); break;
    default: if (v->total) snprintf(buf, cap, "%u %%", (unsigned)(v->free * 100 / v->total)); else strlcpy(buf, "0 %", cap);
    }
}
static int vol_icon(void *ctx, int row) { dm_t *m = ctx; adm_volume_t *v = &m->vols[row]; return v->removable ? (v->fs[0] == 'C' ? ICON_DRIVE_CD : ICON_DRIVE_USB) : !strcmp(v->type, "Disk image") ? ICON_DRIVE_DMG : ICON_VOLUME; }

/* ---------------- properties ---------------- */
static void dm_props(dm_t *m) {
    if (m->sdisk < 0 || m->sdisk >= m->nd) return;
    dk_t *k = &m->disks[m->sdisk];
    char desc[160], b[900], sz[32];
    blk_describe(k->d, desc, sizeof desc);
    adm_size(k->d->total_sectors * 512ull, sz, sizeof sz);
    int o = snprintf(b, sizeof b, "Disk %d\n%s\n\nBus: %s    Driver: %s\nCapacity: %s (%llu sectors)\nPartition style: %s",
                     k->d->index, desc, k->d->kind ? k->d->kind : "?", k->d->driver ? k->d->driver : "?", sz, (unsigned long long)k->d->total_sectors,
                     k->d->optical ? "CD/DVD" : k->gpt ? (k->gpt_ok ? "GUID Partition Table (GPT, read-only)" : "GUID Partition Table (damaged, read-only)") :
                     k->mbr ? "Master Boot Record (MBR)" : (k->info.blank ? "Not initialized (blank disk)" : "Not recognized"));
    (void)o;
    seg_t segs[DM_MAXSEG]; int ns = dm_segments(k, segs);
    if (m->sseg >= 0 && m->sseg < ns && !k->d->optical) {
        seg_t *s = &segs[m->sseg];
        adm_size((uint64_t)s->sectors * 512, sz, sizeof sz);
        dm_chk_t *chk = s->part != -1 ? dm_chk_find(m, k->d, s->lba, s->sectors) : NULL;
        char tail[520];
        tail[0] = 0;
        if (s->part >= 0) {
            part_t *p = &k->parts[s->part];
            snprintf(tail, sizeof tail, "\n\nPartition %d%s\nType: %s (0x%02X)%s\nStarts at sector %u, %u sectors (%s)",
                     s->part + 1, is_system_part(k->d->index, s->part) ? " (C:, the system partition)" : "", part_type_name(p->type), p->type,
                     p->boot ? ", active" : "", s->lba, s->sectors, sz);
        } else if (s->part <= -2) {
            int gi = seg_gpt_idx(s->part);
            part_gpt_part_t *g = gi >= 0 && gi < k->info.gpt_nparts ? &k->info.gpt_parts[gi] : NULL;
            if (g) snprintf(tail, sizeof tail, "\n\nGPT Partition %d%s%s%s\nType: %s\nStarts at sector %llu, ends at sector %llu, %u sectors (%s)\n\nThe disk uses a GUID Partition Table; it is shown read-only.",
                            gi + 1, g->name[0] ? " \"" : "", g->name[0] ? g->name : "", g->name[0] ? "\"" : "", g->type_name,
                            (unsigned long long)g->first_lba, (unsigned long long)g->last_lba, s->sectors, sz);
        } else snprintf(tail, sizeof tail, "\n\nUnallocated space\nStarts at sector %u, %u sectors (%s)%s", s->lba, s->sectors, sz,
                        k->gpt ? "\n(GPT disks are read-only in Disk Management.)" : "");
        strlcat(b, tail, sizeof b);
        if (chk) {
            snprintf(tail, sizeof tail, "\n\nLast check (%s): %s", chk->when, chk->code);
            strlcat(b, tail, sizeof b);
        }
    }
    msgbox("Disk Properties", b, MBI_INFO, MBX_OK, NULL, NULL);
}

/* ---------------- check reports (scrollable) ---------------- */
typedef struct {
    char *buf;
    int len, cap;
    char *lines[180];
    int nlines, scroll, vis;
    bool truncated;
    char title[64];
    window_t *win;
} dm_report_t;

static void rep_addline(dm_report_t *r, const char *s, int n) {
    if (r->nlines >= (int)ARRAY_LEN(r->lines) || r->len + n + 2 >= r->cap) { r->truncated = true; return; }
    char *p = r->buf + r->len;
    if (n > 0) memcpy(p, s, n);
    p[n] = 0;
    r->lines[r->nlines++] = p;
    r->len += n + 1;
}
static void rep_text(dm_report_t *r, const char *s) {
    if (!s || !*s) return;
    for (;;) {
        const char *nl = strchr(s, '\n');
        int n = nl ? (int)(nl - s) : (int)strlen(s);
        if (n == 0) rep_addline(r, "", 0);
        else {
            int off = 0;
            while (off < n) {
                int take = n - off;
                if (take > 96) {
                    take = 96;
                    int sp = take;
                    while (sp > 40 && s[off + sp] != ' ') sp--;
                    if (sp > 40) take = sp;
                }
                rep_addline(r, s + off, take);
                off += take;
                if (off < n && s[off] == ' ') off++;
            }
        }
        if (!nl) break;
        s = nl + 1;
        if (!*s) break;
    }
}
static void rep_fmt(dm_report_t *r, const char *fmt, ...) {
    char tmp[520];
    va_list ap; va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    rep_text(r, tmp);
}
static void rep_indented(dm_report_t *r, const char *text, const char *indent) {
    const char *s = text;
    while (s && *s) {
        const char *nl = strchr(s, '\n');
        int n = nl ? (int)(nl - s) : (int)strlen(s);
        char line[430];
        int k = 0;
        while (indent[k] && k < (int)sizeof line - 1) { line[k] = indent[k]; k++; }
        int m = MIN(n, (int)sizeof line - 1 - k);
        if (m > 0) memcpy(line + k, s, m);
        line[k + m] = 0;
        rep_text(r, line);
        if (!nl) break;
        s = nl + 1;
    }
}
static void rep_key(window_t *w, key_event_t *e) {
    dm_report_t *r = w->data;
    if (!e->pressed) return;
    if (e->key == KEY_ESC) { wm_destroy(w); return; }
    int page = MAX(1, r->vis - 1);
    if (e->key == KEY_PGUP) r->scroll -= page;
    else if (e->key == KEY_PGDN) r->scroll += page;
    else if (e->key == KEY_HOME) r->scroll = 0;
    else if (e->key == KEY_END) r->scroll = r->nlines;
    r->scroll = CLAMP(r->scroll, 0, MAX(0, r->nlines - r->vis));
    w->dirty = true;
}
static void rep_paint(window_t *w) {
    dm_report_t *r = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    draw_icon(c, ICON_CHECK, 20, 12, 10);
    draw_text(c, FONT_UI_BOLD, 40, 14, r->title, T.text);
    rect_t box = R(10, 38, c->w - 20, c->h - 38 - 44);
    draw_sunken_box(c, box, T.window_bg);
    int lh = 16;
    int vis = MAX(1, (box.h - 10) / lh);
    r->vis = vis;
    int maxs = MAX(0, r->nlines - vis);
    if (ui_hover(w, box) && w->ui.wheel) r->scroll = CLAMP(r->scroll + w->ui.wheel, 0, maxs);
    r->scroll = CLAMP(r->scroll, 0, maxs);
    rect_t old = canvas_push_clip(c, R(box.x + 2, box.y + 2, box.w - 4, box.h - 4));
    for (int i = 0; i < vis && r->scroll + i < r->nlines; i++) {
        const char *ln = r->lines[r->scroll + i];
        uint32_t col = T.text;
        if (ln[0] == '=') col = T.gray_text;
        else if (ln[0] == 'D' && ln[1] == 'i' && ln[2] == 's' && ln[3] == 'k') col = T.text;
        draw_text(c, FONT_UI, box.x + 8, box.y + 6 + i * lh, ln, col);
    }
    c->clip = old;
    if (maxs > 0) draw_scrollbar(c, R(box.x + box.w - 17, box.y + 2, 15, box.h - 4), MAX(r->nlines, 1), vis, r->scroll, true);
    if (ui_button(w, R(c->w - 96, c->h - 34, 84, 24), "Close")) wm_destroy(w);
}
static void rep_destroy(window_t *w) { dm_report_t *r = w->data; if (r) { kfree(r->buf); kfree(r); } }

static void dm_run_check(window_t *w, dm_t *m, int only_disk) {
    dm_report_t *r = kzalloc(sizeof *r);
    if (!r) return;
    r->cap = 20000; r->buf = kmalloc(r->cap);
    if (!r->buf) { kfree(r); msgbox("Check", "Not enough memory for the check report.", MBI_ERROR, MBX_OK, NULL, NULL); return; }
    strlcpy(r->title, only_disk >= 0 ? "Check Disk Results" : "Check All Results", sizeof r->title);
    char when[24]; adm_now(when, sizeof when);
    rep_fmt(r, "Disk check - %s (read-only: no disk data was modified)", when);
    rep_fmt(r, "========================================================================");
    int n_ok = 0, n_warn = 0, n_bad = 0, n_info = 0, ndone = 0;
    for (int i = 0; i < m->nd; i++) {
        if (only_disk >= 0 && i != only_disk) continue;
        dk_t *k = &m->disks[i]; blkdev_t *d = k->d;
        if (d->optical || !d->sectors) { rep_fmt(r, "Disk %d (%s): CD/DVD drive or no medium - not checked.", d->index, d->kind ? d->kind : "?"); continue; }
        ndone++;
        part_check_t *tres = kzalloc(sizeof *tres);
        if (!tres) continue;
        part_check_table(d, tres);
        if (tres->level == PART_BAD) n_bad++; else if (tres->level == PART_WARN) n_warn++;
        uint64_t mb = (d->total_sectors ? d->total_sectors : d->sectors) / 2048;
        const char *style = k->gpt ? "GPT" : k->info.style == PART_STYLE_MBR ? "MBR" : "no partition table";
        rep_fmt(r, "");
        rep_fmt(r, "Disk %d (%s, %llu MB, %s): %s", d->index, d->model[0] ? d->model : (d->kind ? d->kind : "disk"), (unsigned long long)mb, style, tres->code);
        if (tres->detail[0]) rep_indented(r, tres->detail, "    ");
        if (k->mbr && !k->gpt) {
            part_t parts[4];
            if (mbr_read(d, parts)) for (int s = 0; s < 4; s++) if (parts[s].type && parts[s].sectors) {
                part_check_t *pr = kzalloc(sizeof *pr);
                if (!pr) continue;
                part_check_mbr_part(d, s, pr);
                dm_chk_put(m, d, parts[s].lba, parts[s].sectors, pr);
                char sz[32]; adm_size((uint64_t)parts[s].sectors * 512, sz, sizeof sz);
                rep_fmt(r, "  Partition %d%s [%s, type %s 0x%02X, sectors %u..%llu]: %s", s + 1, is_system_part(d->index, s) ? " (system)" : "", sz,
                        part_type_name(parts[s].type), parts[s].type, parts[s].lba, (unsigned long long)((uint64_t)parts[s].lba + parts[s].sectors - 1), pr->code);
                if (pr->detail[0]) rep_indented(r, pr->detail, "      ");
                if (pr->level == PART_BAD) n_bad++; else if (pr->level == PART_WARN) n_warn++; else if (pr->level == PART_OK) n_ok++; else n_info++;
                kfree(pr);
            }
        } else if (k->gpt) {
            for (int g = 0; g < k->info.gpt_nparts; g++) {
                part_gpt_part_t *gp = &k->info.gpt_parts[g];
                uint64_t len = gp->last_lba >= gp->first_lba ? gp->last_lba - gp->first_lba + 1 : 0;
                part_check_t *pr = kzalloc(sizeof *pr);
                if (!pr) continue;
                part_check_gpt_part(d, g, pr);
                if (len && len <= 0xFFFFFFFFu && gp->first_lba <= 0xFFFFFFFFu) dm_chk_put(m, d, (uint32_t)gp->first_lba, (uint32_t)len, pr);
                char sz[32]; adm_size(len * 512, sz, sizeof sz);
                rep_fmt(r, "  GPT Partition %d \"%s\" (%s) [%s, sectors %llu..%llu]: %s", g + 1, gp->name[0] ? gp->name : "GPT partition", gp->type_name, sz,
                        (unsigned long long)gp->first_lba, (unsigned long long)gp->last_lba, pr->code);
                if (pr->detail[0]) rep_indented(r, pr->detail, "      ");
                if (pr->level == PART_BAD) n_bad++; else if (pr->level == PART_WARN) n_warn++; else if (pr->level == PART_OK) n_ok++; else n_info++;
                kfree(pr);
            }
            if (k->info.gpt_truncated) rep_fmt(r, "  (more GPT partitions exist than this report lists)");
        }
        kfree(tres);
    }
    rep_fmt(r, "");
    if (!ndone) rep_fmt(r, "No hard disks with media were found.");
    rep_fmt(r, "Summary: %d healthy, %d checked with warnings, %d with problems, %d not checked / unformatted.", n_ok, n_warn, n_bad, n_info);
    if (r->truncated) rep_fmt(r, "(The report was too long and was truncated.)");
    dm_set_status(m, "%s: %d healthy, %d with warnings, %d with problems.", only_disk >= 0 ? "Disk check finished" : "Check All finished", n_ok, n_warn, n_bad);
    window_t *rw = wm_create(r->title, -1, -1, MIN(760, SCREEN_W - 60), MIN(480, SCREEN_H - 90), WF_DIALOG | WF_NO_MAX | WF_NO_MIN);
    rw->data = r; rw->paint = rep_paint; rw->key = rep_key; rw->destroy = rep_destroy; rw->icon = ICON_CHECK;
    if (dm_win && wm_alive(dm_win)) { rw->owner = dm_win; rw->flags |= WF_MODAL; }
    r->win = rw;
    wm_center(rw);
    w->dirty = true;
}

static void dm_check_selected(window_t *w, dm_t *m) {
    dk_t *k; seg_t seg;
    if (!dm_selected_seg(m, &k, &seg) || !dm_can_check_sel(k, seg)) {
        msgbox("Check Volume", "Select a partition in the disk map below, then click Check.", MBI_INFO, MBX_OK, NULL, NULL);
        return;
    }
    part_check_t *res = kzalloc(sizeof *res);
    if (!res) { msgbox("Check Volume", "Not enough memory.", MBI_ERROR, MBX_OK, NULL, NULL); return; }
    char desc[260], sz[32];
    adm_size((uint64_t)seg.sectors * 512, sz, sizeof sz);
    if (seg.part >= 0) {
        part_check_mbr_part(k->d, seg.part, res);
        snprintf(desc, sizeof desc, "Disk %d, Partition %d (%s, starts at sector %u)\nType: %s (0x%02X)%s", k->d->index, seg.part + 1, sz, seg.lba,
                 part_type_name(k->parts[seg.part].type), k->parts[seg.part].type, is_system_part(k->d->index, seg.part) ? ", system partition (C:)" : "");
    } else {
        int gi = seg_gpt_idx(seg.part);
        part_gpt_part_t *g = gi >= 0 && gi < k->info.gpt_nparts ? &k->info.gpt_parts[gi] : NULL;
        part_check_gpt_part(k->d, gi, res);
        snprintf(desc, sizeof desc, "Disk %d, GPT Partition %d \"%s\" (%s)\nType: %s, starts at sector %llu", k->d->index, gi + 1,
                 g && g->name[0] ? g->name : "GPT partition", sz, g ? g->type_name : "GPT partition", g ? (unsigned long long)g->first_lba : 0ull);
    }
    dm_chk_put(m, k->d, seg.lba, seg.sectors, res);
    char when[24]; adm_now(when, sizeof when);
    char *body = kmalloc(1500);
    if (body) {
        snprintf(body, 1500, "%s\n\nResult: %s\n\n%s\n\nChecked: %s (read-only; no disk data was modified)", desc, res->code, res->detail[0] ? res->detail : "(no further details)", when);
        int icon = res->level == PART_BAD ? MBI_ERROR : res->level == PART_WARN ? MBI_WARNING : MBI_INFO;
        msgbox("Check Volume", body, icon, MBX_OK, NULL, NULL);
        kfree(body);
    }
    char st[220]; snprintf(st, sizeof st, "Checked Disk %d, %s %d: %s", k->d->index, seg.part >= 0 ? "Partition" : "GPT Partition", seg.part >= 0 ? seg.part + 1 : seg_gpt_idx(seg.part) + 1, res->code);
    dm_set_status(m, "%s", st);
    kfree(res);
    w->dirty = true;
}

/* ---------------- New Volume ---------------- */
static void dm_newvol_ask_size(window_t *w);
static void dm_newvol_ask_fs(window_t *w);
static void dm_newvol_ask_label(window_t *w);
static void dm_newvol_confirm(window_t *w);

static void dm_newvol_reask_size(void *ctx, int r) { window_t *w = ctx; if (r == IDOK && dm_win_ok(w)) dm_newvol_ask_size(w); }
static void dm_newvol_reask_fs(void *ctx, int r) { window_t *w = ctx; if (r == IDOK && dm_win_ok(w)) dm_newvol_ask_fs(w); }

static void dm_newvol_size_cb(void *ctx, const char *text) {
    window_t *w = ctx; if (!dm_win_ok(w)) return;
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) return;
    long v = strtol(text, NULL, 10);
    if (v < (long)PART_MIN_MB || v > (long)m->pend.max_mb) {
        char msg[160];
        snprintf(msg, sizeof msg, "Enter a whole number of megabytes between %u and %u.", PART_MIN_MB, m->pend.max_mb);
        msgbox("New Volume", msg, MBI_WARNING, MBX_OK, dm_newvol_reask_size, w);
        return;
    }
    m->pend.mb = (uint32_t)v;
    dm_newvol_ask_fs(w);
}
static void dm_newvol_fs_cb(void *ctx, int r) {
    window_t *w = ctx; if (!dm_win_ok(w)) return;
    dm_t *m = w->data;
    if (r != IDYES && r != IDNO) return;
    if (!dm_dev_alive(m->pend.dev)) return;
    int fs = r == IDYES ? FS_NTFS : FS_FAT32;
    uint64_t secs = (uint64_t)m->pend.mb * PART_ALIGN;
    if (fs == FS_FAT32 && secs <= 0xFFFFFFFFu && !part_fat32_size_ok((uint32_t)secs, NULL)) {
        msgbox("New Volume", "FAT32 cannot format a volume of this size (it supports at most about 128 GB). Choose NTFS, or choose No and enter a smaller size.", MBI_WARNING, MBX_OK, dm_newvol_reask_fs, w);
        return;
    }
    m->pend.fs = fs;
    dm_newvol_ask_label(w);
}
static void dm_newvol_label_cb(void *ctx, const char *text) {
    window_t *w = ctx; if (!dm_win_ok(w)) return;
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) return;
    int n = 0; int maxlen = m->pend.fs == FS_FAT32 ? 11 : 32;
    if (text) {
        while (*text == ' ') text++;
        for (; *text && n < maxlen; text++) { unsigned char c = (unsigned char)*text; if (c < 0x20 || c == 0x7F) continue; m->pend.label[n++] = (char)c; }
        while (n > 0 && m->pend.label[n - 1] == ' ') n--;
    }
    m->pend.label[n] = 0;
    dm_newvol_confirm(w);
}
static void dm_select_part(dm_t *m, blkdev_t *dev, int slot) {
    for (int i = 0; i < m->nd; i++) if (m->disks[i].d == dev) {
        seg_t segs[DM_MAXSEG]; int ns = dm_segments(&m->disks[i], segs);
        for (int s = 0; s < ns; s++) if (segs[s].part == slot) { m->sdisk = i; m->sseg = s; return; }
        m->sdisk = i; m->sseg = -1; return;
    }
}
static void dm_newvol_confirm_cb(void *ctx, int r) {
    window_t *w = ctx; if (r != IDYES || !dm_win_ok(w)) return;
    dm_t *m = w->data;
    blkdev_t *dev = m->pend.dev;
    if (!dm_dev_alive(dev)) { msgbox("New Volume", "The disk is no longer available. No changes were made.", MBI_ERROR, MBX_OK, NULL, NULL); dm_refresh(m); w->dirty = true; return; }
    char err[240] = {0};
    part_t parts[4]; int slot = -1;
    dm_begin_progress(w, "Creating the new volume...");
    bool ok = part_create(dev, m->pend.gap, m->pend.mb, m->pend.fs, m->pend.label, dm_progress, err, sizeof err, parts, &slot);
    dm_end_progress();
    dm_chk_clear_disk(m, dev);
    dm_refresh(m);
    if (!ok) {
        dm_set_status(m, "New volume failed: %s", err[0] ? err : "the volume could not be created");
        msgbox("New Volume", err[0] ? err : "The new volume could not be created.", MBI_ERROR, MBX_OK, NULL, NULL);
    } else {
        dm_select_part(m, dev, slot);
        dm_set_status(m, "New volume created: Disk %d, Partition %d, %u MB, %s, label \"%s\".", dev->index, slot + 1, m->pend.mb,
                      m->pend.fs == FS_NTFS ? "NTFS" : "FAT32", m->pend.label[0] ? m->pend.label : "(none)");
    }
    w->dirty = true;
}
static void dm_do_new(window_t *w, dm_t *m) {
    part_gap_t gap;
    int sseg_i = m->sseg;
    if (!dm_new_target(m, m->sdisk, sseg_i, &gap)) {
        msgbox("New Volume", dm_new_reason(m), MBI_INFO, MBX_OK, NULL, NULL);
        return;
    }
    memset(&m->pend, 0, sizeof m->pend);
    m->pend.dev = m->disks[m->sdisk].d;
    m->pend.gap = gap;
    m->pend.max_mb = gap.sectors / PART_ALIGN;
    dm_newvol_ask_size(w);
}

/* ---------------- Delete Partition ---------------- */
static void dm_delete_confirm_cb(void *ctx, int r) {
    window_t *w = ctx; if (r != IDYES || !dm_win_ok(w)) return;
    dm_t *m = w->data;
    blkdev_t *dev = m->pend.dev; int slot = m->pend.slot;
    if (!dm_dev_alive(dev) || !dm_part_matches(dev, slot, m->pend.lba, m->pend.sectors)) {
        msgbox("Delete Partition", "The partition table changed or the disk is no longer available. No changes were made. Refresh and try again.", MBI_ERROR, MBX_OK, NULL, NULL);
        dm_refresh(m); w->dirty = true; return;
    }
    char err[220] = {0};
    dm_begin_progress(w, "Deleting the partition...");
    bool ok = part_delete(dev, slot, NULL, err, sizeof err);
    dm_end_progress();
    dm_chk_clear_disk(m, dev);
    dm_refresh(m);
    if (!ok) {
        dm_set_status(m, "Delete failed: %s", err[0] ? err : "the partition could not be deleted");
        msgbox("Delete Partition", err[0] ? err : "The partition could not be deleted.", MBI_ERROR, MBX_OK, NULL, NULL);
    } else {
        m->sseg = -1;
        dm_set_status(m, "Partition %d on Disk %d was deleted. The space is now unallocated.", slot + 1, dev->index);
    }
    w->dirty = true;
}
static void dm_do_delete(window_t *w, dm_t *m) {
    dk_t *k; seg_t seg;
    if (!dm_selected_seg(m, &k, &seg)) return;
    if (seg.part <= -2) { msgbox("Delete Partition", "This is a GPT disk. GPT disks are read-only in Disk Management; partitions on them cannot be deleted here.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    if (seg.part < 0) { msgbox("Delete Partition", "Select an existing partition (not unallocated space) to delete.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    part_t p = k->parts[seg.part];
    if (part_is_extended(p.type)) { msgbox("Delete Partition", "Extended partitions contain logical drives and cannot be deleted by Disk Management.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    if (k->d->removable && part_has_mounted_removable()) { msgbox("Delete Partition", "A volume on a removable disk is currently mounted (it has a drive letter). Eject it first. No changes were made.", MBI_WARNING, MBX_OK, NULL, NULL); return; }
    if (part_is_system_disk(k->d)) {
        char b[260]; snprintf(b, sizeof b, "Disk %d holds the running system (C:). Partitions on the system disk cannot be deleted from Disk Management.", k->d->index);
        msgbox("Delete Partition", b, MBI_WARNING, MBX_OK, NULL, NULL); return;
    }
    if (part_is_system_part(k->d, seg.part)) { msgbox("Delete Partition", "The running system partition (C:) cannot be deleted.", MBI_WARNING, MBX_OK, NULL, NULL); return; }
    memset(&m->pend, 0, sizeof m->pend);
    m->pend.dev = k->d; m->pend.slot = seg.part; m->pend.lba = p.lba; m->pend.sectors = p.sectors;
    char b[520], sz[32];
    adm_size((uint64_t)p.sectors * 512, sz, sizeof sz);
    snprintf(b, sizeof b, "Delete Partition %d on Disk %d?\n\nSize: %s (%u sectors starting at sector %u)\nType: %s (0x%02X)%s\n\nAll data on this partition will be permanently lost. The space becomes unallocated.",
             seg.part + 1, k->d->index, sz, p.sectors, p.lba, part_type_name(p.type), p.type, p.boot ? ", active" : "");
    msgbox("Delete Partition", b, MBI_WARNING, MBX_YESNO, dm_delete_confirm_cb, w);
}

/* ---------------- Format ---------------- */
static void dm_format_ask_fs(window_t *w);
static void dm_format_ask_label(window_t *w);
static void dm_format_reask_fs(void *ctx, int r) { window_t *w = ctx; if (r == IDOK && dm_win_ok(w)) dm_format_ask_fs(w); }
static void dm_format_fs_cb(void *ctx, int r) {
    window_t *w = ctx; if (!dm_win_ok(w)) return;
    dm_t *m = w->data;
    if (r != IDYES && r != IDNO) return;
    if (!dm_dev_alive(m->pend.dev)) return;
    int fs = r == IDYES ? FS_NTFS : FS_FAT32;
    if (fs == FS_FAT32) {
        uint32_t maxsec = 0;
        if (!part_fat32_size_ok(m->pend.sectors, &maxsec)) {
            char msg[220];
            snprintf(msg, sizeof msg, "FAT32 cannot format this partition (%u MB). FAT32 volumes range from 32 MB to about 128 GB (max %u MB here). Choose NTFS.", m->pend.sectors / 2048, maxsec / 2048);
            msgbox("Format Partition", msg, MBI_WARNING, MBX_OK, dm_format_reask_fs, w);
            return;
        }
    } else if (m->pend.sectors < PART_MIN_SECTORS) {
        msgbox("Format Partition", "NTFS needs a partition of at least 64 MB. Choose FAT32.", MBI_WARNING, MBX_OK, dm_format_reask_fs, w);
        return;
    }
    m->pend.fs = fs;
    dm_format_ask_label(w);
}
static void dm_format_confirm_cb(void *ctx, int r) {
    window_t *w = ctx; if (r != IDYES || !dm_win_ok(w)) return;
    dm_t *m = w->data;
    blkdev_t *dev = m->pend.dev; int slot = m->pend.slot;
    if (!dm_dev_alive(dev) || !dm_part_matches(dev, slot, m->pend.lba, m->pend.sectors)) {
        msgbox("Format Partition", "The partition table changed or the disk is no longer available. No changes were made. Refresh and try again.", MBI_ERROR, MBX_OK, NULL, NULL);
        dm_refresh(m); w->dirty = true; return;
    }
    char err[240] = {0};
    dm_begin_progress(w, "Formatting the volume...");
    bool ok = part_format(dev, slot, m->pend.fs, m->pend.label, false, dm_progress, err, sizeof err, NULL);
    dm_end_progress();
    dm_chk_clear_disk(m, dev);
    dm_refresh(m);
    dm_select_part(m, dev, slot);
    if (!ok) {
        dm_set_status(m, "Format failed: %s", err[0] ? err : "the volume could not be formatted");
        msgbox("Format Partition", err[0] ? err : "The partition could not be formatted.", MBI_ERROR, MBX_OK, NULL, NULL);
    } else {
        dm_set_status(m, "Partition %d on Disk %d was formatted as %s (label \"%s\").", slot + 1, dev->index, m->pend.fs == FS_NTFS ? "NTFS" : "FAT32",
                      m->pend.label[0] ? m->pend.label : "(none)");
    }
    w->dirty = true;
}
static void dm_format_label_cb(void *ctx, const char *text) {
    window_t *w = ctx; if (!dm_win_ok(w)) return;
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) return;
    int n = 0, maxlen = m->pend.fs == FS_FAT32 ? 11 : 32;
    if (text) {
        while (*text == ' ') text++;
        for (; *text && n < maxlen; text++) { unsigned char c = (unsigned char)*text; if (c < 0x20 || c == 0x7F) continue; m->pend.label[n++] = (char)c; }
        while (n > 0 && m->pend.label[n - 1] == ' ') n--;
    }
    m->pend.label[n] = 0;
    char b[480];
    snprintf(b, sizeof b, "Format Partition %d on Disk %d as %s?\n\nVolume label: \"%s\"\n\nALL data on this partition will be permanently erased. This cannot be undone.",
             m->pend.slot + 1, m->pend.dev->index, m->pend.fs == FS_NTFS ? "NTFS" : "FAT32", m->pend.label[0] ? m->pend.label : "(none)");
    msgbox("Format Partition", b, MBI_WARNING, MBX_YESNO, dm_format_confirm_cb, w);
}
static void dm_do_format(window_t *w, dm_t *m) {
    dk_t *k; seg_t seg;
    if (!dm_selected_seg(m, &k, &seg)) return;
    if (seg.part <= -2) { msgbox("Format Partition", "This is a GPT disk. GPT disks are read-only in Disk Management; partitions on them cannot be formatted here.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    if (seg.part < 0) { msgbox("Format Partition", "Select an existing partition (not unallocated space) to format.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    part_t p = k->parts[seg.part];
    if (part_is_extended(p.type)) { msgbox("Format Partition", "Extended partitions cannot be formatted directly; logical drives are not supported by Disk Management.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    if (k->d->removable && part_has_mounted_removable()) { msgbox("Format Partition", "A volume on a removable disk is currently mounted (it has a drive letter). Eject it first. No changes were made.", MBI_WARNING, MBX_OK, NULL, NULL); return; }
    if (part_is_system_part(k->d, seg.part)) { msgbox("Format Partition", "The running system partition (C:) cannot be formatted while it is in use.", MBI_WARNING, MBX_OK, NULL, NULL); return; }
    if (part_is_system_disk(k->d)) {
        char b[260]; snprintf(b, sizeof b, "Disk %d holds the running system (C:). Partitions on the system disk cannot be formatted while it is running.", k->d->index);
        msgbox("Format Partition", b, MBI_WARNING, MBX_OK, NULL, NULL); return;
    }
    memset(&m->pend, 0, sizeof m->pend);
    m->pend.dev = k->d; m->pend.slot = seg.part; m->pend.lba = p.lba; m->pend.sectors = p.sectors;
    dm_format_ask_fs(w);
}

/* ---------------- Extend Volume ---------------- */
static void dm_extend_ask_amount(window_t *w);
static void dm_extend_confirm(window_t *w);
static void dm_extend_reask(void *ctx, int r) { window_t *w = ctx; if (r == IDOK && dm_win_ok(w)) dm_extend_ask_amount(w); }
static void dm_extend_confirm_cb(void *ctx, int r) {
    window_t *w = ctx; if (r != IDYES || !dm_win_ok(w)) return;
    dm_t *m = w->data;
    blkdev_t *dev = m->pend.dev; int slot = m->pend.slot; uint32_t add = m->pend.add_mb; int mode = m->pend.mode, fs = m->pend.fs;
    if (!dm_dev_alive(dev) || !dm_part_matches(dev, slot, m->pend.lba, m->pend.sectors)) {
        msgbox("Extend Volume", "The partition table changed or the disk is no longer available. No changes were made. Refresh and try again.", MBI_ERROR, MBX_OK, NULL, NULL);
        dm_refresh(m); w->dirty = true; return;
    }
    char err[260] = {0};
    dm_begin_progress(w, "Extending the partition...");
    bool ok = part_extend(dev, slot, add, dm_progress, err, sizeof err, NULL);
    dm_end_progress();
    dm_chk_clear_disk(m, dev);
    dm_refresh(m);
    dm_select_part(m, dev, slot);
    if (!ok) {
        dm_set_status(m, "Extend failed: %s", err[0] ? err : "the partition could not be extended");
        msgbox("Extend Volume", err[0] ? err : "The partition could not be extended.", MBI_ERROR, MBX_OK, NULL, NULL);
    } else if (mode == PART_EXT_FAT32_INPLACE) {
        dm_set_status(m, "Partition %d on Disk %d extended by %u MB; the FAT32 file system was grown in place.", slot + 1, dev->index, add);
    } else if (mode == PART_EXT_RAW) {
        dm_set_status(m, "Partition %d on Disk %d extended by %u MB (raw partition: only the partition table entry was enlarged).", slot + 1, dev->index, add);
    } else {
        dm_set_status(m, "Partition %d on Disk %d extended by %u MB and formatted again as %s.", slot + 1, dev->index, add, fs == FS_NTFS ? "NTFS" : "FAT32");
    }
    w->dirty = true;
}
static void dm_extend_amount_cb(void *ctx, const char *text) {
    window_t *w = ctx; if (!dm_win_ok(w)) return;
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) return;
    long v = strtol(text, NULL, 10);
    if (v < 1 || v > (long)m->pend.max_mb) {
        char msg[160];
        snprintf(msg, sizeof msg, "Enter a whole number of megabytes between 1 and %u.", m->pend.max_mb);
        msgbox("Extend Volume", msg, MBI_WARNING, MBX_OK, dm_extend_reask, w);
        return;
    }
    m->pend.add_mb = (uint32_t)v;
    dm_extend_confirm(w);
}
static void dm_do_extend(window_t *w, dm_t *m) {
    dk_t *k; seg_t seg;
    if (!dm_selected_seg(m, &k, &seg)) return;
    if (seg.part <= -2) { msgbox("Extend Volume", "This is a GPT disk. GPT disks are read-only in Disk Management; partitions on them cannot be extended here.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    if (seg.part < 0) { msgbox("Extend Volume", "Select an existing partition to extend.", MBI_INFO, MBX_OK, NULL, NULL); return; }
    part_t p = k->parts[seg.part];
    part_extend_plan_t pl;
    part_extend_plan(k->d, seg.part, &pl);
    if (pl.mode == PART_EXT_NONE || pl.max_mb == 0) {
        msgbox("Extend Volume", pl.reason[0] ? pl.reason : "This partition cannot be extended safely. No data was changed.", MBI_WARNING, MBX_OK, NULL, NULL);
        return;
    }
    memset(&m->pend, 0, sizeof m->pend);
    m->pend.dev = k->d; m->pend.slot = seg.part; m->pend.lba = p.lba; m->pend.sectors = p.sectors;
    m->pend.max_mb = pl.max_mb; m->pend.fs = pl.fs; m->pend.mode = pl.mode;
    strlcpy(m->pend.note, pl.note, sizeof m->pend.note);
    dm_extend_ask_amount(w);
}

/* ---------------- dialog openers (after the callbacks they pass) ---------------- */
static void dm_newvol_ask_size(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) { msgbox("New Volume", "The disk is no longer available. No changes were made.", MBI_ERROR, MBX_OK, NULL, NULL); dm_refresh(m); w->dirty = true; return; }
    char init[16], prompt[128];
    snprintf(init, sizeof init, "%u", m->pend.max_mb);
    snprintf(prompt, sizeof prompt, "Size of the new partition in MB (%u - %u):", PART_MIN_MB, m->pend.max_mb);
    input_box("New Volume", prompt, init, dm_newvol_size_cb, w);
}
static void dm_newvol_ask_fs(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) { dm_refresh(m); w->dirty = true; return; }
    char b[512];
    snprintf(b, sizeof b, "Create a new %u MB primary partition on Disk %d (starting at sector %u)?\n\nChoose the file system for the new volume:\n\nYes = NTFS\nNo = FAT32\nCancel = do not create it",
             m->pend.mb, m->pend.dev->index, m->pend.gap.lba);
    msgbox("New Volume", b, MBI_QUESTION, MBX_YESNOCANCEL, dm_newvol_fs_cb, w);
}
static void dm_newvol_ask_label(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) { dm_refresh(m); w->dirty = true; return; }
    input_box("New Volume", m->pend.fs == FS_FAT32 ? "Volume label (up to 11 characters):" : "Volume label (up to 32 characters):", "New Volume", dm_newvol_label_cb, w);
}
static void dm_newvol_confirm(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) return;
    char b[640], sz[32];
    adm_size((uint64_t)m->pend.mb * 1024 * 1024, sz, sizeof sz);
    snprintf(b, sizeof b, "Create and format the new partition now?\n\nDisk %d, starting at sector %u\nSize: %s (%u MB)\nFile system: %s\nLabel: \"%s\"\n\nThis writes a new MBR partition entry and formats the partition. Any data currently in that unallocated space will be overwritten.",
             m->pend.dev->index, m->pend.gap.lba, sz, m->pend.mb, m->pend.fs == FS_NTFS ? "NTFS" : "FAT32", m->pend.label[0] ? m->pend.label : "(none)");
    msgbox("New Volume", b, MBI_WARNING, MBX_YESNO, dm_newvol_confirm_cb, w);
}
static void dm_format_ask_fs(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) { dm_refresh(m); w->dirty = true; return; }
    char b[560], sz[32];
    adm_size((uint64_t)m->pend.sectors * 512, sz, sizeof sz);
    snprintf(b, sizeof b, "Format Partition %d on Disk %d (%s)?\n\nFormatting erases ALL data on this partition.\n\nChoose the file system:\n\nYes = NTFS\nNo = FAT32\nCancel = do not format",
             m->pend.slot + 1, m->pend.dev->index, sz);
    msgbox("Format Partition", b, MBI_WARNING, MBX_YESNOCANCEL, dm_format_fs_cb, w);
}
static void dm_format_ask_label(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) { dm_refresh(m); w->dirty = true; return; }
    input_box("Format Partition", m->pend.fs == FS_FAT32 ? "Volume label (up to 11 characters):" : "Volume label (up to 32 characters):", "New Volume", dm_format_label_cb, w);
}
static void dm_extend_ask_amount(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) { dm_refresh(m); w->dirty = true; return; }
    char init[16], prompt[128];
    snprintf(init, sizeof init, "%u", m->pend.max_mb);
    snprintf(prompt, sizeof prompt, "Amount to add in MB (1 - %u):", m->pend.max_mb);
    input_box("Extend Volume", prompt, init, dm_extend_amount_cb, w);
}
static void dm_extend_confirm(window_t *w) {
    dm_t *m = w->data;
    if (!dm_dev_alive(m->pend.dev)) return;
    char b[760], cur[32], nw[32];
    adm_size((uint64_t)m->pend.sectors * 512, cur, sizeof cur);
    adm_size((uint64_t)(m->pend.sectors + (uint64_t)m->pend.add_mb * PART_ALIGN) * 512, nw, sizeof nw);
    snprintf(b, sizeof b, "Extend Partition %d on Disk %d?\n\nCurrent size: %s\nNew size: %s (+%u MB)\n\n%s\n\nDo you want to continue?",
             m->pend.slot + 1, m->pend.dev->index, cur, nw, m->pend.add_mb, m->pend.note[0] ? m->pend.note : "The partition will be enlarged.");
    msgbox("Extend Volume", b, m->pend.mode == PART_EXT_EMPTY_REFORMAT ? MBI_WARNING : MBI_QUESTION, MBX_YESNO, dm_extend_confirm_cb, w);
}

/* ---------------- actions and paint ---------------- */
static void dm_do(window_t *w, int id) {
    dm_t *m = w->data;
    if (id == DM_REFRESH) { dm_refresh(m); dm_set_status(m, "Refreshed."); }
    else if (id == DM_DEFRAG) defrag_open();
    else if (id == DM_CLEAN) cleanmgr_open();
    else if (id == DM_PROPS) dm_props(m);
    else if (id == DM_OPEN && m->vsel >= 0 && m->vsel < m->nv) { char r[4] = { m->vols[m->vsel].letter, ':', '\\', 0 }; explorer_open(r); }
    else if (id == DM_EJECT && m->sdisk >= 0 && m->sdisk < m->nd) {
        blkdev_t *d = m->disks[m->sdisk].d;
        if (d->removable && d->eject) { if (!d->eject(d)) msgbox("Disk Management", "The medium could not be ejected.", MBI_WARNING, MBX_OK, NULL, NULL); }
        dm_refresh(m);
    }
    else if (id == DM_NEW) dm_do_new(w, m);
    else if (id == DM_DELETE) dm_do_delete(w, m);
    else if (id == DM_FORMAT) dm_do_format(w, m);
    else if (id == DM_EXTEND) dm_do_extend(w, m);
    else if (id == DM_CHECK) dm_check_selected(w, m);
    else if (id == DM_CHECKALL) { dm_run_check(w, m, -1); return; }
    else if (id == DM_CHECKDISK) { if (m->sdisk >= 0 && m->sdisk < m->nd) dm_run_check(w, m, m->sdisk); return; }
    w->dirty = true;
}
static void dm_popup(void *ctx, int id) { window_t *w = ctx; if (wm_alive(w) && w == dm_win) dm_do(w, id); }

static void dm_paint(window_t *w) {
    dm_t *m = w->data; canvas_t *c = w->surf; ui_t *u = &w->ui;
    gfx_clear(c, T.face);
    /* toolbar, row 1: disk and volume tools (unchanged) */
    int bx = 6;
    if (ui_button(w, R(bx, 4, 80, 24), "Refresh")) dm_do(w, DM_REFRESH); bx += 86;
    if (ui_button_ex(w, R(bx, 4, 80, 24), "Open", m->vsel >= 0, false)) dm_do(w, DM_OPEN); bx += 86;
    if (ui_button_ex(w, R(bx, 4, 90, 24), "Properties", m->sdisk >= 0, false)) dm_do(w, DM_PROPS); bx += 96;
    bool ej = m->sdisk >= 0 && m->sdisk < m->nd && m->disks[m->sdisk].d->removable && m->disks[m->sdisk].d->eject;
    if (ui_button_ex(w, R(bx, 4, 70, 24), "Eject", ej, false)) dm_do(w, DM_EJECT); bx += 76;
    if (ui_button(w, R(bx, 4, 120, 24), "Defragment...")) dm_do(w, DM_DEFRAG); bx += 126;
    if (ui_button(w, R(bx, 4, 110, 24), "Disk Cleanup...")) dm_do(w, DM_CLEAN);
    /* toolbar, row 2: partition tools, enabled for the selected disk-map segment */
    dk_t *sk = NULL; seg_t sseg = { 0, 0, -1 };
    bool have_sel = dm_selected_seg(m, &sk, &sseg);
    part_gap_t ngap;
    bool can_new = dm_new_target(m, m->sdisk, m->sseg, &ngap);
    bool can_del = have_sel && dm_can_delete_sel(sk, sseg);
    bool can_fmt = have_sel && dm_can_format_sel(sk, sseg);
    bool can_ext = have_sel && dm_can_extend_sel(sk, sseg);
    bool can_chk = have_sel && dm_can_check_sel(sk, sseg);
    bx = 6;
    if (ui_button_ex(w, R(bx, 32, 94, 24), "New Volume", can_new, false)) dm_do(w, DM_NEW); bx += 100;
    if (ui_button_ex(w, R(bx, 32, 76, 24), "Format...", can_fmt, false)) dm_do(w, DM_FORMAT); bx += 82;
    if (ui_button_ex(w, R(bx, 32, 72, 24), "Delete", can_del, false)) dm_do(w, DM_DELETE); bx += 78;
    if (ui_button_ex(w, R(bx, 32, 80, 24), "Extend...", can_ext, false)) dm_do(w, DM_EXTEND); bx += 86;
    if (ui_button_ex(w, R(bx, 32, 62, 24), "Check", can_chk, false)) dm_do(w, DM_CHECK); bx += 68;
    if (ui_button(w, R(bx, 32, 82, 24), "Check All")) dm_do(w, DM_CHECKALL);
    static const adm_col_t cols[] = { { "Volume", 170 }, { "Layout", 60 }, { "Type", 80 }, { "File System", 80 }, { "Status", 230 }, { "Capacity", 80 }, { "Free Space", 80 }, { "% Free", 0 } };
    int th = MAX(92, (c->h - 100) * 36 / 100);
    int ev = adm_table(w, R(6, 62, c->w - 12, th), cols, 8, m->nv, vol_cell, vol_icon, m, &m->vsel, &m->vscroll);
    if (ev == ADM_ACTIVATE) dm_do(w, DM_OPEN);
    if (ev == ADM_CONTEXT && m->vsel >= 0) {
        static const menu_item_t mi[] = { { "Open", DM_OPEN, 0 }, { "-", 0, 0 }, { "Defragment...", DM_DEFRAG, 0 }, { "Disk Cleanup...", DM_CLEAN, 0 } };
        int x, y; adm_mouse_screen(w, &x, &y);
        popup_menu(x, y, mi, ARRAY_LEN(mi), dm_popup, w);
    }
    /* the disks */
    rect_t gr = R(6, 68 + th, c->w - 12, c->h - 68 - th - 46);
    if (gr.h < 60) gr.h = 60;
    draw_sunken_box(c, gr, T.window_bg);
    const int rowh = 76;
    int total_h = m->nd * rowh;
    if (ui_hover(w, gr) && u->wheel) m->gscroll = CLAMP(m->gscroll + u->wheel * 30, 0, MAX(0, total_h - gr.h + 4));
    m->gscroll = CLAMP(m->gscroll, 0, MAX(0, total_h - gr.h + 4));
    rect_t old = canvas_push_clip(c, R(gr.x + 2, gr.y + 2, gr.w - 4, gr.h - 4));
    for (int i = 0; i < m->nd; i++) {
        dk_t *k = &m->disks[i];
        int y = gr.y + 4 + i * rowh - m->gscroll;
        if (y > gr.y + gr.h || y + rowh < gr.y) continue;
        rect_t lb = R(gr.x + 4, y, 120, rowh - 8);
        fill_rect(c, lb.x, lb.y, lb.w, lb.h, T.face);
        draw_rect(c, lb.x, lb.y, lb.w, lb.h, T.face_dark);
        char b[96], sz[32];
        draw_icon(c, k->d->optical ? ICON_DRIVE_CD : k->d->removable ? ICON_DRIVE_USB : ICON_DISK, 16, lb.x + 4, lb.y + 4);
        snprintf(b, sizeof b, k->d->optical ? "CD-ROM %d" : "Disk %d", k->d->index);
        draw_text(c, FONT_UI_BOLD, lb.x + 24, lb.y + 5, b, T.text);
        const char *kind = k->d->optical ? "DVD" : k->d->removable ? "Removable" : k->gpt ? "GPT" : k->mbr ? "Basic" : (k->info.blank ? "Uninitialized" : "Unknown");
        draw_text(c, FONT_UI, lb.x + 6, lb.y + 24, kind, T.text);
        adm_size(k->d->total_sectors * 512ull, sz, sizeof sz);
        draw_text(c, FONT_UI, lb.x + 6, lb.y + 38, k->d->sectors ? sz : "No Media", T.text);
        draw_text(c, FONT_UI, lb.x + 6, lb.y + 52, "Online", T.text);
        if (ui_hover(w, lb) && u->rpressed) {
            m->sdisk = i; m->sseg = -1;
            bool has_media = !k->d->optical && k->d->sectors > 0;
            part_gap_t g2;
            bool nv = dm_new_target(m, i, -1, &g2);
            menu_item_t mi[] = { { "New Volume...", DM_NEW, nv ? 0 : MI_DISABLED }, { "Check Disk", DM_CHECKDISK, has_media ? 0 : MI_DISABLED },
                                 { "Check All", DM_CHECKALL, 0 }, { "-", 0, 0 }, { "Refresh", DM_REFRESH, 0 }, { "Properties", DM_PROPS, 0 } };
            int px, py; adm_mouse_screen(w, &px, &py);
            popup_menu(px, py, mi, ARRAY_LEN(mi), dm_popup, w);
        }
        int ax = lb.x + lb.w + 4, aw = gr.x + gr.w - 22 - ax;
        bool gpt_broken = k->gpt && !k->gpt_ok;
        if (k->d->optical || gpt_broken || !k->d->sectors) {
            rect_t r = R(ax, y, aw, rowh - 8);
            bool s = m->sdisk == i;
            if (ui_click_area(w, r)) { m->sdisk = i; m->sseg = -1; }
            fill_rect(c, r.x, r.y, r.w, r.h, s ? mix(T.window_bg, T.select, 60) : T.window_bg);
            fill_rect(c, r.x, r.y, r.w, 8, HEX(0x2050A0));
            draw_rect(c, r.x, r.y, r.w, r.h, T.face_dark);
            const char *t = !k->d->sectors ? "No Media" : k->gpt ? "GPT partition table is damaged or unreadable - use Check All (read-only)" : "CD/DVD";
            draw_text(c, FONT_UI, r.x + 8, r.y + 18, t, T.text);
            continue;
        }
        seg_t segs[DM_MAXSEG]; int ns = dm_segments(k, segs);
        uint64_t tot = 0; for (int s = 0; s < ns; s++) tot += segs[s].sectors;
        int x = ax, minw = 90, room = aw - ns * minw;
        for (int s = 0; s < ns; s++) {
            int sw = s == ns - 1 ? ax + aw - x : minw + (tot && room > 0 ? (int)((uint64_t)room * segs[s].sectors / tot) : 0);
            rect_t r = R(x, y, MAX(20, sw - 3), rowh - 8);
            bool sel = m->sdisk == i && m->sseg == s;
            bool un = segs[s].part == -1;
            bool gseg = segs[s].part <= -2;
            if (ui_click_area(w, r)) { m->sdisk = i; m->sseg = s; }
            if (ui_hover(w, r) && u->rpressed) {
                m->sdisk = i; m->sseg = s;
                bool sys = segs[s].part >= 0 && is_system_part(k->d->index, segs[s].part);
                if (sys) for (int v = 0; v < m->nv; v++) if (m->vols[v].letter == 'C') m->vsel = v;
                if (un) {
                    part_gap_t g2; bool nv = dm_new_target(m, i, s, &g2);
                    menu_item_t mi[] = { { "New Volume...", DM_NEW, nv ? 0 : MI_DISABLED }, { "-", 0, 0 }, { "Check Disk", DM_CHECKDISK, 0 },
                                         { "Properties", DM_PROPS, 0 }, { "Refresh", DM_REFRESH, 0 } };
                    int px, py; adm_mouse_screen(w, &px, &py);
                    popup_menu(px, py, mi, ARRAY_LEN(mi), dm_popup, w);
                } else if (gseg) {
                    menu_item_t mi[] = { { "Check Volume", DM_CHECK, 0 }, { "-", 0, 0 }, { "Properties", DM_PROPS, 0 }, { "Refresh", DM_REFRESH, 0 } };
                    int px, py; adm_mouse_screen(w, &px, &py);
                    popup_menu(px, py, mi, ARRAY_LEN(mi), dm_popup, w);
                } else {
                    bool cdel = dm_can_delete_sel(k, segs[s]), cfmt = dm_can_format_sel(k, segs[s]), cext = dm_can_extend_sel(k, segs[s]);
                    menu_item_t mi[] = { { "Explore", DM_OPEN, sys ? 0 : MI_DISABLED }, { "-", 0, 0 },
                                         { "Check Volume", DM_CHECK, 0 }, { "Format...", DM_FORMAT, cfmt ? 0 : MI_DISABLED },
                                         { "Extend Volume...", DM_EXTEND, cext ? 0 : MI_DISABLED }, { "Delete Partition...", DM_DELETE, cdel ? 0 : MI_DISABLED },
                                         { "-", 0, 0 }, { "Properties", DM_PROPS, 0 }, { "Eject", DM_EJECT, k->d->removable && k->d->eject ? 0 : MI_DISABLED } };
                    int px, py; adm_mouse_screen(w, &px, &py);
                    popup_menu(px, py, mi, ARRAY_LEN(mi), dm_popup, w);
                }
            }
            uint8_t ty = un ? 0 : gseg ? 0 : k->parts[segs[s].part].type;
            uint32_t band = un ? HEX(0x202020) : part_is_extended(ty) ? HEX(0x30A030) : gseg ? HEX(0x2F6F8F) : HEX(0x2050A0);
            fill_rect(c, r.x, r.y, r.w, r.h, sel ? mix(T.window_bg, T.select, 60) : un ? mix(T.window_bg, T.face, 128) : T.window_bg);
            fill_rect(c, r.x, r.y, r.w, 8, band);
            draw_rect(c, r.x, r.y, r.w, r.h, sel ? T.select : T.face_dark);
            rect_t o2 = canvas_push_clip(c, R(r.x + 2, r.y, r.w - 4, r.h));
            adm_size((uint64_t)segs[s].sectors * 512, sz, sizeof sz);
            if (un) {
                draw_icon(c, ICON_NEW_VOLUME, 16, r.x + 4, r.y + 11);
                draw_text(c, FONT_UI, r.x + 23, r.y + 12, sz, T.text);
                const char *ul = (!k->mbr && !k->gpt && k->info.style == PART_STYLE_NONE && !k->info.blank) ? "No partition table" : "Unallocated";
                draw_text_ellipsis(c, FONT_UI, r.x + 6, r.y + 30, r.w - 10, ul, T.text);
            } else if (gseg) {
                int gi = seg_gpt_idx(segs[s].part);
                part_gpt_part_t *g = gi >= 0 && gi < k->info.gpt_nparts ? &k->info.gpt_parts[gi] : NULL;
                draw_icon(c, ICON_PARTITION, 16, r.x + 4, r.y + 11);
                snprintf(b, sizeof b, "%s", g ? (g->name[0] ? g->name : g->type_name) : "GPT partition");
                draw_text_ellipsis(c, FONT_UI_BOLD, r.x + 23, r.y + 12, r.w - 27, b, T.text);
                snprintf(b, sizeof b, "%s %s", sz, g ? g->type_name : "GPT");
                draw_text_ellipsis(c, FONT_UI, r.x + 6, r.y + 28, r.w - 10, b, T.text);
                dm_chk_t *chk = dm_chk_find(m, k->d, segs[s].lba, segs[s].sectors);
                draw_text_ellipsis(c, FONT_UI, r.x + 6, r.y + 44, r.w - 10, chk ? chk->code : "GPT (read-only)", chk && chk->level == PART_BAD ? HEX(0xC02020) : chk && chk->level == PART_WARN ? HEX(0xA06000) : T.text);
            } else {
                bool sys = is_system_part(k->d->index, segs[s].part);
                draw_icon(c, ICON_PARTITION, 16, r.x + 4, r.y + 11);
                snprintf(b, sizeof b, sys ? "(C:)" : "Partition %d", segs[s].part + 1);
                draw_text(c, FONT_UI_BOLD, r.x + 23, r.y + 12, b, T.text);
                snprintf(b, sizeof b, "%s %s", sz, part_type_name(ty));
                draw_text_ellipsis(c, FONT_UI, r.x + 6, r.y + 28, r.w - 10, b, T.text);
                dm_chk_t *chk = dm_chk_find(m, k->d, segs[s].lba, segs[s].sectors);
                const char *st = chk ? chk->code : sys ? "Healthy (System, Boot)" : k->parts[segs[s].part].boot ? "Healthy (Active)" : "Healthy";
                uint32_t stc = chk && chk->level == PART_BAD ? HEX(0xC02020) : chk && chk->level == PART_WARN ? HEX(0xA06000) : T.text;
                draw_text_ellipsis(c, FONT_UI, r.x + 6, r.y + 44, r.w - 10, st, stc);
            }
            c->clip = o2;
            x += sw;
        }
    }
    c->clip = old;
    if (total_h > gr.h - 4) draw_scrollbar(c, R(gr.x + gr.w - 19, gr.y + 2, 17, gr.h - 4), total_h / 10, (gr.h - 4) / 10, m->gscroll / 10, true);
    /* status line and legend */
    int sy = c->h - 42;
    const char *status = m->status[0] ? m->status : "Select a partition or unallocated space in the disk map, or right-click for more actions.";
    draw_text_ellipsis(c, FONT_UI, 8, sy, c->w - 16, status, T.gray_text);
    hline(c, 0, c->h - 22, c->w, T.face_dark);
    fill_rect(c, 8, c->h - 15, 10, 10, HEX(0x202020)); draw_text(c, FONT_UI, 22, c->h - 18, "Unallocated", T.text);
    fill_rect(c, 110, c->h - 15, 10, 10, HEX(0x2050A0)); draw_text(c, FONT_UI, 124, c->h - 18, "Primary partition", T.text);
    fill_rect(c, 250, c->h - 15, 10, 10, HEX(0x30A030)); draw_text(c, FONT_UI, 264, c->h - 18, "Extended partition", T.text);
    fill_rect(c, 392, c->h - 15, 10, 10, HEX(0x2F6F8F)); draw_text(c, FONT_UI, 406, c->h - 18, "GPT partition (read-only)", T.text);
}
static void dm_key(window_t *w, key_event_t *e) {
    if (!e->pressed) return;
    if (e->key == KEY_F5) dm_do(w, DM_REFRESH);
    else if (e->key == KEY_DELETE) dm_do(w, DM_DELETE);
}
static void dm_destroy(window_t *w) { kfree(w->data); dm_win = NULL; }
void diskmgmt_open(void) {
    if (dm_win && wm_alive(dm_win)) { wm_focus(dm_win); return; }
    dm_t *m = kzalloc(sizeof *m);
    if (!m) return;
    m->vsel = -1; m->sdisk = -1; m->sseg = -1;
    dm_refresh(m);
    window_t *w = wm_create("Disk Management", -1, -1, MIN(900, SCREEN_W - 40), MIN(570, SCREEN_H - 80), WF_RESIZABLE);
    w->data = m; w->paint = dm_paint; w->key = dm_key; w->destroy = dm_destroy; w->icon = ICON_DISK; w->min_w = 660; w->min_h = 420;
    dm_win = w;
}
