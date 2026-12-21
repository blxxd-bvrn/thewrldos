/* System Configuration (msconfig): how the computer starts (normal, diagnostic or selective
 * startup), the installed system's boot menu (C:\boot\limine\limine.conf: default entry and
 * timeout), the running tasks, the Startup folder's programs, and a list of system tools. */
#include "admin.h"

#define STARTUP_DIR USER_HOME "\\Start Menu\\Programs\\Startup"
#define STARTUP_OFF "C:\\WRLD\\Startup Disabled"
#define LIMINE_CFG "C:\\boot\\limine\\limine.conf"
enum { TAB_GENERAL, TAB_BOOT, TAB_SERVICES, TAB_STARTUP, TAB_TOOLS, TAB_N };
static const char *tab_names[TAB_N] = { "General", "Boot", "Services", "Startup", "Tools" };

typedef struct { char name[96], cmd[200], path[300]; bool on; } sitem_t;
typedef struct {
    int tab;
    int mode; bool load_startup, run_tasks;            /* 0 normal, 1 diagnostic, 2 selective */
    char entries[8][96]; int nentries, def, bsel; char timeout[8]; bool have_boot;
    int ssel, sscroll;
    sitem_t items[48]; int nitems, isel, iscroll;
    int tsel, tscroll;
    bool changed, boot_changed;
} mc_t;
static window_t *mc_win;

static void mc_load(mc_t *m) {
    const char *a = settings_get("msc_startup"), *b = settings_get("msc_sched"), *md = settings_get("msc_mode");
    m->load_startup = !(a && a[0] == '0');
    m->run_tasks = !(b && b[0] == '0');
    m->mode = md ? CLAMP(atoi(md), 0, 2) : (m->load_startup && m->run_tasks ? 0 : 2);
    /* the boot menu */
    m->nentries = 0; m->def = 0; strcpy(m->timeout, "4"); m->have_boot = false;
    uint32_t len = 0;
    char *cfg = system_volume ? (char *)vfs_read_file(LIMINE_CFG, &len) : NULL;
    if (cfg) {
        m->have_boot = true;
        int def_idx = -1;
        char def_path[96] = "";
        bool in_global = true;
        for (char *p = cfg; p && *p; ) {
            char *e = strchr(p, '\n'); if (e) *e = 0;
            size_t l = strlen(p); while (l && (p[l - 1] == '\r' || p[l - 1] == ' ' || p[l - 1] == '\t')) p[--l] = 0;
            char *s = p; while (*s == ' ' || *s == '\t') s++;
            if (*s == '/') {
                in_global = false;
                if (s[1] != '/' && s[1] && m->nentries < 8) strlcpy(m->entries[m->nentries++], s + 1, 96);
            } else if (in_global && !strncasecmp(s, "timeout:", 8)) {
                char *v = s + 8; while (*v == ' ' || *v == '\t') v++;
                strlcpy(m->timeout, v, sizeof m->timeout);
            } else if (in_global && !strncasecmp(s, "default_entry:", 14)) {
                char *v = s + 14; while (*v == ' ' || *v == '\t') v++;
                if (*v >= '0' && *v <= '9') def_idx = atoi(v) - 1;
                else strlcpy(def_path, v, sizeof def_path);
            }
            p = e ? e + 1 : NULL;
        }
        kfree(cfg);
        if (def_path[0]) {
            for (int i = 0; i < m->nentries; i++) if (!strcmp(m->entries[i], def_path)) { def_idx = i; break; }
        }
        if (def_idx >= 0 && def_idx < m->nentries) m->def = def_idx;
        else if (m->def < 0 || m->def >= m->nentries) m->def = 0;
    }
    m->bsel = m->def;
}
static void scan_dir(mc_t *m, const char *dir, bool on) {
    vnode_t *d = vfs_resolve(dir, NULL);
    for (vnode_t *k = d && d->dir ? d->child : NULL; k && m->nitems < (int)ARRAY_LEN(m->items); k = k->next) {
        if (k->dir || !strcasecmp(k->name, "desktop.ini")) continue;
        sitem_t *s = &m->items[m->nitems++];
        strlcpy(s->name, k->name, sizeof s->name);
        char *dot = strrchr(s->name, '.'); if (dot && !strcasecmp(dot, ".lnk")) *dot = 0;
        vfs_path(k, s->path, sizeof s->path);
        s->cmd[0] = 0;
        if (str_ends_with_ci(k->name, ".lnk") && k->data) {
            int l = MIN((int)k->size, (int)sizeof s->cmd - 1); memcpy(s->cmd, k->data, l); s->cmd[l] = 0;
            char *nl = strpbrk(s->cmd, "\r\n"); if (nl) *nl = 0;
        } else strlcpy(s->cmd, s->path, sizeof s->cmd);
        s->on = on;
    }
}
static void mc_items(mc_t *m) { m->nitems = 0; vfs_mkdir_p(STARTUP_DIR); scan_dir(m, STARTUP_DIR, true); scan_dir(m, STARTUP_OFF, false); }
static bool set_item(mc_t *m, int i, bool on) {
    if (i < 0 || i >= m->nitems || m->items[i].on == on) return false;
    vnode_t *n = vfs_resolve(m->items[i].path, NULL);
    vnode_t *to = vfs_mkdir_p(on ? STARTUP_DIR : STARTUP_OFF);
    if (!n || !to || vfs_lookup_child(to, n->name) || !vfs_move(n, to)) return false;
    return true;
}
static bool mc_apply(mc_t *m) {
    bool restart = false;
    if (m->mode == 0) { m->load_startup = true; m->run_tasks = true; }
    if (m->mode == 1) { m->load_startup = false; m->run_tasks = false; }
    const char *a = settings_get("msc_startup");
    bool was = !(a && a[0] == '0');
    if (was != m->load_startup) restart = true;
    char md[4]; snprintf(md, sizeof md, "%d", m->mode);
    settings_set("msc_mode", md);
    settings_set("msc_startup", m->load_startup ? "1" : "0");
    settings_set("msc_sched", m->run_tasks ? "1" : "0");
    settings_save();
    if (m->boot_changed && m->have_boot) {
        uint32_t len = 0;
        char *cfg = (char *)vfs_read_file(LIMINE_CFG, &len);
        if (cfg) {
            char *out = kmalloc(len + 256), *o = out;
            int t = CLAMP(atoi(m->timeout), 0, 999);
            if (out) {
                o += sprintf(o, "timeout: %d\ndefault_entry: %d\n", t, m->def + 1);
                bool in_global = true;
                for (char *p = cfg; p && *p; ) {
                    char *e = strchr(p, '\n'); if (e) *e = 0;
                    const char *s = p; while (*s == ' ' || *s == '\t') s++;
                    if (in_global && *s == '/') in_global = false;
                    if (in_global && (!strncasecmp(s, "timeout:", 8) || !strncasecmp(s, "default_entry:", 14))) {
                        /* replaced in the two-line header above */
                    } else {
                        int l = strlen(p); memcpy(o, p, l); o += l; *o++ = '\n';
                    }
                    p = e ? e + 1 : NULL;
                }
                vfs_write_file(LIMINE_CFG, out, o - out);
                kfree(out);
                restart = true;
            }
            kfree(cfg);
        }
        m->boot_changed = false;
    }
    m->changed = false;
    return restart;
}
static void restart_answer(void *ctx, int r) { (void)ctx; if (r == IDYES) shell_power_action((void *)1); }

static void svc_cell(void *ctx, int row, int col, char *buf, int cap) {
    (void)ctx;
    int i = 0; task_t *k = task_list();
    while (k && i < row) { k = k->next; i++; }
    if (!k) return;
    static const char *kinds[] = { "System", "Shell", "Win32", "Application", "Linux" };
    static const char *states[] = { "Running", "Waiting", "Blocked", "Stopped" };
    switch (col) {
    case 0: strlcpy(buf, k->name, cap); break;
    case 1: snprintf(buf, cap, "%d", k->pid); break;
    case 2: strlcpy(buf, kinds[k->kind >= 0 && k->kind < 5 ? k->kind : 0], cap); break;
    case 3: strlcpy(buf, states[k->state >= 0 && k->state < 4 ? k->state : 0], cap); break;
    default: { uint32_t s = k->cpu_ms / 1000; snprintf(buf, cap, "%u:%02u:%02u", s / 3600, (s / 60) % 60, s % 60); }
    }
}
static void item_cell(void *ctx, int row, int col, char *buf, int cap) {
    mc_t *m = ctx; sitem_t *s = &m->items[row];
    if (col == 0) strlcpy(buf, s->name, cap);
    else if (col == 1) strlcpy(buf, s->cmd, cap);
    else if (col == 2) strlcpy(buf, s->on ? "Startup folder" : "Startup Disabled", cap);
    else strlcpy(buf, s->on ? "Enabled" : "Disabled", cap);
}
static const struct { const char *name, *desc, *cmd; } tools[] = {
    { "About " OS_NAME, "Version information", "winver" },
    { "System Information", "Edition, processor and memory", "control system" },
    { "Computer Management", "Devices, disks, events and services", "compmgmt" },
    { "Registry Editor", "Change the registry", "regedit" },
    { "Task Scheduler", "Programs that start by themselves", "taskschd" },
    { "Disk Management", "Disks, partitions and volumes", "diskmgmt" },
    { "Disk Cleanup", "Free space on the disk", "cleanmgr" },
    { "Disk Defragmenter", "Put the pieces of files together", "defrag" },
    { "Local Group Policy Editor", "Restrict what can be done", "gpedit" },
    { "Windows Memory Diagnostic", "Check the memory for problems", "mdsched" },
    { "System Restore", "Restore earlier settings", "rstrui" },
    { "Task Manager", "Programs, processes and performance", "taskmgr" },
    { "Command Prompt", "A shell with administration commands", "cmd" },
    { "Device Manager", "Hardware and drivers", "control devices" },
    { "WRLD Security Center", "Firewall and protection", "security" },
};
static void tool_cell(void *ctx, int row, int col, char *buf, int cap) { (void)ctx; strlcpy(buf, col == 0 ? tools[row].name : col == 1 ? tools[row].desc : tools[row].cmd, cap); }

static void mc_paint(window_t *w) {
    mc_t *m = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    int tx = 6;
    for (int i = 0; i < TAB_N; i++) { int tw = text_width(FONT_UI, tab_names[i]) + 22; if (ui_tab(w, R(tx, 6, tw, 22), tab_names[i], m->tab == i)) m->tab = i; tx += tw + 1; }
    rect_t body = R(6, 28, c->w - 12, c->h - 72);
    fill_rect(c, body.x, body.y, body.w, body.h, T.classic ? T.face : T.window_bg);
    draw_rect(c, body.x, body.y, body.w, body.h, T.face_dark);
    int x = body.x + 14, y = body.y + 14, cw = body.w - 28;
    switch (m->tab) {
    case TAB_GENERAL: {
        draw_group(c, R(x - 4, y, cw + 8, 220), "Startup selection");
        y += 22;
        if (ui_radio(w, x + 6, y, "Normal startup", m->mode == 0)) { m->mode = 0; m->changed = true; }
        draw_text(c, FONT_SMALL, x + 26, y + 18, "Run the Startup folder's programs and the scheduled tasks", T.gray_text);
        y += 42;
        if (ui_radio(w, x + 6, y, "Diagnostic startup", m->mode == 1)) { m->mode = 1; m->changed = true; }
        draw_text(c, FONT_SMALL, x + 26, y + 18, "Start with nothing extra: no startup programs, no scheduled tasks", T.gray_text);
        y += 42;
        if (ui_radio(w, x + 6, y, "Selective startup", m->mode == 2)) { m->mode = 2; m->changed = true; }
        y += 24;
        bool sel = m->mode == 2;
        bool a = sel ? m->load_startup : m->mode == 0, b = sel ? m->run_tasks : m->mode == 0;
        if (ui_checkbox(w, x + 30, y, "Load startup items", &a) && sel) { m->load_startup = a; m->changed = true; }
        if (ui_checkbox(w, x + 30, y + 22, "Run scheduled tasks", &b) && sel) { m->run_tasks = b; m->changed = true; }
        draw_text_wrapped(c, FONT_UI, x, body.y + 14 + 232, cw, boot_safe_mode ? "This session started in safe mode (WRLD Classic style)." : boot_verbose ? "This session started with a verbose boot." : "This session started normally.", T.gray_text, 2);
        break;
    }
    case TAB_BOOT:
        if (!m->have_boot) {
            draw_text_wrapped(c, FONT_UI, x, y, cw, system_volume ? "The boot menu (C:\\boot\\limine\\limine.conf) was not found on the system disk."
                                                             : "This is the live session from the CD. Its boot menu is on the CD and cannot be changed. Install " OS_NAME " to a hard disk to choose how it starts.", T.text, 2);
            break;
        }
        draw_text(c, FONT_UI, x, y, "Boot menu entries (C:\\boot\\limine\\limine.conf):", T.text);
        {
            const char *names[8]; char lab[8][120];
            for (int i = 0; i < m->nentries; i++) { snprintf(lab[i], sizeof lab[i], "%s%s", m->entries[i], i == m->def ? "  (Default)" : ""); names[i] = lab[i]; }
            int sc = 0;
            ui_list(w, R(x, y + 20, cw, 110), names, m->nentries, &m->bsel, &sc);
        }
        y += 140;
        if (ui_button_ex(w, R(x, y, 110, 24), "Set as default", m->bsel >= 0 && m->bsel != m->def, false)) { m->def = m->bsel; m->boot_changed = m->changed = true; }
        draw_text(c, FONT_UI, x + 200, y + 4, "Timeout:", T.text);
        { char was[8]; strlcpy(was, m->timeout, sizeof was); ui_textbox(w, R(x + 260, y, 60, 22), m->timeout, sizeof m->timeout); if (strcmp(was, m->timeout)) m->boot_changed = m->changed = true; }
        draw_text(c, FONT_UI, x + 326, y + 4, "seconds", T.text);
        y += 40;
        draw_text_wrapped(c, FONT_UI, x, y, cw, "The default entry starts when nobody chooses within the timeout. The entries for verbose boot and safe mode stay in the menu.", T.gray_text, 2);
        break;
    case TAB_SERVICES: {
        static const adm_col_t cols[] = { { "Task", 220 }, { "PID", 60 }, { "Kind", 100 }, { "Status", 90 }, { "CPU time", 0 } };
        adm_table(w, R(x - 6, y - 6, cw + 12, body.h - 52), cols, 5, task_count(), svc_cell, NULL, NULL, &m->ssel, &m->sscroll);
        task_t *sel = NULL; { int i = 0; for (task_t *k = task_list(); k; k = k->next, i++) if (i == m->ssel) sel = k; }
        bool can = sel && sel->pid > 0 && sel != task_current();
        if (ui_button_ex(w, R(body.x + body.w - 110, body.y + body.h - 34, 100, 24), "End task", can, false) && can) { task_kill(sel->pid); m->ssel = -1; }
        draw_text(c, FONT_UI, x, body.y + body.h - 30, "The kernel's tasks: drivers, services, programs and shells.", T.gray_text);
        break;
    }
    case TAB_STARTUP: {
        static const adm_col_t cols[] = { { "Startup Item", 160 }, { "Command", 260 }, { "Location", 120 }, { "Status", 0 } };
        int e = adm_table(w, R(x - 6, y - 6, cw + 12, body.h - 52), cols, 4, m->nitems, item_cell, NULL, m, &m->isel, &m->iscroll);
        bool has = m->isel >= 0 && m->isel < m->nitems;
        if (e == ADM_ACTIVATE && has) { set_item(m, m->isel, !m->items[m->isel].on); mc_items(m); }
        int by = body.y + body.h - 34, bx = x - 6;
        if (ui_button_ex(w, R(bx, by, 80, 24), "Enable", has && !m->items[m->isel].on, false)) { set_item(m, m->isel, true); mc_items(m); } bx += 86;
        if (ui_button_ex(w, R(bx, by, 80, 24), "Disable", has && m->items[m->isel].on, false)) { set_item(m, m->isel, false); mc_items(m); } bx += 86;
        if (ui_button(w, R(bx, by, 90, 24), "Enable all")) { for (int i = 0; i < m->nitems; i++) set_item(m, i, true); mc_items(m); } bx += 96;
        if (ui_button(w, R(bx, by, 90, 24), "Disable all")) { for (int i = 0; i < m->nitems; i++) set_item(m, i, false); mc_items(m); } bx += 96;
        if (ui_button(w, R(bx, by, 150, 24), "Open Startup folder")) explorer_open(STARTUP_DIR);
        if (!m->nitems) draw_text_wrapped(c, FONT_UI, x + 6, y + 30, cw - 12, "There are no startup programs. Put a shortcut in the Startup folder of the Start menu to start a program each time you log on.", T.gray_text, 2);
        break;
    }
    default: {
        static const adm_col_t cols[] = { { "Tool Name", 200 }, { "Description", 250 }, { "Command", 0 } };
        int e = adm_table(w, R(x - 6, y - 6, cw + 12, body.h - 52), cols, 3, ARRAY_LEN(tools), tool_cell, NULL, NULL, &m->tsel, &m->tscroll);
        bool has = m->tsel >= 0 && m->tsel < (int)ARRAY_LEN(tools);
        if (has) { char b[260]; snprintf(b, sizeof b, "Selected command: %s", tools[m->tsel].cmd); draw_text_ellipsis(c, FONT_UI, x, body.y + body.h - 30, cw - 110, b, T.gray_text); }
        if ((ui_button_ex(w, R(body.x + body.w - 110, body.y + body.h - 34, 100, 24), "Launch", has, false) || e == ADM_ACTIVATE) && has) shell_execute(tools[m->tsel].cmd, NULL);
    }
    }
    int by = c->h - 36;
    if (ui_button_ex(w, R(c->w - 258, by, 78, 24), "OK", true, true)) {
        bool r = m->changed && mc_apply(m);
        wm_destroy(w);
        if (r) msgbox("System Configuration", "You may need to restart your computer to apply these changes.\n\nRestart now?", MBI_QUESTION, MBX_YESNO, restart_answer, NULL);
        return;
    }
    if (ui_button(w, R(c->w - 172, by, 78, 24), "Cancel")) { wm_destroy(w); return; }
    if (ui_button_ex(w, R(c->w - 86, by, 78, 24), "Apply", m->changed, false)) mc_apply(m);
}
static void mc_tick(window_t *w) { mc_t *m = w->data; if (m->tab == TAB_SERVICES) w->dirty = true; }
static void mc_destroy(window_t *w) { kfree(w->data); mc_win = NULL; }
void msconfig_open(void) {
    if (mc_win && wm_alive(mc_win)) { wm_focus(mc_win); return; }
    mc_t *m = kzalloc(sizeof *m);
    if (!m) return;
    m->ssel = m->isel = m->tsel = -1;
    mc_load(m);
    mc_items(m);
    window_t *w = wm_create("System Configuration", -1, -1, 640, 470, WF_NO_MAX);
    w->data = m; w->paint = mc_paint; w->destroy = mc_destroy; w->icon = ICON_CP_SYSTEM;
    wm_set_timer(w, 1000, mc_tick);
    wm_center(w);
    mc_win = w;
}
