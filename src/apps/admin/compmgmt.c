/* Computer Management (compmgmt.msc): one window over the system tools, as in Windows: the
 * Task Scheduler's tasks, the event log (the kernel log), performance, the devices, the
 * volumes and the running tasks (services), each with a way to the full tool. */
#include "admin.h"
#include "devmgr.h"

enum { N_ROOT, N_SYSTOOLS, N_SCHED, N_EVENTS, N_PERF, N_DEVICES, N_STORAGE, N_DISKS, N_SVCAPPS, N_SERVICES, N_COUNT };
static const struct { const char *label; int depth, icon; const char *desc; } cnodes[N_COUNT] = {
    { "Computer Management (Local)", 0, ICON_COMPUTER, "Manage this computer's tools, storage and services" },
    { "System Tools", 1, ICON_CP_SYSTEM, "Tools for watching and changing the system" },
    { "Task Scheduler", 2, ICON_CP_DATETIME, "Programs that start by themselves" },
    { "Event Viewer", 2, ICON_TEXT_FILE, "What the system recorded since it started" },
    { "Performance", 2, ICON_TASKMGR, "Processor and memory use" },
    { "Device Manager", 2, ICON_CP_DEVICES, "Hardware and the drivers that run it" },
    { "Storage", 1, ICON_DRIVE, "Disks and volumes" },
    { "Disk Management", 2, ICON_DRIVE, "Volumes, disks and partitions" },
    { "Services and Applications", 1, ICON_CP_PROGRAMS, "Running services" },
    { "Services", 2, ICON_CP_PROGRAMS, "The kernel's tasks" },
};

typedef struct {
    bool open[N_COUNT];
    adm_node_t vis[N_COUNT]; int nvis, tsel, tscroll;
    int lsel, lscroll, shown;
    char *log; uint32_t *lines; int nlines;          /* Event Viewer: a copy of the kernel log */
    adm_volume_t vols[26]; int nv;
    bool scanned;
    uint8_t cpu[60]; uint32_t last_idle, last_tick; int cpu_now;
} cm_t;
static window_t *cm_win;

static void cm_build(cm_t *m) {
    int hide = 1 << 30;
    m->nvis = 0;
    for (int i = 0; i < N_COUNT; i++) {
        if (cnodes[i].depth > hide) continue;
        hide = 1 << 30;
        adm_node_t *n = &m->vis[m->nvis++];
        strlcpy(n->label, cnodes[i].label, sizeof n->label);
        n->depth = cnodes[i].depth; n->icon = cnodes[i].icon; n->tag = i;
        n->kids = i + 1 < N_COUNT && cnodes[i + 1].depth > cnodes[i].depth;
        n->open = m->open[i];
        if (n->kids && !n->open) hide = cnodes[i].depth;
    }
}
static int cur_node(cm_t *m) { return m->tsel >= 0 && m->tsel < m->nvis ? m->vis[m->tsel].tag : N_ROOT; }
static void load_log(cm_t *m) {
    kfree(m->log); kfree(m->lines); m->log = NULL; m->lines = NULL; m->nlines = 0;
    const char *k = klog_buffer();
    if (!k) return;
    m->log = strdup(k);
    if (!m->log) return;
    int cap = 1; for (const char *p = m->log; *p; p++) if (*p == '\n') cap++;
    m->lines = kmalloc(cap * sizeof *m->lines);
    if (!m->lines) return;
    char *p = m->log;
    while (*p && m->nlines < cap) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (*p) m->lines[m->nlines++] = (uint32_t)(p - m->log);
        if (!e) break;
        p = e + 1;
    }
}
/* children of a folder node, for its list */
static int kids_of(int node, int *out) {
    int n = 0;
    for (int i = node + 1; i < N_COUNT && cnodes[i].depth > cnodes[node].depth; i++) if (cnodes[i].depth == cnodes[node].depth + 1) out[n++] = i;
    return n;
}
static void kids_cell(void *ctx, int row, int col, char *buf, int cap) {
    cm_t *m = ctx; int k[N_COUNT]; kids_of(cur_node(m), k);
    strlcpy(buf, col == 0 ? cnodes[k[row]].label : cnodes[k[row]].desc, cap);
}
static int kids_icon(void *ctx, int row) { cm_t *m = ctx; int k[N_COUNT]; kids_of(cur_node(m), k); return cnodes[k[row]].icon; }
static void sched_cell(void *ctx, int row, int col, char *buf, int cap) { (void)ctx; (void)col; sched_task_line(row, buf, cap); }
static void ev_cell(void *ctx, int row, int col, char *buf, int cap) {
    cm_t *m = ctx;
    const char *l = m->log + m->lines[m->nlines - 1 - row];          /* newest first */
    const char *colon = strchr(l, ':');
    bool src = colon && colon - l <= 16 && colon > l;
    for (const char *q = l; src && q < colon; q++) if (*q == ' ') src = false;
    if (col == 0) strlcpy(buf, strstr(l, "error") || strstr(l, "fail") || strstr(l, "cannot") ? "Warning" : "Information", cap);
    else if (col == 1) { if (src) { int n = MIN((int)(colon - l), cap - 1); memcpy(buf, l, n); buf[n] = 0; } else strlcpy(buf, "kernel", cap); }
    else strlcpy(buf, src ? colon + 1 + (colon[1] == ' ') : l, cap);
}
static int ev_icon(void *ctx, int row) { char b[16]; ev_cell(ctx, row, 0, b, sizeof b); return b[0] == 'W' ? ICON_WARNING : ICON_INFO; }
static void dev_cell(void *ctx, int row, int col, char *buf, int cap) {
    (void)ctx; device_t *d = devmgr_get(row);
    if (!d) return;
    static const char *st[] = { "Working", "Built in", "Not started", "Failed", "No driver" };
    if (col == 0) strlcpy(buf, devclass_name(d->cls), cap);
    else if (col == 1) strlcpy(buf, d->name, cap);
    else if (col == 2) strlcpy(buf, st[d->status >= 0 && d->status < 5 ? d->status : 4], cap);
    else strlcpy(buf, d->drv ? d->drv->name : "", cap);
}
static int dev_icon(void *ctx, int row) { (void)ctx; device_t *d = devmgr_get(row); return d && (d->status == DS_FAILED || d->status == DS_NO_DRIVER) ? ICON_WARNING : ICON_CP_DEVICES; }
static void vol_cell(void *ctx, int row, int col, char *buf, int cap) {
    cm_t *m = ctx; adm_volume_t *v = &m->vols[row];
    if (col == 0) snprintf(buf, cap, "%s (%c:)", v->label[0] ? v->label : "Local Disk", v->letter);
    else if (col == 1) strlcpy(buf, v->fs, cap);
    else if (col == 2) strlcpy(buf, v->status, cap);
    else if (col == 3) adm_size(v->total, buf, cap);
    else adm_size(v->free, buf, cap);
}
static void svc_cell(void *ctx, int row, int col, char *buf, int cap) {
    (void)ctx; int i = 0; task_t *k = task_list();
    while (k && i < row) { k = k->next; i++; }
    if (!k) return;
    static const char *kinds[] = { "System", "Shell", "Win32", "Application", "Linux" };
    if (col == 0) strlcpy(buf, k->name, cap);
    else if (col == 1) snprintf(buf, cap, "%d", k->pid);
    else if (col == 2) strlcpy(buf, k->state == TASK_DEAD ? "Stopped" : "Running", cap);
    else if (col == 3) strlcpy(buf, kinds[k->kind >= 0 && k->kind < 5 ? k->kind : 0], cap);
    else snprintf(buf, cap, "%u K", k->mem_bytes / 1024);
}
static void cm_sample(window_t *w) {
    cm_t *m = w->data;
    uint32_t now = timer_ticks(), idle = idle_ticks, dt = now - m->last_tick, di = idle - m->last_idle;
    m->cpu_now = CLAMP(dt ? 100 - (int)(di * 100 / dt) : 0, 0, 100);
    memmove(m->cpu, m->cpu + 1, sizeof m->cpu - 1); m->cpu[sizeof m->cpu - 1] = m->cpu_now;
    m->last_tick = now; m->last_idle = idle;
    int n = cur_node(m);
    if (n == N_PERF || n == N_SERVICES || n == N_SCHED) w->dirty = true;
}
static void cm_paint(window_t *w) {
    cm_t *m = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    int tw = MAX(210, c->w * 28 / 100), top = 4, bot = c->h - 22;
    int before = cur_node(m);
    int ev = adm_tree(w, R(4, top, tw, bot - top - 2), m->vis, m->nvis, &m->tsel, &m->tscroll);
    if (ev == ADM_TOGGLE && m->tsel >= 0) { int t = m->vis[m->tsel].tag; m->open[t] = !m->open[t]; cm_build(m); }
    int node = cur_node(m);
    if (node != before || m->shown != node) {
        m->lsel = -1; m->lscroll = 0; m->shown = node;
        if (node == N_EVENTS) load_log(m);
        if (node == N_DISKS) m->nv = adm_volumes(m->vols, 26);
        if (node == N_DEVICES && !m->scanned) { devmgr_scan(); m->scanned = true; }
    }
    rect_t r = R(tw + 8, top, c->w - tw - 12, bot - top - 2);
    rect_t head = R(r.x, r.y, r.w, 46);
    adm_header(c, head, cnodes[node].icon, cnodes[node].label, cnodes[node].desc);
    rect_t body = R(r.x, r.y + 50, r.w, r.h - 50 - 34);
    int by = r.y + r.h - 28, e = ADM_NONE;
    char st[120]; st[0] = 0;
    switch (node) {
    case N_ROOT: case N_SYSTOOLS: case N_STORAGE: case N_SVCAPPS: {
        static const adm_col_t cols[] = { { "Name", 200 }, { "Description", 0 } };
        int k[N_COUNT]; int nk = kids_of(node, k);
        e = adm_table(w, R(body.x, body.y, body.w, body.h + 34), cols, 2, nk, kids_cell, kids_icon, m, &m->lsel, &m->lscroll);
        if (e == ADM_ACTIVATE && m->lsel >= 0 && m->lsel < nk) {
            m->open[node] = true; cm_build(m);
            for (int i = 0; i < m->nvis; i++) if (m->vis[i].tag == k[m->lsel]) m->tsel = i;
            w->dirty = true;
        }
        snprintf(st, sizeof st, "%d item(s)", nk);
        break;
    }
    case N_SCHED: {
        static const adm_col_t cols[] = { { "Task", 0 } };
        int n = sched_task_count();
        adm_table(w, body, cols, 1, n, sched_cell, NULL, m, &m->lsel, &m->lscroll);
        if (!n) draw_text(c, FONT_UI, body.x + 12, body.y + 30, "There are no scheduled tasks.", T.gray_text);
        if (ui_button(w, R(body.x, by, 150, 24), "Open Task Scheduler")) taskschd_open();
        snprintf(st, sizeof st, "%d task(s)", n);
        break;
    }
    case N_EVENTS: {
        static const adm_col_t cols[] = { { "Level", 100 }, { "Source", 90 }, { "Message", 0 } };
        e = adm_table(w, body, cols, 3, m->nlines, ev_cell, ev_icon, m, &m->lsel, &m->lscroll);
        if (e == ADM_ACTIVATE && m->lsel >= 0) msgbox("Event Properties", m->log + m->lines[m->nlines - 1 - m->lsel], MBI_INFO, MBX_OK, NULL, NULL);
        if (ui_button(w, R(body.x, by, 80, 24), "Refresh")) { load_log(m); m->lsel = -1; }
        if (ui_button(w, R(body.x + 86, by, 120, 24), "Save log as file")) {
            const char *k = klog_buffer();
            vfs_mkdir_p("C:\\WRLD\\Logs");
            if (k) { vfs_write_file("C:\\WRLD\\Logs\\System events.log", k, strlen(k)); notepad_open("C:\\WRLD\\Logs\\System events.log"); }
        }
        snprintf(st, sizeof st, "System: %d event(s)", m->nlines);
        break;
    }
    case N_PERF: {
        char b[120];
        draw_group(c, R(body.x, body.y, body.w, 130), "Processor");
        rect_t g = R(body.x + 10, body.y + 20, body.w - 20, 100);
        fill_rect(c, g.x, g.y, g.w, g.h, BLACK);
        for (int x = 0; x < g.w; x += 12) vline(c, g.x + x, g.y, g.h, HEX(0x008040));
        for (int y = 0; y < g.h; y += 12) hline(c, g.x, g.y + y, g.w, HEX(0x008040));
        int n = sizeof m->cpu, px = -1, py = 0;
        for (int i = 0; i < n; i++) { int x = g.x + i * (g.w - 1) / (n - 1), y = g.y + g.h - 1 - m->cpu[i] * (g.h - 2) / 100; if (px >= 0) draw_line(c, px, py, x, y, HEX(0x00FF00)); px = x; py = y; }
        int y = body.y + 140;
        snprintf(b, sizeof b, "Processor use: %d %%", m->cpu_now); draw_text(c, FONT_UI, body.x + 4, y, b, T.text); y += 20;
        snprintf(b, sizeof b, "Physical memory: %u MB", (unsigned)(mm_phys_total() >> 20)); draw_text(c, FONT_UI, body.x + 4, y, b, T.text); y += 20;
        snprintf(b, sizeof b, "Kernel heap: %llu MB used of %llu MB", (unsigned long long)(mm_used() >> 20), (unsigned long long)(mm_total() >> 20)); draw_text(c, FONT_UI, body.x + 4, y, b, T.text); y += 20;
        draw_progress(c, R(body.x + 4, y, MIN(300, body.w - 8), 16), mm_total() ? (int)((uint64_t)mm_used() * 100 / mm_total()) : 0); y += 26;
        uint32_t up = timer_ticks() / 1000;
        snprintf(b, sizeof b, "Up time: %u:%02u:%02u   Tasks: %d   Windows: %d", up / 3600, (up / 60) % 60, up % 60, task_count(), wm_window_count()); draw_text(c, FONT_UI, body.x + 4, y, b, T.text);
        if (ui_button(w, R(body.x, by, 140, 24), "Open Task Manager")) taskmgr_open();
        break;
    }
    case N_DEVICES: {
        static const adm_col_t cols[] = { { "Type", 140 }, { "Device", 260 }, { "Status", 90 }, { "Driver", 0 } };
        e = adm_table(w, body, cols, 4, devmgr_count(), dev_cell, dev_icon, m, &m->lsel, &m->lscroll);
        if (e == ADM_ACTIVATE && m->lsel >= 0) {
            device_t *d = devmgr_get(m->lsel);
            if (d) { char b[500]; snprintf(b, sizeof b, "%s\n\n%s\nHardware ID: %s\nLocation: %s\nDriver: %s\n\n%s", d->name, devclass_name(d->cls), d->hwid, d->location, d->drv ? d->drv->desc : "(none)", d->detail); msgbox("Device Properties", b, MBI_INFO, MBX_OK, NULL, NULL); }
        }
        if (ui_button(w, R(body.x, by, 80, 24), "Scan again")) devmgr_scan();
        if (ui_button(w, R(body.x + 86, by, 150, 24), "Open Device Manager")) control_open("devices");
        devmgr_summary(st, sizeof st);
        break;
    }
    case N_DISKS: {
        static const adm_col_t cols[] = { { "Volume", 170 }, { "File System", 90 }, { "Status", 220 }, { "Capacity", 90 }, { "Free Space", 0 } };
        e = adm_table(w, body, cols, 5, m->nv, vol_cell, NULL, m, &m->lsel, &m->lscroll);
        if (e == ADM_ACTIVATE && m->lsel >= 0) { char rt[4] = { m->vols[m->lsel].letter, ':', '\\', 0 }; explorer_open(rt); }
        if (ui_button(w, R(body.x, by, 150, 24), "Open Disk Management")) diskmgmt_open();
        snprintf(st, sizeof st, "%d volume(s)", m->nv);
        break;
    }
    default: {
        static const adm_col_t cols[] = { { "Name", 200 }, { "PID", 60 }, { "Status", 80 }, { "Kind", 100 }, { "Memory", 0 } };
        adm_table(w, body, cols, 5, task_count(), svc_cell, NULL, m, &m->lsel, &m->lscroll);
        task_t *sel = NULL; { int i = 0; for (task_t *k = task_list(); k; k = k->next, i++) if (i == m->lsel) sel = k; }
        bool can = sel && sel->pid > 0 && sel != task_current();
        if (ui_button_ex(w, R(body.x, by, 100, 24), "Stop", can, false) && can) { task_kill(sel->pid); m->lsel = -1; }
        if (ui_button(w, R(body.x + 106, by, 150, 24), "System Configuration")) msconfig_open();
        snprintf(st, sizeof st, "%d service(s)", task_count());
    }
    }
    hline(c, 0, bot, c->w, T.face_dark);
    draw_text_ellipsis(c, FONT_UI, 8, bot + 4, c->w - 16, st, T.text);
}
static void cm_destroy(window_t *w) { cm_t *m = w->data; kfree(m->log); kfree(m->lines); kfree(m); cm_win = NULL; }
void compmgmt_open(void) {
    if (cm_win && wm_alive(cm_win)) { wm_focus(cm_win); return; }
    cm_t *m = kzalloc(sizeof *m);
    if (!m) return;
    for (int i = 0; i < N_COUNT; i++) m->open[i] = true;
    m->tsel = 0; m->lsel = -1; m->shown = -1;
    m->last_idle = idle_ticks; m->last_tick = timer_ticks();
    cm_build(m);
    window_t *w = wm_create("Computer Management", -1, -1, MIN(900, SCREEN_W - 40), MIN(560, SCREEN_H - 80), WF_RESIZABLE);
    w->data = m; w->paint = cm_paint; w->destroy = cm_destroy; w->icon = ICON_COMPUTER; w->min_w = 640; w->min_h = 400;
    wm_set_timer(w, 1000, cm_sample);
    cm_win = w;
}
