/* Task Scheduler (taskschd.msc) and the service behind it: tasks that start a program or a
 * command once, daily, weekly, every few minutes or at log on. They are kept in
 * C:\WRLD\Tasks\tasks.txt; sched_tick (from the desktop's tick) starts the ones that are due,
 * and sched_logon runs the "At log on" tasks and the Start menu's Startup folder. */
#include "admin.h"
#include "bootinfo.h"

#define TASK_DIR "C:\\WRLD\\Tasks"
#define TASK_FILE TASK_DIR "\\tasks.txt"
#define STARTUP_DIR USER_HOME "\\Start Menu\\Programs\\Startup"
#define MAXTASKS 64

enum { TR_ONCE, TR_DAILY, TR_WEEKLY, TR_EVERY, TR_LOGON, TR_N };
static const char *trig_names[TR_N] = { "One time", "Daily", "Weekly", "Every few minutes", "At log on" };
static const char *days[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };

typedef struct {
    char name[64], cmd[200];
    int trig, every, wday;
    char time[8], date[12];
    bool enabled;
    char last[20], result[48];
    uint32_t last_tick;
} stask_t;
static stask_t tasks[MAXTASKS];
static int ntasks = -1;

static void tasks_save(void) {
    char *b = kmalloc(MAXTASKS * 400 + 64);
    if (!b) return;
    int o = 0;
    for (int i = 0; i < ntasks; i++) {
        stask_t *t = &tasks[i];
        o += snprintf(b + o, MAXTASKS * 400 + 64 - o, "%d|%d|%s|%s|%d|%d|%s|%s|%s|%s\n", t->enabled, t->trig, t->time, t->date, t->every, t->wday, t->last, t->result, t->name, t->cmd);
    }
    vfs_mkdir_p(TASK_DIR);
    vfs_write_file(TASK_FILE, b, o);
    kfree(b);
}
static int split_bar(char *s, char **f, int max) {
    int n = 0;
    f[n++] = s;
    for (; *s && n < max; s++) if (*s == '|') { *s = 0; f[n++] = s + 1; }
    return n;
}
static void tasks_load(void) {
    if (ntasks >= 0) return;
    ntasks = 0;
    uint32_t len = 0;
    char *d = (char *)vfs_read_file(TASK_FILE, &len);
    if (!d) return;
    char *p = d, *end = d + len;
    while (p < end && ntasks < MAXTASKS) {
        char *e = p; while (e < end && *e != '\n') e++;
        char line[512]; int l = MIN((int)(e - p), 511); memcpy(line, p, l); line[l] = 0;
        if (l && line[l - 1] == '\r') line[l - 1] = 0;
        p = e + 1;
        char *f[10];
        if (split_bar(line, f, 10) < 10) continue;
        stask_t *t = &tasks[ntasks++];
        memset(t, 0, sizeof *t);
        t->enabled = atoi(f[0]) != 0; t->trig = CLAMP(atoi(f[1]), 0, TR_N - 1);
        strlcpy(t->time, f[2], sizeof t->time); strlcpy(t->date, f[3], sizeof t->date);
        t->every = MAX(1, atoi(f[4])); t->wday = CLAMP(atoi(f[5]), 0, 6);
        strlcpy(t->last, f[6], sizeof t->last); strlcpy(t->result, f[7], sizeof t->result);
        strlcpy(t->name, f[8], sizeof t->name); strlcpy(t->cmd, f[9], sizeof t->cmd);
    }
    kfree(d);
}

/* ---------------- the service ---------------- */
static bool sched_allowed(void) {
    if (policy_on("pol_noschtasks")) return false;
    const char *v = settings_get("msc_sched");
    return !(v && v[0] == '0');
}
static window_t *ts_win;
static void run_cmd_later(void *p) { char *s = p; adm_run(s, NULL); kfree(s); }
static void open_later(void *p) { char *s = p; if (!shell_open(s, NULL)) adm_run(s, NULL); kfree(s); }
static void run_task(int i, bool by_hand) {
    stask_t *t = &tasks[i];
    if (policy_on("pol_noschtasks")) { strlcpy(t->result, "Blocked by Group Policy", sizeof t->result); return; }
    adm_now(t->last, sizeof t->last);
    t->last_tick = timer_ticks();
    char *c = strdup(t->cmd);
    if (c) { wm_defer(run_cmd_later, c); strlcpy(t->result, by_hand ? "Started by hand" : "The task was started", sizeof t->result); }
    else strlcpy(t->result, "Not enough memory", sizeof t->result);
    klog("schtasks: started \"%s\": %s", t->name, t->cmd);
    tasks_save();
    if (ts_win && wm_alive(ts_win)) ts_win->dirty = true;
}
void sched_tick(void) {
    static uint32_t last;
    uint32_t now = timer_ticks();
    if (now - last < 1000) return;
    last = now;
    tasks_load();
    if (!ntasks || !sched_allowed()) return;
    rtc_time_t tm; rtc_now(&tm);
    char hm[8], today[12], stamp[20];
    snprintf(hm, sizeof hm, "%02d:%02d", tm.hour, tm.minute);
    snprintf(today, sizeof today, "%04d-%02d-%02d", tm.year, tm.month, tm.day);
    snprintf(stamp, sizeof stamp, "%s %s", today, hm);
    for (int i = 0; i < ntasks; i++) {
        stask_t *t = &tasks[i];
        if (!t->enabled) continue;
        bool due = false, ran_today = !strncmp(t->last, today, 10);
        switch (t->trig) {
        case TR_ONCE: { char when[20]; snprintf(when, sizeof when, "%s %s", t->date, t->time); due = !t->last[0] && strcmp(stamp, when) >= 0; break; }
        case TR_DAILY: due = !strcmp(hm, t->time) && !ran_today; break;
        case TR_WEEKLY: due = tm.weekday == t->wday && !strcmp(hm, t->time) && !ran_today; break;
        case TR_EVERY:
            if (!t->last_tick) t->last_tick = now;
            due = now - t->last_tick >= (uint32_t)t->every * 60000u;
            break;
        default: break;
        }
        if (due) run_task(i, false);
    }
}
static bool boot_option(const char *token) {
    const char *p = bootinfo.cmdline;
    if (!p) return false;
    size_t len = strlen(token);
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        if ((size_t)(p - start) == len && !strncmp(start, token, len)) return true;
    }
    return false;
}
void sched_logon(void) {
    tasks_load();
    restore_point_daily();
    /* Optional boot-menu helpers: save and open the GPU validation log, and
     * optionally run the committed GPU pixel verifier after logon. */
    if (boot_option("gpuverify") || boot_option("gpuverify=show")) {
        bool show = boot_option("gpuverify=show");
        char *c = strdup(show ? "C:\\Samples\\gpuverify.exe --show" : "C:\\Samples\\gpuverify.exe");
        if (c) { klog("startup: GPU verification requested by boot option%s", show ? " (show images)" : ""); wm_defer(run_cmd_later, c); }
    }
    if (boot_option("gpuval")) {
        vfs_mkdir_p("C:\\tmp");
        const char *log = klog_buffer();
        if (vfs_write_file("C:\\tmp\\gpuval-report.log", log, (uint32_t)strlen(log))) {
            klog("gpuval: report written to C:\\tmp\\gpuval-report.log");
            shell_open_later("C:\\tmp\\gpuval-report.log");
        }
    }
    vfs_mkdir_p(STARTUP_DIR);
    if (policy_on("pol_nostartup")) { klog("startup: not run (Group Policy)"); return; }
    const char *v = settings_get("msc_startup");
    if (!(v && v[0] == '0')) {
        vnode_t *d = vfs_resolve(STARTUP_DIR, NULL);
        for (vnode_t *k = d && d->dir ? d->child : NULL; k; k = k->next) {
            if (k->dir || !strcasecmp(k->name, "desktop.ini")) continue;
            char full[400]; vfs_path(k, full, sizeof full);
            char *s = strdup(full);
            if (s) wm_defer(open_later, s);
        }
    }
    if (!sched_allowed()) return;
    for (int i = 0; i < ntasks; i++) if (tasks[i].enabled && tasks[i].trig == TR_LOGON) run_task(i, false);
}
int sched_task_count(void) { tasks_load(); return ntasks; }

static void trig_text(stask_t *t, char *b, int cap) {
    switch (t->trig) {
    case TR_ONCE: snprintf(b, cap, "At %s on %s", t->time, t->date); break;
    case TR_DAILY: snprintf(b, cap, "At %s every day", t->time); break;
    case TR_WEEKLY: snprintf(b, cap, "At %s every %s", t->time, days[t->wday]); break;
    case TR_EVERY: snprintf(b, cap, "Every %d minute%s", t->every, t->every == 1 ? "" : "s"); break;
    default: strlcpy(b, "At log on", cap);
    }
}
static void next_text(stask_t *t, char *b, int cap) {
    if (!t->enabled) { strlcpy(b, "", cap); return; }
    rtc_time_t tm; rtc_now(&tm);
    char hm[8], today[12]; snprintf(hm, sizeof hm, "%02d:%02d", tm.hour, tm.minute); snprintf(today, sizeof today, "%04d-%02d-%02d", tm.year, tm.month, tm.day);
    bool ran_today = !strncmp(t->last, today, 10);
    switch (t->trig) {
    case TR_ONCE: if (t->last[0]) strlcpy(b, "(done)", cap); else snprintf(b, cap, "%s %s", t->date, t->time); break;
    case TR_DAILY: snprintf(b, cap, "%s at %s", strcmp(hm, t->time) < 0 && !ran_today ? "Today" : "Tomorrow", t->time); break;
    case TR_WEEKLY: snprintf(b, cap, "%s at %s", tm.weekday == t->wday && strcmp(hm, t->time) < 0 && !ran_today ? "Today" : days[t->wday], t->time); break;
    case TR_EVERY: {
        uint32_t el = t->last_tick ? (timer_ticks() - t->last_tick) / 60000 : 0;
        int left = t->every - (int)el; snprintf(b, cap, "In %d minute%s", MAX(left, 0), left == 1 ? "" : "s"); break;
    }
    default: strlcpy(b, "At next log on", cap);
    }
}
const char *sched_task_line(int i, char *buf, int cap) {
    tasks_load();
    if (i < 0 || i >= ntasks) { buf[0] = 0; return buf; }
    char tr[64]; trig_text(&tasks[i], tr, sizeof tr);
    snprintf(buf, cap, "%s (%s): %s", tasks[i].name, tasks[i].enabled ? "Ready" : "Disabled", tr);
    return buf;
}

/* ---------------- the task dialog ---------------- */
typedef struct { int idx; stask_t t; char every[8]; window_t *self; } tedit_t;
static bool valid_time(const char *s) { return strlen(s) == 5 && isdigit(s[0]) && isdigit(s[1]) && s[2] == ':' && isdigit(s[3]) && isdigit(s[4]) && atoi(s) < 24 && atoi(s + 3) < 60; }
static bool valid_date(const char *s) {
    if (strlen(s) != 10 || s[4] != '-' || s[7] != '-') return false;
    for (int i = 0; i < 10; i++) if (i != 4 && i != 7 && !isdigit(s[i])) return false;
    int m = atoi(s + 5), d = atoi(s + 8);
    return m >= 1 && m <= 12 && d >= 1 && d <= 31;
}
static void browse_cb(void *ctx, const char *path) {
    window_t *w = ctx;
    if (!wm_alive(w) || !path || !*path) return;
    tedit_t *e = w->data;
    if (strchr(path, ' ')) snprintf(e->t.cmd, sizeof e->t.cmd, "\"%s\"", path); else strlcpy(e->t.cmd, path, sizeof e->t.cmd);
    w->dirty = true;
}
static void tedit_paint(window_t *w) {
    tedit_t *e = w->data; canvas_t *c = w->surf; stask_t *t = &e->t;
    gfx_clear(c, T.face);
    int x = 14, lx = 120, y = 14;
    draw_text(c, FONT_UI, x, y + 4, "Name:", T.text);
    ui_textbox(w, R(lx, y, c->w - lx - 14, 22), t->name, sizeof t->name); y += 32;
    draw_text(c, FONT_UI, x, y + 4, "Program or", T.text);
    draw_text(c, FONT_UI, x, y + 18, "command:", T.text);
    ui_textbox(w, R(lx, y, c->w - lx - 100, 22), t->cmd, sizeof t->cmd);
    if (ui_button(w, R(c->w - 92, y - 1, 78, 24), "Browse...")) file_dialog_win("Choose a program", "C:\\", false, NULL, browse_cb, w);
    y += 26;
    draw_text_wrapped(c, FONT_SMALL, lx, y, c->w - lx - 14, "A program, document, folder or application name (notepad, calc), or a command line for the Command Prompt (for example: echo hello > C:\\tmp\\hello.txt).", T.gray_text, 1);
    y += 34;
    draw_group(c, R(x - 4, y, c->w - 20, 150), "Trigger");
    for (int i = 0; i < TR_N; i++) if (ui_radio(w, x + 8, y + 20 + i * 24, trig_names[i], t->trig == i)) t->trig = i;
    int fx = 190, fy = y + 20;
    if (t->trig == TR_ONCE || t->trig == TR_DAILY || t->trig == TR_WEEKLY) {
        draw_text(c, FONT_UI, fx, fy + 4, "Time (HH:MM):", T.text);
        ui_textbox(w, R(fx + 110, fy, 70, 22), t->time, sizeof t->time); fy += 30;
    }
    if (t->trig == TR_ONCE) { draw_text(c, FONT_UI, fx, fy + 4, "Date:", T.text); ui_textbox(w, R(fx + 110, fy, 110, 22), t->date, sizeof t->date); draw_text(c, FONT_SMALL, fx + 226, fy + 5, "YYYY-MM-DD", T.gray_text); }
    if (t->trig == TR_WEEKLY) { draw_text(c, FONT_UI, fx, fy + 4, "Day:", T.text); ui_dropdown(w, R(fx + 110, fy, 130, 22), days, 7, &t->wday); }
    if (t->trig == TR_EVERY) { draw_text(c, FONT_UI, fx, fy + 4, "Every", T.text); ui_textbox(w, R(fx + 50, fy, 60, 22), e->every, sizeof e->every); draw_text(c, FONT_UI, fx + 118, fy + 4, "minutes", T.text); }
    if (t->trig == TR_LOGON) draw_text_wrapped(c, FONT_UI, fx, fy + 4, c->w - fx - 24, "Runs each time you log on, after the desktop appears.", T.gray_text, 2);
    y += 160;
    ui_checkbox(w, x, y, "Enabled", &t->enabled);
    if (ui_button(w, R(c->w - 86, c->h - 34, 78, 24), "Cancel")) { wm_destroy(w); return; }
    if (ui_button_ex(w, R(c->w - 172, c->h - 34, 78, 24), "OK", true, true)) {
        const char *bad = NULL;
        for (char *p = t->name; *p; p++) if (*p == '|') *p = '-';
        for (char *p = t->cmd; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
        t->every = atoi(e->every);
        if (!t->name[0]) bad = "Type a name for the task.";
        else if (!t->cmd[0]) bad = "Type the program or command the task starts.";
        else if ((t->trig == TR_ONCE || t->trig == TR_DAILY || t->trig == TR_WEEKLY) && !valid_time(t->time)) bad = "Type the time as HH:MM, for example 08:30 or 17:05.";
        else if (t->trig == TR_ONCE && !valid_date(t->date)) bad = "Type the date as YYYY-MM-DD, for example 2026-12-24.";
        else if (t->trig == TR_EVERY && (t->every < 1 || t->every > 10080)) bad = "Type a number of minutes from 1 to 10080 (a week).";
        if (bad) { msgbox("Task Scheduler", bad, MBI_WARNING, MBX_OK, NULL, NULL); return; }
        tasks_load();
        if (e->idx < 0 || e->idx >= ntasks) {
            if (ntasks >= MAXTASKS) { msgbox("Task Scheduler", "There are too many tasks. Delete one first.", MBI_ERROR, MBX_OK, NULL, NULL); return; }
            e->idx = ntasks++;
            t->last[0] = 0; strlcpy(t->result, "The task has not yet run", sizeof t->result);
        }
        bool trig_changed = tasks[e->idx].trig != t->trig || strcmp(tasks[e->idx].date, t->date) || strcmp(tasks[e->idx].time, t->time);
        if (trig_changed && t->trig == TR_ONCE) t->last[0] = 0;
        t->last_tick = t->trig == TR_EVERY ? timer_ticks() : 0;
        tasks[e->idx] = *t;
        tasks_save();
        wm_destroy(w);
        if (ts_win && wm_alive(ts_win)) ts_win->dirty = true;
    }
}
static void tedit_free(window_t *w) { kfree(w->data); }
static void tedit_open(int idx) {
    tasks_load();
    if (idx < 0 && policy_blocked("pol_noschcreate")) return;
    tedit_t *e = kzalloc(sizeof *e);
    if (!e) return;
    e->idx = idx;
    if (idx >= 0 && idx < ntasks) e->t = tasks[idx];
    else {
        rtc_time_t tm; rtc_now(&tm);
        e->t.enabled = true; e->t.trig = TR_DAILY; e->t.every = 60; e->t.wday = tm.weekday;
        snprintf(e->t.time, sizeof e->t.time, "%02d:%02d", (tm.hour + 1) % 24, 0);
        adm_date(e->t.date, sizeof e->t.date);
        strlcpy(e->t.name, "New Task", sizeof e->t.name);
    }
    snprintf(e->every, sizeof e->every, "%d", e->t.every);
    window_t *w = wm_create(idx >= 0 ? "Task Properties" : "Create Task", -1, -1, 520, 380, WF_NO_MAX | WF_NO_MIN);
    e->self = w;
    w->data = e; w->paint = tedit_paint; w->destroy = tedit_free; w->icon = ICON_CP_DATETIME;
    wm_center(w);
}

/* ---------------- the main window ---------------- */
typedef struct { int sel, scroll; } ts_t;
static void ts_cell(void *ctx, int row, int col, char *buf, int cap) {
    (void)ctx; stask_t *t = &tasks[row];
    switch (col) {
    case 0: strlcpy(buf, t->name, cap); break;
    case 1: strlcpy(buf, t->enabled ? "Ready" : "Disabled", cap); break;
    case 2: trig_text(t, buf, cap); break;
    case 3: next_text(t, buf, cap); break;
    case 4: strlcpy(buf, t->last[0] ? t->last : "Never", cap); break;
    default: strlcpy(buf, t->result, cap);
    }
}
static int ts_icon(void *ctx, int row) { (void)ctx; (void)row; return ICON_CP_DATETIME; }
static void del_answer(void *ctx, int r) {
    int i = (int)(intptr_t)ctx;
    if (r != IDYES || i < 0 || i >= ntasks) return;
    memmove(&tasks[i], &tasks[i + 1], (ntasks - i - 1) * sizeof tasks[0]);
    ntasks--;
    tasks_save();
    if (ts_win && wm_alive(ts_win)) ts_win->dirty = true;
}
enum { TS_NEW = 1, TS_RUN, TS_TOGGLE, TS_DEL, TS_PROP };
static void ts_do(window_t *w, int id) {
    ts_t *s = w->data;
    bool has = s->sel >= 0 && s->sel < ntasks;
    if (id == TS_NEW) tedit_open(-1);
    else if (!has) return;
    else if (id == TS_RUN) { if (!policy_blocked("pol_noschtasks")) run_task(s->sel, true); }
    else if (id == TS_TOGGLE) { tasks[s->sel].enabled = !tasks[s->sel].enabled; if (tasks[s->sel].enabled && tasks[s->sel].trig == TR_EVERY) tasks[s->sel].last_tick = timer_ticks(); tasks_save(); }
    else if (id == TS_DEL) { char m[160]; snprintf(m, sizeof m, "Do you want to delete the task \"%s\"?", tasks[s->sel].name); msgbox("Task Scheduler", m, MBI_QUESTION, MBX_YESNO, del_answer, (void *)(intptr_t)s->sel); }
    else if (id == TS_PROP) tedit_open(s->sel);
    w->dirty = true;
}
static void ts_popup(void *ctx, int id) { window_t *w = ctx; if (wm_alive(w)) ts_do(w, id); }
static void ts_paint(window_t *w) {
    ts_t *s = w->data; canvas_t *c = w->surf;
    tasks_load();
    gfx_clear(c, T.face);
    adm_header(c, R(0, 0, c->w, 52), ICON_CP_DATETIME, "Task Scheduler Library", "Programs and commands that start by themselves at the times you choose");
    static const adm_col_t cols[] = { { "Name", 150 }, { "Status", 70 }, { "Triggers", 170 }, { "Next Run Time", 130 }, { "Last Run Time", 120 }, { "Last Run Result", 0 } };
    rect_t lr = R(6, 58, c->w - 12, c->h - 58 - 112);
    int ev = adm_table(w, lr, cols, 6, ntasks, ts_cell, ts_icon, NULL, &s->sel, &s->scroll);
    if (ev == ADM_ACTIVATE && s->sel >= 0) { tedit_open(s->sel); return; }
    if (ev == ADM_CONTEXT) {
        bool has = s->sel >= 0 && s->sel < ntasks;
        menu_item_t mi[] = { { "Create Task...", TS_NEW, 0 }, { "-", 0, 0 }, { "Run", TS_RUN, has ? 0 : MI_DISABLED },
            { has && !tasks[s->sel].enabled ? "Enable" : "Disable", TS_TOGGLE, has ? 0 : MI_DISABLED }, { "Delete", TS_DEL, has ? 0 : MI_DISABLED }, { "-", 0, 0 },
            { "Properties", TS_PROP, has ? 0 : MI_DISABLED } };
        int x, y; adm_mouse_screen(w, &x, &y);
        popup_menu(x, y, mi, ARRAY_LEN(mi), ts_popup, w);
    }
    int y = lr.y + lr.h + 8;
    bool has = s->sel >= 0 && s->sel < ntasks;
    if (has) {
        char b[300]; snprintf(b, sizeof b, "Action: start  %s", tasks[s->sel].cmd);
        draw_text_ellipsis(c, FONT_UI, 10, y, c->w - 20, b, T.text);
    } else draw_text(c, FONT_UI, 10, y, ntasks ? "Select a task to see what it does." : "There are no tasks yet. Click Create Task to add one.", T.gray_text);
    y += 22;
    const char *status = policy_on("pol_noschtasks") ? "Scheduled tasks are turned off by Group Policy." :
                         !sched_allowed() ? "Scheduled tasks are turned off in System Configuration (Selective startup)." : "The Task Scheduler service is running.";
    draw_text(c, FONT_UI, 10, y, status, sched_allowed() ? T.gray_text : HEX(0xC02020));
    y += 28;
    int bx = 10;
    if (ui_button(w, R(bx, y, 110, 26), "Create Task...")) { ts_do(w, TS_NEW); return; } bx += 116;
    if (ui_button_ex(w, R(bx, y, 70, 26), "Run", has, false)) ts_do(w, TS_RUN); bx += 76;
    if (ui_button_ex(w, R(bx, y, 80, 26), has && !tasks[s->sel].enabled ? "Enable" : "Disable", has, false)) ts_do(w, TS_TOGGLE); bx += 86;
    if (ui_button_ex(w, R(bx, y, 70, 26), "Delete", has, false)) ts_do(w, TS_DEL); bx += 76;
    if (ui_button_ex(w, R(bx, y, 90, 26), "Properties", has, false)) ts_do(w, TS_PROP); bx += 96;
    if (ui_button(w, R(bx, y, 140, 26), "Open Startup folder")) explorer_open(STARTUP_DIR);
    hline(c, 0, c->h - 22, c->w, T.face_dark);
    char st[64]; snprintf(st, sizeof st, "%d task(s)", ntasks);
    draw_text(c, FONT_UI, 8, c->h - 18, st, T.text);
}
static void ts_tick(window_t *w) { w->dirty = true; }
static void ts_key(window_t *w, key_event_t *e) { if (e->pressed && e->key == KEY_DELETE) ts_do(w, TS_DEL); }
static void ts_destroy(window_t *w) { kfree(w->data); ts_win = NULL; }
void taskschd_open(void) {
    if (ts_win && wm_alive(ts_win)) { wm_focus(ts_win); return; }
    tasks_load();
    vfs_mkdir_p(STARTUP_DIR);
    window_t *w = wm_create("Task Scheduler", -1, -1, MIN(900, SCREEN_W - 40), MIN(520, SCREEN_H - 80), WF_RESIZABLE);
    ts_t *s = kzalloc(sizeof *s); s->sel = -1;
    w->data = s; w->paint = ts_paint; w->key = ts_key; w->destroy = ts_destroy; w->icon = ICON_CP_DATETIME; w->min_w = 640; w->min_h = 360;
    wm_set_timer(w, 5000, ts_tick);
    ts_win = w;
}
