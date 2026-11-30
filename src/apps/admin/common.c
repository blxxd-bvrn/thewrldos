/* What the administrative tools share: list and tree views, the header band, sizes, times */
#include "admin.h"

void terminal_run(const char *cmdline, const char *cwd, const char *title);

static void take_focus(window_t *w, int id) {
    ui_t *u = &w->ui;
    if (u->nf < (int)ARRAY_LEN(u->fids)) u->fids[u->nf++] = id;
}

/* ---------------- list view ---------------- */
int adm_table(window_t *w, rect_t r, const adm_col_t *cols, int ncols, int nrows,
              adm_cell_fn cell, adm_icon_fn icon, void *ctx, int *sel, int *scroll) {
    canvas_t *c = w->surf; ui_t *u = &w->ui;
    int id = ui_id(w);
    take_focus(w, id);
    const int hh = 20, ih = 20;
    draw_sunken_box(c, r, T.window_bg);
    rect_t hr = R(r.x + 2, r.y + 2, r.w - 4, hh);
    gradient_v(c, hr.x, hr.y, hr.w, hr.h, T.face_light, T.face);
    hline(c, hr.x, hr.y + hh - 1, hr.w, T.face_dark);
    int widths[16], fixed = 0, flex = 0;
    if (ncols > 16) ncols = 16;
    for (int i = 0; i < ncols; i++) { if (cols[i].w > 0 && i < ncols - 1) fixed += cols[i].w; else flex++; }
    int rest = MAX(40, hr.w - 17 - fixed);
    for (int i = 0; i < ncols; i++) widths[i] = cols[i].w > 0 && i < ncols - 1 ? cols[i].w : rest / MAX(1, flex);
    rect_t old = canvas_push_clip(c, hr);
    int x = hr.x;
    for (int i = 0; i < ncols; i++) {
        draw_text_ellipsis(c, FONT_UI, x + 5, hr.y + 3, widths[i] - 10, cols[i].title, T.text);
        vline(c, x + widths[i] - 1, hr.y + 3, hh - 6, T.face_dark);
        x += widths[i];
    }
    c->clip = old;
    rect_t body = R(r.x + 2, r.y + 2 + hh, r.w - 4, r.h - 4 - hh);
    int vis = MAX(1, body.h / ih);
    bool sb = nrows > vis;
    int bw = sb ? body.w - 17 : body.w;
    int maxs = MAX(0, nrows - vis);
    *scroll = CLAMP(*scroll, 0, maxs);
    if (*sel >= nrows) *sel = nrows - 1;
    int ev = ADM_NONE;
    bool hot = u->in_window && pt_in(R(body.x, body.y, bw, body.h), u->mx, u->my);
    if (hot && u->wheel) *scroll = CLAMP(*scroll + u->wheel * 3, 0, maxs);
    if (hot && (u->pressed || u->rpressed)) {
        int i = *scroll + (u->my - body.y) / ih;
        u->focus = id;
        if (i >= 0 && i < nrows) { if (*sel != i) ev = ADM_SELECT; *sel = i; if (u->rpressed) ev = ADM_CONTEXT; }
        else if (u->pressed && *sel != -1) { *sel = -1; ev = ADM_SELECT; }
        else if (u->rpressed) ev = ADM_CONTEXT;
    }
    if (hot && u->dblclick && *sel >= 0 && *sel < nrows) ev = ADM_ACTIVATE;
    if (u->focus == id && u->has_key && nrows > 0) {
        int k = u->key.key, s = *sel;
        bool used = true;
        if (k == KEY_DOWN) s = s < 0 ? 0 : MIN(nrows - 1, s + 1);
        else if (k == KEY_UP) s = s < 0 ? 0 : MAX(0, s - 1);
        else if (k == KEY_HOME) s = 0;
        else if (k == KEY_END) s = nrows - 1;
        else if (k == KEY_PGDN) s = MIN(nrows - 1, MAX(0, s) + vis);
        else if (k == KEY_PGUP) s = MAX(0, s - vis);
        else if (k == KEY_ENTER && s >= 0) ev = ADM_ACTIVATE;
        else used = false;
        if (used) {
            u->has_key = false;
            if (s != *sel) { *sel = s; ev = ADM_SELECT; }
            if (*sel >= 0 && *sel < *scroll) *scroll = *sel;
            if (*sel >= *scroll + vis) *scroll = *sel - vis + 1;
        }
    }
    old = canvas_push_clip(c, R(body.x, body.y, bw, body.h));
    char buf[256];
    for (int i = *scroll; i < nrows && i <= *scroll + vis; i++) {
        int y = body.y + (i - *scroll) * ih;
        bool s = i == *sel;
        if (s) fill_rect(c, body.x, y, bw, ih, T.select);
        uint32_t col = s ? T.select_text : T.text;
        int cx = body.x;
        for (int k = 0; k < ncols; k++) {
            int tx = cx + 5;
            if (k == 0 && icon) { int ic = icon(ctx, i); if (ic >= 0) { draw_icon(c, ic, 16, cx + 3, y + 2); tx = cx + 23; } }
            buf[0] = 0;
            cell(ctx, i, k, buf, sizeof buf);
            draw_text_ellipsis(c, FONT_UI, tx, y + 3, widths[k] - (tx - cx) - 4, buf, col);
            cx += widths[k];
        }
    }
    if (u->focus == id && u->kbd && *sel >= *scroll && *sel < nrows) dotted_rect(c, body.x, body.y + (*sel - *scroll) * ih, bw, ih, T.text);
    c->clip = old;
    if (sb) ui_vscroll(w, R(body.x + body.w - 17, body.y, 17, body.h), scroll, nrows, vis);
    return ev;
}

/* ---------------- tree view ---------------- */
int adm_tree(window_t *w, rect_t r, adm_node_t *nodes, int n, int *sel, int *scroll) {
    canvas_t *c = w->surf; ui_t *u = &w->ui;
    int id = ui_id(w);
    take_focus(w, id);
    const int ih = 20;
    draw_sunken_box(c, r, T.window_bg);
    rect_t body = R(r.x + 2, r.y + 2, r.w - 4, r.h - 4);
    int vis = MAX(1, body.h / ih);
    bool sb = n > vis;
    int bw = sb ? body.w - 17 : body.w;
    int maxs = MAX(0, n - vis);
    *scroll = CLAMP(*scroll, 0, maxs);
    if (*sel >= n) *sel = n - 1;
    int ev = ADM_NONE;
    bool hot = u->in_window && pt_in(R(body.x, body.y, bw, body.h), u->mx, u->my);
    if (hot && u->wheel) *scroll = CLAMP(*scroll + u->wheel * 3, 0, maxs);
    if (hot && (u->pressed || u->rpressed)) {
        int i = *scroll + (u->my - body.y) / ih;
        u->focus = id;
        if (i >= 0 && i < n) {
            int ex = body.x + 4 + nodes[i].depth * 16;
            if (*sel != i) ev = ADM_SELECT;
            *sel = i;
            if (u->pressed && nodes[i].kids && u->mx >= ex - 2 && u->mx < ex + 12) ev = ADM_TOGGLE;
            else if (u->rpressed) ev = ADM_CONTEXT;
        }
    }
    if (hot && u->dblclick && *sel >= 0 && *sel < n) ev = nodes[*sel].kids ? ADM_TOGGLE : ADM_ACTIVATE;
    if (u->focus == id && u->has_key && n > 0) {
        int k = u->key.key, s = *sel < 0 ? 0 : *sel;
        bool used = true;
        if (k == KEY_DOWN) s = MIN(n - 1, *sel < 0 ? 0 : s + 1);
        else if (k == KEY_UP) s = MAX(0, s - 1);
        else if (k == KEY_HOME) s = 0;
        else if (k == KEY_END) s = n - 1;
        else if (k == KEY_PGDN) s = MIN(n - 1, s + vis);
        else if (k == KEY_PGUP) s = MAX(0, s - vis);
        else if (k == KEY_RIGHT && nodes[s].kids && !nodes[s].open) { *sel = s; ev = ADM_TOGGLE; }
        else if (k == KEY_LEFT && nodes[s].kids && nodes[s].open) { *sel = s; ev = ADM_TOGGLE; }
        else if (k == KEY_LEFT) { int d = nodes[s].depth; while (s > 0 && nodes[s].depth >= d) s--; }
        else if (k == KEY_ENTER) { *sel = s; ev = nodes[s].kids ? ADM_TOGGLE : ADM_ACTIVATE; }
        else used = false;
        if (used) {
            u->has_key = false;
            if (ev == ADM_NONE && s != *sel) { *sel = s; ev = ADM_SELECT; }
            if (*sel >= 0 && *sel < *scroll) *scroll = *sel;
            if (*sel >= *scroll + vis) *scroll = *sel - vis + 1;
        }
    }
    rect_t old = canvas_push_clip(c, R(body.x, body.y, bw, body.h));
    for (int i = *scroll; i < n && i <= *scroll + vis; i++) {
        int y = body.y + (i - *scroll) * ih;
        int x = body.x + 4 + nodes[i].depth * 16;
        if (nodes[i].kids) {
            draw_rect(c, x, y + 5, 9, 9, T.gray_text);
            fill_rect(c, x + 1, y + 6, 7, 7, T.window_bg);
            hline(c, x + 2, y + 9, 5, T.text);
            if (!nodes[i].open) vline(c, x + 4, y + 7, 5, T.text);
        }
        x += 13;
        if (nodes[i].icon >= 0) { draw_icon(c, nodes[i].icon, 16, x, y + 2); x += 20; }
        int tw = text_width(FONT_UI, nodes[i].label) + 6;
        bool s = i == *sel;
        if (s) fill_rect(c, x - 2, y + 1, MIN(tw, bw - (x - body.x)), ih - 2, u->focus == id ? T.select : T.face);
        draw_text(c, FONT_UI, x + 1, y + 3, nodes[i].label, s && u->focus == id ? T.select_text : T.text);
    }
    c->clip = old;
    if (sb) ui_vscroll(w, R(body.x + body.w - 17, body.y, 17, body.h), scroll, n, vis);
    return ev;
}

/* ---------------- odds and ends ---------------- */
void adm_header(canvas_t *c, rect_t r, int icon, const char *title, const char *sub) {
    uint32_t top = dark_mode ? T.face_light : WHITE, bot = dark_mode ? T.face : mix(WHITE, T.select, 40);
    gradient_v(c, r.x, r.y, r.w, r.h, top, bot);
    hline(c, r.x, r.y + r.h - 1, r.w, T.face_dark);
    draw_icon(c, icon, 32, r.x + 12, r.y + (r.h - 32) / 2);
    draw_text(c, FONT_LARGE_BOLD, r.x + 54, r.y + 8, title, T.link_head);
    if (sub) draw_text_ellipsis(c, FONT_UI, r.x + 54, r.y + 8 + font_height(FONT_LARGE_BOLD) + 2, r.w - 66, sub, T.gray_text);
}

void adm_mouse_screen(window_t *w, int *x, int *y) {
    rect_t cr = wm_client_rect(w);
    *x = cr.x + w->ui.mx; *y = cr.y + w->ui.my;
}

void adm_size(uint64_t b, char *buf, int cap) {
    static const char *u[] = { "KB", "MB", "GB", "TB" };
    if (b < 1024) { snprintf(buf, cap, "%u bytes", (unsigned)b); return; }
    int k = 0; uint64_t d = 1024;
    while (k < 3 && b >= d * 1024) { d *= 1024; k++; }
    uint64_t t = b * 10 / d;
    snprintf(buf, cap, "%u.%u %s", (unsigned)(t / 10), (unsigned)(t % 10), u[k]);
}

void adm_now(char *buf, int cap) {
    rtc_time_t t; rtc_now(&t);
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d", t.year, t.month, t.day, t.hour, t.minute);
}
void adm_date(char *buf, int cap) {
    rtc_time_t t; rtc_now(&t);
    snprintf(buf, cap, "%04d-%02d-%02d", t.year, t.month, t.day);
}

bool adm_run(const char *cmdline, const char *title) {
    while (*cmdline == ' ') cmdline++;
    if (!*cmdline) return false;
    if (shell_execute(cmdline, NULL)) return true;
    terminal_run(cmdline, USER_HOME, title && *title ? title : "Command Prompt");
    return true;
}

uint64_t adm_tree_bytes(vnode_t *n) {
    if (!n) return 0;
    if (!n->dir) return n->size;
    uint64_t s = 0;
    /* walk without recursion: down to the first child, across, back up */
    vnode_t *k = n->child;
    while (k) {
        if (!k->dir) s += k->size;
        if (k->dir && k->child) { k = k->child; continue; }
        while (k && !k->next) { k = k->parent; if (k == n) { k = NULL; break; } }
        if (k) k = k->next;
    }
    return s;
}

uint64_t adm_empty_folder(const char *path, const char *keep) {
    vnode_t *d = vfs_resolve(path, NULL);
    if (!d || !d->dir) return 0;
    uint64_t freed = 0;
    vnode_t *k = d->child;
    while (k) {
        vnode_t *nx = k->next;
        if (!(keep && !strcasecmp(k->name, keep))) {
            uint64_t sz = adm_tree_bytes(k);
            if (vfs_delete(k)) freed += sz;
        }
        k = nx;
    }
    return freed;
}
