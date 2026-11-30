/* Local Group Policy Editor (gpedit.msc). Policies are kept in the settings (C:\WRLD\wrld.ini)
 * as pol_* = 1 (Enabled), 0 (Disabled) or nothing (Not Configured); the places they guard
 * call policy_on() / policy_blocked(). */
#include "admin.h"

typedef struct { const char *key; int node; const char *name, *help; } pol_t;
typedef struct { const char *label; int depth, icon; } gnode_t;

static const gnode_t gnodes[] = {
    { "Local Computer Policy", 0, ICON_COMPUTER },
    { "Computer Configuration", 1, ICON_COMPUTER },
    { "Administrative Templates", 2, ICON_FOLDER },
    { "System", 3, ICON_FOLDER },
    { "System Restore", 4, ICON_FOLDER },
    { OS_NAME " Components", 3, ICON_FOLDER },
    { "Task Scheduler", 4, ICON_FOLDER },
    { "User Configuration", 1, ICON_CP_USERS },
    { "Administrative Templates", 2, ICON_FOLDER },
    { "Start Menu and Taskbar", 3, ICON_FOLDER },
    { "Control Panel", 3, ICON_FOLDER },
    { "System", 3, ICON_FOLDER },
    { "Ctrl+Alt+Del Options", 4, ICON_FOLDER },
};
#define NGNODES ((int)ARRAY_LEN(gnodes))

static const pol_t pols[] = {
    { "pol_nostartup", 3, "Do not run startup programs at log on",
      "When enabled, the shortcuts in the Startup folder of the Start menu and the \"At log on\" tasks of the Task Scheduler are not run when you log on.\n\nWhen disabled or not configured, they run each time you log on." },
    { "pol_nosr", 4, "Turn off System Restore",
      "When enabled, System Restore is turned off: no restore points are created and the System Restore program cannot be used. Restore points made earlier are kept.\n\nWhen disabled or not configured, System Restore works normally." },
    { "pol_noschtasks", 6, "Prohibit running scheduled tasks",
      "When enabled, the Task Scheduler does not start any task, at its time or by hand.\n\nWhen disabled or not configured, tasks run as scheduled." },
    { "pol_noschcreate", 6, "Prohibit New Task Creation",
      "When enabled, new tasks cannot be created in the Task Scheduler. Existing tasks still run.\n\nWhen disabled or not configured, users can create tasks." },
    { "pol_norun", 9, "Remove Run menu from Start Menu",
      "When enabled, the Run dialog box (Win+R, Start > Run) cannot be opened.\n\nWhen disabled or not configured, the Run dialog box is available." },
    { "pol_noshutdown", 9, "Remove and prevent access to the Shut Down command",
      "When enabled, the Turn Off Computer dialog cannot be opened from the Start menu.\n\nWhen disabled or not configured, users can shut down and restart." },
    { "pol_nocontrolpanel", 10, "Prohibit access to Control Panel",
      "When enabled, Control Panel and its pages cannot be opened.\n\nWhen disabled or not configured, Control Panel is available." },
    { "pol_nocmd", 11, "Prevent access to the command prompt",
      "When enabled, the interactive Command Prompt cannot be opened. Scripts that are opened directly (.sh files) still run.\n\nWhen disabled or not configured, the Command Prompt is available." },
    { "pol_noregedit", 11, "Prevent access to registry editing tools",
      "When enabled, the Registry Editor cannot be opened and .reg files cannot be imported.\n\nWhen disabled or not configured, the Registry Editor is available." },
    { "pol_notaskmgr", 12, "Remove Task Manager",
      "When enabled, Task Manager cannot be started (Ctrl+Shift+Esc, the taskbar or Run).\n\nWhen disabled or not configured, Task Manager is available." },
};
#define NPOLS ((int)ARRAY_LEN(pols))

static int pol_state(int i) {
    const char *v = settings_get(pols[i].key);
    return !v || !*v ? 0 : v[0] == '1' ? 1 : 2;           /* 0 not configured, 1 enabled, 2 disabled */
}
static const char *state_name(int s) { return s == 1 ? "Enabled" : s == 2 ? "Disabled" : "Not Configured"; }

bool policy_on(const char *key) {
    const char *v = settings_get(key);
    return v && v[0] == '1';
}
bool policy_blocked(const char *key) {
    if (!policy_on(key)) return false;
    msgbox("Restrictions", "This operation has been cancelled due to restrictions in effect on this computer. Please contact your system administrator.", MBI_ERROR, MBX_OK, NULL, NULL);
    return true;
}

/* ---------------- one policy's dialog ---------------- */
typedef struct { int pol, state; window_t *main; } pedit_t;
static window_t *gp_win;
static void pedit_apply(pedit_t *p) {
    settings_set(pols[p->pol].key, p->state == 1 ? "1" : p->state == 2 ? "0" : "");
    settings_save();
    if (gp_win && wm_alive(gp_win)) gp_win->dirty = true;
}
static void pedit_paint(window_t *w) {
    pedit_t *p = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    const pol_t *pl = &pols[p->pol];
    draw_icon(c, ICON_LOCK, 32, 12, 10);
    draw_text_wrapped(c, FONT_UI_BOLD, 54, 12, c->w - 66, pl->name, T.text, 2);
    hline(c, 10, 50, c->w - 20, T.face_dark);
    static const int order[3] = { 0, 1, 2 };
    for (int k = 0; k < 3; k++) {
        int s = order[k];
        if (ui_radio(w, 16, 64 + k * 24, state_name(s), p->state == s)) p->state = s;
    }
    draw_text(c, FONT_UI, 16, 150, "Supported on:", T.gray_text);
    draw_text_wrapped(c, FONT_UI, 16, 168, 150, OS_NAME " " OS_VERSION, T.text, 2);
    draw_text(c, FONT_UI, 180, 64, "Help:", T.gray_text);
    rect_t hb = R(180, 82, c->w - 192, c->h - 130);
    draw_sunken_box(c, hb, T.window_bg);
    rect_t old = canvas_push_clip(c, R(hb.x + 2, hb.y + 2, hb.w - 4, hb.h - 4));
    draw_text_wrapped(c, FONT_UI, hb.x + 8, hb.y + 6, hb.w - 16, pl->help, T.text, 2);
    c->clip = old;
    int by = c->h - 36;
    if (ui_button_ex(w, R(c->w - 258, by, 78, 24), "OK", true, true)) { pedit_apply(p); wm_destroy(w); return; }
    if (ui_button(w, R(c->w - 172, by, 78, 24), "Cancel")) { wm_destroy(w); return; }
    if (ui_button(w, R(c->w - 86, by, 78, 24), "Apply")) pedit_apply(p);
}
static void pedit_free(window_t *w) { kfree(w->data); }
static void pedit_open(int i) {
    window_t *w = wm_create(pols[i].name, -1, -1, 600, 380, WF_NO_MAX | WF_NO_MIN);
    pedit_t *p = kzalloc(sizeof *p);
    p->pol = i; p->state = pol_state(i);
    w->data = p; w->paint = pedit_paint; w->destroy = pedit_free; w->icon = ICON_LOCK;
    wm_center(w);
}

/* ---------------- the main window ---------------- */
typedef struct {
    bool open[NGNODES];
    adm_node_t vis[NGNODES]; int nvis, tsel, tscroll;
    int rows[NPOLS], nrows, lsel, lscroll;
} gp_t;

static void gp_build(gp_t *g) {
    int hide = 1 << 30;
    g->nvis = 0;
    for (int i = 0; i < NGNODES; i++) {
        if (gnodes[i].depth > hide) continue;
        hide = 1 << 30;
        adm_node_t *n = &g->vis[g->nvis++];
        strlcpy(n->label, gnodes[i].label, sizeof n->label);
        n->depth = gnodes[i].depth; n->icon = gnodes[i].icon; n->tag = i;
        n->kids = i + 1 < NGNODES && gnodes[i + 1].depth > gnodes[i].depth;
        n->open = g->open[i];
        if (n->kids && !n->open) hide = gnodes[i].depth;
    }
}
static void gp_rows(gp_t *g) {
    g->nrows = 0;
    int node = g->tsel >= 0 && g->tsel < g->nvis ? g->vis[g->tsel].tag : -1;
    for (int i = 0; i < NPOLS; i++) if (pols[i].node == node) g->rows[g->nrows++] = i;
}
static void gp_cell(void *ctx, int row, int col, char *buf, int cap) {
    gp_t *g = ctx; int i = g->rows[row];
    strlcpy(buf, col == 0 ? pols[i].name : state_name(pol_state(i)), cap);
}
static int gp_icon(void *ctx, int row) { (void)ctx; (void)row; return ICON_LOCK; }
static void gp_menu_cb(void *ctx, int id) {
    window_t *w = ctx;
    if (!wm_alive(w)) return;
    gp_t *g = w->data;
    if (g->lsel < 0 || g->lsel >= g->nrows) return;
    int i = g->rows[g->lsel];
    if (id == 1) pedit_open(i);
    else { settings_set(pols[i].key, id == 2 ? "1" : id == 3 ? "0" : ""); settings_save(); }
    w->dirty = true;
}
static void gp_paint(window_t *w) {
    gp_t *g = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    adm_header(c, R(0, 0, c->w, 52), ICON_LOCK, "Local Group Policy Editor", "Policies that restrict what can be done on this computer");
    int tw = MAX(220, c->w * 34 / 100);
    int ev = adm_tree(w, R(6, 58, tw, c->h - 64 - 22), g->vis, g->nvis, &g->tsel, &g->tscroll);
    if (ev == ADM_TOGGLE && g->tsel >= 0) { int t = g->vis[g->tsel].tag; g->open[t] = !g->open[t]; gp_build(g); }
    gp_rows(g);
    rect_t lr = R(12 + tw, 58, c->w - tw - 18, c->h - 64 - 22);
    if (g->nrows) {
        static const adm_col_t cols[] = { { "Setting", 360 }, { "State", 0 } };
        int e = adm_table(w, lr, cols, 2, g->nrows, gp_cell, gp_icon, g, &g->lsel, &g->lscroll);
        if (e == ADM_ACTIVATE && g->lsel >= 0) pedit_open(g->rows[g->lsel]);
        if (e == ADM_CONTEXT && g->lsel >= 0) {
            static const menu_item_t mi[] = { { "Edit...", 1, 0 }, { "-", 0, 0 }, { "Enabled", 2, 0 }, { "Disabled", 3, 0 }, { "Not Configured", 4, 0 } };
            int x, y; adm_mouse_screen(w, &x, &y);
            popup_menu(x, y, mi, ARRAY_LEN(mi), gp_menu_cb, w);
        }
    } else {
        draw_sunken_box(c, lr, T.window_bg);
        draw_text_wrapped(c, FONT_UI, lr.x + 14, lr.y + 14, lr.w - 28, "Select a folder in the tree to see its settings. Double-click a setting to change it.", T.gray_text, 2);
    }
    hline(c, 0, c->h - 22, c->w, T.face_dark);
    int on = 0; for (int i = 0; i < NPOLS; i++) if (pol_state(i)) on++;
    char st[96]; snprintf(st, sizeof st, "%d setting(s)   %d configured of %d", g->nrows, on, NPOLS);
    draw_text(c, FONT_UI, 8, c->h - 18, st, T.text);
}
static void gp_destroy(window_t *w) { kfree(w->data); gp_win = NULL; }
void gpedit_open(void) {
    if (gp_win && wm_alive(gp_win)) { wm_focus(gp_win); return; }
    window_t *w = wm_create("Local Group Policy Editor", -1, -1, MIN(820, SCREEN_W - 40), MIN(520, SCREEN_H - 80), WF_RESIZABLE);
    gp_t *g = kzalloc(sizeof *g);
    for (int i = 0; i < NGNODES; i++) g->open[i] = true;
    g->tsel = 3; g->lsel = -1;
    gp_build(g);
    w->data = g; w->paint = gp_paint; w->destroy = gp_destroy; w->icon = ICON_LOCK; w->min_w = 600; w->min_h = 360;
    gp_win = w;
}
