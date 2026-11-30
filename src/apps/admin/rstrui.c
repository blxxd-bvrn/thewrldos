/* System Restore (rstrui). A restore point is a copy of the system's settings, not of your
 * documents: wrld.ini, the registry, the desktop layout, the Start menu, the scheduled tasks,
 * the visual styles and the hardware profile. They are kept in
 * C:\System Volume Information\_restore\RPnnn; restoring one first makes an undo point. */
#include "admin.h"

extern bool registry_reload(void);

#define RP_DIR "C:\\System Volume Information\\_restore"
#define RP_MAX 10
#define RP_LIST 24
static const char *const items[] = {
    SETTINGS_FILE, "C:\\WRLD\\registry.dat", "C:\\WRLD\\deskpos.txt", "C:\\WRLD\\Tasks",
    USER_HOME "\\Start Menu", "C:\\WRLD\\Resources\\Themes", "C:\\WRLD\\System32\\config",
};
#define NITEMS ((int)ARRAY_LEN(items))
static const char *item_names[NITEMS] = { "Settings (wrld.ini)", "Registry", "Desktop icon layout", "Scheduled tasks", "Start menu", "Visual styles", "Hardware profile" };

typedef struct { int num; char desc[96], date[20], type[32]; uint64_t bytes; } rp_t;

static int rp_list(rp_t *out, int max) {
    vnode_t *d = vfs_resolve(RP_DIR, NULL);
    int n = 0;
    for (vnode_t *k = d && d->dir ? d->child : NULL; k && n < max; k = k->next) {
        if (!k->dir || strncasecmp(k->name, "RP", 2) || !isdigit(k->name[2])) continue;
        rp_t *r = &out[n++];
        memset(r, 0, sizeof *r);
        r->num = atoi(k->name + 2);
        r->bytes = adm_tree_bytes(k);
        vnode_t *inf = vfs_lookup_child(k, "info.txt");
        if (inf && inf->data) {
            char t[256]; int l = MIN((int)inf->size, 255); memcpy(t, inf->data, l); t[l] = 0;
            char *a = t, *b = strchr(a, '\n'); if (b) *b++ = 0;
            char *c = b ? strchr(b, '\n') : NULL; if (c) *c++ = 0;
            char *e = c ? strchr(c, '\n') : NULL; if (e) *e = 0;
            strlcpy(r->desc, a, sizeof r->desc);
            if (b) strlcpy(r->date, b, sizeof r->date);
            if (c) strlcpy(r->type, c, sizeof r->type);
        }
    }
    /* newest first */
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && out[j].num > out[j - 1].num; j--) { rp_t t = out[j]; out[j] = out[j - 1]; out[j - 1] = t; }
    return n;
}
int restore_point_count(void) { rp_t l[RP_LIST]; return rp_list(l, RP_LIST); }
uint64_t restore_points_bytes(bool all_but_newest) {
    rp_t l[RP_LIST]; int n = rp_list(l, RP_LIST); uint64_t s = 0;
    for (int i = all_but_newest ? 1 : 0; i < n; i++) s += l[i].bytes;
    return s;
}
static void rp_delete(int num) {
    char p[160]; snprintf(p, sizeof p, RP_DIR "\\RP%03d", num);
    vnode_t *n = vfs_resolve(p, NULL);
    if (n) vfs_delete(n);
}
int restore_points_prune(void) {
    rp_t l[RP_LIST]; int n = rp_list(l, RP_LIST);
    for (int i = 1; i < n; i++) rp_delete(l[i].num);
    return n > 1 ? n - 1 : 0;
}
static bool rp_create_typed(const char *desc, const char *type, char *err, int cap) {
    if (policy_on("pol_nosr")) { strlcpy(err, "System Restore is turned off by Group Policy.", cap); return false; }
    rp_t l[RP_LIST]; int n = rp_list(l, RP_LIST);
    int num = n ? l[0].num + 1 : 1;
    char dir[160]; snprintf(dir, sizeof dir, RP_DIR "\\RP%03d", num);
    vnode_t *d = vfs_mkdir_p(dir);
    if (!d) { strlcpy(err, "The restore point folder could not be created.", cap); return false; }
    settings_save();
    char flags[NITEMS + 1];
    for (int i = 0; i < NITEMS; i++) {
        vnode_t *src = vfs_resolve(items[i], NULL);
        char nm[8]; snprintf(nm, sizeof nm, "I%d", i);
        flags[i] = '0';
        if (src && vfs_copy(src, d, nm)) flags[i] = '1';
    }
    flags[NITEMS] = 0;
    char date[20], info[300]; adm_now(date, sizeof date);
    int l2 = snprintf(info, sizeof info, "%s\n%s\n%s\n%s\n", desc, date, type, flags);
    char ip[180]; snprintf(ip, sizeof ip, "%s\\info.txt", dir);
    vfs_write_file(ip, info, l2);
    /* keep the newest RP_MAX */
    n = rp_list(l, RP_LIST);
    for (int i = RP_MAX; i < n; i++) rp_delete(l[i].num);
    klog("restore: created restore point %d \"%s\"", num, desc);
    return true;
}
bool restore_point_create(const char *description, char *err, int cap) { return rp_create_typed(description, "Manual", err, cap); }
/* once a day, at log on */
void restore_point_daily(void) {
    if (policy_on("pol_nosr")) return;
    rp_t l[RP_LIST]; int n = rp_list(l, RP_LIST);
    char today[12]; adm_date(today, sizeof today);
    for (int i = 0; i < n; i++) if (!strncmp(l[i].date, today, 10)) return;
    char e[120]; rp_create_typed("System Checkpoint", "System", e, sizeof e);
}
static bool rp_restore(int num, char *err, int cap) {
    char dir[160]; snprintf(dir, sizeof dir, RP_DIR "\\RP%03d", num);
    vnode_t *d = vfs_resolve(dir, NULL);
    if (!d) { strlcpy(err, "The restore point is gone.", cap); return false; }
    vnode_t *inf = vfs_lookup_child(d, "info.txt");
    char flags[NITEMS + 1]; memset(flags, '1', NITEMS); flags[NITEMS] = 0;
    if (inf && inf->data) {
        /* the fourth line */
        int line = 0; uint32_t i = 0;
        for (; i < inf->size && line < 3; i++) if (inf->data[i] == '\n') line++;
        for (int k = 0; k < NITEMS && i + k < inf->size; k++) flags[k] = inf->data[i + k] == '0' ? '0' : '1';
    }
    char e[120];
    rp_create_typed("Undo: Restore Operation", "Undo", e, sizeof e);
    int done = 0;
    for (int i = 0; i < NITEMS; i++) {
        char nm[8]; snprintf(nm, sizeof nm, "I%d", i);
        vnode_t *saved = vfs_lookup_child(d, nm);
        vnode_t *cur = vfs_resolve(items[i], NULL);
        if (!saved && flags[i] == '1') continue;               /* not in the point (damaged): leave it */
        if (cur) vfs_delete(cur);
        if (!saved) continue;                                   /* it did not exist then */
        char par[300]; path_dirname(items[i], par, sizeof par);
        vnode_t *pd = vfs_mkdir_p(par);
        if (pd && vfs_copy(saved, pd, path_basename(items[i]))) done++;
    }
    styles_load();
    settings_load();
    registry_reload();
    klog("restore: restored restore point %d (%d items)", num, done);
    if (!done) { strlcpy(err, "Nothing could be restored.", cap); return false; }
    return true;
}

/* ---------------- the wizard ---------------- */
enum { PG_WELCOME, PG_CHOOSE, PG_CONFIRM, PG_CREATE, PG_DONE };
typedef struct { int page; bool create; rp_t l[RP_LIST]; int n, sel, scroll; char desc[96]; char msg[300]; } rs_t;
static window_t *rs_win;
static void rs_cell(void *ctx, int row, int col, char *buf, int cap) {
    rs_t *r = ctx; rp_t *p = &r->l[row];
    if (col == 0) strlcpy(buf, p->date, cap);
    else if (col == 1) strlcpy(buf, p->desc, cap);
    else if (col == 2) strlcpy(buf, p->type, cap);
    else adm_size(p->bytes, buf, cap);
}
static int rs_icon(void *ctx, int row) { (void)ctx; (void)row; return ICON_RESTART; }
static void restart_answer(void *ctx, int r) { (void)ctx; if (r == IDYES) shell_power_action((void *)1); }
static void del_answer(void *ctx, int r) {
    if (r != IDYES || !rs_win || !wm_alive(rs_win)) return;
    rs_t *s = rs_win->data;
    rp_delete((int)(intptr_t)ctx);
    s->n = rp_list(s->l, RP_LIST); s->sel = -1;
    rs_win->dirty = true;
}
static void rs_paint(window_t *w) {
    rs_t *r = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    int side = 150;
    gradient_v(c, 0, 0, side, c->h - 50, HEX(0x2A5AB8), HEX(0x6A9AE8));
    draw_icon(c, ICON_RESTART, 48, side / 2 - 24, 24);
    draw_text_centered(c, FONT_UI_BOLD, R(0, 80, side, 18), "System Restore", WHITE);
    hline(c, 0, c->h - 50, c->w, T.face_dark);
    int x = side + 20, cw = c->w - x - 20, y = 20;
    bool back = false, next = false, finish = false;
    if (policy_on("pol_nosr")) {
        draw_text(c, FONT_LARGE_BOLD, x, y, "System Restore is turned off", T.link_head);
        draw_text_wrapped(c, FONT_UI, x, y + 40, cw, "Group Policy has turned System Restore off on this computer (Local Group Policy Editor > Computer Configuration > Administrative Templates > System > System Restore).", T.text, 2);
        if (ui_button_ex(w, R(c->w - 90, c->h - 36, 78, 24), "Close", true, true)) wm_destroy(w);
        return;
    }
    switch (r->page) {
    case PG_WELCOME:
        draw_text(c, FONT_LARGE_BOLD, x, y, "Welcome to System Restore", T.link_head);
        y += draw_text_wrapped(c, FONT_UI, x, y + 36, cw, "System Restore puts your computer's settings back to how they were at an earlier time, called a restore point: the visual style and other settings, the registry, the Start menu, the scheduled tasks and the hardware profile. Your documents, e-mail and other files are not changed or deleted.\n\n" OS_NAME " makes a restore point each day you log on, and before you import a registry file. You can also make one yourself.", T.text, 2) + 56;
        if (ui_radio(w, x, y, "Restore my computer to an earlier time", !r->create)) r->create = false;
        if (ui_radio(w, x, y + 26, "Create a restore point", r->create)) r->create = true;
        next = true;
        break;
    case PG_CHOOSE: {
        draw_text(c, FONT_LARGE_BOLD, x, y, "Select a restore point", T.link_head);
        draw_text_wrapped(c, FONT_UI, x, y + 34, cw, "Choose the restore point to go back to. The newest is at the top.", T.text, 2);
        static const adm_col_t cols[] = { { "Date and Time", 130 }, { "Description", 200 }, { "Type", 70 }, { "Size", 0 } };
        int e = adm_table(w, R(x, y + 60, cw, c->h - 50 - y - 110), cols, 4, r->n, rs_cell, rs_icon, r, &r->sel, &r->scroll);
        if (!r->n) draw_text(c, FONT_UI, x + 12, y + 92, "There are no restore points yet.", T.gray_text);
        if (e == ADM_ACTIVATE && r->sel >= 0) r->page = PG_CONFIRM;
        if (ui_button_ex(w, R(x, c->h - 86, 140, 24), "Delete restore point", r->sel >= 0, false)) {
            char m[200]; snprintf(m, sizeof m, "Delete the restore point \"%s\" of %s?", r->l[r->sel].desc, r->l[r->sel].date);
            msgbox("System Restore", m, MBI_QUESTION, MBX_YESNO, del_answer, (void *)(intptr_t)r->l[r->sel].num);
        }
        back = true; next = true;
        break;
    }
    case PG_CONFIRM: {
        rp_t *p = &r->l[r->sel];
        draw_text(c, FONT_LARGE_BOLD, x, y, "Confirm your restore point", T.link_head);
        char b[300]; snprintf(b, sizeof b, "Your computer's settings will be restored to:\n\n%s  -  %s", p->date, p->desc);
        y += draw_text_wrapped(c, FONT_UI, x, y + 36, cw, b, T.text, 2) + 50;
        draw_text(c, FONT_UI_BOLD, x, y, "What is restored:", T.text); y += 20;
        for (int i = 0; i < NITEMS; i++) { draw_text(c, FONT_UI, x + 12, y, item_names[i], T.text); y += 17; }
        y += 8;
        draw_text_wrapped(c, FONT_UI, x, y, cw, system_volume ? "A restore point of the settings as they are now is made first, so you can undo this. Restart afterwards so that every program uses the restored settings."
                                                             : "This is the live session: the settings are restored in memory and last until you restart.", T.gray_text, 2);
        back = true; finish = true;
        break;
    }
    case PG_CREATE:
        draw_text(c, FONT_LARGE_BOLD, x, y, "Create a restore point", T.link_head);
        draw_text_wrapped(c, FONT_UI, x, y + 36, cw, "Type a description that helps you recognise this restore point later. The date and time are added for you.", T.text, 2);
        draw_text(c, FONT_UI, x, y + 90, "Restore point description:", T.text);
        if (!w->ui.focus) w->ui.focus = 1;                   /* the text box: the page's first widget */
        ui_textbox(w, R(x, y + 108, cw, 22), r->desc, sizeof r->desc);
        back = true; finish = true;
        break;
    default:
        draw_text(c, FONT_LARGE_BOLD, x, y, r->create ? "Restore point created" : "Restoration complete", T.link_head);
        draw_text_wrapped(c, FONT_UI, x, y + 40, cw, r->msg, T.text, 2);
        if (ui_button_ex(w, R(c->w - 90, c->h - 36, 78, 24), "Close", true, true)) { wm_destroy(w); return; }
        return;
    }
    if (ui_button(w, R(c->w - 90, c->h - 36, 78, 24), "Cancel")) { wm_destroy(w); return; }
    bool can_next = r->page == PG_WELCOME || (r->page == PG_CHOOSE && r->sel >= 0 && r->sel < r->n);
    if (next && ui_button_ex(w, R(c->w - 176, c->h - 36, 78, 24), "Next >", can_next, true) && can_next) {
        if (r->page == PG_WELCOME) { if (r->create) { r->page = PG_CREATE; w->ui.focus = 0; } else { r->n = rp_list(r->l, RP_LIST); r->sel = r->n ? 0 : -1; r->page = PG_CHOOSE; } }
        else r->page = PG_CONFIRM;
        w->dirty = true;
    }
    bool can_finish = r->page != PG_CREATE || r->desc[0];
    if (finish && ui_button_ex(w, R(c->w - 176, c->h - 36, 78, 24), r->page == PG_CREATE ? "Create" : "Finish", can_finish, true) && can_finish) {
        char err[160];
        if (r->page == PG_CREATE) {
            if (restore_point_create(r->desc, err, sizeof err)) { char d[20]; adm_now(d, sizeof d); snprintf(r->msg, sizeof r->msg, "The restore point \"%s\" was created on %s.", r->desc, d); r->page = PG_DONE; }
            else msgbox("System Restore", err, MBI_ERROR, MBX_OK, NULL, NULL);
        } else {
            if (rp_restore(r->l[r->sel].num, err, sizeof err)) {
                snprintf(r->msg, sizeof r->msg, "Your computer's settings were restored to %s (%s).%s", r->l[r->sel].date, r->l[r->sel].desc,
                         system_volume ? "\n\nTo undo this, run System Restore again and choose \"Undo: Restore Operation\"." : "");
                r->page = PG_DONE;
                wm_redraw_all();
                if (system_volume) msgbox("System Restore", "Restart the computer now so that every program uses the restored settings?", MBI_QUESTION, MBX_YESNO, restart_answer, NULL);
            } else msgbox("System Restore", err, MBI_ERROR, MBX_OK, NULL, NULL);
        }
        w->dirty = true;
    }
    if (back && ui_button(w, R(c->w - 258, c->h - 36, 78, 24), "< Back")) { r->page = r->page == PG_CONFIRM ? PG_CHOOSE : PG_WELCOME; w->dirty = true; }
}
static void rs_destroy(window_t *w) { kfree(w->data); rs_win = NULL; }
void rstrui_open(void) {
    if (rs_win && wm_alive(rs_win)) { wm_focus(rs_win); return; }
    rs_t *r = kzalloc(sizeof *r);
    if (!r) return;
    r->sel = -1;
    window_t *w = wm_create("System Restore", -1, -1, 640, 460, WF_NO_MAX);
    w->data = r; w->paint = rs_paint; w->destroy = rs_destroy; w->icon = ICON_RESTART;
    wm_center(w);
    rs_win = w;
}
