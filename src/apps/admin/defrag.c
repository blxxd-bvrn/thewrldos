/* Disk Defragmenter (dfrgui). On an installed system whose C: is FAT32 it reads the FAT to
 * draw the volume and find files in pieces, and moves each such file into one run of free
 * clusters (rust/src/fat32.rs, defrag_file), with the write-back task held off meanwhile.
 * The live session's C: is in memory, where every file is one piece; NTFS is not done yet. */
#include "admin.h"

extern bool vol_frag_map(vol_t *v, uint8_t *map, int n, uint32_t *used, uint32_t *breaks);
extern int vol_file_extents(vol_t *v, const char *path);
extern int vol_defrag_file(vol_t *v, const char *path);
extern bool persist_trylock(void);
extern void persist_unlock(void);

#define MAPN 512
#define MAXMOVE (64u << 20)                       /* larger files are left where they are */
enum { DS_IDLE, DS_ANALYZE, DS_DEFRAG };
typedef struct {
    adm_volume_t vols[26]; int nv, sel, scroll;
    uint8_t map[MAPN]; bool have_map; uint32_t used, breaks;
    int state;
    char *paths; uint32_t *offs; int npaths, at;        /* the files of C:, relative paths */
    int files, frag, moved, failed, skipped, frag_after;
    bool analyzed;
    char status[160];
    uint32_t started;
} df_t;
static window_t *df_win;

static bool supported(df_t *d, int i) { return i >= 0 && i < d->nv && d->vols[i].letter == 'C' && system_volume && !strcmp(vol_fs_name(system_volume), "FAT32"); }
static void free_paths(df_t *d) { kfree(d->paths); kfree(d->offs); d->paths = NULL; d->offs = NULL; d->npaths = 0; }
/* every file on C:, as paths relative to the volume */
static bool collect(df_t *d) {
    free_paths(d);
    int cap = 4096; uint32_t bcap = 256 * 1024, bn = 0;
    d->offs = kmalloc(cap * sizeof *d->offs); d->paths = kmalloc(bcap);
    if (!d->offs || !d->paths) { free_paths(d); return false; }
    vnode_t *root = vfs_root('C'), *k = root ? root->child : NULL;
    while (k) {
        if (!k->dir && k->size) {
            char full[512]; vfs_path(k, full, sizeof full);
            const char *rel = full[0] && full[1] == ':' ? full + 3 : full;
            uint32_t l = strlen(rel) + 1;
            if (d->npaths == cap) { uint32_t *no = krealloc(d->offs, cap * 2 * sizeof *no); if (!no) break; d->offs = no; cap *= 2; }
            if (bn + l > bcap) { char *nb = krealloc(d->paths, bcap * 2); if (!nb) break; d->paths = nb; bcap *= 2; }
            memcpy(d->paths + bn, rel, l);
            d->offs[d->npaths++] = bn; bn += l;
        }
        if (k->dir && k->child) { k = k->child; continue; }
        while (k && !k->next) { k = k->parent; if (k == root) { k = NULL; break; } }
        if (k) k = k->next;
    }
    return true;
}
static void read_map(df_t *d) {
    d->have_map = false;
    if (system_volume && vol_frag_map(system_volume, d->map, MAPN, &d->used, &d->breaks)) d->have_map = true;
}
static uint32_t vsize_of(const char *rel) {
    char full[520]; snprintf(full, sizeof full, "C:\\%s", rel);
    vnode_t *n = vfs_resolve(full, NULL);
    return n ? n->size : 0;
}
static void df_finish(window_t *w, df_t *d) {
    wm_set_timer(w, 0, NULL);
    int was = d->state;
    d->state = DS_IDLE;
    if (was == DS_DEFRAG && persist_trylock()) { vol_sync(system_volume); persist_unlock(); }
    read_map(d);
    uint32_t secs = (timer_ticks() - d->started) / 1000;
    if (was == DS_ANALYZE) {
        d->analyzed = true;
        snprintf(d->status, sizeof d->status, "Analyzed: %d of %d files are in pieces (%u%%). %s", d->frag, d->files, d->files ? (unsigned)(d->frag * 100 / d->files) : 0,
                 d->frag ? "You should defragment this volume." : "You do not need to defragment this volume.");
    } else {
        snprintf(d->status, sizeof d->status, "Defragmented in %u:%02u: %d file(s) moved into one piece, %d could not be moved, %d too large.", secs / 60, secs % 60, d->moved, d->failed, d->skipped);
        d->frag = d->failed + d->skipped;
    }
    free_paths(d);
    w->dirty = true;
}
static void df_tick(window_t *w) {
    df_t *d = w->data;
    if (d->state == DS_IDLE) { wm_set_timer(w, 0, NULL); return; }
    if (!system_volume) { df_finish(w, d); return; }
    if (d->state == DS_DEFRAG && !persist_trylock()) return;          /* the write-back task is busy: next time */
    uint32_t t0 = timer_ticks();
    while (d->at < d->npaths && timer_ticks() - t0 < 30) {
        const char *rel = d->paths + d->offs[d->at++];
        if (d->state == DS_ANALYZE) {
            int e = vol_file_extents(system_volume, rel);
            if (e >= 0) { d->files++; if (e > 1) d->frag++; }
        } else {
            int e = vol_file_extents(system_volume, rel);
            if (e < 0) continue;
            d->files++;
            if (e <= 1) continue;
            if (vsize_of(rel) > MAXMOVE) { d->skipped++; continue; }
            int r = vol_defrag_file(system_volume, rel);
            if (r > 0) d->moved++; else if (r < 0) d->failed++;
        }
    }
    if (d->state == DS_DEFRAG) {
        if (d->at % 64 == 0 || d->at >= d->npaths) vol_sync(system_volume);
        persist_unlock();
        read_map(d);
    }
    snprintf(d->status, sizeof d->status, "%s... %d%%   (%d of %d files)", d->state == DS_ANALYZE ? "Analyzing" : "Defragmenting", d->npaths ? d->at * 100 / d->npaths : 100, d->at, d->npaths);
    if (d->at >= d->npaths) df_finish(w, d);
    w->dirty = true;
}
static void df_start(window_t *w, df_t *d, int what) {
    if (!supported(d, d->sel)) {
        if (d->sel >= 0 && d->sel < d->nv && d->vols[d->sel].letter == 'C' && !system_volume)
            strlcpy(d->status, "This is the live session: C: is held in memory, where every file is in one piece. Nothing needs defragmenting.", sizeof d->status);
        else if (d->sel >= 0 && d->sel < d->nv && d->vols[d->sel].letter == 'C')
            snprintf(d->status, sizeof d->status, "Defragmenting %s volumes is not supported yet; FAT32 volumes are.", vol_fs_name(system_volume));
        else strlcpy(d->status, "This volume cannot be defragmented: it is read-only or removable.", sizeof d->status);
        w->dirty = true;
        return;
    }
    if (!collect(d)) { strlcpy(d->status, "Not enough memory to list the files.", sizeof d->status); return; }
    d->state = what; d->at = 0; d->files = d->frag = d->moved = d->failed = d->skipped = 0;
    d->started = timer_ticks();
    wm_set_timer(w, 20, df_tick);
    w->dirty = true;
}
static void vcell(void *ctx, int row, int col, char *buf, int cap) {
    df_t *d = ctx; adm_volume_t *v = &d->vols[row];
    switch (col) {
    case 0: snprintf(buf, cap, "%s (%c:)", v->label[0] ? v->label : "Local Disk", v->letter); break;
    case 1:
        if (row == d->sel && d->state == DS_ANALYZE) strlcpy(buf, "Analyzing...", cap);
        else if (row == d->sel && d->state == DS_DEFRAG) strlcpy(buf, "Defragmenting...", cap);
        else if (row == d->sel && d->analyzed) strlcpy(buf, "Analyzed", cap);
        else strlcpy(buf, "", cap);
        break;
    case 2: strlcpy(buf, v->fs, cap); break;
    case 3: adm_size(v->total, buf, cap); break;
    case 4: adm_size(v->free, buf, cap); break;
    default: if (v->total) snprintf(buf, cap, "%u %%", (unsigned)(v->free * 100 / v->total)); else strlcpy(buf, "0 %", cap);
    }
}
static int vicon(void *ctx, int row) { df_t *d = ctx; return d->vols[row].removable ? ICON_DRIVE_USB : ICON_DRIVE; }
static void draw_map(canvas_t *c, rect_t r, df_t *d, bool sel_ok) {
    draw_sunken_box(c, r, T.window_bg);
    int n = (r.w - 6) / 3;
    if (n <= 0) return;
    adm_volume_t *v = d->sel >= 0 && d->sel < d->nv ? &d->vols[d->sel] : NULL;
    for (int i = 0; i < n; i++) {
        uint32_t col = WHITE;
        if (sel_ok && d->have_map) {
            int a = i * MAPN / n, b = MAX(a + 1, (i + 1) * MAPN / n);
            int best = 0; for (int k = a; k < b && k < MAPN; k++) if (d->map[k] > best) best = d->map[k];
            col = best == 2 ? HEX(0xE03030) : best == 1 ? HEX(0x3060E0) : WHITE;
        } else if (v && v->total) {
            uint64_t usedp = (v->total - v->free) * (uint64_t)n / v->total;
            col = (uint64_t)i < usedp ? HEX(0x3060E0) : WHITE;
        } else col = T.window_bg;
        fill_rect(c, r.x + 3 + i * 3, r.y + 3, 2, r.h - 6, col);
    }
}
static void df_paint(window_t *w) {
    df_t *d = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    adm_header(c, R(0, 0, c->w, 52), ICON_CP_HARDWARE, "Disk Defragmenter", "Puts the pieces of each file together, so the disk reads it faster");
    static const adm_col_t cols[] = { { "Volume", 180 }, { "Session Status", 120 }, { "File System", 90 }, { "Capacity", 90 }, { "Free Space", 90 }, { "% Free", 0 } };
    int old = d->sel;
    adm_table(w, R(8, 60, c->w - 16, 120), cols, 6, d->nv, vcell, vicon, d, &d->sel, &d->scroll);
    if (d->state != DS_IDLE) d->sel = old;                       /* the volume being worked on stays selected */
    else if (old != d->sel) { d->analyzed = false; d->status[0] = 0; }
    bool ok = supported(d, d->sel);
    int y = 192;
    draw_text(c, FONT_UI_BOLD, 10, y, "Estimated disk usage before defragmentation:", T.text); y += 20;
    draw_map(c, R(8, y, c->w - 16, 46), d, ok); y += 56;
    int lx = 10;
    struct { uint32_t col; const char *t; } legend[] = { { HEX(0xE03030), "Fragmented files" }, { HEX(0x3060E0), "Contiguous files" }, { WHITE, "Free space" } };
    for (int i = 0; i < 3; i++) { fill_rect(c, lx, y + 2, 12, 12, legend[i].col); draw_rect(c, lx, y + 2, 12, 12, T.face_dark); draw_text(c, FONT_UI, lx + 18, y + 1, legend[i].t, T.text); lx += 30 + text_width(FONT_UI, legend[i].t); }
    y += 26;
    if (ok && d->have_map) {
        char b[160]; snprintf(b, sizeof b, "Clusters in use: %u   Breaks between pieces: %u", d->used, d->breaks);
        draw_text(c, FONT_UI, 10, y, b, T.gray_text);
    }
    y += 22;
    bool busy = d->state != DS_IDLE;
    if (ui_button_ex(w, R(10, y, 90, 26), "Analyze", !busy && d->sel >= 0, false)) df_start(w, d, DS_ANALYZE);
    if (ui_button_ex(w, R(106, y, 100, 26), "Defragment", !busy && d->sel >= 0, false)) df_start(w, d, DS_DEFRAG);
    if (ui_button_ex(w, R(212, y, 70, 26), "Stop", busy, false)) { d->at = d->npaths; df_finish(w, d); }
    if (ui_button_ex(w, R(288, y, 100, 26), "View Report", !busy && d->analyzed, false)) {
        char b[600], fr[32], tot[32];
        adm_volume_t *v = &d->vols[d->sel];
        adm_size(v->free, fr, sizeof fr); adm_size(v->total, tot, sizeof tot);
        snprintf(b, sizeof b, "Volume %s (%c:)\n\nVolume size: %s\nFree space: %s\nFile system: %s\n\nTotal files: %d\nFiles in more than one piece: %d\nClusters in use: %u\nBreaks between pieces: %u",
                 v->label, v->letter, tot, fr, v->fs, d->files, d->frag, d->used, d->breaks);
        msgbox("Analysis Report", b, MBI_INFO, MBX_OK, NULL, NULL);
    }
    y += 36;
    if (busy) { draw_progress(c, R(10, y, c->w - 20, 18), d->npaths ? d->at * 100 / d->npaths : 0); y += 26; }
    draw_text_wrapped(c, FONT_UI, 10, y, c->w - 20, d->status[0] ? d->status : "Select a volume, then click Analyze to see whether it needs defragmenting.", T.text, 2);
}
static bool df_close(window_t *w) { df_t *d = w->data; if (d->state == DS_DEFRAG) { d->at = d->npaths; df_finish(w, d); } return true; }
static void df_destroy(window_t *w) { df_t *d = w->data; free_paths(d); kfree(d); df_win = NULL; }
void defrag_open(void) {
    if (df_win && wm_alive(df_win)) { wm_focus(df_win); return; }
    df_t *d = kzalloc(sizeof *d);
    if (!d) return;
    adm_volume_t all[26]; int n = adm_volumes(all, 26);
    for (int i = 0; i < n; i++) if (all[i].letter == 'C' || !all[i].removable) d->vols[d->nv++] = all[i];
    d->sel = 0;
    read_map(d);
    window_t *w = wm_create("Disk Defragmenter", -1, -1, MIN(720, SCREEN_W - 40), 500, WF_RESIZABLE);
    w->data = d; w->paint = df_paint; w->close = df_close; w->destroy = df_destroy; w->icon = ICON_CP_HARDWARE; w->min_w = 560; w->min_h = 460;
    df_win = w;
}
