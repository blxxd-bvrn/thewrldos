/* Disk Management (diskmgmt.msc): the volumes (drive letters) and, below, every disk with its
 * partitions as the MBR describes them. It looks; it does not change the disks (Setup does
 * that), apart from ejecting removable media. */
#include "admin.h"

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

typedef struct { blkdev_t *d; bool mbr, gpt; part_t parts[4]; } dk_t;
typedef struct { uint32_t lba, sectors; int part; } seg_t;      /* part -1: unallocated */
typedef struct {
    adm_volume_t vols[26]; int nv, vsel, vscroll;
    dk_t disks[BLK_MAX]; int nd;
    int sdisk, sseg, gscroll;
} dm_t;
static window_t *dm_win;

static void dm_refresh(dm_t *m) {
    m->nv = adm_volumes(m->vols, 26);
    m->nd = 0;
    for (int i = 0; i < blk_count() && m->nd < BLK_MAX; i++) {
        blkdev_t *d = blk_get(i);
        if (!d || d->dead) continue;
        dk_t *k = &m->disks[m->nd++];
        memset(k, 0, sizeof *k);
        k->d = d;
        if (!d->optical && d->sectors) {
            k->mbr = mbr_read(d, k->parts) == 1;
            for (int p = 0; p < 4; p++) if (k->mbr && k->parts[p].type == 0xEE) k->gpt = true;
        }
    }
}
/* the disk's partitions and the gaps between them, in order */
static int dm_segments(dk_t *k, seg_t *out) {
    int n = 0;
    uint32_t total = k->d->sectors;
    if (!k->mbr) { out[0].lba = 0; out[0].sectors = total; out[0].part = -1; return 1; }
    int order[4], no = 0;
    for (int p = 0; p < 4; p++) if (k->parts[p].type && k->parts[p].sectors) order[no++] = p;
    for (int a = 1; a < no; a++) for (int b = a; b > 0 && k->parts[order[b]].lba < k->parts[order[b - 1]].lba; b--) { int t = order[b]; order[b] = order[b - 1]; order[b - 1] = t; }
    uint32_t at = 2048 < total ? 2048 : 1;
    for (int i = 0; i < no; i++) {
        part_t *p = &k->parts[order[i]];
        if (p->lba > at && p->lba - at >= 2048) { out[n].lba = at; out[n].sectors = p->lba - at; out[n++].part = -1; }
        out[n].lba = p->lba; out[n].sectors = p->sectors; out[n++].part = order[i];
        if (p->lba + p->sectors > at) at = p->lba + p->sectors;
    }
    if (total > at && total - at >= 2048) { out[n].lba = at; out[n].sectors = total - at; out[n++].part = -1; }
    return n;
}
static bool is_system_part(int disk_index, int part) { return system_volume && disk_index == system_disk_index && part == system_part_index; }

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
static int vol_icon(void *ctx, int row) { dm_t *m = ctx; adm_volume_t *v = &m->vols[row]; return v->removable ? (v->fs[0] == 'C' ? ICON_DRIVE_CD : ICON_DRIVE_USB) : !strcmp(v->type, "Disk image") ? ICON_DRIVE_DMG : ICON_DRIVE; }

enum { DM_OPEN = 1, DM_PROPS, DM_EJECT, DM_REFRESH, DM_DEFRAG, DM_CLEAN };
static void dm_props(dm_t *m) {
    if (m->sdisk < 0 || m->sdisk >= m->nd) return;
    dk_t *k = &m->disks[m->sdisk];
    char desc[160], b[700], sz[32];
    blk_describe(k->d, desc, sizeof desc);
    adm_size(k->d->total_sectors * 512ull, sz, sizeof sz);
    int o = snprintf(b, sizeof b, "Disk %d\n%s\n\nBus: %s    Driver: %s\nCapacity: %s (%llu sectors)\nPartition style: %s",
                     k->d->index, desc, k->d->kind ? k->d->kind : "?", k->d->driver ? k->d->driver : "?", sz, (unsigned long long)k->d->total_sectors,
                     k->d->optical ? "CD/DVD" : k->gpt ? "GUID Partition Table (GPT)" : k->mbr ? "Master Boot Record (MBR)" : "Not initialized");
    seg_t segs[12]; int ns = dm_segments(k, segs);
    if (m->sseg >= 0 && m->sseg < ns && !k->d->optical) {
        seg_t *s = &segs[m->sseg];
        adm_size((uint64_t)s->sectors * 512, sz, sizeof sz);
        if (s->part >= 0) snprintf(b + o, sizeof b - o, "\n\nPartition %d%s\nType: %s (0x%02X)%s\nStarts at sector %u, %u sectors (%s)",
                                   s->part + 1, is_system_part(k->d->index, s->part) ? " (C:, the system partition)" : "", part_type_name(k->parts[s->part].type),
                                   k->parts[s->part].type, k->parts[s->part].boot ? ", active" : "", s->lba, s->sectors, sz);
        else snprintf(b + o, sizeof b - o, "\n\nUnallocated space\nStarts at sector %u, %u sectors (%s)", s->lba, s->sectors, sz);
    }
    msgbox("Disk Properties", b, MBI_INFO, MBX_OK, NULL, NULL);
}
static void dm_do(window_t *w, int id) {
    dm_t *m = w->data;
    if (id == DM_REFRESH) dm_refresh(m);
    else if (id == DM_DEFRAG) defrag_open();
    else if (id == DM_CLEAN) cleanmgr_open();
    else if (id == DM_PROPS) dm_props(m);
    else if (id == DM_OPEN && m->vsel >= 0 && m->vsel < m->nv) { char r[4] = { m->vols[m->vsel].letter, ':', '\\', 0 }; explorer_open(r); }
    else if (id == DM_EJECT && m->sdisk >= 0 && m->sdisk < m->nd) {
        blkdev_t *d = m->disks[m->sdisk].d;
        if (d->removable && d->eject) { if (!d->eject(d)) msgbox("Disk Management", "The medium could not be ejected.", MBI_WARNING, MBX_OK, NULL, NULL); }
        dm_refresh(m);
    }
    w->dirty = true;
}
static void dm_popup(void *ctx, int id) { window_t *w = ctx; if (wm_alive(w)) dm_do(w, id); }

static void dm_paint(window_t *w) {
    dm_t *m = w->data; canvas_t *c = w->surf; ui_t *u = &w->ui;
    gfx_clear(c, T.face);
    int bx = 6;
    if (ui_button(w, R(bx, 4, 80, 24), "Refresh")) dm_do(w, DM_REFRESH); bx += 86;
    if (ui_button_ex(w, R(bx, 4, 80, 24), "Open", m->vsel >= 0, false)) dm_do(w, DM_OPEN); bx += 86;
    if (ui_button_ex(w, R(bx, 4, 90, 24), "Properties", m->sdisk >= 0, false)) dm_do(w, DM_PROPS); bx += 96;
    bool ej = m->sdisk >= 0 && m->sdisk < m->nd && m->disks[m->sdisk].d->removable && m->disks[m->sdisk].d->eject;
    if (ui_button_ex(w, R(bx, 4, 70, 24), "Eject", ej, false)) dm_do(w, DM_EJECT); bx += 76;
    if (ui_button(w, R(bx, 4, 120, 24), "Defragment...")) dm_do(w, DM_DEFRAG); bx += 126;
    if (ui_button(w, R(bx, 4, 110, 24), "Disk Cleanup...")) dm_do(w, DM_CLEAN);
    static const adm_col_t cols[] = { { "Volume", 170 }, { "Layout", 60 }, { "Type", 80 }, { "File System", 80 }, { "Status", 230 }, { "Capacity", 80 }, { "Free Space", 80 }, { "% Free", 0 } };
    int th = MAX(110, (c->h - 60) * 38 / 100);
    int ev = adm_table(w, R(6, 32, c->w - 12, th), cols, 8, m->nv, vol_cell, vol_icon, m, &m->vsel, &m->vscroll);
    if (ev == ADM_ACTIVATE) dm_do(w, DM_OPEN);
    if (ev == ADM_CONTEXT && m->vsel >= 0) {
        static const menu_item_t mi[] = { { "Open", DM_OPEN, 0 }, { "-", 0, 0 }, { "Defragment...", DM_DEFRAG, 0 }, { "Disk Cleanup...", DM_CLEAN, 0 } };
        int x, y; adm_mouse_screen(w, &x, &y);
        popup_menu(x, y, mi, ARRAY_LEN(mi), dm_popup, w);
    }
    /* the disks */
    rect_t gr = R(6, 38 + th, c->w - 12, c->h - 38 - th - 28);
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
        char b[64], sz[32];
        draw_icon(c, k->d->optical ? ICON_DRIVE_CD : k->d->removable ? ICON_DRIVE_USB : ICON_DRIVE, 16, lb.x + 4, lb.y + 4);
        snprintf(b, sizeof b, k->d->optical ? "CD-ROM %d" : "Disk %d", k->d->index);
        draw_text(c, FONT_UI_BOLD, lb.x + 24, lb.y + 5, b, T.text);
        draw_text(c, FONT_UI, lb.x + 6, lb.y + 24, k->d->optical ? "DVD" : k->d->removable ? "Removable" : "Basic", T.text);
        adm_size(k->d->total_sectors * 512ull, sz, sizeof sz);
        draw_text(c, FONT_UI, lb.x + 6, lb.y + 38, k->d->sectors ? sz : "No Media", T.text);
        draw_text(c, FONT_UI, lb.x + 6, lb.y + 52, "Online", T.text);
        int ax = lb.x + lb.w + 4, aw = gr.x + gr.w - 22 - ax;
        if (k->d->optical || k->gpt || !k->d->sectors) {
            rect_t r = R(ax, y, aw, rowh - 8);
            bool s = m->sdisk == i;
            if (ui_click_area(w, r)) { m->sdisk = i; m->sseg = -1; }
            fill_rect(c, r.x, r.y, r.w, r.h, s ? mix(T.window_bg, T.select, 60) : T.window_bg);
            fill_rect(c, r.x, r.y, r.w, 8, HEX(0x2050A0));
            draw_rect(c, r.x, r.y, r.w, r.h, T.face_dark);
            const char *t = !k->d->sectors ? "No Media" : k->gpt ? "GPT disk: the partitions are not shown" : "CD/DVD";
            draw_text(c, FONT_UI, r.x + 8, r.y + 18, t, T.text);
            continue;
        }
        seg_t segs[12]; int ns = dm_segments(k, segs);
        uint64_t tot = 0; for (int s = 0; s < ns; s++) tot += segs[s].sectors;
        int x = ax, minw = 90, room = aw - ns * minw;
        for (int s = 0; s < ns; s++) {
            int sw = s == ns - 1 ? ax + aw - x : minw + (tot && room > 0 ? (int)((uint64_t)room * segs[s].sectors / tot) : 0);
            rect_t r = R(x, y, MAX(20, sw - 3), rowh - 8);
            bool sel = m->sdisk == i && m->sseg == s;
            if (ui_click_area(w, r)) { m->sdisk = i; m->sseg = s; }
            if (ui_hover(w, r) && u->rpressed) {
                m->sdisk = i; m->sseg = s;
                bool sys = segs[s].part >= 0 && is_system_part(k->d->index, segs[s].part);
                menu_item_t mi[] = { { "Explore", DM_OPEN, sys ? 0 : MI_DISABLED }, { "-", 0, 0 }, { "Properties", DM_PROPS, 0 }, { "Eject", DM_EJECT, k->d->removable && k->d->eject ? 0 : MI_DISABLED } };
                if (sys) for (int v = 0; v < m->nv; v++) if (m->vols[v].letter == 'C') m->vsel = v;
                int px, py; adm_mouse_screen(w, &px, &py);
                popup_menu(px, py, mi, ARRAY_LEN(mi), dm_popup, w);
            }
            bool un = segs[s].part < 0;
            uint8_t ty = un ? 0 : k->parts[segs[s].part].type;
            uint32_t band = un ? HEX(0x202020) : (ty == 0x05 || ty == 0x0F) ? HEX(0x30A030) : HEX(0x2050A0);
            fill_rect(c, r.x, r.y, r.w, r.h, sel ? mix(T.window_bg, T.select, 60) : un ? mix(T.window_bg, T.face, 128) : T.window_bg);
            fill_rect(c, r.x, r.y, r.w, 8, band);
            draw_rect(c, r.x, r.y, r.w, r.h, sel ? T.select : T.face_dark);
            rect_t o2 = canvas_push_clip(c, R(r.x + 2, r.y, r.w - 4, r.h));
            adm_size((uint64_t)segs[s].sectors * 512, sz, sizeof sz);
            if (un) {
                draw_text(c, FONT_UI, r.x + 6, r.y + 14, sz, T.text);
                draw_text(c, FONT_UI, r.x + 6, r.y + 30, "Unallocated", T.text);
            } else {
                bool sys = is_system_part(k->d->index, segs[s].part);
                snprintf(b, sizeof b, sys ? "(C:)" : "Partition %d", segs[s].part + 1);
                draw_text(c, FONT_UI_BOLD, r.x + 6, r.y + 12, b, T.text);
                snprintf(b, sizeof b, "%s %s", sz, part_type_name(ty));
                draw_text(c, FONT_UI, r.x + 6, r.y + 28, b, T.text);
                draw_text(c, FONT_UI, r.x + 6, r.y + 44, sys ? "Healthy (System, Boot)" : k->parts[segs[s].part].boot ? "Healthy (Active)" : "Healthy", T.text);
            }
            c->clip = o2;
            x += sw;
        }
    }
    c->clip = old;
    if (total_h > gr.h - 4) draw_scrollbar(c, R(gr.x + gr.w - 19, gr.y + 2, 17, gr.h - 4), total_h / 10, (gr.h - 4) / 10, m->gscroll / 10, true);
    hline(c, 0, c->h - 22, c->w, T.face_dark);
    fill_rect(c, 8, c->h - 15, 10, 10, HEX(0x202020)); draw_text(c, FONT_UI, 22, c->h - 18, "Unallocated", T.text);
    fill_rect(c, 110, c->h - 15, 10, 10, HEX(0x2050A0)); draw_text(c, FONT_UI, 124, c->h - 18, "Primary partition", T.text);
    fill_rect(c, 250, c->h - 15, 10, 10, HEX(0x30A030)); draw_text(c, FONT_UI, 264, c->h - 18, "Extended partition", T.text);
}
static void dm_destroy(window_t *w) { kfree(w->data); dm_win = NULL; }
void diskmgmt_open(void) {
    if (dm_win && wm_alive(dm_win)) { wm_focus(dm_win); return; }
    dm_t *m = kzalloc(sizeof *m);
    if (!m) return;
    m->vsel = -1; m->sdisk = -1; m->sseg = -1;
    dm_refresh(m);
    window_t *w = wm_create("Disk Management", -1, -1, MIN(900, SCREEN_W - 40), MIN(560, SCREEN_H - 80), WF_RESIZABLE);
    w->data = m; w->paint = dm_paint; w->destroy = dm_destroy; w->icon = ICON_DRIVE; w->min_w = 640; w->min_h = 400;
    dm_win = w;
}
