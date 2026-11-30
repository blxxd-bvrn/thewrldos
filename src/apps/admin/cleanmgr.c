/* Disk Cleanup (cleanmgr): frees space on C: by deleting files that are not needed. */
#include "admin.h"

extern bool webkit_clear_data(void);
extern void browser_classic_clear_history(void);

#define WK_PROFILE USER_HOME "\\Application Data\\WRLD Browser"
enum { CL_RECYCLE, CL_TEMP, CL_LXTEMP, CL_BROWSER, CL_RECENT, CL_LOGS, CL_RESTORE, CL_N };
static const struct { const char *name, *desc; int icon; bool def; } cats[CL_N] = {
    { "Recycle Bin", "The Recycle Bin holds the files you deleted from your computer. They are not removed for good until you empty it.", ICON_RECYCLE_FULL, true },
    { "Temporary files", "Programs keep information in the TEMP folders (C:\\WRLD\\Temp and C:\\tmp) while they work. These are usually safe to delete once the programs are closed.", ICON_FOLDER, true },
    { "Linux temporary files", "Files Linux programs left in /tmp and /var/tmp (C:\\Linux\\tmp, C:\\Linux\\var\\tmp).", ICON_FOLDER, true },
    { "Browser cookies and site data", "Cookies and data that web sites saved in The WRLD Browser, and its lists of pages visited. You will be signed out of web sites.", ICON_BROWSER, false },
    { "Recent documents list", "The list of files you opened lately, which The WRLD Search shows. The files themselves are not deleted.", ICON_TEXT_FILE, false },
    { "Log files", "Reports written by the system tools, such as the Windows Memory Diagnostic's results and saved kernel logs.", ICON_TEXT_FILE, true },
    { "Older System Restore points", "Every restore point except the most recent one. You can still undo your most recent change with System Restore.", ICON_RESTART, false },
};
typedef struct { bool on[CL_N]; uint64_t size[CL_N]; bool present[CL_N]; int sel; window_t *win; } cl_t;
static window_t *cl_win;

static uint64_t path_bytes(const char *p) { vnode_t *n = vfs_resolve(p, NULL); return n ? adm_tree_bytes(n) : 0; }
static uint64_t folder_bytes_except(const char *p, const char *keep) {
    vnode_t *d = vfs_resolve(p, NULL);
    if (!d || !d->dir) return 0;
    uint64_t s = 0;
    for (vnode_t *k = d->child; k; k = k->next) if (!(keep && !strcasecmp(k->name, keep))) s += adm_tree_bytes(k);
    return s;
}
static void cl_scan(cl_t *c) {
    c->size[CL_RECYCLE] = path_bytes("C:\\RECYCLER"); c->present[CL_RECYCLE] = true;
    c->size[CL_TEMP] = folder_bytes_except("C:\\WRLD\\Temp", "wrldweb-open.txt") + path_bytes("C:\\tmp"); c->present[CL_TEMP] = true;
    c->present[CL_LXTEMP] = vfs_resolve("C:\\Linux", NULL) != NULL;
    c->size[CL_LXTEMP] = path_bytes("C:\\Linux\\tmp") + path_bytes("C:\\Linux\\var\\tmp");
    c->size[CL_BROWSER] = path_bytes(WK_PROFILE); c->present[CL_BROWSER] = true;
    c->size[CL_RECENT] = path_bytes("C:\\WRLD\\recent.txt"); c->present[CL_RECENT] = true;
    c->size[CL_LOGS] = path_bytes("C:\\WRLD\\Logs"); c->present[CL_LOGS] = true;
    c->size[CL_RESTORE] = restore_points_bytes(true); c->present[CL_RESTORE] = restore_point_count() > 1;
}
static uint64_t cl_clean(cl_t *c) {
    uint64_t freed = 0;
    if (c->on[CL_RECYCLE]) freed += adm_empty_folder("C:\\RECYCLER", NULL);
    if (c->on[CL_TEMP]) { freed += adm_empty_folder("C:\\WRLD\\Temp", "wrldweb-open.txt"); freed += adm_empty_folder("C:\\tmp", NULL); }
    if (c->on[CL_LXTEMP] && c->present[CL_LXTEMP]) { freed += adm_empty_folder("C:\\Linux\\tmp", NULL); freed += adm_empty_folder("C:\\Linux\\var\\tmp", NULL); }
    if (c->on[CL_BROWSER]) {
        uint64_t before = path_bytes(WK_PROFILE);
        browser_classic_clear_history();
        webkit_clear_data();
        uint64_t after = path_bytes(WK_PROFILE);
        if (before > after) freed += before - after;
    }
    if (c->on[CL_RECENT]) { vnode_t *n = vfs_resolve("C:\\WRLD\\recent.txt", NULL); if (n) { freed += n->size; vfs_write_node(n, "", 0); } }
    if (c->on[CL_LOGS]) freed += adm_empty_folder("C:\\WRLD\\Logs", NULL);
    if (c->on[CL_RESTORE] && c->present[CL_RESTORE]) { freed += restore_points_bytes(true); restore_points_prune(); }
    desktop_refresh();
    return freed;
}
static void clean_answer(void *ctx, int r) {
    window_t *w = ctx;
    if (r != IDYES || !wm_alive(w) || w != cl_win) return;
    cl_t *c = w->data;
    uint64_t f = cl_clean(c);
    char sz[32], m[160]; adm_size(f, sz, sizeof sz);
    snprintf(m, sizeof m, "Disk Cleanup freed %s on (C:).", sz);
    notify_balloon("Disk Cleanup", m);
    wm_destroy(w);
}
static void cl_paint(window_t *w) {
    cl_t *c = w->data; canvas_t *s = w->surf;
    gfx_clear(s, T.face);
    ui_tab(w, R(6, 6, 90, 22), "Disk Cleanup", true);
    rect_t body = R(6, 28, s->w - 12, s->h - 72);
    fill_rect(s, body.x, body.y, body.w, body.h, T.classic ? T.face : T.window_bg);
    draw_rect(s, body.x, body.y, body.w, body.h, T.face_dark);
    uint64_t total = 0;
    for (int i = 0; i < CL_N; i++) if (c->present[i]) total += c->size[i];
    char sz[32], b[200];
    adm_size(total, sz, sizeof sz);
    draw_icon(s, ICON_RECYCLE_FULL, 32, body.x + 14, body.y + 12);
    snprintf(b, sizeof b, "You can use Disk Cleanup to free up to %s of disk space on (C:).", sz);
    draw_text_wrapped(s, FONT_UI, body.x + 56, body.y + 16, body.w - 70, b, T.text, 2);
    draw_text(s, FONT_UI, body.x + 14, body.y + 56, "Files to delete:", T.text);
    rect_t lr = R(body.x + 14, body.y + 74, body.w - 28, 7 * 22 + 6);
    draw_sunken_box(s, lr, T.window_bg);
    int row = 0;
    for (int i = 0; i < CL_N; i++) {
        if (!c->present[i]) continue;
        int y = lr.y + 3 + row * 22;
        rect_t rr = R(lr.x + 2, y, lr.w - 4, 22);
        if (ui_click_area(w, rr)) c->sel = i;
        if (c->sel == i) fill_rect(s, rr.x, rr.y, rr.w, rr.h, mix(T.window_bg, T.select, 50));
        ui_checkbox(w, rr.x + 4, y + 3, "", &c->on[i]);
        draw_icon(s, cats[i].icon, 16, rr.x + 26, y + 3);
        draw_text_ellipsis(s, FONT_UI, rr.x + 48, y + 4, rr.w - 150, cats[i].name, T.text);
        adm_size(c->size[i], sz, sizeof sz);
        draw_text(s, FONT_UI, rr.x + rr.w - 8 - text_width(FONT_UI, sz), y + 4, sz, T.text);
        row++;
    }
    uint64_t gain = 0;
    for (int i = 0; i < CL_N; i++) if (c->present[i] && c->on[i]) gain += c->size[i];
    adm_size(gain, sz, sizeof sz);
    int y = lr.y + lr.h + 10;
    snprintf(b, sizeof b, "Total amount of disk space you gain:  %s", sz);
    draw_text(s, FONT_UI, body.x + 14, y, b, T.text);
    y += 24;
    draw_group(s, R(body.x + 14, y, body.w - 28, body.y + body.h - y - 12), "Description");
    draw_text_wrapped(s, FONT_UI, body.x + 26, y + 20, body.w - 52, cats[c->sel].desc, T.text, 2);
    if (ui_button_ex(w, R(s->w - 172, s->h - 36, 78, 24), "OK", gain > 0, true))
        msgbox("Disk Cleanup", "Are you sure you want to permanently delete these files?", MBI_QUESTION, MBX_YESNO, clean_answer, w);
    if (ui_button(w, R(s->w - 86, s->h - 36, 78, 24), "Cancel")) wm_destroy(w);
}
static void cl_destroy(window_t *w) { kfree(w->data); cl_win = NULL; }
void cleanmgr_open(void) {
    if (cl_win && wm_alive(cl_win)) { wm_focus(cl_win); return; }
    cl_t *c = kzalloc(sizeof *c);
    if (!c) return;
    for (int i = 0; i < CL_N; i++) c->on[i] = cats[i].def;
    cl_scan(c);
    window_t *w = wm_create("Disk Cleanup for (C:)", -1, -1, 440, 480, WF_NO_MAX | WF_NO_MIN);
    c->win = w;
    w->data = c; w->paint = cl_paint; w->destroy = cl_destroy; w->icon = ICON_RECYCLE_FULL;
    wm_center(w);
    cl_win = w;
}
